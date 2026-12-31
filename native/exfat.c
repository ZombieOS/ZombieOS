/* exFAT 1.0, single FAT, 512-byte sectors. Data and metadata use the
 * selected block device's bounded I/O API. All addresses below are volume
 * relative until read_sector/write_sector add the partition offset. */
#include "desktop_pages.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

extern bool zos_storage_io(uint32_t op, uint32_t lba, void *data);
extern uint32_t zos_taskbar_clock(void);

enum { SECTOR = 512, LAST = UINT32_MAX, LIST_LIMIT = 64, MAX_SET = 19,
       AUDIT_LIMIT = 8*1024*1024, DIRECTORY_LIMIT = 1024, MAX_DIRECTORY_SECTORS = 32768,
       MAX_DIRECTORY_BYTES = 256*1024*1024 };
struct stream { uint32_t first; uint64_t length, valid; bool contiguous; };
struct location { uint32_t lba; uint16_t offset; };
struct file {
    struct stream stream;
    uint16_t name[255], attr;
    uint8_t letters;
    bool ascii;
};
struct cache { uint32_t lba; uint8_t data[SECTOR]; bool valid, dirty; };
static struct {
    uint32_t base, length, fat, pool, count, root, per_cluster;
    uint8_t flags;
    struct stream bitmap, upcase;
    uint32_t up_sum;
    struct cache fat_cache, bitmap_cache;
    uint32_t bitmap_index, bitmap_cluster;
    bool mounted, writable, truncated;
    bool listed;
    uint64_t folder_key;
    struct file files[LIST_LIMIT];
    uint32_t nfiles, preview_size;
    bool clipped;
    uint8_t preview[240];
} v;
static uint16_t upper[65536];
struct audit_workspace {
    struct stream dirs[DIRECTORY_LIMIT];
    uint8_t owned[];  /* One bit per cluster on the selected volume. */
};

static uint16_t u16(const uint8_t *p) { return p[0] | (uint16_t)p[1] << 8; }
static uint32_t u32(const uint8_t *p) { return u16(p) | (uint32_t)u16(p+2) << 16; }
static uint64_t u64(const uint8_t *p) { return u32(p) | (uint64_t)u32(p+4) << 32; }
static void p16(uint8_t *p, uint16_t n) { p[0] = n; p[1] = n >> 8; }
static void p32(uint8_t *p, uint32_t n) { p16(p,n); p16(p+2,n>>16); }
static void p64(uint8_t *p, uint64_t n) { p32(p,n); p32(p+4,n>>32); }
static uint16_t sum16(uint16_t s, uint8_t b) { return ((s>>1)|((uint32_t)s<<15)) + b; }
static uint32_t sum32(uint32_t s, uint8_t b) { return ((s>>1)|(s<<31)) + b; }
static bool read_sector(uint32_t lba, void *data) {
    return lba < v.length && zos_storage_io(0, v.base + lba, data);
}
static bool write_sector(uint32_t lba, void *data) {
    return lba < v.length && zos_storage_io(1, v.base + lba, data);
}
static bool flush(void) { return zos_storage_io(2,0,NULL); }
static bool valid_cluster(uint32_t c) { return c >= 2 && c - 2 < v.count; }
static uint32_t block(uint32_t c) { return v.pool + (c-2)*v.per_cluster; }
static uint32_t cluster_bytes(void) { return v.per_cluster*SECTOR; }
static uint32_t clusters(uint64_t n) { return n/cluster_bytes() + (n%cluster_bytes()!=0); }

