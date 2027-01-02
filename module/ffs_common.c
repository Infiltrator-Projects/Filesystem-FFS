/* SPDX-License-Identifier: GPL-3.0-or-later
 * Strict Common V2 over source-owned DOS1/3/5/7 FFS read/overwrite engines.
 * The canonical FFS drop-in engine owns all on-disk parsing and mutation.
 */
#include "ffs_module.h"
#include "filesystem_partition_provider_v2.h"
#include "../native/filesystems/ffs/core/ffs_primitives.h"
#include <infiltratr/filesystem_module_v2.h>
#include <infiltratr/filesystem_format_choices_v2.h>
#include <stdint.h>
#include <string.h>
#include <stdatomic.h>

/* The native engine has one active image and shared scratch/IO state.
 * Enforce exclusion inside the V2 provider, not merely in its callers.
 * A reentrant host callback must receive BUSY rather than deadlocking
 * or replacing the device while a transfer is in progress. */
static atomic_flag v2_operation_gate=ATOMIC_FLAG_INIT;
static int v2_enter_operation(void)
{
    return !atomic_flag_test_and_set_explicit(&v2_operation_gate,memory_order_acquire);
}
static int v2_leave_operation(int rc)
{
    atomic_flag_clear_explicit(&v2_operation_gate,memory_order_release);
    return rc;
}

#if !defined(IFS_FFS_FIRMWARE_BUILD)
typedef struct FfsRelocationPlan FfsRelocationPlan;
static void free_relocation_plan(FfsRelocationPlan *);
#endif
static struct {
    IfsFfsDropInVolume v;
    IfsFsHostRuntimeV2 io;
    uintptr_t generation,handle;
    uint32_t variant;
    int mounted,recovery_pending;
    int growth_ready,write_fault;
    uint32_t growth_first,growth_hint,floppy_map;
#if !defined(IFS_FFS_FIRMWARE_BUILD)
    FfsRelocationPlan *plan;
#endif
} s;
/* The native FFS reader returns 0/-1. Preserve the precise Common V2
 * host failure instead of treating an unavailable sector as missing files,
 * corrupt metadata or a different filesystem. One active session per SO. */
static int last_read_error=IFS_FS_OK;
static int session_live(void *v){
    return s.mounted && s.handle && (uintptr_t)v==s.handle && s.v.mounted;
}
static int live(void *v){return session_live(v) && !s.recovery_pending;}
static int host_ok(const IfsFsHostRuntimeV2 *h)
{
    return ifs_fs_host_v2_valid(h) && h->volume_bytes>=8192u;
}
static int v2_read(void *ctx,uint64_t offset,void *dst,uint32_t bytes)
{
    const IfsFsHostRuntimeV2 *h=ctx;
    const int rc=ifs_fs_host_read_bytes_v2(h,offset,dst,bytes);
    if(rc!=IFS_FS_OK)last_read_error=rc;
    return rc==IFS_FS_OK?0:-1;
}
#if !defined(IFS_FFS_FIRMWARE_BUILD)
/* The independent FFS writer preflights allocation before copying allocated
 * file bytes. Only full aligned V2 host sectors may be written. Reconstruct
 * partial sectors without changing neighbouring data. No crash rollback is
 * claimed after a host I/O failure. */
static int v2_write(void *ctx,uint64_t at,const void *bytes,uint32_t length)
{
    const IfsFsHostRuntimeV2 *h=ctx;
    const uint8_t *src=bytes;
    const uint32_t sector=h ? h->logical_sector_bytes : 0u;
    uint8_t *scratch;
    int result=-1;
    if(!host_ok(h) || !h->write_at || !h->flush ||
       (h->capabilities & IFS_FS_HOST_READ_ONLY) ||
       !(h->capabilities & IFS_FS_HOST_EXCLUSIVE) ||
       !(h->capabilities & IFS_FS_HOST_DURABLE) ||
       (!src && length) || at>h->volume_bytes ||
       length>h->volume_bytes-at)
        return -1;
    if(!length)return 0;
    scratch=h->allocate(h->context,sector);
    if(!scratch)return -1;
    while(length) {
        const uint64_t base=at-at%sector;
        const uint32_t skip=(uint32_t)(at%sector);
        uint32_t n=sector-skip;
        if(n>length)n=length;
        if(base>h->volume_bytes || sector>h->volume_bytes-base)
            goto finish;
        if(skip || n!=sector) {
            if(h->read_at(h->context,base,scratch,sector)!=0)
                goto finish;
            memcpy(scratch+skip,src,n);
        } else memcpy(scratch,src,sector);
        if(h->write_at(h->context,base,scratch,sector)!=0)
            goto finish;
        src+=n;at+=n;length-=n;
    }
    result=0;
finish:
    h->release(h->context,scratch);
    return result;
}
static int v2_flush(void *ctx)
{
    const IfsFsHostRuntimeV2 *h=ctx;
    return host_ok(h) && h->flush && h->flush(h->context)==0 ? 0 : -1;
}
#endif /* !IFS_FFS_FIRMWARE_BUILD */

static int detect(const IfsFsHostRuntimeV2 *h,IfsFfsDropInVolume *found,
                  uint32_t *variant){
    uint8_t boot[4];
    int valid=0;
    const IfsFfsDropInModule *m=ifs_ffs_native_read_ops();
    last_read_error=IFS_FS_OK;
    if(v2_read((void *)h,0,boot,sizeof(boot)))
        return last_read_error!=IFS_FS_OK?
            last_read_error:IFS_FS_IO_ERROR;
    if(boot[0]!='D'||boot[1]!='O'||boot[2]!='S'||
        (boot[3]!=1u&&boot[3]!=3u&&boot[3]!=5u&&boot[3]!=7u))
        return IFS_FS_NOT_FOUND;
    for(uint32_t size=512u;size<=32768u;size*=2u){
        IfsFfsDropInVolume v={0};
        IfsFfsDropInIo io={v2_read,(void *)h,h->volume_bytes,size};
        if(h->volume_bytes%size)continue;
        last_read_error=IFS_FS_OK;
        if(m->mount(&v,&io)!=0) {
            if(last_read_error!=IFS_FS_OK)return last_read_error;
            continue;
        }
        if(++valid>1)return IFS_FS_CORRUPT;
        *found=v;
    }
    if(valid!=1)return IFS_FS_CORRUPT;
    *variant=boot[3];
    return IFS_FS_OK;
}
static int probe(const IfsFsHostRuntimeV2 *h,uint32_t *variant){
    IfsFfsDropInVolume v={0};
    if(!variant)return IFS_FS_INVALID;
    *variant=0u;
    if(!host_ok(h))return IFS_FS_INVALID;
    return detect(h,&v,variant);
}
static int guarded_probe(const IfsFsHostRuntimeV2 *h,uint32_t *variant)
{
    if (variant) *variant=0u;
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(probe(h,variant));
}

/* Measure free space from the on-media AFFS allocation bitmap. Its
 * pointers are relative to the partition, its bits start at block two,
 * and its root tail layout is independent of the filesystem block size.
 * Never interpret an invalid/dirty bitmap as a fully allocated volume. */
static uint32_t bitmap_word(const uint8_t *p,uint32_t i)
{
    p+=i*4u;
    return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|
           ((uint32_t)p[2]<<8)|p[3];
}
static int bitmap_read(uint32_t number,uint8_t *p)
{
    if(number<2u || number>=s.v.blocks)return IFS_FS_CORRUPT;
    return ifs_fs_host_read_bytes_v2(&s.io,
        (uint64_t)number*s.v.io.block_bytes,p,s.v.io.block_bytes);
}
static int bitmap_checksum(const uint8_t *p,uint32_t words)
{
    uint32_t sum=0u;
    for(uint32_t i=0;i<words;++i)sum+=bitmap_word(p,i);
    return sum==0u;
}
/* Open-addressed set bounds duplicate/cycle detection to the number of
 * bitmap and extension blocks rather than the entire volume geometry.
 * Zero is an empty slot; legal metadata block numbers start at two. */
static int bitmap_remember(uint32_t *set,size_t capacity,uint32_t number)
{
    size_t i=(size_t)((uint64_t)number*UINT32_C(2654435761))&(capacity-1u);
    while(set[i]) {
        if(set[i]==number)return IFS_FS_CORRUPT;
        i=(i+1u)&(capacity-1u);
    }
    set[i]=number;
    return IFS_FS_OK;
}
/* Collect and validate the allocation bitmap keys for every caller.
 * Keys are caller-owned and valid only on successful completion. Both
 * volume accounting and allocation paging must reject metadata marked free. */
static int scan_free_bytes(uint64_t *out,uint32_t *keys,uint8_t *owners)
{
    *out=0u;
    const uint32_t bs=s.v.io.block_bytes,words=bs/4u;
    const uint32_t bits=(words-1u)*32u;
    const uint64_t span=(uint64_t)s.v.blocks-2u;
    const uint32_t maps=(uint32_t)((span+bits-1u)/bits);
    const uint32_t exts=maps>25u?(maps-25u+words-2u)/(words-1u):0u;
    size_t capacity=1u;
    while(capacity<2u*((size_t)maps+exts+1u))capacity*=2u;
    uint8_t *buf=s.io.allocate(s.io.context,(size_t)bs*2u);
    if(!buf)return IFS_FS_NO_MEMORY;
    uint32_t *seen=s.io.allocate(s.io.context,capacity*sizeof(*seen));
    if(!seen){s.io.release(s.io.context,buf);return IFS_FS_NO_MEMORY;}
    memset(seen,0,capacity*sizeof(*seen));
    uint8_t *ptrs=buf,*map=buf+bs;
    int rc=bitmap_read(s.v.root_block,ptrs);
    if(rc!=IFS_FS_OK)goto done;
    if(!bitmap_checksum(ptrs,words) || bitmap_word(ptrs,0u)!=2u ||
       bitmap_word(ptrs,words-1u)!=1u) {rc=IFS_FS_CORRUPT;goto done;}
    if(bitmap_word(ptrs,words-50u)!=UINT32_MAX) {
        rc=IFS_FS_UNSUPPORTED;goto done;
    }
    const uint32_t used=bitmap_word(ptrs,words-11u);
    rc=bitmap_remember(seen,capacity,s.v.root_block);
    if(rc!=IFS_FS_OK)goto done;
    uint32_t slot=words-49u,limit=words-24u;
    uint32_t next=bitmap_word(ptrs,limit);
    uint64_t free_blocks=0u;
    for(uint32_t i=0u;i<maps;++i) {
        if(s.io.cancelled && s.io.cancelled(s.io.context)) {
            rc=IFS_FS_BUSY;goto done;
        }
        if(slot==limit) {
            if(next<2u || next>=s.v.blocks) {rc=IFS_FS_CORRUPT;goto done;}
            rc=bitmap_remember(seen,capacity,next);
            if(rc!=IFS_FS_OK)goto done;
            rc=bitmap_read(next,ptrs);if(rc!=IFS_FS_OK)goto done;
            slot=0u;limit=words-1u;next=bitmap_word(ptrs,limit);
        }
        const uint32_t number=bitmap_word(ptrs,slot++);
        if(number<2u || number>=s.v.blocks) {rc=IFS_FS_CORRUPT;goto done;}
        rc=bitmap_remember(seen,capacity,number);if(rc!=IFS_FS_OK)goto done;
        keys[i]=number;
        rc=bitmap_read(number,map);if(rc!=IFS_FS_OK)goto done;
        if(!bitmap_checksum(map,words)){rc=IFS_FS_CORRUPT;goto done;}
        const uint64_t start=(uint64_t)i*bits;
        uint32_t valid=(uint32_t)(span-start<bits?span-start:bits);
        /* Count only addressable bits: unused tail bits are not storage. */
        for(uint32_t w=1u;valid;++w) {
            uint32_t value=bitmap_word(map,w);
            const uint32_t n=valid<32u?valid:32u;
            if(n<32u)value&=(UINT32_C(1)<<n)-1u;
            while(value){value&=value-1u;++free_blocks;}
            valid-=n;
        }
    }
    if(next){rc=IFS_FS_CORRUPT;goto done;}
    /* A checksum-correct map can still falsely mark its own root or
     * bitmap/extension blocks free. Reject that before publishing a map. */
    {
        uint32_t loaded=UINT32_MAX;
        for(size_t i=0;i<capacity;++i) {
            if(!seen[i])continue;
            const uint32_t rel=seen[i]-2u,index=rel/bits,bit=rel%bits;
            if(index>=maps){rc=IFS_FS_CORRUPT;goto done;}
            if(index!=loaded) {
                rc=bitmap_read(keys[index],map);
                if(rc!=IFS_FS_OK)goto done;
                if(!bitmap_checksum(map,words)){rc=IFS_FS_CORRUPT;goto done;}
                loaded=index;
            }
            if(bitmap_word(map,1u+bit/32u)&(UINT32_C(1)<<(bit%32u))) {
                rc=IFS_FS_CORRUPT;goto done;
            }
        }
    }
    /* Root, bitmap and extension blocks are fixed metadata. Optionally
     * initialise the integrity checker's ownership set with these blocks. */
    if(owners)
        for(size_t i=0;i<capacity;++i)
            if(seen[i])owners[seen[i]/8u]|=(uint8_t)(1u<<(seen[i]%8u));
    if(s.variant==7u && used!=span-free_blocks){rc=IFS_FS_CORRUPT;goto done;}
    *out=free_blocks*bs;
    rc=IFS_FS_OK;
done:
    s.io.release(s.io.context,seen);
    s.io.release(s.io.context,buf);
    return rc;
}

static int measured_free_bytes(uint64_t *out)
{
    /* The same metadata ownership validation used for allocation pages
     * is mandatory for the scalar free-space count. A valid checksum alone
     * cannot prove that the allocator's own metadata remains allocated. */
    *out=0u;
    const uint32_t bits=(s.v.io.block_bytes/4u-1u)*32u;
    const uint64_t span=(uint64_t)s.v.blocks-2u;
    const uint64_t maps=(span+bits-1u)/bits;
    if(!maps || maps>SIZE_MAX/sizeof(uint32_t))return IFS_FS_CORRUPT;
    uint32_t *keys=s.io.allocate(s.io.context,(size_t)maps*sizeof(*keys));
    if(!keys)return IFS_FS_NO_MEMORY;
    const int rc=scan_free_bytes(out,keys,NULL);
    s.io.release(s.io.context,keys);
    return rc;
}

/* Whole-volume allocation comes from the source-owned AFFS bitmap, not
 * a list of regular-file extents. Verify all bitmap pages and their own
 * metadata ownership before exposing any range, even on a short page.
 * The map's physical cursor may begin inside a filesystem block. */
static int allocation_map(void *volume,uint64_t first,
                          IfsFsAllocationRangeV2 *out,uint32_t capacity,
                          uint32_t *written)
{
    if(!written)return IFS_FS_INVALID;
    *written=0u;
    if(!live(volume)||!out||!capacity||capacity>64u)return IFS_FS_INVALID;
    const uint64_t limit=s.io.volume_bytes;
    if(first>limit)return IFS_FS_INVALID;
    if(s.write_fault)return IFS_FS_CORRUPT;
    const uint32_t bs=s.v.io.block_bytes,words=bs/4u,bits=(words-1u)*32u;
    const uint64_t span=(uint64_t)s.v.blocks-2u;
    const uint32_t maps=(uint32_t)((span+bits-1u)/bits);
    if(!maps || (uint64_t)maps*sizeof(uint32_t)>SIZE_MAX)return IFS_FS_CORRUPT;
    uint32_t *keys=s.io.allocate(s.io.context,(size_t)maps*sizeof(*keys));
    if(!keys)return IFS_FS_NO_MEMORY;
    uint8_t *map=s.io.allocate(s.io.context,bs);
    if(!map){s.io.release(s.io.context,keys);return IFS_FS_NO_MEMORY;}
    uint64_t free_bytes=0u;
    int rc=scan_free_bytes(&free_bytes,keys,NULL);
    IfsFsAllocationRangeV2 page[64]={{0}};
    uint32_t count=0u,loaded=UINT32_MAX,scanned=0u;
    uint64_t at=first;
    if(rc!=IFS_FS_OK)goto done;
    if(first==limit){rc=IFS_FS_END;goto done;}
    while(at<limit && scanned<65536u) {
        if(s.io.cancelled && s.io.cancelled(s.io.context)) {
            rc=IFS_FS_BUSY;goto done;
        }
        const uint64_t block=at/bs;
        uint64_t end;
        uint32_t state;
        if(block<2u) {
            state=IFS_FS_SPACE_RESERVED;end=2u*(uint64_t)bs;
        } else if(block>=s.v.blocks) {
            state=IFS_FS_SPACE_RESERVED;end=limit;
        } else {
            const uint32_t rel=(uint32_t)block-2u,index=rel/bits,bit=rel%bits;
            if(index>=maps){rc=IFS_FS_CORRUPT;goto done;}
            if(index!=loaded) {
                rc=bitmap_read(keys[index],map);
                if(rc!=IFS_FS_OK)goto done;
                if(!bitmap_checksum(map,words)){rc=IFS_FS_CORRUPT;goto done;}
                loaded=index;
            }
            state=(bitmap_word(map,1u+bit/32u)&(UINT32_C(1)<<(bit%32u)))?
                IFS_FS_SPACE_FREE:IFS_FS_SPACE_ALLOCATED;
            end=(block+1u)*bs;
        }
        if(end>limit)end=limit;
        if(count && page[count-1u].state==state)page[count-1u].length+=end-at;
        else {
            if(count==capacity)break;
            page[count++]=(IfsFsAllocationRangeV2){
                .physical_offset=at,.length=end-at,.state=state};
        }
        at=end;++scanned;
    }
    memcpy(out,page,count*sizeof(*page));
    *written=count;
    rc=IFS_FS_OK;
done:
    s.io.release(s.io.context,map);
    s.io.release(s.io.context,keys);
    return rc;
}
static int guarded_allocation_map(void *volume,uint64_t first,
                          IfsFsAllocationRangeV2 *out,uint32_t capacity,
                          uint32_t *written)
{
    if(written)*written=0u;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(allocation_map(volume,first,out,capacity,written));
}
static const IfsFsAllocationOpsV2 allocation_ops={
    .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsAllocationOpsV2),
             IFS_FS_GROUP_ALLOCATION,0u,IFS_FS_ALLOCATION_MAP},
    .map=guarded_allocation_map
};

/* Read the historical temporary locator only to finish outstanding
 * transactions from earlier modules. New relocation writes standard
 * Amiga structures and never changes either boot block. */
