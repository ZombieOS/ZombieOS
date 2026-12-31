/* One polled TCP client stream shared by kernel and application services. Stop-and-wait transmission
 * bounds the retransmission state to one segment. The receiver uses cumulative
 * acknowledgements: an out-of-order segment elicits an ACK for the missing byte.
 * No dynamic allocation, TCP offload, or IP fragmentation is required. */
#include "tcp.h"
#include "network.h"

extern int zos_tls_entropy(uint8_t *, size_t);
extern void zk_time_sleep_ms(uint32_t);

enum { FIN = 1, SYN = 2, RST = 4, PSH = 8, ACK = 16 };
enum { MSS = 1460, RECV_CAP = 32768, MAX_TIMEOUT = 30000 };
enum state { IDLE, SYN_SENT, OPEN, FAILED };

static struct {
    enum state state;
    uint32_t local, remote, una, next, expected, window_seq, window_ack;
    uint16_t lport, rport, window, mss;
    uint64_t expires;
    unsigned head, buffered;
    bool peer_fin, ack_pending, syn_sent;
    uint8_t rx[RECV_CAP];
} conn;

static uint16_t be16(const uint8_t *p) { return ((uint16_t)p[0]<<8) | p[1]; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)be16(p)<<16 | be16(p+2); }
static void put16(uint8_t *p, uint16_t v) { p[0]=(uint8_t)(v>>8); p[1]=(uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p,(uint16_t)(v>>16)); put16(p+2,(uint16_t)v); }
static bool before(uint32_t a, uint32_t b) { return (a-b) >> 31; }
static uint16_t tcp_checksum(uint32_t src, uint32_t dst, const uint8_t *p, size_t n) {
    uint32_t sum = (src>>16)+(src&0xffff)+(dst>>16)+(dst&0xffff)+6+(uint32_t)n;
    while (n >= 2) { sum += be16(p); p+=2; n-=2; }
    if (n) sum += (uint32_t)*p << 8;
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

/* The IPv4 sender copies the complete packet into its TX queue before this
 * function returns, and reports false while ARP or a TX descriptor is pending. */
static bool send_segment(uint32_t seq, unsigned flags, const uint8_t *data, size_t n) {
    uint8_t p[20+MSS];
    size_t h = (flags & SYN) ? 24 : 20;
    if (n > sizeof p-h || zos_ipv4_local()!=conn.local) return false;
    put16(p,conn.lport); put16(p+2,conn.rport); put32(p+4,seq);
    put32(p+8,flags & ACK ? conn.expected : 0);
    p[12]=(uint8_t)((h/4)<<4); p[13]=(uint8_t)flags;
    put16(p+14,(uint16_t)(RECV_CAP-conn.buffered));
    put16(p+16,0); put16(p+18,0);
    if (flags & SYN) { p[20]=2; p[21]=4; put16(p+22,MSS); }
    for (size_t i=0;i<n;i++) p[h+i]=data[i];
    put16(p+16,tcp_checksum(conn.local,conn.remote,p,h+n));
    return zos_ipv4_send(conn.remote,6,p,h+n);
}

static void send_ack(void) {
    conn.ack_pending = !send_segment(conn.next,ACK,0,0);
}

static bool peer_mss(const uint8_t *p, size_t n, uint16_t *result) {
    uint16_t max = 536;  /* IPv4 default when no MSS option is present. */
    while (n) {
        uint8_t type=*p++;
        n--;
        if (type==0) break;
        if (type==1) continue;
        if (!n || *p < 2 || (size_t)(*p-1) > n) return false;
        size_t size=*p;
        if (type==2) {
            if (size!=4 || be16(p+1)==0) return false;
            max=be16(p+1);
        }
        p+=size-1; n-=size-1;
    }
    *result = max < MSS ? max : MSS;
    return true;
}

void zos_tcp_input(uint32_t src, uint32_t dst, const uint8_t *p, size_t n) {
    if ((conn.state!=SYN_SENT && conn.state!=OPEN) || src!=conn.remote || dst!=conn.local ||
        n<20 || n>1480 || be16(p)!=conn.rport || be16(p+2)!=conn.lport ||
        tcp_checksum(src,dst,p,n)!=0) return;
    size_t h=(p[12]>>4)*4u;
    if (h<20 || h>n) return;
    uint8_t flags=p[13];
    uint32_t seq=be32(p+4), ack=be32(p+8);
    if (conn.state==SYN_SENT) {
        if (!conn.syn_sent || !(flags & ACK) || ack!=conn.next) return;
        if (flags & RST) { conn.state=FAILED; return; }
        if (!(flags & SYN) || (flags & FIN) || n!=h || !peer_mss(p+20,h-20,&conn.mss)) return;
        conn.expected=seq+1; conn.una=ack;
        conn.window_seq=seq; conn.window_ack=ack; conn.window=be16(p+14);
        conn.state=OPEN;
        send_ack();
        return;
    }

    if (flags & RST) {
        if (seq==conn.expected) conn.state=FAILED;
        return;
    }
    if (flags & SYN) { send_ack(); return; }
    if (!(flags & ACK)) return;
    uint32_t space = RECV_CAP-conn.buffered;
    uint32_t length=(uint32_t)(n-h), occupied=length+((flags & FIN)!=0);
    /* We can ACK out-of-order and retransmitted segments without advancing
     * either direction. Only accept a sequence range containing RCV.NXT. */
    if ((!occupied && seq!=conn.expected) ||
        (occupied && (before(conn.expected,seq) || conn.expected-seq>=occupied || !space))) {
        send_ack();
        return;
    }
    if (before(conn.next,ack)) { send_ack(); return; }
    if (!before(ack,conn.una)) {
        conn.una=ack;
        if (before(conn.window_seq,seq) || (conn.window_seq==seq && !before(ack,conn.window_ack))) {
            conn.window=be16(p+14); conn.window_seq=seq; conn.window_ack=ack;
        }
    }
    if (!occupied) return;
    if (conn.peer_fin) { send_ack(); return; }
    uint32_t skip=conn.expected-seq;
    size_t fresh=length-skip;
    if (fresh>space) fresh=space;
    for (size_t i=0; i<fresh; ++i)
        conn.rx[(conn.head+conn.buffered+i)%RECV_CAP]=p[h+skip+i];
    conn.expected+=(uint32_t)fresh;
    conn.buffered+=(unsigned)fresh;
    if ((flags & FIN) && seq+length==conn.expected && fresh<space) {
        conn.peer_fin=true; conn.expected++;
    }
    send_ack();
}

static bool (*wait_for_network)(void);
void zos_tcp_set_wait(bool (*wait)(void)) { wait_for_network=wait; }
bool zos_tcp_wait_once(void) {
    if (wait_for_network) return wait_for_network();
    zk_time_sleep_ms(1);
    zos_net_tick(1);
    return true;
}

static void step(void) {
    if (!zos_tcp_wait_once()) {
        /* Signal cancellation to the peer while the connection still has
         * its sequence numbers. No ACK or further wait is needed. */
        zos_tcp_close();
        return;
    }
    if (zos_ipv4_local()!=conn.local) conn.state=FAILED;
    if (conn.ack_pending && conn.state==OPEN) send_ack();
}

static uint64_t deadline(uint32_t ms) {
    uint64_t end=zos_net_now_ms()+(ms<MAX_TIMEOUT ? ms : MAX_TIMEOUT);
    return end<conn.expires ? end : conn.expires;
}
static unsigned backoff(unsigned current) { return current<2000 ? current*2 : 2000; }

bool zos_tcp_idle(void) { return conn.state == IDLE; }

void zos_tcp_use_io_timeouts(void) {
    if (conn.state==OPEN) conn.expires=UINT64_MAX;
}

void zos_tcp_close(void) {
    if (conn.state==OPEN) {
        /* Applications that abandon an unread stream send an explicit reset.
         * On a consumed, peer-closed stream finish the four-way close. */
        unsigned flags = conn.peer_fin && !conn.buffered ? FIN|ACK : RST|ACK;
        (void)send_segment(conn.next,flags,0,0);
    }
    volatile uint8_t *bytes=(volatile uint8_t *)&conn;
    for (size_t i=0;i<sizeof conn;i++) bytes[i]=0;
}

int zos_tcp_connect(uint32_t peer, uint16_t port, uint32_t timeout_ms) {
    /* A window may be suspended inside TLS. A new caller cannot displace
     * that caller's transport or enter the shared TLS stack. */
    if (conn.state!=IDLE) return 0;
    uint8_t seed[6];
    conn.local=zos_ipv4_local();
    if (!port || !peer || !conn.local || !zos_tls_entropy(seed,sizeof seed)) return 0;
    conn.remote=peer; conn.lport=(uint16_t)(49152+(be16(seed)&16383)); conn.rport=port;
    conn.una=conn.next=be32(seed+2); conn.state=SYN_SENT;
    /* Limit the complete transaction, even if the TLS peer trickles data. */
    conn.expires=zos_net_now_ms()+60000;
    uint64_t end=deadline(timeout_ms), retry=0;
    unsigned rto=500;
    while (conn.state==SYN_SENT && zos_net_now_ms()<end) {
        uint64_t now=zos_net_now_ms();
        if (now>=retry && send_segment(conn.una,SYN,0,0)) {
            conn.syn_sent=true; conn.next=conn.una+1;
            retry=now+rto; rto=backoff(rto);
        }
        step();
    }
    if (conn.state==OPEN) return 1;
    zos_tcp_close();
    return 0;
}

int zos_tcp_write(const uint8_t *data, size_t len, uint32_t timeout_ms) {
    if (conn.state!=OPEN || (!data && len) || len>0x7fffffffu) return -1;
    uint64_t end=deadline(timeout_ms);
    size_t done=0;
    while (done<len && conn.state==OPEN && zos_net_now_ms()<end) {
        size_t count=len-done;
        if (count>conn.mss) count=conn.mss;
        if (count>conn.window) count=conn.window;
        if (!count) {
            /* A zero-window probe prompts the peer to repeat a lost update. */
            uint32_t seq=conn.next-1;
            (void)send_segment(seq,ACK,0,0);
            uint64_t again=zos_net_now_ms()+250;
            while (!conn.window && conn.state==OPEN && zos_net_now_ms()<end && zos_net_now_ms()<again)
                step();
            continue;
        }
        uint32_t first=conn.next, target=first+(uint32_t)count;
        uint64_t retry=0;
        unsigned rto=500;
        while (conn.una!=target && conn.state==OPEN && zos_net_now_ms()<end) {
            uint64_t now=zos_net_now_ms();
            size_t skip=(uint32_t)(conn.una-first);
            if (now>=retry && send_segment(conn.una,PSH|ACK,data+done+skip,count-skip)) {
                conn.next=target;
                retry=now+rto; rto=backoff(rto);
            }
            step();
        }
        if (conn.una!=target) break;
        done+=count;
    }
    if (done==len && conn.state==OPEN) return (int)done;
    zos_tcp_close();
    return -1;
}

int zos_tcp_read(uint8_t *out, size_t capacity, uint32_t timeout_ms) {
    if (conn.state!=OPEN || (!out && capacity)) return -1;
    if (zos_net_now_ms()>=conn.expires) { zos_tcp_close(); return -1; }
    if (!capacity) return 0;
    uint64_t end=deadline(timeout_ms);
    while (!conn.buffered && !conn.peer_fin && conn.state==OPEN && zos_net_now_ms()<end) step();
    if (conn.state!=OPEN || (!conn.buffered && !conn.peer_fin)) {
        zos_tcp_close();
        return -1;
    }
    size_t take=conn.buffered;
    if (take>capacity) take=capacity;
    for (size_t i=0; i<take; ++i) {
        out[i]=conn.rx[conn.head];
        conn.rx[conn.head]=0;
        conn.head=(conn.head+1)%RECV_CAP;
    }
    conn.buffered-=(unsigned)take;
    if (take) send_ack();
    return (int)take;
}
