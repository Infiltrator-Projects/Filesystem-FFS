/* SPDX-License-Identifier: GPL-3.0-or-later
 * Produce an interrupted transaction with the actual previous release.
 * Verify that the current provider still rejects damaged legacy records
 * and recovers the original files after a cold reopen. */
#define main ffs_contract_tests
#include "test_ffs_common.c"
#undef main
#include <dlfcn.h>
int main(int argc,char **argv)
{
    if(argc!=2)return 2;
    void *prev=dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);
    if(!prev)return 2;
    IfsFsModuleApiEntryV2 entry=NULL;void *sym=dlsym(prev,IFS_FS_COMMON_EXPORT_V2);
    if(!sym||sizeof entry!=sizeof sym)return 2;
    memcpy(&entry,&sym,sizeof entry);
    const IfsFsModuleApiV2 *api=entry(),*current=infiltrator_filesystem_api_v2();
    if(!ifs_fs_api_v2_valid(api,"ffs")||api==current)return 2;
    const IfsFsCoreOpsV2 *core=(const void *)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);
    const IfsFsVolumeOpsV2 *vol=(const void *)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    const IfsFsDefragOpsV2 *d=(const void *)ifs_fs_group_v2(api,IFS_FS_GROUP_DEFRAG);
    int result=1;
    Media m={.size=8192u*512u,.sector=512u};m.bytes=calloc(1,m.size);
    CHECK(m.bytes&&core&&vol&&d);
    IfsFsHostRuntimeV2 h={
        .abi_version=IFS_FS_HOST_ABI_V2,.structure_bytes=sizeof h,
        .capabilities=IFS_FS_HOST_EXCLUSIVE|IFS_FS_HOST_DURABLE,
        .volume_bytes=m.size,.logical_sector_bytes=512u,.physical_sector_bytes=512u,
        .maximum_transfer_bytes=4096u,.context=&m,.read_at=rd,.write_at=wr,
        .flush=flush,.allocate=alloc,.release=rel
    };
    void *v=NULL,*plan=NULL;
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    uint8_t data[8192],got[8192];memset(data,0x35,sizeof data);
    CHECK(!vol->format(&h,1,"Upgrade",0));
    CHECK(!core->mount(&h,&v,&info));
    CHECK(!core->create(v,"/A",IFS_FS_ENTRY_FILE));
    CHECK(!core->create(v,"/B",IFS_FS_ENTRY_FILE));
    for(unsigned i=0;i<3;i++){
        CHECK(!core->write(v,"/A",i*sizeof data,data,sizeof data));
        CHECK(!core->write(v,"/B",i*sizeof data,data,sizeof data));
    }
    CHECK(!d->plan(v,"/",10,&plan));
    m.fail_flush=m.flushes+3u;
    uint64_t changed=0;
    CHECK(d->execute(v,plan,&changed)==IFS_FS_IO_ERROR);
    d->release_plan(v,plan);CHECK(!core->unmount(v));
    CHECK(!memcmp(m.bytes+512,"IFSFFSR1",8));
    m.fail_flush=0;
    core=(const void *)ifs_fs_group_v2(current,IFS_FS_GROUP_CORE);
    d=(const void *)ifs_fs_group_v2(current,IFS_FS_GROUP_DEFRAG);
    CHECK(!core->mount(&h,&v,&info));
    uint32_t block=word(m.bytes+512,2u);
    CHECK(block>=2u&&block<8191u);
    uint8_t *record=m.bytes+(block+1u)*512u;
    record[101]^=1u;
    unsigned before=m.writes;
    CHECK(d->recover(v,0,&changed)==IFS_FS_CORRUPT&&!changed&&m.writes==before);
    record[101]^=1u;
    CHECK(!d->recover(v,0,&changed)&&changed);
    CHECK(!d->recover(v,0,&changed)&&!changed);
    for(unsigned i=0;i<3;i++){
        CHECK(!core->read(v,"/A",i*sizeof data,got,sizeof got)&&!memcmp(got,data,sizeof data));
        CHECK(!core->read(v,"/B",i*sizeof data,got,sizeof got)&&!memcmp(got,data,sizeof data));
    }
    CHECK(!core->unmount(v));
    puts("FFS 1.0.39 interrupted upgrade and damaged legacy record refusal PASS");
    result=0;
done:
    free(m.bytes);dlclose(prev);return result;
}
