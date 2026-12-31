/* SPDX-License-Identifier: BSD-3-Clause
 * RTL8851BE PCIe power sequencing and read-only factory data.
 * Based on Realtek's rtw89 rtw8851b.c, efuse.c, mac.c, reg.h (Linux v6.15).
 * Copyright (c) 2019-2020, 2022-2023 Realtek Corporation.
 * See native/licenses/rtw88.txt for the redistribution terms.
 */
#include "rtl8851be.h"

#define BIT(n) (UINT32_C(1) << (n))
enum {
    ISO = 0x00, SYS_FUNC = 0x02, SYS_POWER = 0x04, EFUSE_CTRL = 0x30,
    SDIO = 0x70, PLATFORM = 0x88, LOW_POWER = 0x90, PMC_DEBUG = 0xcc,
    SYS_CFG1 = 0xf0, SPS_LDO = 0x204, SPS_ANA = 0x224, XTAL_SI = 0x270,
    XTAL_CFG = 0x274, PINMUX = 0x2d8, GPIO_PULL = 0x2e4, RF = 0x2f0,
    IC_POWER = 0x3f0, DMAC = 0x8400, CMAC = 0xc000
};
bool rtl8851be_valid_reg(uint32_t v) {
    return v != UINT32_MAX && v != 0xdeadbeefu && v != 0xeaeaeaeau;
}
static void change(const struct rtl8851be_io *io, unsigned reg, uint32_t clear, uint32_t set) {
    uint32_t v = io->r32(io->base, reg);
    io->w32(io->base, reg, (v & ~clear) | set);
}
static void bits8(const struct rtl8851be_io *io, unsigned reg, unsigned mask, bool set) {
    uint8_t value = io->r8(io->base, reg);
    io->w8(io->base, reg, set ? value | mask : value & ~mask);
}
static void bits16(const struct rtl8851be_io *io, unsigned reg, unsigned mask, bool set) {
    uint16_t value = io->r16(io->base, reg);
    io->w16(io->base, reg, set ? value | mask : value & ~mask);
}
static bool wait_bit(const struct rtl8851be_io *io, unsigned reg, uint32_t mask,
                     bool set, unsigned delay, unsigned tries) {
    for (unsigned i = 0; i < tries; ++i) {
        uint32_t v = io->r32(io->base, reg);
        if (!rtl8851be_valid_reg(v)) return false;
        if (((v & mask) != 0) == set) return true;
        io->delay_us(delay);
    }
    return false;
}
struct xtal_step { uint8_t reg, mask, value; };
static bool xtal_steps(const struct rtl8851be_io *io, const struct xtal_step *steps,
                       unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
        const struct xtal_step s = steps[i];
        io->w32(io->base, XTAL_SI, BIT(31) | ((uint32_t)s.mask << 16) |
                ((uint32_t)s.value << 8) | s.reg);
        if (!wait_bit(io, XTAL_SI, BIT(31), false, 50, 1000)) return false;
    }
    return true;
}

/* DDV read mode is 00 in EFUSE_CTRL[31:30]; RDY[29] must also start clear.
 * The programming command is never emitted. Keep one time budget for a batch. */
static bool otp_byte(const struct rtl8851be_io *io, unsigned address, uint8_t *out,
                     unsigned *budget) {
    io->w32(io->base, EFUSE_CTRL, address << 16);
    while (*budget) {
        --*budget;
        io->delay_us(1);
        uint32_t v = io->r32(io->base, EFUSE_CTRL);
        if (!rtl8851be_valid_reg(v)) return false;
        if (v & BIT(29)) {
            if (((v >> 16) & 0x7ff) != address) return false;
            *out = (uint8_t)v;
            return true;
        }
    }
    return false;
}
static void otp_supply(const struct rtl8851be_io *io, bool on) {
    if (on) {
        bits8(io, PMC_DEBUG, BIT(2), true);
        bits16(io, ISO, BIT(14), true);
        io->delay_us(1000);
        bits16(io, ISO, BIT(15), true);
        bits16(io, ISO, BIT(8), false);
    } else {
        bits16(io, ISO, BIT(8), true);
        bits16(io, ISO, BIT(15), false);
        io->delay_us(1000);
        bits16(io, ISO, BIT(14), false);
        bits8(io, PMC_DEBUG, BIT(2), false);
    }
}

