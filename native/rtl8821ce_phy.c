/* SPDX-License-Identifier: BSD-3-Clause
 * Portions Copyright (c) 2018-2019 Realtek Corporation. See licenses/rtw88.txt.
 * Adapted from Linux v6.18 rtw88/{rtw8821c,phy,mac}.c for a single-path PCIe
 * RTL8821CE station. Only the 2.4 GHz / 20 MHz legacy-rate mode is exposed.
 */
#include "rtl8821ce_phy.h"
#include "rtl8821ce_tables.inc"

#define BIT(n) (UINT32_C(1) << (n))
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

enum {
    SYS_FUNC = 0x002, RF_CTRL = 0x01f, XTAL_CTRL = 0x024, PLL_CTRL = 0x028,
    WLRF1_CTRL = 0x0ef, SYS_CFG = 0x0f0, CCK_CHECK = 0x454, DATA_SC = 0x483,
    USTIME_TSF = 0x55c, USTIME_EDCA = 0x638, WMAC_TRXPTCL = 0x668,
    RXPSEL = 0x808, RXCCAMSK = 0x814, CLKTRK = 0x860, ADC_CLK = 0x8ac,
    ADC160 = 0x8c4, CHANNEL_FILTER = 0x8f0, ACBB0 = 0x948, ACBBRXFIR = 0x94c,
    CCA_FILTER = 0xa20, CCK_FAREPORT = 0xa2c, EN_TXCCK = 0xa80,
    EN_RXCCA = 0xa84, TXSCALE_A = 0xc1c, TXDFIR = 0xc20, RF_SIPI_A = 0xc90,
    RFECTL = 0xcb8, DMEM_CTRL = 0x1080, TXAGC_A = 0x1d00, RF_READ_A = 0x2800,
    RF_CHANNEL = 0x18, RF_XTALX2 = 0xb8, RF_LUTDBG = 0xdf, RF_MASK = 0xfffff,
    BOARD_XTAL = 0xb9, BOARD_SWING = 0xc6, BOARD_RFE = 0xca, BOARD_COUNTRY = 0xcb
};

static void change(const struct rtl8821ce_io *io, unsigned reg, uint32_t mask,
                   uint32_t aligned_value) {
    uint32_t old = io->read32(io->base, reg);
    io->write32(io->base, reg, (old & ~mask) | (aligned_value & mask));
}

static bool usable(const struct rtl8821ce_io *io, const uint8_t *board) {
    if (!io || !board || !io->read8 || !io->write8 || !io->read32 ||
        !io->write32 || !io->wait_ms || board[0] != 0x29 || board[1] != 0x81)
        return false;
    uint32_t chip = io->read32(io->base, SYS_CFG);
    /* Production silicon with one RF path. Unsupported RF front ends need
     * different antenna, PA and gain settings. */
    unsigned rfe = board[BOARD_RFE] & 31;
    return !(chip & (BIT(23) | BIT(27))) &&
           (rfe == 0 || rfe == 2 || rfe == 4 || rfe == 6);
}

static bool shared_frontend(const uint8_t *board) {
    unsigned rfe = board[BOARD_RFE] & 31;
    return rfe == 2 || rfe == 4;
}

static uint32_t rf_read(const struct rtl8821ce_io *io, unsigned reg) {
    return io->read32(io->base, RF_READ_A + 4 * reg);
}

static void rf_write(const struct rtl8821ce_io *io, unsigned reg, uint32_t value) {
    io->write32(io->base, RF_SIPI_A, (reg << 20) | (value & RF_MASK));
    /* The SIPI bus needs 13 us minimum. The kernel timer has ms units. */
    io->wait_ms(1);
}

static bool rf_change(const struct rtl8821ce_io *io, unsigned reg,
                      uint32_t mask, uint32_t aligned_value) {
    uint32_t old = rf_read(io, reg);
    if (old == UINT32_MAX) return false;
    rf_write(io, reg, (old & ~mask) | (aligned_value & mask));
    return true;
}

enum image_type { MAC_IMAGE, BB_IMAGE, AGC_IMAGE, RF_IMAGE };

