/* SPDX-License-Identifier: BSD-3-Clause
 * RTL8821CE MAC and PCIe FIFO programming adapted from Realtek rtw88
 * mac.c, mac80211.c, rtw8821c.c and coex.c.
 * Copyright (c) 2018-2019 Realtek Corporation. See licenses/rtw88.txt.
 */
#include "rtl8821ce_mac.h"

enum {
    CR = 0x100, PQ_MAP = 0x10c, TRXFF_BOUNDARY = 0x114, RXFF_BOUNDARY = 0x11c,
    FIFO_CTRL = 0x204, AUTO_LLT = 0x208, DMA_OFFSET = 0x20c, RQPN_CTRL = 0x22c,
    HIGH_QUEUE = 0x230, LOW_QUEUE = 0x234, NORMAL_QUEUE = 0x238,
    EXTRA_QUEUE = 0x23c, PUBLIC_QUEUE = 0x240,
    H2C_HEAD = 0x244, H2C_TAIL = 0x248, H2C_READ = 0x24c, H2C_INFO = 0x254,
    H2C_RP = 0x10d0, H2C_WP = 0x10d4, H2CQ_CSR = 0x1330,
    TXQ_CTRL = 0x420, BCN_BOUNDARY = 0x424, BCN1_BOUNDARY = 0x456,
    BCN_CTRL = 0x550, RX_CONFIG = 0x608, RX_DRV_INFO = 0x60f,
    MAC_ADDRESS = 0x610, BSSID = 0x618, MULTICAST = 0x620, AID = 0x6a8,
    WMAC_OPTION = 0x7d0
};

enum {
    PAGE_BYTES = 128, TX_PAGES = 65536 / PAGE_BYTES, FW_PAGES = 4, H2C_PAGES = 8,
    H2C_PAGE = TX_PAGES - FW_PAGES - H2C_PAGES,
    /* The driver also reserves eight pages for its own packets, eight for
     * channel/static info, and 24 for H2C command payloads. */
    TX_BOUNDARY = H2C_PAGE - 8 - 8 - 24,
    HIGH_PAGES = 16, NORMAL_PAGES = 16, LOW_PAGES = 16, EXTRA_PAGES = 14,
    PUBLIC_PAGES = TX_BOUNDARY - HIGH_PAGES - NORMAL_PAGES - LOW_PAGES - EXTRA_PAGES - 1
};

static void write8(const struct rtl8821ce_io *io, unsigned reg, uint8_t val) {
    io->write8(io->base,reg,val);
}
static void write16(const struct rtl8821ce_io *io, unsigned reg, uint16_t val) {
    if (io->write16 && !(reg & 1)) {
        io->write16(io->base,reg,val);
    } else {
        write8(io,reg,(uint8_t)val);
        write8(io,reg+1,(uint8_t)(val >> 8));
    }
}
static void write32(const struct rtl8821ce_io *io, unsigned reg, uint32_t val) {
    io->write32(io->base,reg,val);
}
static void mask8(const struct rtl8821ce_io *io, unsigned reg, uint8_t mask, uint8_t val) {
    write8(io,reg,(io->read8(io->base,reg) & ~mask) | (val & mask));
}
static void mask32(const struct rtl8821ce_io *io, unsigned reg, uint32_t mask, uint32_t val) {
    write32(io,reg,(io->read32(io->base,reg) & ~mask) | (val & mask));
}

#define STATION_RCR UINT32_C(0xf410400e)

static bool configure_fifo(const struct rtl8821ce_io *io, unsigned queues) {
    /* The chip's PCIe layout equals its four-pipe USB layout. A two-pipe
     * board maps BE to normal and BK to high. Three pipes add the low queue. */
    unsigned be = queues == 2 ? 2 : 1, bk = queues == 2 ? 3 : 1;
    unsigned mg = queues == 4 ? 0 : 3;
    unsigned low = queues == 2 ? 0 : LOW_PAGES;
    unsigned extra = queues == 4 ? EXTRA_PAGES : 0;
    write16(io,PQ_MAP,(2 << 4) | (2 << 6) | (be << 8) | (bk << 10) | (mg << 12) | (3 << 14));
    write8(io,CR,0);
    write8(io,CR,0xff);
    write32(io,H2CQ_CSR,UINT32_C(1) << 31);

    write16(io,HIGH_QUEUE,HIGH_PAGES);
    write16(io,LOW_QUEUE,low);
    write16(io,NORMAL_QUEUE,NORMAL_PAGES);
    write16(io,EXTRA_QUEUE,extra);
    write16(io,PUBLIC_QUEUE,TX_BOUNDARY - HIGH_PAGES - NORMAL_PAGES - low - extra - 1);
    mask32(io,RQPN_CTRL,UINT32_C(1) << 31,UINT32_C(1) << 31);
    write16(io,FIFO_CTRL,TX_BOUNDARY);
    mask8(io,TXQ_CTRL+2,0x10,0x10);
    write16(io,BCN_BOUNDARY,TX_BOUNDARY);
    write16(io,FIFO_CTRL+2,TX_BOUNDARY);
    write16(io,BCN1_BOUNDARY,TX_BOUNDARY);
    write32(io,RXFF_BOUNDARY,16384-256-1);
    mask8(io,AUTO_LLT,1,1);
    for (unsigned i = 0; i < 100; ++i) {
        if (!(io->read8(io->base,AUTO_LLT) & 1)) {
            write8(io,CR+3,0);
            return true;
        }
        io->wait_ms(1);
    }
    return false;
}

