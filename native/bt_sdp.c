/* The A2DP Audio Source service record, served over classic SDP on PSM 1. */
#include "bt_sdp.h"
#include <string.h>

struct entry { uint16_t id; uint8_t size, value[24]; };
static const struct entry record[]={
    {0x0000,5,{0x0a,0,1,0,0}},                        /* service record handle */
    {0x0001,5,{0x35,3,0x19,0x11,0x0a}},              /* Audio Source */
    {0x0004,18,{0x35,16,0x35,6,0x19,1,0,0x09,0,0x19,
                        0x35,6,0x19,0,0x19,0x09,1,3}}, /* L2CAP PSM, AVDTP v1.3 */
    {0x0005,5,{0x35,3,0x19,0x10,0x02}},              /* public browse group */
    {0x0006,11,{0x35,9,0x09,0x65,0x6e,0x09,0,0x6a,0x09,1,0}},
    {0x0009,10,{0x35,8,0x35,6,0x19,0x11,0x0d,0x09,1,3}},
    {0x0100,23,{0x25,21,'Z','o','m','b','i','e','O','S',' ','A','u','d','i','o',' ','S','o','u','r','c','e'}},
    {0x0311,3,{0x09,0,1}},                           /* source feature: player */
};
static uint32_t query_key;
static unsigned next_offset;
void zos_bt_sdp_reset(void) { next_offset=0; query_key=0; }

static unsigned be16(const uint8_t *p) { return ((unsigned)p[0]<<8)|p[1]; }
static void put16(uint8_t *p,unsigned x) { p[0]=x>>8; p[1]=x; }
static unsigned error(uint8_t *out,unsigned reason) {
    out[0]=1; put16(out+3,2); put16(out+5,reason); return 7;
}
struct input { const uint8_t *p; unsigned len; };
static int take(struct input *in,unsigned n,struct input *value) {
    if (n>in->len) return 0;
    value->p=in->p; value->len=n; in->p+=n; in->len-=n; return 1;
}
static int seq(struct input *in,struct input *value) {
    if (in->len<2) return 0;
    unsigned n;
    if (in->p[0]==0x35) { n=in->p[1]; in->p+=2; in->len-=2; }
    else if (in->p[0]==0x36 && in->len>=3) { n=be16(in->p+1); in->p+=3; in->len-=3; }
    else return 0;
    return take(in,n,value);
}
static int pattern(struct input *in,int *matched) {
    struct input list,v; *matched=1;
    if (!seq(in,&list) || !list.len) return 0;
    unsigned count=0;
    static const uint8_t suffix[]={0,0,0x10,0,0x80,0,0,0x80,0x5f,0x9b,0x34,0xfb};
    while (list.len && ++count<=12) {
        uint8_t tag=*list.p++; list.len--;
        unsigned n=tag==0x19?2:tag==0x1a?4:tag==0x1c?16:0;
        if (!n || !take(&list,n,&v)) return 0;
        if (n>2) {
            if (v.p[0] || v.p[1] || (n==16 && memcmp(v.p+4,suffix,sizeof(suffix)))) *matched=0;
            v.p+=2;
        }
        unsigned uuid=be16(v.p);
        if (uuid!=0x110a && uuid!=0x110d && uuid!=0x1002 && uuid!=0x100 && uuid!=0x19) *matched=0;
    }
    return list.len==0;
}
static int list_attrs(struct input *in,unsigned *mask) {
    struct input list,v; *mask=0;
    if (!seq(in,&list) || !list.len) return 0;
    while (list.len) {
        unsigned tag=*list.p++; list.len--;
        unsigned n=tag==9?2:tag==10?4:0;
        if (!n || !take(&list,n,&v)) return 0;
        unsigned low=be16(v.p),high=n==2?low:be16(v.p+2);
        if (low>high) return 0;
        for (unsigned k=0;k<sizeof(record)/sizeof(record[0]);k++)
            if (low<=record[k].id && high>=record[k].id) *mask|=1u<<k;
    }
    return 1;
}
unsigned zos_bt_sdp_reply(const uint8_t *req,unsigned len,uint8_t *out,unsigned mtu) {
    if (len<5 || mtu<48) return 0;
    unsigned op=req[0]; out[1]=req[1]; out[2]=req[2];
    if (be16(req+3)!=len-5) return error(out,4);
    struct input in={req+5,len-5}; int matched=1;
    if (op==2 || op==6) {
        if (!pattern(&in,&matched)) return error(out,3);
    } else if (op==4) {
        if (in.len<4) return error(out,3);
        if (be16(in.p)!=1 || be16(in.p+2)!=0) return error(out,2);
        in.p+=4; in.len-=4;
    } else return error(out,3);
    if (in.len<3) return error(out,3);
    unsigned max=be16(in.p); in.p+=2; in.len-=2;
    if (op==2) {
        if (!max) return error(out,3);
        if (in.len!=1 || *in.p) return error(out,5);
        out[0]=3; put16(out+5,matched); put16(out+7,matched);
        unsigned end=9;
        if (matched) { put16(out+end,1); put16(out+end+2,0); end+=4; }
        out[end++]=0; put16(out+3,end-5); return end;
    }
    unsigned mask;
    if (max<7 || !list_attrs(&in,&mask)) return error(out,3);
    uint32_t key=op;
    for (const uint8_t *p=req+5;p<in.p;p++) key=(key^*p)*16777619u;
    unsigned offset=0;
    if (in.len==3 && in.p[0]==2) {
        offset=be16(in.p+1);
        if (!offset || offset!=next_offset || key!=query_key) return error(out,5);
    } else if (in.len!=1 || *in.p) return error(out,5);
    uint8_t attrs[192]={0x35,0,0x35,0}; unsigned start=op==6?2:0, n=start+2;
    if (matched) {
        for (unsigned i=0;i<sizeof(record)/sizeof(record[0]);i++) {
            if (!(mask & (1u<<i))) continue;
            attrs[n++]=9; put16(attrs+n,record[i].id); n+=2;
            memcpy(attrs+n,record[i].value,record[i].size); n+=record[i].size;
        }
        attrs[start+1]=n-start-2;
    } else n=2;
    if (op==6) attrs[1]=n-2;
    if (offset>=n) return error(out,5);
    unsigned copy=n-offset;
    if (copy>max) copy=max;
    if (copy>mtu-10) copy=mtu-10;
    out[0]=op+1; put16(out+5,copy); memcpy(out+7,attrs+offset,copy);
    unsigned end=7+copy;
    if (offset+copy<n) {
        next_offset=offset+copy; query_key=key;
        out[end++]=2; put16(out+end,next_offset); end+=2;
    } else { out[end++]=0; zos_bt_sdp_reset(); }
    put16(out+3,end-5); return end;
}
