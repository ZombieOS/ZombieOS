/* File writes for FAT12/16/32. New data and chains are made durable before
 * a directory entry switches ownership. All LBAs are relative to the mounted
 * volume until the checked I/O boundary. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "desktop_pages.h"
/* Freestanding SDK exports these three routines; host libc fortify wrappers
 * would otherwise pull unsupported runtime symbols into the kernel image. */
extern void *memcpy(void *, const void *, size_t);
extern void *memset(void *, int, size_t);
extern int memcmp(const void *, const void *, size_t);
extern uint32_t zos_taskbar_clock(void);

extern bool zos_storage_io(uint32_t operation, uint32_t lba, void *sector);
enum { SECTOR = 512, MAX_CLUSTERS = 8192, MAX_SLOTS = 21 };
struct save_workspace {
    uint32_t old_clusters[MAX_CLUSTERS], new_clusters[MAX_CLUSTERS+2];
    /* Membership table for rejecting aliased ownership before mutation. */
    uint32_t claimed[32768];
};
struct volume {
    uint32_t base, total, reserved, copies, first_copy, fatsz, bits, spc;
    uint32_t fixed, root_lba, root, data, last, mask, eoc, clean;
    uint32_t info[2], free_hint;
    uint32_t cached;
    uint32_t directory;
    struct save_workspace *workspace;
    bool valid, dirty, found_directory;
    uint8_t buf[SECTOR], mirror[SECTOR];
};
struct location { uint32_t lba; unsigned offset; };
struct result {
    struct location slots[MAX_SLOTS], next, found;
    uint8_t entry[32];
    unsigned run, matches;
    bool got_end, have_next, collision;
    uint32_t tail;
};
static uint16_t rd16(const uint8_t *p) {return p[0] | (uint16_t)p[1]<<8;}
static uint32_t rd32(const uint8_t *p) {return rd16(p) | (uint32_t)rd16(p+2)<<16;}
static void wr16(uint8_t *p,uint32_t n) {p[0]=n; p[1]=n>>8;}
static void wr32(uint8_t *p,uint32_t n) {wr16(p,n); wr16(p+2,n>>16);}
static bool block(struct volume *v, unsigned op, uint32_t lba, uint8_t *p) {
    return lba < v->total && zos_storage_io(op,v->base+lba,p);
}
static bool sync_disk(void) {return zos_storage_io(2,0,NULL);}
static bool flush_fat(struct volume *v) {
    if (!v->dirty) return true;
    for (unsigned i=0; i<v->copies; ++i)
        if (!block(v,1,v->reserved+(v->first_copy+i)*v->fatsz+v->cached,v->buf)) return false;
    v->dirty=false;
    return true;
}
static bool load_fat(struct volume *v,uint32_t index) {
    if (v->valid && v->cached==index) return true;
    if (index>=v->fatsz || !flush_fat(v)) return false;
    uint32_t off=v->reserved+v->first_copy*v->fatsz+index;
    if (!block(v,0,off,v->buf)) return false;
    if (v->copies==2 && (!block(v,0,off+v->fatsz,v->mirror) || memcmp(v->buf,v->mirror,512))) return false;
    v->cached=index; v->valid=true;
    return true;
}
static bool link_value(struct volume *v,uint32_t c,uint32_t *value,bool write) {
    uint32_t offset=(uint32_t)((uint64_t)c*v->bits/8);
    unsigned count=v->bits==32?4:2, shift=v->bits==12 && (c&1)?4:0;
    uint32_t mask=v->mask<<shift, word=0;
    for (unsigned i=0;i<count;i++) {
        if (!load_fat(v,(offset+i)/512)) return false;
        uint8_t *p=&v->buf[(offset+i)%512];
        if (write) {
            uint8_t m=mask>>(i*8), b=(*value<<shift)>>(i*8);
            *p=(*p & ~m) | (b & m); v->dirty=true;
        } else word|=(uint32_t)*p<<(8*i);
    }
    if (!write) *value=(word>>shift)&v->mask;
    return true;
}
static bool put_link(struct volume *v,uint32_t c,uint32_t n) {return link_value(v,c,&n,true);}
static bool cluster(const struct volume *v,uint32_t c) {return c>=2 && c<=v->last && c<v->mask-15;}
static uint32_t cluster_lba(const struct volume *v,uint32_t c) {return v->data+(c-2)*v->spc;}
static uint32_t first(const struct volume *v,const uint8_t *e) {
    return rd16(e+26) | (v->bits==32?(uint32_t)rd16(e+20)<<16:0);
}
static bool valid_info(const uint8_t *p) {
    return rd32(p)==0x41615252 && rd32(p+484)==0x61417272 && rd32(p+508)==0xaa550000;
}
static bool open_volume(struct volume *v,uint32_t base,uint32_t length) {
    uint8_t b[512];
    if (!length || (uint64_t)base+length>UINT64_C(0x100000000) || !zos_storage_io(0,base,b)) return false;
    if ((b[0]!=0xeb && b[0]!=0xe9) || rd16(b+510)!=0xaa55 || rd16(b+11)!=512) return false;
    memset(v,0,sizeof *v); v->base=base; v->total=rd16(b+19)?rd16(b+19):rd32(b+32);
    v->spc=b[13]; v->reserved=rd16(b+14); v->copies=b[16]; v->fixed=rd16(b+17);
    v->fatsz=rd16(b+22)?rd16(b+22):rd32(b+36);
    if (!v->total || v->total>length || !v->spc || v->spc>128 || (v->spc&(v->spc-1)) ||
        !v->reserved || !v->fatsz || !v->copies || v->copies>2 || v->fixed%16) return false;
    uint64_t root=(uint64_t)v->reserved+(uint64_t)v->copies*v->fatsz;
    uint64_t data=root+v->fixed/16;
    if (data>=v->total) return false;
    v->root_lba=root; v->data=data;
    uint32_t n=(v->total-v->data)/v->spc;
    v->bits=n<4085?12:n<65525?16:32;
    v->mask=v->bits==32?0xfffffff:(1u<<v->bits)-1;
    v->eoc=v->mask-7; v->last=n+1;
    if (!n || n>0x0fffffee || ((uint64_t)n+2)*v->bits>(uint64_t)v->fatsz*4096) return false;
    if (v->bits==32) {
        if (rd16(b+22) || v->fixed || rd16(b+42) || !cluster(v,rd32(b+44))) return false;
        v->root=rd32(b+44);
        unsigned flags=rd16(b+40);
        if (flags&0x80) {
            v->first_copy=flags&15;
            if (v->first_copy>=v->copies) return false;
            v->copies=1;
        }
        unsigned info=rd16(b+48), backup=rd16(b+50);
        if (info && info!=65535) {
            if (info>=v->reserved) return false;
            v->info[0]=info;
            if (backup && backup!=65535) {
                if (backup+info>=v->reserved || info==backup) return false;
                v->info[1]=backup+info;
            }
        }
    } else if (!v->fixed || !rd16(b+22)) return false;
    uint32_t a=0,x=0;
    if (!link_value(v,0,&a,false) || !link_value(v,1,&x,false) ||
        (a&255)!=b[21] || (a|255)!=v->mask || x<v->eoc) return false;
    v->clean=x;
    v->free_hint=UINT32_MAX;
    for (unsigned i=0;i<2 && v->info[i];i++) {
        if (!block(v,0,v->info[i],b) || !valid_info(b)) return false;
        uint32_t h=rd32(b+488);
        if (h!=UINT32_MAX && h>n) return false;
        if (i==0) v->free_hint=h;
        else if (h!=v->free_hint) v->free_hint=UINT32_MAX;
    }
    return true;
}
bool zos_fat_writable(uint32_t base,uint32_t length) {
    struct volume v; return open_volume(&v,base,length);
}
static uint8_t upper(uint8_t c) {return c>='a' && c<='z' ? c-32:c;}
static bool in_chars(const char *list,uint8_t c) {
    while(*list) if((uint8_t)*list++==c) return true;
    return false;
}
static bool sfn_char(uint8_t c) {
    return (c>='A' && c<='Z') || (c>='0' && c<='9') || in_chars("$%'-_@~`!(){}^#&",c);
}
static bool legal_name(const uint8_t *s,unsigned n) {
    if (!s || !n || n>255 || s[n-1]==' ' || s[n-1]=='.') return false;
    for(unsigned i=0;i<n;i++)
        if (s[i]<32 || s[i]>126 || in_chars("\"*/:<>?\\|",s[i])) return false;
    return true;
}
static bool alias(const uint8_t *name,unsigned len,unsigned version,uint8_t out[11]) {
    memset(out,' ',11);
    unsigned dot=len;
    for(unsigned i=0;i<len;i++) if(name[i]=='.') dot=i;
    bool plain=dot>0 && dot<=8 && (dot==len || len-dot-1<=3);
    for(unsigned i=0;i<dot;i++) if(!sfn_char(upper(name[i]))) plain=false;
    for(unsigned i=dot+1;i<len;i++) if(!sfn_char(upper(name[i]))) plain=false;
    if (plain && !version) {
        for(unsigned i=0;i<dot;i++) out[i]=upper(name[i]);
        for(unsigned i=dot+1;i<len;i++) out[8+i-dot-1]=upper(name[i]);
    } else {
        uint8_t digits[6];
        unsigned count=0;
        ++version;
        do {digits[count++]='0'+version%10; version/=10;} while(version && count<6);
        unsigned stem=0;
        for(unsigned i=0;i<dot && stem<7-count;i++) {
            uint8_t c=upper(name[i]);
            if(c!='.' && c!=' ') out[stem++]=sfn_char(c)?c:'_';
        }
        if (!stem) out[stem++]='_';
        out[stem++]='~';
        while(count) out[stem++]=digits[--count];
        unsigned k=8;
        for(unsigned i=dot+1;i<len && k<11;i++) {
            uint8_t c=upper(name[i]);
            if(c!=' ' && c!='.') out[k++]=sfn_char(c)?c:'_';
        }
    }
    for(unsigned i=0;i<len;i++) if (upper(name[i])!=name[i]) plain=false;
    return plain;
}
static unsigned shortname(const uint8_t *e,uint8_t *s) {
    unsigned len=0;
    for(unsigned i=0;i<8 && e[i]!=' ';i++) s[len++]=e[i];
    if(e[8]!=' ') {
        s[len++]='.';
        for(unsigned i=8;i<11 && e[i]!=' ';i++) s[len++]=e[i];
    }
    return len;
}
static bool same(const uint8_t *a,unsigned alen,const uint8_t *b,unsigned blen) {
    if(alen!=blen) return false;
    for(unsigned i=0;i<alen;i++) if(upper(a[i])!=upper(b[i])) return false;
    return true;
}
static uint8_t checksum(const uint8_t *s) {
    uint8_t sum=0;
    for(unsigned i=0;i<11;i++) sum=(sum>>1)+(sum<<7)+s[i];
    return sum;
}
static const uint8_t offsets[]={1,3,5,7,9,14,16,18,20,22,24,28,30};
struct longname {uint16_t chars[260]; unsigned total,left; uint8_t sum;};
static void parse_lfn(struct longname *l,const uint8_t *e) {
    unsigned i=e[0]&31;
    if (!i || i>20 || e[0]&0xa0 || e[12] || rd16(e+26)) {l->total=0;return;}
    if(e[0]&64) {l->total=i*13;l->left=i;l->sum=e[13];}
    if(!l->total || l->left!=i || e[13]!=l->sum) {l->total=0;return;}
    for(unsigned j=0;j<13;j++) l->chars[(i-1)*13+j]=rd16(e+offsets[j]);
    --l->left;
}
static bool long_matches(const struct longname *l,const uint8_t *alias,const uint8_t *s,unsigned len) {
    if(!l->total || l->left || l->sum!=checksum(alias) || len>l->total) return false;
    for(unsigned i=0;i<len;i++)
        if(l->chars[i]>127 || upper((uint8_t)l->chars[i])!=upper(s[i])) return false;
    if(len==l->total) return true;
    if(l->chars[len]) return false;
    for(unsigned i=len+1;i<l->total;i++) if(l->chars[i]!=65535) return false;
    return true;
}
static bool scan_directory(struct volume *v,const uint8_t *name,unsigned len,const uint8_t *a,unsigned needed,struct result *r) {
    memset(r,0,sizeof *r);
    struct longname l={0};
    uint8_t data[512],short_text[12];
    uint32_t c=v->directory?v->directory:v->root, visited=0;
    bool fixed=!v->directory && v->fixed;
    bool ended=false;
    do {
        uint32_t base=fixed?v->root_lba:cluster_lba(v,c);
        unsigned sectors=fixed?v->fixed/16:v->spc;
        for(unsigned s=0;s<sectors;s++) {
            if(!block(v,0,base+s,data)) return false;
            for(unsigned off=0;off<512;off+=32) {
                struct location loc={base+s,off};
                const uint8_t *e=data+off;
                if(++visited>65536) return false;
                if(!e[0]) ended=true;
                if(ended || e[0]==0xe5) {
                    if (r->run<needed) {
                        r->slots[r->run++]=loc;
                        if(ended) r->got_end=true;
                    } else if(r->got_end && !r->have_next) {r->next=loc;r->have_next=true;}
                    l.total=0;
                    if (ended && r->run==needed && (!r->got_end || r->have_next)) return true;
                } else {
                    if (r->run<needed) r->run=0;
                    if(e[11]==15) {parse_lfn(&l,e);continue;}
                    unsigned alias_length=shortname(a,short_text);
                    if (!memcmp(e,a,11) || long_matches(&l,e,short_text,alias_length)) r->collision=true;
                    if(same(short_text,shortname(e,short_text),name,len) || long_matches(&l,e,name,len)) {
                        r->matches++;r->found=loc;memcpy(r->entry,e,32);
                    }
                    l.total=0;
                }
            }
        }
        if(fixed) break;
        r->tail=c;
        if(!link_value(v,c,&c,false)) return false;
        if(c>=v->eoc) break;
        if(!cluster(v,c)) return false;
    } while(true);
    return true;
}
static bool member(struct volume *v,uint32_t c,bool add) {
    uint32_t *claimed=v->workspace->claimed;
    unsigned i=(c*2654435761u)>>17;
    while(claimed[i] && claimed[i]!=c) i=(i+1)%32768;
    if(claimed[i]) return true;
    if(add) claimed[i]=c;
    return false;
}
static bool claim_existing(struct volume *v,uint32_t c,unsigned n) {
    if(!n) return !c;
    for(unsigned i=0;i<n;i++) {
        if(!cluster(v,c) || member(v,c,true)) return false;
        v->workspace->old_clusters[i]=c;
        if(!link_value(v,c,&c,false)) return false;
    }
    return c>=v->eoc;
}
/* Check reachable users of the candidate extents. Only directory sectors and
 * FAT links are read. Any inconsistent or shared chain cancels the write. */
