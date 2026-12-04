/* M6ao: real listing/cache/backend. CACHE-API fault sweep and checksum-valid
 * hostile runtime metadata; not a general fsck or power-loss test. */
#define AURAFS_TAIL_FIXTURE_ONLY
#include "test_aurafs_truncate_tail.c"
static struct vfs_dirent out[100], expected[100];
static unsigned shapes, failures;
static int backend_fault(void *c, uint64_t lba, uint32_t n, void *buf) { return rd(c,lba,n,buf); }
static void unchanged(uint64_t root, uint64_t cursor, int writes_before, int flush_before) {
    assert(!aurafs_open_admission.state && bm.tree_root_lba==root && bm.next_free_block==cursor);
    assert(format_write_count==writes_before && flush_calls==flush_before);
}
static void sweep(int dual, int count) {
    fail_read_at=fail_write_at=0; format_fault_reset();allow_dual=dual;assert(btrfs_init(0)==0);
    assert(btrfs_mkdir(NULL,"listing")==0);
    for(int i=0;i<count;i++) {
        char name[64];snprintf(name,sizeof(name),"listing/entry-%03d",i);
        struct vnode *v=btrfs_create(NULL,name);assert(v);
        char bytes[32];memset(bytes,i,sizeof(bytes));assert(btrfs_write(v,0,bytes,(uint64_t)(i%31+1))==i%31+1);
    }
    assert(btrfs_sync(NULL)==0);struct vnode *dir=btrfs_lookup(NULL,"listing");assert(dir);
    uint64_t root=bm.tree_root_lba,cursor=bm.next_free_block;
    for(int caplane=0;caplane<2;caplane++) {
        int cap=caplane?1:100;
        memset(expected,0xa5,sizeof(expected));read_calls=0;
        int n=btrfs_ops.readdir(dir,expected,cap);assert(n==(caplane && count?1:count));
        unsigned calls=read_calls;assert(calls>0 && calls<1000);
        for(unsigned nth=1;nth<=calls;nth++) {
            bc_init();fail_read_at=nth;read_calls=0;memset(out,0xa5,sizeof(out));
            int w=format_write_count,f=flush_calls;
            assert(btrfs_ops.readdir(dir,out,cap)==-EIO);
            fail_read_at=0;unchanged(root,cursor,w,f);
            /* No all-buffer rollback: already copied entries/partial failing
             * entry may remain, but NEVER return success/zero on this fault. */
            assert(btrfs_ops.readdir(dir,out,cap)==n && !memcmp(out,expected,(size_t)n*sizeof(*out)));
            failures++;
        }
        audit_oom=1;int w=format_write_count,f=flush_calls;read_calls=0;
        assert(btrfs_ops.readdir(dir,out,cap)==-EIO && read_calls==0);
        audit_oom=0;unchanged(root,cursor,w,f);failures++;
    }
    /* Real backend root failure, distinct from cache API seam. */
    bc_init();guard_fail_root=root;int w=format_write_count,f=flush_calls;
    assert(btrfs_ops.readdir(dir,out,100)==-EIO);guard_fail_root=0;unchanged(root,cursor,w,f);failures++;
    assert(btrfs_ops.readdir(dir,out,100)==count);
    assert(btrfs_sync(NULL)==0 && btrfs_init(0)==0);dir=btrfs_lookup(NULL,"listing");assert(dir && btrfs_ops.readdir(dir,out,100)==count);
    shapes++;
}
static void reseal(uint8_t *blk) { ksha256(blk,BTRFS_CSUM_OFFSET,blk+BTRFS_CSUM_OFFSET); }
static void malformed(int dual) {
    fail_read_at=0;format_fault_reset();allow_dual=dual;assert(btrfs_init(0)==0);
    assert(btrfs_mkdir(NULL,"listing")==0);struct vnode *v=btrfs_create(NULL,"listing/entry");assert(v && btrfs_write(v,0,"ABC",3)==3);
    assert(btrfs_sync(NULL)==0);struct vnode *dir=btrfs_lookup(NULL,"listing");assert(dir);
    uint64_t root=bm.tree_root_lba,cursor=bm.next_free_block;
    uint64_t path[BTRFS_MAX_LEVELS];int ci[BTRFS_MAX_LEVELS],depth;
    uint8_t blk[BTRFS_NODE_SIZE],save[BTRFS_NODE_SIZE];
    assert(tree_descend(root,dir->inode_id,BTRFS_ITYPE_DIR,name_hash((const uint8_t *)"entry",5),path,ci,&depth,blk)==0);
    uint64_t leaf=r64(blk+24);int idx=leaf_find(blk,dir->inode_id,BTRFS_ITYPE_DIR,name_hash((const uint8_t *)"entry",5));assert(idx>=0);
    memcpy(save,disk+leaf,sizeof(save));uint64_t o,off;uint32_t t,dd,ds;leaf_get(blk,idx,&o,&t,&off,&dd,&ds);
    for(int kind=0;kind<10;kind++) {
        memcpy(blk,save,sizeof(blk));uint8_t *item=blk+36+idx*28;
        if(kind==0)w32(blk+32,MAX_LEAF_ITEMS+1);
        if(kind==1)w32(item+20,BTRFS_CSUM_OFFSET);
        if(kind==2)w32(item+24,BTRFS_NODE_SIZE);
        if(kind==3)w32(blk+dd+12,ds+1);
        if(kind==4)blk[dd+16]=0;
        if(kind==5)blk[dd+16]='/';
        if(kind==6)w32(blk+dd+8,99);
        if(kind==7)w64(blk+dd,0);
        if(kind==8)w32(item+24,8);
        if(kind==9)w64(blk+24,leaf+BTRFS_NODE_SIZE);
        reseal(blk);memcpy(disk+leaf,blk,sizeof(blk));bc_init();
        int w=format_write_count,f=flush_calls;assert(btrfs_ops.readdir(dir,out,100)==-EIO);unchanged(root,cursor,w,f);failures++;
        memcpy(disk+leaf,save,sizeof(save));bc_init();assert(btrfs_ops.readdir(dir,out,100)==1 && out[0].size==3);
    }
    /* Referenced inode absent/short/oversized must not fabricate size0. */
    assert(tree_descend(root,v->inode_id,BTRFS_ITYPE_INODE,0,path,ci,&depth,blk)==0);
    leaf=r64(blk+24);idx=leaf_find(blk,v->inode_id,BTRFS_ITYPE_INODE,0);assert(idx>=0);memcpy(save,disk+leaf,sizeof(save));
    for(int kind=0;kind<3;kind++) {
        memcpy(blk,save,sizeof(blk));uint8_t *item=blk+36+idx*28;
        if(kind==0)w32(item+24,INODE_REC_SIZE-1);
        if(kind==1)w32(item+24,INODE_REC_SIZE+1);
        if(kind==2)w32(item+16,99);
        reseal(blk);memcpy(disk+leaf,blk,sizeof(blk));bc_init();
        assert(btrfs_ops.readdir(dir,out,100)==-EIO && !aurafs_open_admission.state);failures++;
        memcpy(disk+leaf,save,sizeof(save));bc_init();assert(btrfs_ops.readdir(dir,out,100)==1 && out[0].size==3);
    }
    /* Cycle/invalid type/cardinality rejected within bounded traversal. */
    memcpy(save,disk+root,sizeof(save));
    for(int kind=0;kind<4;kind++) {
        memset(blk,0,sizeof(blk));w32(blk+4,BTRFS_BLK_MAGIC);w64(blk+24,root);w32(blk+12,BT_ROOT);w32(blk+32,1);
        w64(blk+36+24,root);
        if(kind==1)w32(blk+12,BT_DATA);
        if(kind==2)w32(blk+32,MAX_NODE_PTRS+1);
        if(kind==3)w64(blk+36+24,cursor);
        reseal(blk);memcpy(disk+root,blk,sizeof(blk));bc_init();
        assert(btrfs_ops.readdir(dir,out,100)==-EIO && !aurafs_open_admission.state);failures++;
        memcpy(disk+root,save,sizeof(save));bc_init();assert(btrfs_ops.readdir(dir,out,100)==1);
    }
    assert(btrfs_sync(NULL)==0 && btrfs_init(0)==0);shapes++;
}
int main(void) {
    const struct blkdev_ops ops={.read=backend_fault,.write=wr,.sector_count=capacity,.flush=device_flush};
    assert(blkdev_register("aurafs-readdir-errors",&ops,NULL,512)==0);
    for(int dual=0;dual<2;dual++){sweep(dual,0);sweep(dual,1);sweep(dual,80);malformed(dual);}
    printf("AuraFS M6ao: PASS (%u shapes, %u checked faults; legacy/v2 empty/single/multileaf/cap, every cache read+backend root+OOM, malformed dir/inode/node/cycle, negative not empty/size0 and retry)\n",shapes,failures);return 0;
}