static const uint8_t relocation_magic[8]={'I','F','S','F','F','S','R','1'};
static uint32_t relocation_crc(uint32_t crc,const uint8_t *p,size_t n)
{
    while(n--) {
        crc^=*p++;
        for(unsigned k=0u;k<8u;++k)
            crc=(crc>>1)^((0u-(crc&1u))&UINT32_C(0x82f63b78));
    }
    return crc;
}
/* A 512e host provides full 4 KiB transfers under the exclusive
 * lease. Retain the caller's original host and adapt just our I/O view. */
static int relocation_geometry(const IfsFsHostRuntimeV2 *h)
{
    const uint32_t n=h->physical_sector_bytes;
    return (n==512u||n==4096u)&&(h->logical_sector_bytes==512u||h->logical_sector_bytes==n)&&
           h->maximum_transfer_bytes>=n&&!(h->volume_bytes%n);
}
static void transfer_view(IfsFsHostRuntimeV2 *dst,const IfsFsHostRuntimeV2 *h)
{
    size_t n=h->structure_bytes<sizeof(*dst)?h->structure_bytes:sizeof(*dst);
    memset(dst,0,sizeof(*dst));memcpy(dst,h,n);dst->structure_bytes=(uint32_t)n;
    if(relocation_geometry(h))dst->logical_sector_bytes=h->physical_sector_bytes;
}
/* Block numbers and hash tables belong to the on-disk geometry. A
 * legacy 512-byte volume can travel on a 4Kn host and vice versa. */
enum { FFS_WRITE_MAX=4096u };
#define GROW_BS (s.v.io.block_bytes)
#define GROW_WORDS (GROW_BS/4u)
#define GROW_BITS ((GROW_WORDS-1u)*32u)
#define FFS_POINTERS (GROW_WORDS-56u)
static int editable_blocks(void)
{
    return (GROW_BS==512u || GROW_BS==4096u) && s.v.hash_size==FFS_POINTERS;
}
static int relocation_marker(uint8_t marker[512],int *pending)
{
    *pending=0;
    if((s.variant!=1u && s.variant!=3u && s.variant!=5u && s.variant!=7u) || !editable_blocks())
        return IFS_FS_UNSUPPORTED;
    uint8_t boot[512];
    int rc=ifs_fs_host_read_bytes_v2(&s.io,0u,boot,sizeof(boot));
    if(rc!=IFS_FS_OK)return rc;
    if(bitmap_word(boot,0u)!=(UINT32_C(0x444f5300)|s.variant) || bitmap_word(boot,2u)!=s.v.root_block)
        return IFS_FS_UNSUPPORTED;
    uint32_t sum=0u;
    for(unsigned i=0u;i<128u;++i) {
        uint32_t next=sum+bitmap_word(boot,i);
        sum=next+(next<sum?1u:0u);
    }
    /* An unbootable DOS1/DOS3 double-density ADF may have an unset boot
     * checksum. Accept that convention only on the verified 880/881
     * layout, with an entirely empty code area. Sector 1 must still be
     * zero or a validated pending locator. */
    if(sum!=UINT32_MAX && !(s.floppy_map && !bitmap_word(boot,1u)))
        return IFS_FS_UNSUPPORTED;
    for(unsigned i=12u;i<512u;++i)if(boot[i])return IFS_FS_UNSUPPORTED;
    rc=ifs_fs_host_read_bytes_v2(&s.io,512u,marker,512u);
    if(rc!=IFS_FS_OK)return rc;
    unsigned nonzero=0u;
    for(unsigned i=0u;i<512u;++i)nonzero|=marker[i];
    if(!nonzero){
        uint8_t root[FFS_WRITE_MAX];
        rc=bitmap_read(s.v.root_block,root);if(rc)return rc;
        if(!bitmap_checksum(root,GROW_WORDS))return IFS_FS_CORRUPT;
        if(bitmap_word(root,GROW_WORDS-50u)==0u)*pending=2;
        return IFS_FS_OK;
    }
    /* The superseded private locator existed only on 512-byte volumes. */
    if(GROW_BS!=512u)return IFS_FS_UNSUPPORTED;
    for(unsigned i=0u;i<sizeof(relocation_magic);++i)
        if(marker[i]!=relocation_magic[i])return IFS_FS_CORRUPT;
    if(bitmap_word(marker,127u)!=relocation_crc(UINT32_MAX,marker,508u))
        return IFS_FS_CORRUPT;
    if(s.v.blocks>4194304u || s.v.hash_size!=72u)return IFS_FS_CORRUPT;
    *pending=1;
    return IFS_FS_OK;
}

static int mount(const IfsFsHostRuntimeV2 *h,void **volume,
                 IfsFsVolumeInfoV2 *info){
    uint32_t variant;int r;
    if(!host_ok(h)||!volume||!info||info->structure_bytes<sizeof(*info))
        return IFS_FS_INVALID;
    *volume=NULL;
#if defined(IFS_FFS_FIRMWARE_BUILD)
    /* The freestanding descriptor advertises no write operations.
     * Reject a writable Common V2 lease before native probing or I/O. */
    if (!(h->capabilities&IFS_FS_HOST_READ_ONLY))
        return IFS_FS_ACCESS;
#endif
    if(s.mounted||s.generation==UINTPTR_MAX)return IFS_FS_BUSY;
    r=detect(h,&s.v,&variant);
    if(r)return r;
    /* Preserve the caller's size-versioned V2 prefix without reading
     * optional fields that an earlier host did not allocate. */
    transfer_view(&s.io,h);
    /* The native engine retains this callback context through unmount. */
    s.v.io.context=&s.io;
    s.variant=variant;s.mounted=1;
    s.growth_ready=0;s.write_fault=0;s.recovery_pending=0;s.growth_first=0;s.growth_hint=0;
    s.floppy_map=0u;
    if((variant==1u || variant==3u) && s.v.blocks==1760u && s.v.root_block==880u &&
       s.v.io.block_bytes==512u && s.v.hash_size==72u) {
        uint8_t root[512];
        if(bitmap_read(880u,root)==IFS_FS_OK && bitmap_checksum(root,128u) &&
           bitmap_word(root,0u)==2u && bitmap_word(root,127u)==1u &&
           (bitmap_word(root,78u)==UINT32_MAX||!bitmap_word(root,78u)) &&
           bitmap_word(root,79u)==881u &&
           !bitmap_word(root,104u))s.floppy_map=881u;
    }
    s.handle=++s.generation;
    info->variant=variant;info->max_name_bytes=s.variant==7u?212u:60u;
    info->block_bytes=s.v.io.block_bytes;
    info->total_bytes=s.v.io.volume_bytes;
    /* Permit forensic namespace reads on a damaged allocation map, but
     * never grant a writable session whose free-space ownership is invalid.
     * The explicit VOLUME.QUERY and ALLOCATION.MAP still report the error. */
    uint8_t marker[512];int pending=0;
    r=relocation_marker(marker,&pending);
    if(r!=IFS_FS_OK && r!=IFS_FS_UNSUPPORTED) {
        s.v.mounted=0u;s.mounted=0;s.handle=0;return r;
    }
    if(pending) {
        if((h->capabilities&IFS_FS_HOST_READ_ONLY) ||
           !relocation_geometry(h)) {
            s.v.mounted=0u;s.mounted=0;s.handle=0;return IFS_FS_BUSY;
        }
        s.recovery_pending=1;info->free_bytes=0u;
        *volume=(void *)s.handle;return IFS_FS_OK;
    }
    r=measured_free_bytes(&info->free_bytes);
    if(r!=IFS_FS_OK && (!(h->capabilities&IFS_FS_HOST_READ_ONLY) ||
       (r!=IFS_FS_CORRUPT && r!=IFS_FS_UNSUPPORTED))) {
        s.v.mounted=0u;s.mounted=0;s.handle=0;
        return r;
    }
    *volume=(void *)s.handle;
    return IFS_FS_OK;
}
static int guarded_mount(const IfsFsHostRuntimeV2 *h,void **volume,
                 IfsFsVolumeInfoV2 *info)
{
    if (volume) *volume=NULL;
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(mount(h,volume,info));
}

static int unmount(void *volume){
    if(!session_live(volume))return IFS_FS_INVALID;
    #if !defined(IFS_FFS_FIRMWARE_BUILD)
    if(s.plan){free_relocation_plan(s.plan);s.plan=NULL;}
    #endif
    s.v.mounted=0u;s.mounted=0;s.handle=0;
    return IFS_FS_OK;
}
static int guarded_unmount(void *volume)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(unmount(volume));
}

static int utf8_to_latin1(const char *src,uint32_t length,
                          uint8_t *out,uint32_t limit,uint32_t *count) {
    uint32_t i=0,n=0;
    while(i<length){
        unsigned char c=(unsigned char)src[i++];
        if(c<128u){if(!c||c=='/'||c=='\\')return IFS_FS_INVALID;}
        else if((c==0xc2u||c==0xc3u)&&i<length){
            unsigned char b=(unsigned char)src[i++];
            if((b&0xc0u)!=0x80u)return IFS_FS_INVALID;
            c=(unsigned char)((c==0xc2u?0x80u:0xc0u)|(b&0x3fu));
        } else return IFS_FS_INVALID;
        if(n>=limit)return IFS_FS_UNSUPPORTED;
        out[n++]=c;
    }
    if(!n)return IFS_FS_INVALID;
    *count=n;return IFS_FS_OK;
}
static int path_entry(const char *path,IfsFfsDropInEntry *out,
                      const char **basename,uint32_t *name_len){
    const IfsFfsDropInModule *m=ifs_ffs_native_read_ops();
    IfsFfsDropInEntry current=m->root(&s.v);
    if(!path||path[0]!='/')return IFS_FS_INVALID;
    const char *p=path+1;
    if(!*p){*out=current;*basename=path;*name_len=1u;return IFS_FS_OK;}
    while(*p){
        const char *start=p;uint8_t latin[107];uint32_t n;
        while(*p&&*p!='/')++p;
        if(p==start)return IFS_FS_INVALID;
        int r=utf8_to_latin1(start,(uint32_t)(p-start),latin,s.variant==7u?106u:30u,&n);
        if(r)return r;
        IfsFfsDropInEntry next={0};
        r=m->lookup(&s.v,&current,latin,n,&next);
        if(r)return r==1?IFS_FS_NOT_FOUND:
            last_read_error!=IFS_FS_OK?last_read_error:IFS_FS_CORRUPT;
        current=next;*basename=start;*name_len=(uint32_t)(p-start);
        if(*p=='/'&&!*++p)return IFS_FS_INVALID;
    }
    *out=current;return IFS_FS_OK;
}
static int convert_name(const uint8_t *latin,uint32_t n,char *out,uint32_t cap,
                        uint32_t *written){
    uint32_t required=0u,k=0u;
    if(!latin || !out || !written)return IFS_FS_INVALID;
    /* Validate the complete UTF-8 size, including the terminator,
     * before touching the caller-owned buffer. A capacity failure must
     * never expose a partially converted directory name. */
    for(uint32_t i=0;i<n;++i)
        required+=latin[i]<128u?1u:2u;
    if(required>=cap)return IFS_FS_NO_SPACE;
    for(uint32_t i=0;i<n;++i){
        const unsigned char c=latin[i];
        if(c<128u)out[k++]=(char)c;
        else {
            out[k++]=(char)(0xc0u|(c>>6));
            out[k++]=(char)(0x80u|(c&0x3fu));
        }
    }
    out[k]=0;*written=k;
    return IFS_FS_OK;
}
static int fill(IfsFsEntryV2 *out,const IfsFfsDropInEntry *e,
                const char *name,uint32_t n) {
    uint8_t raw[107];uint32_t chars;
    if(!out||out->structure_bytes<sizeof(*out)||!out->name||
       !out->name_capacity)return IFS_FS_INVALID;
    int r=IFS_FS_OK;
    if(n==1u && name[0]=='/'){
        if(out->name_capacity<2u)return IFS_FS_NO_SPACE;
        out->name[0]='/';out->name[1]=0;out->name_bytes=1u;
    }else{
        r=utf8_to_latin1(name,n,raw,s.variant==7u?106u:30u,&chars);
        if(r)return r;
        r=convert_name(raw,chars,out->name,out->name_capacity,&out->name_bytes);
        if(r)return r;
    }
    out->size_bytes=e->size;out->attributes=0;
    out->type=e->type==IFS_FFS_DIRECTORY?
        IFS_FS_ENTRY_DIRECTORY:IFS_FS_ENTRY_FILE;
    return IFS_FS_OK;
}
static int stat_path(void *volume,const char *path,IfsFsEntryV2 *out){
    IfsFfsDropInEntry e={0};const char *name=NULL;uint32_t n=0;
    if(!live(volume))return IFS_FS_INVALID;
    last_read_error=IFS_FS_OK;
    int r=path_entry(path,&e,&name,&n);
    return r?r:fill(out,&e,name,n);
}
static int guarded_stat_path(void *volume,const char *path,IfsFsEntryV2 *out)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(stat_path(volume,path,out));
}

static int nth(void *volume,const char *dir,uint32_t index,IfsFsEntryV2 *out){
    IfsFfsDropInEntry parent={0},e={0};
    const char *name;uint32_t n;uint8_t raw[107];uint32_t length=0;
    IfsFfsDropInDirCursor cursor={0};
    if(!live(volume))return IFS_FS_INVALID;
    last_read_error=IFS_FS_OK;
    int r=path_entry(dir,&parent,&name,&n);
    if(r)return r;
    for(uint32_t i=0;i<=index;++i) {
        r=ifs_ffs_enumerate(&s.v,&parent,&cursor,&e,raw,sizeof(raw));
        if(r)return r==1?IFS_FS_END:
            last_read_error!=IFS_FS_OK?last_read_error:IFS_FS_CORRUPT;
        if(i==UINT32_MAX)return IFS_FS_INVALID;
    }
    while(length<sizeof(raw) && raw[length])++length;
    if(length==sizeof(raw))return IFS_FS_CORRUPT;
    if(!out||out->structure_bytes<sizeof(*out)||!out->name||
       !out->name_capacity)return IFS_FS_INVALID;
    r=convert_name(raw,length,out->name,out->name_capacity,&out->name_bytes);
    if(r)return r;
    out->size_bytes=e.size;out->attributes=0;
    out->type=e.type==IFS_FFS_DIRECTORY?
       IFS_FS_ENTRY_DIRECTORY:IFS_FS_ENTRY_FILE;
    return IFS_FS_OK;
}
static int guarded_nth(void *volume,const char *dir,uint32_t index,IfsFsEntryV2 *out)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(nth(volume,dir,index,out));
}

static int read_file(void *volume,const char *path,uint64_t offset,
                     void *dest,uint32_t len) {
    IfsFfsDropInEntry e={0};const char *name;uint32_t n;
    if(!live(volume)||(!dest&&len))return IFS_FS_INVALID;
    if(offset>UINT32_MAX||len>UINT32_MAX-offset)return IFS_FS_UNSUPPORTED;
    last_read_error=IFS_FS_OK;
    int r=path_entry(path,&e,&name,&n);
    if(r)return r;
    if(e.type!=IFS_FFS_FILE || offset>e.size || len>e.size-offset)return IFS_FS_INVALID;
    return ifs_ffs_native_read_ops()->read(&s.v,&e,(uint32_t)offset,
                                                     dest,len)==0?
        IFS_FS_OK:(last_read_error!=IFS_FS_OK?
                  last_read_error:IFS_FS_CORRUPT);
}
static int guarded_read_file(void *volume,const char *path,uint64_t offset,
                     void *dest,uint32_t len)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(read_file(volume,path,offset,dest,len));
}

#if !defined(IFS_FFS_FIRMWARE_BUILD)
/* Native DOS1/DOS3/DOS5/DOS7 creation/growth on the formatter's 512-byte and 4096-byte layouts.
 * Stage full blocks, including bitmap and checksummed header changes,
 * so ordinary write/flush errors can restore attempted blocks. This is
 * not a power-loss journal; failed rollback disables further mutation.
 * All metadata and allocation choices remain inside FFS.so. */
enum { GROW_PATCHES=160 };
typedef struct {uint32_t number;uint8_t *old,*now;int dirty;} FfsPatch;
typedef struct {
    FfsPatch local[GROW_PATCHES],*p;
    unsigned count,capacity;
    uint32_t hint;
    int32_t allocation_delta;
} FfsTxn;
static void grow_word(uint8_t *p,uint32_t i,uint32_t n)
{
    p+=4u*i;p[0]=(uint8_t)(n>>24);p[1]=(uint8_t)(n>>16);
    p[2]=(uint8_t)(n>>8);p[3]=(uint8_t)n;
}
static void grow_checksum(uint8_t *p,uint32_t i)
{
    grow_word(p,i,0);uint32_t sum=0;
    for(unsigned j=0;j<GROW_WORDS;++j)sum+=bitmap_word(p,j);
    grow_word(p,i,0u-sum);
}
static uint32_t grow_metadata(uint32_t ordinal)
{
    if(s.floppy_map && !ordinal)return s.floppy_map;
    uint32_t b=ordinal+2u;
    return b>=s.v.root_block?b+1u:b;
}
/* Verify the exact formatter or single-bitmap ADF geometry once per mount.
 * A foreign bitmap placement remains readable, but cannot use this
 * bounded writer. Never allocate a root, bitmap or bitmap-extension
 * block even if malformed media advertises it as free. */
