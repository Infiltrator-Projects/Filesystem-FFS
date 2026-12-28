/* SPDX-License-Identifier: GPL-3.0-or-later
 * One strict Common filesystem V2 contract over the native FFS engine.
 */
#include <infiltratr/filesystem_module_v2.h>
#include <infiltratr/filesystem_format_choices_v2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
extern const IfsFsModuleApiV2 *infiltrator_filesystem_api_v2(void);
typedef struct {uint8_t *bytes,*durable;uint64_t size;unsigned writes,flushes,fail_flush,sector,write_sector;} Media;
static int rd(void *ctx,uint64_t at,void *out,uint32_t n)
{
    Media *m=ctx;
    const uint32_t sector=m->sector?m->sector:512u;
    if(at%sector || n%sector || n>4096u || at>m->size || n>m->size-at)return -1;
    memcpy(out,m->bytes+at,n);return 0;
}
static int wr(void *ctx,uint64_t at,const void *in,uint32_t n)
{
    Media *m=ctx;
    const uint32_t sector=m->write_sector?m->write_sector:(m->sector?m->sector:512u);
    if(at%sector || n%sector || n>4096u || at>m->size || n>m->size-at)return -1;
    memcpy(m->bytes+at,in,n);++m->writes;return 0;
}
static int cancelled(void *ctx){(void)ctx;return 1;}
static int flush(void *ctx)
{
    Media *m=ctx;
    if(++m->flushes==m->fail_flush)return -1;
    if(m->durable)memcpy(m->durable,m->bytes,(size_t)m->size);
    return 0;
}
static void *alloc(void *ctx,size_t n){(void)ctx;return malloc(n);}
static void rel(void *ctx,void *p){(void)ctx;free(p);}
static uint32_t word(const uint8_t *p,unsigned n)
{
    p+=4u*n;
    return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|
           ((uint32_t)p[2]<<8)|p[3];
}
#define CHECK(x) do {if(!(x)){fprintf(stderr,"FFS format line %d: %s\n",__LINE__,#x);goto done;}}while(0)
/* Validate complete allocation paging independently against the
 * formatter's measured free count and physical volume size. */
