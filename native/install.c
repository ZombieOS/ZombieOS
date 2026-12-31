/* Limine supplies the immutable live install module. Format/boot identity
 * validation here never performs disk I/O; the Z# installer owns writes. */
#include "zsharp_kernel_runtime.h"
#include "sha256.h"
#include <limine.h>
#include "bundle_http.h"

#define REQUEST __attribute__((used, section(".limine_requests")))
static volatile struct limine_module_request modules REQUEST = {.id=LIMINE_MODULE_REQUEST_ID};
static volatile struct limine_executable_cmdline_request command_line REQUEST = {.id=LIMINE_EXECUTABLE_CMDLINE_REQUEST_ID};
#define SECTOR 512u
#define SETTINGS 75776u
#define MIN_CAPACITY 81920u
#define ENTRIES_SIZE 16384u
#define MAX_RUNS 2048u
#define META_SIZE (34 * SECTOR)
struct __attribute__((packed)) header {
    char signature[8];
    uint32_t version, length, checksum, reserved;
    uint64_t current, peer, first, last;
    uint8_t guid[16];
    uint64_t table;
    uint32_t count, stride, entries_crc;
};
struct __attribute__((packed)) partition {
    uint8_t type[16], id[16];
    uint64_t first, last, flags;
    uint16_t name[36];
};
struct __attribute__((packed)) manifest {
    char magic[8];
    uint32_t version, runs, body_size, crc, identity_offset;
};
struct run {
    uint32_t first, sectors;
    const uint8_t *data;
};
static struct run runs[MAX_RUNS];
static uint8_t primary[META_SIZE], backup[512], boot_guid[16];
static const struct manifest *manifest;
static const struct limine_file *live_packages;
static uint32_t mode;
static bool checked, prepared;
static const uint8_t data_type[16] = {
  0xb0,0x5b,0xd1,0x90,0xcb,0x33,0xcc,0x4b,0x99,0x26,0x5f,0xae,0x1d,0x7d,0x7e,0x9a
};
static const char hex[] = "0123456789abcdef";