static int integrity_check(void *volume,uint32_t flags,uint64_t *errors);
static int grow_profile(void *volume)
{
    if(!live(volume))return IFS_FS_INVALID;
    if((s.io.capabilities&IFS_FS_HOST_READ_ONLY) ||
       !(s.io.capabilities&IFS_FS_HOST_EXCLUSIVE) ||
       !(s.io.capabilities&IFS_FS_HOST_DURABLE))return IFS_FS_ACCESS;
    if(s.write_fault)return IFS_FS_IO_ERROR;
    if((s.variant!=1u && s.variant!=3u && s.variant!=5u && s.variant!=7u) || !editable_blocks() ||
       (s.io.logical_sector_bytes!=512u && s.io.logical_sector_bytes!=4096u) ||
       s.v.blocks>4194304u)return IFS_FS_UNSUPPORTED;

    if(s.growth_ready)return IFS_FS_OK;
    uint8_t root[FFS_WRITE_MAX],ext[FFS_WRITE_MAX],map[FFS_WRITE_MAX];uint64_t free_bytes=0;
    int rc=measured_free_bytes(&free_bytes);if(rc!=IFS_FS_OK)return rc;
    rc=bitmap_read(s.v.root_block,root);if(rc!=IFS_FS_OK)return rc;
    const uint32_t maps=(s.v.blocks-2u+GROW_BITS-1u)/GROW_BITS;
    const uint32_t exts=maps>25u?(maps-25u+(GROW_WORDS-2u))/(GROW_WORDS-1u):0u;
    const uint32_t last=s.floppy_map?1u:grow_metadata(maps+exts-1u);
    for(uint32_t i=0;i<maps;++i) {
        uint32_t ptr;
        if(i<25u)ptr=bitmap_word(root,GROW_WORDS-49u+i);
        else {
            uint32_t e=(i-25u)/(GROW_WORDS-1u),k=(i-25u)%(GROW_WORDS-1u);
            if(!k) {
                uint32_t next=e?bitmap_word(ext,GROW_WORDS-1u):bitmap_word(root,GROW_WORDS-24u);
                if(next!=grow_metadata(maps+e))return IFS_FS_UNSUPPORTED;
                rc=bitmap_read(next,ext);if(rc!=IFS_FS_OK)return rc;
            }
            ptr=bitmap_word(ext,k);
        }
        if(ptr!=grow_metadata(i))return IFS_FS_UNSUPPORTED;
        rc=bitmap_read(ptr,map);if(rc!=IFS_FS_OK)return rc;
        for(uint32_t k=0;k<GROW_BITS;++k) {
            uint32_t disk=2u+i*GROW_BITS+k;
            if((disk<=last || disk==s.v.root_block || disk==s.floppy_map ||
                (disk>=s.v.blocks && !s.floppy_map)) &&
               (bitmap_word(map,1u+k/32u)&(UINT32_C(1)<<(k%32u))))
                return IFS_FS_CORRUPT;
        }
    }
    if(s.variant==5u || s.variant==7u) {
        uint64_t errors=0u;
        rc=integrity_check(volume,0u,&errors);
        if(rc || errors)return rc?rc:IFS_FS_CORRUPT;
    }
    s.growth_first=last+1u;s.growth_hint=s.growth_first;
    s.growth_ready=1;return IFS_FS_OK;
}
static void grow_release(FfsTxn *t)
{
    for(unsigned i=0;i<t->count;++i)s.io.release(s.io.context,t->p[i].old);
}
static int grow_patch(FfsTxn *t,uint32_t n,FfsPatch **out)
{
    if(n<2u || n>=s.v.blocks)return IFS_FS_CORRUPT;
    if(!t->p){t->p=t->local;t->capacity=GROW_PATCHES;}
    for(unsigned i=0;i<t->count;++i)
        if(t->p[i].number==n){*out=&t->p[i];return IFS_FS_OK;}
    if(t->count>=t->capacity)return IFS_FS_NO_MEMORY;
    uint8_t *raw=s.io.allocate(s.io.context,2u*GROW_BS);
    if(!raw)return IFS_FS_NO_MEMORY;
    int rc=bitmap_read(n,raw);
    if(rc!=IFS_FS_OK){s.io.release(s.io.context,raw);return rc;}
    memcpy(raw+GROW_BS,raw,GROW_BS);
    FfsPatch *p=&t->p[t->count++];
    *p=(FfsPatch){.number=n,.old=raw,.now=raw+GROW_BS};*out=p;
    return IFS_FS_OK;
}
static int grow_commit(FfsTxn *t)
{
    unsigned attempted=0;int rc=IFS_FS_OK;
    if(s.variant==7u && t->allocation_delta) {
        FfsPatch *root;
        rc=grow_patch(t,s.v.root_block,&root);if(rc)return rc;
        if(!bitmap_checksum(root->now,GROW_WORDS) ||
           bitmap_word(root->now,GROW_WORDS-4u)!=UINT32_C(0x444f5307))return IFS_FS_CORRUPT;
        int64_t used=(int64_t)bitmap_word(root->now,GROW_WORDS-11u)+t->allocation_delta;
        if(used<1 || used>(int64_t)s.v.blocks-2)return IFS_FS_CORRUPT;
        grow_word(root->now,GROW_WORDS-11u,(uint32_t)used);
        grow_checksum(root->now,5);root->dirty=1;
    }
    for(unsigned i=0;i<t->count;++i) {
        FfsPatch *p=&t->p[i];
        if(!p->dirty)continue;
        if(s.io.cancelled && s.io.cancelled(s.io.context)){rc=IFS_FS_BUSY;break;}
        attempted=i+1u;
        rc=ifs_fs_host_write_bytes_v2(&s.io,(uint64_t)p->number*GROW_BS,p->now,GROW_BS);
        if(rc!=IFS_FS_OK)break;
    }
    if(rc==IFS_FS_OK && s.io.flush(s.io.context)!=0)rc=IFS_FS_IO_ERROR;
    if(rc!=IFS_FS_OK) {
        int bad=0;
        while(attempted) {
            FfsPatch *p=&t->p[--attempted];
            if(p->dirty && ifs_fs_host_write_bytes_v2(&s.io,(uint64_t)p->number*GROW_BS,
                                       p->old,GROW_BS)!=IFS_FS_OK)bad=1;
        }
        if(s.io.flush(s.io.context)!=0)bad=1;
        if(bad)s.write_fault=1;
        return rc;
    }
    s.growth_hint=t->hint;return IFS_FS_OK;
}
static int grow_map(FfsTxn *t,uint32_t n,FfsPatch **map,uint32_t *word,uint32_t *mask)
{
    if(n<s.growth_first || n>=s.v.blocks || n==s.v.root_block || n==s.floppy_map)
        return IFS_FS_CORRUPT;
    uint32_t bit=n-2u;
    int rc=grow_patch(t,grow_metadata(bit/GROW_BITS),map);
    if(rc!=IFS_FS_OK)return rc;
    if(!bitmap_checksum((*map)->now,GROW_WORDS))return IFS_FS_CORRUPT;
    bit%=GROW_BITS;*word=1u+bit/32u;*mask=UINT32_C(1)<<(bit%32u);
    return IFS_FS_OK;
}
static int grow_alloc(FfsTxn *t,FfsPatch **out)
{
    /* Scan whole bitmap words when searching for a free block. Keep
     * the next allocation cursor across operations for interleaved growth. */
    uint32_t start=t->hint;
    if(start<s.growth_first || start>=s.v.blocks)start=s.growth_first;
    uint32_t n=start;
    do {
        if(s.io.cancelled && s.io.cancelled(s.io.context))return IFS_FS_BUSY;
        if(n!=s.v.root_block && n!=s.floppy_map) {
            FfsPatch *map;uint32_t word,mask;
            int rc=grow_map(t,n,&map,&word,&mask);
            if(rc!=IFS_FS_OK)return rc;
            uint32_t val=bitmap_word(map->now,word);
            if(val&mask) {
                grow_word(map->now,word,val&~mask);grow_checksum(map->now,0);
                map->dirty=1;
                rc=grow_patch(t,n,out);if(rc!=IFS_FS_OK)return rc;
                memset((*out)->now,0,GROW_BS);(*out)->dirty=1;
                ++t->allocation_delta;t->hint=n+1u;return IFS_FS_OK;
            }
        }
        if(++n==s.v.blocks)n=s.growth_first;
    }while(n!=start);
    return IFS_FS_NO_SPACE;
}
static int grow_allocated(FfsTxn *t,uint32_t n)
{
    FfsPatch *map;uint32_t word,mask;
    int rc=grow_map(t,n,&map,&word,&mask);
    if(rc!=IFS_FS_OK)return rc;
    return bitmap_word(map->now,word)&mask?IFS_FS_CORRUPT:IFS_FS_OK;
}
/* DCFS directory cache. The hash chains remain authoritative. Keep
 * the redundant records in the same staged mutation as their headers. */
static int release_block(FfsTxn *,uint32_t);
static int dc_record(uint8_t out[80],const uint8_t *h,uint32_t *length)
{
    uint32_t n=h[(GROW_BS-80u)],c=h[(GROW_BS-184u)],type=bitmap_word(h,GROW_WORDS-1u);
    if(!n || n>30u || c>79u || (type!=2u && type!=(uint32_t)-3) ||
       bitmap_word(h,0u)!=2u || !bitmap_checksum(h,GROW_WORDS))return IFS_FS_CORRUPT;
    if(c>22u)c=22u;
    *length=(26u+n+c)&~1u;
    memset(out,0,*length);
    grow_word(out,0u,bitmap_word(h,1u));
    if(type==(uint32_t)-3)grow_word(out,1u,bitmap_word(h,GROW_WORDS-47u));
    grow_word(out,2u,bitmap_word(h,GROW_WORDS-48u));
    grow_word(out,3u,bitmap_word(h,GROW_WORDS-49u));
    for(unsigned j=0;j<3u;++j) {
        out[16u+2u*j]=h[(GROW_BS-90u)+4u*j];
        out[17u+2u*j]=h[(GROW_BS-89u)+4u*j];
    }
    out[22]=(uint8_t)type;out[23]=(uint8_t)n;
    memcpy(out+24u,h+(GROW_BS-79u),n);
    out[24u+n]=(uint8_t)c;memcpy(out+25u+n,h+(GROW_BS-183u),c);
    return IFS_FS_OK;
}
static int dc_page(const uint8_t *b,uint32_t key,uint32_t dir)
{
    return key>=2u && key<s.v.blocks && key!=dir &&
        bitmap_word(b,0u)==33u && bitmap_word(b,1u)==key &&
        bitmap_word(b,2u)==dir && bitmap_word(b,3u)<=18u &&
        bitmap_checksum(b,GROW_WORDS);
}
static uint32_t dc_length(const uint8_t *b,uint32_t at)
{
    if(at>GROW_BS-26u)return 0;
    uint32_t n=b[at+23u];
    if(!n || n>30u || at+25u+n>GROW_BS)return 0;
    uint32_t c=b[at+24u+n],length=(26u+n+c)&~1u;
    return c<=22u && at+length<=GROW_BS?length:0u;
}
static int dc_new(FfsTxn *t,uint32_t dir,FfsPatch **page)
{
    int rc=grow_alloc(t,page);if(rc)return rc;
    FfsPatch *p=*page;
    grow_word(p->now,0,33u);grow_word(p->now,1,p->number);
    grow_word(p->now,2,dir);grow_checksum(p->now,5);
    return IFS_FS_OK;
}
/* Read the staged value first when renaming in the same directory. */
static int dc_read(FfsTxn *t,uint32_t key,uint8_t *b)
{
    for(unsigned i=0;i<t->count;++i)if(t->p[i].number==key) {
        memcpy(b,t->p[i].now,GROW_BS);return IFS_FS_OK;
    }
    return bitmap_read(key,b);
}
static int dc_change(FfsTxn *t,const FfsPatch *file,int insert)
{
    const uint8_t *h=insert?file->now:file->old;
    uint32_t dir=bitmap_word(h,GROW_WORDS-3u),length=0;
    uint8_t record[80],b[FFS_WRITE_MAX];
    int rc=dc_record(record,h,&length);if(rc)return rc;
    rc=dc_read(t,dir,b);if(rc)return rc;
    if(bitmap_word(b,0)!=2u || !bitmap_checksum(b,GROW_WORDS))return IFS_FS_CORRUPT;
    uint32_t key=bitmap_word(b,GROW_WORDS-2u),prior=0u;
    for(uint32_t hops=0;key && hops<=IFS_FFS_MAX_DIRECTORY_ENTRIES;++hops) {
        if(s.io.cancelled && s.io.cancelled(s.io.context))return IFS_FS_BUSY;
        rc=dc_read(t,key,b);if(rc)return rc;
        if(!dc_page(b,key,dir))return IFS_FS_CORRUPT;
        uint32_t count=bitmap_word(b,3),next=bitmap_word(b,4),at=24u,hit=0u;
        for(uint32_t j=0;j<count;++j) {
            uint32_t size=dc_length(b,at);
            if(!size)return IFS_FS_CORRUPT;
            if(bitmap_word(b+at,0)==file->number) {
                if(insert || hit || size!=length ||
                   memcmp(b+at,record,25u+record[23]+record[24u+record[23]]))
                    return IFS_FS_CORRUPT;
                hit=at;
            }
            at+=size;
        }
        FfsPatch *p;
        if(hit) {
            if(count==1u && prior) {
                rc=grow_patch(t,prior,&p);if(rc)return rc;
                grow_word(p->now,4,next);grow_checksum(p->now,5);p->dirty=1;
                return release_block(t,key);
            }
            rc=grow_patch(t,key,&p);if(rc)return rc;
            memcpy(p->now+hit,b+hit+length,at-hit-length);
            memset(p->now+at-length,0,length);grow_word(p->now,3,count-1u);
            grow_checksum(p->now,5);p->dirty=1;
            return IFS_FS_OK;
        }
        if(insert && (at+length<=GROW_BS || !next)) {
            rc=grow_patch(t,key,&p);if(rc)return rc;
            if(at+length>GROW_BS) {
                FfsPatch *new_page;
                rc=dc_new(t,dir,&new_page);if(rc)return rc;
                grow_word(p->now,4,new_page->number);grow_checksum(p->now,5);p->dirty=1;
                p=new_page;at=24u;count=0u;
            }
            memcpy(p->now+at,record,length);grow_word(p->now,3,count+1u);
            grow_checksum(p->now,5);p->dirty=1;
            return IFS_FS_OK;
        }
        prior=key;key=next;
    }
    return IFS_FS_CORRUPT;
}
static int dc_update(FfsTxn *t,FfsPatch *file,int remove)
{
    int rc=dc_change(t,file,0);
    return rc || remove ? rc : dc_change(t,file,1);
}
/* The integrity walk and relocation planner use a 64-level limit.
 * Validate the proposed ancestry and all descendants before staging a
 * directory change. Never follow a cycle to compute the new depth. */
static int parent_depth(uint32_t parent,uint32_t moving,unsigned *depth)
{
    *depth=0u;
    while(parent!=s.v.root_block){
        if(parent==moving)return IFS_FS_INVALID;
        if(++*depth>=64u)return IFS_FS_UNSUPPORTED;
        uint8_t page[FFS_WRITE_MAX];
        int rc=bitmap_read(parent,page);if(rc)return rc;
        if(!bitmap_checksum(page,GROW_WORDS)||bitmap_word(page,0u)!=2u||
           bitmap_word(page,1u)!=parent||bitmap_word(page,GROW_WORDS-1u)!=2u)return IFS_FS_CORRUPT;
        parent=bitmap_word(page,GROW_WORDS-3u);
    }
    return IFS_FS_OK;
}
static int directory_fits(const IfsFfsDropInEntry *dir,unsigned depth)
{
    if(depth>64u)return IFS_FS_UNSUPPORTED;
    IfsFfsDropInDirCursor cursor={0};
    for(;;){
        IfsFfsDropInEntry item={0};uint8_t name[107];
        if(s.io.cancelled&&s.io.cancelled(s.io.context))return IFS_FS_BUSY;
        last_read_error=IFS_FS_OK;
        int rc=ifs_ffs_enumerate(&s.v,dir,&cursor,&item,name,sizeof(name));
        if(rc==1)return IFS_FS_OK;
        if(rc)return last_read_error?last_read_error:IFS_FS_CORRUPT;
        if(item.type==IFS_FFS_DIRECTORY){
            rc=directory_fits(&item,depth+1u);if(rc)return rc;
        }
    }
}
static int grow_create(void *volume,const char *path,uint32_t type)
{
    if(s.plan)return IFS_FS_BUSY;
    int rc=grow_profile(volume);if(rc!=IFS_FS_OK)return rc;
    if(type!=IFS_FS_ENTRY_FILE && type!=IFS_FS_ENTRY_DIRECTORY)
        return IFS_FS_UNSUPPORTED;
    if(!path || path[0]!='/' || !path[1] || strstr(path,"//"))return IFS_FS_INVALID;
    const char *slash=strrchr(path,'/');
    const char *leaf=slash+1;
    const size_t bytes=strlen(leaf);
    if(!bytes || bytes>(s.variant==7u?212u:60u) || !strcmp(leaf,".") || !strcmp(leaf,".."))
        return IFS_FS_INVALID;
    uint8_t name[107];uint32_t n;
    rc=utf8_to_latin1(leaf,(uint32_t)bytes,name,s.variant==7u?106u:30u,&n);
    if(rc!=IFS_FS_OK)return rc;
    if(!ifs_ffs_name_valid(&s.v,name,n))return IFS_FS_INVALID;
    const IfsFfsDropInModule *native=ifs_ffs_native_read_ops();
    IfsFfsDropInEntry parent=native->root(&s.v),found={0};
    last_read_error=IFS_FS_OK;
    /* Resolve the actual native parent, never interpret a slash-containing
     * leaf as a root filename. Missing/non-directory parents cannot allocate. */
    if(slash!=path) {
        const size_t length=(size_t)(slash-path);
        if(length>=4096u)return IFS_FS_INVALID;
        char *prefix=s.io.allocate(s.io.context,length+1u);
        if(!prefix)return IFS_FS_NO_MEMORY;
        memcpy(prefix,path,length);prefix[length]=0;
        const char *base;uint32_t len;
        rc=path_entry(prefix,&parent,&base,&len);
        s.io.release(s.io.context,prefix);
        if(rc!=IFS_FS_OK)return rc;
        if(parent.type!=IFS_FFS_DIRECTORY)return IFS_FS_INVALID;
    }
    rc=native->lookup(&s.v,&parent,name,n,&found);
    if(!rc)return IFS_FS_EXISTS;
    if(rc!=1)return last_read_error!=IFS_FS_OK?last_read_error:IFS_FS_CORRUPT;
    if(type==IFS_FS_ENTRY_DIRECTORY){
        unsigned depth;
        rc=parent_depth(parent.block,0u,&depth);if(rc)return rc;
    }
    FfsTxn t={.hint=s.growth_hint};FfsPatch *dir,*file;
    if(parent.block!=s.v.root_block) {
        rc=grow_allocated(&t,parent.block);if(rc!=IFS_FS_OK)goto done;
    }
    rc=grow_patch(&t,parent.block,&dir);if(rc!=IFS_FS_OK)goto done;
    if(!bitmap_checksum(dir->now,GROW_WORDS) || bitmap_word(dir->now,0u)!=2u ||
       (parent.block==s.v.root_block ?
        (bitmap_word(dir->now,GROW_WORDS-1u)!=1u || bitmap_word(dir->now,GROW_WORDS-50u)!=UINT32_MAX) :
        (bitmap_word(dir->now,GROW_WORDS-1u)!=2u || bitmap_word(dir->now,1u)!=parent.block))) {
        rc=IFS_FS_CORRUPT;goto done;
    }
    rc=grow_alloc(&t,&file);if(rc!=IFS_FS_OK)goto done;
    const uint32_t bucket=ifs_ffs_name_hash(&s.v,name,n);
    grow_word(file->now,0,2u);grow_word(file->now,1,file->number);
    grow_word(file->now,GROW_WORDS-4u,bitmap_word(dir->now,6u+bucket));
    grow_word(file->now,GROW_WORDS-3u,parent.block);
    /* A user directory is a native T_SHORT/ST_USERDIR hash table. The
     * zeroed allocation has no children, unlike a regular file header. */
    grow_word(file->now,GROW_WORDS-1u,type==IFS_FS_ENTRY_DIRECTORY?2u:(uint32_t)-3);
    const uint32_t base=s.variant==7u?(GROW_BS-184u):(GROW_BS-80u);
    file->now[base]=(uint8_t)n;memcpy(file->now+base+1u,name,n);
    if(s.variant==5u && type==IFS_FS_ENTRY_DIRECTORY) {
        FfsPatch *cache;
        rc=dc_new(&t,file->number,&cache);if(rc)goto done;
        grow_word(file->now,GROW_WORDS-2u,cache->number);
    }
    grow_checksum(file->now,5);file->dirty=1;
    grow_word(dir->now,6u+bucket,file->number);grow_checksum(dir->now,5);dir->dirty=1;
    if(s.variant==5u) {rc=dc_change(&t,file,1);if(rc)goto done;}
    rc=grow_commit(&t);
done:
    grow_release(&t);return rc;
}
static int guarded_grow_create(void *volume,const char *path,uint32_t type)
{
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(grow_create(volume,path,type));
}
/* Walk the existing list chain without staging every unchanged page.
 * Only the header, last occupied page, newly allocated list blocks and
 * data blocks enter the mutation. Each old pointer page is checksummed. */
