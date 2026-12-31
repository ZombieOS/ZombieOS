/* SPDX-License-Identifier: BSD-3-Clause
 * RTL8851BE path A, PCIe, cut B. Based on Linux v6.15 rtw89/{phy,rtw8851b,
 * rtw8851b_rfk}.c, copyright (c) 2019-2020, 2022-2023 Realtek Corporation.
 * See licenses/rtw88.txt. All offsets passed to bb_* are PHY-relative.
 */
#include "rtl8851be_phy.h"

#define BIT(n) (UINT32_C(1) << (n))
#define GENMASK(hi,lo) ((UINT32_MAX << (lo)) & (UINT32_MAX >> (31 - (hi))))
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define RF_MASK 0xfffffu
#define RF_SEQUENCE BIT(31)
#define PHY_BASE 0x10000u
struct reg_pair { uint32_t reg, value; };
struct rfk_op { uint32_t reg, mask, value; };
#include "rtl8851be_phy_regs.inc"
#include "rtl8851be_phy_tables.inc"

static bool supported(const struct rtl8851be_board *b) {
    return b && b->cut == 1 && b->rfe >= 1 && b->rfe <= 6;
}
static void delay(struct rtl8851be_phy *p, unsigned us) { p->io->delay_us(us); }
static uint32_t read_reg(struct rtl8851be_phy *p, unsigned reg) {
    uint32_t v = p->io->r32(p->io->base, reg);
    if (!rtl8851be_valid_reg(v)) p->failed = true;
    return v;
}
static void write_reg(struct rtl8851be_phy *p, unsigned reg, uint32_t value) {
    if (!p->failed) p->io->w32(p->io->base, reg, value);
}
static void masked(struct rtl8851be_phy *p, unsigned reg, uint32_t mask, uint32_t data) {
    uint32_t old = mask == UINT32_MAX ? 0 : read_reg(p, reg);
    write_reg(p, reg, (old & ~mask) | ((data << __builtin_ctz(mask)) & mask));
}
static void bb_set(struct rtl8851be_phy *p, unsigned reg, uint32_t mask, uint32_t value) {
    masked(p, PHY_BASE + reg, mask, value);
}
static uint32_t bb_get(struct rtl8851be_phy *p, unsigned reg, uint32_t mask) {
    return (read_reg(p, PHY_BASE + reg) & mask) >> __builtin_ctz(mask);
}
static bool bb_wait(struct rtl8851be_phy *p, unsigned reg, uint32_t mask, uint32_t value,
                    unsigned interval, unsigned tries) {
    for (unsigned n = 0; n < tries && !p->failed; ++n) {
        if (bb_get(p, reg, mask) == value && !p->failed) return true;
        delay(p, interval);
    }
    return false;
}
static void rf_set(struct rtl8851be_phy *p, unsigned reg, uint32_t mask, uint32_t value) {
    unsigned addr = reg & 255;
    if (reg & BIT(16)) {
        bb_set(p, 0xe000 + 4 * addr, mask, value);
        delay(p, 1);
        return;
    }
    if (!bb_wait(p, 0x174c, 3u << 24, 0, 1, 31)) { p->failed = true; return; }
    uint32_t v = (value << __builtin_ctz(mask)) & RF_MASK;
    if (mask != RF_MASK) {
        bb_set(p, 0x374, RF_MASK, mask);
        v |= BIT(31);
    }
    bb_set(p, 0x370, UINT32_MAX, (addr << 20) | v);
}
static uint32_t rf_get(struct rtl8851be_phy *p, unsigned reg, uint32_t mask) {
    unsigned addr = reg & 255;
    if (reg & BIT(16)) return bb_get(p, 0xe000 + 4 * addr, mask);
    if (!bb_wait(p, 0x174c, 3u << 24, 0, 1, 31)) { p->failed = true; return 0; }
    bb_set(p, 0x378, 0x7ff, addr);
    delay(p, 2);
    if (!bb_wait(p, 0x174c, BIT(26), 1, 1, 31)) { p->failed = true; return 0; }
    return bb_get(p, 0x174c, mask);
}
static bool rf_wait(struct rtl8851be_phy *p, unsigned reg, uint32_t mask, uint32_t value,
                    unsigned interval, unsigned tries) {
    for (unsigned i = 0; i < tries && !p->failed; ++i) {
        if (rf_get(p, reg, mask) == value && !p->failed) return true;
        delay(p, interval);
    }
    return false;
}
bool rtl8851be_phy_enable(const struct rtl8851be_io *io, const struct rtl8851be_board *b) {
    if (!io || !supported(b)) return false;
    struct rtl8851be_phy p = {.io = io};
    uint8_t func = io->r8(io->base, 2);
    if (func == 255) return false;
    io->w8(io->base, 2, func | 3);
    masked(&p, 0x2f0, BIT(17), 1);
    masked(&p, 0x2f0, BIT(17), 0);
    masked(&p, 0x2f0, BIT(17), 1);
    for (unsigned port = 0x80; port <= 0x81; ++port) {
        write_reg(&p, 0x270, 0x80ffc700 | port);
        unsigned i = 0;
        while (read_reg(&p, 0x270) & BIT(31)) {
            if (p.failed || ++i == 1000) return false;
            delay(&p, 50);
        }
    }
    if (p.failed) return false;
    io->w8(io->base, 0x8040, 0x0e);
    return true;
}