static bool power_start(const struct rtl8851be_io *io, uint8_t *cut) {
    static const struct xtal_step setup[] = {
        {0x90,4,4}, {0x90,8,8}, {0x90,16,0}, {0x90,1,1}, {0x90,2,2},
        {0x90,128,0}, {0xa1,2,0}, {0x24,0x70,0}, {0x26,15,0}, {0x15,16,0}
    };
    change(io, SYS_POWER, BIT(11) | BIT(12), 0);
    change(io, SYS_POWER, 0, BIT(18));
    change(io, LOW_POWER, 0, BIT(1));
    change(io, SYS_POWER, BIT(15), 0);
    change(io, SYS_POWER, BIT(10), 0);
    if (!wait_bit(io, SYS_POWER, BIT(17), true, 1000, 21)) return false;
    change(io, SYS_POWER, 0, BIT(16));
    change(io, SYS_POWER, 0, BIT(8));
    if (!wait_bit(io, SYS_POWER, BIT(8), false, 1000, 21)) return false;
    for (unsigned i = 0; i < 5; ++i) bits8(io, PLATFORM, 1, !(i & 1));
    change(io, SDIO, BIT(12), 0);
    if (!xtal_steps(io, setup, sizeof setup / sizeof setup[0])) return false;
    change(io, PMC_DEBUG, 0, BIT(2));
    change(io, ISO, 0, BIT(8));
    change(io, ISO, BIT(15), 0);
    io->delay_us(1000);
    change(io, ISO, BIT(14), 0);
    change(io, PMC_DEBUG, BIT(2), 0);
    change(io, GPIO_PULL, 0, BIT(19) | BIT(10));
    if (!*cut) {
        uint8_t version;
        unsigned budget = 50000;
        otp_supply(io, true);
        bool ok = otp_byte(io, 0x5ea, &version, &budget);
        otp_supply(io, false);
        if (!ok) return false;
        if ((version >> 4) != 15) *cut = version >> 4;
    }
    change(io, XTAL_CFG, 1, 0);
    if (*cut) {
        change(io, SPS_LDO, 0, BIT(3));
        change(io, SPS_ANA, 0, BIT(3));
    }
    change(io, DMAC, 0, 0x7fff8000u);
    change(io, CMAC, 0, 0x7000803fu);
    change(io, PINMUX, 0xf0, 0x10);
    return true;
}
static bool power_stop(const struct rtl8851be_io *io, uint8_t cut) {
    static const struct xtal_step shutdown[] = {
        {0x90,16,16}, {0x90,8,0}, {0x90,4,0}, {0x80,1,0},
        {0x90,128,128}, {0x90,2,0}, {0x90,1,0}
    };
    bool xtal_ok = xtal_steps(io, shutdown, sizeof shutdown / sizeof shutdown[0]);
    change(io, XTAL_CFG, 0, 1);
    change(io, SYS_POWER, 0, BIT(16));
    change(io, RF, BIT(17), 0);
    bits8(io, SYS_FUNC, 3, false);
    change(io, SYS_POWER, 0, BIT(9));
    if (!wait_bit(io, SYS_POWER, BIT(9), false, 1000, 21)) return false;
    io->w32(io->base, LOW_POWER, 0x0001a0b2);
    if (!cut) {
        change(io, SYS_POWER, 0, BIT(29) | BIT(31));
        change(io, LOW_POWER, 0, BIT(9) | BIT(17));
    } else {
        change(io, SPS_LDO, 0, BIT(3));
        change(io, SPS_ANA, 0, BIT(3));
    }
    change(io, SYS_POWER, 0, BIT(10));
    return xtal_ok;
}

/* 1216 physical bytes include four security bytes at each end. Repeated
 * logical words supersede previous ones. Retain only the PCIe board fields. */
