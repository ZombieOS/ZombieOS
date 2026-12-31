/* Small files on clean ext volumes. ext3/4 use an internal journal.
 * ext2 orders its copy-on-write file data and bitmap/inode/directory writes
 * with the on-disk clean bit cleared until the last successful flush. */
#include "ext_transaction.h"
#include <stddef.h>
#include <string.h>

#define BIT_CSUM 0x400u
#define EXTENTS 0x80000u
#define MAX_SAVE 8192u
extern int64_t zos_tls_time(void);

struct volume {
    struct ext_transaction t;
    uint32_t first, blocks_per_group, inodes_per_group, inode_count, inode_size;
    uint32_t desc_size, seed, first_ino, bitmap, imap, itable, group_end;
    uint8_t *sb, *gd, *bm, *im;
    bool pointers, journal;
    uint32_t first_allocatable;
};
static struct volume fs;
static uint8_t scratch[EXT_BLOCK_MAX];

static uint16_t r16(const uint8_t *p) { return p[0] | (uint16_t)p[1] << 8; }
static uint32_t r32(const uint8_t *p) { return r16(p) | (uint32_t)r16(p+2) << 16; }
static void w16(uint8_t *p,uint16_t n) { p[0]=n; p[1]=n>>8; }
static void w32(uint8_t *p,uint32_t n) { w16(p,n); w16(p+2,n>>16); }

static uint32_t crc(uint32_t state,const void *buffer,unsigned n) {
    const uint8_t *p=buffer;
    while(n--) {
        state ^= *p++;
        for(unsigned bit=0;bit<8;++bit) state=(state>>1)^((0u-(state&1u))&0x82f63b78u);
    }
    return state;
}

bool zos_ext_block_io(const struct ext_transaction *t,bool write,uint32_t block,uint8_t *data) {
    uint32_t sectors=t->block_size/512;
    uint64_t lba=(uint64_t)block*sectors;
    if(block>=t->blocks || lba+sectors>t->length ||
       (uint64_t)t->base+lba+sectors > (uint64_t)UINT32_MAX+1) return false;
    for(uint32_t i=0;i<sectors;++i)
        if(!zos_storage_io(write ? 1 : 0,t->base+(uint32_t)lba+i,data+512*i)) return false;
    return true;
}
static uint8_t *change(uint32_t block) {
    struct ext_transaction *t=&fs.t;
    for(unsigned i=0;i<t->changed_count;++i)
        if(t->changed[i].block==block) return t->changed[i].data;
    if(t->changed_count==EXT_CHANGES) return NULL;
    struct ext_block_change *entry=&t->changed[t->changed_count];
    if(!zos_ext_block_io(t,false,block,entry->data)) return NULL;
    entry->block=block;
    ++t->changed_count;
    return entry->data;
}
static bool marked(const uint8_t *map,uint32_t bit) { return (map[bit>>3] & (1u<<(bit&7))) != 0; }
static void mark(uint8_t *map,uint32_t bit,bool used) {
    uint8_t mask=1u<<(bit&7);
    if(used) map[bit>>3]|=mask; else map[bit>>3]&=(uint8_t)~mask;
}
static unsigned ceil_blocks(uint32_t size) {
    return (uint32_t)(((uint64_t)size+fs.t.block_size-1)/fs.t.block_size);
}
static uint32_t inode_seed(uint32_t number,const uint8_t *p) {
    uint8_t n[4];
    w32(n,number);
    return crc(crc(fs.seed,n,4),p+100,4);
}
static bool inode_crc(uint32_t number,uint8_t *p,bool update) {
    if(fs.pointers) return true;
    unsigned extra=fs.inode_size>128 ? r16(p+128) : 0;
    if(extra>fs.inode_size-128) return false;
    bool hi=extra>=4;
    uint32_t old=r16(p+124);
    w16(p+124,0);
    if(hi) { old|=(uint32_t)r16(p+130)<<16; w16(p+130,0); }
    uint32_t calculated=crc(inode_seed(number,p),p,fs.inode_size);
    if(!hi) calculated&=65535;
    w16(p+124,calculated);
    if(hi) w16(p+130,calculated>>16);
    return update || calculated==old;
}
static bool gd_crc(bool update) {
    if(fs.pointers) return true;
    uint8_t group[4]={0};
    uint16_t old=r16(fs.gd+30);
    w16(fs.gd+30,0);
    uint16_t value=crc(crc(fs.seed,group,4),fs.gd,fs.desc_size);
    w16(fs.gd+30,value);
    return update || value==old;
}
static bool bitmap_crc(uint8_t *map,bool inode,bool update) {
    if(fs.pointers) return true;
    unsigned n=inode ? fs.inodes_per_group : fs.blocks_per_group;
    unsigned lo=inode?26:24,hi=inode?58:56;
    uint32_t old=r16(fs.gd+lo),value=crc(fs.seed,map,n/8);
    if(fs.desc_size==64) old|=(uint32_t)r16(fs.gd+hi)<<16; else value&=65535;
    if(update) {
        w16(fs.gd+lo,value);
        if(fs.desc_size==64) w16(fs.gd+hi,value>>16);
    }
    return update || value==old;
}