static void image_write(const struct rtl8821ce_io *io, enum image_type type,
                        unsigned reg, uint32_t value) {
    if (type == MAC_IMAGE) {
        io->write8(io->base, reg, (uint8_t)value);
    } else if (type == RF_IMAGE) {
        if (reg == 0xffe || reg == 0xfe)
            io->wait_ms(reg == 0xffe ? 50 : 1);
        else
            rf_write(io, reg, value);
    } else if (type == BB_IMAGE && reg >= 0xf9 && reg <= 0xfe) {
        static const uint8_t delay_ms[] = {1, 1, 1, 1, 5, 50};
        io->wait_ms(delay_ms[reg - 0xf9]);
    } else {
        io->write32(io->base, reg, value);
    }
}

/* The vendor tables use IF / ELSEIF conditions on cut, package, host bus and
 * RFE. A zero cut/package/interface is a wildcard. RFE zero is an exact match. */
static bool matches(uint32_t cond, unsigned cut, unsigned pkg, unsigned rfe, unsigned hci) {
    unsigned wanted_cut = (cond >> 24) & 15;
    unsigned wanted_pkg = (cond >> 12) & 15;
    unsigned bus = (cond >> 8) & 15;
    return (!wanted_cut || wanted_cut == cut) && (!wanted_pkg || wanted_pkg == pkg) &&
           (!bus || bus == hci) && (cond & 255) == rfe;
}

static void load_image(const struct rtl8821ce_io *io, enum image_type type,
                       const uint32_t *words, unsigned length, const uint8_t *board, unsigned hci) {
    unsigned cut = (io->read32(io->base, SYS_CFG) >> 12) & 15;
    unsigned pkg = board[BOARD_RFE] & 0x20 ? 1 : 15;
    uint32_t condition = 0;
    bool active = true, taken = false;
    for (unsigned i = 0; i < length; i += 2) {
        uint32_t reg = words[i];
        if (reg & BIT(31)) {
            switch ((reg >> 28) & 3) {
            case 0: case 1: condition = reg; break;
            case 2: active = !taken; break;
            case 3: active = true; taken = false; break;
            }
        } else if (reg & BIT(30)) {
            active = !taken && matches(condition, cut ? cut : 15, pkg, board[BOARD_RFE] & 31, hci);
            taken |= active;
        } else if (active) {
            image_write(io, type, reg, words[i + 1]);
        }
    }
}

static bool init_phy(const struct rtl8821ce_io *io, const uint8_t board[512], unsigned hci) {
    if (!usable(io, board)) return false;
    uint8_t domain = io->read8(io->base, SYS_FUNC) | 0x40;
    io->write8(io->base, SYS_FUNC, domain);
    io->write8(io->base, SYS_FUNC, domain | 3);
    io->write8(io->base, SYS_FUNC, domain & ~3u);
    io->write8(io->base, SYS_FUNC, domain | 3);
    io->write8(io->base, RF_CTRL, 7);
    io->wait_ms(1);
    io->write8(io->base, WLRF1_CTRL, 7);
    io->wait_ms(1);
    change(io, RXPSEL, BIT(28) | BIT(29), 0);
    load_image(io, MAC_IMAGE, rtw8821c_mac, COUNT(rtw8821c_mac), board, hci);
    load_image(io, BB_IMAGE, rtw8821c_bb, COUNT(rtw8821c_bb), board, hci);
    load_image(io, AGC_IMAGE, rtw8821c_agc, COUNT(rtw8821c_agc), board, hci);
    if (shared_frontend(board))
        load_image(io, AGC_IMAGE, rtw8821c_agc_btg_type2, COUNT(rtw8821c_agc_btg_type2), board, hci);
    load_image(io, RF_IMAGE, rtw8821c_rf_a, COUNT(rtw8821c_rf_a), board, hci);
    unsigned crystal = board[BOARD_XTAL] == 0xff ? 0 : board[BOARD_XTAL] & 63;
    change(io, XTAL_CTRL, 0x7e000000, crystal << 25);
    change(io, PLL_CTRL, 0x7e, crystal << 1);
    change(io, CCK_FAREPORT, BIT(18) | BIT(22), 0);
    change(io, RXPSEL, BIT(28) | BIT(29), BIT(28) | BIT(29));
    uint32_t rf = rf_read(io, RF_CHANNEL);
    return rf != UINT32_MAX && (rf & RF_MASK) != 0;
}

