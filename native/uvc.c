/* USB Video Class VS descriptors and YUY2 payload framing. All hardware
 * requests and endpoint ownership stay in the Z# USB driver. */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include "desktop_pages.h"
#include "compositor.h"

struct alternate { uint8_t number, interval, burst; uint16_t packet; };
struct profile {
    unsigned config, interface, address, format, frame, width, height, interval, probe_size;
    struct alternate choices[32], endpoint;
    unsigned count;
};
static struct profile video;
static uint8_t *buffers, *partial, *complete;
static unsigned filled, frame_id, generation;
static bool synchronized, discarded;
static unsigned le16(const uint8_t *d) { return d[0] | (unsigned)d[1]<<8; }
static uint32_t le32(const uint8_t *d) { return le16(d) | (uint32_t)le16(d+2)<<16; }
static void put32(uint8_t *d,uint32_t n) {
    for (unsigned i=0;i<4;i++) d[i]=(uint8_t)(n>>(i*8));
}
static unsigned frame_size(void) { return video.width*video.height*2; }
static void release(void) {
    if (buffers) zos_ram_wipe_release((uintptr_t)buffers);
    buffers=partial=complete=NULL;
    synchronized=discarded=false;
    filled=generation=0;
}
static bool inspect(const uint8_t *config,size_t bytes,unsigned speed) {
    static const uint8_t yuy2[]={ 'Y','U','Y','2',0,0,16,0,128,0,0,170,0,56,155,113 };
    video=(struct profile){0};
    if (!config || bytes<9 || config[1]!=2 || le16(config+2)!=bytes ||
        (speed!=1 && speed!=3)) return false;
    unsigned format=0, address=0, iface=0, alt=0, best=UINT32_MAX;
    bool vc=false, vs=false;
    video.config=config[5];
    for (size_t i=0;i<bytes;) {
        const uint8_t *d=config+i;
        if (bytes-i<2 || d[0]<2 || d[0]>bytes-i) return false;
        unsigned n=d[0]; i+=n;
        if (d[1]==4) {
            if (n<9) return false;
            iface=d[2]; alt=d[3]; vc=d[5]==14 && d[6]==1; vs=d[5]==14 && d[6]==2;
            format=address=0;
        } else if (d[1]==0x24 && n>=3 && vc && !alt && d[2]==1 && n>=12) {
            unsigned version=le16(d+3);
            video.probe_size=version>=0x150?48:version>=0x110?34:26;
        } else if (d[1]==0x24 && n>=3 && vs && !alt) {
            if (d[2]==1 && n>=13) address=d[6];
            if (d[2]==4 || d[2]==6 || d[2]==0x10) {
                format=d[2]==4 && n>=27 && !memcmp(d+5,yuy2,sizeof yuy2) && d[21]==16?d[3]:0;
            } else if (d[2]==5 && format && (address&0xf0)==0x80 && (address&15) && n>=26) {
                unsigned w=le16(d+5), h=le16(d+7), time=le32(d+21);
                if (!d[3] || !w || w>1280 || (w&1) || !h || h>960 || !time ||
                    (d[25]?26u+4u*d[25]>n:n<38)) continue;
                /* Prefer 320x240 to leave USB bandwidth for audio and input. */
                unsigned score=(w>320?w-320:320-w)+(h>240?h-240:240-h);
                if (score>=best) continue;
                best=score;
                video.interface=iface; video.address=address; video.format=format; video.frame=d[3];
                video.width=w; video.height=h; video.interval=time;
            }
        }
    }
    if (!video.config || !video.frame || !video.probe_size) return false;
    for (size_t i=0;i<bytes;) {
        const uint8_t *d=config+i;
        i+=d[0];
        if (d[1]==4) { iface=d[2]; alt=d[3]; vs=d[5]==14 && d[6]==2; }
        if (!vs || iface!=video.interface || !alt || d[1]!=5 || d[0]<7 ||
            d[2]!=video.address || (d[3]&3)!=1 || !d[6] || d[6]>16) continue;
        unsigned raw=le16(d+4), packet=raw&2047, burst=(raw>>11)&3;
        unsigned interval=d[6]-1+(speed==1?3:0);
        if (!packet || interval>15 || raw>>13 || packet>(speed==1?1023:1024) ||
            burst>(speed==1?0:2) || video.count==32) continue;
        video.choices[video.count++]=(struct alternate){alt,interval,burst,packet};
    }
    return video.count!=0;
}
static bool negotiated(const uint8_t *d,unsigned n) {
    if (!d || n!=video.probe_size || d[2]!=video.format || d[3]!=video.frame ||
        !le32(d+4) || le32(d+18)<frame_size()) return false;
    unsigned requested=le32(d+22), best=UINT32_MAX;
    if (!requested) return false;
    for (unsigned i=0;i<video.count;i++) {
        struct alternate ep=video.choices[i];
        unsigned capacity=ep.packet*(ep.burst+1u);
        if (capacity>=requested && capacity<best) { best=capacity; video.endpoint=ep; }
    }
    return best!=UINT32_MAX;
}
static void publish(void) {
    if (discarded || filled!=frame_size()) return;
    uint8_t *next=complete?complete:buffers+frame_size();
    complete=partial; partial=next;
    if (++generation==0) ++generation;
}
static void payload(const uint8_t *p,unsigned n) {
    if (!partial || !n) return;
    if (n<2 || p[0]<2 || p[0]>n) { discarded=true; return; }
    unsigned id=p[1]&1;
    if (!synchronized || id!=frame_id) {
        if (synchronized) publish();
        frame_id=id; filled=0; discarded=false; synchronized=true;
    }
    if ((p[1]&0x40) || p[0]<2u+((p[1]&4)?4u:0u)+((p[1]&8)?6u:0u)) discarded=true;
    n-=p[0];
    if (n>frame_size()-filled) discarded=true;
    if (!discarded) { memcpy(partial+filled,p+p[0],n); filled+=n; }
    if (p[1]&2) { publish(); discarded=true; }
}
static uint8_t clip(int n) { return n<0?0:n>255?255:(uint8_t)n; }
static void paint(unsigned x,unsigned y,unsigned w,unsigned h) {
    if (!complete || !w || !h) return;
    unsigned fw=video.width, fh=video.height;
    if ((uint64_t)w*fh>(uint64_t)h*fw) { unsigned fit=(uint64_t)h*fw/fh; x+=(w-fit)/2; w=fit; }
    else { unsigned fit=(uint64_t)w*fh/fw; y+=(h-fit)/2; h=fit; }
    if (!w || !h) return;
    uint8_t row[1280*4]; unsigned previous=UINT32_MAX;
    for (unsigned dy=0;dy<h;dy++) {
        unsigned sy=(uint64_t)dy*fh/h;
        if (sy!=previous) {
            previous=sy;
            const uint8_t *p=complete+2*fw*sy;
            for (unsigned sx=0;sx<fw;sx+=2,p+=4) {
                int u=p[1]-128,v=p[3]-128;
                for (unsigned k=0;k<2;k++) {
                    int luma=298*(p[k*2]-16)+128;
                    uint8_t *out=row+4*(sx+k);
                    out[0]=clip((luma+409*v)>>8); out[1]=clip((luma-100*u-208*v)>>8);
                    out[2]=clip((luma+516*u)>>8); out[3]=255;
                }
            }
        }
        zos_ui_rgba_row(x,y+dy,w,row,fw);
    }
}
/* Z# kernel binding only; arguments never originate in guest app memory. */
uint32_t zos_uvc(uint32_t op,uintptr_t addr,uint32_t a,uint32_t b,uint32_t c) {
    uint8_t *p=(uint8_t *)addr;
    switch(op) {
    case 1: return inspect(p,a,b);
    case 2: return video.interface;
    case 3: return video.config;
    case 4: return video.probe_size;
    case 5:
        if (!p || !video.frame) return 0;
        memset(p,0,video.probe_size); p[0]=1; p[2]=video.format; p[3]=video.frame;
        put32(p+4,video.interval); return 1;
    case 6: return negotiated(p,a);
    case 7: return video.endpoint.number;
    case 8: return video.endpoint.packet;
    case 9: return video.endpoint.burst;
    case 10: return video.endpoint.interval;
    case 11: return 2*(video.address&15)+1;
    case 12:
        release();
        if (!frame_size()) return 0;
        buffers=zos_desktop_alloc(2*frame_size()); partial=buffers; return buffers!=NULL;
    case 13: payload(p,a); return generation;
    case 14: discarded=true; return 0;
    case 15: return generation;
    case 16: paint((unsigned)addr,a,b,c); return 0;
    case 17: release(); return 0;
    default:return 0;
    }
}