static uint8_t *inode(uint32_t n,bool existing) {
    if(!n || n>fs.inodes_per_group || (existing && !marked(fs.im,n-1))) return NULL;
    uint64_t offset=(uint64_t)(n-1)*fs.inode_size;
    uint8_t *p=change(fs.itable+offset/fs.t.block_size);
    if(!p) return NULL;
    p+=offset%fs.t.block_size;
    if(existing && (r32(p+20) || !r16(p+26) || !inode_crc(n,p,false))) return NULL;
    return p;
}
/* Require a complete, nonsparse file with an inline extent tree. */
static bool extent_tree(const uint8_t *p,uint32_t logicals) {
    if(fs.pointers) {
        if (logicals>12 || r32(p+88) || r32(p+92) || r32(p+96)) return false;
        for(unsigned i=0;i<12;i++) {
            uint32_t b=r32(p+40+i*4);
            if(i<logicals ? (b<=fs.first || b>=fs.t.blocks) : b!=0) return false;
        }
        return true;
    }
    const uint8_t *h=p+40;
    if(r16(h)!=0xf30a || r16(h+2)>4 || r16(h+4)!=4 || r16(h+6)!=0) return false;
    uint32_t end=0;
    for(unsigned i=0;i<r16(h+2);++i) {
        const uint8_t *e=h+12+12*i;
        uint32_t len=r16(e+4),start=r32(e+8);
        if(r32(e)!=end || !len || len>32768 || r16(e+6)!=0 || start<=fs.first ||
           (uint64_t)start+len>fs.t.blocks) return false;
        end+=len;
    }
    return end==logicals;
}
static uint32_t mapped(const uint8_t *inode,uint32_t logical) {
    if(fs.pointers) return logical<12 ? r32(inode+40+logical*4) : 0;
    const uint8_t *h=inode+40;
    for(unsigned i=0;i<r16(h+2);++i) {
        const uint8_t *e=h+12+12*i;
        uint32_t first=r32(e);
        if(logical>=first && logical-first<r16(e+4)) return r32(e+8)+logical-first;
    }
    return 0;
}