static bool save_cache(struct cache *c) {
    if (c->dirty && !write_sector(c->lba,c->data)) return false;
    c->dirty = false;
    return true;
}
static bool get_cache(struct cache *c, uint32_t lba) {
    if (c->valid && c->lba == lba) return true;
    if (!save_cache(c)) return false;
    c->valid = false;
    if (!read_sector(lba,c->data)) return false;
    c->lba = lba;
    c->valid = true;
    return true;
}
static bool next_cluster(uint32_t c, uint32_t *next) {
    if (!valid_cluster(c) || !get_cache(&v.fat_cache,v.fat+c/128)) return false;
    *next = u32(v.fat_cache.data+(c%128)*4);
    return valid_cluster(*next) || *next==LAST;
}
static bool set_fat(uint32_t c, uint32_t value) {
    if (!valid_cluster(c) || !get_cache(&v.fat_cache,v.fat+c/128)) return false;
    p32(v.fat_cache.data+(c%128)*4,value);
    v.fat_cache.dirty = true;
    return true;
}
static bool bitmap_pos(uint32_t c) {
    if (!valid_cluster(c)) return false;
    uint32_t byte = (c-2)/8, idx = byte/cluster_bytes();
    if (byte >= v.bitmap.length) return false;
    if (idx < v.bitmap_index || !v.bitmap_cluster) {
        v.bitmap_index=0;
        v.bitmap_cluster=v.bitmap.first;
    }
    while (v.bitmap_index < idx) {
        if (!next_cluster(v.bitmap_cluster,&v.bitmap_cluster) || !valid_cluster(v.bitmap_cluster)) return false;
        ++v.bitmap_index;
    }
    if (!valid_cluster(v.bitmap_cluster)) return false;
    return get_cache(&v.bitmap_cache,block(v.bitmap_cluster)+(byte/SECTOR)%v.per_cluster);
}
static bool bitmap(uint32_t c, bool *set) {
    if (!bitmap_pos(c)) return false;
    *set = (v.bitmap_cache.data[((c-2)/8)%SECTOR] & (1u<<((c-2)%8))) != 0;
    return true;
}
static bool mark_bitmap(uint32_t c, bool allocate) {
    bool current;
    if (!bitmap(c,&current) || current == allocate) return false;
    v.bitmap_cache.data[((c-2)/8)%SECTOR] ^= 1u<<((c-2)%8);
    v.bitmap_cache.dirty = true;
    return true;
}
static bool sync_maps(void) {
    return save_cache(&v.fat_cache) && save_cache(&v.bitmap_cache) && flush();
}

struct dir_iter {
    uint32_t cluster, hop, max_clusters, sector, offset, read_count;
    bool contiguous, bounded, done, loaded, check_bitmap;
    uint8_t data[SECTOR];
};
static void init_dir(struct dir_iter *it, struct stream s) {
    *it = (struct dir_iter){.cluster=s.first, .contiguous=s.contiguous, .done=!s.first, .bounded=s.length!=0,
                             .max_clusters=s.length?clusters(s.length):v.count};
}
/* 1 entry, 0 end of allocation, -1 damaged or unreadable. */
static int pull(struct dir_iter *it, uint8_t dest[32], struct location *where) {
    if (it->done) return 0;
    if (it->offset==SECTOR) {
        it->offset=0; it->loaded=false;
        if (++it->sector==v.per_cluster) {
            it->sector=0;
            if (it->contiguous) {
                if (++it->hop==it->max_clusters) { it->done=true; return 0; }
                ++it->cluster;
            } else {
                uint32_t next;
                if (!next_cluster(it->cluster,&next)) return -1;
                if (next==LAST) {
                    it->done=true;
                    return it->bounded && it->hop+1<it->max_clusters ? -1 : 0;
                }
                if (++it->hop>=it->max_clusters) return -1;
                it->cluster=next;
            }
        }
    }
    if (!valid_cluster(it->cluster)) return -1;
    uint32_t lba=block(it->cluster)+it->sector;
    if (!it->loaded) {
        bool allocated;
        if (it->check_bitmap && !it->sector && (!bitmap(it->cluster,&allocated) || !allocated)) return -1;
        if (++it->read_count>MAX_DIRECTORY_SECTORS || !read_sector(lba,it->data)) return -1;
        it->loaded=true;
    }
    if (where) *where=(struct location){lba,(uint16_t)it->offset};
    memcpy(dest,it->data+it->offset,32);
    it->offset+=32;
    return 1;
}