static void copy(void *out, const void *in, size_t n) {
    uint8_t *dest=out;
    const uint8_t *src=in;
    for (size_t i=0; i<n; ++i) dest[i]=src[i];
}
static bool equal(const void *a, const void *b, size_t n) {
    const uint8_t *left=a,*right=b;
    for (size_t i=0; i<n; ++i) if(left[i]!=right[i]) return false;
    return true;
}
static uint32_t crc32(const void *buffer,size_t n) {
    const uint8_t *bytes=buffer;
    uint32_t crc=~0u;
    while(n--) {
        crc ^= *bytes++;
        for(unsigned j=0;j<8;j++) crc=(crc>>1)^((0u-(crc&1))&0xedb88320u);
    }
    return ~crc;
}
static uint32_t word(const void *p) { uint32_t v; copy(&v,p,sizeof v); return v; }
static int nibble(char c) {
    if(c>='0' && c<='9') return c-'0';
    if(c>='a' && c<='f') return c-'a'+10;
    return -1;
}
static bool installed_id(const char *text) {
    static const char prefix[]="zos-installed-v1=";
    if(!text) return false;
    for(size_t i=0;i<sizeof(prefix)-1;i++) if(text[i]!=prefix[i]) return false;
    text+=sizeof(prefix)-1;
    for(unsigned i=0;i<16;i++) {
        int a=nibble(*text++);
        if(a<0) return false;
        int b=nibble(*text++);
        if(b<0) return false;
        boot_guid[i]=(a<<4)|b;
    }
    return *text==0;
}
static bool load_payload(const struct limine_file *file, const struct limine_file *kernel) {
    if(!file || !file->address || file->size<sizeof(struct manifest)+META_SIZE ||
       file->size>64u*1024*1024) return false;
    const struct manifest *m=file->address;
    const uint8_t *body=(const uint8_t *)(m+1);
    if(!equal(m->magic,"ZOSINST2",8)||(m->version!=1 && m->version!=2)||!m->runs||m->runs>MAX_RUNS||
       m->body_size!=file->size-sizeof(*m)||crc32(body,m->body_size)!=m->crc) return false;
    size_t cursor=META_SIZE;
    uint32_t kernel_first=0, kernel_end=0, kernel_next=0;
    if (m->version == 2) {
        if (m->body_size - cursor < 40 || !kernel || !kernel->address) return false;
        kernel_first = word(body + cursor);
        uint32_t bytes = word(body + cursor + 4);
        if (kernel_first < 4096 || kernel_first >= SETTINGS || bytes < SECTOR ||
            bytes != kernel->size || bytes > (SETTINGS - kernel_first) * SECTOR) return false;
        struct sha256 hash;
        uint8_t digest[32];
        zos_sha256_init(&hash);
        zos_sha256_update(&hash, kernel->address, bytes);
        zos_sha256_finish(&hash, digest);
        if (!equal(digest, body + cursor + 8, sizeof digest)) return false;
        kernel_next = kernel_first;
        kernel_end = kernel_first + bytes / SECTOR;
        cursor += 40;
    }
    uint32_t next=2048;
    bool token=false;
    for(uint32_t i=0;i<m->runs;i++) {
        if(m->body_size-cursor<8) return false;
        uint32_t lba=word(body+cursor), flags=word(body+cursor+4);
        uint32_t count=flags & 0x7fffffffu;
        cursor+=8;
        if(lba<next||lba>=SETTINGS||!count||count>128||count>SETTINGS-lba) return false;
        const uint8_t *data;
        if (flags != count) {
            if (m->version != 2 || lba != kernel_next || count > kernel_end - kernel_next) return false;
            data = (const uint8_t *)kernel->address + (lba - kernel_first) * SECTOR;
            kernel_next += count;
        } else {
            if ((lba < kernel_end && lba + count > kernel_first) ||
                count * SECTOR > m->body_size - cursor) return false;
            data = body + cursor;
            cursor += count * SECTOR;
        }
        runs[i]=(struct run){lba,count,data};
        uint64_t off=m->identity_offset, begin=(uint64_t)lba*SECTOR, end=begin+count*SECTOR;
        if(off>=begin && off+32<=end) {
            if (flags != count) return false;
            for(unsigned j=0;j<32;j++) if(data[off-begin+j]!='0') return false;
            token=true;
        }
        next=lba+count;
    }
    if(cursor!=m->body_size||kernel_next!=kernel_end||!token||body[510]!=0x55||body[511]!=0xaa||
       !equal(body+512,"EFI PART",8)||!equal(body+1024+2*128,data_type,16)) return false;
    manifest=m;
    return true;
}
static bool named_module(const struct limine_file *file, const char *name) {
    if (!file || !file->path || !file->address || !file->size) return false;
    const char *base = file->path;
    for (const char *p = base; *p; ++p)
        if (*p == '/') base = p + 1;
    while (*base && *name && *base == *name) { ++base; ++name; }
    return !*base && !*name;
}
/* Limine supplies the original ELF file as well as its loaded segments.
 * Firmware trailers occupy no kernel load segment or separate boot module. */