static bool setup(uint32_t base,uint32_t length) {
    struct ext_transaction *t=&fs.t;
    t->base=base; t->length=length; t->changed_count=0;
    if(length<4 || (uint64_t)base+length>(uint64_t)UINT32_MAX+1 ||
       !zos_storage_io(0,base+2,scratch)) return false;
    unsigned log=r32(scratch+24);
    if(log>2 || r16(scratch+56)!=0xef53) return false;
    t->block_size=1024u<<log;
    t->super_block=1024/t->block_size; t->super_offset=1024%t->block_size;
    t->blocks=r32(scratch+4);
    if((uint64_t)t->blocks*(t->block_size/512)>length) return false;
    fs.sb=change(t->super_block);
    if(!fs.sb) return false;
    fs.sb+=t->super_offset;
    const uint8_t *s=fs.sb;
    uint32_t inc=r32(s+96),ro=r32(s+100),compat=r32(s+92);
    fs.pointers=(inc&0x40)==0;
    fs.journal=(compat&4)!=0;
    if(fs.pointers) {
        if (inc!=2 || (compat&~0x3cu) || (ro&~3u)) return false;
    } else if ((compat & ~0x103cu) || !fs.journal || (inc & ~0x22c2u) ||
               (inc&0x42)!=0x42 || (ro&~0x46bu) || !(ro&BIT_CSUM) || s[373]!=1 ||
               crc(UINT32_MAX,s,1020)!=r32(s+1020)) return false;
    if(r32(s+4)!=t->blocks || r32(s+24)!=log || r32(s+28)!=log || r16(s+56)!=0xef53 ||
       r32(s+76)!=1 || r16(s+58)!=1 || r32(s+72)!=0 || r32(s+232)!=0 ||
       r32(s+336) || r32(s+340) || r32(s+344) ||
       r32(s+224)!=(fs.journal?8u:0u) || r32(s+228)!=0) return false;
    fs.first=r32(s+20); fs.inode_size=r16(s+88);
    fs.inode_count=r32(s); fs.blocks_per_group=r32(s+32); fs.inodes_per_group=r32(s+40);
    fs.first_ino=r32(s+84);
    if(fs.first!=(log?0u:1u) || !fs.blocks_per_group || fs.blocks_per_group>t->block_size*8 ||
       fs.blocks_per_group%8 || !fs.inodes_per_group || fs.inodes_per_group>t->block_size*8 ||
       fs.inodes_per_group%8 || fs.first_ino<11 || fs.first_ino>fs.inodes_per_group ||
       fs.inode_size<128 || fs.inode_size>t->block_size || (fs.inode_size & (fs.inode_size-1)) ||
       fs.inode_count<fs.inodes_per_group || t->blocks<=fs.first ||
       r32(s+12)>t->blocks || r32(s+16)>fs.inode_count) return false;
    fs.desc_size=inc&0x80?r16(s+254):32;
    if(fs.desc_size!=32 && fs.desc_size!=64) return false;
    fs.seed=inc&0x2000?r32(s+624):crc(UINT32_MAX,s+104,16);
    fs.gd=change(fs.first+1);
    if(!fs.gd || !gd_crc(false) || (r16(fs.gd+18)&~4u) ||
       (fs.desc_size==64 && (r32(fs.gd+32)||r32(fs.gd+36)||r32(fs.gd+40)||r16(fs.gd+44)||r16(fs.gd+46)||r16(fs.gd+50)))) return false;
    fs.bitmap=r32(fs.gd); fs.imap=r32(fs.gd+4); fs.itable=r32(fs.gd+8);
    unsigned table_blocks=ceil_blocks(fs.inodes_per_group*fs.inode_size);
    uint32_t ngroups=1+(t->blocks-1-fs.first)/fs.blocks_per_group;
    if ((uint64_t)ngroups*fs.inodes_per_group!=fs.inode_count) return false;
    fs.first_allocatable=(uint32_t)(fs.first+1+((uint64_t)ngroups*fs.desc_size+t->block_size-1)/t->block_size);
    if(compat&0x10u) fs.first_allocatable+=r16(s+206);
    if(fs.bitmap<fs.first_allocatable || fs.imap<fs.first_allocatable || fs.itable<fs.first_allocatable) return false;
    if(fs.bitmap<=fs.first+1 || fs.imap<=fs.first+1 || fs.itable<=fs.first+1 ||
       fs.bitmap==fs.imap || (uint64_t)fs.itable+table_blocks>t->blocks ||
       (fs.bitmap>=fs.itable && fs.bitmap-fs.itable<table_blocks) ||
       (fs.imap>=fs.itable && fs.imap-fs.itable<table_blocks)) return false;
    fs.bm=change(fs.bitmap); fs.im=change(fs.imap);
    if(!fs.bm || !fs.im || !bitmap_crc(fs.bm,false,false) || !bitmap_crc(fs.im,true,false)) return false;
    fs.group_end=fs.first+fs.blocks_per_group;
    if(fs.group_end>t->blocks) fs.group_end=t->blocks;
    unsigned free_b=0,free_i=0;
    for(unsigned b=fs.first;b<fs.group_end;++b) if(!marked(fs.bm,b-fs.first)) ++free_b;
    for(unsigned i=0;i<fs.inodes_per_group;++i) if(!marked(fs.im,i)) ++free_i;
    if(free_b!=r16(fs.gd+12) || free_i!=r16(fs.gd+14) || r16(fs.gd+28)>fs.inodes_per_group)
        return false;
    memset(t->journal_map,0,sizeof t->journal_map);
    if(!fs.journal) return true;
    uint8_t *journal=inode(8,true);
    if(!journal || (r16(journal)&0xf000)!=0x8000 || r32(journal+32)!=(fs.pointers?0u:EXTENTS) ||
       r32(journal+108) || r32(journal+4)%t->block_size || r32(journal+4)/t->block_size<EXT_JOURNAL_MAP)
        return false;
    if(fs.pointers) {
        uint32_t indirect=r32(journal+88);
        if(indirect<=fs.first || !zos_ext_block_io(t,false,indirect,scratch)) return false;
    } else if(!extent_tree(journal,r32(journal+4)/t->block_size)) return false;
    for(unsigned i=0;i<EXT_JOURNAL_MAP;++i) {
        t->journal_map[i]=fs.pointers && i>=12 ? r32(scratch+4*(i-12)) : mapped(journal,i);
        if(!t->journal_map[i]) return false;
    }
    /* inode() can add its block to the scratch transaction solely to validate
     * it. Strip this read-only block unless another inode later needs it. */
    t->changed_count=4;
    return zos_ext_journal(t,true);
}

