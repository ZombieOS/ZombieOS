/* SPDX-License-Identifier: BSD-3-Clause
 * RTL8851B cut B, one path, 2.4 GHz/20 MHz, Linux v6.15 rtw8851b_rfk.c.
 * Copyright (c) 2022-2023 Realtek Corporation. */
static bool nctl_shot(struct rtl8851be_phy *p, unsigned cmd, bool dpk) {
    bb_set(p,R_NCTL_CFG,UINT32_MAX,cmd);
    bool ok = bb_wait(p,0xbff8,255,0x55,10,dpk ? 2001 : 821);
    delay(p,dpk ? 1 : 10);
    ok = ok && bb_wait(p,R_RPT_COM,0xffff,0x8000,dpk ? 1 : 10,dpk ? 2001 : 21);
    if (!dpk) delay(p,10);
    bb_set(p,R_NCTL_N1,255,0);
    return ok && !p->failed;
}
static bool iqk_shot(struct rtl8851be_phy *p, unsigned cmd, bool radio_control) {
    bb_set(p,R_UPD_CLK,B_IQK_RFC_ON,radio_control);
    bool ok = nctl_shot(p,cmd,false) && !bb_get(p,R_NCTL_RPT,B_NCTL_RPT_FLG);
    bb_set(p,R_UPD_CLK,B_IQK_RFC_ON,0);
    return ok && !p->failed;
}
static bool iqk_lo(struct rtl8851be_phy *p) {
    static const uint8_t txbb[] = {2,6,10,12,14,16,18,20,22,23};
    static const uint8_t switch_gain[] = {9,9,9,9,9,9,18,18,18,27};
    static const uint8_t addr[] = {0,4,8,12,14,16,18,20,22,23};
    rf_set(p,RR_LUTDBG,RR_LUTDBG_LOK,0);
    rf_set(p,RR_TXIG,RR_TXIG_GR0,0);
    rf_set(p,RR_TXIG,RR_TXIG_GR1,6);
    for (unsigned i = 0; i < COUNT(txbb); ++i) {
        rf_set(p,RR_TXIG,RR_TXIG_TG,txbb[i]);
        rf_set(p,RR_LUTWA,RR_LUTWA_M1,addr[i]);
        bb_set(p,R_UPD_CLK,B_IQK_RFC_ON,1);
        bb_set(p,R_KIP_IQP,B_KIP_IQP_IQSW,switch_gain[i]);
        bb_set(p,R_IQK_DIF4,B_IQK_DIF4_TXT,0x21);
        if (!nctl_shot(p,0x119,false)) return false;
        bb_set(p,R_NCTL_N1,B_NCTL_N1_CIP,0);
        bb_set(p,R_KIP_IQP,B_KIP_IQP_IQSW,switch_gain[i]);
        if (!nctl_shot(p,0x319,false)) return false;
        bb_set(p,R_NCTL_N1,B_NCTL_N1_CIP,0);
        bb_set(p,R_UPD_CLK,B_IQK_RFC_ON,0);
    }
    return !p->failed;
}
static bool iqk_measure(struct rtl8851be_phy *p) {
    SEQUENCE(p,iqk_txk_2ghz);
    if (!iqk_lo(p)) return false;
    rf_set(p,RR_TXIG,RR_TXIG_GR0,0);
    rf_set(p,RR_TXIG,RR_TXIG_GR1,6);
    rf_set(p,RR_TXIG,RR_TXIG_TG,0x10);
    bb_set(p,R_KIP_IQP,UINT32_MAX,0x12);
    bb_set(p,R_CFIR_LUT,B_CFIR_LUT_SEL,1);
    bb_set(p,R_CFIR_LUT,B_CFIR_LUT_G3,1);
    bb_set(p,R_CFIR_LUT,B_CFIR_LUT_G2,0);
    bb_set(p,R_CFIR_LUT,B_CFIR_LUT_GP,0);
    bb_set(p,R_NCTL_N1,B_NCTL_N1_CIP,0);
    bb_set(p,R_IQK_DIF4,B_IQK_DIF4_TXT,0x00b);
    if (!iqk_shot(p,0x419,false)) return false;
    bb_set(p,R_KIP_IQP,UINT32_MAX,0x12);
    if (!iqk_shot(p,0x819,false)) return false;
    bb_set(p,R_TXIQC,UINT32_MAX,0x40000000);

    rf_set(p,RR_RXBB2,RR_RXBB2_CKT,1);
    SEQUENCE(p,iqk_rxclk_others);
    rf_set(p,RR_MOD,RR_MOD_MASK,0xc);
    rf_set(p,RR_RXKPLL,RR_RXKPLL_POW,0);
    rf_set(p,RR_RXKPLL,RR_RXKPLL_POW,1);
    bb_set(p,R_ADC_FIFO,B_ADC_FIFO_RXK,0x0101);
    delay(p,10);
    bb_set(p,R_ADC_FIFO,B_ADC_FIFO_RXK,0x1111);
    static const uint16_t gain[] = {0x10e,0x116,0x28e,0x296};
    for (unsigned i = 0; i < COUNT(gain); ++i) {
        rf_set(p,RR_MOD,RR_MOD_RGM,gain[i]);
        rf_set(p,RR_RXBB,RR_RXBB_C2,(i & 1) ? 15 : 0);
        bb_set(p,R_CFIR_LUT,B_CFIR_LUT_SEL,1);
        bb_set(p,R_CFIR_LUT,B_CFIR_LUT_G3,0);
        bb_set(p,R_CFIR_LUT,B_CFIR_LUT_GP_V1,i);
        rf_set(p,RR_RXKPLL,RF_MASK,0x80013);
        delay(p,10);
        bb_set(p,R_IQK_DIF2,B_IQK_DIF2_RXPI,rf_get(p,RR_MOD,RF_MASK));
        bb_set(p,R_IQK_RXA,B_IQK_RXAGC,i);
        bb_set(p,R_IQK_DIF4,B_IQK_DIF4_RXT,0x11);
        if (!iqk_shot(p,0x719,true)) return false;
        rf_set(p,RR_RXKPLL,RR_RXKPLL_OFF,0x13);
        bb_set(p,R_IQK_DIF4,B_IQK_DIF4_RXT,0x11);
        if (!iqk_shot(p,0x619,true) || !iqk_shot(p,0xc19,true)) return false;
    }
    bb_set(p,R_RXIQC,UINT32_MAX,0x40000000);
    return !p->failed;
}
static bool iq_calibrate(struct rtl8851be_phy *p) {
    static const uint16_t bb[] = {0xc0d4,0xc0d8,0xc0c4,0xc0ec,0xc0e8};
    static const uint8_t rf[] = {0xef,0xde,0,0x1e,2,0x85,0x90,5};
    uint32_t keep_bb[COUNT(bb)], keep_rf[COUNT(rf)];
    bb_set(p,R_IQKINF,UINT32_MAX,0);
    for (unsigned i=0; i<COUNT(bb); ++i) keep_bb[i]=bb_get(p,bb[i],UINT32_MAX);
    for (unsigned i=0; i<COUNT(rf); ++i) keep_rf[i]=rf_get(p,rf[i],RF_MASK);
    SEQUENCE(p,iqk_macbb);
    rf_set(p,RR_RSV1,RR_RSV1_RST,0);
    bb_set(p,R_NCTL_RPT,UINT32_MAX,0x80);
    bb_set(p,R_KIP_SYSCFG,UINT32_MAX,0x81ff010a);
    bool ok = iqk_measure(p);
    bb_set(p,R_UPD_CLK,B_IQK_RFC_ON,0);
    bool restored = nctl_shot(p,0x1219,false);
    rf_set(p,RR_LUTWE,RR_LUTWE_LOK,0);
    rf_set(p,RR_LUTDBG,RR_LUTDBG_TIA,0);
    bb_set(p,R_NCTL_N1,B_NCTL_N1_CIP,0);
    bb_set(p,R_NCTL_RPT,UINT32_MAX,0);
    bb_set(p,R_KIP_SYSCFG,UINT32_MAX,0x80000000);
    SEQUENCE(p,iqk_afebb_restore);
    for (unsigned i=0; i<COUNT(bb); ++i) bb_set(p,bb[i],UINT32_MAX,keep_bb[i]);
    for (unsigned i=0; i<COUNT(rf); ++i) rf_set(p,rf[i],RF_MASK,keep_rf[i]);
    return ok && restored && !p->failed;
}
static void tssi_disable(struct rtl8851be_phy *p) {
    bb_set(p,R_P0_TSSI_AVG,B_P0_TSSI_EN,0);
    bb_set(p,R_P0_TSSI_TRK,B_P0_TSSI_OFT_EN,0);
    bb_set(p,R_P0_TSSI_TRK,B_P0_TSSI_OFT_EN,1);
    bb_set(p,R_P0_TSSI_TRK,B_P0_TSSI_OFT_EN,0);
    bb_set(p,R_P0_TSSI_MV_AVG,B_P0_TSSI_MV_CLR,1);
}
static bool populated(const uint8_t *bytes, unsigned n) {
    for (unsigned i=0; i<n; ++i) if (bytes[i] != 255) return true;
    return false;
}
bool rtl8851be_phy_tx_capable(const struct rtl8851be_phy *p) {
    if (!p || !p->ready || p->failed || !supported(p->board)) return false;
    const struct rtl8851be_calibration *c = &p->board->cal;
    return c->thermal < 64 && populated(c->tssi_cck,4) && populated(c->tssi_2g,4);
}
static bool tssi_calibrate(struct rtl8851be_phy *p, unsigned ch) {
    const struct rtl8851be_calibration *c = &p->board->cal;
    tssi_disable(p);
    SEQUENCE(p,tssi_sys);
    SEQUENCE(p,tssi_sys_a_2g);
    SEQUENCE(p,tssi_init_txpwr_a);
    SEQUENCE(p,tssi_init_txpwr_he_tb_a);
    SEQUENCE(p,tssi_dck_a);
    bb_set(p,R_P0_TMETER,B_P0_TMETER_DIS,0);
    bb_set(p,R_P0_TMETER,B_P0_TMETER_TRK,1);
    bb_set(p,R_P0_TMETER,B_P0_TMETER,c->thermal);
    bb_set(p,R_P0_RFCTM,B_P0_RFCTM_VAL,c->thermal);
    /* Negative (down) table negated, upper half traversed backwards from index 1. */
    static const uint8_t down[] = {0,0,0,0,1,1,1,2,2,2,2,3,3,3,3,3,4,4,4,4,4,5,5,5,5,5,5,6,6,6};
    static const uint8_t up[] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,3,3,3,3,4,4};
    for (unsigned i=0; i<64; i+=4) {
        uint32_t word=0;
        for (unsigned j=0; j<4; ++j) {
            unsigned n=i+j, idx=n<32 ? n : 64-n;
            if (idx>=COUNT(up)) idx=COUNT(up)-1;
            word |= (uint32_t)(n<32 ? down[idx] : up[idx]) << (8*j);
        }
        bb_set(p,R_P0_TSSI_BASE+i,UINT32_MAX,word);
    }
    bb_set(p,R_P0_RFCTM,R_P0_RFCTM_RDY,1);
    bb_set(p,R_P0_RFCTM,R_P0_RFCTM_RDY,0);
    SEQUENCE(p,tssi_dac_gain_a);
    SEQUENCE(p,tssi_slope_a_2g);
    SEQUENCE(p,tssi_align_a_2g);
    SEQUENCE(p,tssi_slope_a);
    SEQUENCE(p,tssi_track_a);
    SEQUENCE(p,tssi_mv_avg_a);
    bb_set(p,R_P0_TSSI_MV_AVG,B_P0_TSSI_MV_CLR,0);
    bb_set(p,R_P0_TSSI_AVG,B_P0_TSSI_EN,0);
    bb_set(p,R_P0_TSSI_AVG,B_P0_TSSI_EN,1);
    rf_set(p,RR_TXGA_V1,RR_TXGA_V1_TRK_EN,1);
    bb_set(p,R_P0_TSSI_TRK,B_P0_TSSI_OFT_EN,0);
    bb_set(p,R_P0_TSSI_TRK,B_P0_TSSI_RFC,3);
    bb_set(p,R_P0_TSSI_TRK,B_P0_TSSI_OFT,0xc0);
    bb_set(p,R_P0_TSSI_TRK,B_P0_TSSI_OFT_EN,0);
    bb_set(p,R_P0_TSSI_TRK,B_P0_TSSI_OFT_EN,1);
    unsigned group = ch <= 2 ? 0 : ch <= 5 ? 1 : ch <= 8 ? 2 : 3;
    int trim = populated(c->tssi_trim,COUNT(c->tssi_trim)) ? (int8_t)c->tssi_trim[ch>8] : 0;
    uint32_t cck=((int8_t)c->tssi_cck[group]+trim) & 1023;
    uint32_t ofdm=((int8_t)c->tssi_2g[group]+trim) & 1023;
    static const uint16_t regs[] = {0x5858,0x5860,0x5838,0x5840,0x5848,0x5850,0x5828,0x5830};
    for (unsigned i=0; i<COUNT(regs); ++i) {
        uint32_t value=i<2 ? cck : ofdm;
        bb_set(p,regs[i],GENMASK(21,12),value);
        if (bb_get(p,regs[i],GENMASK(21,12)) != value) return false;
    }
    return !p->failed && bb_get(p,R_P0_TSSI_AVG,B_P0_TSSI_EN) &&
           rf_get(p,RR_TXGA_V1,RR_TXGA_V1_TRK_EN);
}
#include "rtl8851be_phy_dpk.inc"