static bool configure_h2c_queue(const struct rtl8821ce_io *io) {
    const uint32_t address_bits = 0x3ffff;
    mask32(io,H2C_HEAD,address_bits,H2C_PAGE*PAGE_BYTES);
    mask32(io,H2C_READ,address_bits,H2C_PAGE*PAGE_BYTES);
    mask32(io,H2C_TAIL,address_bits,(H2C_PAGE+H2C_PAGES)*PAGE_BYTES);
    mask8(io,H2C_INFO,3,1);
    mask8(io,H2C_INFO,4,4);
    mask8(io,DMA_OFFSET+1,0x80,0x80);
    uint32_t wp = io->read32(io->base,H2C_WP);
    uint32_t rp = io->read32(io->base,H2C_RP);
    return wp != UINT32_MAX && rp != UINT32_MAX && !((wp ^ rp) & address_bits);
}

static void station_filter(const struct rtl8821ce_io *io) {
    write32(io,0x6a0,0x0fffffff);     /* management/control subtype maps */
    write16(io,0x6a4,0xffff);         /* data subtypes */
    write32(io,RX_CONFIG,STATION_RCR);
}

static void configure_protocol(const struct rtl8821ce_io *io) {
    /* Transmit aggregation, RTS limits, EDCA access and ACK timings. */
    write8(io,0x455,0x70);             /* AMPDU maximum time */
    mask8(io,0x45e,4,4);              /* enable EOF */
    write16(io,0x4e5,0x9e4);          /* enable pre-count, threshold 0x1e4 */
    write32(io,0x4c8,0x202008ff);     /* RTS lengths, time and aggregation */
    write16(io,0x4ce,0x0801);          /* block ACK retry and rate limit */
    write8(io,0x1448,6);
    write8(io,0x144a,6);
    write8(io,0x144c,6);
    write8(io,0x144e,6);
    mask8(io,0x480,0x20,0x20);        /* initial RTS rate */
    mask8(io,0x5b4,0x70,0);           /* timer 0 source */
    write16(io,0x522,0);              /* release TX queue pause */
    write8(io,0x51b,9);
    write8(io,0x512,0x19);
    write32(io,0x514,0x10100e0a);     /* OFDM and CCK SIFS */
    write16(io,0x502,0x186);          /* voice TXOP */
    write16(io,0x506,0x3bc);          /* video TXOP */
    write32(io,0x544,0x001b0005);     /* NAV */
    write16(io,0x55e,0x3030);         /* TSF offsets */
    mask8(io,BCN_CTRL,8,8);
    write32(io,0x540,0x6404);         /* TBTT prohibit and hold times */
    write8(io,0x558,4);
    write8(io,0x559,2);
    mask8(io,0x521,0x10,0);

    write8(io,0x60c,24);              /* max RX packet in 512-byte units */
    write8(io,0x606,0x30);
    write8(io,0x605,0x30);
    write8(io,0x639,0x40);
    mask8(io,0x66c,2,2);
    mask8(io,0x718,0x40,0x40);
    write32(io,WMAC_OPTION+8,0xb0810041);
    write8(io,WMAC_OPTION+4,0x98);

    /* Prepend 32 bytes of PHY status when reported in the RX descriptor.
     * Append FCS. Accept error-free station, multicast and broadcast frames. */
    write8(io,RX_DRV_INFO,4);
    mask8(io,TRXFF_BOUNDARY+1,0x0f,0x0f);
    mask32(io,WMAC_OPTION+4,0x300,0);
    station_filter(io);
    write32(io,MULTICAST,UINT32_MAX);
    write32(io,MULTICAST+4,UINT32_MAX);
}

void rtl8821ce_mac_link(const struct rtl8821ce_io *io, const uint8_t bssid[6], unsigned aid) {
    /* Clear the BSSID match before changing the address, then enable it once
     * both port registers are programmed. Keep TSF updates off during scans. */
    mask8(io,RX_CONFIG,0xc0,0);
    for (unsigned i = 0; i < 6; ++i) write8(io,BSSID+i,bssid ? bssid[i] : 0);
    mask32(io,AID,0x7ff,bssid ? aid : 0);
    mask8(io,CR+2,3,bssid ? 2 : 0);
    mask8(io,BCN_CTRL,0x10,bssid ? 0 : 0x10);
    if (bssid) mask8(io,RX_CONFIG,0xc0,0xc0);
}