struct entry_set { uint8_t e[MAX_SET][32]; struct location loc[MAX_SET]; unsigned n; };
static uint16_t set_checksum(const struct entry_set *s) {
    uint16_t sum=0;
    for (unsigned i=0;i<s->n;++i)
        for (unsigned j=0;j<32;++j)
            if (i || (j!=2 && j!=3)) sum=sum16(sum,s->e[i][j]);
    return sum;
}
static bool allowed(uint16_t ch) {
    return ch>=32 && ch!='"' && ch!='*' && ch!='/' && ch!=':' && ch!='<' &&
           ch!='>' && ch!='?' && ch!='\\' && ch!='|';
}
static uint16_t name_hash(const uint16_t *s, unsigned n) {
    uint16_t hash=0;
    for (unsigned i=0;i<n;++i) {
        uint16_t ch=upper[s[i]];
        hash=sum16(sum16(hash,(uint8_t)ch),ch>>8);
    }
    return hash;
}
static bool parse_set(struct dir_iter *it, struct entry_set *s, struct file *f) {
    s->n=1+s->e[0][1];
    if (s->n<3 || s->n>MAX_SET) return false;
    for (unsigned i=1;i<s->n;++i)
        if (pull(it,s->e[i],&s->loc[i])!=1) return false;
    const uint8_t *stream=s->e[1];
    if (u16(s->e[0]+2)!=set_checksum(s) || stream[0]!=0xc0 || (stream[1]&~2u)!=1) return false;
    f->attr=u16(s->e[0]+4);
    f->letters=stream[3];
    if (!f->letters || s->n != 2u+(f->letters+14u)/15u) return false;
    f->ascii=true;
    for (unsigned i=0;i<f->letters;++i) {
        const uint8_t *name=s->e[2+i/15];
        if (name[0]!=0xc1) return false;
        uint16_t ch=u16(name+2+(i%15)*2);
        if (!allowed(ch)) return false;
        f->name[i]=ch;
        if (ch>126) f->ascii=false;
    }
    if (name_hash(f->name,f->letters)!=u16(stream+4)) return false;
    f->stream=(struct stream){u32(stream+20),u64(stream+24),u64(stream+8), (stream[1]&2)!=0};
    if (f->stream.valid>f->stream.length ||
        f->stream.length>(uint64_t)v.count*cluster_bytes() ||
        (f->stream.length ? !valid_cluster(f->stream.first) : (f->stream.first||f->stream.contiguous)) ||
        ((f->attr&16) && (f->stream.valid!=f->stream.length || f->stream.length>MAX_DIRECTORY_BYTES ||
                         f->stream.length%cluster_bytes()))) return false;
    return !f->stream.contiguous || clusters(f->stream.length)<=v.count-(f->stream.first-2);
}
static bool dir_metadata(void) {
    struct dir_iter it; init_dir(&it,(struct stream){.first=v.root});
    uint8_t e[32]; int n;
    bool found_bm=false, found_up=false;
    while ((n=pull(&it,e,NULL))>0 && e[0]) {
        if (e[0]==0x81) {
            if (found_bm || e[1]!=0) return false;
            v.bitmap=(struct stream){.first=u32(e+20),.length=u64(e+24)};
            found_bm=true;
        } else if (e[0]==0x82) {
            if (found_up) return false;
            v.upcase=(struct stream){.first=u32(e+20),.length=u64(e+24)};
            v.up_sum=u32(e+4);
            found_up=true;
        }
    }
    return n>=0 && found_bm && found_up && valid_cluster(v.bitmap.first) &&
           v.bitmap.length==(v.count+7ull)/8 && valid_cluster(v.upcase.first) &&
           v.upcase.length>=2 && v.upcase.length<=131072 && !(v.upcase.length&1);
}
static bool load_upper(void) {
    uint32_t c=v.upcase.first, idx=0, checksum=0;
    uint64_t left=v.upcase.length;
    bool run=false;
    uint8_t buf[SECTOR];
    while (left) {
        bool allocated;
        if (!bitmap(c,&allocated) || !allocated) return false;
        for (uint32_t s=0;s<v.per_cluster && left;++s) {
            if (!read_sector(block(c)+s,buf)) return false;
            unsigned n=left<SECTOR?(unsigned)left:SECTOR;
            for (unsigned j=0;j<n;j+=2) {
                uint16_t value=u16(buf+j);
                checksum=sum32(sum32(checksum,buf[j]),buf[j+1]);
                if (idx>=65536) return false;
                if (run) {
                    if (!value || value>65536-idx) return false;
                    while (value--) { upper[idx]=(uint16_t)idx; ++idx; }
                    run=false;
                } else if (value==0xffff && idx!=65535) run=true;
                else upper[idx++]=value;
            }
            left-=n;
        }
        if (!next_cluster(c,&c) || (left?c==LAST:c!=LAST)) return false;
    }
    if (run || idx!=65536 || checksum!=v.up_sum) return false;
    for (unsigned i=0;i<128;++i)
        if (upper[i] != (i>='a' && i<='z' ? i-32:i)) return false;
    return true;
}
static bool recognized(uint8_t type) {
    return type==0x81 || type==0x82 || type==0x83 || type==0xa0 || !(type&0x80);
}
/* A directory stream carries up to 256 MiB. Its exact length, allocation
 * mode and first cluster fit in a 64-bit volume-local key. Zero denotes the
 * root, whose length is implicit in its FAT chain. One denotes a legal empty
 * directory with no allocation. Keys survive re-enumeration of the parent. */
