/* SPDX-License-Identifier: BSD-3-Clause
 * RTL8851B receive-path bring-up, Linux v6.15 rtw8851b_rfk.c.
 * Copyright (c) 2022-2023 Realtek Corporation. */
static void sequence(struct rtl8851be_phy *p, const struct rfk_op *ops, unsigned count) {
    for (unsigned i = 0; i < count && !p->failed; ++i) {
        if (!ops[i].mask) delay(p, ops[i].value);
        else if (ops[i].reg & RF_SEQUENCE) rf_set(p, ops[i].reg & ~RF_SEQUENCE, ops[i].mask, ops[i].value);
        else bb_set(p, ops[i].reg, ops[i].mask, ops[i].value);
    }
}
#define SEQUENCE(p, table) sequence(p, table, COUNT(table))

static bool analog_calibrate(struct rtl8851be_phy *p) {
    uint32_t rsv = rf_get(p, RR_RSV1, RF_MASK), lck = rf_get(p, RR_LCK_TRG, RF_MASK);
    rf_set(p, RR_MOD, RR_MOD_MASK, 3);
    rf_set(p, RR_RSV1, RF_MASK, 0);
    rf_set(p, RR_LCK_TRG, RR_LCK_ST, 0);
    bool valid = false;
    for (unsigned attempt = 0; attempt < 4 && !valid && !p->failed; ++attempt) {
        rf_set(p, RR_AACK, RF_MASK, 0x8201e);
        rf_set(p, RR_AACK, RF_MASK, 0x8201f);
        delay(p, 100);
        valid = rf_wait(p, 0xd0, BIT(16), 1, 1, 1001);
        rf_set(p, RR_VCI, RR_VCI_ON, 1);
        for (unsigned i = 0; i < 4; ++i) {
            rf_set(p, RR_VCO, RR_VCO_SEL, i);
            if (!rf_get(p, RR_IBD, RR_IBD_VAL)) valid = false;
        }
        rf_set(p, RR_VCI, RR_VCI_ON, 0);
    }
    rf_set(p, RR_RSV1, RF_MASK, rsv);
    rf_set(p, RR_LCK_TRG, RF_MASK, lck);
    if (!valid || p->failed) return false;
    rf_set(p, RR_RSV1, RR_RSV1_RST, 0);
    rf_set(p, RR_MOD, RR_MOD_MASK, 3);
    rf_set(p, RR_RCKC, RF_MASK, 0x240);
    valid = rf_wait(p, RR_RCKS, BIT(3), 1, 2, 16);
    if (valid) rf_set(p, RR_RCKC, RF_MASK, rf_get(p, RR_RCKC, RR_RCKC_CA));
    rf_set(p, RR_RSV1, RF_MASK, rsv);
    return valid && !p->failed;
}

