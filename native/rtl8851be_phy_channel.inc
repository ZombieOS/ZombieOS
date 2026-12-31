/* SPDX-License-Identifier: BSD-3-Clause
 * RTL8851B 2.4 GHz, 20 MHz passive reception. Linux v6.15 rtw8851b*.c.
 * Copyright (c) 2022-2023 Realtek Corporation. */
static int clamp_gain(int v, int low, int high) { return v < low ? low : v > high ? high : v; }
static int signed4(unsigned v) { return (int)((v & 15) ^ 8) - 8; }
static uint32_t pack4(unsigned a, unsigned b, unsigned c, unsigned d) {
    return a | (b << 8) | (c << 16) | ((uint32_t)d << 24);
}
static void apply_gain(struct rtl8851be_phy *p) {
    const struct rtl8851be_calibration *c = &p->board->cal;
    static const uint16_t lna_reg[] = {0x4678,0x4678,0x467c,0x467c,0x467c,0x467c,0x4680};
    static const uint8_t shift[] = {16,24,0,8,16,24,0};
    for (unsigned i = 0; i < 7; ++i) bb_set(p,lna_reg[i],255u << shift[i],p->lna[i]);
    bb_set(p,0x4680,0x00ff0000,p->tia[0]);
    bb_set(p,0x4680,0xff000000,p->tia[1]);
    bool comp = false, offset = false;
    for (unsigned i = 0; i < COUNT(c->gain_comp); ++i) comp |= c->gain_comp[i] != 255;
    for (unsigned i = 0; i < COUNT(c->rx_gain); ++i) offset |= c->rx_gain[i] != 255;
    if (comp) bb_set(p,R_P0_AGC_RSVD,255,(uint8_t)(4*signed4(c->gain_comp[0])));
    if (offset) {
        int ofdm = -signed4(c->rx_gain[1] >> 4), cck = -signed4(c->rx_gain[0] >> 4);
        int v = -(ofdm*4 + (p->offset_base >> 2));
        bb_set(p,R_PATH0_G_TIA1_LNA6_OP1DB_V1,B_PATH0_R_G_OFST_MASK,(uint8_t)clamp_gain(v,-128,127));
        bb_set(p,R_P0_RPL1,255,(uint8_t)clamp_gain(ofdm*16+p->offset_base,-128,127));
        bb_set(p,R_P1_RPL1,255,(uint8_t)clamp_gain(ofdm*16+p->rssi_base,-128,127));
        bb_set(p,R_RX_RPL_OFST,B_RX_RPL_OFST_CCK_MASK,(uint8_t)clamp_gain(cck*8+(p->offset_base>>1),-64,63));
    }
    for (unsigned chain = 0; chain < 2; ++chain) {
        unsigned off = chain ? R_P1_RPL1 : R_P0_RPL1;
        bb_set(p,off,0xffffff00,pack4(p->rpl20,p->rpl40[0],p->rpl40[1],0));
        bb_set(p,off+4,UINT32_MAX,pack4(p->rpl40[2],p->rpl80[0],p->rpl80[1],p->rpl80[10]));
        bb_set(p,off+8,UINT32_MAX,pack4(p->rpl80[2],p->rpl80[3],p->rpl80[4],p->rpl80[9]));
    }
}
static bool set_lo(struct rtl8851be_phy *p, uint32_t v) {
    uint32_t ldo = rf_get(p,RR_LDO,RF_MASK);
    rf_set(p,RR_LDO,RR_LDO_SEL,1);
    rf_set(p,RR_CFGCH,RF_MASK,v);
    bool ok = rf_wait(p,RR_LPF,RR_LPF_BUSY,0,1,1001);
    rf_set(p,RR_LDO,RF_MASK,ldo);
    return ok && !p->failed;
}
static bool lock_lo(struct rtl8851be_phy *p, uint32_t v) {
    if (!set_lo(p,v)) return false;
    if (!rf_get(p,RR_SYNFB,RR_SYNFB_LK)) {
        rf_set(p,RR_MMD,RR_MMD_RST_EN,1);
        rf_set(p,RR_MMD,RR_MMD_RST_SYN,0);
        rf_set(p,RR_MMD,RR_MMD_RST_SYN,1);
        rf_set(p,RR_MMD,RR_MMD_RST_EN,0);
    }
    delay(p,10);
    if (!rf_get(p,RR_SYNFB,RR_SYNFB_LK)) {
        rf_set(p,RR_LCK_TRG,RR_LCK_TRGSEL,1);
        bool ok = set_lo(p,rf_get(p,RR_CFGCH,RF_MASK));
        rf_set(p,RR_LCK_TRG,RR_LCK_TRGSEL,0);
        if (!ok) return false;
    }
    if (!rf_get(p,RR_SYNFB,RR_SYNFB_LK)) {
        rf_set(p,RR_POW,RF_MASK,rf_get(p,RR_POW,RF_MASK));
        rf_set(p,RR_SX,RF_MASK,rf_get(p,RR_SX,RF_MASK));
        rf_set(p,RR_SYNLUT,RR_SYNLUT_MOD,1);
        rf_set(p,RR_POW,RR_POW_SYN,0);
        rf_set(p,RR_POW,RR_POW_SYN,3);
        rf_set(p,RR_SYNLUT,RR_SYNLUT_MOD,0);
        rf_set(p,RR_LCK_TRG,RR_LCK_TRGSEL,1);
        bool ok = set_lo(p,rf_get(p,RR_CFGCH,RF_MASK));
        rf_set(p,RR_LCK_TRG,RR_LCK_TRGSEL,0);
        if (!ok) return false;
    }
    return !p->failed && rf_get(p,RR_SYNFB,RR_SYNFB_LK) == 1;
}
static bool tune_rf(struct rtl8851be_phy *p, unsigned ch) {
    const uint32_t volatile_bits = RR_CFGCH_POW_LCK | RR_CFGCH_TRX_AH | RR_CFGCH_BCN;
    for (unsigned k = 0; k < 2; ++k) {
        unsigned reg = k ? RR_CFGCH_V1 : RR_CFGCH;
        uint32_t v = rf_get(p,reg,RF_MASK);
        v = (v & ~(volatile_bits|RR_CFGCH_BAND1|RR_CFGCH_BAND0|RR_CFGCH_CH)) | RR_CFGCH_BW2 | ch;
        if (k) rf_set(p,reg,RF_MASK,v);
        else if (!lock_lo(p,v)) return false;
        rf_set(p,RR_LCKST,RR_LCKST_BIN,0);
        rf_set(p,RR_LCKST,RR_LCKST_BIN,1);
    }
    for (unsigned k = 0; k < 2; ++k) {
        unsigned reg = k ? RR_CFGCH_V1 : RR_CFGCH;
        uint32_t v = rf_get(p,reg,RF_MASK);
        rf_set(p,reg,RF_MASK,(v & ~(volatile_bits | RR_CFGCH_BW)) | RR_CFGCH_BW2 | RR_CFGCH_BW);
    }
    rf_set(p,RR_LUTWE2,RR_LUTWE2_RTXBW,1);
    rf_set(p,RR_LUTWA,RR_LUTWA_M2,0x12);
    rf_set(p,RR_LUTWD0,RR_LUTWD0_LB,0x1b);
    rf_set(p,RR_LUTWE2,RR_LUTWE2_RTXBW,0);
    return !p->failed && rf_get(p,RR_CFGCH,RR_CFGCH_CH) == ch &&
           rf_get(p,RR_CFGCH_V1,RR_CFGCH_CH) == ch;
}
static void set_baseband_channel(struct rtl8851be_phy *p, unsigned ch) {
    static const uint32_t barker[] = {0x1cfea,0x1d0e1,0x1d1d7,0x1d2cd,0x1d3c3,0x1d4b9,0x1d5b0,0x1d6a6,0x1d79c,0x1d892,0x1d988};
    static const uint32_t cck[] = {0x27de3,0x27f35,0x28088,0x281da,0x2832d,0x2847f,0x285d2,0x28724,0x28877,0x289c9,0x28b1c};
    bb_set(p,R_RXSCOBC,B_RXSCOBC_TH,barker[ch-1]);
    bb_set(p,R_RXSCOCCK,B_RXSCOCCK_TH,cck[ch-1]);
    bb_set(p,R_PATH0_BAND_SEL_V1,B_PATH0_BAND_SEL_MSK_V1,1);
    bb_set(p,R_FC0_BW_V1,B_FC0_BW_INV,ch == 1 ? 109 : ch <= 6 ? 108 : ch <= 10 ? 107 : 106);
    static const uint32_t fir[] = {0x3d23ff,0x29b354,0xfc1c8,0xfdb053,0xf86f9a,0xfaef92,0xfe5fcc,0xffdff5};
    for (unsigned i = 0; i < COUNT(fir); ++i) bb_set(p,R_TXFIR0+4*i,0xffffff,fir[i]);
    apply_gain(p);
    static const struct rfk_op width20[] = {
        {R_FC0_BW_V1,B_FC0_BW_SET,0},{R_CHBW_MOD_V1,B_CHBW_MOD_SBW,0},{R_CHBW_MOD_V1,B_CHBW_MOD_PRICH,0},
        {R_P0_CFCH_BW0,B_P0_CFCH_CTL,8},{R_P0_CFCH_BW0,B_P0_CFCH_EN,2},{R_P0_CFCH_BW0,B_P0_CFCH_BW0,2},
        {R_P0_CFCH_BW1,B_P0_CFCH_BW1,4},{R_DRCK,B_DRCK_MUL,15},{R_ADCMOD,B_ADCMOD_LP,10},
        {R_P0_RXCK,B_P0_RXCK_ADJ,0x92},{R_DCIM,B_DCIM_FR,2},{R_WDADC,B_WDADC_SEL,2},{R_ADDCK0D,B_ADDCK_DS,0},
        {R_RXCCA,B_RXCCA_DIS,0},{R_PD_ARBITER_OFF,B_PD_ARBITER_OFF,0},{R_UPD_CLK_ADC,B_ENABLE_CCK,1},
        {0x46e4,0x1000,0},{0x47a4,0x1000,0},{R_SEG0CSI_EN_V1,B_SEG0CSI_EN,0},
        {R_PATH0_5MDET_V1,B_PATH0_5MDET_EN,0},{R_ASSIGN_SBD_OPT_V1,B_ASSIGN_SBD_OPT_EN_V1,0}
    };
    SEQUENCE(p,width20);
    bb_set(p,R_MAC_PIN_SEL,B_CH_IDX_SEG0,ch);
    bb_set(p,R_PATH0_TX_CFR,B_PATH0_TX_CFR_LGC0,ch == 1 ? 0xf8 : 0x120);
    bb_set(p,R_PATH0_TX_CFR,B_PATH0_TX_CFR_LGC1,ch == 1 ? 0x120 : 0x3ff);
    bb_set(p,R_PATH0_TX_POLAR_CLIPPING,B_PATH0_TX_POLAR_CLIPPING_LGC0,ch == 1 ? 0 : 3);
    bb_set(p,R_PATH0_TX_POLAR_CLIPPING,B_PATH0_TX_POLAR_CLIPPING_LGC1,ch == 1 ? 3 : 7);
    reset_bb(p);
}
bool rtl8851be_phy_rx_channel(struct rtl8851be_phy *p, unsigned channel) {
    if (!p || !p->ready || p->failed || channel < 1 || channel > 11) return false;
    if (peer_calibrating(p->io)) return false;
    p->channel = p->tx_channel = 0;
    /* Caller holds scheduler TX throughout: passive 20 MHz, world channels 1..11. */
    bb_set(p,R_P0_TXPW_RSTB,B_P0_TXPW_RSTB_MANON,1);
    bb_set(p,R_P0_TSSI_TRK,B_P0_TSSI_TRK_EN,1);
    bb_set(p,R_ADC_FIFO,B_ADC_FIFO_RST,15);
    delay(p,40);
    bb_set(p,R_RXCCA,B_RXCCA_DIS,1);
    bb_set(p,R_PD_CTRL,B_PD_HIT_DIS,1);
    bb_set(p,R_S0_HW_SI_DIS,B_S0_HW_SI_DIS_W_R_TRIG,7);
    delay(p,1);
    bb_set(p,R_RSTB_ASYNC,B_RSTB_ASYNC_ALL,0);
    uint8_t mode = p->io->r8(p->io->base,R_AX_WMAC_RFMOD);
    p->io->w8(p->io->base,R_AX_WMAC_RFMOD,mode & ~B_AX_WMAC_RFMOD_MASK);
    write_reg(p,R_AX_TX_SUB_CARRIER_VALUE,0);
    uint8_t rate = p->io->r8(p->io->base,R_AX_TXRATE_CHK);
    p->io->w8(p->io->base,R_AX_TXRATE_CHK,(rate | B_AX_BAND_MODE) & ~(B_AX_CHECK_CCK_EN | B_AX_RTS_LIMIT_IN_OFDM6));
    set_baseband_channel(p,channel);
    if (!tune_rf(p,channel)) { p->ready = false; return false; }
    bb_set(p,R_ADC_FIFO,B_ADC_FIFO_RST,0);
    bb_set(p,R_P0_TXPW_RSTB,B_P0_TXPW_RSTB_MANON,0);
    bb_set(p,R_P0_TSSI_TRK,B_P0_TSSI_TRK_EN,0);
    bb_set(p,R_S0_HW_SI_DIS,B_S0_HW_SI_DIS_W_R_TRIG,0);
    bb_set(p,R_RSTB_ASYNC,B_RSTB_ASYNC_ALL,1);
    bb_set(p,R_RXCCA,B_RXCCA_DIS,0);
    bb_set(p,R_PD_CTRL,B_PD_HIT_DIS,0);
    if (!p->failed) p->channel = channel;
    return !p->failed;
}