/* For cut B the radio table has exact headlines for RFE types 1..6;
 * its gain table uses the same RFE with a wildcard cut. Never substitute
 * another front end's radio parameters. */
static void gain_row(struct rtl8851be_phy *p, uint32_t reg, uint32_t v) {
    if ((reg & 0xffff00) != 0) return; /* 2.4 GHz, path A */
    unsigned type = reg & 255, kind = reg >> 24;
    if (kind == 0 && type <= 2) {
        uint8_t *to = type == 2 ? p->tia : p->lna + 4 * type;
        for (unsigned i = 0; i < 4 - type; ++i) to[i] = (uint8_t)(v >> (8*i));
    } else if (kind == 1) {
        if (!type) p->rpl20 = (uint8_t)v;
        if (type == 0x10) p->rpl40[0] = (uint8_t)v;
        if (type == 0x11) { p->rpl40[1] = (uint8_t)v; p->rpl40[2] = (uint8_t)(v >> 8); }
        if (type == 0x20) p->rpl80[0] = (uint8_t)v;
        if (type == 0x21 || type == 0x29) {
            unsigned k = type & 15, n = k == 1 ? 4 : 2;
            for (unsigned i = 0; i < n; ++i) p->rpl80[k+i] = (uint8_t)(v >> (8*i));
        }
    }
}
enum reg_kind { BASEBAND, GAIN, RADIO };
static bool program_table(struct rtl8851be_phy *p, const struct reg_pair *rows, unsigned n,
                          enum reg_kind kind, rtl8851be_rf_page_fn send, void *ctx) {
    uint32_t target = ((uint32_t)p->board->rfe << 16) | (kind == GAIN ? 0xff : 1u);
    bool selected = true, matched = false;
    /* Each supported cut-B radio profile has 147 digital entries, all in
     * firmware page zero (500 entries maximum per H2C page). */
    uint32_t branch = 0, words[RTL8851BE_RF_PAGE_WORDS];
    unsigned count = 0;
    for (unsigned i = 0; i < n && !p->failed; ++i) {
        uint32_t a = rows[i].reg, v = rows[i].value;
        switch (a >> 28) {
        case 15: continue;
        case 8: case 9: branch = a & 0x0fffffffu; continue;
        case 4: selected = !matched && branch == target; matched |= selected; continue;
        case 10: if (!matched) return false; selected = false; continue;
        case 11: selected = true; matched = false; continue;
        }
        if (!selected) continue;
        if (kind == GAIN) gain_row(p, a, v);
        else if (kind == RADIO) {
            rf_set(p, a, RF_MASK, v);
            if (a < 0x100) continue;
            if (count >= COUNT(words)) return false;
            words[count++] = (a << 20) | v;
        } else if (a >= 0xf9 && a <= 0xfe) {
            static const unsigned waits[] = {1,5,50,1000,5000,50000};
            delay(p, waits[a-0xf9]);
        } else if (v != 0xbabecafe) bb_set(p, a, UINT32_MAX, v);
    }
    return !p->failed && (kind != RADIO || (count == COUNT(words) && send(ctx,0,words,count)));
}
static void reset_bb(struct rtl8851be_phy *p) {
    bb_set(p, 0x1200, 0x70000000, 7);
    delay(p, 1);
    bb_set(p, 0x704, 2, 1);
    bb_set(p, 0x704, 2, 0);
    bb_set(p, 0x1200, 0x70000000, 0);
    bb_set(p, 0x704, 2, 1);
}
#include "rtl8851be_phy_coex.inc"
#include "rtl8851be_phy_rfk.inc"
#include "rtl8851be_phy_channel.inc"
#include "rtl8851be_phy_tx.inc"