static uint64_t folder_key(struct stream s) {
    if (!s.length) return 1;
    return ((uint64_t)s.contiguous << 63) | (s.length << 32) | s.first;
}
static bool folder_stream(uint64_t key, struct stream *s) {
    *s=(struct stream){.first=v.root};
    if (!key) return true;
    if (key==1) { s->first=0; return true; }
    s->first=(uint32_t)key;
    s->contiguous=(key>>63)!=0;
    s->length=(key>>32)&0x7fffffffu;
    s->valid=s->length;
    return valid_cluster(s->first) && s->first!=v.root && s->length &&
           s->length<=MAX_DIRECTORY_BYTES && s->length%cluster_bytes()==0 &&
           clusters(s->length)<=v.count && (!s->contiguous || clusters(s->length)<=v.count-(s->first-2));
}
static bool list_folder_page(uint64_t key, uint32_t skip, bool scanning) {
    struct stream dir;
    v.listed=false; v.nfiles=0; v.truncated=false;
    v.preview_size=0; v.clipped=false;
    if (!folder_stream(key,&dir)) return false;
    struct dir_iter it; init_dir(&it,dir);
    it.check_bitmap=true;
    struct entry_set set; int n;
    uint32_t count=0;
    while ((n=pull(&it,set.e[0],&set.loc[0]))>0 && set.e[0][0]) {
        if (set.e[0][0]==0x85) {
            struct file f;
            if (!parse_set(&it,&set,&f)) return false;
            if (skip) { --skip; continue; }
            if (count<LIST_LIMIT) v.files[count++]=f;
            else {
                v.truncated=true;
                if (scanning) break;
            }
        } else if (!recognized(set.e[0][0])) v.writable=false;
    }
    if (n<0) return false;
    v.nfiles=count; v.folder_key=key; v.listed=true;
    return true;
}
static bool list_folder(uint64_t key) { return list_folder_page(key,0,false); }
static bool boot_region(uint32_t at,uint8_t first[SECTOR]) {
    uint8_t data[SECTOR];
    uint32_t sum=0;
    for (unsigned n=0;n<11;++n) {
        if (!read_sector(at+n,data)) return false;
        if (!n) memcpy(first,data,SECTOR);
        for (unsigned j=0;j<SECTOR;++j)
            if (n || (j!=106 && j!=107 && j!=112)) sum=sum32(sum,data[j]);
    }
    if (!read_sector(at+11,data)) return false;
    for (unsigned i=0;i<SECTOR;i+=4) if (u32(data+i)!=sum) return false;
    return true;
}
static bool mount(uint32_t base,uint32_t length) {
    memset(&v,0,sizeof v);
    if (length<24 || (uint64_t)base+length>UINT32_MAX+1ull) return false;
    v.base=base; v.length=length;
    uint8_t b[SECTOR],backup[SECTOR];
    if (!read_sector(0,b) || memcmp(b+3,"EXFAT   ",8) || !boot_region(0,b) ||
        u16(b+510)!=0xaa55 || b[108]!=9 || b[109]>16 || b[110]!=1 || u16(b+104)!=0x0100) return false;
    if (!boot_region(12,backup) || memcmp(b,backup,106) || memcmp(b+108,backup+108,4)) return false;
    uint64_t size=u64(b+72);
    v.fat=u32(b+80); uint32_t fat_len=u32(b+84);
    v.pool=u32(b+88); v.count=u32(b+92); v.root=u32(b+96);
    v.per_cluster=1u<<b[109]; v.flags=b[106];
    if (!v.count || v.count>0xfffffff5u || size>length || v.fat<24 ||
        !fat_len || (uint64_t)fat_len*128<v.count+2ull ||
        (uint64_t)v.fat+fat_len>v.pool || (uint64_t)v.pool+(uint64_t)v.count*v.per_cluster>size ||
        !valid_cluster(v.root)) return false;
    v.length=(uint32_t)size;
    v.writable=u16(b+106)==0 && v.count<=AUDIT_LIMIT;
    v.mounted=dir_metadata() && load_upper() && list_folder(0);
    return v.mounted;
}