static int allocation_test(void *session,uint64_t size,uint64_t free_expected,uint32_t block)
{
    const IfsFsAllocationOpsV2 *ops=(const void*)
        ifs_fs_group_v2(infiltrator_filesystem_api_v2(),IFS_FS_GROUP_ALLOCATION);
    if(!ops || !ops->map)return 1;
    uint64_t at=0u,unknown=0u,free_bytes=0u,reserved=0u,allocated=0u;
    for(;;) {
        IfsFsAllocationRangeV2 page[3]={{0}};
        uint64_t next=at;
        uint32_t n=99u;
        int rc=ops->map(session,at,page,3u,&n);
        if(!ifs_fs_allocation_page_v2_valid(size,at,rc,page,3u,n,&next,&unknown))
            return 1;
        if(rc==IFS_FS_END)break;
        for(uint32_t i=0u;i<n;++i) {
            if(page[i].state==IFS_FS_SPACE_FREE)free_bytes+=page[i].length;
            if(page[i].state==IFS_FS_SPACE_RESERVED)reserved+=page[i].length;
            if(page[i].state==IFS_FS_SPACE_ALLOCATED)allocated+=page[i].length;
        }
        if(next<=at)return 1;
        at=next;
    }
    return at!=size || unknown || reserved!=2u*block || !allocated ||
        free_bytes!=free_expected || free_bytes+reserved+allocated!=size;
}
static int format_test(const IfsFsCoreOpsV2 *core,const IfsFsVolumeOpsV2 *vol,
                       uint32_t blocks,uint32_t sector,uint32_t dos)
{
    Media media={.size=(uint64_t)blocks*512u,.sector=sector};
    media.bytes=calloc(1,(size_t)media.size);
    if(!media.bytes)return 1;
    int result=1;
    IfsFsHostRuntimeV2 h={
        .abi_version=IFS_FS_HOST_ABI_V2,.structure_bytes=sizeof(h),
        .capabilities=IFS_FS_HOST_EXCLUSIVE|IFS_FS_HOST_DURABLE,
        .volume_bytes=media.size,.logical_sector_bytes=sector,
        .physical_sector_bytes=sector,.maximum_transfer_bytes=4096u,
        .context=&media,.read_at=rd,.write_at=wr,.flush=flush,
        .allocate=alloc,.release=rel
    },ro=h;
    ro.capabilities=IFS_FS_HOST_READ_ONLY;ro.write_at=NULL;ro.flush=NULL;
    CHECK(vol->format(&ro,dos,"TEST",0u)==IFS_FS_ACCESS);
    CHECK(vol->format(&h,6u,"TEST",0u)==IFS_FS_UNSUPPORTED);
    CHECK(vol->format(&h,dos,"Bad:name",0u)==IFS_FS_INVALID);
    CHECK(!media.writes && !media.flushes);
    /* Keep the small-block fixture on both host geometries. The native
     * 4096-byte formatter has its own extension-chain test below. */
    IfsFsHostRuntimeV2 legacy_host=h;
    legacy_host.logical_sector_bytes=media.sector=512u;
    CHECK(vol->format(&legacy_host,dos,"TEST",0u)==IFS_FS_OK && media.flushes>=3u);
    media.sector=sector;
    CHECK(!memcmp(media.bytes,"DOS",3u) && media.bytes[3]==dos);
    uint32_t root=word(media.bytes,2u);
    CHECK(root==(blocks+1u)/2u);
    uint32_t boot_sum=0u;
    for(unsigned i=0;i<256u;++i) {
        uint32_t next=boot_sum+word(media.bytes,i);
        boot_sum=next+(next<boot_sum?1u:0u);
    }
    CHECK(boot_sum==UINT32_MAX);
    const uint8_t *r=media.bytes+(uint64_t)root*512u;
    CHECK(r[432]==4u && !memcmp(r+433,"TEST",4u));
    uint32_t total_maps=(blocks-2u+4063u)/4064u;
    uint8_t *root_map=NULL;uint32_t root_bit=0u;
    uint32_t extension=word(r,104u),extension_slot=0u;
    for(uint32_t i=0u;i<total_maps;++i) {
        uint32_t ptr;
        if(i<25u)ptr=word(r,79u+i);
        else {
            CHECK(extension>1u && extension<blocks);
            const uint8_t *ext=media.bytes+(uint64_t)extension*512u;
            ptr=word(ext,extension_slot++);
            if(extension_slot==127u){extension=word(ext,127u);extension_slot=0u;}
        }
        CHECK(ptr>1u && ptr<blocks);
        const uint8_t *map=media.bytes+(uint64_t)ptr*512u;
        uint32_t sum=0u;
        for(unsigned j=0u;j<128u;++j)sum+=word(map,j);
        CHECK(!sum);
        if(root>=2u+i*4064u && root<2u+(i+1u)*4064u) {
            const uint32_t bit=root-2u-i*4064u;
            root_map=media.bytes+(uint64_t)ptr*512u;root_bit=bit;
            CHECK(!(word(map,1u+bit/32u)&(UINT32_C(1)<<(bit%32u))));
        }
    }
    uint32_t variant=0u;
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof(info)};
    void *session=NULL;
    char name[213];
    IfsFsEntryV2 entry={.structure_bytes=sizeof(entry),.name=name,
                        .name_capacity=sizeof(name)};
    CHECK(core->probe(&ro,&variant)==IFS_FS_OK && variant==dos);
    ro.capabilities|=IFS_FS_HOST_CANCEL;ro.cancelled=cancelled;
    CHECK(core->mount(&ro,&session,&info)==IFS_FS_BUSY && !session);
    ro.capabilities&=~IFS_FS_HOST_CANCEL;ro.cancelled=NULL;
    CHECK(core->mount(&ro,&session,&info)==IFS_FS_OK && session);
    CHECK(info.variant==dos && info.block_bytes==512u && info.total_bytes==media.size);
    char label[64],small[2]={'X','X'};
    uint32_t label_bytes=UINT32_MAX;
    CHECK(vol->label && !vol->set_label);
    CHECK(vol->label(session,label,sizeof(label),&label_bytes)==IFS_FS_OK &&
          label_bytes==4u && !strcmp(label,"TEST"));
    CHECK(vol->label(session,small,sizeof(small),&label_bytes)==IFS_FS_NO_SPACE &&
          !label_bytes && small[0]=='X' && small[1]=='X');
    const uint32_t extension_count=total_maps>25u?(total_maps-25u+126u)/127u:0u;
    const uint64_t expected=(uint64_t)(blocks-3u-total_maps-extension_count-(dos==5u))*512u;
    CHECK(info.free_bytes==expected);
    info.free_bytes=0u;
    CHECK(vol->query(session,&info)==IFS_FS_OK && info.free_bytes==expected);
    CHECK(!allocation_test(session,media.size,expected,info.block_bytes));
    /* A damaged bitmap checksum cannot become a plausible free count. */
    uint8_t *first_map=media.bytes+(uint64_t)word(r,79u)*512u;
    first_map[0]^=1u;
    CHECK(vol->query(session,&info)==IFS_FS_CORRUPT && info.free_bytes==0u);
    const IfsFsAllocationOpsV2 *allocation=(const void*)
        ifs_fs_group_v2(infiltrator_filesystem_api_v2(),IFS_FS_GROUP_ALLOCATION);
    IfsFsAllocationRangeV2 bad_range={0};
    uint32_t bad_count=99u;
    CHECK(allocation && allocation->map(session,0u,&bad_range,1u,&bad_count)
        ==IFS_FS_CORRUPT && !bad_count);
    first_map[0]^=1u;
    CHECK(vol->query(session,&info)==IFS_FS_OK && info.free_bytes==expected);
    /* Keep the bitmap checksum valid while claiming its own root is free.
     * A plausible free count is insufficient proof of a safe allocation map. */
    CHECK(root_map!=NULL);
    const uint32_t slot=1u+root_bit/32u,mask=UINT32_C(1)<<(root_bit%32u);
    const uint32_t original_word=word(root_map,slot),original_sum=word(root_map,0u);
    CHECK(!(original_word&mask));
    const uint32_t altered_word=original_word|mask,altered_sum=original_sum-mask;
    for(unsigned j=0u;j<4u;++j) {
        root_map[4u*slot+j]=(uint8_t)(altered_word>>(24u-8u*j));
        root_map[j]=(uint8_t)(altered_sum>>(24u-8u*j));
    }
    bad_count=99u;
    CHECK(allocation->map(session,0u,&bad_range,1u,&bad_count)==IFS_FS_CORRUPT
          && !bad_count);
    /* Scalar accounting must reject exactly the same forged metadata bit.
     * A corrupt bitmap must never be admitted to a writable mount. */
    CHECK(vol->query(session,&info)==IFS_FS_CORRUPT && !info.free_bytes);
    CHECK(core->unmount(session)==IFS_FS_OK);
    session=NULL;
    CHECK(core->mount(&h,&session,&info)==IFS_FS_CORRUPT && !session);
    for(unsigned j=0u;j<4u;++j) {
        root_map[4u*slot+j]=(uint8_t)(original_word>>(24u-8u*j));
        root_map[j]=(uint8_t)(original_sum>>(24u-8u*j));
    }
    CHECK(core->mount(&ro,&session,&info)==IFS_FS_OK && session);
    CHECK(vol->query(session,&info)==IFS_FS_OK && info.free_bytes==expected);
    CHECK(!allocation_test(session,media.size,expected,info.block_bytes));
    CHECK(core->stat(session,"/",&entry)==IFS_FS_OK && entry.type==IFS_FS_ENTRY_DIRECTORY);
    CHECK(core->directory_entry(session,"/",0u,&entry)==IFS_FS_END);
    CHECK(vol->format(&h,dos,"TEST",0u)==IFS_FS_BUSY);
    CHECK(core->unmount(session)==IFS_FS_OK);
    CHECK(core->mount(&h,&session,&info)==IFS_FS_OK);
    /* International mode folds accented Latin-1 letters in both the
     * bucket hash and the comparison, including after rename and reopen. */
    CHECK(core->create(session,"/\xc3\xa9.bin",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    CHECK(core->stat(session,"/\xc3\x89.BIN",&entry)==(dos!=1u?IFS_FS_OK:IFS_FS_NOT_FOUND));
    if(dos!=1u)CHECK(core->create(session,"/\xc3\x89.BIN",IFS_FS_ENTRY_FILE)==IFS_FS_EXISTS);
    CHECK(core->rename(session,"/\xc3\xa9.bin","/\xc3\xa4.bin")==IFS_FS_OK);
    CHECK(core->unmount(session)==IFS_FS_OK);
    CHECK(core->mount(&h,&session,&info)==IFS_FS_OK && info.variant==dos);
    CHECK(core->stat(session,"/\xc3\x84.BIN",&entry)==(dos!=1u?IFS_FS_OK:IFS_FS_NOT_FOUND));
    CHECK(core->remove(session,dos!=1u?"/\xc3\x84.BIN":"/\xc3\xa4.bin")==IFS_FS_OK);
    if(dos==5u) {
        /* Force a multi-page cache. Inspect the actual DCFS records,
         * then corrupt just one cached file size and repair its checksum. */
        const uint32_t key=word(r,126u);
        CHECK(key>=2u && key<blocks);
        uint8_t *cache=media.bytes+(uint64_t)key*512u;
        CHECK(word(cache,0u)==33u && word(cache,1u)==key &&
              word(cache,2u)==root && !word(cache,3u) && !word(cache,4u));
        char file[32];
        for(unsigned i=0;i<24u;++i) {
            snprintf(file,sizeof(file),"/Entry%02u",i);
            CHECK(core->create(session,file,IFS_FS_ENTRY_FILE)==IFS_FS_OK);
        }
        uint64_t faults=0;
        CHECK(word(cache,3u) && word(cache,4u) && word(cache,4u)<blocks);
        CHECK(vol->check(session,0u,&faults)==IFS_FS_OK && !faults);
        CHECK(word(cache,7u)==0u && cache[46]==(uint8_t)-3 && cache[47]==7u);
        uint32_t old=word(cache,5u);
        cache[31]=1u;
        for(unsigned j=0;j<4u;++j)cache[20u+j]=(uint8_t)((old-1u)>>(24u-8u*j));
        CHECK(vol->check(session,0u,&faults)==IFS_FS_CORRUPT && faults);
        cache[31]=0u;
        for(unsigned j=0;j<4u;++j)cache[20u+j]=(uint8_t)(old>>(24u-8u*j));
        for(unsigned i=0;i<24u;++i) {
            snprintf(file,sizeof(file),"/Entry%02u",i);
            CHECK(core->remove(session,file)==IFS_FS_OK);
        }
        CHECK(!word(cache,3u) && !word(cache,4u));
        CHECK(vol->query(session,&info)==IFS_FS_OK && info.free_bytes==expected);
    }
    if(dos==7u) {
        const uint32_t used=total_maps+extension_count+1u;
        CHECK(word(r,124u)==UINT32_C(0x444f5307) && word(r,117u)==used);
        char path[109];
        path[0]='/';memset(path+1,'m',107);path[108]=0;
        CHECK(core->create(session,path,IFS_FS_ENTRY_FILE)==IFS_FS_UNSUPPORTED);
        path[107]=0;
        CHECK(core->create(session,"/Short",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
        uint32_t key=0;
        for(uint32_t i=6u;i<78u;++i)if(word(r,i))key=word(r,i);
        CHECK(key>=2u && key<blocks);
        uint8_t *header=media.bytes+(uint64_t)key*512u;
        CHECK(header[328]==5u && !memcmp(header+329,"Short",5u));
        /* Inject a valid inline comment so rename has to promote it to
         * an independently owned type-64 metadata block and back. */
        header[334]=8u;memcpy(header+335,"FileNote",8u);
        uint32_t sum=0u;
        for(unsigned j=0;j<128u;++j)if(j!=5u)sum+=word(header,j);
        for(unsigned j=0;j<4u;++j)header[20u+j]=(uint8_t)((0u-sum)>>(24u-8u*j));
        CHECK(core->rename(session,"/Short",path)==IFS_FS_OK);
        CHECK(word(r,117u)==used+2u && header[328]==106u);
        uint32_t comment=word(header,110);
        CHECK(comment>=2u && comment<blocks &&
              word(media.bytes+(uint64_t)comment*512u,0u)==64u);
        CHECK(core->write(session,path,0u,"Long",4u)==IFS_FS_OK);
        CHECK(word(r,117u)==used+3u);
        CHECK(core->unmount(session)==IFS_FS_OK);
        CHECK(core->mount(&h,&session,&info)==IFS_FS_OK);
        CHECK(core->directory_entry(session,"/",0u,&entry)==IFS_FS_OK);
        CHECK(entry.name_bytes==106u && !strcmp(name,path+1));
        char payload[4];
        CHECK(core->read(session,path,0u,payload,4u)==IFS_FS_OK && !memcmp(payload,"Long",4u));
        uint64_t faults=0;
        CHECK(vol->check(session,0u,&faults)==IFS_FS_OK && !faults);
        CHECK(core->rename(session,path,"/Short")==IFS_FS_OK);
        CHECK(!word(header,110u) && header[334]==8u && !memcmp(header+335,"FileNote",8u));
        CHECK(core->remove(session,"/Short")==IFS_FS_OK);
        CHECK(word(r,117u)==used && vol->query(session,&info)==IFS_FS_OK && info.free_bytes==expected);
    }
    CHECK(core->create(session,"/A.BIN",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    CHECK(core->create(session,"/B.BIN",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    CHECK(core->create(session,"/a.bin",IFS_FS_ENTRY_FILE)==IFS_FS_EXISTS);
    unsigned before=media.writes;
    CHECK(core->create(session,"/Missing/No.bin",IFS_FS_ENTRY_FILE)==IFS_FS_NOT_FOUND);
    CHECK(core->create(session,"/A.BIN/No.bin",IFS_FS_ENTRY_FILE)==IFS_FS_INVALID);
    CHECK(core->create(session,"/Bad/",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_INVALID);
    CHECK(core->create(session,"//Bad",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_INVALID);
    CHECK(media.writes==before);
    CHECK(core->create(session,"/Dir",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_OK);
    CHECK(core->create(session,"/dir/Sub",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_OK);
    CHECK(core->create(session,"/DIR/sub/Leaf.bin",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    CHECK(core->create(session,"/Dir/Sub/leaf.BIN",IFS_FS_ENTRY_FILE)==IFS_FS_EXISTS);
    CHECK(core->directory_entry(session,"/Dir/Sub",0u,&entry)==IFS_FS_OK &&
          entry.type==IFS_FS_ENTRY_FILE && !strcmp(entry.name,"Leaf.bin"));
    CHECK(core->directory_entry(session,"/Dir/Sub",1u,&entry)==IFS_FS_END);
    const uint8_t nested[]={0,0x31,0x7f,0xff};
    CHECK(core->write(session,"/Dir/Sub/Leaf.bin",0u,nested,sizeof(nested))==IFS_FS_OK);
    /* A directory move keeps its native header. Check rollback on a
     * failed barrier, descendant visibility and complete cache release. */
    IfsFsVolumeInfoV2 snapshot={.structure_bytes=sizeof snapshot};
    CHECK(vol->query(session,&snapshot)==IFS_FS_OK);
    CHECK(core->create(session,"/Stage",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_OK);
    before=media.writes;
    CHECK(core->rename(session,"/Dir","/dir/sub/bad")==IFS_FS_INVALID);
    CHECK(core->rename(session,"/Dir/Sub","/Stage")==IFS_FS_EXISTS);
    CHECK(core->remove(session,"/Dir")==IFS_FS_BUSY);
    CHECK(core->remove(session,"/Dir/Sub")==IFS_FS_BUSY);
    CHECK(core->truncate(session,"/Dir",0u)==IFS_FS_INVALID);
    CHECK(core->remove(session,"/")==IFS_FS_INVALID);
    CHECK(media.writes==before);
    media.fail_flush=media.flushes+1u;
    CHECK(core->rename(session,"/Dir/Sub","/Stage/New")==IFS_FS_IO_ERROR);
    media.fail_flush=0u;
    CHECK(core->stat(session,"/Dir/Sub/Leaf.bin",&entry)==IFS_FS_OK);
    CHECK(core->stat(session,"/Stage/New",&entry)==IFS_FS_NOT_FOUND);
    CHECK(core->rename(session,"/Dir/Sub","/Stage/New")==IFS_FS_OK);
    CHECK(core->unmount(session)==IFS_FS_OK);
    CHECK(core->mount(&h,&session,&info)==IFS_FS_OK);
    CHECK(core->stat(session,"/dir/sub",&entry)==IFS_FS_NOT_FOUND);
    CHECK(core->stat(session,"/STAGE/new/leaf.bin",&entry)==IFS_FS_OK);
    CHECK(core->rename(session,"/stage/new","/Dir/Sub")==IFS_FS_OK);
    CHECK(core->remove(session,"/stage")==IFS_FS_OK);
    CHECK(vol->query(session,&info)==IFS_FS_OK&&info.free_bytes==snapshot.free_bytes);
    uint64_t issues=99u;
    CHECK(vol->check(session,0,&issues)==IFS_FS_OK&&!issues);
    uint8_t a[65536],b[65536],copy[65536];
    memset(a,0x35,sizeof(a));memset(b,0x78,sizeof(b));
    for(unsigned i=0;i<4u;++i) {
        CHECK(core->write(session,"/A.BIN",(uint64_t)i*sizeof(a),a,sizeof(a))==IFS_FS_OK);
        CHECK(core->write(session,"/B.BIN",(uint64_t)i*sizeof(b),b,sizeof(b))==IFS_FS_OK);
    }
    CHECK(core->unmount(session)==IFS_FS_OK);
    CHECK(core->mount(&ro,&session,&info)==IFS_FS_OK);
    CHECK(core->stat(session,"/A.BIN",&entry)==IFS_FS_OK && entry.size_bytes==4u*sizeof(a));
    CHECK(core->stat(session,"/dir/sub",&entry)==IFS_FS_OK && entry.type==IFS_FS_ENTRY_DIRECTORY);
    CHECK(core->stat(session,"/dir/sub/leaf.bin",&entry)==IFS_FS_OK && entry.size_bytes==sizeof(nested));
    CHECK(core->read(session,"/Dir/Sub/Leaf.bin",0u,copy,sizeof(nested))==IFS_FS_OK &&
          !memcmp(copy,nested,sizeof(nested)));
    for(unsigned i=0;i<4u;++i) {
        CHECK(core->read(session,"/A.BIN",(uint64_t)i*sizeof(a),copy,sizeof(copy))==IFS_FS_OK);
        CHECK(!memcmp(a,copy,sizeof(a)));
        CHECK(core->read(session,"/B.BIN",(uint64_t)i*sizeof(b),copy,sizeof(copy))==IFS_FS_OK);
        CHECK(!memcmp(b,copy,sizeof(b)));
    }
    const IfsFsDefragOpsV2 *map=(const void*)ifs_fs_group_v2(infiltrator_filesystem_api_v2(),IFS_FS_GROUP_DEFRAG);
    IfsFsExtentV2 ex[2];uint32_t written=0;
    CHECK(map->map(session,"/A.BIN",127u,ex,2,&written)==IFS_FS_OK && written==2u);
    CHECK(ex[1].physical_offset!=ex[0].physical_offset+ex[0].length);
    /* A page crossing a T_LIST boundary must produce exactly the same
     * physical results as separately requested single-block pages. */
    IfsFsExtentV2 batch[64],single;
    CHECK(map->map(session,"/A.BIN",70u,batch,64u,&written)==IFS_FS_OK && written==64u);
    for(uint32_t i=0u;i<64u;++i) {
        CHECK(map->map(session,"/A.BIN",70u+i,&single,1u,&written)==IFS_FS_OK && written==1u);
        CHECK(batch[i].logical_offset==single.logical_offset &&
              batch[i].physical_offset==single.physical_offset &&
              batch[i].length==single.length);
    }
    CHECK(!allocation_test(session,media.size,info.free_bytes,info.block_bytes));
    uint64_t errors=UINT64_MAX;
    CHECK(vol->check(session,0u,&errors)==IFS_FS_OK && !errors);
    /* Real fragmented files, not synthetic extent declarations. Planning
     * must use the verified native bitmap and leave every byte unchanged. */
    void *plan=NULL;
    before=media.writes;
    CHECK(map->plan(session,"/",0u,&plan)==IFS_FS_OK && plan);
    uint64_t moved=99u;
    CHECK(map->execute(session,plan,&moved)==IFS_FS_ACCESS && !moved);
    void *second=NULL;
    CHECK(map->plan(session,"/",10u,&second)==IFS_FS_BUSY && !second);
    map->release_plan(session,plan);plan=NULL;
    CHECK(map->plan(session,"/",10u,&plan)==IFS_FS_OK && plan);
    map->release_plan(session,plan);plan=NULL;
    CHECK(map->plan(session,"/A.BIN",10u,&plan)==IFS_FS_OK && plan);
    map->release_plan(session,plan);plan=NULL;
    CHECK(map->plan(session,"/Dir",0u,&plan)==IFS_FS_OK && plan);
    map->release_plan(session,plan);plan=NULL;
    CHECK(map->plan(session,"/Missing",0u,&plan)==IFS_FS_NOT_FOUND && !plan);
    CHECK(map->plan(session,"/",5u,&plan)==IFS_FS_INVALID && !plan);
    CHECK(media.writes==before);
    /* Forge a checksum-valid bitmap that frees a file data block. The
     * ownership check must reject it even though metadata is still valid. */
    const uint32_t data_block=(uint32_t)(batch[0].physical_offset/512u);
    const uint32_t map_index=(data_block-2u)/4064u;
    const uint32_t data_bit=(data_block-2u)%4064u;
    CHECK(map_index<25u);
    uint8_t *data_map=media.bytes+(uint64_t)word(r,79u+map_index)*512u;
    const uint32_t data_slot=1u+data_bit/32u,data_mask=UINT32_C(1)<<(data_bit%32u);
    const uint32_t old_word=word(data_map,data_slot),old_sum=word(data_map,0u);
    CHECK(!(old_word&data_mask));
    for(unsigned j=0u;j<4u;++j) {
        data_map[4u*data_slot+j]=(uint8_t)((old_word|data_mask)>>(24u-8u*j));
        data_map[j]=(uint8_t)((old_sum-data_mask)>>(24u-8u*j));
    }
    before=media.writes;
    CHECK(vol->check(session,0u,&errors)==IFS_FS_CORRUPT && errors);
    CHECK(media.writes==before);
    for(unsigned j=0u;j<4u;++j) {
        data_map[4u*data_slot+j]=(uint8_t)(old_word>>(24u-8u*j));
        data_map[j]=(uint8_t)(old_sum>>(24u-8u*j));
    }
    CHECK(vol->check(session,0u,&errors)==IFS_FS_OK && !errors);
    /* Flip one genuinely free block to allocated without creating an
     * owner. This detects an allocation leak, not just crosslinks. */
    uint32_t orphan_slot=0u,orphan_mask=0u;
    for(uint32_t j=1u;j<128u && !orphan_mask;++j)
        for(uint32_t bit=0u;bit<32u;++bit)
            if(word(first_map,j)&(UINT32_C(1)<<bit)){
                orphan_slot=j;orphan_mask=UINT32_C(1)<<bit;break;
            }
    /* The first map can be full on the small test. Use the last bitmap
     * in that case; the test media has ample unallocated capacity. */
    uint8_t *orphan_map=first_map;
    if(!orphan_mask) {
        CHECK(total_maps>=2u && total_maps<=25u);
        orphan_map=media.bytes+(uint64_t)word(r,79u+total_maps-1u)*512u;
        for(uint32_t j=1u;j<128u && !orphan_mask;++j)
            for(uint32_t bit=0u;bit<32u;++bit)
                if((uint64_t)(total_maps-1u)*4064u+(j-1u)*32u+bit+2u<blocks &&
                   (word(orphan_map,j)&(UINT32_C(1)<<bit))){
                    orphan_slot=j;orphan_mask=UINT32_C(1)<<bit;break;
                }
    }
    CHECK(orphan_mask);
    const uint32_t ow=word(orphan_map,orphan_slot),os=word(orphan_map,0u);
    for(unsigned j=0u;j<4u;++j) {
        orphan_map[4u*orphan_slot+j]=(uint8_t)((ow&~orphan_mask)>>(24u-8u*j));
        orphan_map[j]=(uint8_t)((os+orphan_mask)>>(24u-8u*j));
    }
    CHECK(vol->check(session,0u,&errors)==IFS_FS_CORRUPT && errors);
    for(unsigned j=0u;j<4u;++j) {
        orphan_map[4u*orphan_slot+j]=(uint8_t)(ow>>(24u-8u*j));
        orphan_map[j]=(uint8_t)(os>>(24u-8u*j));
    }
    CHECK(vol->check(session,0u,&errors)==IFS_FS_OK && !errors);
    CHECK(core->unmount(session)==IFS_FS_OK);
    CHECK(core->mount(&h,&session,&info)==IFS_FS_OK);
    CHECK(map->plan(session,"/",10u,&plan)==IFS_FS_OK && plan);
    /* Fail on the dirty-root barrier, before switching a header. */
    uint8_t pristine[1024];memcpy(pristine,media.bytes,sizeof pristine);
    media.fail_flush=media.flushes+3u;
    CHECK(map->execute(session,plan,&moved)==IFS_FS_IO_ERROR);
    map->release_plan(session,plan);plan=NULL;
    CHECK(core->unmount(session)==IFS_FS_OK);
    media.fail_flush=0u;
    CHECK(core->mount(&ro,&session,&info)==IFS_FS_BUSY && !session);
    CHECK(core->mount(&h,&session,&info)==IFS_FS_OK && session);
    CHECK(core->stat(session,"/A.BIN",&entry)!=IFS_FS_OK);
    uint64_t repaired=0u;
    CHECK(!memcmp(media.bytes,pristine,sizeof pristine)&&word(r,78u)==0u);
    /* No metadata may be written if a referenced native page is bad. */
    uint8_t *map_bytes=media.bytes+(uint64_t)word(r,79u)*512u;
    map_bytes[101]^=1u;
    before=media.writes;
    CHECK(map->recover(session,0u,&repaired)==IFS_FS_CORRUPT &&
          !repaired && media.writes==before);
    map_bytes[101]^=1u;
    CHECK(map->recover(session,0u,&repaired)==IFS_FS_OK && repaired);
    CHECK(!memcmp(media.bytes,pristine,sizeof pristine)&&word(r,78u)==UINT32_MAX);
    CHECK(vol->check(session,0u,&errors)==IFS_FS_OK && !errors);
    CHECK(map->plan(session,"/",10u,&plan)==IFS_FS_OK && plan);
    CHECK(map->execute(session,plan,&moved)==IFS_FS_OK);
    CHECK(map->verify(session,plan)==IFS_FS_OK);
    map->release_plan(session,plan);plan=NULL;
    CHECK(core->unmount(session)==IFS_FS_OK);
    CHECK(core->mount(&ro,&session,&info)==IFS_FS_OK && session);
    for(unsigned i=0u;i<4u;++i) {
        CHECK(core->read(session,"/A.BIN",(uint64_t)i*sizeof(a),copy,sizeof(copy))==IFS_FS_OK);
        CHECK(!memcmp(a,copy,sizeof(a)));
        CHECK(core->read(session,"/B.BIN",(uint64_t)i*sizeof(b),copy,sizeof(copy))==IFS_FS_OK);
        CHECK(!memcmp(b,copy,sizeof(b)));
    }
    CHECK(map->map(session,"/A.BIN",0u,ex,2u,&written)==IFS_FS_OK && written==2u);
    CHECK(ex[1].physical_offset==ex[0].physical_offset+ex[0].length);
    CHECK(core->read(session,"/Dir/Sub/Leaf.bin",0u,copy,sizeof(nested))==IFS_FS_OK &&
          !memcmp(copy,nested,sizeof(nested)));
    CHECK(vol->check(session,0u,&errors)==IFS_FS_OK && !errors);
    CHECK(!allocation_test(session,media.size,info.free_bytes,info.block_bytes));
    CHECK(core->unmount(session)==IFS_FS_OK);
    result=0;
done:
    free(media.bytes);return result;
}
/* A 4096-byte header holds 968 data pointers. Cross that boundary,
 * relocate the continuation and remount through a 512-byte device. */
static int large_blocks(const IfsFsCoreOpsV2 *core,const IfsFsVolumeOpsV2 *vol,
                        const IfsFsDefragOpsV2 *defrag,unsigned dos)
{
    int result=1;
    Media media={.size=16u*1024u*1024u,.sector=4096u};
    media.bytes=calloc(1,(size_t)media.size);
    if(!media.bytes)return 1;
    IfsFsHostRuntimeV2 h={
        .abi_version=IFS_FS_HOST_ABI_V2,.structure_bytes=sizeof(h),
        .capabilities=IFS_FS_HOST_EXCLUSIVE|IFS_FS_HOST_DURABLE,
        .volume_bytes=media.size,.logical_sector_bytes=4096u,
        .physical_sector_bytes=4096u,.maximum_transfer_bytes=4096u,
        .context=&media,.read_at=rd,.write_at=wr,.flush=flush,
        .allocate=alloc,.release=rel
    };
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    void *session=NULL,*plan=NULL;
    uint64_t errors=0,moved=0;
    uint8_t data[65536],copy[65536];
    CHECK(vol->format(&h,dos,"Wide",0)==IFS_FS_OK);
    const uint8_t *root=media.bytes+word(media.bytes,2u)*4096u;
    CHECK(word(root,3u)==968u && word(root,974u)==UINT32_MAX);
    CHECK(core->mount(&h,&session,&info)==IFS_FS_OK && info.block_bytes==4096u);
    CHECK(core->create(session,"/DIR",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_OK);
    CHECK(core->create(session,"/FILE",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    for(unsigned i=0;i<62;i++){
        memset(data,i+1u,sizeof data);
        CHECK(core->write(session,"/FILE",(uint64_t)i*sizeof data,data,sizeof data)==IFS_FS_OK);
        if(!i)CHECK(core->create(session,"/OTHER",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    }
    CHECK(core->rename(session,"/FILE","/DIR/TEST")==IFS_FS_OK);
    CHECK(!vol->check(session,0,&errors)&&!errors);
    CHECK(!defrag->plan(session,"/",10,&plan)&&plan);
    CHECK(!defrag->execute(session,plan,&moved)&&moved>=62u*sizeof data);
    CHECK(!defrag->verify(session,plan));
    defrag->release_plan(session,plan);plan=NULL;
    CHECK(!core->unmount(session));session=NULL;
    media.sector=h.logical_sector_bytes=h.physical_sector_bytes=512u;
    CHECK(!core->mount(&h,&session,&info)&&info.block_bytes==4096u);
    for(unsigned i=0;i<62;i++){
        memset(data,i+1u,sizeof data);
        CHECK(!core->read(session,"/DIR/TEST",(uint64_t)i*sizeof data,copy,sizeof copy));
        CHECK(!memcmp(copy,data,sizeof copy));
    }
    CHECK(!core->truncate(session,"/DIR/TEST",4097u));
    CHECK(!core->remove(session,"/DIR/TEST"));
    CHECK(!core->remove(session,"/DIR"));
    CHECK(!core->remove(session,"/OTHER"));
    CHECK(!vol->check(session,0,&errors)&&!errors);
    CHECK(!core->unmount(session));session=NULL;
    result=0;
done:
    if(plan)defrag->release_plan(session,plan);
    if(session)(void)core->unmount(session);
    free(media.bytes);
    return result;
}

/* A failed barrier loses every write since the previous successful flush.
 * Cold-mount the durable image for all six publication boundaries and both
 * policies. The earlier test separately covers writes surviving a failed flush.
 */
static int power_loss_test(const IfsFsCoreOpsV2 *core,const IfsFsVolumeOpsV2 *vol,
                           const IfsFsDefragOpsV2 *defrag,uint32_t policy,unsigned boundary,unsigned sector,unsigned physical,uint32_t dos,unsigned block)
{
    Media media={.size=8192u*512u,.sector=sector};
    media.bytes=calloc(1,(size_t)media.size);
    media.durable=calloc(1,(size_t)media.size);
    int result=1;
    void *session=NULL,*plan=NULL;
    CHECK(media.bytes && media.durable);
    IfsFsHostRuntimeV2 h={
        .abi_version=IFS_FS_HOST_ABI_V2,.structure_bytes=sizeof(h),
        .capabilities=IFS_FS_HOST_EXCLUSIVE|IFS_FS_HOST_DURABLE,
        .volume_bytes=media.size,.logical_sector_bytes=sector,
        .physical_sector_bytes=sector,.maximum_transfer_bytes=4096u,
        .context=&media,.read_at=rd,.write_at=wr,.flush=flush,
        .allocate=alloc,.release=rel
    },ro=h;
    ro.capabilities=IFS_FS_HOST_READ_ONLY;ro.write_at=NULL;ro.flush=NULL;
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof(info)};
    uint8_t a[8192],b[8192],copy[8192];
    for(size_t i=0;i<sizeof(a);++i){a[i]=(uint8_t)(i*13u+3u);b[i]=(uint8_t)(i*29u+7u);}
    h.physical_sector_bytes=ro.physical_sector_bytes=physical;
    IfsFsHostRuntimeV2 writer=h;
    media.sector=writer.logical_sector_bytes=block;
    CHECK(vol->format(&writer,dos,"POWERLOSS",0u)==IFS_FS_OK);
    media.sector=sector;
    uint8_t boot[8192];
    memcpy(boot,media.bytes,2u*block);
    CHECK(core->mount(&h,&session,&info)==IFS_FS_OK && info.block_bytes==block);
    CHECK(core->create(session,"/A",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    CHECK(core->create(session,"/B",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    for(unsigned i=0;i<4u;++i){
        CHECK(core->write(session,"/A",(uint64_t)i*sizeof(a),a,sizeof(a))==IFS_FS_OK);
        CHECK(core->write(session,"/B",(uint64_t)i*sizeof(b),b,sizeof(b))==IFS_FS_OK);
    }
    CHECK(vol->sync(session)==IFS_FS_OK);
    IfsFsExtentV2 ext[2];uint32_t n=0u;
    CHECK(defrag->map(session,"/A",sizeof(a)/block-1u,ext,2u,&n)==IFS_FS_OK && n==2u);
    CHECK(ext[1].physical_offset!=ext[0].physical_offset+ext[0].length);
    CHECK(defrag->plan(session,"/",policy,&plan)==IFS_FS_OK && plan);
    media.write_sector=physical;
    media.fail_flush=media.flushes+boundary;
    uint64_t moved=0u;
    CHECK(defrag->execute(session,plan,&moved)==IFS_FS_IO_ERROR);
    defrag->release_plan(session,plan);plan=NULL;
    CHECK(core->unmount(session)==IFS_FS_OK);session=NULL;
    memcpy(media.bytes,media.durable,(size_t)media.size);
    media.fail_flush=0u;
    CHECK(!memcmp(boot,media.bytes,2u*block));
    CHECK(word(media.bytes+(uint64_t)word(boot,2u)*block,block/4u-50u)==(boundary>=4u?0u:UINT32_MAX));
    if(boundary>=4u){
        CHECK(core->mount(&ro,&session,&info)==IFS_FS_BUSY && !session);
    } else {
        CHECK(core->mount(&ro,&session,&info)==IFS_FS_OK && session);
        CHECK(core->unmount(session)==IFS_FS_OK);session=NULL;
    }
    CHECK(core->mount(&h,&session,&info)==IFS_FS_OK && session);
    uint64_t repaired=0u,errors=UINT64_MAX;
    CHECK(defrag->recover(session,0u,&repaired)==IFS_FS_OK);
    CHECK((repaired!=0u)==(boundary>=4u));
    CHECK(!memcmp(boot,media.bytes,2u*block));
    CHECK(word(media.bytes+(uint64_t)word(boot,2u)*block,block/4u-50u)==UINT32_MAX);
    CHECK(defrag->recover(session,0u,&repaired)==IFS_FS_OK&&!repaired);
    CHECK(vol->check(session,0u,&errors)==IFS_FS_OK && !errors);
    CHECK(defrag->plan(session,"/",policy,&plan)==IFS_FS_OK && plan);
    CHECK(defrag->execute(session,plan,&moved)==IFS_FS_OK);
    CHECK(defrag->verify(session,plan)==IFS_FS_OK);
    defrag->release_plan(session,plan);plan=NULL;
    CHECK(core->unmount(session)==IFS_FS_OK);session=NULL;
    CHECK(core->mount(&ro,&session,&info)==IFS_FS_OK);
    for(unsigned i=0;i<4u;++i){
        CHECK(core->read(session,"/A",(uint64_t)i*sizeof(a),copy,sizeof(a))==IFS_FS_OK && !memcmp(copy,a,sizeof(a)));
        CHECK(core->read(session,"/B",(uint64_t)i*sizeof(b),copy,sizeof(b))==IFS_FS_OK && !memcmp(copy,b,sizeof(b)));
    }
    CHECK(vol->check(session,0u,&errors)==IFS_FS_OK && !errors);
    CHECK(!allocation_test(session,media.size,info.free_bytes,info.block_bytes));
    CHECK(core->unmount(session)==IFS_FS_OK);session=NULL;
    result=0;
done:
    if(plan && session)defrag->release_plan(session,plan);
    if(session)core->unmount(session);
    free(media.durable);free(media.bytes);
    if(result)fprintf(stderr,"FFS power loss: policy %u boundary %u failed\n",policy,boundary);
    return result;
}
int main(void)
{
    const IfsFsModuleApiV2 *api=infiltrator_filesystem_api_v2();
    const IfsFsCoreOpsV2 *core;
    const IfsFsVolumeOpsV2 *volume;
    const IfsFsDefragOpsV2 *defrag;
    if(!ifs_fs_api_v2_valid(api,"ffs"))return 1;
    const IfsFsFormatChoicesOpsV2 *choices=ifs_fs_format_choices_v2(api);
    if(!choices)return 1;
    const uint32_t variants[]={1u,3u,5u,7u};
    IfsFsFormatChoiceV2 choice={.structure_bytes=sizeof choice};
    for(uint32_t i=0;i<4u;++i) {
        if(choices->get_choice(i,&choice)!=IFS_FS_OK ||
           !ifs_fs_format_choice_v2_valid(&choice) ||
           choice.profile.format_variant!=variants[i] ||
           choice.profile.probe_variant!=variants[i] ||
           choice.alternate_probe_variant!=variants[i])return 1;
    }
    if(choices->get_choice(4u,&choice)!=IFS_FS_END)return 1;
    core=(const IfsFsCoreOpsV2 *)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);
    volume=(const IfsFsVolumeOpsV2 *)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    defrag=(const IfsFsDefragOpsV2 *)ifs_fs_group_v2(api,IFS_FS_GROUP_DEFRAG);
    if(!core || !core->probe || !core->mount || !core->unmount ||
       !core->stat || !core->directory_entry || !core->read || !core->write ||
       !core->create || !core->remove || !core->rename || !core->truncate ||
       !volume || !volume->query || !volume->sync ||
       !volume->format || !volume->check || volume->repair ||
       !defrag || defrag->header.capabilities!=IFS_FS_DEFRAG_ALL ||
       !defrag->map || !defrag->plan || !defrag->execute || !defrag->verify ||
       !defrag->recover || !defrag->release_plan ||
       (api->runtime_profiles & IFS_FS_PROFILE_KERNEL) ||
       api->group_mask!=(IFS_FS_GROUP_BIT(IFS_FS_GROUP_CORE)|
                        IFS_FS_GROUP_BIT(IFS_FS_GROUP_FORMAT_PROFILE)|
                        IFS_FS_GROUP_BIT(IFS_FS_GROUP_VOLUME)|
                        IFS_FS_GROUP_BIT(IFS_FS_GROUP_DEFRAG)|
                        IFS_FS_GROUP_BIT(IFS_FS_GROUP_ALLOCATION))) {
        fputs("FFS Common V2 capability contract invalid\n",stderr);
        return 1;
    }
    const IfsFsFormatProfileOpsV2 *format=(const void *)ifs_fs_group_v2(
        api,IFS_FS_GROUP_FORMAT_PROFILE);
    IfsFsFormatProfileV2 p={.structure_bytes=sizeof p};
    if(!format || !format->get_default || format->get_default(&p) ||
       !ifs_fs_format_profile_v2_valid(&p) || p.format_variant!=1u ||
       p.probe_variant!=1u || p.exact_block_bytes!=0u)return 1;
    for(unsigned dos=1u;dos<=7u;dos+=2u){
        if(format_test(core,volume,8192u,512u,dos) ||
           format_test(core,volume,131072u,512u,dos) ||
           format_test(core,volume,131072u,4096u,dos) ||
           large_blocks(core,volume,defrag,dos))return 1;
        for(unsigned policy=0u;policy<=10u;policy+=10u)
            for(unsigned boundary=1u;boundary<=6u;++boundary)
                if(power_loss_test(core,volume,defrag,policy,boundary,512u,512u,dos,512u) ||
                   power_loss_test(core,volume,defrag,policy,boundary,4096u,4096u,dos,512u) ||
                   power_loss_test(core,volume,defrag,policy,boundary,4096u,4096u,dos,4096u) ||
                   power_loss_test(core,volume,defrag,policy,boundary,512u,4096u,dos,512u))return 1;
        printf("FFS DOS%u format, case folding, growth, relocation and replay PASS\n",dos);
    }
    puts("FFS-4096-HOST-REPLAY-AND-FRAGMENTED-FILES-PASS");
    puts("FFS-NATIVE-BITMAP-SIX-BARRIERS-512-512E-4KN-BOTH-POLICIES-PASS");
    puts("FFS-DOS1-FORMAT-BOOT-CHECKSUM-BITMAP-EXTENSION-AND-MOUNT-PASS");
    puts("FFS-STRICT-COMMON-V2-CONTRACT-PASS");
    return 0;
}
