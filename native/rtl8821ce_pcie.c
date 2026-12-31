/* SPDX-License-Identifier: BSD-3-Clause
 * PCIe buffer descriptors, MCU boot and reserved-page protocol adapted from
 * rtw88/pci.c, mac.c, fw.c and tx.c, (c) 2018-2019 Realtek Corporation.
 * See native/licenses/rtw88.txt. All DMA storage belongs to the boot arena.
 */
#include "rtl8821ce_pcie.h"
#include "rtl8821ce_radio.h"
#include "rtl8821ce_fw.h"
#include "rtl8821ce_mac.h"
#include "rtl8821ce_phy.h"

enum {
    TX_COUNT = 8, RX_COUNT = 16, RX_BYTES = 11478, RX_STRIDE = 11520,
    TX_STRIDE = 2560, TX_HEADER = 48, RX_HEADER = 24, MAX_MPDU = 2464,
    BCN_RING = 0, RX_RING = 0x100, QUEUE_BASE = 0x200,
    H2C_BUFFER = 0x1000, BCN_BUFFER = 0x2000, RX_BUFFER = 0x4000, TX_BUFFER = 0x32000,
    PCI_CTRL = 0x300, MCU_CTRL = 0x80, CR = 0x100, LTE_CTRL = 0x1700,
    BCN_CTRL = 0x550, BCN_PAGE = 0x204, BCN_WORK = 0x383,
    RX_INDEX = 0x3b4, H2C_CSR = 0x1330
};
_Static_assert(RX_BUFFER + RX_COUNT * RX_STRIDE <= TX_BUFFER, "RX pool overlaps TX");
_Static_assert(TX_BUFFER + 2 * TX_COUNT * TX_STRIDE <= RTL8821CE_DMA_BYTES, "DMA pool too small");

struct queue { uint16_t base, count, index; };
static const struct queue txq[] = {
    {0x310, 0x380, 0x3b0}, /* management */
    {0x328, 0x388, 0x3a8}, /* best effort */
    {0x320, 0x386, 0x3a4}, {0x318, 0x384, 0x3a0},
    {0x330, 0x38a, 0x3ac}, {0x340, 0x38c, 0x3b8}, {0x1320, 0x1328, 0x132c}
};
static struct {
    struct rtl8821ce_io io;
    rtl8821ce_write16 write16;
    uint8_t *memory;
    uint32_t phys;
    uint8_t board[512];
    unsigned rx, tag, tx[2], h2c_slot, error, channel, calibrated;
    uint16_t h2c_sequence;
    uint8_t tx_rate;
    bool prepared, booted, ready;
} radio;

