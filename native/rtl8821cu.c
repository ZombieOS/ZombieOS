/* SPDX-License-Identifier: BSD-3-Clause
 * USB RTL8821C power, endpoint and queue protocols adapted from Realtek
 * rtw88/{usb,mac,fw,tx,rtw8821c}.c, Linux v6.18.
 * Copyright (c) 2018-2019 Realtek Corporation. See licenses/rtw88.txt.
 */
#include "rtl8821ce_fw.h"
#include "rtl8821ce_mac.h"
#include "rtl8821ce_phy.h"
#include "wlan_radio.h"

extern uint32_t zos_usb_rtl_io(uint32_t op, uint32_t arg, uintptr_t data, uint32_t bytes);
extern void zk_time_sleep_ms(unsigned ms);
extern const uint8_t zos_rtl_wlan_fw[], zos_rtl_wlan_fw_end[];

enum { TX_HEADER = 48, RX_HEADER = 24, MAX_MPDU = 2464 };
struct cu_radio {
    struct rtl8821ce_io io;
    uint8_t board[512], tx[TX_HEADER + 4096 + 1], rx[16384];
    unsigned rx_at, rx_bytes, pipes, speed, channel, calibrated, rate;
    uint16_t sequence;
    bool io_fault, ready;
};
static struct cu_radio *cu;

static unsigned get16(const uint8_t *p) { return p[0] | (unsigned)p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return get16(p) | (uint32_t)get16(p + 2) << 16; }
static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p,v); put16(p + 2,v >> 16); }

/* A failed control transfer latches until detach/reprobe. A partially read
 * value must never be used to continue power, RF or descriptor programming. */
static uint32_t control(struct cu_radio *r, unsigned op, unsigned reg, uint32_t v, unsigned n) {
    if (r->io_fault) return UINT32_MAX;
    bool ok = zos_usb_rtl_io(op,reg,(uintptr_t)&v,n) == n;
    if (ok && (reg < 0x100 || (reg >= 0x1000 && reg < 0x1100))) {
        /* rtw_usb_reg_sec: clock-domain workaround for ON-section accesses. */
        ok = zos_usb_rtl_io(2,0x4e0,(uintptr_t)&v,1) == 1;
    }
    if (ok) return v;
    r->io_fault = true;
    return UINT32_MAX;
}
static uint8_t read8(void *r, unsigned reg) { return (uint8_t)control(r,1,reg,0,1); }
static uint32_t read32(void *r, unsigned reg) { return control(r,1,reg,0,4); }
static void write8(void *r, unsigned reg, uint8_t v) { (void)control(r,2,reg,v,1); }
static void write16(void *r, unsigned reg, uint16_t v) { (void)control(r,2,reg,v,2); }
static void write32(void *r, unsigned reg, uint32_t v) { (void)control(r,2,reg,v,4); }
static void update(unsigned reg, uint8_t mask, uint8_t v) {
    write8(cu,reg,(read8(cu,reg) & ~mask) | (v & mask));
}
static bool poll(unsigned reg, uint8_t mask, uint8_t desired, unsigned ms) {
    for (unsigned t = 0; t <= ms; ++t) {
        uint8_t v = read8(cu,reg);
        if (cu->io_fault) return false;
        if ((v & mask) == desired) return true;
        if (t < ms) zk_time_sleep_ms(1);
    }
    return false;
}

static bool power_down(void) {
    update(0x93,8,0); write8(cu,0x1f,0); update(0x49,2,0);
    update(6,1,1); update(2,2,0); update(0x10c3,1,0);
    update(5,2,2);
    if (!poll(5,2,0,100)) return false;
    update(0x20,8,0); update(0,0x20,0x20); write8(cu,7,0x20);
    update(0x67,0x20,0); update(0x4a,1,0); update(0x81,0xc0,0);
    update(5,0x18,8); update(0x90,2,0);
    return !cu->io_fault;
}
static void pre_system(void) {
    write8(cu,0x1c,0);
    update(0x67,0x30,0x30); update(0x4f,6,0); update(0x40,4,4);
    update(2,3,0); update(0x1f,7,0); update(0xef,7,0);
}
static bool power_up(void) {
    if (read32(cu,0xf0) == UINT32_MAX) return false;
    pre_system();
    if ((read32(cu,0x80) & 0xffffu) == 0xc078)
        write8(cu,0xfe58,(read8(cu,0xfe58) ^ 0x80u) & 0x80u);
    if (read8(cu,0x100) != 0xea && !(read8(cu,0xf5) & 1)) {
        if (!power_down()) return false;
        pre_system();
    }
    update(0x4a,1,0); update(5,0x98,0);
    update(0x20,1,1); zk_time_sleep_ms(1); update(0,0x20,0);
    update(5,0x1c,0);
    if (!poll(6,2,2,100)) return false;
    update(6,1,1); update(5,0x98,0); update(0x10c3,1,1); update(5,1,1);
    if (!poll(5,1,0,100)) return false;
    update(0x20,8,8); update(0x7c,2,0); update(0xf5,1,0);
    return !cu->io_fault && read8(cu,0x100) != 0xea;
}