static int grow_append(void *volume,const IfsFfsDropInEntry *e,
                       uint64_t pos,const void *data,uint32_t len)
{
    int rc=grow_profile(volume);if(rc!=IFS_FS_OK)return rc;
    if(!data || !len || len>65536u || pos!=e->size ||
       pos>UINT32_MAX || len>UINT32_MAX-pos)return IFS_FS_UNSUPPORTED;
    FfsTxn t={.hint=s.growth_hint};FfsPatch *header,*page=NULL;
    rc=grow_allocated(&t,e->block);if(rc!=IFS_FS_OK)goto done;
    rc=grow_patch(&t,e->block,&header);if(rc!=IFS_FS_OK)goto done;
    uint32_t used=(e->size+(uint64_t)GROW_BS-1u)/GROW_BS;
    uint32_t pages=used?(used-1u)/FFS_POINTERS+1u:1u;
    uint32_t number=e->block;
    uint8_t raw[FFS_WRITE_MAX];
    for(uint32_t index=0;index<pages;++index) {
        rc=bitmap_read(number,raw);if(rc!=IFS_FS_OK)goto done;
        uint32_t count=used>index*FFS_POINTERS?used-index*FFS_POINTERS:0u;if(count>FFS_POINTERS)count=FFS_POINTERS;
        if(!bitmap_checksum(raw,GROW_WORDS) || bitmap_word(raw,0)!=(index?16u:2u) ||
           bitmap_word(raw,1)!=number || bitmap_word(raw,2)!=count ||
           bitmap_word(raw,GROW_WORDS-1u)!=(uint32_t)-3 ||
           (index && bitmap_word(raw,GROW_WORDS-3u)!=e->block)) {rc=IFS_FS_CORRUPT;goto done;}
        uint32_t next=bitmap_word(raw,GROW_WORDS-2u);
        if(index+1u==pages) {
            if(next){rc=IFS_FS_CORRUPT;goto done;}
            rc=grow_allocated(&t,number);if(rc!=IFS_FS_OK)goto done;
            rc=grow_patch(&t,number,&page);if(rc!=IFS_FS_OK)goto done;
        } else {
            if(next<s.growth_first || next>=s.v.blocks || next==s.floppy_map ||
               next==number || next==e->block || next==s.v.root_block) {
                rc=IFS_FS_CORRUPT;goto done;
            }
            number=next;
        }
    }
    const uint8_t *src=data;
    while(len) {
        uint32_t logical=(uint32_t)(pos/GROW_BS),skip=(uint32_t)(pos%GROW_BS);
        uint32_t n=GROW_BS-skip;if(n>len)n=len;
        FfsPatch *block;
        if(skip) {
            uint32_t disk;
            if(ifs_ffs_data_block(&s.v,e,logical,&disk)!=0) {rc=IFS_FS_CORRUPT;goto done;}
            rc=grow_allocated(&t,disk);if(rc!=IFS_FS_OK)goto done;
            rc=grow_patch(&t,disk,&block);if(rc!=IFS_FS_OK)goto done;
        } else {
            uint32_t slot=logical%FFS_POINTERS;
            if(logical && !slot) {
                FfsPatch *next;rc=grow_alloc(&t,&next);if(rc!=IFS_FS_OK)goto done;
                grow_word(next->now,0,16u);grow_word(next->now,1,next->number);
                grow_word(next->now,GROW_WORDS-3u,e->block);grow_word(next->now,GROW_WORDS-1u,(uint32_t)-3);
                grow_checksum(next->now,5);
                grow_word(page->now,GROW_WORDS-2u,next->number);grow_checksum(page->now,5);
                page->dirty=1;page=next;
            }
            rc=grow_alloc(&t,&block);if(rc!=IFS_FS_OK)goto done;
            grow_word(page->now,(GROW_WORDS-51u)-slot,block->number);
            grow_word(page->now,2,slot+1u);
            if(!logical)grow_word(header->now,4,block->number);
            grow_checksum(page->now,5);page->dirty=1;
        }
        memcpy(block->now+skip,src,n);block->dirty=1;
        pos+=n;src+=n;len-=n;
    }
    grow_word(header->now,GROW_WORDS-47u,(uint32_t)pos);grow_checksum(header->now,5);
    header->dirty=1;
    if(s.variant==5u) {rc=dc_update(&t,header,0);if(rc)goto done;}
    rc=grow_commit(&t);
done:
    grow_release(&t);return rc;
}

static int write_file(void *volume,const char *path,uint64_t offset,
                      const void *data,uint32_t len){
    IfsFfsDropInEntry e={0};const char *name;uint32_t n;
    if(!live(volume)||(!data&&len))return IFS_FS_INVALID;
    if(s.plan)return IFS_FS_BUSY;
    if((s.io.capabilities&IFS_FS_HOST_READ_ONLY)||
       !(s.io.capabilities&IFS_FS_HOST_EXCLUSIVE)||
       !(s.io.capabilities&IFS_FS_HOST_DURABLE)||
       !s.io.write_at||!s.io.flush)return IFS_FS_ACCESS;
    if(offset>UINT32_MAX||len>UINT32_MAX-offset)return IFS_FS_UNSUPPORTED;
    int r=path_entry(path,&e,&name,&n);
    if(r)return r;
    if(e.type!=IFS_FFS_FILE)return IFS_FS_INVALID;
    if(s.write_fault)return IFS_FS_IO_ERROR;
    if(offset==e.size && len)return grow_append(volume,&e,offset,data,len);
    if(offset>e.size||len>e.size-offset)return IFS_FS_UNSUPPORTED;
    IfsFfsWritableIo io={0};
    io.read=s.v.io;io.write_at=v2_write;io.flush=v2_flush;
    r=ifs_ffs_native_write_ops()->overwrite_existing(&s.v,&e,&io,
        (uint32_t)offset,data,len);
    return r==0?IFS_FS_OK:IFS_FS_IO_ERROR;
}

static int release_block(FfsTxn *t,uint32_t block)
{
    FfsPatch *map;uint32_t word,mask;
    int rc=grow_map(t,block,&map,&word,&mask);if(rc)return rc;
    uint32_t value=bitmap_word(map->now,word);
    if(value&mask)return IFS_FS_CORRUPT;
    grow_word(map->now,word,value|mask);grow_checksum(map->now,0);map->dirty=1;
    --t->allocation_delta;
    if(block<t->hint)t->hint=block;
    return IFS_FS_OK;
}
/* Check each native extension as it is visited. Only retained list blocks
 * need an after-image. Retired lists are released with their data blocks. */
static int shrink_chain(FfsTxn *t,FfsPatch *header,uint32_t size,int removing)
{
    uint32_t used=(uint32_t)((bitmap_word(header->now,GROW_WORDS-47u)+(uint64_t)GROW_BS-1u)/GROW_BS);
    uint32_t keep=(uint32_t)((size+(uint64_t)GROW_BS-1u)/GROW_BS),id=header->number;
    for(unsigned page=0;;page++){
        uint8_t raw[FFS_WRITE_MAX];int rc=bitmap_read(id,raw);if(rc)return rc;
        uint32_t count=used>FFS_POINTERS?FFS_POINTERS:used,left=keep>FFS_POINTERS?FFS_POINTERS:keep;
        if(!bitmap_checksum(raw,GROW_WORDS)||bitmap_word(raw,0)!=(page?16u:2u)||
           bitmap_word(raw,1)!=id||bitmap_word(raw,2)!=count||left>count||
           bitmap_word(raw,GROW_WORDS-1u)!=(uint32_t)-3||(page&&bitmap_word(raw,GROW_WORDS-3u)!=header->number))
            return IFS_FS_CORRUPT;
        uint32_t next=bitmap_word(raw,GROW_WORDS-2u);
        if((used>count)!=!!next)return IFS_FS_CORRUPT;
        for(uint32_t i=left;i<count;i++){
            rc=release_block(t,bitmap_word(raw,(GROW_WORDS-51u)-i));if(rc)return rc;
        }
        if(removing||(page&&!left)){
            rc=release_block(t,id);if(rc)return rc;
        }else if(keep<=FFS_POINTERS){
            FfsPatch *last;rc=grow_patch(t,id,&last);if(rc)return rc;
            for(uint32_t i=left;i<count;i++)grow_word(last->now,(GROW_WORDS-51u)-i,0);
            grow_word(last->now,2,left);grow_word(last->now,GROW_WORDS-2u,0);
            grow_checksum(last->now,5);last->dirty=1;
        }
        used-=count;keep-=left;
        if(!next)break;
        id=next;
    }
    if(!removing){
        if(!size)grow_word(header->now,4,0);
        grow_word(header->now,GROW_WORDS-47u,size);grow_checksum(header->now,5);header->dirty=1;
    }
    return IFS_FS_OK;
}
/* Remove the old hash-chain link without modifying unrelated entries. */
static int unlink_header(FfsTxn *t,FfsPatch *header)
{
    const uint32_t base=s.variant==7u?(GROW_BS-184u):(GROW_BS-80u);
    uint32_t parent=bitmap_word(header->now,GROW_WORDS-3u),n=header->now[base];
    if(!ifs_ffs_name_valid(&s.v,header->now+base+1u,n))return IFS_FS_CORRUPT;
    uint32_t field=6u+ifs_ffs_name_hash(&s.v,header->now+base+1u,n);
    uint32_t prior=parent;
    for(unsigned i=0;i<=IFS_FFS_MAX_DIRECTORY_ENTRIES;i++){
        uint8_t raw[FFS_WRITE_MAX];int rc=bitmap_read(prior,raw);if(rc)return rc;
        if(!bitmap_checksum(raw,GROW_WORDS)||bitmap_word(raw,0)!=2u)return IFS_FS_CORRUPT;
        uint32_t next=bitmap_word(raw,field);
        if(next==header->number){
            FfsPatch *p;rc=grow_patch(t,prior,&p);if(rc)return rc;
            grow_word(p->now,field,bitmap_word(header->now,GROW_WORDS-4u));grow_checksum(p->now,5);
            p->dirty=1;return IFS_FS_OK;
        }
        if(next<2u||next>=s.v.blocks)return IFS_FS_CORRUPT;
        prior=next;field=GROW_WORDS-4u;
    }
    return IFS_FS_CORRUPT;
}
/* LNFS stores the comment directly after the variable length name.
 * Preserve its content and DateStamp when a rename crosses the boundary
 * between the 112-byte NaC area and a separate T_COMMENT block. */
static int lnfs_rename(FfsTxn *t,FfsPatch *h,const uint8_t *name,uint32_t n)
{
    uint8_t *area=h->now+(GROW_BS-184u);
    if(area[0]>106u)return IFS_FS_CORRUPT;
    uint32_t key=bitmap_word(h->now,GROW_WORDS-18u);
    uint8_t data[80];
    FfsPatch *extra=NULL;
    int rc;
    if(key) {
        rc=grow_patch(t,key,&extra);if(rc)return rc;
        if(!bitmap_checksum(extra->now,GROW_WORDS) || bitmap_word(extra->now,0u)!=64u ||
           bitmap_word(extra->now,1u)!=key || bitmap_word(extra->now,2u)!=h->number ||
           extra->now[24]>79u)return IFS_FS_CORRUPT;
        memcpy(data,extra->now+24,1u+extra->now[24]);
    } else {
        const uint32_t at=1u+area[0];
        if(area[at]>79u || at+1u+area[at]>112u)return IFS_FS_CORRUPT;
        memcpy(data,area+at,1u+area[at]);
    }
    memset(area,0,112u);
    area[0]=(uint8_t)n;memcpy(area+1u,name,n);
    if(n+data[0]+2u<=112u) {
        memcpy(area+1u+n,data,1u+data[0]);
        if(key) {rc=release_block(t,key);if(rc)return rc;}
        grow_word(h->now,GROW_WORDS-18u,0u);
    } else if(!key) {
        rc=grow_alloc(t,&extra);if(rc)return rc;
        grow_word(extra->now,0,64u);grow_word(extra->now,1,extra->number);
        grow_word(extra->now,2,h->number);
        memcpy(extra->now+24u,data,1u+data[0]);
        grow_checksum(extra->now,5);extra->dirty=1;
        grow_word(h->now,GROW_WORDS-18u,extra->number);
    }
    return IFS_FS_OK;
}
static int rename_header(FfsTxn *t,FfsPatch *header,const char *path)
{
    int rc;
    if(!path || path[0]!='/' || !path[1] || strstr(path,"//"))return IFS_FS_INVALID;
    const char *slash=strrchr(path,'/');
    const char *leaf=slash+1;
    const size_t bytes=strlen(leaf);
    if(!bytes || bytes>(s.variant==7u?212u:60u) || !strcmp(leaf,".") || !strcmp(leaf,".."))
        return IFS_FS_INVALID;
    uint8_t name[107];uint32_t n;
    rc=utf8_to_latin1(leaf,(uint32_t)bytes,name,s.variant==7u?106u:30u,&n);
    if(rc!=IFS_FS_OK)return rc;
    if(!ifs_ffs_name_valid(&s.v,name,n))return IFS_FS_INVALID;
    const IfsFfsDropInModule *native=ifs_ffs_native_read_ops();
    IfsFfsDropInEntry parent=native->root(&s.v),found={0};
    last_read_error=IFS_FS_OK;
    /* Resolve the actual native parent, never interpret a slash-containing
     * leaf as a root filename. Missing/non-directory parents cannot allocate. */
    if(slash!=path) {
        const size_t length=(size_t)(slash-path);
        if(length>=4096u)return IFS_FS_INVALID;
        char *prefix=s.io.allocate(s.io.context,length+1u);
        if(!prefix)return IFS_FS_NO_MEMORY;
        memcpy(prefix,path,length);prefix[length]=0;
        const char *base;uint32_t len;
        rc=path_entry(prefix,&parent,&base,&len);
        s.io.release(s.io.context,prefix);
        if(rc!=IFS_FS_OK)return rc;
        if(parent.type!=IFS_FFS_DIRECTORY)return IFS_FS_INVALID;
    }
    rc=native->lookup(&s.v,&parent,name,n,&found);
    if(!rc&&found.block!=header->number)return IFS_FS_EXISTS;
    if(rc&&rc!=1)return last_read_error?last_read_error:IFS_FS_CORRUPT;
    if(bitmap_word(header->now,GROW_WORDS-1u)==2u){
        unsigned depth;
        rc=parent_depth(parent.block,header->number,&depth);if(rc)return rc;
        IfsFfsDropInEntry moving={.type=IFS_FFS_DIRECTORY,.block=header->number};
        rc=directory_fits(&moving,depth+1u);if(rc)return rc;
    }
    if((rc=unlink_header(t,header)))return rc;
    FfsPatch *dir;rc=grow_patch(t,parent.block,&dir);if(rc)return rc;
    uint32_t slot=6u+ifs_ffs_name_hash(&s.v,name,n);
    grow_word(header->now,GROW_WORDS-4u,bitmap_word(dir->now,slot));
    grow_word(header->now,GROW_WORDS-3u,parent.block);
    if(s.variant==7u) {
        rc=lnfs_rename(t,header,name,n);if(rc)return rc;
    } else {
        header->now[(GROW_BS-80u)]=(uint8_t)n;
        memset(header->now+(GROW_BS-79u),0,30u);memcpy(header->now+(GROW_BS-79u),name,n);
    }
    grow_checksum(header->now,5);header->dirty=1;
    grow_word(dir->now,slot,header->number);grow_checksum(dir->now,5);dir->dirty=1;
    return IFS_FS_OK;
}

