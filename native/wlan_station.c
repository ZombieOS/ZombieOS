/* Infrastructure station for open and WPA2-Personal/CCMP BSSes. The radio
 * exchanges FCS-stripped 802.11 frames. IPv4 sees ordinary Ethernet frames. */
#include "wlan_radio.h"
#include "rtl8821ce_radio.h"
#include "wpa2_crypto.h"
#include "network.h"
#include <stdint.h>
#include <string.h>

extern int zos_tls_entropy(uint8_t *, size_t);
enum stage { ABSENT, IDLE, SCAN, AUTH, ASSOC, SECURING, LINKED, FAILED };
enum security { OPEN, PSK, UNSUPPORTED };
enum reason { OK, RADIO, TIMEOUT, REJECTED, CREDENTIALS, MODE, CHANGED };
enum { REASON_4WAY_HANDSHAKE_TIMEOUT = 15 };
enum { AP_LIMIT = 48, NO_AP = UINT32_MAX, MPDU = 2400, QUEUE = 8, ETH_MAX = 1514,
       JOIN_WINDOW_MS = 30000 };
struct network {
    uint8_t bssid[6], ssid[32], ssid_len, rates[12], rate_len, tx_rate;
    uint16_t basic_rates, supported_rates, beacon_interval;
    int8_t max_dbm;
    uint8_t rsn[257], channel, security, signal;
    unsigned rsn_len;
    uint16_t capability;
};
struct key { uint8_t tk[16]; uint64_t rx[17]; bool installed; };
static struct network networks[AP_LIMIT];
static unsigned count, selected = NO_AP, channel, revision, link_generation, attempts;
static uint16_t sequence;
static uint64_t deadline, last_seen, join_until;
static bool await_beacon, retried_challenge;
static enum stage stage;
static enum reason reason;

static const struct wlan_radio_ops rtl8821ce = {
    zos_wlan_ready, zos_wlan_channel, zos_wlan_mac, zos_wlan_link,
    zos_wlan_set_rates, zos_wlan_tx, zos_wlan_rx, NULL
};
static const struct wlan_radio_ops *radio = &rtl8821ce;
static const struct wlan_radio_ops *saved_pci;
static const struct wlan_fullmac_ops *fullmac;

static bool radio_valid(const struct wlan_radio_ops *ops) {
    return ops && ops->ready && ops->channel && ops->mac && ops->link && ops->rx;
}
bool zos_wlan_select(const struct wlan_radio_ops *candidate) {
    if (fullmac || saved_pci || stage!=ABSENT || !radio_valid(candidate)) return false;
    radio = candidate;
    return true;
}
static uint8_t mac[6], frame[MPDU], rx[MPDU];
static uint8_t queue[QUEUE][ETH_MAX];
static size_t lengths[QUEUE];
static unsigned head, queued;
static struct {
    uint8_t pmk[32], ptk[64], pending_ptk[64], anonce[32], snonce[32], last_anonce[32];
    struct key pair, group[4];
    uint64_t replay, request_replay, request_time, tx_pn;
    bool m1, m3;
} keys;
static const uint8_t snap[6] = {0xaa,0xaa,3,0,0,0};
static const uint8_t station_rsn[] = {48,20,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,2,0,0};

