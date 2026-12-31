/* IPv4 host support for the guest authentication client. No credentials are
 * processed here. Ethernet send and receive are synchronous, bounded calls
 * into the Z# driver. Poll is single-threaded and never waits for a peer. */
#include "network.h"
#include "dns_name.h"

extern uint32_t zos_net_ether(uint32_t, uintptr_t, uint32_t);
extern void zk_serial_write(const char *);
extern void zk_serial_number(uint64_t);
/* A kernel without the optional TCP transport can still acquire a lease. */
extern void zos_tcp_input(uint32_t, uint32_t, const uint8_t *, size_t) __attribute__((weak));

enum { DOWN, SELECTING, REQUESTING, BOUND, RENEWING, REBINDING };
enum { ETH_IP = 0x0800, ETH_ARP = 0x0806, UDP = 17, TCP = 6 };
static const uint8_t broadcast[6] = {255,255,255,255,255,255};
static const char identity_name[] = "identitytoolkit.googleapis.com";
static const char bundle_name[] = "www.zombieos.com";
enum resolver_origin { IDENTITY_ORIGIN, BUNDLE_ORIGIN, HOST_ORIGIN };
static enum resolver_origin origin;
static bool lookup_requested;
static char requested_name[254];
static char question_name[254];
static uint8_t mac[6], tx[1514], rx[1518];
static uint64_t now, retry_at, renew_at, rebind_at, expires_at;
static uint32_t local, mask, gateway, dns, server, offer, xid;
static unsigned phase, attempts;
static uint16_t packet_id;
static uint32_t resolved_ip;
static uint64_t dns_at;
static uint64_t alias_expires;
static uint16_t dns_id, dns_port;
static unsigned dns_tries, aliases;
static bool edns;
struct neighbor {
    uint32_t ip;
    uint8_t mac[6];
    uint64_t retry, until;
    bool found;
};
static struct neighbor peers[4];
static unsigned evict;