/* Release PTA for the same 30 ms Bluetooth interval as the upstream
 * per-channel RFK flow. Check the peer again before the next measurement. */
static bool preserve_bt_time(struct rtl8851be_phy *p) {
    if (!coex_release(p)) return false;
    delay(p,30000);
    return coex_acquire(p);
}
bool rtl8851be_phy_tx_calibrate(struct rtl8851be_phy *p, unsigned ch) {
    if (!rtl8851be_phy_tx_capable(p) || ch<1 || ch>11 || ch!=p->channel) return false;
    p->tx_channel=0;
    if (!coex_acquire(p)) {
        if (p->coex_on && !coex_release(p)) rtl8851be_phy_stop(p);
        return false;
    }
    unsigned i=0;
    while (!p->failed && rf_get(p,RR_MOD,RR_MOD_MASK)==2 && i++<2500) delay(p,2);
    bool ok=i<=2500 && !p->failed && rx_dc_calibrate(p) && iq_calibrate(p) &&
            preserve_bt_time(p) && tssi_calibrate(p,ch) &&
            preserve_bt_time(p) && dpk_calibrate(p);
    if (!coex_release(p) || p->failed) {
        rtl8851be_phy_stop(p);
        return false;
    }
    if (ok) p->tx_channel=ch;
    return ok;
}
bool rtl8851be_phy_tx_track(struct rtl8851be_phy *p) {
    if (!p || !p->ready || p->failed || !p->tx_channel || p->tx_channel!=p->channel) return false;
    int lo_delta=(int)bb_get(p,R_TSSI_THER,B_TSSI_THER)-(int)p->lo_thermal;
    if (lo_delta<=-8 || lo_delta>=8) {
        /* As in rtw8851b_lck_track, the synthesizer now needs AACK/LCK.
         * The caller must stop TX before doing this on a shared antenna. */
        p->tx_channel=0;
        p->ready=false;
        return false;
    }
    bb_set(p,R_KIP_RPT,B_KIP_RPT_SEL,0xf);
    int thermal=(int)bb_get(p,R_RPT_PER,B_RPT_PER_TH);
    int delta=(thermal-(int)p->dpk_thermal)*2/3;
    if (!bb_get(p,R_IDL_MPA,B_IDL_DN) && bb_get(p,R_TXAGC_BB,B_TXAGC_RF))
        bb_set(p,R_DPD_BND,0x07fc0000,0x78-delta);
    if (p->failed) p->tx_channel=0;
    return !p->failed;
}