static bool read_logical(const struct rtl8851be_io *io, struct rtl8851be_board *board,
                         unsigned *budget, unsigned *mac_seen) {
    struct rtl8851be_calibration *cal = &board->cal;
    for (unsigned i = 0; i < sizeof(*cal); i++) ((uint8_t *)cal)[i] = 0xff;
    /* The AX physical PHY-capability window is separate from the compressed
     * logical EEPROM. Both use the same already powered read-only OTP path. */
    for (unsigned i = 0; i < 8; i++)
        if (!otp_byte(io, 0x5d6 - i, &cal->tssi_trim[i], budget)) return false;
    for (unsigned i = 0; i < 4; i++)
        if (!otp_byte(io, 0x5bb - i, &cal->gain_comp[i], budget)) return false;
    if (!otp_byte(io, 0x5df, &cal->thermal_trim, budget) ||
        !otp_byte(io, 0x5de, &cal->pa_bias, budget)) return false;
    unsigned end = 1216 - 4, pos = 4;
    while (pos < end) {
        uint8_t high, low;
        if (!otp_byte(io, pos++, &high, budget)) return false;
        if (high == 0xff) return true;
        if (pos == end || !otp_byte(io, pos++, &low, budget)) return false;
        if (low == 0xff) return true;
        unsigned base = ((high & 15u) << 7) | ((low >> 4) << 3);
        for (unsigned word = 0; word < 4; ++word) {
            if (low & (1u << word)) continue;
            if (end - pos < 2) return false;
            for (unsigned b = 0; b < 2; ++b) {
                unsigned logical = base + 2 * word + b;
                uint8_t v;
                if (!otp_byte(io, pos++, &v, budget)) return false;
                if (logical >= 0x400 && logical < 0x406) {
                    board->mac[logical - 0x400] = v;
                    *mac_seen |= 1u << (logical - 0x400);
                }
                if (logical == 0x2b8) board->channel_plan = v;
                if (logical == 0x2b9) board->crystal = v;
                if (logical == 0x2ca) board->rfe = v;
                if (logical >= 0x210 && logical < 0x216) cal->tssi_cck[logical - 0x210] = v;
                if (logical >= 0x216 && logical < 0x21b) cal->tssi_2g[logical - 0x216] = v;
                if (logical >= 0x222 && logical < 0x230) cal->tssi_5g[logical - 0x222] = v;
                if (logical == 0x2cb || logical == 0x2cc) cal->country[logical - 0x2cb] = v;
                if (logical == 0x2d0) cal->thermal = v;
                if (logical == 0x2d4) cal->rx_gain[1] = v;
                if (logical == 0x2d6) cal->rx_gain[0] = v;
                if (logical == 0x2d8 || logical == 0x2da || logical == 0x2dc)
                    cal->rx_gain[(logical - 0x2d8) / 2 + 2] = v;
            }
        }
    }
    return true;
}

/* AX downloads partition 192 KiB of on-chip memory: WDE uses 1024
 * unlinked 64-byte pages; PLE uses 64 linked + 960 unlinked 128-byte
 * pages. Only CH12 flow control runs. No PCI TX/RX DMA is enabled. */
static bool start_download_path(const struct rtl8851be_io *io, struct rtl8851be_board *board,
                                rtl8851be_attach_fn attach, void *context) {
    enum { CLK = 0x8404, FC = 0x8a00, PREC = 0x8a04, WBUF = 0x8c08,
           WQ = 0x8c40, WSTATUS = 0x8d00, PBUF = 0x9008,
           PQ = 0x9040, PSTATUS = 0x9100 };
    static const uint16_t registers[] = {
        DMAC, CLK, FC, PREC, WBUF, PBUF, WQ, WQ+4, WQ+12, WQ+16,
        PQ, PQ+4, PQ+8, PQ+12, PQ+16, PQ+20, PQ+24, PQ+28, PQ+32, PQ+36, PQ+40
    };
    enum { COUNT = sizeof registers / sizeof registers[0] };
    uint32_t saved[COUNT];
    for (unsigned i = 0; i < COUNT; ++i) {
        saved[i] = io->r32(io->base, registers[i]);
        if (!rtl8851be_valid_reg(saved[i])) { board->packet_memory = 5; return false; }
    }
    const uint32_t dmac = BIT(30) | BIT(29) | BIT(22) | BIT(18);
    const uint32_t engines = BIT(26) | BIT(23);
    io->w32(io->base, DMAC, dmac);
    io->w32(io->base, CLK, BIT(18) | BIT(9));
    change(io, CLK, 0, engines);
    const uint32_t size_mask = 0x1fff3f03u;
    io->w32(io->base, WBUF, saved[4] & ~size_mask);
    io->w32(io->base, PBUF, (saved[5] & ~size_mask) | (64u << 16) | (8u << 8) | 1);
    /* In DLFW mode WDE queue 1 uses the 8851B SCC minimum for WCPU
     * (48), and its DLFW maximum (0). WDE queue 2 is reserved. */
    io->w32(io->base, WQ, 0);
    io->w32(io->base, WQ+4, 48);
    io->w32(io->base, WQ+12, 0);
    io->w32(io->base, WQ+16, 0);
    for (unsigned i = 0; i <= 10; ++i) {
        unsigned quota = i == 2 ? 16 : i == 3 ? 48 : 0;
        io->w32(io->base, PQ + i * 4, quota | (quota << 16));
    }
    io->w32(io->base, DMAC, dmac | engines);
    unsigned result;
    for (unsigned engine = 0; engine < 2; ++engine) {
        result = 2 + engine;
        unsigned reg = engine ? PSTATUS : WSTATUS;
        bool ready = false;
        for (unsigned i = 0; i < 2000; ++i) {
            uint32_t value = io->r32(io->base, reg);
            if (!rtl8851be_valid_reg(value)) { result = 5; goto restore; }
            if ((value & 3u) == 3u) { ready = true; break; }
            io->delay_us(1);
        }
        if (!ready) goto restore;
    }
    /* ch12 precharge=40, full condition=0. No general TX flow control. */
    io->w32(io->base, FC, saved[2] & ~9u);
    io->w32(io->base, PREC, 40u << 16);
    uint32_t control = (saved[2] & ~(9u | (3u << 10))) | BIT(3);
    io->w32(io->base, FC, control);
    uint32_t programmed = io->r32(io->base, FC);
    result = 4;
    if (rtl8851be_valid_reg(programmed) && ((programmed ^ control) & 0xc09u) == 0 &&
        io->r32(io->base, PREC) == (40u << 16)) {
        result = 1;
        board->packet_memory = 1;
        if (attach) {
            if (attach(context, io, board)) return true;
        } else {
            board->rom = rtl8851be_rom_ready(io) ? 1 : 2;
        }
    }
restore:
    io->w32(io->base, FC, saved[2] & ~9u);
    io->w32(io->base, DMAC, dmac);
    for (unsigned i = COUNT; i-- > 3;) io->w32(io->base, registers[i], saved[i]);
    io->w32(io->base, CLK, saved[1]);
    io->w32(io->base, DMAC, saved[0]);
    io->w32(io->base, FC, saved[2]);
    for (unsigned i = 0; i < COUNT; ++i)
        if (io->r32(io->base, registers[i]) != saved[i]) result = 5;
    board->packet_memory = (uint8_t)result;
    return false;
}

