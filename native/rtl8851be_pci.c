/* SPDX-License-Identifier: BSD-3-Clause
 * Based on Realtek rtw89 pci.c, pci.h, rtw8851be.c and txrx.h in Linux v6.15.
 * Copyright (c) 2019-2020, 2022-2023 Realtek Corporation.
 * The binary distribution includes native/licenses/rtw88.txt.
 */
#include "rtl8851be_pci.h"

#define BIT(n) (UINT32_C(1) << (n))
enum {
    INIT = 0x1000, INIT2 = 0x1004, STOP = 0x1010, CLR_TX = 0x1014,
    CLR_RX = 0x1018, BUSY = 0x101c, FW_INDEX = 0x1080,
    RX_EN = BIT(13), TX_EN = BIT(11), RESET_BDRAM = BIT(3),
    STOP_OTHER = 0x30f00, STOP_FW = BIT(18), STOP_WP = BIT(19), STOP_IO = BIT(20),
    BUSY_MASK = 0x7f0f03, CLEAR_INDEX = 0x70f,
    TX_COUNT = 16, RX_COUNT = 8, MULTITAG = 8, RX_BYTES = 11498,
    COMMAND_SIZE = 2048, BODY_SIZE = 24, RX_STRIDE = 11520,
    COMMAND_BASE = 4096, RX_BASE = COMMAND_BASE + TX_COUNT * COMMAND_SIZE,
    STATION_BASE = RX_BASE + 2 * RX_COUNT * RX_STRIDE, TX_STRIDE = 2560,
    PENDING_BASE = STATION_BASE + 8 * TX_STRIDE, PENDING_SIZE = 12288
};
_Static_assert(RX_STRIDE >= RX_BYTES && !(RX_STRIDE % 64), "RX buffer alignment");
_Static_assert(PENDING_BASE + PENDING_SIZE == RTL8851BE_DMA_BYTES, "DMA layout");

struct channel {
    uint16_t idx, num, base, bdram;
    uint32_t partition;
};
/* Seven TX channels physically present on the single-MAC RTL8851BE, followed
 * by RXQ and RPQ. Each has its own 256-byte-aligned BD table in page zero. */
static const struct channel channels[] = {
    {0x1058,0x1024,0x1110,0x1200,0x020500},
    {0x105c,0x1026,0x1118,0x1204,0x020505},
    {0x1060,0x1028,0x1120,0x1208,0x02050a},
    {0x1064,0x102a,0x1128,0x120c,0x02050f},
    {0x1078,0x1034,0x1150,0x1220,0x010414},
    {0x107c,0x1036,0x1158,0x1224,0x010418},
    {FW_INDEX,0x1038,0x1160,0x1228,0x01041c},
    {0x1050,0x1020,0x1100,0,0},
    {0x1054,0x1022,0x1108,0,0}
};
enum { FW_RING = 6, RX_RING = 7, REPORT_RING = 8 };
struct bd { uint16_t length, flags; uint32_t addr; };
_Static_assert(sizeof(struct bd) == 8, "AX truncated descriptor");