struct position { uint32_t block; unsigned off,keep; };
struct search {
    uint32_t ino; uint8_t type; struct position gap;
};
static unsigned dir_used(unsigned n) { return (8+n+3)&~3u; }
static bool data_block(uint32_t b) {
    if(b<fs.first_allocatable || b>=fs.group_end || b==fs.bitmap || b==fs.imap ||
       (b>=fs.itable && b-fs.itable<ceil_blocks(fs.inodes_per_group*fs.inode_size))) return false;
    for(unsigned j=0;j<EXT_JOURNAL_MAP;++j) if(b==fs.t.journal_map[j]) return false;
    return true;
}
static bool directory(uint32_t number,uint8_t *parent,const uint8_t *name,unsigned n,struct search *out) {
    uint32_t size=r32(parent+4),bs=fs.t.block_size;
    if((r16(parent)&0xf000)!=0x4000 || r32(parent+32)!=(fs.pointers?0u:EXTENTS) || r32(parent+108) ||
       size%bs || !size || size/bs>64 || !extent_tree(parent,size/bs)) return false;
    uint32_t seed=inode_seed(number,parent);
    for(unsigned l=0;l<size/bs;++l) {
        uint32_t b=mapped(parent,l);
        if(!data_block(b) || !marked(fs.bm,b-fs.first) || !zos_ext_block_io(&fs.t,false,b,scratch)) return false;
        for(unsigned i=0;i<l;i++) if(b==mapped(parent,i)) return false;
        unsigned stop=fs.pointers?bs:bs-12;
        if(!fs.pointers && (r32(scratch+stop)!=0 || r32(scratch+stop+4)!=0xde00000c ||
           crc(seed,scratch,stop)!=r32(scratch+stop+8))) return false;
        for(unsigned off=0;off<stop;) {
            const uint8_t *d=scratch+off;
            if(stop-off<8) return false;
            unsigned len=r16(d+4),namesz=d[6]; uint32_t id=r32(d);
            if(len<8 || (len&3) || len>stop-off || dir_used(namesz)>len ||
               id>fs.inode_count || (id && (!namesz || d[7]>7))) return false;
            if(!l && !off && (id!=number || namesz!=1 || d[8]!='.' || len!=12)) return false;
            if(!l && off==12 && (!id || namesz!=2 || memcmp(d+8,"..",2))) return false;
            if(id && n==namesz && !memcmp(name,d+8,n)) {
                if(out->ino) return false;
                out->ino=id; out->type=d[7];
            }
            unsigned keep=id?dir_used(namesz):0;
            if(!out->gap.block && len-keep>=dir_used(n)) out->gap=(struct position){b,off,keep};
            off+=len;
        }
    }
    return true;
}
static bool file_blocks_ok(uint8_t *p,uint32_t size,const uint8_t *parent) {
    uint32_t bsize=fs.t.block_size,n=ceil_blocks(size);
    if(r16(p+26)!=1 || (r16(p)&0xf000)!=0x8000 || !(r16(p)&0222) ||
       r32(p+32)!=(fs.pointers?0u:EXTENTS) || r32(p+108) || r32(p+104) || r16(p+118) || r16(p+116) ||
       r32(p+28)!=n*(bsize/512) || !extent_tree(p,n)) return false;
    for(unsigned i=0;i<n;++i) {
        uint32_t b=mapped(p,i);
        if(!data_block(b) || !marked(fs.bm,b-fs.first)) return false;
        for(unsigned j=0;j<r32(parent+4)/bsize;++j) if(b==mapped(parent,j)) return false;
        for(unsigned j=0;j<i;++j) if(b==mapped(p,j)) return false;
    }
    return true;
}
static bool legal_name(const uint8_t *p,unsigned n) {
    if(!p || !n || n>255 || (n==1 && p[0]=='.') || (n==2 && p[0]=='.' && p[1]=='.')) return false;
    for(unsigned i=0;i<n;++i) if(p[i]<32 || p[i]==127 || p[i]=='/') return false;
    return true;
}
/* ext2 has no journal. Keep the previous file's data allocated while the
 * replacement inode is published. A crash leaves a dirty filesystem for e2fsck. */