static uint16_t get16(const uint8_t *p) { return (uint16_t)((p[0]<<8)|p[1]); }
static uint32_t get32(const uint8_t *p) { return ((uint32_t)get16(p)<<16)|get16(p+2); }
static void put16(uint8_t *p, uint16_t n) { p[0]=(uint8_t)(n>>8); p[1]=(uint8_t)n; }
static void put32(uint8_t *p, uint32_t n) { put16(p,(uint16_t)(n>>16)); put16(p+2,(uint16_t)n); }
static void zero(void *dst, size_t n) { uint8_t *p=dst; while (n--) *p++=0; }
static void copy(uint8_t *d, const uint8_t *s, size_t n) { while (n--) *d++=*s++; }
static bool same(const uint8_t *a,const uint8_t *b,size_t n) {
    while (n--) if (*a++ != *b++) return false;
    return true;
}
static void start_query(uint64_t at) {
    const char *name = origin == HOST_ORIGIN ? requested_name :
                       origin == BUNDLE_ORIGIN ? bundle_name : identity_name;
    size_t k = 0;
    do { question_name[k] = name[k]; } while (name[k++]);
    resolved_ip=0; aliases=0; alias_expires=UINT64_MAX;
    dns_port=0; dns_tries=0; dns_at=at;
}
static uint32_t words(uint32_t sum,const uint8_t *p,size_t n) {
    while (n >= 2) { sum+=get16(p); p+=2; n-=2; }
    if (n) sum+=(uint32_t)*p<<8;
    return sum;
}
static uint16_t checksum(uint32_t sum) {
    while (sum >> 16) sum=(sum & 0xffffu)+(sum>>16);
    return (uint16_t)~sum;
}
static uint32_t pseudo(uint32_t src,uint32_t dst,unsigned proto,size_t n) {
    return (src>>16)+(src&65535)+(dst>>16)+(dst&65535)+proto+(uint32_t)n;
}
static bool unicast_ip(uint32_t ip) {
    return (ip>>24)!=0 && (ip>>24)!=127 && (ip>>28)<14;
}
static bool unicast_mac(const uint8_t *p) {
    static const uint8_t zeros[6];
    return !(p[0]&1) && !same(p,zeros,6);
}
static void log_ip(uint32_t ip) {
    for (unsigned i=0;i<4;++i) {
        if (i) zk_serial_write(".");
        zk_serial_number((ip>>(24-i*8))&255);
    }
}
static uint32_t transaction(void) {
    /* Vary DHCP XIDs, DNS IDs and ephemeral ports across clients and boots.
     * Authentication of the remote service belongs to TLS. */
    uint32_t lo,hi;
    __asm__ volatile("rdtsc":"=a"(lo),"=d"(hi));
    static uint32_t sequence;
    uint32_t x=lo ^ hi ^ ++sequence ^ get32(mac+2);
    x^=x>>16; x*=0x7feb352dU; x^=x>>15; x*=0x846ca68bU; x^=x>>16;
    return x ? x : 1;
}
static bool send_frame(const uint8_t *dst,uint16_t type,size_t length) {
    copy(tx,dst,6); copy(tx+6,mac,6); put16(tx+12,type);
    if (length<60) { zero(tx+length,60-length); length=60; }
    return zos_net_ether(3,(uintptr_t)tx,(uint32_t)length)!=0;
}
static void arp_packet(unsigned op,uint32_t ip,const uint8_t *destination) {
    uint8_t *p=tx+14;
    put16(p,1); put16(p+2,ETH_IP); p[4]=6; p[5]=4; put16(p+6,(uint16_t)op);
    copy(p+8,mac,6); put32(p+14,local);
    if (op==1) zero(p+18,6); else copy(p+18,destination,6);
    put32(p+24,ip);
    send_frame(destination,ETH_ARP,42);
}
static const uint8_t *next_hop(uint32_t ip) {
    if (!local || !unicast_ip(ip)) return 0;
    uint32_t hop=(((ip^local)&mask)==0) ? ip : gateway;
    if (!unicast_ip(hop)) return 0;
    struct neighbor *entry=0;
    for (unsigned i=0;i<4;++i) if (peers[i].ip==hop) {entry=&peers[i];break;}
    if (!entry) {
        entry=&peers[(evict++)%4];
        zero(entry,sizeof(*entry)); entry->ip=hop;
    }
    if (entry->found && entry->until>now) return entry->mac;
    entry->found=false;
    if (now>=entry->retry) { arp_packet(1,hop,broadcast); entry->retry=now+1000; }
    return 0;
}
static void arp_input(const uint8_t *p,size_t n,const uint8_t *source) {
    if (!local || n<28 || get16(p)!=1 || get16(p+2)!=ETH_IP || p[4]!=6 || p[5]!=4 ||
        !unicast_mac(p+8) || !same(source,p+8,6) || get32(p+24)!=local) return;
    uint16_t op=get16(p+6);
    uint32_t ip=get32(p+14);
    if ((op!=1 && op!=2) || (op==2 && !same(p+18,mac,6))) return;
    if (unicast_ip(ip)) for (unsigned i=0;i<4;++i) if (peers[i].ip==ip) {
        peers[i].found=true; peers[i].until=now+60000;
        copy(peers[i].mac,p+8,6); break;
    }
    if (op==1) arp_packet(2,ip,p+8);
}
static bool ipv4_frame(uint32_t src,uint32_t dst,uint8_t proto,
                       const uint8_t *data,size_t length,const uint8_t *to) {
    if (length>1480) return false;
    uint8_t *p=tx+14;
    p[0]=0x45; p[1]=0; put16(p+2,(uint16_t)(length+20));
    put16(p+4,++packet_id); put16(p+6,0x4000); p[8]=64; p[9]=proto;
    put16(p+10,0); put32(p+12,src); put32(p+16,dst);
    put16(p+10,checksum(words(0,p,20))); copy(p+20,data,length);
    return send_frame(to,ETH_IP,34+length);
}
uint32_t zos_ipv4_local(void) { return local; }
/* A single client owns the resolver and socket at a time. Switch origins
 * only on an explicit request, discarding in-flight replies for the old one. */