/* The 8821C checksum covers exactly the first 16 little-endian words.
 * Copy into one staging buffer. The host takes a synchronous copy/completion
 * before returning from a bulk OUT, including an endpoint-sized ZLP. */
static bool transmit(unsigned qsel, const uint8_t *body, unsigned size) {
    bool firmware = qsel == 16, h2c = qsel == 19;
    unsigned length = size;
    if (firmware && !((size + TX_HEADER) % 512)) ++length;
    if (!body || length > sizeof cu->tx - TX_HEADER) return false;
    uint8_t *tx = cu->tx;
    for (unsigned i = 0; i < TX_HEADER; ++i) tx[i] = 0;
    for (unsigned i = 0; i < size; ++i) tx[TX_HEADER + i] = body[i];
    if (length > size) tx[TX_HEADER + size] = 0;
    put32(tx, length | (h2c ? 0u : (TX_HEADER << 16) | (1u << 26)));
    put32(tx + 4,qsel << 8);
    unsigned pipe = 0;
    if (h2c) {
        put16(tx + TX_HEADER + 6,cu->sequence);
    } else if (!firmware) {
        if (body[4] & 1) tx[3] |= 1;
        tx[6] = cu->rate < 4 ? 8 : 7;
        put32(tx + 12,(1u << 8) | (1u << 10));
        put32(tx + 16,cu->rate | (cu->rate << 24));
        put32(tx + 36,(uint32_t)(get16(body + 22) >> 4) << 12);
        /* DMA_TXAGG_NUM is zero for standalone MPDUs. */
        pipe = qsel == 18 ? (cu->pipes == 4 ? 3 : 0) : cu->pipes == 2 ? 1 : 2;
    }
    unsigned checksum = 0;
    for (unsigned i = 0; i < 32; i += 2) checksum ^= get16(tx + i);
    put16(tx + 28,checksum);
    bool ok = zos_usb_rtl_io(3,pipe,(uintptr_t)tx,TX_HEADER + length) == TX_HEADER + length;
    if (ok && h2c) ++cu->sequence;
    return ok;
}
static bool reserved_page(void *context, const uint8_t *data, size_t size) {
    (void)context;
    if (!size || size > 4096 || cu->io_fault) return false;
    uint8_t cr = read8(cu,0x101), beacon = read8(cu,0x550);
    unsigned page = read32(cu,0x204) & 0xfff;
    write16(cu,0x204,0x8000); write8(cu,0x101,cr | 1);
    write8(cu,0x550,(beacon & ~8u) | 0x10);
    bool ok = !cu->io_fault && transmit(16,data,(unsigned)size) && poll(0x205,0x80,0x80,100);
    write16(cu,0x204,page | 0x8000); write8(cu,0x550,beacon); write8(cu,0x101,cr);
    return ok && !cu->io_fault;
}
static bool h2c(const uint8_t command[32]) { return !cu->io_fault && transmit(19,command,32); }
static bool ready(void) { return cu && cu->ready && !cu->io_fault; }
static bool mac(uint8_t out[6]) {
    if (!ready() || !out) return false;
    for (unsigned i = 0; i < 6; ++i) out[i] = cu->board[0x107 + i];
    return true;
}
static bool channel(unsigned ch) {
    if (!ready() || ch < 1 || ch > 11) return false;
    if (ch == cu->channel) return true;
    cu->channel = cu->calibrated = 0;
    cu->rx_at = cu->rx_bytes = 0;
    if (!rtl8821ce_phy_channel(&cu->io,cu->board,ch) || cu->io_fault) return false;
    cu->channel = ch;
    return true;
}
static bool link_to(const uint8_t bssid[6], unsigned aid) {
    if (!ready() || (bssid && ((bssid[0] & 1) || !aid || aid > 2007))) return false;
    rtl8821ce_mac_link(&cu->io,bssid,aid);
    return !cu->io_fault;
}
static bool rates(uint16_t basic, unsigned rate) {
    if (!ready() || rate >= 12 || (basic & ~0xfffu) || !(basic & (1u << rate))) return false;
    write16(cu,0x440,basic);
    if (cu->io_fault || (read32(cu,0x440) & 0xffffu) != basic) return false;
    cu->rate = rate;
    return true;
}
static bool tx(const uint8_t *mpdu, size_t length) {
    if (!ready() || !cu->channel || !mpdu || length < 24 || length > MAX_MPDU) return false;
    unsigned type = (mpdu[0] >> 2) & 3u;
    if (type != 0 && type != 2) return false;
    if (cu->calibrated != cu->channel) {
        if ((mpdu[0] & 0xfc) != 0xb0 || !rtl8821ce_phy_iqk(&cu->io,h2c) || cu->io_fault) return false;
        cu->calibrated = cu->channel;
    }
    return transmit(type ? 0 : 18,mpdu,(unsigned)length);
}
static int rx(uint8_t *out, size_t capacity, int *rssi) {
    if (rssi) *rssi = 0;
    if (!ready() || !out) return -1;
    if (cu->rx_at >= cu->rx_bytes) {
        cu->rx_at = 0;
        cu->rx_bytes = zos_usb_rtl_io(4,0,(uintptr_t)cu->rx,sizeof cu->rx);
        if (cu->rx_bytes > sizeof cu->rx) { cu->rx_bytes = 0; return -1; }
    }
    while (cu->rx_bytes - cu->rx_at >= RX_HEADER) {
        uint8_t *packet = cu->rx + cu->rx_at;
        unsigned left = cu->rx_bytes - cu->rx_at;
        uint32_t d0 = get32(packet);
        unsigned size = d0 & 0x3fff, info = ((d0 >> 16) & 15u) * 8u;
        unsigned offset = RX_HEADER + info + ((d0 >> 24) & 3u);
        if (!size || offset > left || size > left - offset) break;
        unsigned padded = (size + offset + 7) & ~7u;
        cu->rx_at += padded < left ? padded : left;
        if ((d0 & 0xc000u) || (get32(packet + 8) & (1u << 28)) ||
            size < 28 || size > MAX_MPDU + 4 || size - 4 > capacity) continue;
        for (unsigned i = 0; i < size - 4; ++i) out[i] = packet[offset + i];
        if (rssi && (d0 & (1u << 26)) && info >= 8 && (packet[RX_HEADER] & 15) == 1 &&
            packet[RX_HEADER + 1] < 110) *rssi = (int)packet[RX_HEADER + 1] - 110;
        return (int)size - 4;
    }
    cu->rx_at = cu->rx_bytes = 0;
    return 0;
}
static const struct wlan_radio_ops operations = {ready,channel,mac,link_to,rates,tx,rx,NULL};