const uint8_t *zos_kernel_file(size_t *n) {
    if (!n) return NULL;
    *n=zk_asset_file_size();
    return (const uint8_t *)zk_asset_file_slice(0,*n);
}
static uint32_t boot_mode(void) {
    if(checked) return mode;
    checked=true;
    struct limine_file *file=zk_asset_file_request.response ? zk_asset_file_request.response->executable_file:0;
    if(!file) return 0;
    const char *line=command_line.response ? command_line.response->cmdline:0;
    if(installed_id(line)||installed_id(file->string)) return mode=2;
    if (!modules.response || !modules.response->modules) return 0;
    uint64_t count = modules.response->module_count;
    if (count < 1 || count > 2) return 0;
    const struct limine_file *installer = NULL, *packages = NULL;
    for (size_t i = 0; i < count; ++i) {
        const struct limine_file *m = modules.response->modules[i];
        if (!installer && named_module(m, "install.bin")) installer = m;
        else if (!packages && named_module(m, "preload.bin")) packages = m;
        else return 0;
    }
    if ((!packages || packages->size <= 71680u * SECTOR) && load_payload(installer, file)) {
        live_packages = packages;
        return mode = 1;
    }
    return 0;
}
const uint8_t *zos_live_packages(size_t *size) {
    if (!size) return NULL;
    *size = 0;
    if (boot_mode() != 1 || !live_packages) return NULL;
    *size = live_packages->size;
    return live_packages->address;
}
static bool identifiable_gpt(const uint8_t *sector, uint64_t sectors, bool at_end) {
    struct header h;
    copy(&h,sector,sizeof h);
    uint32_t expected=h.checksum;
    h.checksum=0;
    return equal(h.signature,"EFI PART",8) && h.version==0x10000 &&
           h.length==sizeof h && h.current==(at_end ? sectors-1 : 1) &&
           h.peer==(at_end ? 1 : sectors-1) && crc32(&h,sizeof h)==expected;
}
static bool safe_target(uint64_t sectors,const uint8_t *prefix,const uint8_t *tail) {
    if(boot_mode()!=1 || !prefix || !tail || sectors<MIN_CAPACITY) return false;
    /* ISO9660 PVD is present on optical media flashed as a raw disk, too. */
    if(equal(prefix+32769,"CD001",5)) return false;
    const struct limine_file *source=zk_asset_file_request.response->executable_file;
    if(source->media_type==LIMINE_MEDIA_TYPE_OPTICAL) return true;
    if(source->media_type!=LIMINE_MEDIA_TYPE_GENERIC) return false;
    static const uint8_t zero[16];
    bool primary_valid=identifiable_gpt(prefix+512,sectors,false);
    bool backup_valid=identifiable_gpt(tail,sectors,true);
    if(!equal(&source->gpt_disk_uuid,zero,16)) {
        if(equal(prefix+512+56,&source->gpt_disk_uuid,16) ||
           equal(tail+56,&source->gpt_disk_uuid,16)) return false;
        if(primary_valid && backup_valid && !equal(prefix+512+56,tail+56,16)) return false;
        if(primary_valid || backup_valid) return true;
    }
    if(source->mbr_disk_id && prefix[510]==0x55 && prefix[511]==0xaa &&
       word(prefix+440)!=0 && word(prefix+440)!=source->mbr_disk_id) return true;
    /* An unidentified generic boot disk can look just like an uninitialized
     * internal disk after metadata damage. Only an independently identified
     * target may be written from a generic (e.g. USB) boot path. */
    return false;
}
static void header_crc(struct header *h) {
    h->checksum=0;
    h->checksum=crc32(h,h->length);
}
/* These GUIDs identify a disk/boot configuration; they are not credentials. */
static uint64_t seq;
static uint64_t mix(uint64_t z) {
    z=(z^(z>>30))*UINT64_C(0xbf58476d1ce4e5b9);
    z=(z^(z>>27))*UINT64_C(0x94d049bb133111eb);
    return z^(z>>31);
}
static void new_guid(uint8_t *guid,uint64_t *seed) {
    for(unsigned i=0;i<2;i++) {
        *seed+=UINT64_C(0x9e3779b97f4a7c15);
        uint64_t w=mix(*seed);
        copy(guid+8*i,&w,8);
    }
    guid[7]=(guid[7]&15)|0x40;
    guid[8]=(guid[8]&63)|0x80;
}
static bool prepare(uint64_t capacity,uint64_t salt) {
    if(boot_mode()!=1 || capacity<MIN_CAPACITY) return false;
    copy(primary,manifest+1,sizeof primary);
    uint32_t protected=capacity-1>UINT32_MAX ? UINT32_MAX : (uint32_t)(capacity-1);
    copy(primary+458,&protected,4);
    struct header *head=(struct header *)(primary+512);
    struct partition *parts=(struct partition *)(primary+1024);
    if(head->length!=92||head->count!=128||head->stride!=128||
       parts[0].first!=2048||parts[0].last!=4095||parts[1].first!=4096||
       parts[1].last!=SETTINGS-1||parts[2].first!=SETTINGS) return false;
    uint32_t lo,hi;
    __asm__ volatile("rdtsc":"=a"(lo),"=d"(hi));
    uint64_t seed=mix(((uint64_t)hi<<32)|lo)^mix(salt)^mix(capacity)^++seq;
    // Mix hardware entropy when the CPU exposes it, including under TCG.
    // This avoids identical IDs on deterministic-clock virtual machines.
    uint32_t a,b,c,d;
    __asm__ volatile("cpuid" : "=a"(a),"=b"(b),"=c"(c),"=d"(d) : "0"(1),"2"(0));
    if(c & (1u << 30)) {
        for(unsigned attempt=0;attempt<10;attempt++) {
            uint64_t random; unsigned char ready;
            __asm__ volatile("rdrand %0; setc %1" : "=r"(random),"=qm"(ready));
            if(ready) { seed^=random; break; }
        }
    }
    new_guid(head->guid,&seed);
    for(unsigned i=0;i<3;i++) new_guid(parts[i].id,&seed);
    head->peer=capacity-1;
    head->last=capacity-34;
    parts[2].last=head->last;
    head->entries_crc=crc32(parts,ENTRIES_SIZE);
    header_crc(head);
    copy(backup,head,512);
    struct header *back=(struct header *)backup;
    back->current=capacity-1;
    back->peer=1;
    back->table=capacity-33;
    header_crc(back);
    prepared=true;
    return true;
}
static bool matches(uint64_t capacity,const uint8_t *header,const uint8_t *table) {
    if(boot_mode()!=2||capacity<MIN_CAPACITY||!header||!table) return false;
    struct header h;
    copy(&h,header,sizeof h);
    if(!equal(h.signature,"EFI PART",8)||h.version!=0x10000||h.length!=sizeof h||
       h.reserved||h.first!=34||h.last!=capacity-34||h.count!=128||h.stride!=128||
       !equal(h.guid,boot_guid,16)||crc32(table,ENTRIES_SIZE)!=h.entries_crc) return false;
    bool p=h.current==1 && h.peer==capacity-1 && h.table==2;
    bool b=h.current==capacity-1 && h.peer==1 && h.table==capacity-33;
    if(!p&&!b) return false;
    uint32_t expected=h.checksum;
    h.checksum=0;
    if(crc32(&h,sizeof h)!=expected) return false;
    const struct partition *e=(const struct partition *)table;
    return equal(e[2].type,data_type,16) && e[0].first==2048 && e[0].last==4095 &&
           e[1].first==4096 && e[1].last==SETTINGS-1 && e[2].first==SETTINGS && e[2].last==h.last;
}
uint64_t zos_install_native(uint32_t op,uint64_t arg,uintptr_t p,uintptr_t q) {
    switch(op) {
    case 0: return boot_mode();
    case 1: return safe_target(arg,(const uint8_t *)p,(const uint8_t *)q);
    case 2: return prepare(arg,p) ? manifest->runs:0;
    case 3: return prepared && arg<manifest->runs ? runs[arg].first:0;
    case 4: return prepared && arg<manifest->runs ? runs[arg].sectors:0;
    case 5: {
        if(!prepared||arg>=manifest->runs||!p) return 0;
        const struct run *run=&runs[arg];
        copy((void *)p,run->data,run->sectors*SECTOR);
        uint32_t begin=run->first*SECTOR, off=manifest->identity_offset;
        if(off>=begin && off+32<=begin+run->sectors*SECTOR) {
            const struct header *h=(const struct header *)(primary+512);
            uint8_t *text=(uint8_t *)p+(off-begin);
            for(unsigned i=0;i<16;i++) {
                text[2*i]=hex[h->guid[i]>>4]; text[2*i+1]=hex[h->guid[i]&15];
            }
        }
        return 1;
    }
    case 6: {
        if(!prepared||!p||arg>3) return 0;
        const uint8_t *source=arg==0?primary:arg==1?primary+512:arg==2?primary+1024:backup;
        copy((void *)p,source,arg==2?ENTRIES_SIZE:512);
        return 1;
    }
    case 7: return matches(arg,(const uint8_t *)p,(const uint8_t *)q);
    case 8: return p && q && arg<=65536 && equal((const void *)p,(const void *)q,(size_t)arg);
    case 9: if(p && arg<=65536) { for(size_t i=0;i<arg;i++) ((uint8_t *)p)[i]=0; return 1; } return 0;
    case 10: return p && arg <= 65536 ? crc32((const void *)p, (size_t)arg) : 0;
    case 11: return zos_bundle_http_preflight();
    default: return 0;
    }
}
