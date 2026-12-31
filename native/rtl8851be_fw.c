/* SPDX-License-Identifier: BSD-3-Clause
 * Realtek RTL8851B AX firmware container and download protocol, from the
 * public rtw89 v6.15 headers, fw.c and efuse.c (Realtek, 2019-2023).
 * See native/licenses/rtw88.txt. The controller verifies its own code.
 */
#include "rtl8851be_fw.h"
#include "desktop_pages.h"
#include "sha256.h"
#include <string.h>

enum { IMAGE_BYTES = 286000, CHUNK = 2020, MAX_SECTIONS = 10, FW_CTRL = 0x1e0 };
struct section { const uint8_t *data; size_t bytes; };
struct plan {
    uint8_t header[8 + 32 + 16 * MAX_SECTIONS];
    unsigned header_bytes, count;
    struct section sections[MAX_SECTIONS];
};
extern const uint8_t *zos_kernel_file(size_t *bytes);
static uint32_t le32(const uint8_t *b) {
    return b[0] | (uint32_t)b[1]<<8 | (uint32_t)b[2]<<16 | (uint32_t)b[3]<<24;
}
static const uint8_t *asset(size_t *n) {
    size_t size = 0;
    const uint8_t *file = zos_kernel_file(&size);
    if (!file || size < 16 || memcmp(file+size-16,"ZOS51FW1",8)) return NULL;
    *n = le32(file+size-8);
    if (!*n || *n > size-16 || le32(file+size-4)!=IMAGE_BYTES) return NULL;
    return file+size-16-*n;
}
static bool lz_length(const uint8_t **p, const uint8_t *end, size_t *n) {
    if (*n!=15) return true;
    unsigned b;
    do {
        if (*p==end || *n>IMAGE_BYTES) return false;
        b=*(*p)++; *n+=b;
    } while (b==255);
    return true;
}
/* A single length-bounded LZ4 block. Back references can overlap their output. */
static bool unpack(const uint8_t *p, size_t size, uint8_t *out, size_t length) {
    const uint8_t *end=p+size;
    size_t written=0;
    while (p<end) {
        unsigned token=*p++;
        size_t literals=token>>4, match=token&15;
        if (!lz_length(&p,end,&literals) || literals>(size_t)(end-p) || literals>length-written) return false;
        memcpy(out+written,p,literals); p+=literals; written+=literals;
        if (p==end) return written==length;
        if (end-p<2) return false;
        unsigned distance=p[0]+256u*p[1]; p+=2;
        if (!distance || distance>written || !lz_length(&p,end,&match) || match+4>length-written) return false;
        for (size_t j=0;j<match+4;++j,++written) out[written]=out[written-distance];
    }
    return false;
}
static bool secure(const struct rtl8851be_board *board) {
    return board->mss[0]!=0xff || board->mss[1]!=0xff;
}
bool rtl8851be_fw_idmem(const struct rtl8851be_board *board, uint8_t *mode) {
    size_t n;
    if (!board || !mode || board->cut!=1 || secure(board) || !asset(&n)) return false;
    *mode=0;
    return true;
}
static enum rtl8851be_fw_result prepare(const uint8_t *fw, size_t length,
                                        const struct rtl8851be_board *board, struct plan *p) {
    if (board->cut!=1) return RTL8851BE_FW_CUT;
    if (length<32 || le32(fw)!=0x88510102 || fw[15]!=0) return RTL8851BE_FW_IMAGE;
    p->count=fw[25];
    if (!p->count || p->count>MAX_SECTIONS) return RTL8851BE_FW_IMAGE;
    unsigned fixed=32+p->count*16;
    size_t at=fixed;
    if (fixed>length) return RTL8851BE_FW_IMAGE;
    if (fw[30]&1) {
        at=fw[14];
        if (at<fixed+8 || at>length || le32(fw+fixed)!=at-fixed) return RTL8851BE_FW_IMAGE;
    }
    p->header_bytes=8+fixed;
    memset(p->header,0,8);
    p->header[0]=0x0d; /* H2C category MAC (1), class FWDL (3), function FWHDR_DL (0). */
    p->header[4]=(uint8_t)p->header_bytes; p->header[5]=p->header_bytes>>8;
    memcpy(p->header+8,fw,fixed);
    p->header[8+28]=(uint8_t)CHUNK; p->header[8+29]=CHUNK>>8;
    bool security=false;
    for (unsigned i=0;i<p->count;++i) {
        const uint8_t *s=fw+32+16*i;
        uint32_t flags=le32(s+4), mssc=le32(s+8);
        size_t bytes=(flags&0xffffff)+((flags&(1u<<28)) ? 8 : 0);
        if (!bytes || bytes>length-at) return RTL8851BE_FW_IMAGE;
        p->sections[i]=(struct section){.data=fw+at,.bytes=bytes};
        at+=bytes;
        if (((flags>>24)&15)!=9) continue;
        /* This vendor image carries one embedded signature and zero external
         * MSS alternatives. Refuse any other layout or selector. */
        if (security || mssc) return RTL8851BE_FW_IMAGE;
        security=true;
    }
    return security && at==length ? RTL8851BE_FW_OK : RTL8851BE_FW_IMAGE;
}
static enum rtl8851be_fw_result status(const struct rtl8851be_io *io, bool final) {
    for (unsigned us=0;us<400000;us+=10) {
        unsigned v=io->r8(io->base,FW_CTRL);
        if (v==0xff) return RTL8851BE_FW_CHIP_GONE;
        switch ((v>>5)&7) {
        case 2: return RTL8851BE_FW_CHECKSUM;
        case 3: return RTL8851BE_FW_SECURITY;
        case 4: return RTL8851BE_FW_CUT;
        case 7: return final ? RTL8851BE_FW_OK : RTL8851BE_FW_PATH;
        }
        if (!final && (v&4)) return RTL8851BE_FW_OK;
        io->delay_us(10);
    }
    return final ? RTL8851BE_FW_TIMEOUT : RTL8851BE_FW_PATH;
}
static enum rtl8851be_fw_result transmit(const struct rtl8851be_io *io, const struct plan *p,
                                        void *context, rtl8851be_fw_sender send) {
    unsigned v=io->r8(io->base,FW_CTRL);
    if (v==0xff) return RTL8851BE_FW_CHIP_GONE;
    if ((v&3)!=3 || ((v>>5)&7)>1) return RTL8851BE_FW_PATH;
    if (!send(context,p->header,p->header_bytes,false)) return RTL8851BE_FW_HEADER;
    enum rtl8851be_fw_result result=status(io,false);
    if (result) return result;
    io->w32(io->base,0x160,0); io->w32(io->base,0x164,0);
    for (unsigned i=0;i<p->count;++i) {
        const struct section *s=&p->sections[i];
        for (size_t at=0;at<s->bytes;) {
            size_t n=s->bytes-at;
            if (n>CHUNK) n=CHUNK;
            if (!send(context,s->data+at,n,true)) return RTL8851BE_FW_TRANSFER;
            at+=n;
        }
    }
    return status(io,true);
}
enum rtl8851be_fw_result rtl8851be_fw_download(const struct rtl8851be_io *io,
    const struct rtl8851be_board *board, void *context, rtl8851be_fw_sender send) {
    static const uint8_t expected[32]={0x27,0xae,0x0a,0xdb,0x03,0xa0,0x7e,0x79,
        0x8a,0xa6,0xc5,0x91,0x3c,0xd5,0x6e,0x75,0x81,0xbb,0x95,0xf6,0x8c,0x08,0x10,0x1b,
        0xf6,0x42,0xae,0xad,0xd8,0xb5,0x2d,0x4e};
    if (!io || !board || !send) return RTL8851BE_FW_IMAGE;
    if (board->cut!=1) return RTL8851BE_FW_CUT;
    /* This pinned member has an embedded signature and no external MSS pool. */
    if (secure(board)) return RTL8851BE_FW_MSS;
    size_t n;
    const uint8_t *blob=asset(&n);
    if (!blob) return RTL8851BE_FW_IMAGE;
    uint8_t *fw=zos_desktop_alloc(IMAGE_BYTES);
    if (!fw) return RTL8851BE_FW_NOMEM;
    enum rtl8851be_fw_result result=RTL8851BE_FW_IMAGE;
    if (unpack(blob,n,fw,IMAGE_BYTES)) {
        struct sha256 hash;
        uint8_t digest[32];
        zos_sha256_init(&hash); zos_sha256_update(&hash,fw,IMAGE_BYTES); zos_sha256_finish(&hash,digest);
        struct plan plan;
        if (!memcmp(digest,expected,sizeof digest)) {
            result=prepare(fw,IMAGE_BYTES,board,&plan);
            if (!result) result=transmit(io,&plan,context,send);
        }
    }
    zos_desktop_free(fw);
    return result;
}
