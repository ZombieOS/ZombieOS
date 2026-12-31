/* RFC 7914 scrypt (N=8192, r=8, p=10) on the single boot CPU.
 * The fixed parameters and format are part of account record version 1.
 * The caller supplies an aligned 8 MiB work area; credentials and intermediate
 * material are wiped before returning. All on-disk words use little endian. */
#include <stdint.h>
#include <stddef.h>
#include <limine.h>
#include "sha256.h"

static void wipe(void *p, size_t n) {
    volatile uint8_t *out = p;
    while (n--) *out++ = 0;
}

static void copy(void *out, const void *in, size_t n) {
    uint8_t *a = out; const uint8_t *b = in;
    while (n--) *a++ = *b++;
}

static void store_be32(uint8_t *p, uint32_t n) {
    p[0] = n >> 24; p[1] = n >> 16; p[2] = n >> 8; p[3] = n;
}

/* scrypt uses one PBKDF2 iteration. Input passwords fit one HMAC block. */
static void pbkdf(const uint8_t *password, unsigned length,
                  const uint8_t *salt, size_t salt_len, uint8_t *out, size_t size) {
    struct sha256 inner,outer,ctx;
    uint8_t key[64]={0}, block[32], index[4];
    copy(key,password,length);
    for(unsigned i=0;i<64;++i) key[i]^=0x36;
    zos_sha256_init(&inner); zos_sha256_update(&inner,key,64); zos_sha256_update(&inner,salt,salt_len);
    for(unsigned i=0;i<64;++i) key[i]^=(0x36^0x5c);
    zos_sha256_init(&outer); zos_sha256_update(&outer,key,64);
    for(uint32_t counter=1;size;counter++) {
        store_be32(index,counter); ctx=inner; zos_sha256_update(&ctx,index,4); zos_sha256_finish(&ctx,block);
        ctx=outer; zos_sha256_update(&ctx,block,32); zos_sha256_finish(&ctx,block);
        size_t take=size<32?size:32;
        copy(out,block,take); out+=take; size-=take;
    }
    wipe(key,sizeof(key)); wipe(block,sizeof(block)); wipe(&inner,sizeof(inner)); wipe(&outer,sizeof(outer));
}

static uint32_t rol(uint32_t x, unsigned n) { return (x << n) | (x >> (32-n)); }
#define QR(a,b,c,d) do { b ^= rol(a+d,7); c ^= rol(b+a,9); d ^= rol(c+b,13); a ^= rol(d+c,18); } while(0)
struct mix_scratch { uint32_t x[16], t[16], sorted[256]; };

static void blockmix(uint32_t *b, struct mix_scratch *scratch) {
    uint32_t *x = scratch->x, *t = scratch->t, *sorted = scratch->sorted;
    for(unsigned k=0;k<16;++k) x[k]=b[240+k];
    for(unsigned i=0;i<16;++i) {
        for (unsigned k = 0; k < 16; ++k) {
            x[k] ^= b[16*i+k];
            t[k] = x[k];
        }
        for(unsigned round=0;round<4;++round) {
            QR(t[0],t[4],t[8],t[12]);  QR(t[5],t[9],t[13],t[1]);
            QR(t[10],t[14],t[2],t[6]); QR(t[15],t[3],t[7],t[11]);
            QR(t[0],t[1],t[2],t[3]);   QR(t[5],t[6],t[7],t[4]);
            QR(t[10],t[11],t[8],t[9]); QR(t[15],t[12],t[13],t[14]);
        }
        uint32_t *dest=sorted+16*((i>>1)+8*(i&1));
        for (unsigned k = 0; k < 16; ++k) {
            x[k] += t[k];
            dest[k] = x[k];
        }
    }
    for(unsigned k=0;k<256;++k) b[k]=sorted[k];
}
#undef QR