static bool init_mac(const struct rtl8821ce_io *io, const uint8_t mac[6], unsigned queues) {
    if (io->read32(io->base,CR) == UINT32_MAX || !configure_fifo(io,queues) || !configure_h2c_queue(io))
        return false;
    configure_protocol(io);
    for (unsigned i = 0; i < 6; ++i) write8(io,MAC_ADDRESS+i,mac[i]);
    rtl8821ce_mac_link(io,0,0);
    return io->read8(io->base,CR) == 0xff && io->read32(io->base,RX_CONFIG) == STATION_RCR;
}

bool rtl8821ce_mac_init(const struct rtl8821ce_io *io, const uint8_t mac[6]) {
    return init_mac(io,mac,4);
}
bool rtl8821cu_mac_init(const struct rtl8821ce_io *io, const uint8_t mac[6], unsigned out_pipes) {
    return out_pipes >= 2 && out_pipes <= 4 && init_mac(io,mac,out_pipes);
}

static bool grant_bus_ready(const struct rtl8821ce_io *io) {
    for (unsigned i = 0; i < 20; ++i) {
        uint32_t state = io->read32(io->base,0x1700);
        if (state == UINT32_MAX) return false;
        if (state & (UINT32_C(1) << 29)) return true;
        io->wait_ms(1);
    }
    return false;
}

static bool configure_grants(const struct rtl8821ce_io *io, bool bluetooth) {
    /* LTE-coexistence register 0x38. Clear software overrides for both
     * radios on a combo card so each can obtain airtime from hardware PTA. */
    if (!grant_bus_ready(io)) return false;
    write32(io,0x1700,0x800f0038);
    if (!grant_bus_ready(io)) return false;
    uint32_t grants = io->read32(io->base,0x1708) & ~UINT32_C(0xff00);
    if (!bluetooth) grants |= 0x7700;  /* WLAN high and BT low, RF and BB */
    write32(io,0x1704,grants);
    write32(io,0x1700,0xc00f0038);
    return grant_bus_ready(io);
}

bool rtl8821ce_mac_coexist_2g(const struct rtl8821ce_io *io, const uint8_t board[512]) {
    bool bluetooth = (board[0xc1] & 0xe0) == 0x20;
    unsigned rfe = board[0xca] & 31;
    if (!configure_grants(io,bluetooth)) return false;

    mask8(io,0x73,4,4);                   /* WLAN owns the path selector */
    mask8(io,0x790,0x3f,5);               /* BT report sample rate */
    write8(io,0x778,1);                   /* enable BT traffic counters */
    mask32(io,0x40,0x220,0x220);          /* BT's three-wire PTA pins */
    mask8(io,0x4c6,0x30,0x10);            /* WLAN TX and RX activity to PTA */
    mask8(io,0x763,0x10,0x10);            /* BT grant polarity */
    mask8(io,0x6cc,0x18,0x18);            /* prioritize ACK and beacon */
    mask8(io,0x6cf,8,8);

    bool shared = (board[0xc3] & 1) != 0;
    uint32_t table = shared ? 0x55555555 : UINT32_MAX;
    write32(io,0x6c0,table);
    write32(io,0x6c4,table);
    write32(io,0x6c8,0xf0ffffff);         /* interruption priority */
    write16(io,0xaa,0x8003);              /* WLAN powered and active */

    if ((rfe & 7) != 5 && (rfe & 7) != 6) {
        bool inverse = (rfe & 7) == 3 || (rfe & 7) == 4;
        bool bt_path = (rfe & 7) == 2 || (rfe & 7) == 4 || (rfe & 7) == 7;
        mask32(io,0x4c,0x01800000,0x01000000);
        write8(io,0xcb4,bluetooth && !bt_path ? 0x66 : 0x77);
        unsigned position = inverse ? 1 : 2;
        if (bt_path) position = inverse || rfe == 2 ? 2 : 3;
        mask32(io,0xcb4,UINT32_C(0xf) << 28,position << 28);
        mask8(io,0x67,0x30,0x30);
    }
    return true;
}

bool rtl8821ce_mac_fw_info(const struct rtl8821ce_io *io, const uint8_t board[512],
                           bool (*send)(const uint8_t packet[32])) {
    uint32_t chip = io->read32(io->base,0xf0);
    if (chip == UINT32_MAX) return false;
    /* The PHY initialization table overwrites the low two RCR bytes. Restore
     * the station filter now that both the MAC and BB tables are loaded. */
    station_filter(io);
    uint8_t general[32] = {1,0xff,0x0d,0,12};
    general[10] = (TX_PAGES - FW_PAGES) - TX_BOUNDARY;
    if (!send(general)) return false;
    uint8_t phy[32] = {1,0xff,0x11,0,16};
    phy[8] = board[0xca] & 31;
    phy[9] = 4;                   /* FW_RF_1T1R */
    phy[10] = (chip >> 12) & 15;
    phy[11] = 0x11;               /* RX and TX both use RF path A */
    return send(phy);
}