static uint32_t resolve(enum resolver_origin target) {
    /* Application DNS can be parked across frames. A background identity
     * lookup must wait until the host consumer has finished with its answer. */
    if (origin==HOST_ORIGIN && lookup_requested && target!=origin) return 0;
    if (target != origin || (!lookup_requested && (!resolved_ip || now >= dns_at))) {
        origin = target;
        edns = true;
        start_query(now);
    }
    lookup_requested = true;
    return resolved_ip;
}
uint32_t zos_identity_addr(void) { return resolve(IDENTITY_ORIGIN); }
uint32_t zos_bundle_addr(void) { return resolve(BUNDLE_ORIGIN); }

bool zos_host_lookup_begin(const uint8_t *host, size_t n) {
    char normalized[254];
    if (!zos_dns_normalize(host, n, normalized)) return false;
    for (size_t i = 0; i <= n; ++i) requested_name[i] = normalized[i];
    origin = HOST_ORIGIN;
    edns = true;
    start_query(now);
    lookup_requested = true;
    return true;
}
uint32_t zos_host_lookup_addr(void) { return origin == HOST_ORIGIN ? resolved_ip : 0; }
static void lookup_end(enum resolver_origin target) {
    if (origin == target) {
        lookup_requested = false;
        dns_port = 0;
    }
}
void zos_bundle_lookup_end(void) { lookup_end(BUNDLE_ORIGIN); }
void zos_host_lookup_end(void) { lookup_end(HOST_ORIGIN); }
uint64_t zos_net_now_ms(void) { return now; }
bool zos_ipv4_send(uint32_t remote,uint8_t protocol,const uint8_t *data,size_t length) {
    if (length>1480 || (!data && length)) return false;
    const uint8_t *to=next_hop(remote);
    return to && ipv4_frame(local,remote,protocol,data,length,to);
}
static bool udp_send(uint32_t src,uint32_t dst,uint16_t sport,uint16_t dport,
                     const uint8_t *data,size_t length) {
    uint8_t udp[568];
    size_t n=length+8;
    if (length>sizeof(udp)-8) return false;
    const uint8_t *to=dst==0xffffffff ? broadcast : next_hop(dst);
    if (!to) return false;
    put16(udp,sport); put16(udp+2,dport); put16(udp+4,(uint16_t)n); put16(udp+6,0);
    copy(udp+8,data,length);
    uint16_t c=checksum(words(pseudo(src,dst,UDP,n),udp,n));
    put16(udp+6,c ? c : 65535);
    return ipv4_frame(src,dst,UDP,udp,n,to);
}
static void fresh(void) {
    phase=SELECTING; local=mask=gateway=dns=server=offer=0;
    edns=true; start_query(now); xid=transaction(); retry_at=now; attempts=0;
    zero(peers,sizeof(peers));
}
static void dhcp_send(void) {
    uint8_t p[300]; zero(p,sizeof(p));
    p[0]=1; p[1]=1; p[2]=6; put32(p+4,xid); copy(p+28,mac,6);
    bool existing=phase==RENEWING || phase==REBINDING;
    if (existing) put32(p+12,local); else put16(p+10,0x8000);
    put32(p+236,0x63825363u);
    size_t i=240;
    p[i++]=53; p[i++]=1; p[i++]=phase==SELECTING ? 1 : 3;
    if (phase==REQUESTING) {
        p[i++]=50; p[i++]=4; put32(p+i,offer); i+=4;
        p[i++]=54; p[i++]=4; put32(p+i,server); i+=4;
    }
    p[i++]=55; p[i++]=6; p[i++]=1; p[i++]=3; p[i++]=6;
    p[i++]=51; p[i++]=58; p[i++]=59; p[i++]=255;
    bool sent=udp_send(existing ? local : 0,phase==RENEWING ? server : 0xffffffff,
                       68,67,p,sizeof(p));
    if (!sent) { retry_at=now+200; return; }
    retry_at=now+(1000u<<(attempts>4 ? 4 : attempts)); ++attempts;
}
struct dhcp_options { uint32_t server,mask,router,dns,lease,t1,t2; uint8_t kind; };
static bool options(const uint8_t *p,size_t n,struct dhcp_options *o) {
    for (size_t i=240;i<n;) {
        uint8_t tag=p[i++];
        if (!tag) continue;
        if (tag==255) return true;
        if (i==n) return false;
        uint8_t len=p[i++];
        if (len>n-i) return false;
        if (tag==53 && len==1) o->kind=p[i];
        if (len==4) {
            if (tag==54) o->server=get32(p+i);
            if (tag==1) o->mask=get32(p+i);
            if (tag==51) o->lease=get32(p+i);
            if (tag==58) o->t1=get32(p+i);
            if (tag==59) o->t2=get32(p+i);
        }
        if (len>=4 && len%4==0) {
            if (tag==3) o->router=get32(p+i);
            if (tag==6) o->dns=get32(p+i);
        }
        i+=len;
    }
    return false;
}
static void dhcp_input(const uint8_t *p,size_t n) {
    if (n<241 || p[0]!=2 || p[1]!=1 || p[2]!=6 || get32(p+4)!=xid ||
        !same(p+28,mac,6) || get32(p+236)!=0x63825363u) return;
    struct dhcp_options o={0};
    if (!options(p,n,&o) || !unicast_ip(o.server)) return;
    uint32_t address=get32(p+16);
    if (phase==SELECTING && o.kind==2 && unicast_ip(address)) {
        phase=REQUESTING; offer=address; server=o.server; retry_at=now; attempts=0; return;
    }
    if (phase!=REQUESTING && phase!=RENEWING && phase!=REBINDING) return;
    if (phase!=REBINDING && o.server!=server) return;
    if (o.kind==6) { fresh(); return; }
    if (o.kind!=5 || !o.lease) return;
    if (phase!=REQUESTING && !address) address=local;
    if (!unicast_ip(address) || (phase==REQUESTING && address!=offer)) return;
    uint32_t subnet=o.mask ? o.mask : mask;
    uint32_t inverse=~subnet;
    if (!subnet || (inverse&(inverse+1))) return;
    uint32_t router=o.router, resolver=o.dns;
    if (phase!=REQUESTING) { if (!router) router=gateway; if (!resolver) resolver=dns; }
    if (router && (!unicast_ip(router) || ((router^address)&subnet))) return;
    if (resolver && !unicast_ip(resolver)) return;
    bool changed=local!=address || mask!=subnet || gateway!=router || dns!=resolver;
    local=address; mask=subnet; gateway=router; dns=resolver; server=o.server;
    uint64_t duration=(uint64_t)o.lease*1000;
    uint64_t t1=(uint64_t)o.t1*1000, t2=(uint64_t)o.t2*1000;
    if (!t2 || t2>=duration) t2=duration*7/8;
    if (!t1 || t1>=t2) t1=duration/2;
    renew_at=now+t1; rebind_at=now+t2; expires_at=now+duration;
    if (o.lease==0xffffffffU) renew_at=rebind_at=expires_at=UINT64_MAX;
    phase=BOUND;
    if (changed) {
        zero(peers,sizeof(peers)); edns=true; start_query(now);
        zk_serial_write("ZOS_NETWORK_LEASE ip="); log_ip(local);
        zk_serial_write(" gateway="); log_ip(gateway); zk_serial_write(" dns="); log_ip(dns);
        zk_serial_write("\n");
    }
}
static void dns_query(void) {
    /* 12-byte header, maximally sized wire name, type/class and empty OPT. */
    uint8_t p[282]={0};
    uint32_t tag=transaction();
    uint16_t port=(uint16_t)(49152+(tag>>16)%16384), id=(uint16_t)tag;
    if (dns_tries>=2) edns=false; /* Some older resolvers silently drop OPT. */
    put16(p,id); put16(p+2,0x0100); put16(p+4,1);
    size_t i=12, label=i++;
    for (size_t k=0;question_name[k];++k) {
        if (question_name[k]=='.') { p[label]=(uint8_t)(i-label-1); label=i++; }
        else p[i++]=(uint8_t)question_name[k];
    }
    p[label]=(uint8_t)(i-label-1); p[i++]=0;
    put16(p+i,1); put16(p+i+2,1); i+=4;
    if (edns) {
        put16(p+10,1); /* One additional record, OPT with a 1232-byte payload. */
        p[i++]=0; put16(p+i,41); put16(p+i+2,1232);
        i+=10; /* Flags, extended RCODE and RDLENGTH remain zero. */
    }
    if (!udp_send(local,dns,port,53,p,i)) { dns_at=now+200; return; }
    dns_port=port; dns_id=id;
    dns_at=now+(1000u<<(dns_tries>5 ? 5 : dns_tries)); ++dns_tries;
}
/* Decode a DNS host name. Compression must point backwards. Restrict the
 * comparison alphabet to host names and cap both output and pointer hops. */