bool rtl8821ce_phy_init(const struct rtl8821ce_io *io, const uint8_t board[512]) {
    return init_phy(io, board, 1);
}
bool rtl8821cu_phy_init(const struct rtl8821ce_io *io, const uint8_t board[512]) {
    return init_phy(io, board, 2);
}

static bool set_power(const struct rtl8821ce_io *io, const uint8_t *board, unsigned ch) {
    /* 0xb8 - 0x10 = four 42-byte power maps. RFE 2/4 use path B's map
     * to drive path A on 2.4 GHz. Erased calibration must never allow TX. */
    const uint8_t *power = board + 0x10 + (shared_frontend(board) ? 42 : 0);
    unsigned group = ch < 3 ? 0 : ch / 3;
    int cck = power[group], ofdm = power[6 + group];
    if (cck > 63 || ofdm > 63) return false;
    int diff = power[11] & 15;
    ofdm += diff < 8 ? diff : diff - 16;
    /* BCD rate targets from rtw8821c_bb_pg_type0, low byte first. The base
     * for each section is its last rate. Apply the per-channel worldwide
     * limit before adding the board's calibration index. */
    static const uint8_t target[] = {38,36,34,32, 36,36,36,36, 34,32,30,28};
    for (unsigned word = 0; word < 3; ++word) {
        unsigned section = word ? 1 : 0;
        int base = word ? ofdm : cck;
        int reference = word ? 28 : 32;
        int limit = world_limit[section][ch - 1];
        uint32_t packed = 0;
        for (unsigned byte = 0; byte < 4; ++byte) {
            int desired = target[word * 4 + byte];
            int index = base + (desired < limit ? desired : limit) - reference;
            if (index < 0) index = 0;
            if (index > 63) index = 63;
            packed |= (uint32_t)index << (byte * 8);
        }
        io->write32(io->base, TXAGC_A + word * 4, packed);
    }
    return true;
}

bool rtl8821ce_phy_channel(const struct rtl8821ce_io *io, const uint8_t board[512],
                          unsigned channel) {
    if (channel < 1 || channel > 11 || !usable(io, board)) return false;
    uint32_t current = rf_read(io, RF_CHANNEL);
    if (current == UINT32_MAX || !(current & RF_MASK) || !set_power(io, board, channel))
        return false;
    change(io, RXPSEL, BIT(28), BIT(28));
    change(io, CCK_CHECK, BIT(7), 0);
    change(io, EN_TXCCK, BIT(18), 0);
    change(io, RXCCAMSK, 0xfc00, 15u << 10);
    change(io, TXSCALE_A, 0xf00, 0);
    change(io, CLKTRK, 0x1ffe0000, 0x96au << 17);
    /* Channels 1-11 at 20 MHz use the CCK filters loaded by the BB image.
     * SRRC boards additionally clear four RF TX-filter lookup entries. */
    if (board[BOARD_COUNTRY] == 'C' && board[BOARD_COUNTRY + 1] == 'N') {
        static const uint8_t lut_addr[] = {0x1e, 0x1c, 0x0e, 0x0c};
        change(io, CCA_FILTER, 0xffff0000, 0xe82c0000);
        rf_write(io, 0xee, 2);
        for (unsigned i = 0; i < COUNT(lut_addr); ++i) {
            rf_write(io, 0x33, lut_addr[i]);
            rf_write(io, 0x3f, 0);
        }
        rf_write(io, 0xee, 0);
    }
    io->write32(io->base, ADC_CLK, (io->read32(io->base, ADC_CLK) & 0xffcffc00) | 0x10010000);
    change(io, ADC160, BIT(30), BIT(30));
    static const uint16_t swing[] = {0x200, 0x16a, 0x101, 0xb6};
    unsigned s = board[BOARD_SWING] <= 9 ? board[BOARD_SWING] / 3 : 0;
    change(io, TXSCALE_A, 0xffe00000, (uint32_t)swing[s] << 21);
    io->write8(io->base, DATA_SC, 0);
    change(io, WMAC_TRXPTCL, 0x180, 0);
    change(io, XTAL_CTRL, BIT(20) | BIT(21), 0);
    io->write8(io->base, USTIME_TSF, 80);
    io->write8(io->base, USTIME_EDCA, 80);
    change(io, DMEM_CTRL, BIT(16), BIT(16));
    change(io, 0, BIT(26), BIT(26));
    bool shared = shared_frontend(board);
    change(io, EN_RXCCA, 0xff0000, (shared ? 0x0eu : 0x12u) << 16);
    change(io, EN_TXCCK, 0xffff, shared ? 0xfc84 : 0x7532);
    change(io, RFECTL, 0xf50000, shared ? BIT(16) : (BIT(20) | BIT(21) | BIT(22)));
    if (!rf_change(io, RF_LUTDBG, BIT(6), BIT(6)) || !rf_change(io, 0x64, 15, 15))
        return false;
    unsigned channel_mask = BIT(16) | BIT(18) | BIT(17) | 0xfff;
    unsigned target = 0xc00 | channel;
    rf_write(io, RF_CHANNEL, (current & ~channel_mask) | target);
    if (!rf_change(io, RF_XTALX2, BIT(19), 0) || !rf_change(io, RF_XTALX2, BIT(19), BIT(19)))
        return false;
    change(io, ACBB0, 0x30000000, 0x20000000);
    change(io, ACBBRXFIR, 0x30000000, 0x20000000);
    change(io, TXDFIR, BIT(31), BIT(31));
    change(io, CHANNEL_FILTER, BIT(31), 0);
    return (rf_read(io, RF_CHANNEL) & channel_mask) == target;
}