static bool modify(const struct rtl8851be_io *io, unsigned reg, uint32_t clear, uint32_t set) {
    uint32_t old = io->r32(io->base,reg);
    if (!rtl8851be_valid_reg(old)) return false;
    io->w32(io->base,reg,(old & ~clear) | set);
    return true;
}
static bool matches(const struct rtl8851be_io *io, unsigned reg, uint32_t mask, uint32_t expected) {
    uint32_t v = io->r32(io->base,reg);
    return rtl8851be_valid_reg(v) && (v & mask) == expected;
}
static bool wait_for(const struct rtl8851be_io *io, unsigned reg, uint32_t mask, unsigned us) {
    for (unsigned i=0; i<=us; i+=10) {
        uint32_t v = io->r32(io->base,reg);
        if (!rtl8851be_valid_reg(v)) return false;
        if (!(v & mask)) return true;
        io->delay_us(10);
    }
    return false;
}
bool rtl8851be_pci_quiesce(const struct rtl8851be_io *io) {
    uint32_t halted = STOP_OTHER | STOP_FW | STOP_WP | STOP_IO;
    if (!io || !modify(io,STOP,0,halted) || !modify(io,INIT,RX_EN | TX_EN,0)) return false;
    return matches(io,STOP,halted,halted) && matches(io,INIT,RX_EN | TX_EN,0) &&
           wait_for(io,BUSY,BUSY_MASK,20000);
}
static bool set_mdio(const struct rtl8851be_io *io, unsigned address, unsigned page,
                     uint16_t mask, uint16_t value) {
    const unsigned ctrl = 0x10a0;
    io->w8(io->base,ctrl,address & 31);
    uint16_t mode = (io->r16(io->base,ctrl) & ~0x3300u) | (page << 12);
    io->w16(io->base,ctrl,mode);
    io->w16(io->base,ctrl,mode | BIT(9));
    if (!wait_for(io,ctrl,BIT(9),2000)) return false;
    uint16_t data = io->r16(io->base,0x10a6);
    if ((data & mask) == value) return true;
    io->w16(io->base,0x10a4,(data & ~mask) | value);
    io->w16(io->base,ctrl,mode | BIT(8));
    return wait_for(io,ctrl,BIT(8),2000);
}
static bool config_byte(const struct rtl8851be_io *io, unsigned address, uint8_t *value, bool write) {
    unsigned lane=address & 3, aligned=address & 0xffc;
    if (write) {
        io->w8(io->base,0x1094+lane,*value);
        aligned |= BIT(12+lane);
    }
    io->w16(io->base,0x1090,aligned);
    io->w8(io->base,0x1092,write ? 1 : 2);
    if (!wait_for(io,0x1090,0xff0000,2000)) return false;
    if (!write) *value=io->r8(io->base,0x1098+lane);
    return true;
}
static bool refclk(const struct rtl8851be_io *io) {
    /* Disable AutoK on the active link rate, temporarily dropping L1BD as
     * required by the RTL8851BE PCIe PHY. DBI reaches extended config. */
    uint8_t rate, original;
    if (!config_byte(io,0x82,&rate,false) || !config_byte(io,0x719,&original,false)) return false;
    rate &= 3;
    if ((rate!=1 && rate!=2) || original==0xff) return false;
    uint8_t awake=original & ~8u;
    if (awake!=original && !config_byte(io,0x719,&awake,true)) {
        config_byte(io,0x719,&original,true);
        return false;
    }
    bool ok=set_mdio(io,0x30,rate==1 ? 1 : 3,BIT(13),0);
    if (awake!=original && !config_byte(io,0x719,&original,true)) return false;
    return ok;
}
static bool mode(const struct rtl8851be_io *io) {
    /* B-series power and PCIe PHY preparation. Bus mastering remains off. */
    if (!modify(io,0x1008,BIT(5),0) || !modify(io,0x04,BIT(14),0) ||
        !modify(io,0x70,BIT(14),BIT(15)) || !set_mdio(io,0x1b,0,0xf000,0x1000) ||
        !set_mdio(io,0x1d,0,0xc,0xc) || !refclk(io) || !modify(io,0x74,0,BIT(5))) return false;
    /* Preserve PCI RX/TX settings across engine resets (bits 23 and 22).
     * The RTL8851B truncation mode bits 4/5 retain the silicon defaults. */
    uint32_t cfg = BIT(23) | BIT(22) | BIT(12) | (3u << 14) | (7u << 8);
    return modify(io,INIT,BIT(18) | (7u << 14) | (7u << 8),cfg) &&
           modify(io,INIT2,(15u << 24) | (15u << 16), BIT(24) | BIT(16)) &&
           modify(io,0x13f0,BIT(4) | (7u << 16),7u << 16) &&
           modify(io,0x11d8,0xf0,0x83) && modify(io,0x11c0,0,3) &&
           modify(io,0x8810,0,1) && modify(io,0x9a00,BIT(1),0);
}
static bool install_rings(struct rtl8851be_pci *p) {
    const struct rtl8851be_io *io=p->io;
    for (unsigned ring=0; ring<sizeof channels/sizeof channels[0]; ++ring) {
        const struct channel *c=&channels[ring];
        unsigned count = ring < RX_RING ? TX_COUNT : RX_COUNT;
        uint32_t address=p->physical + ring * 256;
        struct bd *entries=(struct bd *)(p->memory + ring * 256);
        if (ring >= RX_RING) {
            for (unsigned j=0; j<count; ++j) {
                unsigned slot = (ring-RX_RING)*RX_COUNT + j;
                entries[j]=(struct bd){RX_BYTES,0,p->physical + RX_BASE + slot * RX_STRIDE};
            }
        }
        io->w16(io->base,c->num,(uint16_t)count);
        if (c->bdram) io->w32(io->base,c->bdram,c->partition);
        io->w32(io->base,c->base,address);
        io->w32(io->base,c->base+4,0);
        if ((io->r16(io->base,c->num) & 0xfff) != count ||
            !matches(io,c->base,UINT32_MAX,address) || !matches(io,c->base+4,UINT32_MAX,0) ||
            (c->bdram && !matches(io,c->bdram,0xffffff,c->partition))) return false;
    }
    return true;
}
bool rtl8851be_pci_prepare(struct rtl8851be_pci *p, const struct rtl8851be_io *io,
                            uint64_t physical, void *memory, size_t length) {
    if (!p) return false;
    p->prepare_step=1;
    if (p->running) return false;
    p->prepared=false;
    if (!io || !memory || !physical || length < RTL8851BE_DMA_BYTES ||
        ((physical | (uintptr_t)memory) & 4095) || physical > UINT32_MAX - (RTL8851BE_DMA_BYTES - 1)) return false;
    p->prepare_step=2;
    if (!rtl8851be_pci_quiesce(io)) return false;
    *p=(struct rtl8851be_pci){.io=io,.memory=memory,.physical=(uint32_t)physical};
    /* Previous contents are never interpreted as descriptors. RX buffers are
     * device-written, and command payloads are replaced before publication. */
    for (unsigned n=0; n<4096; ++n) p->memory[n]=0;
    p->prepare_step=3;
    if (!mode(io)) return false;
    p->prepare_step=4;
    if (!modify(io,CLR_TX,0,CLEAR_INDEX) || !modify(io,CLR_RX,0,3)) return false;
    p->prepare_step=5;
    if (!install_rings(p)) return false;
    p->prepare_step=6;
    if (!modify(io,INIT,0,RESET_BDRAM) || !wait_for(io,INIT,RESET_BDRAM,2000)) return false;
    p->prepare_step=7;
    for (unsigned n=0;n<sizeof channels/sizeof channels[0];++n)
        if (!matches(io,channels[n].idx,0x0fff0fffu,0)) return false;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    p->prepared=true;
    p->prepare_step=0;
    return true;
}
bool rtl8851be_pci_start(struct rtl8851be_pci *p) {
    if (!p || !p->prepared || p->running) return false;
    const struct rtl8851be_io *io=p->io;
    uint32_t stopped=STOP_OTHER | STOP_WP;
    if (!modify(io,STOP,STOP_FW | STOP_IO,stopped) ||
        !modify(io,INIT,0,RX_EN | TX_EN) ||
        !matches(io,STOP,stopped | STOP_FW | STOP_IO,stopped) ||
        !matches(io,INIT,RX_EN | TX_EN,RX_EN | TX_EN)) {
        p->prepared=false;
        rtl8851be_pci_quiesce(io);
        return false;
    }
    p->running=true;
    return true;
}
static bool room_for_command(struct rtl8851be_pci *p) {
    for (unsigned i=0;i<10000;++i) {
        uint32_t index=p->io->r32(p->io->base,FW_INDEX);
        if (!rtl8851be_valid_reg(index)) return false;
        unsigned hw=(index >> 16) & 0xfff, origin=(unsigned)(p->consumed % TX_COUNT);
        if (hw>=TX_COUNT || (index & 0xfff) != p->submitted % TX_COUNT) return false;
        unsigned delta=(hw + TX_COUNT - origin) % TX_COUNT;
        if (delta > p->submitted - p->consumed) return false;
        p->consumed += delta;
        /* Even a fetched descriptor can have an outstanding PCIe payload
         * read. Linux retains the eight most recently consumed buffers. */
        if (p->submitted < TX_COUNT-1 ||
            p->submitted-p->consumed < TX_COUNT-MULTITAG) return true;
        p->io->delay_us(10);
    }
    return false;
}
bool rtl8851be_pci_send(struct rtl8851be_pci *p, const void *payload, size_t length, bool section) {
    if (!p || !p->running || !payload || !length || length > 2020 || !room_for_command(p)) return false;
    unsigned slot=(unsigned)(p->submitted % TX_COUNT);
    unsigned offset=COMMAND_BASE + slot * COMMAND_SIZE;
    uint32_t *body=(uint32_t *)(p->memory + offset);
    for (unsigned i=0;i<BODY_SIZE/4;++i) body[i]=0;
    body[0]=(12u << 16) | (section ? BIT(20) : 0);
    body[2]=(uint32_t)length;
    const uint8_t *data=payload;
    uint8_t *packet=(uint8_t *)(body+BODY_SIZE/4);
    for (size_t i=0;i<length;++i) packet[i]=data[i];
    struct bd *entries=(struct bd *)(p->memory + FW_RING * 256);
    entries[slot]=(struct bd){(uint16_t)(length+BODY_SIZE),BIT(14),p->physical+offset};
    __atomic_thread_fence(__ATOMIC_RELEASE);
    ++p->submitted;
    p->io->w16(p->io->base,FW_INDEX,p->submitted % TX_COUNT);
    return true;
}
bool rtl8851be_pci_stop(struct rtl8851be_pci *p) {
    if (!p || !p->io) return false;
    bool idle=rtl8851be_pci_quiesce(p->io);
    p->running=false;
    p->operational=false;
    p->prepared=false;
    return idle;
}
bool rtl8851be_pci_operational(struct rtl8851be_pci *p) {
    if (!p || !p->running) return false;
    const struct rtl8851be_io *io=p->io;
    if (!modify(io,0x8410,0x3700,0x2743) || !modify(io,0x8414,0xfff0fff,0x280028) ||
        !rtl8851be_valid_reg(io->r32(io->base,0x8418)) ||
        !rtl8851be_valid_reg(io->r32(io->base,0x841c))) return false;
    io->w32(io->base,0x8418,0x90039003);
    io->w32(io->base,0x841c,0x880b880b);
    /* The SCC packet engine has been reinitialized since firmware download.
     * Reapply and read back the station WD's 8-byte address-info format. */
    if (!modify(io,0x8810,0,1) || !matches(io,0x8810,1,1) ||
        !modify(io,0x9a00,BIT(1),0) || !matches(io,0x9a00,BIT(1),0)) return false;
    /* MAC uses the AX appended-FCS mode. Drop these four bytes before
     * delivery to ZombieOS's existing 802.11 station. */
    if (!modify(io,0x9c00,0,1) || !matches(io,0x9c00,1,1) ||
        !modify(io,STOP,STOP_OTHER | STOP_WP | STOP_FW | STOP_IO,0) ||
        !matches(io,STOP,STOP_OTHER | STOP_WP | STOP_FW | STOP_IO,0)) return false;
    p->operational=true;
    return true;
}
struct rx_packet { const uint8_t *data; unsigned size, type; };
static bool decode(const uint32_t *packet, struct rx_packet *out) {
    uint32_t status=packet[0], written=status & 0x3fff;
    if ((status & 0xc000) != 0xc000 || written<20 || written>RX_BYTES) return false;
    uint32_t desc=packet[1], size=desc & 0x3fff;
    unsigned type=(desc >> 24) & 15;
    if (!type && (packet[4] & (BIT(9) | BIT(10)))) return false;
    unsigned offset=4 + ((desc & BIT(31)) ? 32 : 16) +
                    2 * ((desc >> 14) & 3) + 8 * ((desc >> 28) & 7);
    if (offset>written || size>written-offset) return false;
    *out=(struct rx_packet){(const uint8_t *)packet+offset,size,type};
    return true;
}
static void release_pages(struct rtl8851be_pci *p,const struct rx_packet *report) {
    if (report->type!=7 || report->size % 4) return;
    for (unsigned i=0;i<report->size;i+=4) {
        const uint8_t *r=report->data+i;
        unsigned token=r[2] | (r[3] & 0x7fu) << 8;
        unsigned qsel=r[1] & 31;
        struct rtl8851be_tx_page *page=&p->pages[token % 8];
        if (page->used && token==page->token && qsel==(page->queue ? 0x12u : 0u))
            page->released=true;
    }
}
static int rx_producer(struct rtl8851be_pci *p, unsigned q) {
    const struct channel *c = &channels[RX_RING + q];
    uint32_t index = p->io->r32(p->io->base, c->idx);
    unsigned ready = (index >> 16) & 0xfff;
    if (!rtl8851be_valid_reg(index) || ready >= RX_COUNT || (index & 0xfff) != p->rx_head[q])
        return -1;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return (int)ready;
}
static uint32_t *rx_buffer(struct rtl8851be_pci *p, unsigned q, unsigned slot) {
    return (uint32_t *)(p->memory + RX_BASE + (q * RX_COUNT + slot) * RX_STRIDE);
}
static void rx_return(struct rtl8851be_pci *p, unsigned q) {
    *rx_buffer(p,q,p->rx_head[q]) = 0;
    p->rx_head[q] = (p->rx_head[q] + 1) % RX_COUNT;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    p->io->w16(p->io->base, channels[RX_RING+q].idx, p->rx_head[q]);
}
static int collect(struct rtl8851be_pci *p, unsigned q, void *out, size_t capacity) {
    int ready = rx_producer(p,q);
    if (ready < 0) return -1;
    while (p->rx_head[q] != (unsigned)ready) {
        struct rx_packet parsed;
        unsigned size = 0;
        if (decode(rx_buffer(p,q,p->rx_head[q]), &parsed)) {
            if (q) release_pages(p,&parsed);
            else if (parsed.type == 0 && parsed.size >= 14 && parsed.size-4 <= capacity) {
                size = parsed.size-4;
                uint8_t *dst = out;
                for (unsigned i=0; i<size; ++i) dst[i] = parsed.data[i];
            }
        }
        rx_return(p,q);
        if (size) return (int)size;
    }
    return 0;
}
static uint32_t little32(const uint8_t *b) {
    return (uint32_t)b[0] | (uint32_t)b[1]<<8 | (uint32_t)b[2]<<16 | (uint32_t)b[3]<<24;
}
/* A CPU-only byte FIFO uses the former inter-buffer alignment slack. It can
 * hold every normal beacon on a full RX ring before a command needs its first
 * DACK. If the FIFO fills, the next MPDU stays in its DMA slot in FIFO order. */