static int release_directory(FfsTxn *t,const FfsPatch *entry)
{
    const uint8_t *raw=entry->old;
    if(bitmap_word(raw,GROW_WORDS-1u)!=2u||bitmap_word(raw,1u)!=entry->number||
       !bitmap_checksum(raw,GROW_WORDS))return IFS_FS_CORRUPT;
    for(unsigned bucket=6;bucket<GROW_WORDS-50u;bucket++)
        if(bitmap_word(raw,bucket))return IFS_FS_BUSY;
    uint32_t key=bitmap_word(raw,GROW_WORDS-2u);
    if(s.variant==5u){
        if(!key)return IFS_FS_CORRUPT;
        for(unsigned hops=0;key;hops++){
            if(hops>IFS_FFS_MAX_DIRECTORY_ENTRIES)return IFS_FS_CORRUPT;
            uint8_t page[FFS_WRITE_MAX];
            int rc=bitmap_read(key,page);if(rc)return rc;
            if(!dc_page(page,key,entry->number)||bitmap_word(page,3u))return IFS_FS_CORRUPT;
            rc=release_block(t,key);if(rc)return rc;
            key=bitmap_word(page,4u);
        }
    }else if(key)return IFS_FS_UNSUPPORTED;
    return release_block(t,entry->number);
}
static int stage_regular(const IfsFfsDropInEntry *e,const char *to,uint32_t size,unsigned op)
{
    FfsTxn t={.hint=s.growth_hint};
    /* One entry per bitmap plus header, retained list and hash edits. */
    t.capacity=(s.v.blocks-2u+GROW_BITS-1u)/GROW_BITS+12u;
    t.p=s.io.allocate(s.io.context,(size_t)t.capacity*sizeof(*t.p));
    if(!t.p)return IFS_FS_NO_MEMORY;
    FfsPatch *file;
    int rc=grow_patch(&t,e->block,&file);
    if(!rc&&op==IFS_FS_CORE_RENAME)rc=rename_header(&t,file,to);
    if(!rc&&op==IFS_FS_CORE_REMOVE)rc=unlink_header(&t,file);
    if(!rc&&op==IFS_FS_CORE_REMOVE&&s.variant==7u&&bitmap_word(file->now,GROW_WORDS-18u))
        rc=release_block(&t,bitmap_word(file->now,GROW_WORDS-18u));
    if(!rc&&op!=IFS_FS_CORE_RENAME){
        if(e->type==IFS_FFS_DIRECTORY)rc=release_directory(&t,file);
        else rc=shrink_chain(&t,file,size,op==IFS_FS_CORE_REMOVE);
    }
    if(!rc && s.variant==5u)rc=dc_update(&t,file,op==IFS_FS_CORE_REMOVE);
    if(!rc)rc=grow_commit(&t);
    grow_release(&t);s.io.release(s.io.context,t.p);
    return rc;
}
static int ffs_edit(void *volume,const char *path,const char *to,uint64_t size,unsigned op)
{
    if(s.plan)return IFS_FS_BUSY;
    int rc=grow_profile(volume);if(rc)return rc;
    IfsFfsDropInEntry e={0};const char *name;uint32_t n;
    rc=path_entry(path,&e,&name,&n);if(rc)return rc;
    if(e.block==s.v.root_block)return IFS_FS_INVALID;
    if(e.type==IFS_FFS_DIRECTORY){
        if(op==IFS_FS_CORE_TRUNCATE)return IFS_FS_INVALID;
    }else if(e.type!=IFS_FFS_FILE)return IFS_FS_UNSUPPORTED;
    if(size>UINT32_MAX||size>s.io.volume_bytes)return IFS_FS_NO_SPACE;
    uint64_t errors=0;rc=integrity_check(volume,0,&errors);
    if(rc||errors)return rc?rc:IFS_FS_CORRUPT;
    if(op==IFS_FS_CORE_TRUNCATE&&size>=e.size){
        if(size==e.size)return IFS_FS_OK;
        uint8_t *zeros=s.io.allocate(s.io.context,65536u);if(!zeros)return IFS_FS_NO_MEMORY;
        memset(zeros,0,65536u);uint32_t original=e.size;
        while(e.size<size){
            uint32_t step=size-e.size>65536u?65536u:(uint32_t)size-e.size;
            rc=grow_append(volume,&e,e.size,zeros,step);if(rc)break;
            e.size+=step;
        }
        s.io.release(s.io.context,zeros);
        if(rc&&e.size!=original&&stage_regular(&e,NULL,original,IFS_FS_CORE_TRUNCATE)){
            s.write_fault=1;return IFS_FS_IO_ERROR;
        }
        return rc;
    }
    return stage_regular(&e,to,(uint32_t)size,op);
}
static int edit_file(void *h,const char *p,const char *to,uint64_t n,unsigned op)
{
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(ffs_edit(h,p,to,n,op));
}

static int remove_regular(void *h,const char *p)
{return edit_file(h,p,NULL,0,IFS_FS_CORE_REMOVE);}
static int rename_regular(void *h,const char *p,const char *to)
{return edit_file(h,p,to,0,IFS_FS_CORE_RENAME);}
static int truncate_regular(void *h,const char *p,uint64_t bytes)
{return edit_file(h,p,NULL,bytes,IFS_FS_CORE_TRUNCATE);}

static int guarded_write_file(void *volume,const char *path,uint64_t offset,
                      const void *data,uint32_t len)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(write_file(volume,path,offset,data,len));
}

#endif /* !IFS_FFS_FIRMWARE_BUILD */

/* V2 volume inquiry uses the mounted native reader. */
static int v2_query_volume(void *volume,IfsFsVolumeInfoV2 *info){
    if(!live(volume)||!info||info->structure_bytes<sizeof(*info))
        return IFS_FS_INVALID;
    info->variant=s.variant;
    info->block_bytes=s.v.io.block_bytes;
    info->max_name_bytes=s.variant==7u?212u:60u;
    info->total_bytes=s.v.io.volume_bytes;
    return measured_free_bytes(&info->free_bytes);
}
static int guarded_v2_query_volume(void *volume,IfsFsVolumeInfoV2 *info)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(v2_query_volume(volume,info));
}

/* Flush through the actual mounted provider's host, not an external
 * filesystem utility. Read-only mounts have no outstanding dirty buffers. */
static int v2_sync_volume(void *volume){
    if(!live(volume))return IFS_FS_INVALID;
    if(s.io.capabilities&IFS_FS_HOST_READ_ONLY)return IFS_FS_OK;
    if(!(s.io.capabilities&IFS_FS_HOST_EXCLUSIVE) || !s.io.write_at || !s.io.flush)
        return IFS_FS_ACCESS;
    return s.io.flush(s.io.context)==0 ? IFS_FS_OK : IFS_FS_IO_ERROR;
}
static int guarded_v2_sync_volume(void *volume)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(v2_sync_volume(volume));
}

/* One direct V2 CORE/VOLUME contract. Never claim unqualified repair,
 * allocation mutation or DEFRAG callbacks. */
/* Source-owned, read-only Common V2 per-file extent enumeration.
 * A page is fully verified before exposing any returned extent; never
 * infer an allocation from a short or corrupt file-extension chain.
 * Hosted relocation uses the separately qualified native redo protocol. */
static int map_file(void *volume,const char *path,uint64_t first,
                    IfsFsExtentV2 *out,uint32_t capacity,uint32_t *written)
{
    IfsFfsDropInEntry file={0};
    const char *basename=NULL;
    uint32_t name_length=0u,physical[64];
    uint64_t total,count;
    int rc;
    if(!live(volume)||!path||!out||!written||!capacity||capacity>64u)
        return IFS_FS_INVALID;
    *written=0u;
    last_read_error=IFS_FS_OK;
    rc=path_entry(path,&file,&basename,&name_length);
    if(rc)return rc;
    if(file.type!=IFS_FFS_FILE || !s.v.io.block_bytes)
        return IFS_FS_UNSUPPORTED;
    total=((uint64_t)file.size+s.v.io.block_bytes-1u)/s.v.io.block_bytes;
    if(first>=total)return IFS_FS_END;
    count=total-first;
    if(count>capacity)count=capacity;
    /* Resolve a whole page with a single native extension-chain walk.
     * Restarting at the file header for each block was quadratic in
     * the number of continuation pages for large fragmented files. */
    if(ifs_ffs_data_blocks(&s.v,&file,(uint32_t)first,(uint32_t)count,physical)!=0)
        return last_read_error!=IFS_FS_OK?last_read_error:IFS_FS_CORRUPT;
    for(uint64_t i=0u;i<count;++i) {
        uint64_t offset=(uint64_t)physical[i]*s.v.io.block_bytes;
        if(offset>=s.v.io.volume_bytes ||
           s.v.io.block_bytes>s.v.io.volume_bytes-offset)
            return IFS_FS_CORRUPT;
        for(uint64_t j=0u;j<i;++j)
            if(physical[i]==physical[j])return IFS_FS_CORRUPT;
    }
    for(uint64_t i=0u;i<count;++i) {
        uint64_t logical=(first+i)*s.v.io.block_bytes;
        uint64_t remaining=file.size-logical;
        out[i].logical_offset=logical;
        out[i].physical_offset=(uint64_t)physical[i]*s.v.io.block_bytes;
        out[i].length=remaining<s.v.io.block_bytes?
                      remaining:s.v.io.block_bytes;
        out[i].flags=0u;out[i].reserved=0u;
    }
    *written=(uint32_t)count;
    return IFS_FS_OK;
}
static int guarded_map_file(void *volume,const char *path,uint64_t first,
                    IfsFsExtentV2 *out,uint32_t capacity,uint32_t *written)
{
    if (written) *written=0u;
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(map_file(volume,path,first,out,capacity,written));
}

#if !defined(IFS_FFS_FIRMWARE_BUILD)
static int guarded_relocation_plan(void *,const char *,uint32_t,void **);
static void guarded_release_relocation_plan(void *,void *);
static int guarded_relocation_execute(void *,void *,uint64_t *);
static int guarded_relocation_verify(void *,void *);
static int guarded_relocation_recover(void *,uint32_t,uint64_t *);
#endif
static const IfsFsDefragOpsV2 defrag_map_ops={
    .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsDefragOpsV2),
             IFS_FS_GROUP_DEFRAG,0u,IFS_FS_DEFRAG_MAP
#if !defined(IFS_FFS_FIRMWARE_BUILD)
             |IFS_FS_DEFRAG_PLAN|IFS_FS_DEFRAG_EXECUTE|IFS_FS_DEFRAG_VERIFY|IFS_FS_DEFRAG_RECOVER
#endif
    },
    .map=guarded_map_file
#if !defined(IFS_FFS_FIRMWARE_BUILD)
    ,.plan=guarded_relocation_plan,.release_plan=guarded_release_relocation_plan
    ,.execute=guarded_relocation_execute,.verify=guarded_relocation_verify,.recover=guarded_relocation_recover
#endif
};
#include "filesystem_identity_v2.h"

static int identify_format_v2(const IfsFsHostRuntimeV2 *h)
{
    uint8_t b[4];
    int rc = ifs_id_read(h, 0u, b, sizeof b);
    if (rc) return rc;
    return ifs_id_bytes(b, "DOS", 3) && b[3] <= 7u && (b[3] & 1u) ? IFS_FS_OK : IFS_FS_NOT_FOUND;
}

static const IfsFsIdentityCoreV2 core={
    {
        .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsIdentityCoreV2),
                 IFS_FS_GROUP_CORE,0u,
                 IFS_FS_CORE_PROBE|IFS_FS_CORE_MOUNT|IFS_FS_CORE_STAT|
                 #if defined(IFS_FFS_FIRMWARE_BUILD)
                 IFS_FS_CORE_LIST|IFS_FS_CORE_READ},
#else
                 IFS_FS_CORE_LIST|IFS_FS_CORE_READ|IFS_FS_CORE_WRITE|IFS_FS_CORE_CREATE|
                 IFS_FS_CORE_REMOVE|IFS_FS_CORE_RENAME|IFS_FS_CORE_TRUNCATE},
#endif
        .probe=guarded_probe,.mount=guarded_mount,.unmount=guarded_unmount,
        .stat=guarded_stat_path,.directory_entry=guarded_nth,.read=guarded_read_file
#if !defined(IFS_FFS_FIRMWARE_BUILD)
        ,.write=guarded_write_file,.create=guarded_grow_create,
          .remove=remove_regular,.rename=rename_regular,.truncate=truncate_regular
#endif
    },
    IFS_FS_IDENTITY_TAG_V2, identify_format_v2
};
#if !defined(IFS_FFS_FIRMWARE_BUILD)
/* DOS1/DOS3/DOS5/DOS7 empty-volume formatter. The FFS provider owns all disk structures;
 * callers supply only a verified, exclusive Common V2 host. The bitmap
 * geometry is the same as the repository's original FFS fixture codec.
 * Publish the boot identity last, after root and allocation metadata. */
enum { FORMAT_DIRECT_MAPS=25u };

static void format_word(uint8_t *b,uint32_t index,uint32_t value)
{
    uint8_t *p=b+index*4u;
    p[0]=(uint8_t)(value>>24);p[1]=(uint8_t)(value>>16);
    p[2]=(uint8_t)(value>>8);p[3]=(uint8_t)value;
}
static uint32_t format_read_word(const uint8_t *b,uint32_t index)
{
    const uint8_t *p=b+index*4u;
    return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|
           ((uint32_t)p[2]<<8)|p[3];
}
static void format_checksum(uint8_t *b,uint32_t field,uint32_t words)
{
    uint32_t sum=0u;
    format_word(b,field,0u);
    for(uint32_t i=0u;i<words;++i)sum+=format_read_word(b,i);
    format_word(b,field,0u-sum);
}
static uint32_t format_metadata_block(uint32_t ordinal,uint32_t root)
{
    const uint32_t block=ordinal+2u;
    return block>=root?block+1u:block;
}
static int format_classic(const IfsFsHostRuntimeV2 *h,uint32_t bs,uint32_t variant,
                       const char *label,uint32_t flags)
{
    if(!host_ok(h))return IFS_FS_INVALID;
    if((h->capabilities&IFS_FS_HOST_READ_ONLY) ||
       !(h->capabilities&IFS_FS_HOST_EXCLUSIVE) ||
       !(h->capabilities&IFS_FS_HOST_DURABLE))return IFS_FS_ACCESS;
    if(s.mounted)return IFS_FS_BUSY;
    if((variant!=0u && variant!=1u && variant!=3u && variant!=5u && variant!=7u) || flags ||
       (bs!=512u && bs!=4096u))
        return IFS_FS_UNSUPPORTED;
    const uint32_t words=bs/4u;
    const uint32_t extension_maps=words-1u,map_bits=extension_maps*32u;
    if(h->volume_bytes%bs)return IFS_FS_UNSUPPORTED;
    const uint64_t count=h->volume_bytes/bs;
    /* A new filesystem uses the device's logical block size. The first
     * two filesystem blocks remain reserved, including the 1 KiB Amiga
     * boot record. Older small-block media are detected independently. */
    if(h->volume_bytes<UINT64_C(524288) || h->volume_bytes>(UINT64_C(2048)<<20) ||
       count>4194304u)return IFS_FS_UNSUPPORTED;
    const uint32_t blocks=(uint32_t)count;
    const uint32_t root=(blocks+1u)/2u;
    const uint32_t maps=(blocks-2u+map_bits-1u)/map_bits;
    const uint32_t extensions=maps>FORMAT_DIRECT_MAPS?
        (maps-FORMAT_DIRECT_MAPS+extension_maps-1u)/extension_maps:0u;
    const uint32_t last=format_metadata_block(maps+extensions+(variant==5u)-1u,root);
    if(last>=blocks)return IFS_FS_UNSUPPORTED;
    uint8_t name[31]={0};
    uint32_t name_bytes=0u;
    if(label && *label) {
        const size_t bytes=strlen(label);
        if(bytes>60u || utf8_to_latin1(label,(uint32_t)bytes,name,30u,&name_bytes)!=IFS_FS_OK)
            return IFS_FS_INVALID;
        for(uint32_t i=0u;i<name_bytes;++i)
            if(name[i]<32u || name[i]==':')return IFS_FS_INVALID;
    } else { memcpy(name,"Untitled",8u);name_bytes=8u; }

    uint8_t boot[2u*FFS_WRITE_MAX]={0},block[FFS_WRITE_MAX]={0};
    int rc=ifs_fs_host_write_bytes_v2(h,0u,boot,2u*bs);
    if(rc!=IFS_FS_OK)return rc;
    if(h->flush(h->context)!=0)return IFS_FS_IO_ERROR;

    /* AFFS bitmap bits enumerate disk blocks beginning at block two:
     * one means free, zero means allocated or outside the volume. */
    for(uint32_t i=0u;i<maps;++i) {
        memset(block,0,bs);
        for(uint32_t word=0u;word<(words-1u);++word) {
            uint32_t value=0u;
            for(uint32_t bit=0u;bit<32u;++bit) {
                const uint32_t disk=2u+i*map_bits+word*32u+bit;
                if(disk<blocks && disk>last && disk!=root)
                    value|=UINT32_C(1)<<bit;
            }
            format_word(block,word+1u,value);
        }
        format_checksum(block,0u,words);
        rc=ifs_fs_host_write_bytes_v2(h,
            (uint64_t)format_metadata_block(i,root)*bs,
            block,bs);
        if(rc!=IFS_FS_OK)return rc;
    }
    /* Each extension holds bitmap pointers plus its next extension.
     * No checksum occupies a bitmap-extension pointer slot. */
    for(uint32_t i=0u;i<extensions;++i) {
        memset(block,0,bs);
        const uint32_t start=FORMAT_DIRECT_MAPS+i*extension_maps;
        for(uint32_t j=0u;j<extension_maps && start+j<maps;++j)
            format_word(block,j,format_metadata_block(start+j,root));
        if(i+1u<extensions)
            format_word(block,(words-1u),format_metadata_block(maps+i+1u,root));
        rc=ifs_fs_host_write_bytes_v2(h,
            (uint64_t)format_metadata_block(maps+i,root)*bs,
            block,bs);
        if(rc!=IFS_FS_OK)return rc;
    }
    if(variant==5u) {
        memset(block,0,bs);format_word(block,0u,33u);
        format_word(block,1u,last);format_word(block,2u,root);
        format_checksum(block,5u,words);
        rc=ifs_fs_host_write_bytes_v2(h,(uint64_t)last*bs,block,bs);
        if(rc)return rc;
    }
    memset(block,0,bs);
    if(variant==5u)format_word(block,(words-2u),last);
    format_word(block,0u,2u); /* primary header type */
    format_word(block,3u,words-56u); /* directory hash buckets */
    format_word(block,(words-50u),UINT32_MAX); /* valid allocation bitmap */
    for(uint32_t i=0u;i<maps && i<FORMAT_DIRECT_MAPS;++i)
        format_word(block,(words-49u)+i,format_metadata_block(i,root));
    if(extensions)format_word(block,(words-24u),format_metadata_block(maps,root));
    if(variant==7u) {
        format_word(block,(words-11u),maps+extensions+1u);
        format_word(block,(words-4u),UINT32_C(0x444f5307));
    }
    block[bs-80u]=(uint8_t)name_bytes;
    memcpy(block+(bs-79u),name,name_bytes);
    format_word(block,(words-1u),1u); /* root secondary type */
    format_checksum(block,5u,words);
    rc=ifs_fs_host_write_bytes_v2(h,(uint64_t)root*bs,block,bs);
    if(rc!=IFS_FS_OK)return rc;
    if(h->flush(h->context)!=0)return IFS_FS_IO_ERROR;

    memcpy(boot,"DOS",3u);boot[3]=(uint8_t)(variant?variant:1u);
    format_word(boot,2u,root);
    /* Amiga boot blocks use end-around-carry addition, unlike the
     * ordinary metadata block checksum. */
    uint32_t sum=0u;
    for(uint32_t i=0u;i<256u;++i) {
        const uint32_t word=format_read_word(boot,i);
        const uint32_t next=sum+word;
        sum=next+(next<sum?1u:0u);
    }
    format_word(boot,1u,~sum);
    /* Write the second boot block before making the signature visible. */
    rc=ifs_fs_host_write_bytes_v2(h,bs,boot+bs,bs);
    if(rc!=IFS_FS_OK)return rc;
    rc=ifs_fs_host_write_bytes_v2(h,0u,boot,bs);
    if(rc!=IFS_FS_OK)return rc;
    if(h->flush(h->context)!=0) {
        memset(boot,0,2u*bs);
        (void)ifs_fs_host_write_bytes_v2(h,0u,boot,2u*bs);
        (void)h->flush(h->context);
        return IFS_FS_IO_ERROR;
    }
    uint32_t observed=0u;
    rc=probe(h,&observed);
    return rc!=IFS_FS_OK?rc:observed==boot[3]?IFS_FS_OK:IFS_FS_CORRUPT;
}
static int guarded_format_classic(const IfsFsHostRuntimeV2 *h,uint32_t variant,
                       const char *label,uint32_t flags)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    if(!host_ok(h))return v2_leave_operation(IFS_FS_INVALID);
    IfsFsHostRuntimeV2 aligned;
    transfer_view(&aligned,h);
    /* Use the original logical sector for on-disk geometry even if
     * transfer_view widened physical writes for a 512e device. */
    return v2_leave_operation(format_classic(&aligned,h->logical_sector_bytes,variant,label,flags));
}