static bool suffix(const struct file *f, const char *ext, unsigned n) {
    if ((f->attr&16) || f->letters<=n) return false;
    for (unsigned i=0;i<n;++i) if (upper[f->name[f->letters-n+i]]!=(uint8_t)ext[i]) return false;
    return true;
}
static bool text_file(const struct file *f) { return suffix(f,".TXT",4); }
static unsigned package_kind(const struct file *f) {
    return suffix(f,".ZAPP",5)?1:suffix(f,".ZGAME",6)?2:0;
}
static bool read_bytes(struct stream s,uint8_t *dest,uint32_t amount) {
    if (amount>s.length || (amount && !dest)) return false;
    uint32_t left=amount, c=s.first;
    uint64_t initialized=s.valid;
    uint8_t buf[SECTOR];
    while (left) {
        bool allocated;
        if (!bitmap(c,&allocated) || !allocated) return false;
        for (uint32_t j=0;j<v.per_cluster && left;++j) {
            unsigned n=left<SECTOR?left:SECTOR;
            unsigned take=initialized<n?(unsigned)initialized:n;
            if (take && !read_sector(block(c)+j,buf)) return false;
            if (take) memcpy(dest,buf,take);
            if (n>take) memset(dest+take,0,n-take);
            dest+=n; left-=n; initialized-=take;
        }
        if (left) {
            if (s.contiguous) ++c;
            else if (!next_cluster(c,&c) || c==LAST) return false;
        } else if (amount==s.length && !s.contiguous && (!next_cluster(c,&c) || c!=LAST)) return false;
    }
    return true;
}

/* Before assigning or releasing space, walk the allocation bitmap and all
 * reachable streams, including subdirectories. A duplicate owner, dangling
 * chain or unsupported entry makes this save read-only. */