bool rtl8821ce_phy_iqk(const struct rtl8821ce_io *io,
                      bool (*send_h2c)(const uint8_t command[32])) {
    /* Firmware performs LO and I/Q calibration on the selected channel before
     * the first management transmission. Sequence is supplied by PCIe H2C.
     * The chip signals completion in path A RF_DTXLOK (not a C2H packet). */
    static const uint8_t iqk[32] = {1, 0xff, 0x0e, 0, 9};
    const unsigned dtxlok = 0x08;
    const uint32_t complete = 0xabcde;
    if (!io || !io->read32 || !io->write32 || !io->wait_ms || !send_h2c)
        return false;
    /* Clear a stale completion after a firmware restart. */
    uint32_t old = rf_read(io, dtxlok);
    if (old == UINT32_MAX) return false;
    if ((old & RF_MASK) == complete) rf_write(io, dtxlok, 0);
    if (!send_h2c(iqk)) return false;
    for (unsigned i = 0; i < 300; ++i) {
        uint32_t value = rf_read(io, dtxlok);
        if (value == UINT32_MAX) return false;
        if ((value & RF_MASK) == complete) {
            rf_write(io, dtxlok, 0);
            /* A failed calibration must not be reported as a calibrated link. */
            return !(io->read32(io->base, 0x1bf0) & 0xff);
        }
        io->wait_ms(20);
    }
    rf_write(io, dtxlok, 0);
    return false;
}

bool rtl8821ce_phy_pcie_config(const struct rtl8821ce_io *io) {
    /* rtw8821c's Gen1 PCIe PHY image contains a single MDIO write on all
     * silicon cuts. The Gen2 image contains only its end marker. */
    if (!io || !io->read32 || !io->write32 || !io->write8 || !io->write16 || !io->wait_ms)
        return false;
    const unsigned data = 0x3f4, mix = 0x3f8, write_flag = BIT(5);
    if (io->read32(io->base, mix) == UINT32_MAX) return false;
    io->write16(io->base, data, 0x6380);
    io->write8(io->base, mix, 9);
    io->write8(io->base, mix + 3, 0);
    change(io, mix, write_flag, write_flag);
    for (unsigned i = 0; i < 20; ++i) {
        uint32_t status = io->read32(io->base, mix);
        if (status == UINT32_MAX) return false;
        if (!(status & write_flag)) return true;
        io->wait_ms(1);
    }
    return false;
}