static void setup_front_end(struct rtl8851be_phy *p) {
    bb_set(p,R_P0_EN_SOUND_WO_NDP,B_P0_EN_SOUND_WO_NDP,0);
    for (unsigned r = R_AX_PWR_MACID_LMT_TABLE0; r <= R_AX_PWR_MACID_LMT_TABLE127; r += 4)
        write_reg(p,r,0);
    bb_set(p,R_P0_TRSW,B_P0_TRSW_A,1);
    bb_set(p,R_P0_TRSW,B_P0_TRSW_X,0);
    bb_set(p,R_P0_TRSW,B_P0_TRSW_SO_A2,0);
    bb_set(p,R_RFE_SEL0_BASE,UINT32_MAX,0x77777777);
    bb_set(p,R_RFE_SEL32_BASE,UINT32_MAX,0x77777777);
    bb_set(p,R_RFE_E_A2,UINT32_MAX,UINT32_MAX);
    bb_set(p,R_RFE_O_SEL_A2,UINT32_MAX,0);
    bb_set(p,R_RFE_SEL0_A2,UINT32_MAX,0);
    bb_set(p,R_RFE_SEL32_A2,UINT32_MAX,0);
    for (unsigned i = 0; i < 8; ++i)
        bb_set(p,R_P0_TRSW,3u << (16 + 2*i),(i % 4) == 0 ? 1 : 2);
    if (p->board->rfe % 3 == 2) {
        for (unsigned i = 16; i <= 17; ++i) {
            bb_set(p,R_RFE_SEL0_A2+4,3u << (2*(i-16)),0);
            bb_set(p,R_RFE_INV0,BIT(i),i == 16);
            bb_set(p,R_RFE_SEL0_BASE+8,15u << (4*(i-16)),RFE_SEL0_SRC_ANTSEL_0);
        }
        p->io->w8(p->io->base,R_AX_GPIO16_23_FUNC_SEL,0x88);
    }
    masked(p,R_AX_PWR_NORM_FORCE1,B_AX_FORCE_NTX_VALUE,0);
    masked(p,R_AX_PWR_NORM_FORCE1,B_AX_FORCE_NTX_EN,1);
    p->offset_base = (int8_t)bb_get(p,R_P0_RPL1,255);
    p->rssi_base = (int8_t)bb_get(p,R_P1_RPL1,255);
    if (p->board->crystal != 255) {
        masked(p,R_AX_XTAL_ON_CTRL3,B_AX_XTAL_SC_XO_A_BLOCK_MASK,p->board->crystal & 127);
        masked(p,R_AX_XTAL_ON_CTRL3,B_AX_XTAL_SC_XI_A_BLOCK_MASK,p->board->crystal & 127);
    }
}
static enum rtl8851be_phy_stage program_phy(struct rtl8851be_phy *p,
                                            rtl8851be_rf_page_fn send, void *ctx) {
    const struct rtl8851be_board *b = p->board;
    if (!program_table(p,bb_regs,COUNT(bb_regs),BASEBAND,0,0)) return RTL8851BE_PHY_BASEBAND;
    write_reg(p,R_AX_PWR_UL_CTRL2,0x07763333);
    write_reg(p,R_AX_PWR_COEXT_CTRL,0x01ebf000);
    write_reg(p,R_AX_PWR_UL_CTRL0,0x0002f8ff);
    masked(p,R_AX_PWR_UL_TB_CTRL,B_AX_PWR_UL_TB_CTRL_EN,1);
    masked(p,R_AX_PWR_UL_TB_1T,B_AX_PWR_UL_TB_1T_MASK,0);
    masked(p,R_AX_PWR_UL_TB_2T,B_AX_PWR_UL_TB_2T_MASK,29);
    if (!program_table(p,gain_regs,COUNT(gain_regs),GAIN,0,0)) return RTL8851BE_PHY_BASEBAND;
    bb_set(p,R_P0_TXPW_RSTB,0xc0000000,1);
    bb_set(p,R_P0_TSSI_TRK,B_P0_TSSI_TRK_EN,1);
    reset_bb(p);
    bb_set(p,R_P0_TXPW_RSTB,0xc0000000,3);
    bb_set(p,R_P0_TSSI_TRK,B_P0_TSSI_TRK_EN,0);
    if (!program_table(p,radio_regs,COUNT(radio_regs),RADIO,send,ctx))
        return p->failed ? RTL8851BE_PHY_RADIO : RTL8851BE_PHY_H2C;
    coex_radio_masks(p);
    setup_front_end(p);
    bb_set(p,R_IOQ_IQK_DPK,3,3);
    bb_set(p,R_GNT_BT_WGT_EN,1,1);
    bb_set(p,R_P0_PATH_RST,BIT(27),1);
    bb_set(p,R_NCTL_CFG,UINT32_MAX,8);
    bool ready = false;
    for (unsigned i = 0; i <= 100 && !p->failed; ++i) {
        bb_set(p,0x8080,UINT32_MAX,4);
        delay(p,1);
        if (bb_get(p,0x8080,UINT32_MAX) == 4) { ready = true; break; }
        delay(p,10);
    }
    if (!ready || !program_table(p,nctl_regs,COUNT(nctl_regs),BASEBAND,0,0)) return RTL8851BE_PHY_NCTL;
    SEQUENCE(p,nctl_post);
    masked(p,R_AX_PWR_SWING_OTHER_CTRL0,B_AX_CFIR_BY_RATE_OFF_MASK,0x21861);
    if (!analog_calibrate(p) || !converter_calibrate(p) || !rx_dc_calibrate(p)) return RTL8851BE_PHY_CALIBRATION;
    if (b->cal.thermal_trim != 255) {
        unsigned v = b->cal.thermal_trim;
        rf_set(p,RR_TM2,RR_TM2_OFF,((v & 1) << 3) | ((v & 31) >> 1));
    }
    if (b->cal.pa_bias != 255) {
        rf_set(p,RR_BIASA,RR_BIASA_TXG,b->cal.pa_bias & 15);
        rf_set(p,RR_BIASA,RR_BIASA_TXA,b->cal.pa_bias >> 4);
    }
    rf_set(p,RR_TM,RR_TM_TRI,1);
    rf_set(p,RR_TM,RR_TM_TRI,0);
    rf_set(p,RR_TM,RR_TM_TRI,1);
    delay(p,200);
    p->lo_thermal=rf_get(p,RR_TM,RR_TM_VAL);
    static const struct rfk_op path_a[] = {
        {R_CHBW_MOD_V1,B_ANT_RX_SEG0,1},{R_FC0_BW_V1,B_ANT_RX_1RCCA_SEG0,1},
        {R_FC0_BW_V1,B_ANT_RX_1RCCA_SEG1,1},{R_RXHT_MCS_LIMIT,B_RXHT_MCS_LIMIT,0},
        {R_RXVHT_MCS_LIMIT,B_RXVHT_MCS_LIMIT,0},{R_RXHE,B_RXHE_USER_MAX,4},
        {R_RXHE,B_RXHE_MAX_NSS,0},{R_RXHE,B_RXHETB_MAX_NSS,0},
        {R_P0_TXPW_RSTB,0xc0000000,1},{R_P0_TXPW_RSTB,0xc0000000,3},{R_MAC_SEL,B_MAC_SEL_MOD,0}
    };
    apply_gain(p);
    SEQUENCE(p,path_a);
    p->ready = !p->failed;
    return p->ready ? RTL8851BE_PHY_RX_READY : RTL8851BE_PHY_CALIBRATION;
}
enum rtl8851be_phy_stage rtl8851be_phy_init(struct rtl8851be_phy *p,
        const struct rtl8851be_io *io, const struct rtl8851be_board *b,
        rtl8851be_rf_page_fn send, void *ctx) {
    if (!p || !io || !supported(b) || !send) return RTL8851BE_PHY_UNSUPPORTED;
    *p = (struct rtl8851be_phy){.io=io, .board=b};
    if (!coex_acquire(p)) { rtl8851be_phy_stop(p); return RTL8851BE_PHY_COEX; }
    enum rtl8851be_phy_stage stage = program_phy(p,send,ctx);
    if (stage != RTL8851BE_PHY_RX_READY) { rtl8851be_phy_stop(p); return stage; }
    if (!coex_release(p)) { rtl8851be_phy_stop(p); return RTL8851BE_PHY_COEX; }
    return stage;
}