#endif /* hosted format */

/* Native label bytes are Latin-1; the V2 name is UTF-8. Preserve the
 * precise host failure and never emit a truncated multibyte sequence. */
static int volume_label(void *handle,char *out,uint32_t capacity,uint32_t *bytes)
{
    if (!bytes) return IFS_FS_INVALID;
    *bytes=0u;
    if (!out || !capacity) return IFS_FS_INVALID;
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    if (!live(handle)) return v2_leave_operation(IFS_FS_INVALID);
    last_read_error=IFS_FS_OK;
    uint8_t raw[30];
    uint32_t length=0;
    if (ifs_ffs_volume_label(&s.v,raw,&length)!=0)
        return v2_leave_operation(last_read_error!=IFS_FS_OK?last_read_error:IFS_FS_CORRUPT);
    return v2_leave_operation(convert_name(raw,length,out,capacity,bytes));
}
#if !defined(IFS_FFS_FIRMWARE_BUILD)
/* Check all native allocations, including DCFS caches and LNFS comments. */
typedef struct {
    uint8_t *owners;
    uint8_t *cached;
    int status;
} FfsIntegrity;
static int integrity_claim(void *opaque,uint32_t block)
{
    FfsIntegrity *c=opaque;
    if(s.io.cancelled && s.io.cancelled(s.io.context)) {
        c->status=IFS_FS_BUSY;return -1;
    }
    if(block<2u || block>=s.v.blocks) {
        c->status=IFS_FS_CORRUPT;return -1;
    }
    const uint8_t mask=(uint8_t)(1u<<(block%8u));
    if(c->owners[block/8u]&mask) {
        c->status=IFS_FS_CORRUPT;return -1;
    }
    c->owners[block/8u]|=mask;
    return 0;
}
/* Validate cache ownership and the complete record set without
 * assuming the same iteration order in the cache and the hash table. */
static int dc_verify(FfsIntegrity *c,uint32_t dir,uint32_t *entries)
{
    uint8_t b[FFS_WRITE_MAX],h[FFS_WRITE_MAX],expected[80];
    if(!editable_blocks())return IFS_FS_UNSUPPORTED;
    int rc=bitmap_read(dir,b);if(rc)return rc;
    uint32_t key=bitmap_word(b,GROW_WORDS-2u);
    if(!key)return IFS_FS_CORRUPT;
    while(key) {
        if(integrity_claim(c,key))return c->status;
        rc=bitmap_read(key,b);if(rc)return rc;
        if(!dc_page(b,key,dir))return IFS_FS_CORRUPT;
        uint32_t at=24;
        for(uint32_t j=0;j<bitmap_word(b,3u);++j) {
            uint32_t size=dc_length(b,at),length;
            if(!size || ++*entries>IFS_FFS_MAX_DIRECTORY_ENTRIES)return IFS_FS_CORRUPT;
            uint32_t child=bitmap_word(b+at,0);
            if(child<2u || child>=s.v.blocks || child==dir ||
               (c->cached[child/8u]&(1u<<(child%8u))))return IFS_FS_CORRUPT;
            rc=bitmap_read(child,h);if(rc)return rc;
            if(bitmap_word(h,1u)!=child || bitmap_word(h,GROW_WORDS-3u)!=dir ||
               dc_record(expected,h,&length)!=IFS_FS_OK || length!=size ||
               memcmp(b+at,expected,25u+expected[23]+expected[24u+expected[23]]))
                return IFS_FS_CORRUPT;
            c->cached[child/8u]|=(uint8_t)(1u<<(child%8u));
            at+=size;
        }
        key=bitmap_word(b,4u);
    }
    return IFS_FS_OK;
}
static int integrity_directory(FfsIntegrity *c,const IfsFfsDropInEntry *dir,
                               unsigned depth)
{
    if(depth>64u)return IFS_FS_UNSUPPORTED;
    uint32_t remaining=0u;
    if(s.variant==5u) {
        int rc=dc_verify(c,dir->block,&remaining);if(rc)return rc;
    }
    IfsFfsDropInDirCursor cursor={0};
    for(;;) {
        IfsFfsDropInEntry child={0};uint8_t name[107];
        if(s.io.cancelled && s.io.cancelled(s.io.context))return IFS_FS_BUSY;
        last_read_error=IFS_FS_OK;
        int rc=ifs_ffs_enumerate(&s.v,dir,&cursor,&child,name,sizeof(name));
        if(rc==1)return remaining?IFS_FS_CORRUPT:IFS_FS_OK;
        if(rc)return last_read_error!=IFS_FS_OK?last_read_error:IFS_FS_CORRUPT;
        if(integrity_claim(c,child.block))return c->status;
        if(s.variant==5u) {
            if(!remaining || !(c->cached[child.block/8u]&(1u<<(child.block%8u))))
                return IFS_FS_CORRUPT;
            --remaining;
        }
        if(s.variant==7u) {
            uint8_t pointer[4];
            const uint64_t off=((uint64_t)child.block+1u)*s.v.io.block_bytes-72u;
            rc=ifs_fs_host_read_bytes_v2(&s.io,off,pointer,sizeof(pointer));
            if(rc)return rc;
            uint32_t extra=bitmap_word(pointer,0u);
            if(extra && integrity_claim(c,extra))return c->status;
        }
        if(child.type==IFS_FFS_DIRECTORY) {
            rc=integrity_directory(c,&child,depth+1u);
            if(rc!=IFS_FS_OK)return rc;
        } else {
            last_read_error=IFS_FS_OK;
            if(ifs_ffs_visit_file_blocks(&s.v,&child,integrity_claim,c))
                return c->status!=IFS_FS_OK?c->status:
                       last_read_error!=IFS_FS_OK?last_read_error:IFS_FS_CORRUPT;
        }
    }
}
static int integrity_check(void *volume,uint32_t flags,uint64_t *errors)
{
    if(!errors)return IFS_FS_INVALID;
    *errors=0u;
    if(!live(volume))return IFS_FS_INVALID;
    if(flags || (s.variant!=1u && s.variant!=3u && s.variant!=5u && s.variant!=7u))return IFS_FS_UNSUPPORTED;
    if(s.write_fault)return IFS_FS_IO_ERROR;
    const uint32_t bs=s.v.io.block_bytes,words=bs/4u,bits=(words-1u)*32u;
    const uint64_t span=(uint64_t)s.v.blocks-2u;
    const uint64_t maps=(span+bits-1u)/bits;
    const uint64_t owner_bytes=((uint64_t)s.v.blocks+7u)/8u;
    if(!maps || maps>SIZE_MAX/sizeof(uint32_t) || owner_bytes>SIZE_MAX)
        return IFS_FS_NO_MEMORY;
    uint32_t *keys=s.io.allocate(s.io.context,(size_t)maps*sizeof(*keys));
    uint8_t *owners=s.io.allocate(s.io.context,(size_t)owner_bytes);
    uint8_t *cached=s.variant==5u?s.io.allocate(s.io.context,(size_t)owner_bytes):NULL;
    uint8_t *map=s.io.allocate(s.io.context,bs);
    int rc=IFS_FS_NO_MEMORY;
    if(!keys || !owners || !map || (s.variant==5u && !cached))goto done;
    if(cached)memset(cached,0,(size_t)owner_bytes);
    memset(owners,0,(size_t)owner_bytes);
    uint64_t free_bytes=0u;
    rc=scan_free_bytes(&free_bytes,keys,owners);
    if(rc!=IFS_FS_OK)goto done;
    FfsIntegrity state={owners,cached,IFS_FS_OK};
    const IfsFfsDropInEntry root=ifs_ffs_native_read_ops()->root(&s.v);
    rc=integrity_directory(&state,&root,0u);
    if(rc!=IFS_FS_OK)goto done;
    /* Match ownership against the real allocation bits, not just counts.
     * A referenced free block or an allocated unreachable block is corrupt. */
    for(uint64_t i=0u;i<maps;++i) {
        if(s.io.cancelled && s.io.cancelled(s.io.context)){rc=IFS_FS_BUSY;goto done;}
        rc=bitmap_read(keys[i],map);
        if(rc!=IFS_FS_OK)goto done;
        if(!bitmap_checksum(map,words)){rc=IFS_FS_CORRUPT;goto done;}
        const uint64_t start=i*bits;
        const uint32_t valid=(uint32_t)(span-start<bits?span-start:bits);
        for(uint32_t bit=0u;bit<valid;++bit) {
            const uint32_t block=(uint32_t)(2u+start+bit);
            const int owned=(owners[block/8u]&(1u<<(block%8u)))!=0u;
            const int is_free=(bitmap_word(map,1u+bit/32u)&(UINT32_C(1)<<(bit%32u)))!=0u;
            if(owned==is_free){rc=IFS_FS_CORRUPT;goto done;}
        }
    }
    rc=IFS_FS_OK;
done:
    if(map)s.io.release(s.io.context,map);
    if(cached)s.io.release(s.io.context,cached);
    if(owners)s.io.release(s.io.context,owners);
    if(keys)s.io.release(s.io.context,keys);
    if(rc==IFS_FS_CORRUPT)*errors=1u;
    return rc;
}
static int guarded_integrity_check(void *volume,uint32_t flags,uint64_t *errors)
{
    if(errors)*errors=0u;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(integrity_check(volume,flags,errors));
}

/* Planning reserves disjoint data runs, growth gaps and replacement
 * T_LIST pages without changing any on-disk allocation bit. */
typedef struct {
    uint32_t header,source_first,destination,blocks,reserve,lists;
    uint32_t bytes,digest;
    int relocate;
} FfsRelocationEntry;
struct FfsRelocationPlan {
    uintptr_t generation;
    uint32_t policy;
    int executed;
    size_t count,capacity;
    FfsRelocationEntry *entries;
};
typedef struct {
    FfsRelocationPlan *plan;
    uint8_t *free;
} FfsPlanner;
static void free_relocation_plan(FfsRelocationPlan *plan)
{
    if(!plan)return;
    if(plan->entries)s.io.release(s.io.context,plan->entries);
    s.io.release(s.io.context,plan);
}
static int planner_free(const FfsPlanner *p,uint32_t block)
{
    return (p->free[block/8u]&(1u<<(block%8u)))!=0u;
}
static void planner_take(FfsPlanner *p,uint32_t first,uint32_t count)
{
    for(uint32_t i=0u;i<count;++i) {
        const uint32_t block=first+i;
        p->free[block/8u]&=(uint8_t)~(1u<<(block%8u));
    }
}
static int planner_run(FfsPlanner *p,uint32_t count,uint32_t *first)
{
    uint32_t start=2u,run=0u;
    for(uint32_t block=2u;block<s.v.blocks;++block) {
        if(!(block%4096u) && s.io.cancelled && s.io.cancelled(s.io.context))
            return IFS_FS_BUSY;
        if(planner_free(p,block)) {
            if(!run)start=block;
            if(++run==count){*first=start;return IFS_FS_OK;}
        } else run=0u;
    }
    return IFS_FS_NO_SPACE;
}
static int planner_append(FfsPlanner *p,FfsRelocationEntry entry)
{
    FfsRelocationPlan *plan=p->plan;
    if(plan->count==plan->capacity) {
        const size_t next=plan->capacity?plan->capacity*2u:32u;
        if(next<=plan->capacity || next>SIZE_MAX/sizeof(*plan->entries))
            return IFS_FS_NO_MEMORY;
        FfsRelocationEntry *entries=s.io.allocate(s.io.context,next*sizeof(*entries));
        if(!entries)return IFS_FS_NO_MEMORY;
        if(plan->count)memcpy(entries,plan->entries,plan->count*sizeof(*entries));
        if(plan->entries)s.io.release(s.io.context,plan->entries);
        plan->entries=entries;plan->capacity=next;
    }
    plan->entries[plan->count++]=entry;
    return IFS_FS_OK;
}
static int planner_file(FfsPlanner *p,const IfsFfsDropInEntry *file)
{
    uint32_t first=0u,blocks=0u;
    int packed=0;
    last_read_error=IFS_FS_OK;
    if(ifs_ffs_file_layout(&s.v,file,&first,&blocks,&packed))
        return last_read_error!=IFS_FS_OK?last_read_error:IFS_FS_CORRUPT;
    if(!blocks)return IFS_FS_OK;
    const uint32_t reserve=p->plan->policy?(blocks/10u+(blocks%10u!=0u)):0u;
    if(blocks>UINT32_MAX-reserve)return IFS_FS_NO_SPACE;
    uint32_t destination=first;
    /* Preserve a file already satisfying the policy, but reserve the
     * adjacent gap in the private planning bitmap so later files cannot
     * overlap it. The native allocation bitmap is never modified here. */
    int retain=packed;
    if(retain && reserve) {
        const uint64_t end=(uint64_t)first+blocks;
        if(end>s.v.blocks || reserve>s.v.blocks-end)retain=0;
        else for(uint32_t j=0u;j<reserve;++j)
            if(!planner_free(p,(uint32_t)end+j)){retain=0;break;}
    }
    if(retain) {
        if(reserve)planner_take(p,first+blocks,reserve);
    } else {
        int rc=planner_run(p,blocks+reserve,&destination);
        if(rc!=IFS_FS_OK)return rc;
        planner_take(p,destination,blocks+reserve);
    }
    return planner_append(p,(FfsRelocationEntry){
        .header=file->block,.source_first=first,.destination=destination,
        .blocks=blocks,.reserve=reserve,.bytes=file->size,.relocate=!retain});
}
static int planner_directory(FfsPlanner *p,const IfsFfsDropInEntry *dir,
                              unsigned depth)
{
    if(depth>64u)return IFS_FS_UNSUPPORTED;
    IfsFfsDropInDirCursor cursor={0};
    for(;;) {
        IfsFfsDropInEntry child={0};uint8_t name[107];
        if(s.io.cancelled && s.io.cancelled(s.io.context))return IFS_FS_BUSY;
        last_read_error=IFS_FS_OK;
        int rc=ifs_ffs_enumerate(&s.v,dir,&cursor,&child,name,sizeof(name));
        if(rc==1)return IFS_FS_OK;
        if(rc)return last_read_error!=IFS_FS_OK?last_read_error:IFS_FS_CORRUPT;
        rc=child.type==IFS_FFS_DIRECTORY?planner_directory(p,&child,depth+1u):
            planner_file(p,&child);
        if(rc!=IFS_FS_OK)return rc;
    }
}
static int relocation_plan(void *volume,const char *path,uint32_t policy,void **out)
{
    if(!out)return IFS_FS_INVALID;
    *out=NULL;
    if(!live(volume) || !path || (policy!=0u && policy!=10u))return IFS_FS_INVALID;
    if(s.plan)return IFS_FS_BUSY;
    if(!relocation_geometry(&s.io)||!editable_blocks())return IFS_FS_UNSUPPORTED;
    if(s.floppy_map || s.io.logical_sector_bytes==4096u) {
        uint8_t marker[512];int pending=0;
        int checked=relocation_marker(marker,&pending);
        if(checked!=IFS_FS_OK || pending)return pending?IFS_FS_BUSY:checked;
    }
    uint64_t errors=0u;
    int rc=integrity_check(volume,0u,&errors);
    if(rc!=IFS_FS_OK)return rc;
    IfsFfsDropInEntry target={0};const char *name;uint32_t length;
    last_read_error=IFS_FS_OK;
    rc=path_entry(path,&target,&name,&length);
    if(rc!=IFS_FS_OK)return rc;
    const uint32_t bs=s.v.io.block_bytes,words=bs/4u,bits=(words-1u)*32u;
    const uint64_t span=(uint64_t)s.v.blocks-2u,maps=(span+bits-1u)/bits;
    const uint64_t bitmap_bytes=((uint64_t)s.v.blocks+7u)/8u;
    if(!maps || maps>SIZE_MAX/sizeof(uint32_t) || bitmap_bytes>SIZE_MAX)
        return IFS_FS_NO_MEMORY;
    uint32_t *keys=s.io.allocate(s.io.context,(size_t)maps*sizeof(*keys));
    uint8_t *bitmap=s.io.allocate(s.io.context,(size_t)bitmap_bytes);
    uint8_t *page=s.io.allocate(s.io.context,bs);
    FfsRelocationPlan *plan=s.io.allocate(s.io.context,sizeof(*plan));
    if(plan)*plan=(FfsRelocationPlan){.generation=s.generation,.policy=policy};
    rc=IFS_FS_NO_MEMORY;
    if(!keys || !bitmap || !page || !plan)goto done;
    memset(bitmap,0,(size_t)bitmap_bytes);
    uint64_t free_bytes=0u;
    rc=scan_free_bytes(&free_bytes,keys,NULL);
    if(rc!=IFS_FS_OK)goto done;
    for(uint64_t i=0u;i<maps;++i) {
        if(s.io.cancelled && s.io.cancelled(s.io.context)){rc=IFS_FS_BUSY;goto done;}
        rc=bitmap_read(keys[i],page);
        if(rc!=IFS_FS_OK)goto done;
        if(!bitmap_checksum(page,words)){rc=IFS_FS_CORRUPT;goto done;}
        const uint64_t start=i*bits;
        const uint32_t valid=(uint32_t)(span-start<bits?span-start:bits);
        for(uint32_t bit=0u;bit<valid;++bit)
            if(bitmap_word(page,1u+bit/32u)&(UINT32_C(1)<<(bit%32u))) {
                const uint32_t block=(uint32_t)(start+bit+2u);
                bitmap[block/8u]|=(uint8_t)(1u<<(block%8u));
            }
    }
    FfsPlanner planner={plan,bitmap};
    rc=target.type==IFS_FFS_DIRECTORY?planner_directory(&planner,&target,0u):
        planner_file(&planner,&target);
    if(!rc)for(size_t i=0;i<plan->count&&!rc;i++){
        FfsRelocationEntry *e=plan->entries+i;
        if(!e->relocate||e->blocks<=FFS_POINTERS)continue;
        uint32_t lists=(e->blocks-1u)/FFS_POINTERS;
        rc=planner_run(&planner,lists,&e->lists);
        if(!rc)planner_take(&planner,e->lists,lists);
    }
    if(rc==IFS_FS_OK){s.plan=plan;*out=plan;plan=NULL;}
done:
    free_relocation_plan(plan);
    if(page)s.io.release(s.io.context,page);
    if(bitmap)s.io.release(s.io.context,bitmap);
    if(keys)s.io.release(s.io.context,keys);
    return rc;
}
static int guarded_relocation_plan(void *volume,const char *path,uint32_t policy,void **out)
{
    if(out)*out=NULL;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(relocation_plan(volume,path,policy,out));
}
static void guarded_release_relocation_plan(void *volume,void *plan)
{
    if(!v2_enter_operation())return;
    if(session_live(volume) && plan && s.plan==plan) {
        free_relocation_plan(s.plan);s.plan=NULL;
    }
    (void)v2_leave_operation(IFS_FS_OK);
}