static bool ext2_commit(unsigned data_start,unsigned data_blocks,const uint32_t *old_blocks,
                        unsigned old_count,uint32_t dir_block) {
    struct ext_transaction *t=&fs.t;
    if(!zos_ext_block_io(t,false,t->super_block,scratch)) return false;
    w16(scratch+t->super_offset+58,0);
    if(!zos_ext_block_io(t,true,t->super_block,scratch) || !zos_storage_io(2,0,NULL)) return false;
    for(unsigned i=0;i<data_blocks;i++) {
        uint8_t *p=change(data_start+i);
        if(!p || !zos_ext_block_io(t,true,data_start+i,p)) return false;
    }
    if(!zos_storage_io(2,0,NULL)) return false;
    memcpy(scratch,fs.bm,t->block_size);
    for(unsigned i=0;i<old_count;i++) mark(scratch,old_blocks[i]-fs.first,true);
    if(!zos_ext_block_io(t,true,fs.bitmap,scratch) || !zos_ext_block_io(t,true,fs.imap,fs.im) ||
       !zos_storage_io(2,0,NULL)) return false;
    for(unsigned i=0;i<t->changed_count;i++) {
        uint32_t b=t->changed[i].block;
        if(b==t->super_block || b==fs.bitmap || b==fs.imap || b==fs.first+1 ||
           b==dir_block || (b>=data_start && b-data_start<data_blocks)) continue;
        if(!zos_ext_block_io(t,true,b,t->changed[i].data)) return false;
    }
    if(!zos_storage_io(2,0,NULL)) return false;
    if(dir_block && !zos_ext_block_io(t,true,dir_block,change(dir_block))) return false;
    if(!zos_storage_io(2,0,NULL) || !zos_ext_block_io(t,true,fs.bitmap,fs.bm) ||
       !zos_ext_block_io(t,true,fs.first+1,fs.gd) || !zos_storage_io(2,0,NULL)) return false;
    return zos_ext_block_io(t,true,t->super_block,change(t->super_block)) && zos_storage_io(2,0,NULL);
}
static bool save(uint32_t number,const uint8_t *name,unsigned n,const uint8_t *data,uint32_t size,bool replace) {
    if(!legal_name(name,n) || size>MAX_SAVE || (size && !data)) return false;
    if(number!=2 && number<fs.first_ino) return false;
    uint8_t *parent=inode(number,true);
    struct search found={0};
    if(!parent || !directory(number,parent,name,n,&found) || (found.ino != 0)!=replace) return false;
    uint32_t target=found.ino;
    if(replace && (found.type!=1 || target<fs.first_ino || target>fs.inodes_per_group)) return false;
    if(!replace) {
        if(!found.gap.block || !r16(fs.gd+14) || !r32(fs.sb+16) || !(r16(parent)&0222)) return false;
        for(target=fs.first_ino;target<=fs.inodes_per_group && marked(fs.im,target-1);++target) { }
        if(target>fs.inodes_per_group) return false;
    }
    uint8_t *node=inode(target,replace);
    if(!node) return false;
    uint32_t saved[MAX_SAVE/1024],old_blocks=0;
    if(replace) {
        uint32_t previous=r32(node+4);
        if(previous>MAX_SAVE || !file_blocks_ok(node,previous,parent)) return false;
        old_blocks=ceil_blocks(previous);
        for(unsigned i=0;i<old_blocks;++i) {
            saved[i]=mapped(node,i);
            if(fs.journal) mark(fs.bm,saved[i]-fs.first,false);
        }
    }
    uint32_t blocks=ceil_blocks(size);
    uint64_t available=(uint64_t)r32(fs.sb+12)+old_blocks;
    if(blocks>available || (blocks>old_blocks && available-blocks<r32(fs.sb+8))) return false;
    uint32_t first=0,run=0;
    if(blocks) {
        for(uint32_t b=fs.first_allocatable;b<fs.group_end;++b) {
            if(marked(fs.bm,b-fs.first)) { run=0; continue; }
            if(!run) first=b;
            if(++run==blocks) break;
        }
        if(run!=blocks) return false;
    }
    unsigned bsize=fs.t.block_size;
    for(unsigned i=0;i<blocks;++i) {
        uint32_t b=first+i;
        if(!data_block(b)) return false;
        for(unsigned j=0;j<r32(parent+4)/bsize;++j) if(b==mapped(parent,j)) return false;
        mark(fs.bm,b-fs.first,true);
        uint8_t *dst=change(b);
        if(!dst) return false;
        unsigned copy=size-i*bsize;
        if(copy>bsize) copy=bsize;
        memcpy(dst,data+i*bsize,copy); memset(dst+copy,0,bsize-copy);
    }
    uint32_t now=r32(fs.sb+48);
    int64_t sampled=zos_tls_time();
    if(sampled>0 && sampled<=INT32_MAX) now=(uint32_t)sampled;
    if(!replace) {
        uint32_t extra=r16(fs.sb+348);
        if(extra>fs.inode_size-128 || (extra&3)) return false;
        uint32_t gen=r32(node+100)+1;
        memset(node,0,fs.inode_size);
        w16(node,0100644); w16(node+26,1); w32(node+32,fs.pointers?0:EXTENTS); w32(node+8,now);
        w32(node+100,gen);
        if(fs.inode_size>128) w16(node+128,extra);
        if(extra>=20) w32(node+144,now);
        mark(fs.im,target-1,true);
        w16(fs.gd+14,r16(fs.gd+14)-1);
        w32(fs.sb+16,r32(fs.sb+16)-1);
        if(!fs.pointers && r16(fs.gd+28)>fs.inodes_per_group-target) w16(fs.gd+28,fs.inodes_per_group-target);
        bitmap_crc(fs.im,true,true);
        uint8_t *directory_block=change(found.gap.block);
        if(!directory_block) return false;
        uint8_t *record=directory_block+found.gap.off;
        unsigned left=r16(record+4)-found.gap.keep;
        if(found.gap.keep) { w16(record+4,found.gap.keep); record+=found.gap.keep; }
        memset(record,0,left);
        w32(record,target); w16(record+4,left); record[6]=n; record[7]=1;
        memcpy(record+8,name,n);
        if(!fs.pointers) w32(directory_block+bsize-4,crc(inode_seed(number,parent),directory_block,bsize-12));
        w32(parent+12,now); w32(parent+16,now);
        if(!inode_crc(number,parent,true)) return false;
    }
    w32(node+4,size); w32(node+28,blocks*(bsize/512));
    w32(node+12,now); w32(node+16,now);
    memset(node+40,0,60);
    if(fs.pointers) {
        for(unsigned i=0;i<blocks;i++) w32(node+40+4*i,first+i);
    } else {
        w16(node+40,0xf30a); w16(node+42,blocks?1:0); w16(node+44,4);
        if(blocks) { w16(node+56,blocks); w32(node+60,first); }
    }
    if(!inode_crc(target,node,true)) return false;
    w16(fs.gd+12,r16(fs.gd+12)+old_blocks-blocks);
    w32(fs.sb+12,(uint32_t)(available-blocks));
    w32(fs.sb+48,now);
    bitmap_crc(fs.bm,false,true); gd_crc(true);
    if(!fs.journal) {
        for(unsigned i=0;i<old_blocks;i++) mark(fs.bm,saved[i]-fs.first,false);
        return ext2_commit(first,blocks,saved,old_blocks,replace?0:found.gap.block);
    }
    if(!fs.pointers) w32(fs.sb+1020,crc(UINT32_MAX,fs.sb,1020));
    return zos_ext_journal(&fs.t,false);
}

uintptr_t zos_ext_write_in(uint32_t op,uint32_t base,uint32_t length,uint32_t number,uintptr_t filename,
                        uint32_t n,uintptr_t content,uint32_t bytes,uint32_t replace) {
    if(!setup(base,length)) return 0;
    return op==0 || (op==1 && save(number,(const uint8_t *)filename,n,(const uint8_t *)content,bytes,replace!=0));
}

uintptr_t zos_ext_write(uint32_t op,uint32_t base,uint32_t length,uintptr_t filename,
                        uint32_t n,uintptr_t content,uint32_t bytes,uint32_t replace) {
    return zos_ext_write_in(op,base,length,2,filename,n,content,bytes,replace);
}