static unsigned pending_copy(struct rtl8851be_pci *p, unsigned pos,
                             uint8_t *out, const uint8_t *in, unsigned size) {
    uint8_t *fifo=p->memory+PENDING_BASE;
    while (size) {
        unsigned part=PENDING_SIZE-pos;
        if (part>size) part=size;
        if (in) {
            for (unsigned i=0; i<part; ++i) fifo[pos+i]=in[i];
            in+=part;
        } else if (out) {
            for (unsigned i=0; i<part; ++i) out[i]=fifo[pos+i];
            out+=part;
        }
        size-=part;
        pos+=part;
        if (pos==PENDING_SIZE) pos=0;
    }
    return pos;
}
static bool save_pending(struct rtl8851be_pci *p,const struct rx_packet *frame) {
    unsigned size=frame->size-4;
    if (size+2>PENDING_SIZE-(unsigned)p->pending_bytes) return false;
    uint8_t length[2]={(uint8_t)size,(uint8_t)(size>>8)};
    unsigned tail=(p->pending_head+p->pending_bytes)%PENDING_SIZE;
    tail=pending_copy(p,tail,NULL,length,2);
    pending_copy(p,tail,NULL,frame->data,size);
    p->pending_bytes+=(uint16_t)(size+2);
    return true;
}
static int get_pending(struct rtl8851be_pci *p,uint8_t *out,size_t capacity) {
    while (p->pending_bytes) {
        uint8_t length[2];
        unsigned head=pending_copy(p,p->pending_head,length,NULL,2);
        unsigned size=(unsigned)length[0] | (unsigned)length[1]<<8;
        if (size+2>p->pending_bytes) return -1;
        p->pending_head=(uint16_t)pending_copy(p,head,size<=capacity ? out : NULL,NULL,size);
        p->pending_bytes-=(uint16_t)(size+2);
        if (size<=capacity) return (int)size;
    }
    return 0;
}
static int scan_ack(struct rtl8851be_pci *p, unsigned *cursor, uint32_t key, bool match) {
    int ready = rx_producer(p,0);
    if (ready < 0) return -1;
    while (*cursor != (unsigned)ready) {
        uint32_t *buffer = rx_buffer(p,0,*cursor);
        struct rx_packet parsed;
        int ack = 0;
        bool keep = false;
        if (decode(buffer,&parsed)) {
            keep = parsed.type == 0 && parsed.size >= 14;
            if (keep && *cursor==p->rx_head[0] && save_pending(p,&parsed)) keep=false;
            if (match && parsed.type == 10 && parsed.size >= 12 &&
                (little32(parsed.data) & 0xffff) == 0x101 &&
                (little32(parsed.data+4) & 0x3fff) == parsed.size) {
                uint32_t echoed = little32(parsed.data+8);
                if ((echoed & 0xff00ffffu) == key) ack = (echoed & 0xff0000u) ? -1 : 1;
            }
        }
        if (!keep) {
            if (*cursor == p->rx_head[0]) rx_return(p,0);
            else buffer[0] = 0; /* consumed out-of-order C2H, not reusable yet */
        }
        *cursor = (*cursor+1) % RX_COUNT;
        if (ack) return ack;
    }
    return 0;
}
bool rtl8851be_pci_command(struct rtl8851be_pci *p, const void *packet, size_t length, bool done) {
    if (!p || !p->operational || !packet || length < 8 || length > 2020) return false;
    const uint8_t *header = packet;
    uint32_t flags = little32(header+4);
    if ((flags & 0x3fff) != length || !!(flags & BIT(15)) != done) return false;
    unsigned cursor = p->rx_head[0];
    if (done && scan_ack(p,&cursor,0,false) < 0) return false;
    if (!rtl8851be_pci_send(p,packet,length,false)) return false;
    if (!done) return true;
    uint32_t key = little32(header) & 0xff00ffffu;
    for (unsigned i=0; i<1000; ++i) {
        int ack = scan_ack(p,&cursor,key,true);
        if (ack) return ack > 0;
        p->io->delay_us(100);
    }
    return false;
}
int rtl8851be_pci_rx(struct rtl8851be_pci *p, void *out, size_t capacity, int *rssi) {
    if (rssi) *rssi=0; /* RSSI is in separate asynchronous PPDU reports. */
    if (!p || !p->operational || !out || !capacity) return 0;
    if (collect(p,1,NULL,0)<0) return -1;
    int pending=get_pending(p,out,capacity);
    if (pending) return pending;
    return collect(p,0,out,capacity);
}
static bool tx_fetched(struct rtl8851be_pci *p, unsigned queue) {
    const struct channel *c=&channels[queue ? 4:0];
    const struct rtl8851be_io *io=p->io;
    uint32_t index=io->r32(io->base,c->idx);
    unsigned fetched=(index >> 16) & 0xfff;
    if (!rtl8851be_valid_reg(index) || fetched>=TX_COUNT ||
        (index&0xfff)!=p->tx_write[queue]%TX_COUNT) return false;
    unsigned delta=(fetched+TX_COUNT-p->tx_read[queue]%TX_COUNT)%TX_COUNT;
    if (delta>p->tx_write[queue]-p->tx_read[queue]) return false;
    p->tx_read[queue]+=delta;
    return true;
}
bool rtl8851be_pci_drain(struct rtl8851be_pci *p) {
    if (!p || !p->operational) return false;
    for (unsigned n=0; n<1000; ++n) {
        if (collect(p,1,NULL,0)<0 || !tx_fetched(p,0) || !tx_fetched(p,1)) return false;
        bool idle=true;
        for (unsigned i=0; i<8; ++i) {
            const struct rtl8851be_tx_page *page=&p->pages[i];
            if (page->used && (!page->released || p->tx_read[page->queue]<=page->submission)) idle=false;
        }
        if (idle) return true;
        p->io->delay_us(100);
    }
    return false;
}
bool rtl8851be_pci_station_tx(struct rtl8851be_pci *p,const void *mpdu,size_t length,
                             unsigned macid,unsigned rate) {
    if (!p || !p->operational || !mpdu || length<24 || length>2352 ||
        macid>=128 || rate>11) return false;
    const uint8_t *frame=mpdu;
    unsigned kind=frame[0] & 0x0c;
    if ((frame[0] & 3) || (kind!=0 && kind!=8)) return false;
    unsigned header_length=0;
    if (kind==8) {
        unsigned qos=(frame[0]&0x80)!=0;
        header_length=24 + ((frame[1]&3)==3 ? 6 : 0) + 2*qos;
        if (qos && (frame[1]&0x80)) header_length+=4;
        if (length<header_length) return false;
    }
    unsigned queue=kind==0, qsel=queue ? 0x12 : 0, dma=queue ? 8 : 0;
    if (collect(p,1,NULL,0)<0) return false;
    const struct channel *c=&channels[queue ? 4:0];
    const struct rtl8851be_io *io=p->io;
    if (!tx_fetched(p,0) || !tx_fetched(p,1)) return false;
    if (p->tx_write[queue]-p->tx_read[queue]>=TX_COUNT-1) return false;
    unsigned token=p->next_token;
    for (unsigned i=0;;++i, token=(token+1)&0x1ff) {
        if (i==8) return false;
        const struct rtl8851be_tx_page *page=&p->pages[token%8];
        if (!page->used || (page->released && p->tx_read[page->queue]>page->submission)) break;
    }
    unsigned offset=STATION_BASE+(token%8)*TX_STRIDE;
    uint32_t *wd=(uint32_t *)(p->memory+offset);
    for (unsigned i=0;i<16;++i) wd[i]=0;
    wd[0]=BIT(22) | dma<<16 | (header_length/2)<<11 | BIT(7);
    wd[2]=macid<<24 | qsel<<17 | (uint32_t)length;
    wd[3]=(unsigned)(frame[22] | frame[23]<<8) >> 4;
    wd[6]=BIT(30) | rate<<16 | BIT(10); /* 20-MHz legacy fixed rate */
    wd[10]=BIT(31) | ((frame[4] & 1) ? 0 : BIT(27));
    wd[12]=BIT(15) | token; /* one WP release cookie */
    wd[14]=(UINT32_C(0x8001)<<16) | (uint32_t)length;
    wd[15]=p->physical+offset+128;
    for (size_t i=0;i<length;++i) p->memory[offset+128+i]=frame[i];
    unsigned ring=queue ? 4 : 0;
    struct bd *entries=(struct bd *)(p->memory + ring*256);
    entries[p->tx_write[queue]%TX_COUNT]=(struct bd){64,BIT(14),p->physical+offset};
    p->pages[token%8]=(struct rtl8851be_tx_page){p->tx_write[queue],token,queue,true,false};
    p->next_token=(token+1)&0x1ff;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    ++p->tx_write[queue];
    io->w16(io->base,c->idx,p->tx_write[queue]%TX_COUNT);
    return true;
}