static uint8_t r8(unsigned reg) { return radio.io.read8(radio.io.base, reg); }
static uint32_t r32(unsigned reg) { return radio.io.read32(radio.io.base, reg); }
static void w8(unsigned reg, uint8_t v) { radio.io.write8(radio.io.base, reg, v); }
static void w16(unsigned reg, uint16_t v) { radio.write16(radio.io.base, reg, v); }
static void w32(unsigned reg, uint32_t v) { radio.io.write32(radio.io.base, reg, v); }
static void mask8(unsigned reg, uint8_t mask, uint8_t value) {
    w8(reg, (uint8_t)((r8(reg) & ~mask) | (value & mask)));
}
static bool poll32(unsigned reg, uint32_t mask, uint32_t wanted, unsigned ms) {
    for (unsigned elapsed = 0;; ++elapsed) {
        uint32_t current = r32(reg);
        if (current == UINT32_MAX) return false;
        if ((current & mask) == wanted) return true;
        if (elapsed == ms) return false;
        radio.io.wait_ms(1);
    }
}
static uint16_t le16(const uint8_t *p) {
    return (uint16_t)(p[0] | (unsigned)p[1] << 8);
}
static uint32_t le32(const uint8_t *p) {
    return le16(p) | ((uint32_t)le16(p + 2) << 16);
}
static void put16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}
static void put32(uint8_t *p, uint32_t v) {
    put16(p, v); put16(p + 2, v >> 16);
}
static unsigned queue_offset(unsigned q) { return QUEUE_BASE + q * 256; }
static void rx_desc(unsigned slot) {
    uint8_t *bd = radio.memory + RX_RING + slot * 8;
    put32(bd, RX_BYTES);
    put32(bd + 4, radio.phys + RX_BUFFER + slot * RX_STRIDE);
}
static void dma_barrier(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

static bool bind_ring(unsigned reg, unsigned offset) {
    w32(reg + 4, 0);
    w32(reg, radio.phys + offset);
    return r32(reg) == radio.phys + offset && !r32(reg + 4);
}
static bool setup_rings(void) {
    /* MAC data RX/TX is disabled during both invocations. Configure every
     * queue before enabling host bus mastering, even those we never kick. */
    if (r32(PCI_CTRL) == UINT32_MAX) return false;
    mask8(PCI_CTRL + 3, 0xf7, 0xf7);
    w32(0xb0, 0); w32(0xb8, 0); w32(0x10b8, 0);
    if (!bind_ring(0x308, BCN_RING)) return false;
    for (unsigned q = 0; q < sizeof(txq)/sizeof(txq[0]); ++q) {
        w16(txq[q].count, TX_COUNT);
        if (!bind_ring(txq[q].base, queue_offset(q))) return false;
    }
    /* Only high queue zero is assigned by rtw88 on this single-port MAC.
     * Clear leftover extended HI queue counts and point them at zeroed BDs. */
    for (unsigned q = 1; q < 8; ++q) {
        w16(0x38c + q * 2, 0);
        if (!bind_ring(0x340 + q * 8, queue_offset(7))) return false;
    }
    for (unsigned i = 0; i < RX_COUNT; ++i) rx_desc(i);
    w16(0x382, RX_COUNT);
    if (!bind_ring(0x338, RX_RING)) return false;
    dma_barrier();
    w32(0x39c, UINT32_MAX);
    w32(H2C_CSR, r32(H2C_CSR) | (1u << 16) | (1u << 8));
    w32(PCI_CTRL, r32(PCI_CTRL) | (1u << 20) | (1u << 15));
    radio.rx = radio.tag = radio.tx[0] = radio.tx[1] = 0;
    radio.h2c_slot = radio.h2c_sequence = 0;
    return (r32(RX_INDEX) & 0x0fff0fff) == 0 &&
           (r32(txq[0].index) & 0x0fff0fff) == 0 &&
           (r32(txq[1].index) & 0x0fff0fff) == 0;
}
bool rtl8821ce_pcie_prepare(const struct rtl8821ce_io *io, rtl8821ce_write16 write16,
                            uintptr_t physical, void *memory) {
    if (radio.prepared || !io || !io->read8 || !io->read32 || !io->write8 ||
        !io->write32 || !io->wait_ms || !write16 || !memory || !physical ||
        (physical & 4095) || ((uintptr_t)memory & 4095) ||
        physical > UINT32_MAX - (RTL8821CE_DMA_BYTES - 1)) return false;
    radio.io = *io;
    radio.io.write16 = write16;
    radio.write16 = write16;
    radio.phys = (uint32_t)physical;
    radio.memory = memory;
    radio.error = 1;
    if (r8(CR) == 0xea || r8(CR) == 0xff) return false;
    w8(CR, 0);
    for (unsigned i = 0; i < RTL8821CE_DMA_BYTES; ++i) radio.memory[i] = 0;
    radio.error = 16;
    if (!rtl8821ce_phy_pcie_config(io)) return false;
    radio.error = 1;
    radio.prepared = setup_rings();
    return radio.prepared;
}

static void prepare_tx(unsigned bd_offset, unsigned buffer_offset,
                       const uint8_t *source, size_t len, unsigned queue) {
    bool beacon = queue == 16;
    uint8_t *packet = radio.memory + buffer_offset;
    for (unsigned i = 0; i < TX_HEADER; ++i) packet[i] = 0;
    for (size_t i = 0; i < len; ++i) packet[TX_HEADER + i] = source[i];
    /* Use the station-supplied sequence for ordinary traffic. The beacon
     * queue here delivers MCU bytes to packet RAM, never an on-air beacon. */
    uint32_t flags = (1u << 26) | (TX_HEADER << 16);
    if (beacon) flags |= 1u << 31;
    if (len >= 5 && (source[4] & 1)) flags |= 1u << 24;
    put32(packet, flags | (uint32_t)len);
    unsigned rate = beacon ? 0 : radio.tx_rate;
    unsigned rate_id = rate < 4 ? 8 : 7; /* 802.11b or 802.11g */
    put32(packet + 4, (rate_id << 16) | (queue << 8));
    put32(packet + 12, (1u << 8) | (1u << 10)); /* use rate, disable automatic fallback */
    put32(packet + 16, rate | (rate << 24));     /* data and RTS rates */
    if (beacon) put32(packet + 32, 1u << 15);
    else put32(packet + 36, (uint32_t)(le16(source + 22) >> 4) << 12);

    uint8_t *bd = radio.memory + bd_offset;
    unsigned pages = (unsigned)(TX_HEADER + len + 127) / 128;
    put16(bd, TX_HEADER); put16(bd + 2, pages | (beacon ? 0x8000u : 0));
    put32(bd + 4, radio.phys + buffer_offset);
    put32(bd + 8, (uint32_t)len);
    put32(bd + 12, radio.phys + buffer_offset + TX_HEADER);
    dma_barrier();
}

static bool reserved_page(void *context, const uint8_t *data, size_t len) {
    (void)context;
    if (!len || len > 4096) return false;
    uint8_t control = r8(CR + 1), bcn = r8(BCN_CTRL), queue = r8(0x422);
    uint16_t page = (uint16_t)(r32(BCN_PAGE) & 0x0fff);
    w16(BCN_PAGE, 0x8000); /* set page zero and clear old BCN_VALID (W1C) */
    w8(CR + 1, control | 1);
    w8(BCN_CTRL, (bcn & ~8u) | 0x10);
    w8(0x422, queue & ~0x40u);
    prepare_tx(BCN_RING, BCN_BUFFER, data, len, 16);
    mask8(BCN_WORK, 0x10, 0x10);
    bool complete = poll32(BCN_PAGE, 0x8000, 0x8000, 25);
    w16(BCN_PAGE, page | 0x8000);
    w8(0x422, queue); w8(BCN_CTRL, bcn); w8(CR + 1, control);
    return complete;
}

bool rtl8821ce_pcie_firmware(const uint8_t *image, size_t size) {
    if (!radio.prepared || radio.booted) return false;
    struct rtl8821ce_fw_transport transport = {&radio.io, reserved_page, NULL};
    radio.error = rtl8821c_boot_firmware(image, size, &transport);
    if (radio.error) return false;
    /* Ownership is still exclusively ZOS. Reset pointers after MCU boot. */
    radio.error = 4;
    radio.booted = setup_rings();
    return radio.booted;
}

bool rtl8821ce_pcie_h2c(const uint8_t command[32]) {
    if (!radio.booted || !command) return false;
    const unsigned q = 6;
    unsigned slot = radio.h2c_slot, next = (slot + 1) % TX_COUNT;
    unsigned consumer = (r32(txq[q].index) >> 16) & 0x0fff;
    if (consumer >= TX_COUNT || next == consumer) return false;
    unsigned offset = H2C_BUFFER + slot * 128;
    uint8_t *packet = radio.memory + offset;
    for (unsigned i = 0; i < TX_HEADER; ++i) packet[i] = 0;
    put32(packet, 32); put32(packet + 4, 19u << 8); /* H2C QSEL */
    for (unsigned i = 0; i < 32; ++i) packet[TX_HEADER + i] = command[i];
    put16(packet + TX_HEADER + 6, radio.h2c_sequence++);
    uint8_t *bd = radio.memory + queue_offset(q) + slot * 16;
    put16(bd, TX_HEADER); put16(bd + 2, 1);
    put32(bd + 4, radio.phys + offset);
    put32(bd + 8, 32); put32(bd + 12, radio.phys + offset + TX_HEADER);
    dma_barrier();
    w16(txq[q].index, (uint16_t)next);
    radio.h2c_slot = next;
    return true;
}

bool rtl8821ce_pcie_start(const uint8_t board[512]) {
    if (!radio.booted || !board) return false;
    for (unsigned i = 0; i < sizeof(radio.board); ++i) radio.board[i] = board[i];
    radio.error = 5;
    if (!rtl8821ce_mac_init(&radio.io, board + 0xd0)) return false;
    radio.error = 6;
    if (!rtl8821ce_phy_init(&radio.io, board)) return false;
    radio.error = 7;
    if (!rtl8821ce_phy_channel(&radio.io, board, 1)) return false;
    radio.error = 9;
    if (!rtl8821ce_mac_fw_info(&radio.io, board, rtl8821ce_pcie_h2c)) return false;
    radio.error = 8;
    if (!rtl8821ce_mac_coexist_2g(&radio.io, board)) return false;
    radio.channel = 1;
    radio.calibrated = 0;
    radio.ready = true;
    radio.error = 0;
    return true;
}

void rtl8821ce_pcie_stop(void) {
    if (radio.prepared) {
        w8(CR, 0); /* disable DMA request engines before powering off */
        mask8(3, 4, 0);
    }
    radio.prepared = radio.booted = radio.ready = false;
}
unsigned rtl8821ce_pcie_error(void) { return radio.error; }
bool zos_wlan_ready(void) { return radio.ready; }
bool zos_wlan_mac(uint8_t mac[6]) {
    if (!radio.ready || !mac) return false;
    for (unsigned i = 0; i < 6; ++i) mac[i] = radio.board[0xd0 + i];
    return true;
}
bool zos_wlan_channel(unsigned channel) {
    if (!radio.ready || channel < 1 || channel > 11) return false;
    if (channel == radio.channel) return true;
    /* A failed tune can leave the RF path between channels. */
    radio.channel = radio.calibrated = 0;
    if (!rtl8821ce_phy_channel(&radio.io, radio.board, channel)) return false;
    radio.channel = channel;
    return true;
}
bool zos_wlan_set_rates(uint16_t basic_mask, unsigned tx_rate) {
    if (!radio.ready || tx_rate >= 12 || (basic_mask & ~0xfffu) ||
        !(basic_mask & (1u << tx_rate))) return false;
    w16(0x440,basic_mask); /* RRSR: legacy response rates, leave channel width intact */
    if ((r32(0x440) & 0xffff) != basic_mask) return false;
    radio.tx_rate = (uint8_t)tx_rate;
    return true;
}
bool zos_wlan_link(const uint8_t bssid[6], unsigned aid) {
    if (!radio.ready || (bssid && (aid < 1 || aid > 2007 || (bssid[0] & 1))))
        return false;
    rtl8821ce_mac_link(&radio.io, bssid, aid);
    return true;
}

bool zos_wlan_tx(const uint8_t *mpdu, size_t len) {
    if (!radio.ready || !mpdu || len < 24 || len > MAX_MPDU) return false;
    unsigned type = (mpdu[0] >> 2) & 3;
    if (type != 0 && type != 2) return false;
    if (!radio.channel) return false;
    if ((mpdu[0] & 0xfc) == 0xb0 && radio.calibrated != radio.channel) {
        if (!rtl8821ce_phy_iqk(&radio.io, rtl8821ce_pcie_h2c)) return false;
        radio.calibrated = radio.channel;
    }
    unsigned q = type == 0 ? 0 : 1;
    unsigned slot = radio.tx[q], next = (slot + 1) % TX_COUNT;
    unsigned consumer = (r32(txq[q].index) >> 16) & 0x0fff;
    if (consumer >= TX_COUNT || next == consumer) return false;
    unsigned packet = TX_BUFFER + (q * TX_COUNT + slot) * TX_STRIDE;
    prepare_tx(queue_offset(q) + slot * 16, packet, mpdu, len, q == 0 ? 18 : 0);
    w16(txq[q].index, (uint16_t)next);
    radio.tx[q] = next;
    return true;
}

int zos_wlan_rx(uint8_t *mpdu, size_t cap, int *rssi) {
    if (rssi) *rssi = 0;
    if (!radio.ready || !mpdu) return -1;
    unsigned producer = (r32(RX_INDEX) >> 16) & 0x0fff;
    if (producer >= RX_COUNT) return -1;
    while (radio.rx != producer) {
        unsigned slot = radio.rx;
        dma_barrier();
        uint8_t *bd = radio.memory + RX_RING + slot * 8;
        uint8_t *packet = radio.memory + RX_BUFFER + slot * RX_STRIDE;
        uint32_t d0 = le32(packet);
        unsigned size = d0 & 0x3fff;
        unsigned info = ((d0 >> 16) & 15) * 8;
        unsigned offset = RX_HEADER + info + ((d0 >> 24) & 3);
        bool valid = le16(bd + 2) == radio.tag && !(d0 & 0xc000u) &&
                     !(le32(packet + 8) & (1u << 28)) &&
                     size >= 28 && size <= MAX_MPDU + 4 &&
                     size <= RX_BYTES - offset && size - 4 <= cap;
        unsigned copied = 0;
        if (valid) {
            copied = size - 4; /* APPFCS is configured in the receive filter. */
            for (unsigned i = 0; i < copied; ++i) mpdu[i] = packet[offset + i];
            if (rssi && (d0 & (1u << 26)) && info >= 8 &&
                (packet[RX_HEADER] & 15) == 1 && packet[RX_HEADER + 1] < 110)
                *rssi = (int)packet[RX_HEADER + 1] - 110;
        }
        rx_desc(slot);
        radio.rx = (slot + 1) % RX_COUNT;
        radio.tag = (radio.tag + 1) % 8192;
        dma_barrier();
        w16(RX_INDEX, (uint16_t)radio.rx);
        if (copied) return (int)copied;
    }
    return 0;
}