static bool claim_stream(uint8_t *owned,struct stream s,bool root) {
    if (!root && !s.length) return !s.first;
    uint32_t n=root?v.count:clusters(s.length), c=s.first;
    for (uint32_t i=0;i<n;++i) {
        bool allocated;
        if (!bitmap(c,&allocated) || !allocated) return false;
        uint32_t slot=c-2;
        uint8_t mask=1u<<(slot%8);
        if (owned[slot/8]&mask) return false;
        owned[slot/8]|=mask;
        if (s.contiguous) ++c;
        else {
            if (!next_cluster(c,&c)) return false;
            if (c==LAST) return root || i+1==n;
        }
    }
    return s.contiguous;
}
static bool same_name(const struct file *f,const uint8_t *text,unsigned len) {
    if (f->letters!=len) return false;
    for (unsigned i=0;i<len;++i) if (upper[f->name[i]]!=upper[text[i]]) return false;
    return true;
}
struct match { struct entry_set set; struct file file; bool present; };
static bool audit_streams(struct audit_workspace *work,const uint8_t *name,unsigned len,struct match *match) {
    struct stream root={.first=v.root};
    if (!claim_stream(work->owned,root,true) || !claim_stream(work->owned,v.bitmap,false) || !claim_stream(work->owned,v.upcase,false)) return false;
    work->dirs[0]=root;
    unsigned dirs=1;
    bool found_target=false;
    for (unsigned i=0;i<dirs;++i) {
        bool target=(i ? folder_key(work->dirs[i]) : 0)==v.folder_key;
        if (target) found_target=true;
        struct dir_iter it; init_dir(&it,work->dirs[i]);
        struct entry_set set; int n;
        while ((n=pull(&it,set.e[0],&set.loc[0]))>0 && set.e[0][0]) {
            uint8_t type=set.e[0][0];
            if (!(type&0x80)) continue;
            if (type!=0x85) {
                if (i!=0 || !recognized(type)) return false;
                continue;
            }
            struct file f;
            if (!parse_set(&it,&set,&f) || !claim_stream(work->owned,f.stream,false)) return false;
            if (target && same_name(&f,name,len)) {
                if (match->present) return false;
                match->present=true; match->set=set; match->file=f;
            }
            if (f.attr&16) {
                if (dirs==DIRECTORY_LIMIT) return false;
                work->dirs[dirs++]=f.stream;
            }
        }
        if (n<0) return false;
    }
    return found_target;
}
static bool audit(const uint8_t *name,unsigned len,struct match *match) {
    if (!v.writable || v.count>AUDIT_LIMIT) return false;
    struct audit_workspace *work=zos_desktop_alloc(sizeof(*work)+(v.count+7u)/8);
    if (!work) return false;
    bool safe=audit_streams(work,name,len,match);
    zos_desktop_free(work);
    return safe;
}
static uint32_t free_run(uint32_t needed) {
    if (!needed) return 0;
    uint32_t run=0;
    for (uint32_t i=0;i<v.count;++i) {
        bool allocated;
        if (!bitmap(i+2,&allocated)) return 0;
        if (allocated) run=0;
        else if (++run==needed) return i+3-needed;
    }
    return 0;
}
/* Track sectors across fragmented directories and entry sets crossing sectors. */
static int placement(unsigned need,struct entry_set *s,struct location *terminator,uint32_t *last,unsigned *missing) {
    struct stream directory;
    if (!folder_stream(v.folder_key,&directory)) return -1;
    struct dir_iter it; init_dir(&it,directory);
    uint8_t e[32]; struct location loc;
    unsigned available=0; bool past_end=false; int n;
    terminator->lba=0;
    while ((n=pull(&it,e,&loc))>0) {
        if (!e[0]) past_end=true;
        if (past_end || !(e[0]&0x80)) {
            s->loc[available++]=loc;
            if (available==need) {
                if (past_end) {
                    n=pull(&it,e,&loc);
                    if (n<0) return -1;
                    if (n && e[0]) *terminator=loc;
                }
                return 1;
            }
        } else available=0;
    }
    *last=it.cluster;
    *missing=need-available;
    return n<0?-1:0;
}
static bool set_dirty(bool dirty) {
    uint8_t b[SECTOR];
    if (!read_sector(0,b) || memcmp(b+3,"EXFAT   ",8) || u16(b+106)!=(dirty?0u:2u)) return false;
    p16(b+106,dirty?2:0);
    b[112]=0xff; /* Unknown percentage is defined by the format. */
    return write_sector(0,b) && flush();
}
static bool store_data(uint32_t first,uint32_t count,const uint8_t *data,uint32_t size) {
    uint8_t sector[SECTOR];
    for (uint32_t i=0;i<count;++i) {
        for (uint32_t j=0;j<v.per_cluster;++j) {
            unsigned n=size<SECTOR?size:SECTOR;
            if (!n) break;
            if (n<SECTOR) memset(sector,0,SECTOR);
            memcpy(sector,data,n);
            if (!write_sector(block(first+i)+j,sector)) return false;
            data+=n; size-=n;
        }
        if (!mark_bitmap(first+i,true)) return false;
    }
    return sync_maps();
}
static bool extend_root(uint32_t last,uint32_t fresh) {
    uint8_t zero[SECTOR]={0};
    for (uint32_t i=0;i<v.per_cluster;++i) if (!write_sector(block(fresh)+i,zero)) return false;
    return set_fat(fresh,LAST) && mark_bitmap(fresh,true) && sync_maps() &&
           set_fat(last,fresh) && sync_maps();
}
static bool release_stream(struct stream s) {
    uint32_t c=s.first, n=clusters(s.length);
    for (uint32_t i=0;i<n;++i) {
        uint32_t next=c+1;
        if (!s.contiguous && (!next_cluster(c,&next) || !set_fat(c,0))) return false;
        if (!mark_bitmap(c,false)) return false;
        c=next;
    }
    return sync_maps();
}
static uint32_t timestamp(void) {
    uint32_t clock=zos_taskbar_clock();
    if (!clock) return (1u<<21)|(1u<<16); /* 1980-01-01 */
    return ((20+(clock>>20))<<25) | ((clock>>16&15)<<21) | ((clock>>11&31)<<16) |
           ((clock>>6&31)<<11) | ((clock&63)<<5);
}
static void new_set(struct entry_set *s,const uint8_t *name,unsigned len) {
    memset(s->e,0,sizeof s->e);
    s->n=2+(len+14)/15;
    s->e[0][0]=0x85; s->e[0][1]=s->n-1;
    s->e[0][22]=s->e[0][23]=s->e[0][24]=0x80; /* UTC offsets are known. */
    p16(s->e[0]+4,0x20);
    uint32_t stamp=timestamp();
    p32(s->e[0]+8,stamp); p32(s->e[0]+12,stamp); p32(s->e[0]+16,stamp);
    s->e[1][0]=0xc0; s->e[1][3]=len;
    uint16_t hash=0;
    for (unsigned i=0;i<len;++i) {
        uint8_t *e=s->e[2+i/15];
        e[0]=0xc1;
        p16(e+2+2*(i%15),name[i]);
        hash=sum16(sum16(hash,upper[name[i]]),0);
    }
    p16(s->e[1]+4,hash);
}
static bool publish_set(struct entry_set *s,struct location term,bool replacing) {
    uint8_t buf[SECTOR];
    if (term.lba) {
        if (!read_sector(term.lba,buf)) return false;
        memset(buf+term.offset,0,32);
        if (!write_sector(term.lba,buf)) return false;
    }
    /* An overwrite changes only the primary and the stream. New names and
     * secondaries reach disk before the sector that publishes the primary. */
    unsigned end=replacing?2:s->n;
    while (end) {
        unsigned start=end-1;
        uint32_t lba=s->loc[start].lba;
        while (start && s->loc[start-1].lba==lba) --start;
        if (!read_sector(lba,buf)) return false;
        for (unsigned i=start;i<end;++i) memcpy(buf+s->loc[i].offset,s->e[i],32);
        if (!write_sector(lba,buf) || !flush()) return false;
        end=start;
    }
    return true;
}
static bool remount_folder(uint64_t key) {
    return mount(v.base,v.length) && (!key || list_folder(key));
}
static bool save_file(const uint8_t *name,unsigned len,const uint8_t *data,uint32_t size,bool replace) {
    if (!v.mounted || !v.writable || !v.listed || v.folder_key==1 || !name || !len || len>255 ||
        size>4*1024*1024 || (size && !data)) return false;
    for (unsigned i=0;i<len;++i) if (name[i]>126 || !allowed(name[i])) return false;
    if (name[len-1]=='.' || name[len-1]==' ') return false;
    struct match m={0};
    uint64_t key=v.folder_key;
    if (!remount_folder(key) || !audit(name,len,&m) || m.present!=replace ||
        (replace && (!m.file.ascii || (m.file.attr & (1|16))))) return false;
    struct entry_set *s=&m.set;
    struct location term={0};
    uint32_t last=0;
    unsigned extra=0, missing=0;
    if (!replace) {
        new_set(s,name,len);
        int placed=placement(s->n,s,&term,&last,&missing);
        if (placed<0) return false;
        if (!placed) {
            /* Growing a child directory also changes its parent's stream
             * extension and potentially its NoFatChain flag. */
            if (key) return false;
            extra=(missing-1)/(v.per_cluster*16)+1;
        }
    }
    uint32_t count=clusters(size);
    /* File data and any directory extension occupy separate adjacent extents. */
    uint32_t run=free_run(count+extra);
    if ((count || extra) && !run) return false;
    v.writable=false;
    if (!set_dirty(true)) return false;
    if (count && !store_data(run,count,data,size)) return false;
    if (extra) {
        for (unsigned i=0;i<extra;++i) {
            uint32_t fresh=run+count+i;
            if (!extend_root(last,fresh)) return false;
            last=fresh;
        }
        if (placement(s->n,s,&term,&last,&missing)!=1) return false;
    }
    s->e[1][1]=size?3:1;
    p64(s->e[1]+8,size); p32(s->e[1]+20,count?run:0); p64(s->e[1]+24,size);
    p32(s->e[0]+12,timestamp()); s->e[0][21]=0; s->e[0][23]=0x80;
    p16(s->e[0]+2,set_checksum(s));
    if (!publish_set(s,term,replace) || (replace && !release_stream(m.file.stream)) ||
        !set_dirty(false)) return false;
    return remount_folder(key);
}