static bool check_directory(struct volume *v,uint32_t c,bool fixed,const struct location *skip,unsigned depth,uint64_t *budget) {
    if(depth>32) return false;
    bool target=depth ? c==v->directory : !v->directory;
    if(target) {
        if(v->found_directory) return false;
        v->found_directory=true;
    }
    bool end_entries=false;
    uint8_t data[512];
    do {
        if(!*budget || (!fixed && (!cluster(v,c) || (!target && member(v,c,false))))) return false;
        --*budget;
        unsigned sectors=fixed?v->fixed/16:v->spc;
        uint32_t base=fixed?v->root_lba:cluster_lba(v,c);
        for (unsigned s=0;!end_entries && s<sectors;s++) {
            if(!block(v,0,base+s,data)) return false;
            for (unsigned off=0;off<512;off+=32) {
                const uint8_t *e=data+off;
                if(!e[0]) {end_entries=true; break;}
                if(e[0]==0xe5 || (e[11]&8) || (skip && skip->lba==base+s && skip->offset==off)) continue;
                uint32_t start=first(v,e);
                if(e[11]&16) {
                    if(!memcmp(e,".          ",11) || !memcmp(e,"..         ",11)) continue;
                    if(!check_directory(v,start,false,skip,depth+1,budget)) return false;
                } else {
                    if(!start && !rd32(e+28)) continue;
                    for(;;) {
                        if(!*budget || !cluster(v,start) || member(v,start,false)) return false;
                        --*budget;
                        if(!link_value(v,start,&start,false)) return false;
                        if(start>=v->eoc) break;
                    }
                }
            }
        }
        if(fixed) return true;
        if(!link_value(v,c,&c,false)) return false;
    } while(c<v->eoc);
    return true;
}
static bool set_info(struct volume *v,uint32_t available,uint32_t hint) {
    uint8_t b[512];
    for(unsigned i=0;i<2 && v->info[i];i++) {
        if(!block(v,0,v->info[i],b) || !valid_info(b)) return false;
        wr32(b+488,available); wr32(b+492,hint);
        if(!block(v,1,v->info[i],b)) return false;
    }
    return true;
}
static bool put_slot(struct volume *v,struct location loc,const uint8_t e[32]) {
    uint8_t b[512];
    if(!block(v,0,loc.lba,b)) return false;
    memcpy(b+loc.offset,e,32);
    return block(v,1,loc.lba,b);
}
static void put_lfn(uint8_t *e,const uint8_t *name,unsigned len,unsigned ord,unsigned slots,uint8_t sum) {
    memset(e,0,32); e[0]=ord | (ord==slots?64:0); e[11]=15;e[13]=sum;
    for(unsigned i=0;i<13;i++) {
        unsigned pos=(ord-1)*13+i;
        wr16(e+offsets[i],pos<len?name[pos]:pos==len?0:65535);
    }
}
static bool write_dirty(struct volume *v,bool dirty) {
    if(v->bits!=12) {
        uint32_t cleanbit=v->bits==16?0x8000:0x08000000;
        if(!put_link(v,1,dirty?v->clean&~cleanbit:v->clean)) return false;
    }
    return flush_fat(v) && sync_disk();
}
static bool save_file(struct volume *v,const uint8_t *name,unsigned len,
                      const uint8_t *contents,uint32_t bytes,bool replace) {
    uint32_t *new_clusters=v->workspace->new_clusters;
    uint8_t a[11],b[512];
    struct result r;
    unsigned slots=0;
    for(unsigned candidate=0;candidate<10000;candidate++) {
        bool plain=alias(name,len,candidate,a);
        slots=plain?1:1+(len+12)/13;
        if(!scan_directory(v,name,len,a,slots,&r)) return false;
        if(r.matches || !r.collision) break;
        if(candidate==9999) return false;
    }
    if(r.matches!=(replace?1u:0u) || (replace && (r.entry[11]&0xdf))) return false;
    uint32_t cluster_bytes=v->spc*512;
    uint32_t old_size=replace?rd32(r.entry+28):0;
    if(old_size>MAX_CLUSTERS*512u) return false;
    unsigned old_count=(old_size+cluster_bytes-1)/cluster_bytes;
    unsigned new_count=(bytes+cluster_bytes-1)/cluster_bytes;
    if(replace && !claim_existing(v,first(v,r.entry),old_count)) return false;
    unsigned extra=0, per_cluster=v->spc*16;
    if(!replace && r.run<slots) {
        if((v->fixed && !v->directory) || !cluster(v,r.tail)) return false;
        extra=(slots-r.run+per_cluster-1)/per_cluster;
    }
    unsigned need=extra+new_count, found=0;
    for(uint32_t c=2;found<need && cluster(v,c);c++) {
        uint32_t next;
        if(!link_value(v,c,&next,false)) return false;
        if(!next) {
            if(member(v,c,true)) return false;
            new_clusters[found++]=c;
        }
    }
    if(found!=need) return false;
    /* Protect every cluster of the directory being changed, including its
     * tail for growing directories. A file or another directory sharing any
     * of those clusters is rejected by the whole-volume ownership walk. */
    uint32_t cdir=v->directory?v->directory:v->root;
    for(unsigned i=0;cdir;i++) {
        if(i>=4096 || !cluster(v,cdir) || member(v,cdir,true) || !link_value(v,cdir,&cdir,false)) return false;
        if(cdir>=v->eoc) break;
    }
    uint64_t budget=(uint64_t)v->last+1;
    if(!check_directory(v,v->root,v->fixed!=0,replace?&r.found:NULL,0,&budget) || !v->found_directory) return false;
    if(!write_dirty(v,true) || !set_info(v,UINT32_MAX,UINT32_MAX) || !sync_disk()) return false;

    /* Data goes to fresh clusters. No referenced bytes change before the
     * directory commit. The FAT clean flag stays clear on any I/O failure. */
    unsigned pos=0;
    for(unsigned i=0;i<need;i++) {
        uint32_t at=cluster_lba(v,new_clusters[i]);
        for(unsigned j=0;j<v->spc;j++) {
            memset(b,0,512);
            if(i<new_count && pos<bytes) {
                unsigned part=bytes-pos<512?bytes-pos:512;
                memcpy(b,contents+pos,part);pos+=part;
            }
            if(!block(v,1,at+j,b)) return false;
        }
        bool end=i+1==new_count || i+1==need;
        if(!put_link(v,new_clusters[i],end?v->mask:new_clusters[i+1])) return false;
    }
    if(!flush_fat(v) || !sync_disk()) return false;
    if(extra) {
        if(!put_link(v,r.tail,new_clusters[new_count]) || !flush_fat(v) || !sync_disk()) return false;
        unsigned missing=slots-r.run;
        for(unsigned j=0;j<missing;j++) {
            uint32_t lba=cluster_lba(v,new_clusters[new_count+j/per_cluster])+(j%per_cluster)/16;
            r.slots[r.run++]=(struct location){lba,(j%16)*32};
        }
    }
    uint8_t e[32];
    if(!replace) {
        if(r.have_next) {
            memset(e,0,sizeof e);
            if(!put_slot(v,r.next,e)) return false;
        }
        if (slots>1) {
            uint8_t sum=checksum(a);
            for(unsigned k=0;k<slots-1;k++) {
                put_lfn(e,name,len,slots-1-k,slots-1,sum);
                if(!put_slot(v,r.slots[k],e)) return false;
            }
            if(!sync_disk()) return false;
        }
        memset(e,0,sizeof e);
        memcpy(e,a,11);
        wr16(e+16,33); wr16(e+18,33); wr16(e+24,33); /* FAT date 1980-01-01 */
    } else memcpy(e,r.entry,32);
    uint32_t c=new_count?new_clusters[0]:0;
    uint32_t clock=zos_taskbar_clock();
    if(clock) {
        unsigned date=((clock>>20)+20)*512+((clock>>16)&15)*32+((clock>>11)&31);
        unsigned time=((clock>>6)&31)*2048+(clock&63)*32;
        if(!replace) { wr16(e+14,time); wr16(e+16,date); }
        wr16(e+18,date); wr16(e+22,time); wr16(e+24,date);
    }
    e[11]|=32; wr16(e+26,c);
    if(v->bits==32) wr16(e+20,c>>16);
    wr32(e+28,bytes);
    if(!put_slot(v,replace?r.found:r.slots[slots-1],e) || !sync_disk()) return false;
    for(unsigned i=0;i<old_count;i++) if(!put_link(v,v->workspace->old_clusters[i],0)) return false;
    uint32_t available=UINT32_MAX;
    if(v->free_hint!=UINT32_MAX && (uint64_t)v->free_hint+old_count>=need &&
       (uint64_t)v->free_hint+old_count-need<=v->last-1)
        available=v->free_hint+old_count-need;
    if(!flush_fat(v) || !sync_disk() || !set_info(v,available,UINT32_MAX) || !sync_disk()) return false;
    return write_dirty(v,false);
}

bool zos_fat_save_in(uint32_t base,uint32_t length,uint32_t directory,uintptr_t name_ptr,uint32_t len,
                     uintptr_t content_ptr,uint32_t bytes,bool replace) {
    const uint8_t *name=(const uint8_t*)name_ptr, *contents=(const uint8_t*)content_ptr;
    if(!legal_name(name,len) || bytes>MAX_CLUSTERS*512u || (!contents && bytes)) return false;
    struct volume v;
    if(!open_volume(&v,base,length) || (directory && (!cluster(&v,directory) || directory==v.root))) return false;
    v.directory=directory;
    /* Allocate zeroed ownership records before the first write to disk. */
    v.workspace=zos_desktop_alloc(sizeof *v.workspace);
    if(!v.workspace) return false;
    bool saved=save_file(&v,name,len,contents,bytes,replace);
    zos_desktop_free(v.workspace);
    return saved;
}

bool zos_fat_save(uint32_t base,uint32_t length,uintptr_t name,uint32_t len,
                  uintptr_t contents,uint32_t bytes,bool replace) {
    return zos_fat_save_in(base,length,0,name,len,contents,bytes,replace);
}