static unsigned initialize(void) {
    if (!power_up()) return 3;
    if (rtl8821cu_read_board(&cu->io,cu->board) != RTL8821CE_OK || cu->io_fault) return 4;
    uint32_t id = read32(cu,0xf0);
    unsigned rfe = cu->board[0xca] & 31;
    if ((id & ((1u << 23) | (1u << 27))) ||
        (rfe != 0 && rfe != 2 && rfe != 4 && rfe != 6)) return 5;
    const struct rtl8821ce_fw_transport bus = {&cu->io,reserved_page,cu};
    unsigned error = rtl8821c_boot_firmware(zos_rtl_wlan_fw,
        (uintptr_t)zos_rtl_wlan_fw_end - (uintptr_t)zos_rtl_wlan_fw,&bus);
    if (error || cu->io_fault) return 32 + error;
    if (!rtl8821cu_mac_init(&cu->io,cu->board + 0x107,cu->pipes) || cu->io_fault) return 6;
    if (!rtl8821cu_phy_init(&cu->io,cu->board) || cu->io_fault) return 7;
    if (!rtl8821ce_phy_channel(&cu->io,cu->board,1) || cu->io_fault) return 8;
    if (!rtl8821ce_mac_fw_info(&cu->io,cu->board,h2c) ||
        !rtl8821ce_mac_coexist_2g(&cu->io,cu->board) || cu->io_fault) return 9;
    write8(cu,0x290,cu->speed == 3 ? 0x1e : 0x0e);
    update(0x20d,2,2);
    update(0x10c,4,4); update(0x283,0x80,0); write16(cu,0x280,0x0100);
    if (cu->io_fault) return 9;
    cu->channel = 1; cu->ready = true;
    if (!zos_wlan_usb_select(&operations)) { cu->ready = false; return 10; }
    return 1;
}

uint32_t zos_rtl8821cu(uint32_t op, uintptr_t workspace, uint32_t bytes, uint32_t topology) {
    if (op == 0) return sizeof(struct cu_radio);
    if (op == 2) {
        if (cu) { cu->ready = false; cu = NULL; zos_wlan_unselect(&operations); }
        return 0;
    }
    unsigned pipes = topology & 255u, speed = topology >> 8;
    if (op != 1 || cu || !workspace || workspace % _Alignof(struct cu_radio) ||
        bytes < sizeof(struct cu_radio) || pipes < 2 || pipes > 4 ||
        speed < 3 || speed > 5) return 2;
    cu = (struct cu_radio *)workspace;
    *cu = (struct cu_radio){.pipes=pipes,.speed=speed};
    cu->io = (struct rtl8821ce_io){cu,read8,read32,write8,write32,zk_time_sleep_ms,write16};
    unsigned result = initialize();
    if (result != 1) {
        if (!cu->io_fault) (void)power_down();
        cu = NULL;
    }
    return result;
}