static void derive(const uint8_t *password,unsigned length,const uint8_t salt[16],
                   uint32_t *workspace,uint8_t out[32]) {
    /* The freestanding target is little-endian x86-64. */
    uint32_t blocks[10][256];
    struct mix_scratch scratch;
    pbkdf(password,length,salt,16,(uint8_t *)blocks,sizeof(blocks));
    for(unsigned lane=0;lane<10;++lane) {
        uint32_t *x=blocks[lane];
        for(unsigned i=0;i<8192;++i) {
            uint32_t *v=workspace+256*i;
            for(unsigned k=0;k<256;++k) v[k]=x[k];
            blockmix(x, &scratch);
        }
        for(unsigned i=0;i<8192;++i) {
            const uint32_t *v=workspace+256*(x[240]&8191);
            for(unsigned k=0;k<256;++k) x[k]^=v[k];
            blockmix(x, &scratch);
        }
    }
    pbkdf(password,length,(const uint8_t *)blocks,sizeof(blocks),out,32);
    wipe(&scratch,sizeof(scratch)); wipe(blocks,sizeof(blocks)); wipe(workspace,8192*1024);
}

__attribute__((used, section(".limine_requests")))
static volatile struct limine_entropy_request boot_entropy={
    .id=LIMINE_ENTROPY_REQUEST_ID, .value_count=4,
};

static int random_salt(uint8_t out[16]) {
    uint32_t a,b,c,d;
    __asm__ volatile("cpuid" : "=a"(a),"=b"(b),"=c"(c),"=d"(d) : "a"(1),"c"(0));
    if(c&(1u<<30)) {
        unsigned filled=0;
        for(unsigned attempt=0;attempt<64 && filled<2;++attempt) {
            uint64_t value; unsigned char ok;
            __asm__ volatile("rdrand %0; setc %1" : "=r"(value),"=qm"(ok));
            if(ok) { copy(out+8*filled,&value,8); ++filled; }
        }
        if(filled==2) return 1;
        wipe(out,16);
    }
    /* A boot seed is used solely for public salts. It is never an encryption
     * key. Its strength depends on the firmware/loader's entropy sources. */
    static uint64_t counter;
    struct limine_entropy_response *r=boot_entropy.response;
    if (!r || !r->values || r->value_count<4 || counter==UINT64_MAX) return 0;
    struct sha256 h;
    uint8_t digest[32];
    uint64_t serial=++counter;
    zos_sha256_init(&h); zos_sha256_update(&h,(const uint8_t *)r->values,32);
    zos_sha256_update(&h,(const uint8_t *)&serial,sizeof(serial)); zos_sha256_finish(&h,digest);
    copy(out,digest,16); wipe(digest,sizeof(digest));
    return 1;
}

/* Record layout: salt[16], verifier[32]. op 1 enrolls, op 2 verifies. */
uint32_t zos_account_crypto(uint32_t op, uintptr_t pass, uint32_t len,
                            uintptr_t rec, uintptr_t work) {
    if(!pass || len<8 || len>64 || !rec || !work || (work&3)) return 0;
    uint8_t *record=(uint8_t *)rec;
    if(op==1 && !random_salt(record)) return 0;
    if(op!=1 && op!=2) return 0;
    uint8_t key[32];
    derive((const uint8_t *)pass,len,record,(uint32_t *)work,key);
    unsigned different=0;
    if(op==1) copy(record+16,key,32);
    else for(unsigned i=0;i<32;++i) different|=(unsigned)(key[i]^record[i+16]);
    wipe(key,sizeof(key));
    return different==0;
}

/* Scope on-disk account identities to the verified website's Firebase project. */
void zos_website_subject(const uint8_t *uid, size_t size, uint8_t out[32]) {
    static const uint8_t issuer[] = "https://securetoken.google.com/zombieos";
    struct sha256 s;
    zos_sha256_init(&s);
    zos_sha256_update(&s, issuer, sizeof issuer);
    zos_sha256_update(&s, uid, size);
    zos_sha256_finish(&s, out);
}