static uint16_t le16(const uint8_t *p) { return p[0] | (uint16_t)p[1]<<8; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)p[0]<<8 | p[1]; }
static void putle(uint8_t *p,uint16_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static void putbe(uint8_t *p,uint16_t v) { p[0]=(uint8_t)(v>>8); p[1]=(uint8_t)v; }
static uint64_t be64(const uint8_t *p) {
    uint64_t v=0;
    for (unsigned i=0;i<8;i++) v=(v<<8)|p[i];
    return v;
}
static void erase(void *address,size_t size) {
    volatile uint8_t *p=address;
    while (size--) *p++=0;
}
static bool equal(const void *a,const void *b,size_t n) {
    return !memcmp(a,b,n);
}
static bool same_mic(const uint8_t a[16],const uint8_t b[16]) {
    unsigned diff=0;
    for (unsigned i=0;i<16;i++) diff|=a[i]^b[i];
    return diff==0;
}
static void status(enum stage next,enum reason why) {
    if (stage != next || reason != why) ++revision;
    stage=next; reason=why;
}
static void end(enum stage next,enum reason why) {
    if (stage==LINKED) ++link_generation;
    if (selected<count) {
        if (fullmac) { if (fullmac->ready()) fullmac->leave(); }
        else if (radio->ready()) radio->link(NULL,0);
    }
    erase(&keys,sizeof keys);
    head=queued=0; selected=NO_AP; deadline=join_until=0; await_beacon=retried_challenge=false;
    status(next,why);
}
static void online(void) {
    ++link_generation; join_until=0; await_beacon=retried_challenge=false;
    last_seen=zos_net_now_ms();
    status(LINKED,OK);
}
void zos_wlan_fullmac_detach(const struct wlan_fullmac_ops *ops) {
    if (!ops || fullmac!=ops) return;
    count=0; end(ABSENT,RADIO); fullmac=NULL;
}
static bool usb_can_claim(void) {
    return !saved_pci && !fullmac && (stage==ABSENT || stage==IDLE || stage==FAILED);
}
bool zos_wlan_usb_select(const struct wlan_radio_ops *ops) {
    if (!radio_valid(ops) || ops==radio || !usb_can_claim()) return false;
    end(IDLE,OK); count=0; ++revision;
    saved_pci=radio; radio=ops;
    return true;
}
void zos_wlan_unselect(const struct wlan_radio_ops *ops) {
    if (!saved_pci || ops!=radio) return;
    /* Invalidate the old selection before ending the session: the USB
     * device can already be disconnected and must receive no more I/O. */
    count=0; end(ABSENT,RADIO);
    radio=saved_pci; saved_pci=NULL;
}
bool zos_wlan_fullmac_attach(const struct wlan_fullmac_ops *ops) {
    if (!ops || !ops->ready || !ops->mac || !ops->scan || !ops->results || !ops->join ||
        !ops->leave || !ops->associated || !ops->key || !ops->send || !ops->receive || !usb_can_claim())
        return false;
    end(IDLE,OK); count=0; ++revision;
    fullmac=ops;
    return true;
}
/* Keep only the selected identity and PMK for a bounded, same-session
 * reassociation. Session exit, cancellation and credential failures erase it. */
static void reacquire(uint64_t now) {
    if (!join_until) join_until=now+JOIN_WINDOW_MS;
    if (now>=join_until || selected>=count) { end(FAILED,TIMEOUT); return; }
    if (stage==LINKED) ++link_generation;
    radio->link(NULL,0);
    uint8_t pmk[32]; memcpy(pmk,keys.pmk,sizeof pmk);
    erase(&keys,sizeof keys); memcpy(keys.pmk,pmk,sizeof pmk); erase(pmk,sizeof pmk);
    head=queued=0; await_beacon=true;
    channel=networks[selected].channel;
    if (!radio->channel(channel)) { end(FAILED,RADIO); return; }
    status(AUTH,OK); deadline=now+170;
}
/* An incomplete four-way handshake can mean a lost packet or a bad PSK.
 * Retry one unanswered challenge using fresh keys before asking the user. */
static void handshake_timeout(uint64_t now) {
    if (keys.m1 && retried_challenge) { end(FAILED,CREDENTIALS); return; }
    if (keys.m1) retried_challenge=true;
    reacquire(now);
}
static bool join_mgmt(void);
static bool suite(const uint8_t *p,uint8_t type) {
    return p[0]==0 && p[1]==15 && p[2]==172 && p[3]==type;
}
static bool list_has(const uint8_t **p,size_t *len,uint8_t wanted) {
    if (*len<2) return false;
    unsigned n=le16(*p);
    if (!n || n>(*len-2)/4) return false;
    *p+=2; *len-=2;
    bool found=false;
    while (n--) { found|=suite(*p,wanted); *p+=4; *len-=4; }
    return found;
}
static bool supported_rsn(const uint8_t *p,size_t len) {
    if (len<6 || le16(p)!=1 || !suite(p+2,4)) return false;
    p+=6; len-=6;
    if (!list_has(&p,&len,4) || !list_has(&p,&len,2)) return false;
    if (!len) return true;
    if (len<2 || le16(p)&(1u<<6)) return false; /* PMF required */
    p+=2; len-=2;
    if (!len) return true;
    if (len<2 || le16(p)>(len-2)/16) return false;
    size_t pmkids=2u+16u*le16(p);
    return len==pmkids || len==pmkids+4;
}
/* IEEE Supported Rates bytes encode half-Mbps units; the index in this
 * table is the RTL8821CE legacy descriptor/response-rate bit number. */
static const uint8_t legacy_rates[] = {2,4,11,22,12,18,24,36,48,72,96,108};

static bool collect_rates(const uint8_t *ie, unsigned length, unsigned *common, uint16_t *basic) {
    bool compatible = true;
    for (unsigned i = 0; i < length; ++i) {
        uint8_t rate = ie[i] & 0x7f;
        bool mandatory = (ie[i] & 0x80) != 0;
        unsigned id = 0;
        while (id < sizeof legacy_rates && legacy_rates[id] != rate) ++id;
        if (id == sizeof legacy_rates) {
            if (mandatory) compatible = false;
            continue;
        }
        *common |= 1u << id;
        if (mandatory) *basic |= (uint16_t)(1u << id);
    }
    return compatible;
}

static void select_rates(struct network *ap, unsigned common) {
    ap->supported_rates = (uint16_t)common;
    unsigned candidates = ap->basic_rates ? ap->basic_rates : common;
    unsigned lowest = 255;
    for (unsigned id = 0; id < sizeof legacy_rates; ++id) {
        unsigned bit = 1u << id;
        if (!(common & bit)) continue;
        unsigned rate = legacy_rates[id];
        ap->rates[ap->rate_len++] = (uint8_t)(rate | ((ap->basic_rates & bit) ? 0x80 : 0));
        if ((candidates & bit) && rate < lowest) {
            lowest = rate;
            ap->tx_rate = (uint8_t)id;
        }
    }
    /* If the AP marked no rate as basic, constrain our responses to the
     * lowest common rate, without inventing basic markers in the request. */
    if (common && !ap->basic_rates) ap->basic_rates = (uint16_t)(1u << ap->tx_rate);
}

static bool configure_peer(const struct network *ap) {
    return radio->rates(ap->basic_rates,ap->tx_rate) &&
           (!radio->target || radio->target(ap->bssid,ap->supported_rates,ap->beacon_interval,ap->max_dbm));
}
/* Country triplets (IEEE 802.11) describe the maximum on each covered
 * channel. The Power Constraint element reduces that maximum in dB. */
static int country_power(const uint8_t *p, unsigned length, unsigned ch) {
    if (length < 6 || length % 3 == 2 || (length % 3 == 1 && p[length-1] != 0)) return -128;
    int cap = 127;
    bool covered = false;
    for (unsigned i=3; i+3<=length; i+=3) {
        unsigned first = p[i], count = p[i+1];
        if (!first || first > 14 || ch < first || ch-first >= count) continue;
        int dbm = (int8_t)p[i+2];
        if (dbm < cap) cap = dbm;
        covered = true;
    }
    return covered ? cap : -128;
}
static void beacon(const uint8_t *f,size_t n,int rssi) {
    if (n<36 || (f[16]&1) || !equal(f+10,f+16,6)) return;
    struct network ap={0};
    ap.capability=le16(f+34);
    ap.beacon_interval=le16(f+32);
    if (!(ap.capability&1) || (ap.capability&2)) return;
    memcpy(ap.bssid,f+16,6);
    ap.channel=(uint8_t)channel;
    unsigned common_rates=0;
    int cap=127, reduction=0;
    bool country=false, constraint=false;
    bool legacy=false, seen_ssid=false, compatible=true, seen_rates=false, seen_extended=false;
    for (size_t i=36;i<n;) {
        if (n-i<2 || f[i+1]>n-i-2) return;
        unsigned id=f[i], size=f[i+1];
        const uint8_t *p=f+i+2;
        if (id==0) {
            if (seen_ssid || size>32) return;
            seen_ssid=true; ap.ssid_len=(uint8_t)size; memcpy(ap.ssid,p,size);
        } else if (id==1 || id==50) {
            if (!size || (id==1 && (size>8 || seen_rates)) || (id==50 && seen_extended)) return;
            if (id==1) seen_rates=true;
            else seen_extended=true;
            if (!collect_rates(p,size,&common_rates,&ap.basic_rates)) compatible=false;
        } else if (id==7) {
            if (country) return;
            country=true; cap=country_power(p,size,channel);
        } else if (id==32) {
            if (constraint || size!=1) return;
            constraint=true; reduction=p[0];
        } else if (id==3 && (size!=1 || p[0]!=channel)) return;
        else if (id==48) {
            if (ap.rsn_len) return;
            ap.rsn_len=size+2;
            memcpy(ap.rsn,f+i,ap.rsn_len);
        } else if (id==221 && size>=4 && equal(p,"\x00\x50\xf2\x01",4)) legacy=true;
        i+=2+size;
    }
    if (!ap.ssid_len || !seen_rates) return;
    cap = (!country && reduction) ? -128 : cap-reduction;
    ap.max_dbm = cap < -128 ? -128 : (int8_t)cap;
    select_rates(&ap,common_rates);
    ap.security=(ap.rsn_len || legacy || (ap.capability&16)) ? UNSUPPORTED : OPEN;
    if ((ap.capability&16) && ap.rsn_len && supported_rsn(ap.rsn+2,ap.rsn_len-2)) ap.security=PSK;
    if (!compatible || !common_rates || (radio->target && cap<=-128)) ap.security=UNSUPPORTED;
    ap.signal=(uint8_t)(rssi==0 || rssi<=-100 ? 0 : rssi>=-50 ? 100 : (rssi+100)*2);
    if (await_beacon) {
        const struct network *wanted=&networks[selected];
        if (!equal(wanted->bssid,ap.bssid,6)) return;
        if (wanted->ssid_len!=ap.ssid_len || !equal(wanted->ssid,ap.ssid,ap.ssid_len) ||
            wanted->security!=ap.security || wanted->rsn_len!=ap.rsn_len ||
            !equal(wanted->rsn,ap.rsn,ap.rsn_len)) { end(FAILED,CHANGED); return; }
        if (!configure_peer(&ap)) { end(FAILED,RADIO); return; }
        networks[selected]=ap; ++revision; attempts=0;
        await_beacon=false; deadline=zos_net_now_ms()+700; join_mgmt();
        return;
    }
    unsigned i=0;
    while (i<count && !equal(networks[i].bssid,ap.bssid,6)) ++i;
    if (i==count) { if (i==AP_LIMIT) return; ++count; }
    networks[i]=ap; ++revision;
}
static void header(unsigned type,unsigned flags,const uint8_t *dst,const uint8_t *a3) {
    memset(frame,0,24); frame[0]=(uint8_t)type; frame[1]=(uint8_t)flags;
    memcpy(frame+4,dst,6); memcpy(frame+10,mac,6); memcpy(frame+16,a3,6);
    putle(frame+22,(sequence++ & 4095)<<4);
}
static size_t ie(size_t pos,unsigned id,const uint8_t *data,size_t n) {
    frame[pos++]=(uint8_t)id; frame[pos++]=(uint8_t)n;
    memcpy(frame+pos,data,n); return pos+n;
}
static bool join_mgmt(void) {
    const struct network *ap=&networks[selected];
    if (stage==AUTH) {
        header(0xb0,0,ap->bssid,ap->bssid);
        memset(frame+24,0,6); frame[26]=1;
        return radio->tx(frame,30);
    }
    header(0,0,ap->bssid,ap->bssid);
    putle(frame+24,ap->capability & (1|16|32|1024)); putle(frame+26,10);
    size_t pos=ie(28,0,ap->ssid,ap->ssid_len);
    unsigned base=ap->rate_len>8 ? 8 : ap->rate_len;
    pos=ie(pos,1,ap->rates,base);
    if (ap->rate_len>base) pos=ie(pos,50,ap->rates+base,ap->rate_len-base);
    if (ap->security==PSK) { memcpy(frame+pos,station_rsn,sizeof station_rsn); pos+=sizeof station_rsn; }
    return radio->tx(frame,pos);
}
static bool start_scan(void) {
    if (fullmac) {
        if (!fullmac->ready() || (stage!=IDLE && stage!=FAILED && stage!=ABSENT)) return false;
        end(IDLE,OK);
        if (!fullmac->mac(mac) || !fullmac->scan()) { end(FAILED,RADIO); return false; }
        count=0; status(SCAN,OK); deadline=zos_net_now_ms()+6000;
        return true;
    }
    if (!radio->ready() || (stage!=IDLE && stage!=FAILED && stage!=ABSENT)) return false;
    if (!radio->mac(mac) || !radio->link(NULL,0)) { end(FAILED,RADIO); return false; }
    count=channel=0; end(SCAN,OK);
    return true;
}
static bool connect(unsigned i,const uint8_t *pass,unsigned n) {
    if ((fullmac ? !fullmac->ready() : !radio->rates || !radio->tx || !radio->ready()) ||
        i>=count || (stage!=SCAN && stage!=IDLE && stage!=FAILED)) return false;
    struct network *ap=&networks[i];
    if (ap->security==UNSUPPORTED) { end(FAILED,MODE); return false; }
    if ((ap->security==OPEN && n) || (ap->security==PSK && (!pass || n<8 || n>63))) {
        end(FAILED,CREDENTIALS); return false;
    }
    end(IDLE,OK);
    if (!fullmac && (!radio->channel(ap->channel) || !configure_peer(ap) || !radio->mac(mac))) { end(FAILED,RADIO); return false; }
    if (ap->security==PSK && !zos_wpa2_psk(keys.pmk,pass,n,ap->ssid,ap->ssid_len)) {
        end(FAILED,CREDENTIALS); return false;
    }
    selected=i; channel=ap->channel; attempts=0;
    uint64_t now=zos_net_now_ms();
    join_until=now+JOIN_WINDOW_MS;
    if (fullmac) {
        if (!fullmac->mac(mac) || !fullmac->join(ap->bssid,ap->ssid,ap->ssid_len,ap->security==PSK)) {
            end(FAILED,RADIO); return false;
        }
        status(ASSOC,OK); deadline=now; return true;
    }
    status(AUTH,OK); deadline=now+700;
    join_mgmt(); return true;
}

static void ccmp_inputs(const uint8_t *f,size_t h,uint64_t pn,uint8_t nonce[13],uint8_t aad[24]) {
    uint8_t tid=h==26 ? f[24]&15 : 0;
    nonce[0]=tid; memcpy(nonce+1,f+10,6);
    for (unsigned i=0;i<6;i++) nonce[12-i]=(uint8_t)(pn>>(8*i));
    aad[0]=f[0]&0x8f; aad[1]=f[1]&0xc7;
    memcpy(aad+2,f+4,18); aad[20]=f[22]&15; aad[21]=0;
    aad[22]=tid; aad[23]=0;
}
static bool data_tx(const uint8_t *dst,uint16_t eth_type,const uint8_t *payload,size_t n,bool protect) {
    if (selected>=count || n>ETH_MAX-14) return false;
    if (fullmac) {
        memcpy(frame,dst,6); memcpy(frame+6,mac,6); putbe(frame+12,eth_type);
        memcpy(frame+14,payload,n);
        return fullmac->send(frame,n+14);
    }
    const uint8_t *ap=networks[selected].bssid;
    header(8,protect?0x41:1,ap,dst);
    size_t offset=protect?32:24;
    memcpy(frame+offset,snap,6); putbe(frame+offset+6,eth_type);
    memcpy(frame+offset+8,payload,n);
    size_t endoff=offset+8+n;
    if (protect) {
        if (!keys.pair.installed || keys.tx_pn>=0xffffffffffffull) return false;
        uint64_t pn=++keys.tx_pn;
        frame[24]=(uint8_t)pn; frame[25]=(uint8_t)(pn>>8); frame[26]=0; frame[27]=32;
        for (unsigned i=2;i<6;i++) frame[26+i]=(uint8_t)(pn>>(8*i));
        uint8_t nonce[13],aad[24];
        ccmp_inputs(frame,24,pn,nonce,aad);
        if (!zos_wpa2_seal(frame+offset,n+8,frame+endoff,keys.pair.tk,nonce,aad,22)) return false;
        endoff+=8;
    }
    return radio->tx(frame,endoff);
}

enum { KEY_BASE=99, MIC=81 };
static bool key_reply(const uint8_t *incoming,uint16_t info,const uint8_t *elements,size_t n,
                      const uint8_t *kck,bool protect) {
    uint8_t response[KEY_BASE+sizeof station_rsn]={0};
    response[0]=incoming[0]; response[1]=3; putbe(response+2,95+n); response[4]=2;
    putbe(response+5,info); memcpy(response+9,incoming+9,8);
    if (n) { memcpy(response+17,keys.snonce,32); memcpy(response+KEY_BASE,elements,n); }
    putbe(response+97,n);
    uint8_t digest[16]; zos_wpa2_mic(digest,kck,response,KEY_BASE+n);
    memcpy(response+MIC,digest,16);
    return data_tx(networks[selected].bssid,0x888e,response,KEY_BASE+n,protect);
}
static bool key_mic(uint8_t *packet,size_t len,const uint8_t *kck) {
    uint8_t received[16],actual[16];
    memcpy(received,packet+MIC,16); memset(packet+MIC,0,16);
    zos_wpa2_mic(actual,kck,packet,len);
    memcpy(packet+MIC,received,16);
    return same_mic(received,actual);
}
struct group_install { const uint8_t *tk; unsigned id; };
static bool key_data(uint8_t *p,size_t n,bool pair,struct group_install *gtk) {
    const struct network *ap=&networks[selected];
    bool rsn=false;
    while (n>0) {
        if (p[0]==221 && (n==1 || p[1]==0)) {
            for (size_t j=1;j<n;j++) if (p[j]) return false;
            break;
        }
        if (n<2 || p[1]>n-2) return false;
        size_t len=2+p[1];
        if (p[0]==48) {
            if (rsn || len!=ap->rsn_len || !equal(ap->rsn,p,len)) return false;
            rsn=true;
        } else if (p[0]==221 && len>=6 && suite(p+2,1)) {
            if (len!=24 || gtk->tk) return false;
            gtk->id=p[6]&3; gtk->tk=p+8;
        }
        p+=len; n-=len;
    }
    return (!pair || rsn) && gtk->tk;
}
static bool install_group(const struct group_install *gtk,const uint8_t rsc[8]) {
    struct key *slot=&keys.group[gtk->id];
    for (unsigned i=0;i<4;i++) {
        if (keys.group[i].installed && same_mic(keys.group[i].tk,gtk->tk))
            return i==gtk->id;
    }
    uint64_t pn=0;
    for (unsigned i=0;i<6;i++) pn|=(uint64_t)rsc[i]<<(8*i);
    if (fullmac && !fullmac->key(networks[selected].bssid,gtk->id,gtk->tk,rsc,false)) return false;
    for (unsigned i=0;i<17;i++) slot->rx[i]=pn;
    memcpy(slot->tk,gtk->tk,16); slot->installed=true;
    return true;
}
static void eapol(uint8_t *p,size_t n,bool protected_frame) {
    if ((stage!=SECURING && stage!=LINKED) || networks[selected].security!=PSK ||
        n<KEY_BASE || (p[0]!=1 && p[0]!=2) || p[1]!=3 || p[4]!=2) return;
    size_t len=be16(p+2)+4u, data_len=be16(p+97);
    if (len>n || len!=KEY_BASE+data_len) return;
    uint16_t info=be16(p+5);
    uint64_t replay=be64(p+9);
    if (info==0x008a && be16(p+7)==16) { /* message 1 */
        if ((keys.m3 && replay<=keys.replay) || (keys.m1 && replay<keys.request_replay)) return;
        if (!keys.m1 || !equal(keys.anonce,p+17,32)) {
            uint64_t now=zos_net_now_ms();
            /* A new unauthenticated M1 cannot dislodge installed keys or
             * indefinitely replace the current in-flight handshake. */
            if (keys.m1 && (replay==keys.request_replay || (!protected_frame && now-keys.request_time<1000))) return;
            if (zos_tls_entropy(keys.snonce,32)!=1) {
                if (stage==SECURING) end(FAILED,RADIO);
                return;
            }
            memcpy(keys.anonce,p+17,32);
            zos_wpa2_ptk(keys.pending_ptk,keys.pmk,networks[selected].bssid,mac,keys.anonce,keys.snonce);
            keys.request_time=now;
        }
        keys.request_replay=replay; keys.m1=true;
        key_reply(p,0x010a,station_rsn,sizeof station_rsn,keys.pending_ptk,protected_frame);
        return;
    }
    bool pair=info==0x13ca, group=info==0x1382;
    if ((!pair && !group) || replay<keys.replay) return;
    if (pair && be16(p+7)!=16) return;
    if (pair && keys.m3 && equal(keys.last_anonce,p+17,32) && key_mic(p,len,keys.ptk)) {
        /* A lost M4 can trigger a new authenticated M3 with a later counter.
         * Acknowledge it without resetting any installed key or nonce. */
        if (key_reply(p,0x030a,NULL,0,keys.ptk,protected_frame)) keys.replay=replay;
        return;
    }
    if (pair && (!keys.m1 || replay<=keys.request_replay || !equal(keys.anonce,p+17,32))) return;
    if (group && (stage!=LINKED || !protected_frame)) return;
    const uint8_t *candidate=pair?keys.pending_ptk:keys.ptk;
    if (!key_mic(p,len,candidate)) return;
    if (group && replay==keys.replay) {
        key_reply(p,0x0302,NULL,0,keys.ptk,true);
        return;
    }
    if (replay<=keys.replay || data_len<24 || data_len%8) return;
    uint8_t decoded[512];
    if (data_len>sizeof decoded || !zos_wpa2_unwrap(decoded,candidate+16,p+KEY_BASE,data_len)) return;
    struct group_install gtk={0};
    if (!key_data(decoded,data_len-8,pair,&gtk) ||
        (pair && keys.m3 && same_mic(keys.pair.tk,candidate+32)) ||
        !install_group(&gtk,p+65)) {
        erase(decoded,sizeof decoded); return;
    }
    erase(decoded,sizeof decoded);
    if (pair) {
        /* During pairwise renewal any encrypted M4 still uses the old data
         * key. Only replace it after the acknowledgment has been queued. */
        if (!key_reply(p,0x030a,NULL,0,candidate,protected_frame)) return;
        if (fullmac && !fullmac->key(networks[selected].bssid,0,candidate+32,NULL,true)) {
            end(FAILED,RADIO); return;
        }
        erase(&keys.pair,sizeof keys.pair); keys.tx_pn=0;
        memcpy(keys.pair.tk,candidate+32,16); keys.pair.installed=true;
        memcpy(keys.ptk,candidate,64); memcpy(keys.last_anonce,keys.anonce,32);
        erase(keys.pending_ptk,sizeof keys.pending_ptk); erase(keys.snonce,sizeof keys.snonce);
        keys.m3=true; keys.m1=false; keys.replay=replay;
        if (stage!=LINKED) online();
    } else {
        if (key_reply(p,0x0302,NULL,0,keys.ptk,true)) keys.replay=replay;
    }
}
static void data_rx(uint8_t *f,size_t n) {
    const uint8_t *ap=networks[selected].bssid;
    if ((stage!=LINKED && stage!=SECURING) || (f[0]!=8 && f[0]!=0x88) ||
        (f[1]&3)!=2 || (f[1]&0x84) || (f[22]&15) || !equal(f+10,ap,6) ||
        (!(f[4]&1) && !equal(f+4,mac,6))) return;
    size_t h=f[0]==8 ? 24 : 26;
    if (n<h+8 || (h==26 && (f[24]&128))) return;
    uint8_t *body=f+h; size_t len=n-h;
    bool protected_frame=(f[1]&0x40)!=0;
    if (protected_frame) {
        if (!keys.pair.installed || len<24 || (body[3]&0x3f)!=0x20 || body[2]) return;
        bool group=(f[4]&1)!=0; unsigned kid=body[3]>>6;
        if (!group && kid) return;
        struct key *k=group?&keys.group[kid]:&keys.pair;
        unsigned tid=h==26 ? f[24]&15 : 16;
        uint64_t pn=le16(body);
        for (unsigned i=2;i<6;i++) pn|=(uint64_t)body[2+i]<<(8*i);
        if (!k->installed || pn<=k->rx[tid]) return;
        uint8_t aad[24],nonce[13]; ccmp_inputs(f,h,pn,nonce,aad);
        body+=8; len-=16;
        if (!zos_wpa2_unseal(body,len,body+len,k->tk,nonce,aad,h-2)) return;
        k->rx[tid]=pn;
    }
    if (!equal(body,snap,6)) return;
    if (be16(body+6)==0x888e) {
        if (equal(f+16,ap,6) && equal(f+4,mac,6)) eapol(body+8,len-8,protected_frame);
        return;
    }
    if (stage!=LINKED || (networks[selected].security==PSK && !protected_frame) ||
        len-8>ETH_MAX-14 || queued==QUEUE) return;
    unsigned tail=(head+queued)%QUEUE;
    memcpy(queue[tail],f+4,6); memcpy(queue[tail]+6,f+16,6);
    memcpy(queue[tail]+12,body+6,len-6); lengths[tail]=len+6; ++queued;
    last_seen=zos_net_now_ms();
}
static void input(uint8_t *f,size_t n,int rssi,uint64_t now) {
    if (n<24 || n>MPDU) return;
    if ((f[0]==0x80 || f[0]==0x50) && !(f[1]&0xc7)) {
        if (stage==SCAN || await_beacon) beacon(f,n,rssi);
        else if (stage==LINKED && equal(f+10,networks[selected].bssid,6) && equal(f+16,f+10,6)) last_seen=now;
        return;
    }
    if (selected>=count || await_beacon) return;
    if ((f[0]&0x0c)==8) { data_rx(f,n); return; }
    const uint8_t *ap=networks[selected].bssid;
    if ((f[1]&0xc7) || !equal(f+4,mac,6) || !equal(f+10,ap,6) || !equal(f+16,ap,6)) return;
    if ((f[0]==0xc0 || f[0]==0xa0) && n>=26) {
        if (stage==LINKED) reacquire(now);
        else if (stage==SECURING && le16(f+24)==REASON_4WAY_HANDSHAKE_TIMEOUT) handshake_timeout(now);
        else end(FAILED,REJECTED);
        return;
    }
    if (stage==AUTH && f[0]==0xb0 && n>=30 && !le16(f+24) && le16(f+26)==2) {
        if (le16(f+28)) { end(FAILED,REJECTED); return; }
        status(ASSOC,OK); attempts=0; deadline=now+700; join_mgmt();
    } else if (stage==ASSOC && f[0]==0x10 && n>=30) {
        if (le16(f+26)) { end(FAILED,REJECTED); return; }
        unsigned aid=le16(f+28)&0x3fff;
        if (!aid || aid>2007 || !radio->link(ap,aid)) { end(FAILED,RADIO); return; }
        last_seen=now;
        if (networks[selected].security==OPEN) online();
        else { deadline=now+12000; status(SECURING,OK); }
    }
}
void zos_wlan_fullmac_bss(const uint8_t *bssid, const uint8_t *ssid, unsigned ssid_len,
                          unsigned ch, int rssi, bool privacy, const uint8_t *ies, unsigned len) {
    if (!fullmac || stage!=SCAN || !ssid_len || ssid_len>32 || ch<1 || ch>14 ||
        (bssid[0]&1) || !memcmp(bssid,"\0\0\0\0\0\0",6)) return;
    struct network ap={0};
    memcpy(ap.bssid,bssid,6); memcpy(ap.ssid,ssid,ssid_len);
    ap.ssid_len=ssid_len; ap.channel=ch;
    ap.security=privacy ? UNSUPPORTED : OPEN;
    ap.signal=rssi<=-100 ? 0 : rssi>=-50 ? 100 : (rssi+100)*2;
    bool has_rsn=false, wpa=false;
    for (unsigned at=0; at<len;) {
        if (len-at<2 || ies[at+1]>len-at-2) return;
        unsigned id=ies[at], size=ies[at+1]; const uint8_t *p=ies+at+2;
        if (id==0 && size && (size!=ssid_len || memcmp(ssid,p,size))) return;
        if (id==48) {
            if (has_rsn) return;
            has_rsn=true;
            ap.security=privacy && supported_rsn(p,size) ? PSK : UNSUPPORTED;
            ap.rsn_len=size+2; memcpy(ap.rsn,ies+at,ap.rsn_len);
        }
        if (id==221 && size>=4 && !memcmp(p,"\x00\x50\xf2\x01",4)) wpa=true;
        at+=size+2;
    }
    if (wpa && !has_rsn) ap.security=UNSUPPORTED;
    unsigned i=0;
    while (i<count && memcmp(networks[i].bssid,bssid,6)) ++i;
    if (i==AP_LIMIT) return;
    if (i==count) ++count;
    networks[i]=ap; ++revision;
}
static void poll_fullmac(void) {
    if (!fullmac->ready()) {
        zos_wlan_fullmac_detach(fullmac); return;
    }
    if (stage==ABSENT) status(IDLE,OK);
    uint64_t now=zos_net_now_ms();
    if (stage==SCAN && now>=deadline) {
        if (fullmac->results()) status(IDLE,OK);
        else { count=0; end(FAILED,RADIO); }
    }
    if (selected>=count) return;
    if (join_until && now>=join_until) { end(FAILED,stage==SECURING && keys.m1 ? CREDENTIALS : TIMEOUT); return; }
    if (now>=deadline) {
        int linked=fullmac->associated(networks[selected].bssid);
        deadline=now+500;
        if (linked<0 || (!linked && (stage==LINKED || stage==SECURING))) { end(FAILED,REJECTED); return; }
        if (linked && stage==ASSOC) {
            if (networks[selected].security==PSK) status(SECURING,OK);
            else online();
        }
    }
    if (stage!=SECURING && stage!=LINKED) return;
    if (stage==LINKED && keys.m1 && now-keys.request_time>=12000) {
        erase(keys.pending_ptk,sizeof keys.pending_ptk);
        erase(keys.snonce,sizeof keys.snonce);
        keys.m1=false;
    }
    for (unsigned i=0; i<16 && queued<QUEUE; i++) {
        int n=fullmac->receive(rx,sizeof rx);
        if (n<=0) break;
        if (n<14 || (unsigned)n>ETH_MAX || (!(rx[0]&1) && memcmp(rx,mac,6))) continue;
        if (be16(rx+12)==0x888e) {
            if (!memcmp(rx+6,networks[selected].bssid,6) && !memcmp(rx,mac,6))
                eapol(rx+14,n-14,stage==LINKED && keys.pair.installed);
            if (selected>=count) return;
        } else if (stage==LINKED) {
            unsigned tail=(head+queued)%QUEUE;
            memcpy(queue[tail],rx,n); lengths[tail]=n; ++queued;
        }
    }
}
static void poll(void) {
    if (fullmac) { poll_fullmac(); return; }
    if (!radio->ready()) {
        if (stage!=ABSENT) { count=0; end(ABSENT,RADIO); }
        return;
    }
    if (stage==ABSENT) status(IDLE,OK);
    uint64_t now=zos_net_now_ms();
    if (join_until && now>=join_until) {
        end(FAILED,stage==SECURING && keys.m1 && retried_challenge ? CREDENTIALS : TIMEOUT);
        return;
    }
    if (await_beacon && now>=deadline) {
        for (unsigned i=0;i<11;i++) {
            channel=channel%11+1;
            if (radio->channel(channel)) break;
        }
        deadline=now+170;
    }
    if (stage==SCAN && (!channel || now>=deadline)) {
        /* Passive dwell spans the common 100 TU beacon interval. No active
         * probe is sent on a frequency without regulatory authorization. */
        do {
            if (++channel>11) { status(IDLE,OK); break; }
        } while (!radio->channel(channel));
        deadline=now+170;
    }
    /* Leave unread MPDUs in the radio ring while the Ethernet queue is full.
     * IPv4 drains the queue immediately after this poll. */
    for (unsigned i=0;i<32 && queued<QUEUE;i++) {
        int rssi=0, n=radio->rx(rx,sizeof rx,&rssi);
        if (n<=0) break;
        input(rx,(size_t)n,rssi,now);
    }
    if (stage==LINKED && keys.m1 && now-keys.request_time>=12000) {
        erase(keys.pending_ptk,sizeof keys.pending_ptk);
        erase(keys.snonce,sizeof keys.snonce);
        keys.m1=false;
    }
    if (!await_beacon && (stage==AUTH || stage==ASSOC) && now>=deadline) {
        if (++attempts>=4) reacquire(now);
        else { deadline=now+700; join_mgmt(); }
    } else if (stage==SECURING && now>=deadline) handshake_timeout(now);
    else if (stage==LINKED && now-last_seen>=15000) reacquire(now);
}
uint32_t zos_wlan_station(uint32_t op,uintptr_t address,uint32_t idx,uint32_t value) {
    uint8_t *p=(uint8_t *)address;
    switch (op) {
    case 0: return stage;
    case 1: return reason;
    case 2: return revision;
    case 3: return count;
    case 4: {
        if (idx>=count || value>=networks[idx].ssid_len) return 0;
        uint8_t c=networks[idx].ssid[value];
        return c>=32 && c<=126 ? c : '?';
    }
    case 5: return idx<count ? networks[idx].security : UNSUPPORTED;
    case 17: return fullmac || (radio->rates && radio->tx);
    case 6: return idx<count ? networks[idx].signal : 0;
    case 7: return start_scan();
    case 8: return connect(idx,p,value);
    case 9:
        if (!fullmac && selected<count && stage>=ASSOC && stage<=LINKED) {
            header(0xc0,0,networks[selected].bssid,networks[selected].bssid);
            putle(frame+24,3); radio->tx(frame,26);
        }
        end((fullmac ? fullmac->ready() : radio->ready()) ? IDLE : ABSENT,OK); return 1;
    case 10: return selected;
    case 11: poll(); return 0;
    case 12: return idx<6 && stage==LINKED ? mac[idx] : 0;
    case 13:
        if (!p || value<14 || value>ETH_MAX || stage!=LINKED || !equal(p+6,mac,6) || be16(p+12)==0x888e)
            return 0;
        return data_tx(p,be16(p+12),p+14,value-14,keys.pair.installed);
    case 14:
        if (!p || !queued || stage!=LINKED) return 0;
        {
            size_t n=lengths[head];
            if (value<n) return 0;
            memcpy(p,queue[head],n); head=(head+1)%QUEUE; --queued; return (uint32_t)n;
        }
    case 15: return link_generation;
    case 16:
        /* Opening a password prompt takes a snapshot of the displayed scan
         * results. Subsequent beacons cannot change that row under the user. */
        if (stage!=SCAN || idx>=count || networks[idx].security==UNSUPPORTED) return 0;
        status(IDLE,OK); return 1;
    default: return 0;
    }
}