static unsigned initialize_board(const struct rtl8851be_io *io, struct rtl8851be_board *board,
                                 bool inherited_master, rtl8851be_attach_fn attach, void *context) {
    uint32_t sys = io->r32(io->base, SYS_CFG1);
    uint32_t state = io->r32(io->base, IC_POWER);
    if (!rtl8851be_valid_reg(sys) || !rtl8851be_valid_reg(state)) return RTL8851BE_NO_SILICON;
    bool active = ((state >> 8) & 3) == 1;
    if (active && inherited_master) return RTL8851BE_POWER;
    *board = (struct rtl8851be_board){.mac={0xff,0xff,0xff,0xff,0xff,0xff}, .rfe=0xff,
        .crystal=0xff, .channel_plan=0xff, .cut=(sys >> 12) & 15};
    /* A warm UEFI boot may leave the MAC active even with bus mastering off.
     * Only the attach path has quiesced PCI and taken ownership. */
    if (active && attach) {
        if (!power_stop(io, board->cut)) return RTL8851BE_STOP;
        active = false;
    }
    unsigned result = RTL8851BE_POWER;
    if (active || power_start(io, &board->cut)) {
        unsigned budget = 300000;
        unsigned mac_seen = 0;
        uint8_t version;
        otp_supply(io, true);
        bool ok = true;
        if (active && !board->cut) {
            ok = otp_byte(io, 0x5ea, &version, &budget);
            if (ok && version >> 4 != 15) board->cut = version >> 4;
        }
        ok = ok && otp_byte(io, 0x5ec, board->mss, &budget) &&
             otp_byte(io, 0x5ed, board->mss + 1, &budget) &&
             read_logical(io, board, &budget, &mac_seen);
        otp_supply(io, false);
        bool unicast = !(board->mac[0] & 1);
        bool nonzero = false;
        for (unsigned i = 0; i < 6; ++i) nonzero |= board->mac[i] != 0;
        if (!ok) result = RTL8851BE_EFUSE;
        else if (!unicast || !nonzero || mac_seen != 0x3f) result = RTL8851BE_BAD_MAC;
        else {
            result = RTL8851BE_BOARD;
            if (!active && start_download_path(io, board, attach, context)) return result;
        }
    }
    if (!active && !power_stop(io, board->cut)) result = RTL8851BE_STOP;
    return result;
}

unsigned rtl8851be_read_board(const struct rtl8851be_io *io, struct rtl8851be_board *board,
                              bool inherited_master) {
    return initialize_board(io, board, inherited_master, 0, 0);
}

unsigned rtl8851be_open_board(const struct rtl8851be_io *io, struct rtl8851be_board *board,
                              rtl8851be_attach_fn attach, void *context) {
    return initialize_board(io, board, false, attach, context);
}