static bool name_at(const uint8_t *p,size_t n,size_t *offset,char out[254]) {
    size_t i=*offset, count=0;
    unsigned jumps=0;
    bool jumped=false;
    while (i<n) {
        uint8_t len=p[i++];
        if (!len) {
            if (!jumped) *offset=i;
            out[count]=0;
            return true;
        }
        if ((len&0xc0)==0xc0) {
            if (i==n || ++jumps>32) return false;
            size_t dest=((size_t)(len&63)<<8)|p[i++];
            if (dest<12 || dest>=i-2) return false;
            if (!jumped) *offset=i;
            jumped=true; i=dest; continue;
        }
        if (len>63 || len>n-i || count+(count!=0)+len>253) return false;
        if (count) out[count++]='.';
        while (len--) {
            uint8_t c=p[i++];
            if (c>='A' && c<='Z') c=(uint8_t)(c+32);
            if (!((c>='a' && c<='z') || (c>='0' && c<='9') || c=='-' || c=='_')) return false;
            out[count++]=(char)c;
        }
    }
    return false;
}
static bool same_name(const char *a,const char *b) {
    while (*a && *a==*b) { ++a; ++b; }
    return *a==*b;
}
static void dns_input(const uint8_t *p,size_t n) {
    if (n<12 || !dns_port || get16(p)!=dns_id || get16(p+4)!=1) return;
    uint16_t flags=get16(p+2), answers=get16(p+6);
    if (!(flags&0x8000) || (flags&0x7800) || (flags&0x0200) || answers>64) return;
    size_t i=12;
    char wanted[254], owner[254];
    if (!name_at(p,n,&i,wanted) || !same_name(wanted,question_name) ||
        i+4>n || get16(p+i)!=1 || get16(p+i+2)!=1) return;
    if ((flags&15)!=0) {
        dns_port=0;
        if (edns && ((flags&15)==1 || (flags&15)==4)) {
            edns=false; dns_at=now;
        } else if ((flags&15)==3) start_query(now+60000);
        return;
    }
    size_t first=i+4;
    uint64_t until=alias_expires;
    unsigned followed=0;
    for (;;) {
        i=first;
        bool alias=false;
        for (unsigned j=0;j<answers;++j) {
            if (!name_at(p,n,&i,owner) || n-i<10) return;
            unsigned type=get16(p+i), cls=get16(p+i+2), len=get16(p+i+8);
            uint32_t seconds=get32(p+i+4); i+=10;
            if (len>n-i) return;
            if (cls==1 && same_name(owner,wanted)) {
                if (type==1 && len==4 && unicast_ip(get32(p+i))) {
                    if (seconds>86400) seconds=86400;
                    uint64_t expires=now+(uint64_t)seconds*1000;
                    if (expires<until) until=expires;
                    resolved_ip=get32(p+i); dns_port=0; dns_tries=0;
                    dns_at=until>now ? until : now+1;
                    zk_serial_write(origin == HOST_ORIGIN ? "ZOS_NETWORK_HOST_DNS ip=" : origin == BUNDLE_ORIGIN ? "ZOS_NETWORK_BUNDLE_DNS ip=" : "ZOS_NETWORK_IDENTITY_DNS ip="); log_ip(resolved_ip);
                    zk_serial_write("\n"); return;
                }
                if (type==5) {
                    size_t end=i;
                    if (!name_at(p,n,&end,wanted) || end!=i+len) return;
                    if (!wanted[0] || same_name(wanted,owner) || aliases+followed>=8) {
                        start_query(now+60000); return;
                    }
                    uint64_t expires=now+(uint64_t)seconds*1000;
                    if (expires<until) until=expires;
                    ++followed;
                    alias=true; break;
                }
            }
            i+=len;
        }
        if (!alias) break;
    }
    /* A recursive resolver may send only the CNAME. Continue with a new
     * transaction bound to that name and cap the chain across datagrams. */
    if (followed) {
        size_t k=0;
        do { question_name[k]=wanted[k]; } while (wanted[k++]);
        aliases+=followed; alias_expires=until; dns_port=0; dns_tries=0; dns_at=now;
    }
}
static void ip_input(const uint8_t *p,size_t n) {
    if (n<20 || p[0]>>4!=4) return;
    size_t header=(p[0]&15)*4u, length=get16(p+2);
    if (header<20 || length<header || length>n || (get16(p+6)&0xbfff) ||
        checksum(words(0,p,header))) return;
    uint32_t src=get32(p+12), dst=get32(p+16);
    if (!unicast_ip(src)) return;
    const uint8_t *body=p+header;
    size_t size=length-header;
    if (p[9]==TCP && local && dst==local && zos_tcp_input) {
        zos_tcp_input(src,dst,body,size); return;
    }
    if (p[9]!=UDP || size<8) return;
    size_t bytes=get16(body+4);
    if (bytes<8 || bytes>size || (get16(body+6) &&
        checksum(words(pseudo(src,dst,UDP,bytes),body,bytes)))) return;
    uint16_t sport=get16(body), dport=get16(body+2);
    if (dport==68 && sport==67 && (dst==0xffffffff || dst==local ||
        ((phase==SELECTING || phase==REQUESTING) && bytes>=28 && dst==get32(body+8+16)))) {
        dhcp_input(body+8,bytes-8);
    } else if (local && dst==local && src==dns && sport==53 && dport==dns_port) {
        dns_input(body+8,bytes-8);
    }
}
void zos_net_poll(void) {
    if (!zos_net_ether(1,0,0)) {
        if (phase!=DOWN) { fresh(); phase=DOWN; }
        return;
    }
    if (phase==DOWN) {
        for (unsigned i=0;i<6;++i) mac[i]=(uint8_t)zos_net_ether(2,0,i);
        if (!unicast_mac(mac)) return;
        fresh();
    }
    for (unsigned i=0;i<8;++i) {
        size_t n=zos_net_ether(4,(uintptr_t)rx,sizeof(rx));
        if (!n) break;
        if (n<14 || n>sizeof(rx) || (!same(rx,mac,6) && !same(rx,broadcast,6))) continue;
        uint16_t type=get16(rx+12);
        if (type==ETH_IP) ip_input(rx+14,n-14);
        if (type==ETH_ARP) arp_input(rx+14,n-14,rx+6);
    }
    if (local && now>=expires_at) fresh();
    if ((phase==BOUND || phase==RENEWING) && now>=rebind_at) {
        phase=REBINDING; xid=transaction(); retry_at=now; attempts=0;
    } else if (phase==BOUND && now>=renew_at) {
        phase=RENEWING; xid=transaction(); retry_at=now; attempts=0;
    }
    if (phase!=BOUND && now>=retry_at) {
        if (phase==REQUESTING && attempts>=5) fresh();
        dhcp_send();
    }
    if (lookup_requested && local && dns && now>=dns_at) {
        if (resolved_ip || (aliases && now>alias_expires && dns_tries>0)) start_query(now);
        dns_query();
    }
}
void zos_net_tick(uint32_t elapsed_ms) { now+=elapsed_ms; zos_net_poll(); }
uint32_t zos_net_service(uint32_t operation,uint32_t value) {
    switch (operation) {
        case 0: zos_net_tick(value); return 0;
        case 1: return resolved_ip && origin == IDENTITY_ORIGIN ? 3 : local ? 2 : phase!=DOWN ? 1 : 0;
        case 2: return local;
        case 3: return mask;
        case 4: return gateway;
        case 5: return dns;
        case 6: return zos_identity_addr();
        default: return 0;
    }
}