static bool converter_calibrate(struct rtl8851be_phy *p) {
    bb_set(p, R_DRCK, B_DRCK_IDLE, 1);
    bb_set(p, R_DRCK, B_DRCK_EN, 1);
    bool ok = bb_wait(p, R_DRCK_RES, B_DRCK_POL, 1, 1, 10001);
    bb_set(p, R_DRCK, B_DRCK_EN, 0);
    if (!ok) return false;
    bb_set(p, R_DRCK_FH, B_DRCK_LAT, 1);
    delay(p, 1);
    bb_set(p, R_DRCK_FH, B_DRCK_LAT, 0);
    uint32_t resistor = bb_get(p, R_DRCK_RES, 0x7c00);
    bb_set(p, R_DRCK, B_DRCK_IDLE, 0);
    bb_set(p, R_DRCK, B_DRCK_VAL, resistor);
    SEQUENCE(p, dack_manual_off);
    rf_set(p, RR_MOD, RF_MASK, 0x337e1);
    rf_set(p, RR_RSV1, RR_RSV1_RST, 0);
    bb_set(p, R_ADDCK0, B_ADDCK0_RST, 1);
    bb_set(p, R_ADDCK0, B_ADDCK0_EN, 1);
    bb_set(p, R_ADDCK0, B_ADDCK0_EN, 0);
    delay(p, 1);
    bb_set(p, R_ADDCK0, B_ADDCK0, 1);
    ok = bb_wait(p, R_ADDCKR0, BIT(0), 1, 1, 10001);
    bb_set(p, R_ADDCK0, B_ADDCK0_RST, 0);
    if (!ok) goto done;
    bb_set(p, R_ADDCK0, B_ADDCK0, 0);
    bb_set(p, R_ADDCK0_RL, B_ADDCK0_RL1, bb_get(p, R_ADDCKR0, B_ADDCKR0_A0));
    bb_set(p, R_ADDCK0_RL, B_ADDCK0_RL0, bb_get(p, R_ADDCKR0, B_ADDCKR0_A1));
    bb_set(p, R_ADDCK0_RL, B_ADDCK0_RLS, 3);
    rf_set(p, RR_MOD, RF_MASK, 0x40001);
    SEQUENCE(p, dack_s0_1);
    bb_set(p, R_DCOF0, B_DCOF0_RST, 0);
    bb_set(p, R_DCOF0, B_DCOF0_RST, 1);
    bb_set(p, R_DCOF1, B_DCOF1_S, 1);
    ok = false;
    for (unsigned n = 0; n <= 10000 && !p->failed; ++n) {
        if (bb_get(p, R_DACK_S0P0, B_DACK_S0P0_OK) && bb_get(p, R_DACK_S0P1, B_DACK_S0P1_OK) &&
            bb_get(p, R_DACK_S0P2, B_DACK_S0P2_OK) && bb_get(p, R_DACK_S0P3, B_DACK_S0P3_OK)) {
            ok = true; break;
        }
        delay(p, 1);
    }
    SEQUENCE(p, dack_s0_2);
    if (!ok) goto done;
    bb_set(p, R_P0_NRBW, B_P0_NRBW_DBG, 1);
    uint8_t msbk[2][16];
    for (unsigned i = 0; i < 16; ++i) {
        bb_set(p, R_DCOF0, B_DCOF0_V, i);
        msbk[0][i] = (uint8_t)bb_get(p, R_DACK_S0P2, B_DACK_S0M0);
        bb_set(p, R_DCOF8, B_DCOF8_V, i);
        msbk[1][i] = (uint8_t)bb_get(p, R_DACK_S0P3, B_DACK_S0M1);
    }
    uint32_t bias[] = {bb_get(p,R_DACK_BIAS00,B_DACK_BIAS00),bb_get(p,R_DACK_BIAS01,B_DACK_BIAS01)};
    uint8_t dc[] = {(uint8_t)(24 + bb_get(p,R_DACK_DADCK00,B_DACK_DADCK00)),
                    (uint8_t)(24 + bb_get(p,R_DACK_DADCK01,B_DACK_DADCK01))};
    for (unsigned k = 0; k < 2; ++k) {
        bb_set(p, R_DCOF1, B_DCOF1_RST, 1);
        bb_set(p, R_DCOF9, B_DCOF9_RST, 1);
        for (unsigned j = 0; j < 4; ++j) {
            uint32_t word = 0;
            for (unsigned i = 0; i < 4; ++i) word |= (uint32_t)msbk[k][12-4*j+i] << (8*i);
            bb_set(p, 0xc200 + k*0x14 + j*4, UINT32_MAX, word);
        }
        bb_set(p, 0xc210 + k*0x14, UINT32_MAX, (bias[k] << 22) | ((uint32_t)dc[k] << 14));
        bb_set(p, R_DACKN0_CTL + k*0x14, B_DACKN0_EN, 1);
    }
    bb_set(p, R_P0_NRBW, B_P0_NRBW_DBG, 0);
    SEQUENCE(p, dadck_setup);
    ok = bb_wait(p, R_ADDCKR0, BIT(0), 1, 1, 10001);
    if (ok) {
        for (unsigned i = 0; i < 2; ++i) {
            bb_set(p, R_ADDCK0, B_ADDCK0_IQ, i);
            int raw = (int)bb_get(p, R_ADDCKR0, B_ADDCKR0_DC);
            int signed_dc = (raw ^ 2048) - 2048;
            bb_set(p, i ? R_DACKN1_CTL : R_DACKN0_CTL, B_DACKN0_V, (uint8_t)(128 - signed_dc*6));
        }
    }
    SEQUENCE(p, dadck_post);
done:
    rf_set(p, RR_RSV1, RR_RSV1_RST, 1);
    return ok && !p->failed;
}
static bool calibrate_dc_mode(struct rtl8851be_phy *p, unsigned mode) {
    rf_set(p, RR_DCK, RR_DCK_LV, 0);
    rf_set(p, RR_DCK, RR_DCK_LV, 1);
    bool ok = rf_wait(p, RR_DCK, BIT(8), 1, 2, 1001);
    rf_set(p, RR_DCK, RR_DCK_LV, 0);
    if (ok) {
        uint32_t i = rf_get(p, RR_DCK, RR_DCK_S1), q = rf_get(p, RR_DCK1, RR_DCK1_S1);
        rf_set(p, RR_LUTWE2, RR_LUTWE2_DIS, 1);
        rf_set(p, RR_LUTWA, RF_MASK, mode);
        rf_set(p, RR_LUTWD0, RF_MASK, (q << 4) | i);
        rf_set(p, RR_LUTWE2, RR_LUTWE2_DIS, 0);
    }
    return ok && !p->failed;
}
static bool rx_dc_calibrate(struct rtl8851be_phy *p) {
    uint32_t prev = rf_get(p, RR_RSV1, RF_MASK);
    rf_set(p, RR_RSV1, RR_RSV1_RST, 0);
    rf_set(p, RR_MOD, RR_MOD_MASK, 3);
    bool ok = calibrate_dc_mode(p,3);
    rf_set(p, RR_RSV1, RF_MASK, prev);
    return ok && !p->failed;
}