static int relocation_sector(uint32_t block,const uint8_t *data)
{
    return ifs_fs_host_write_bytes_v2(&s.io,(uint64_t)block*GROW_BS,data,GROW_BS);
}
/* Merge all updates to a 4Kn sector before writing that sector once.
 * The locator in native block 1 can share sector zero with bitmaps. It
 * remains byte-identical until the replayed metadata is durable and the
 * complete filesystem has passed its ownership check. */
static int relocation_apply(const uint32_t *targets,const uint8_t *images,uint32_t n)
{
    int rc=IFS_FS_OK;
    if(s.io.logical_sector_bytes<=GROW_BS) {
        for(uint32_t i=0;i<n;++i) {
            rc=relocation_sector(targets[i],images+(size_t)i*GROW_BS);
            if(rc)return rc;
        }
        return rc;
    }
    const uint32_t sectors=s.v.blocks/8u;
    size_t bytes=((size_t)sectors+n)*sizeof(uint32_t);
    uint32_t *head=s.io.allocate(s.io.context,bytes);
    if(!head)return IFS_FS_NO_MEMORY;
    uint32_t *next=head+sectors;
    memset(head,0xff,bytes);
    for(uint32_t i=0;i<n;i++) {
        uint32_t sector=targets[i]/8u;
        if(sector>=sectors || targets[i]<2u){rc=IFS_FS_CORRUPT;goto done;}
        next[i]=head[sector];head[sector]=i;
    }
    for(uint32_t i=0;i<n;i++) {
        uint32_t sector=targets[i]/8u;
        if(head[sector]==UINT32_MAX)continue;
        uint64_t pos=(uint64_t)sector*4096u;
        uint8_t all[4096],actual[4096];
        rc=ifs_fs_host_read_bytes_v2(&s.io,pos,all,sizeof(all));
        if(rc)break;
        for(uint32_t j=head[sector];j!=UINT32_MAX;j=next[j])
            memcpy(all+(targets[j]%8u)*512u,images+(size_t)j*512u,512u);
        head[sector]=UINT32_MAX;
        rc=ifs_fs_host_write_bytes_v2(&s.io,pos,all,sizeof(all));
        if(rc)break;
        rc=ifs_fs_host_read_bytes_v2(&s.io,pos,actual,sizeof(actual));
        if(rc)break;
        if(memcmp(actual,all,sizeof(all))){rc=IFS_FS_IO_ERROR;break;}
    }
done:
    s.io.release(s.io.context,head);
    return rc;
}
static int relocation_flush(void)
{
    return s.io.flush(s.io.context)==0?IFS_FS_OK:IFS_FS_IO_ERROR;
}
static int relocation_digest(uint32_t start,uint32_t blocks,uint32_t *digest)
{
    uint8_t data[FFS_WRITE_MAX];
    uint32_t crc=UINT32_MAX;
    for(uint32_t i=0u;i<blocks;++i) {
        if(s.io.cancelled && s.io.cancelled(s.io.context))return IFS_FS_BUSY;
        int rc=bitmap_read(start+i,data);if(rc!=IFS_FS_OK)return rc;
        crc=relocation_crc(crc,data,GROW_BS);
    }
    *digest=crc;return IFS_FS_OK;
}
/* Legacy recovery has read access to the old records. */
static int relocation_read_record(uint32_t start,uint32_t index,
                                  uint32_t *target,uint8_t data[512],
                                  uint32_t *digest)
{
    uint8_t tag[512];
    int rc=bitmap_read(start+index*2u,tag);
    if(rc==IFS_FS_OK)rc=bitmap_read(start+index*2u+1u,data);
    if(rc!=IFS_FS_OK)return rc;
    if(bitmap_word(tag,2u)!=index ||
       bitmap_word(tag,127u)!=relocation_crc(UINT32_MAX,tag,508u) ||
       bitmap_word(tag,1u)!=relocation_crc(UINT32_MAX,data,512u))
        return IFS_FS_CORRUPT;
    *target=bitmap_word(tag,0u);
    if(digest) {
        *digest=relocation_crc(*digest,tag,512u);
        *digest=relocation_crc(*digest,data,512u);
    }
    return IFS_FS_OK;
}
/* A private read overlay exposes the proposed post-transaction metadata
 * to the same native namespace/bitmap integrity checker used by VOLUME.CHECK.
 * No alternate filesystem parser or physical write is needed for preflight.
 * The global operation gate excludes every other provider operation while
 * the original host callback is temporarily wrapped. */
typedef struct {
    int (*read_at)(void *,uint64_t,void *,uint32_t);
    const uint8_t *seen,*images;
    const uint32_t *targets;
    uint32_t count;
} FfsRedoOverlay;
static FfsRedoOverlay redo_overlay;
static int redo_overlay_read(void *context,uint64_t offset,void *output,uint32_t bytes)
{
    if(!redo_overlay.read_at || !GROW_BS || offset>s.io.volume_bytes ||
       bytes>s.io.volume_bytes-offset)return -1;
    if(redo_overlay.read_at(context,offset,output,bytes)!=0)return -1;
    uint8_t *dest=output;
    /* A DOS7 comment pointer may be fetched as one host sector, even
     * when it sits at the end of a larger native header. */
    for(uint32_t at=0u;at<bytes;) {
        uint64_t block=(offset+at)/GROW_BS;
        uint32_t skip=(uint32_t)((offset+at)%GROW_BS);
        uint32_t n=GROW_BS-skip;
        if(n>bytes-at)n=bytes-at;
        if(block>=s.v.blocks)return -1;
        if(!(redo_overlay.seen[block/8u]&(1u<<(block%8u)))){at+=n;continue;}
        uint32_t index=0u;
        while(index<redo_overlay.count && redo_overlay.targets[index]!=block)++index;
        if(index==redo_overlay.count)return -1;
        memcpy(dest+at,redo_overlay.images+(size_t)index*GROW_BS+skip,n);
        at+=n;
    }
    return 0;
}
static int redo_overlay_check(const uint8_t *seen,const uint8_t *images,
                              const uint32_t *targets,uint32_t records)
{
    redo_overlay=(FfsRedoOverlay){s.io.read_at,seen,images,targets,records};
    s.io.read_at=redo_overlay_read;
    const int old_fault=s.write_fault;
    s.recovery_pending=0;s.write_fault=0;
    uint64_t errors=0u;
    int rc=integrity_check((void *)s.handle,0u,&errors);
    s.io.read_at=redo_overlay.read_at;
    redo_overlay=(FfsRedoOverlay){0};
    s.recovery_pending=1;s.write_fault=old_fault;
    return rc;
}

/* Validate the entire journal before replaying any sector. Bounds, unique
 * targets, native bitmap geometry and the complete replacement file chain
 * are independently checked; the marker cannot address boot/root blocks,
 * journal blocks or destination data. The full data copy is checked too. */
static int relocation_replay(const uint8_t marker[512],uint64_t *repaired)
{
    if(GROW_BS!=512u)return IFS_FS_UNSUPPORTED;
    const uint32_t start=bitmap_word(marker,2u),records=bitmap_word(marker,3u);
    const uint32_t file=bitmap_word(marker,4u),dest=bitmap_word(marker,5u);
    const uint32_t blocks=bitmap_word(marker,6u),pages=bitmap_word(marker,7u);
    const uint32_t maps=(s.v.blocks-2u+GROW_BITS-1u)/GROW_BITS;
    const uint32_t exts=maps>25u?(maps-25u+126u)/127u:0u;
    const uint32_t fixed=s.floppy_map?1u:grow_metadata(maps+exts-1u);
    if(!blocks || pages!=(blocks+71ull)/72u || records<pages ||
       records-pages>maps || start<=fixed || start>=s.v.blocks ||
       records>(s.v.blocks-start)/2u || dest<=fixed || dest>=s.v.blocks ||
       blocks>s.v.blocks-dest || file<=fixed || file>=s.v.blocks ||
       file==s.v.root_block || file==s.floppy_map ||
       (s.floppy_map>=start && s.floppy_map-start<2u*records) ||
       (s.floppy_map>=dest && s.floppy_map-dest<blocks) ||
       bitmap_word(marker,10u)!=s.v.blocks ||
       bitmap_word(marker,11u)!=s.v.root_block ||
       (s.v.root_block>=start && s.v.root_block-start<2u*records) ||
       (s.v.root_block>=dest && s.v.root_block-dest<blocks) ||
       ((uint64_t)start+2u*records>dest && (uint64_t)dest+blocks>start))
        return IFS_FS_CORRUPT;
    uint32_t actual=0u;
    int rc=relocation_digest(dest,blocks,&actual);
    if(rc!=IFS_FS_OK)return rc;
    if(actual!=bitmap_word(marker,9u))return IFS_FS_CORRUPT;
    const size_t owner_bytes=((size_t)s.v.blocks+7u)/8u;
    uint8_t *seen=s.io.allocate(s.io.context,owner_bytes);
    uint8_t *images=s.io.allocate(s.io.context,(size_t)records*512u);
    uint32_t *targets=s.io.allocate(s.io.context,(size_t)records*sizeof(*targets));
    if(!seen || !images || !targets) {
        if(seen)s.io.release(s.io.context,seen);
        if(images)s.io.release(s.io.context,images);
        if(targets)s.io.release(s.io.context,targets);
        return IFS_FS_NO_MEMORY;
    }
    memset(seen,0,owner_bytes);
    uint32_t crc=UINT32_MAX,expected_page=file,logical=0u;
    uint8_t raw[512];
    for(uint32_t i=0u;i<records;++i) {
        uint32_t target;
        rc=relocation_read_record(start,i,&target,raw,&crc);
        if(rc!=IFS_FS_OK)goto done;
        if(target<2u || target>=s.v.blocks || target==s.v.root_block ||
           (target>=start && target-start<2u*records) ||
           (target>=dest && target-dest<blocks) ||
           (seen[target/8u]&(1u<<(target%8u))) || !bitmap_checksum(raw,128u)) {
            rc=IFS_FS_CORRUPT;goto done;
        }
        seen[target/8u]|=(uint8_t)(1u<<(target%8u));
        targets[i]=target;memcpy(images+(size_t)i*512u,raw,512u);
        if(i<pages) {
            uint32_t count=blocks-logical;if(count>72u)count=72u;
            if(target<=fixed || target==s.floppy_map || target!=expected_page ||
               bitmap_word(raw,0u)!=(i?16u:2u) ||
               bitmap_word(raw,1u)!=target || bitmap_word(raw,2u)!=count ||
               bitmap_word(raw,127u)!=(uint32_t)-3 ||
               (i && bitmap_word(raw,125u)!=file) ||
               (!i && bitmap_word(raw,4u)!=dest)) {
                rc=IFS_FS_CORRUPT;goto done;
            }
            for(uint32_t k=0u;k<72u;++k)
                if(bitmap_word(raw,77u-k)!=(k<count?dest+logical+k:0u)) {
                    rc=IFS_FS_CORRUPT;goto done;
                }
            logical+=count;expected_page=bitmap_word(raw,126u);
            if((i+1u==pages)!=(expected_page==0u)) {
                rc=IFS_FS_CORRUPT;goto done;
            }
        } else {
            /* Formatter's bitmap keys are contiguous around the root. */
            uint32_t ordinal=target==s.floppy_map?0u:target-2u-(target>s.v.root_block);
            if(ordinal>=maps || grow_metadata(ordinal)!=target) {
                rc=IFS_FS_CORRUPT;goto done;
            }
            const uint64_t base=2u+(uint64_t)ordinal*GROW_BITS;
            for(uint32_t bit=0u;bit<GROW_BITS;++bit) {
                const uint64_t block=base+bit;
                if((block<=fixed || block==s.v.root_block || block==s.floppy_map ||
                    (block>=s.v.blocks && !s.floppy_map) ||
                    (block>=dest && block-dest<blocks)) &&
                   (bitmap_word(raw,1u+bit/32u)&(UINT32_C(1)<<(bit%32u)))) {
                    rc=IFS_FS_CORRUPT;goto done;
                }
            }
        }
    }
    if(crc!=bitmap_word(marker,8u)){rc=IFS_FS_CORRUPT;goto done;}
    rc=redo_overlay_check(seen,images,targets,records);
    if(rc!=IFS_FS_OK)goto done;
    /* After publication cancellation cannot abandon a half-applied
     * transaction. The durable locator survives every I/O failure. */
    rc=relocation_apply(targets,images,records);
    if(rc!=IFS_FS_OK)goto done;
    rc=relocation_flush();if(rc!=IFS_FS_OK)goto done;
    /* Validate the fully replayed native tree before clearing authority.
     * Temporarily allow only this internal check, not external operations. */
    s.recovery_pending=0;s.write_fault=0;
    uint64_t errors=0u;
    rc=integrity_check((void *)s.handle,0u,&errors);
    s.recovery_pending=1;
    if(rc!=IFS_FS_OK)goto done;
    memset(raw,0,sizeof(raw));
    rc=relocation_sector(1u,raw);
    if(rc==IFS_FS_OK)rc=relocation_flush();
    if(rc==IFS_FS_OK) {
        s.recovery_pending=0;s.growth_ready=0;s.write_fault=0;
        if(repaired)*repaired=records;
    }
done:
    s.io.release(s.io.context,targets);
    s.io.release(s.io.context,images);
    s.io.release(s.io.context,seen);
    return rc;
}
/* A new transaction publishes only native structures. Copy the file
 * and all T_LIST blocks before switching a single T_SHORT header.
 * The ordinary root bitmap-valid flag is the sole recovery authority.
 * The older locator is decoded above only to recover older media. */
