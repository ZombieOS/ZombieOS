/* Firmware-resident Broadcom 4320 Wireless RNDIS, station mode.
 * Microsoft Remote NDIS 1.0 and NDIS 802.11 OIDs. The adapter owns its
 * regulatory configuration and runs the 802.11 association and CCMP engine.
 * USB owns the command buffer; use it synchronously and never retain a key. */
#include "wlan_radio.h"
#include <string.h>

extern uint32_t zos_rndis_usb(uint32_t, uintptr_t, uint32_t);
extern int zos_tls_entropy(uint8_t *,size_t);
enum { INIT=2, QUERY=4, SET=5, FILTER=0x1010e, MEDIA_STATE=0x10114,
       PHYSICAL_MEDIUM=0x10202, PERMANENT_MAC=0x01010101, BSSID=0x0d010101,
       SSID=0x0d010102, INFRA=0x0d010108, DISASSOC=0x0d010115,
       AUTH=0x0d010118, PRIVACY=0x0d010119, SCAN=0x0d01011a, CIPHER=0x0d01011b,
       ADD_KEY=0x0d01011d, BSS_LIST=0x0d010217, SMALL=1025, CAPACITY=12288 };
static uint8_t *command, address[6];
static uint32_t transaction;
static bool awake, short_reply;
static uint32_t u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24);
}
static void put(uint8_t *p,uint32_t v) {
    for (unsigned i=0;i<4;i++) p[i]=(uint8_t)(v>>(8*i));
}
static void wipe(uint8_t *p,size_t n) {
    volatile uint8_t *v=p;
    while (n--) *v++=0;
}
static unsigned exchange(unsigned type,unsigned length,unsigned capacity) {
    short_reply=false;
    if (!++transaction) ++transaction;
    put(command,type); put(command+4,length); put(command+8,transaction);
    unsigned actual=zos_rndis_usb(1,(uintptr_t)command,length);
    wipe(command,length);
    if (actual!=length) return 0;
    for (unsigned attempt=0;attempt<10;attempt++) {
        actual=zos_rndis_usb(2,(uintptr_t)command,capacity);
        if (actual==UINT32_MAX) return 0;
        if (actual>=8 && actual<=capacity) {
            unsigned size=u32(command+4);
            uint32_t reply=u32(command);
            if (reply==(0x80000000u|type) && size>=16 && actual>=16 && u32(command+8)==transaction) {
                unsigned result=u32(command+12);
                short_reply=(size>actual && actual==capacity) || result==0xc0010014u ||
                            result==0xc0010016u || result==0x80000005u;
                return result==0 && size<=actual ? size : 0;
            }
            if (size>actual || size<8) return 0;
            if (reply==8 && size>=12) {
                put(command,0x80000008u); put(command+4,16); put(command+12,0);
                if (zos_rndis_usb(1,(uintptr_t)command,16)!=16) return 0;
            }
        }
        zos_rndis_usb(6,0,0);
    }
    return 0;
}
static uint8_t *query(unsigned oid,unsigned *length,unsigned capacity) {
    /* The bootstrap OIDs on this family accept Windows' padded input form.
     * Wireless OIDs have no input data. */
    unsigned input=oid==PHYSICAL_MEDIUM ? 4 : oid==PERMANENT_MAC ? 48 : 0;
    memset(command,0,28+input); put(command+12,oid);
    if (input) { put(command+16,input); put(command+20,20); }
    unsigned size=exchange(QUERY,28+input,capacity);
    if (size<24) return NULL;
    uint32_t n=u32(command+16),offset=u32(command+20);
    if (offset<16 || offset>size-8) return NULL;
    if (n>size-8-offset) { short_reply=size==capacity; return NULL; }
    *length=n;
    return command+8+offset;
}
static bool set(unsigned oid,const uint8_t *p,unsigned n) {
    memset(command,0,28); put(command+12,oid); put(command+16,n); put(command+20,20);
    if (n) memcpy(command+28,p,n);
    return exchange(SET,28+n,SMALL)>=16;
}
static bool scalar(unsigned oid,unsigned value) {
    uint8_t p[4]; put(p,value); return set(oid,p,4);
}
static bool ready(void) { return command && zos_rndis_usb(0,0,0); }
static bool mac(uint8_t *out) { memcpy(out,address,6); return ready(); }
static bool scan(void) {
    /* The DISASSOCIATE OID powers down these radios. Selecting an
     * unmatchable, random binary SSID in infrastructure mode wakes them. */
    if (!awake) {
        uint8_t idle[36]={32,0,0,0,1,255};
        if (!zos_tls_entropy(idle+6,30)) return false;
        for (unsigned i=6;i<36;i++) if (!idle[i]) idle[i]=1;
        if (!scalar(INFRA,1) || !set(SSID,idle,sizeof idle)) return false;
        awake=true;
    }
    return scalar(SCAN,1);
}
static bool results(void) {
    unsigned size=0;
    const uint8_t *p=query(BSS_LIST,&size,4096);
    if (!p && short_reply) p=query(BSS_LIST,&size,CAPACITY);
    if (!p || size<4) return false;
    unsigned entries=u32(p); p+=4; size-=4;
    for (unsigned i=0;i<entries;i++) {
        if (size<116) return false;
        unsigned n=u32(p), ies=u32(p+112), ssid=u32(p+12);
        if (n<116 || n>size || ies>n-116) return false;
        unsigned khz=u32(p+72);
        unsigned ch=khz==2484000 ? 14 : khz>=2412000 && khz<=2472000 && (khz-2412000)%5000==0 ?
                    1+(khz-2412000)/5000 : 0;
        if (ch && ies>=12 && u32(p+92)==1 && (p[126]&3)==1 && ssid && ssid<=32)
            zos_wlan_fullmac_bss(p+4,p+16,ssid,ch,(int32_t)u32(p+52),
                                 u32(p+48)!=0 || (p[126]&16),p+128,ies-12);
        p+=n; size-=n;
    }
    return true;
}
static bool join(const uint8_t *bssid,const uint8_t *name,unsigned n,bool wpa) {
    uint8_t ssid[36]={0};
    if (!n || n>32) return false;
    put(ssid,n); memcpy(ssid+4,name,n);
    awake=true;
    return scalar(INFRA,1) && scalar(AUTH,wpa?7:0) && scalar(PRIVACY,wpa?1:0) &&
           scalar(CIPHER,wpa?6:1) && set(BSSID,bssid,6) && set(SSID,ssid,sizeof ssid);
}
static void leave(void) { set(DISASSOC,NULL,0); awake=false; }
static int associated(const uint8_t *bssid) {
    unsigned len=0;
    uint8_t *p=query(MEDIA_STATE,&len,SMALL);
    if (!p || len!=4) return -1;
    if (u32(p)!=0) return 0;
    p=query(BSSID,&len,SMALL);
    if (!p || len!=6) return -1;
    return memcmp(p,bssid,6)==0 ? 1 : -1;
}
static bool key(const uint8_t *bssid,unsigned index,const uint8_t *tk,const uint8_t *rsc,bool pair) {
    uint8_t p[48]={0};
    if (index>=4 || (pair && (index || !zos_rndis_usb(5,0,0)))) return false;
    put(p,sizeof p); put(p+4,(pair?0xc0000000u:0x20000000u)|index); put(p+8,16);
    memcpy(p+12,bssid,6); if (rsc) memcpy(p+24,rsc,8); memcpy(p+32,tk,16);
    bool ok=set(ADD_KEY,p,sizeof p);
    wipe(p,sizeof p);
    return ok;
}
static bool send(const uint8_t *p,size_t n) { return zos_rndis_usb(3,(uintptr_t)p,(uint32_t)n)!=0; }
static int receive(uint8_t *p,size_t n) { return (int)zos_rndis_usb(4,(uintptr_t)p,(uint32_t)n); }
static const struct wlan_fullmac_ops ops={ready,mac,scan,results,join,leave,associated,key,send,receive};

/* USB has already selected the configuration and claimed the bulk pipes. */
uint32_t zos_rndis_wireless(uint32_t op,uintptr_t data,uint32_t bytes) {
    if (!op) {
        command=NULL; awake=false; zos_wlan_fullmac_detach(&ops); return 0;
    }
    if (op!=1 || !data || bytes!=CAPACITY) return 0;
    command=(uint8_t *)data; awake=false;
    memset(command,0,24); put(command+12,1); put(command+20,4096);
    if (exchange(INIT,24,SMALL)<52 || u32(command+16)!=1 || !(u32(command+24)&1) ||
        u32(command+28)!=0 || !u32(command+32) || u32(command+36)<1558) goto fail;
    unsigned len=0;
    uint8_t *p=query(PHYSICAL_MEDIUM,&len,SMALL);
    if (!p || len!=4 || u32(p)!=1) goto fail;
    p=query(PERMANENT_MAC,&len,SMALL);
    if (!p || len!=6 || (p[0]&1) || !memcmp(p,"\0\0\0\0\0\0",6)) goto fail;
    memcpy(address,p,6);
    if (!scalar(FILTER,9) || !zos_wlan_fullmac_attach(&ops)) goto fail;
    return 1;
fail:
    command=NULL; return 0;
}