uintptr_t zos_exfat(uint32_t op,uintptr_t a,uintptr_t b,uintptr_t c,uintptr_t d,uintptr_t e) {
    if (!op) return mount(a,b);
    if (!v.mounted) return (op==14 || op==16 || op==18)?UINT32_MAX:0;
    struct file *f=a<v.nfiles?&v.files[a]:NULL;
    switch (op) {
    case 1: return v.nfiles;
    case 2: return v.truncated;
    case 3: return f && (f->attr&16);
    case 4: return f && b<f->letters ? (f->name[b]<127?f->name[b]:'?'):0;
    case 5: return f && text_file(f);
    case 6: return f?package_kind(f):0;
    case 7:
        v.preview_size=0; v.clipped=false;
        if (!f || !text_file(f)) return 0;
        {
            uint32_t count=f->stream.length>sizeof v.preview ? sizeof v.preview:(uint32_t)f->stream.length;
            if (!read_bytes(f->stream,v.preview,count)) return 0;
            v.preview_size=count; v.clipped=f->stream.length>count;
        }
        return 1;
    case 8: return v.preview_size;
    case 9: return v.clipped;
    case 10: return (uintptr_t)v.preview;
    case 11:
        if (!f || !package_kind(f) || f->stream.length>c || f->stream.length>4*1024*1024) return 0;
        return read_bytes(f->stream,(uint8_t *)b,(uint32_t)f->stream.length)?(uintptr_t)f->stream.length:0;
    case 17: {
        if (!f || (f->attr & 16) || !package_kind(f) || !b || !c || c > 4*1024*1024 + SECTOR) return 0;
        uint32_t prefix = f->stream.length < c ? (uint32_t)f->stream.length : (uint32_t)c;
        return read_bytes(f->stream,(uint8_t *)b,prefix) ? (uintptr_t)f->stream.length : 0;
    }
    case 12: return v.writable && v.listed && v.folder_key!=1;
    case 13: return save_file((const uint8_t *)a,b,(const uint8_t *)c,d,e!=0);
    case 14:
    case 16:
        if (!f || !f->ascii || (f->attr&16) || (op==14 && !text_file(f)) || f->stream.length>c || f->stream.length>UINT32_MAX) return UINT32_MAX;
        return read_bytes(f->stream,(uint8_t *)b,(uint32_t)f->stream.length)?(uintptr_t)f->stream.length:UINT32_MAX;
    case 15: return f && f->ascii;
    case 18: return f && f->ascii && !(f->attr & 16) && f->stream.length <= UINT32_MAX
               ? (uintptr_t)f->stream.length : UINT32_MAX;
    case 19: return f && (f->attr&16) ? folder_key(f->stream) : 0;
    case 20: return list_folder(a);
    case 21: return f && !(f->attr&16) ? f->stream.length : UINT64_MAX;
    case 22: return list_folder_page(a,b,true);
    default: return 0;
    }
}