static int put_native(uint32_t key,const uint8_t *block)
{
    uint8_t check[FFS_WRITE_MAX];
    int rc=relocation_sector(key,block);
    if(!rc)rc=bitmap_read(key,check);
    if(!rc&&memcmp(check,block,GROW_BS))rc=IFS_FS_IO_ERROR;
    return rc;
}
static int native_bitmap_commit(uint32_t header,const uint8_t *replacement,uint64_t *repaired)
{
    const uint32_t maps=(s.v.blocks-2u+GROW_BITS-1u)/GROW_BITS;
    const uint32_t exts=maps>25u?(maps-25u+(GROW_WORDS-2u))/(GROW_WORDS-1u):0u;
    const size_t bytes=((size_t)s.v.blocks+7u)/8u;
    if(!maps||s.v.blocks>4194304u||!editable_blocks())
        return IFS_FS_UNSUPPORTED;
    uint8_t *owners=s.io.allocate(s.io.context,bytes);
    uint8_t *seen=s.io.allocate(s.io.context,bytes);
    uint8_t *cache=s.variant==5u?s.io.allocate(s.io.context,bytes):NULL;
    uint8_t *images=s.io.allocate(s.io.context,(size_t)(maps+2u)*GROW_BS);
    uint32_t *targets=s.io.allocate(s.io.context,(size_t)(maps+2u)*sizeof(*targets));
    uint8_t root[FFS_WRITE_MAX],ext[FFS_WRITE_MAX],original[FFS_WRITE_MAX];
    int rc=IFS_FS_NO_MEMORY;
    if(!owners||!seen||!images||!targets||(s.variant==5u&&!cache))goto done;
    memset(owners,0,bytes);memset(seen,0,bytes);
    if(cache)memset(cache,0,bytes);
    rc=bitmap_read(s.v.root_block,root);if(rc)goto done;
    if(!bitmap_checksum(root,GROW_WORDS)||bitmap_word(root,0)!=2u||bitmap_word(root,GROW_WORDS-1u)!=1u||
       bitmap_word(root,GROW_WORDS-50u)!=(header?UINT32_MAX:0u)){rc=IFS_FS_CORRUPT;goto done;}
    FfsIntegrity check={owners,cache,IFS_FS_OK};
    if(integrity_claim(&check,s.v.root_block)){rc=check.status;goto done;}
    uint32_t next=bitmap_word(root,GROW_WORDS-24u);
    for(uint32_t i=0;i<maps;i++){
        unsigned ptr;
        if(i<25u)ptr=bitmap_word(root,GROW_WORDS-49u+i);
        else {
            uint32_t k=(i-25u)%(GROW_WORDS-1u);
            if(!k){
                if(next!=grow_metadata(maps+(i-25u)/(GROW_WORDS-1u))){rc=IFS_FS_UNSUPPORTED;goto done;}
                if(integrity_claim(&check,next)){rc=check.status;goto done;}
                rc=bitmap_read(next,ext);if(rc)goto done;
                next=bitmap_word(ext,GROW_WORDS-1u);
            }
            ptr=bitmap_word(ext,k);
        }
        if(ptr!=grow_metadata(i)){rc=IFS_FS_UNSUPPORTED;goto done;}
        if(integrity_claim(&check,ptr)){rc=check.status;goto done;}
    }
    if(next||grow_metadata(maps+exts-1u)>=s.v.blocks){rc=IFS_FS_CORRUPT;goto done;}
    uint32_t n=1u;
    targets[0]=s.v.root_block;memcpy(images,root,GROW_BS);
    grow_word(images,GROW_WORDS-50u,UINT32_MAX);grow_checksum(images,5u);
    if(header){
        if(header<2u||header>=s.v.blocks||!replacement||
           !bitmap_checksum(replacement,GROW_WORDS)||bitmap_word(replacement,1u)!=header){
            rc=IFS_FS_CORRUPT;goto done;
        }
        targets[n]=header;memcpy(images+(size_t)n*GROW_BS,replacement,GROW_BS);n++;
        seen[header/8u]|=(uint8_t)(1u<<(header%8u));
        redo_overlay=(FfsRedoOverlay){s.io.read_at,seen,images,targets,n};
        s.io.read_at=redo_overlay_read;
    }
    const IfsFfsDropInEntry top=ifs_ffs_native_read_ops()->root(&s.v);
    rc=integrity_directory(&check,&top,0u);
    if(header){s.io.read_at=redo_overlay.read_at;redo_overlay=(FfsRedoOverlay){0};}
    if(rc)goto done;
    /* Native maps contain least-significant-bit-first allocation words.
     * Preserve padding in the final map, especially on floppy images. */
    for(uint32_t i=0u;i<maps;i++){
        uint32_t block=grow_metadata(i);
        rc=bitmap_read(block,original);if(rc)goto done;
        if(!bitmap_checksum(original,GROW_WORDS)){rc=IFS_FS_CORRUPT;goto done;}
        uint8_t *after=images+(size_t)n*GROW_BS;
        memcpy(after,original,GROW_BS);
        for(uint32_t j=0;j<GROW_BITS;j++){
            uint32_t key=2u+i*GROW_BITS+j;
            if(key>=s.v.blocks)break;
            uint32_t index=1u+j/32u,mask=UINT32_C(1)<<(j%32u);
            uint32_t value=bitmap_word(after,index);
            grow_word(after,index,(owners[key/8u]&(1u<<(key%8u)))?value&~mask:value|mask);
        }
        grow_checksum(after,0u);
        if(memcmp(after,original,GROW_BS))targets[n++]=block;
    }
    for(uint32_t i=0;i<n;i++)seen[targets[i]/8u]|=(uint8_t)(1u<<(targets[i]%8u));
    int prior=s.recovery_pending;
    rc=redo_overlay_check(seen,images,targets,n);
    s.recovery_pending=prior;
    if(rc)goto done;
    if(s.io.cancelled&&s.io.cancelled(s.io.context)){rc=IFS_FS_BUSY;goto done;}
    s.recovery_pending=1;
    if(header){
        grow_word(root,GROW_WORDS-50u,0u);grow_checksum(root,5u);
        rc=put_native(s.v.root_block,root);if(rc)goto done;
        rc=relocation_flush();if(rc)goto done;
        rc=put_native(header,replacement);if(rc)goto done;
        rc=relocation_flush();if(rc)goto done;
    }
    const uint32_t first=header?2u:1u;
    if(n>first){
        rc=relocation_apply(targets+first,images+(size_t)first*GROW_BS,n-first);if(rc)goto done;
        for(uint32_t i=first;i<n;i++){
            rc=bitmap_read(targets[i],original);if(rc)goto done;
            if(memcmp(original,images+(size_t)i*GROW_BS,GROW_BS)){rc=IFS_FS_IO_ERROR;goto done;}
        }
    }
    rc=relocation_flush();if(rc)goto done;
    rc=put_native(s.v.root_block,images);if(rc)goto done;
    rc=relocation_flush();if(rc)goto done;
    s.recovery_pending=0;s.write_fault=0;
    if(repaired){*repaired=1;s.growth_ready=0;}
done:
    if(targets)s.io.release(s.io.context,targets);
    if(images)s.io.release(s.io.context,images);
    if(cache)s.io.release(s.io.context,cache);
    if(seen)s.io.release(s.io.context,seen);
    if(owners)s.io.release(s.io.context,owners);
    return rc;
}
static int relocation_one(FfsRelocationEntry *e)
{
    const uint32_t pages=(e->blocks+FFS_POINTERS-1u)/FFS_POINTERS;
    uint32_t *data=s.io.allocate(s.io.context,(size_t)e->blocks*sizeof(*data));
    uint32_t *keys=s.io.allocate(s.io.context,(size_t)pages*sizeof(*keys));
    int rc=IFS_FS_NO_MEMORY;
    if(!data||!keys)goto done;
    IfsFfsDropInEntry file={.block=e->header,.size=e->bytes,.type=IFS_FFS_FILE};
    last_read_error=IFS_FS_OK;
    if(ifs_ffs_relocation_blocks(&s.v,&file,data,e->blocks,keys,pages)){
        rc=last_read_error!=IFS_FS_OK?last_read_error:IFS_FS_CORRUPT;goto done;
    }
    if(data[0]!=e->source_first||keys[0]!=e->header){rc=IFS_FS_CORRUPT;goto done;}
    uint8_t raw[FFS_WRITE_MAX],header[FFS_WRITE_MAX];
    uint32_t loaded=UINT32_MAX;
    for(unsigned range=0;range<2u;range++){
        uint32_t first=range?e->lists:e->destination;
        uint32_t count=range?pages-1u:e->blocks+e->reserve;
        if(!count)continue;
        if(first<s.growth_first||first>=s.v.blocks||count>s.v.blocks-first){
            rc=IFS_FS_CORRUPT;goto done;
        }
        for(unsigned j=0;j<count;j++){
            uint32_t rel=first+j-2u,index=rel/GROW_BITS,bit=rel%GROW_BITS;
            if(index!=loaded){
                rc=bitmap_read(grow_metadata(index),raw);if(rc)goto done;
                if(!bitmap_checksum(raw,GROW_WORDS)){rc=IFS_FS_CORRUPT;goto done;}
                loaded=index;
            }
            if(!(bitmap_word(raw,1u+bit/32u)&(UINT32_C(1)<<(bit%32u)))){
                rc=IFS_FS_CORRUPT;goto done;
            }
        }
    }
    uint32_t digest=UINT32_MAX;
    for(uint32_t i=0u;i<e->blocks;i++){
        if(s.io.cancelled&&s.io.cancelled(s.io.context)){rc=IFS_FS_BUSY;goto done;}
        rc=bitmap_read(data[i],raw);if(rc)goto done;
        rc=put_native(e->destination+i,raw);if(rc)goto done;
        digest=relocation_crc(digest,raw,GROW_BS);
    }
    rc=relocation_flush();if(rc)goto done;
    for(uint32_t i=0;i<pages;i++){
        uint32_t offset=i*FFS_POINTERS,count=e->blocks-offset<FFS_POINTERS?e->blocks-offset:FFS_POINTERS;
        rc=bitmap_read(keys[i],raw);if(rc)goto done;
        if(!bitmap_checksum(raw,GROW_WORDS)){rc=IFS_FS_CORRUPT;goto done;}
        if(i)grow_word(raw,1u,e->lists+i-1u);
        for(unsigned j=0;j<FFS_POINTERS;j++)grow_word(raw,(GROW_WORDS-51u)-j,j<count?e->destination+offset+j:0u);
        if(!i||bitmap_word(raw,4u))grow_word(raw,4u,e->destination+offset);
        grow_word(raw,GROW_WORDS-2u,i+1u<pages?e->lists+i:0u);
        grow_checksum(raw,5u);
        if(i){rc=put_native(e->lists+i-1u,raw);if(rc)goto done;}
        else memcpy(header,raw,GROW_BS);
    }
    rc=relocation_flush();if(rc)goto done;
    rc=native_bitmap_commit(e->header,header,NULL);
    if(!rc)e->digest=digest;
done:
    if(keys)s.io.release(s.io.context,keys);
    if(data)s.io.release(s.io.context,data);
    return rc;
}
static int relocation_execute(void *volume,void *opaque,uint64_t *moved)
{
    if(!moved)return IFS_FS_INVALID;
    *moved=0u;
    if(!live(volume) || !opaque || opaque!=s.plan || s.plan->executed)
        return IFS_FS_INVALID;
    int rc=grow_profile(volume);if(rc!=IFS_FS_OK)return rc;
    if(!relocation_geometry(&s.io))
        return IFS_FS_UNSUPPORTED;
    uint8_t marker[512];int pending=0;
    rc=relocation_marker(marker,&pending);
    if(rc!=IFS_FS_OK || pending)return rc!=IFS_FS_OK?rc:IFS_FS_BUSY;
    uint64_t errors=0u;
    rc=integrity_check(volume,0u,&errors);if(rc!=IFS_FS_OK)return rc;
    /* Any attempted execution consumes its plan even on failure. */
    s.plan->executed=-1;
    for(size_t i=0u;i<s.plan->count;++i) {
        FfsRelocationEntry *e=&s.plan->entries[i];
        if(e->relocate) {
            rc=relocation_one(e);if(rc!=IFS_FS_OK)return rc;
            *moved+=(uint64_t)e->blocks*GROW_BS;
        }
    }
    s.plan->executed=1;
    return IFS_FS_OK;
}
static int relocation_verify(void *volume,void *opaque)
{
    if(!live(volume) || !opaque || opaque!=s.plan || s.plan->executed!=1)
        return IFS_FS_INVALID;
    uint64_t errors=0u;int rc=integrity_check(volume,0u,&errors);
    if(rc!=IFS_FS_OK)return rc;
    for(size_t i=0u;i<s.plan->count;++i) {
        FfsRelocationEntry *e=&s.plan->entries[i];
        IfsFfsDropInEntry file={.block=e->header,.size=e->bytes,.type=IFS_FFS_FILE};
        uint32_t first,blocks;int packed;
        last_read_error=IFS_FS_OK;
        if(ifs_ffs_file_layout(&s.v,&file,&first,&blocks,&packed))
            return last_read_error!=IFS_FS_OK?last_read_error:IFS_FS_CORRUPT;
        if(!packed || first!=e->destination || blocks!=e->blocks)return IFS_FS_CORRUPT;
        if(e->relocate) {
            uint32_t digest;
            rc=relocation_digest(first,blocks,&digest);
            if(rc!=IFS_FS_OK)return rc;
            if(digest!=e->digest)return IFS_FS_CORRUPT;
        }
        uint32_t loaded=UINT32_MAX;uint8_t map[FFS_WRITE_MAX];
        for(uint32_t j=0u;j<e->reserve;++j) {
            uint32_t bit=first+blocks+j-2u,index=bit/GROW_BITS;
            if(index!=loaded) {
                rc=bitmap_read(grow_metadata(index),map);if(rc!=IFS_FS_OK)return rc;
                if(!bitmap_checksum(map,GROW_WORDS))return IFS_FS_CORRUPT;
                loaded=index;
            }
            bit%=GROW_BITS;
            if(!(bitmap_word(map,1u+bit/32u)&(UINT32_C(1)<<(bit%32u))))
                return IFS_FS_CORRUPT;
        }
    }
    return IFS_FS_OK;
}
static int relocation_recover(void *volume,uint32_t flags,uint64_t *repaired)
{
    if(!repaired)return IFS_FS_INVALID;
    *repaired=0u;
    if(!session_live(volume) || flags)return IFS_FS_INVALID;
    if(!relocation_geometry(&s.io))
        return IFS_FS_UNSUPPORTED;
    if((s.io.capabilities&IFS_FS_HOST_READ_ONLY) ||
       !(s.io.capabilities&IFS_FS_HOST_EXCLUSIVE) ||
       !(s.io.capabilities&IFS_FS_HOST_DURABLE))return IFS_FS_ACCESS;
    uint8_t marker[512];int pending=0;
    int rc=relocation_marker(marker,&pending);
    if(rc!=IFS_FS_OK)return rc;
    if(!pending) {
        /* A failed locator-clear flush may have completed the write.
         * Confirm native integrity before unblocking the session. */
        s.recovery_pending=0;s.write_fault=0;
        uint64_t errors=0u;rc=integrity_check(volume,0u,&errors);
        if(rc!=IFS_FS_OK)s.recovery_pending=1;
        return rc;
    }
    s.recovery_pending=1;
    if(pending==2)return native_bitmap_commit(0u,NULL,repaired);
    return relocation_replay(marker,repaired);
}
static int guarded_relocation_execute(void *volume,void *plan,uint64_t *moved)
{
    if(moved)*moved=0u;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(relocation_execute(volume,plan,moved));
}
static int guarded_relocation_verify(void *volume,void *plan)
{
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(relocation_verify(volume,plan));
}
static int guarded_relocation_recover(void *volume,uint32_t flags,uint64_t *repaired)
{
    if(repaired)*repaired=0u;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(relocation_recover(volume,flags,repaired));
}
#endif

#ifndef IFS_FFS_FIRMWARE_BUILD
/* Describe the canonical hosted format. Formatting still checks
 * the actual host layout, sector size, alignment and write lease. */
static int default_format_profile(IfsFsFormatProfileV2 *p)
{
    if(!p || p->structure_bytes<sizeof(*p))return IFS_FS_INVALID;
    *p=(IfsFsFormatProfileV2){
        .structure_bytes=sizeof(*p),.flags=IFS_FS_FORMAT_ACCEPTS_LABEL|IFS_FS_FORMAT_REQUIRE_CHECK,
        .format_variant=1u,.probe_variant=1u,
        .exact_block_bytes=0u,.layout=IFS_FS_LAYOUT_MULTI_EXTENT,
        .minimum_bytes=UINT64_C(512)*1024u,
        .recommended_bytes=UINT64_C(64)*1024u*1024u,
        .maximum_bytes=UINT64_C(2048)*1024u*1024u
    };
    return IFS_FS_OK;
}
static int format_choice(uint32_t index,IfsFsFormatChoiceV2 *out)
{
    static const char names[][80]={
        "FFS DOS1 (Standard)",
        "FFS DOS3 (International)",
        "FFS DOS5 (Directory cache)",
        "FFS DOS7 (Long names)"
    };
    static const uint32_t variants[]={1u,3u,5u,7u};
    if(!out || out->structure_bytes<sizeof(*out))return IFS_FS_INVALID;
    if(index>=sizeof(variants)/sizeof(variants[0]))return IFS_FS_END;
    *out=(IfsFsFormatChoiceV2){.structure_bytes=sizeof(*out),
                               .profile={.structure_bytes=sizeof(out->profile)}};
    int rc=default_format_profile(&out->profile);
    if(rc)return rc;
    out->profile.format_variant=variants[index];
    out->profile.probe_variant=variants[index];
    out->alternate_probe_variant=variants[index];
    memcpy(out->name,names[index],sizeof(out->name));
    return IFS_FS_OK;
}
static const IfsFsFormatChoicesOpsV2 format_profile_group={
    .base={
        .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsFormatChoicesOpsV2),
                 IFS_FS_GROUP_FORMAT_PROFILE,0u,IFS_FS_FORMAT_PROFILE_DEFAULT},
        .get_default=default_format_profile
    },
    .get_choice=format_choice
};
#endif

static const IfsFsVolumeOpsV2 volume_ops={
    .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsVolumeOpsV2),
             IFS_FS_GROUP_VOLUME,0u,
             IFS_FS_VOLUME_QUERY|IFS_FS_VOLUME_SYNC|IFS_FS_VOLUME_LABEL_GET
#if !defined(IFS_FFS_FIRMWARE_BUILD)
             |IFS_FS_VOLUME_FORMAT|IFS_FS_VOLUME_CHECK
#endif
    },
    .query=guarded_v2_query_volume,.sync=guarded_v2_sync_volume,.label=volume_label
#if !defined(IFS_FFS_FIRMWARE_BUILD)
    ,.format=guarded_format_classic,.check=guarded_integrity_check
#endif
};
static const IfsFsGroupHeaderV2 *query_group(uint32_t id,
                                               uint32_t minimum,uint32_t maximum)
{
    if(minimum>IFS_FS_GROUP_ABI_V2 || maximum<IFS_FS_GROUP_ABI_V2)
        return NULL;
    if(id==IFS_FS_GROUP_CORE)return &core.base.header;
#ifndef IFS_FFS_FIRMWARE_BUILD
    if (id == IFS_FS_GROUP_FORMAT_PROFILE) return &format_profile_group.base.header;
#endif
    if(id==IFS_FS_GROUP_VOLUME)return &volume_ops.header;
    if(id==IFS_FS_GROUP_DEFRAG)return &defrag_map_ops.header;
    if(id==IFS_FS_GROUP_ALLOCATION)return &allocation_ops.header;
    return NULL;
}
__attribute__((used,retain,section(".ifsmeta")))
static const char identity[]="IFS-MODULE:ffs:common2";
static const IfsPartitionModuleV2 api = {
    {
    IFS_FS_COMMON_ABI_V2,sizeof(IfsPartitionModuleV2),"ffs",
#if defined(IFS_FFS_FIRMWARE_BUILD)
    IFS_FS_PROFILE_FREESTANDING|IFS_FS_PROFILE_FIRMWARE,
#else
    (IFS_FS_PROFILE_HOSTED | IFS_FS_PROFILE_FREESTANDING | IFS_FS_PROFILE_FIRMWARE),
#endif
    IFS_FS_GROUP_BIT(IFS_FS_GROUP_CORE)|
        IFS_FS_GROUP_BIT(IFS_FS_GROUP_VOLUME)
#ifndef IFS_FFS_FIRMWARE_BUILD
        | IFS_FS_GROUP_BIT(IFS_FS_GROUP_FORMAT_PROFILE)
#endif
        |
        IFS_FS_GROUP_BIT(IFS_FS_GROUP_DEFRAG)|
        IFS_FS_GROUP_BIT(IFS_FS_GROUP_ALLOCATION),query_group
},
    IFS_PARTITION_PROVIDER_V2
};
__attribute__((visibility("default")))
const IfsFsModuleApiV2 *infiltrator_filesystem_api_v2(void)
{
    return &api.base;
}
