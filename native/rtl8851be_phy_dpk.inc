/* SPDX-License-Identifier: BSD-3-Clause
 * RTL8851B RF path A loopback digital predistortion, Linux v6.15
 * rtw8851b_rfk.c. Copyright (c) 2022-2023 Realtek Corporation. */
static bool dpk_tx_gain(struct rtl8851be_phy *p, unsigned dbm, bool set, unsigned *kset) {
    if (set) bb_set(p,R_TXPWRB,B_TXPWRB_VAL,dbm << 2);
    if (!nctl_shot(p,0x2919,true)) return false;
    bb_set(p,R_KIP_RPT,B_KIP_RPT_SEL,0x10);
    unsigned group = bb_get(p,R_RPT_PER,B_RPT_PER_KSET);
    if (group < 1 || group > 4) return false;
    *kset=group-1;
    return !p->failed;
}
static unsigned magnitude12(uint32_t v) {
    v &= 4095;
    return (v & 2048) ? 4096-v : v;
}
static uint32_t spectral_power(struct rtl8851be_phy *p, unsigned sample) {
    bb_set(p,R_DPK_CFG3,0xff000000,sample);
    uint32_t v = bb_get(p,R_RPT_COM,UINT32_MAX);
    unsigned i=magnitude12(v>>16), q=magnitude12(v);
    return i*i+q*q;
}
static bool dpk_agc(struct rtl8851be_phy *p, unsigned *kset) {
    unsigned dbm=17;
    if (!dpk_tx_gain(p,dbm,true,kset)) return false;
    bb_set(p,R_TPG_MOD,B_TPG_MOD_F,1);
    bb_set(p,R_TPG_SEL,UINT32_MAX,0xf9f007d0);
    for (unsigned attempt=0; attempt<6; ++attempt) {
        bb_set(p,R_UPD_CLK,B_IQK_RFC_ON,0);
        bb_set(p,R_KIP_MOD,B_KIP_MOD,rf_get(p,RR_MOD,RF_MASK));
        bb_set(p,R_UPD_CLK,B_IQK_RFC_ON,1);
        if (!nctl_shot(p,0x2a19,true)) return false;
        bb_set(p,R_KIP_RPT1,B_KIP_RPT1_SEL,0);
        if (bb_get(p,R_RPT_COM,B_PRT_COM_CORV)<170) return false;
        bb_set(p,R_KIP_RPT1,B_KIP_RPT1_SEL,9);
        if (magnitude12(bb_get(p,R_RPT_COM,B_PRT_COM_DCI))>200 ||
            magnitude12(bb_get(p,R_RPT_COM,B_PRT_COM_DCQ))>200) return false;
        bb_set(p,R_KIP_RPT1,B_KIP_RPT1_SEL,0);
        unsigned gain=bb_get(p,R_RPT_COM,B_PRT_COM_DCI);
        if (gain>0x5fc || gain<0x556) {
            if (!nctl_shot(p,0x2b19,true)) return false;
            bb_set(p,R_KIP_RPT1,B_KIP_RPT1_SEL,0);
            gain=bb_get(p,R_RPT_COM,B_PRT_COM_DCI);
            if (gain>0x5fc || gain<0x556) return false;
        }
        if (!attempt) {
            bb_set(p,R_DPD_V1,B_DPD_LBK,1);
            bb_set(p,R_RXIQC,UINT32_MAX,0x40000002);
        }
        if (!nctl_shot(p,0x2c19,true) || !dpk_tx_gain(p,0,false,kset)) return false;
        bb_set(p,R_DPK_GL,B_DPK_GL_A1,0xf078);
        bb_set(p,R_DPK_GL,B_DPK_GL_A0,0);
        bb_set(p,R_KIP_RPT1,B_KIP_RPT1_SEL,6);
        bb_set(p,R_DPK_CFG2,B_DPK_CFG2_ST,1);
        unsigned loss=bb_get(p,R_RPT_COM,B_PRT_COM_GL);
        bb_set(p,R_KIP_RPT1,0x00ff0000,6);
        bb_set(p,R_DPK_CFG2,B_DPK_CFG2_ST,0);
        bb_set(p,R_DPK_CFG3,0x00ff0000,8);
        uint32_t first=spectral_power(p,0),last=spectral_power(p,31);
        if (!first || !last) return false;
        if (first<last && loss) {
            if (dbm>=24) return false;
            dbm=dbm+2<24 ? dbm+2 : 24;
        } else if ((!loss && first>=last*8/5) || loss>=7) {
            if (dbm<=7) return false;
            dbm=dbm>10 ? dbm-3 : 7;
        } else if (!loss) {
            if (dbm>=24) return false;
            dbm=dbm+2<24 ? dbm+2 : 24;
        } else {
            bb_set(p,R_UPD_CLK,B_IQK_RFC_ON,0);
            unsigned old=rf_get(p,RR_MOD,RR_MOD_RXB);
            rf_set(p,RR_MOD,RR_MOD_RXB,old+loss>31 ? 31 : old+loss);
            bb_set(p,R_UPD_CLK,B_IQK_RFC_ON,1);
            return !p->failed;
        }
        if (!dpk_tx_gain(p,dbm,true,kset)) return false;
    }
    return false;
}
static bool dpk_measure(struct rtl8851be_phy *p) {
    bb_set(p,R_UPD_CLK,B_IQK_RFC_ON,0);
    rf_set(p,RR_RSV1,RR_RSV1_RST,0);
    rf_set(p,RR_BBDC,RF_MASK,0x03ffd);
    rf_set(p,RR_MOD,RF_MASK,0x50521);
    rf_set(p,RR_MOD_V1,RR_MOD_MASK,5);
    rf_set(p,RR_RXBB,RR_RXBB_ATTC,0);
    rf_set(p,RR_RXBB,RR_RXBB_ATTR,7);
    rf_set(p,RR_RCKD,RR_RCKD_BW,1);
    rf_set(p,RR_BTC,RR_BTC_TXBB,1);
    rf_set(p,RR_BTC,RR_BTC_RXBB,0);
    rf_set(p,RR_RXBB2,RR_RXBB2_EBW,0);
    if (!calibrate_dc_mode(p,5)) return false;
    bb_set(p,R_NCTL_RPT,UINT32_MAX,0x80);
    bb_set(p,R_KIP_SYSCFG,UINT32_MAX,0x807f030a);
    bb_set(p,R_KIP_MOD,B_KIP_MOD,rf_get(p,RR_MOD,RF_MASK));
    bb_set(p,R_DPD_CH0A,B_DPD_SEL,1);
    bb_set(p,R_UPD_CLK,B_IQK_RFC_ON,1);
    if (!nctl_shot(p,0x2819,true)) return false;
    bb_set(p,R_TXPWRB,B_TXPWRB_ON,1);
    bb_set(p,R_TXPWRB_H,B_TXPWRB_RDY,1);
    unsigned kset;
    if (!dpk_agc(p,&kset)) return false;
    bb_set(p,R_LDL_NORM,B_LDL_NORM_MA,1);
    unsigned order = bb_get(p,R_IDL_MPA,B_IDL_MD500) ? 2 :
                     bb_get(p,R_IDL_MPA,B_IDL_MD530) ? 1 : 0;
    bb_set(p,R_LDL_NORM,B_LDL_NORM_OP,order);
    bb_set(p,R_DPK_IDL,B_DPK_IDL_SEL,2-order);
    bb_set(p,R_LDL_NORM,B_LDL_NORM_PN,order ? 0 : 4);
    bb_set(p,R_MDPK_SYNC,B_MDPK_SYNC_DMAN,!order);
    bb_set(p,R_DPK_IDL,B_DPK_IDL,0);
    delay(p,1000);
    if (!nctl_shot(p,0x2d19,true)) return false;
    static const uint16_t result[] = {0x8190,0x8194,0x8198,0x81a4};
    uint32_t para=bb_get(p,result[kset],UINT32_MAX);
    p->dpk_thermal = para >> 26;
    bb_set(p,R_LOAD_COEF,B_LOAD_COEF_MDPD,1);
    bb_set(p,R_LOAD_COEF,B_LOAD_COEF_MDPD,0);
    bb_set(p,R_DPD_CH0A,B_DPD_ORDER,order==0 ? 6 : order==1 ? 2 : 0);
    bb_set(p,R_DPD_CH0A,B_DPD_MEN,BIT(kset));
    bb_set(p,result[kset],127,0x5b);
    return !p->failed && bb_get(p,result[kset],127)==0x5b &&
           bb_get(p,R_DPD_CH0A,B_DPD_MEN)==BIT(kset);
}
static bool dpk_calibrate(struct rtl8851be_phy *p) {
    static const uint16_t bb[] = {0x813c,0x8124,0xc0ec,0xc0e8,0xc0c4,0xc0d4,0xc0d8};
    static const uint32_t rf[] = {0xde,0x8f,5,0x10005};
    uint32_t keep_bb[COUNT(bb)],keep_rf[COUNT(rf)];
    for (unsigned i=0; i<COUNT(bb); ++i) keep_bb[i]=bb_get(p,bb[i],UINT32_MAX);
    for (unsigned i=0; i<COUNT(rf); ++i) keep_rf[i]=rf_get(p,rf[i],RF_MASK);
    bb_set(p,R_P0_TSSI_TRK,B_P0_TSSI_TRK_EN,1);
    bb_set(p,R_P0_AGC_CTL,B_P0_AGC_EN,0);
    rf_set(p,RR_BBDC,RR_BBDC_SEL,0);
    bb_set(p,R_ADC_FIFO,BIT(16),1);
    bb_set(p,R_ADC_FIFO,BIT(20),0);
    bb_set(p,R_ADC_FIFO,BIT(24),1);
    bb_set(p,R_ADC_FIFO,BIT(28),0);
    bb_set(p,R_UPD_CLK,UINT32_MAX,0xd801dffd);
    SEQUENCE(p,iqk_bb_afe);
    bb_set(p,R_ADC_FIFO,BIT(20),1);
    bb_set(p,R_ADC_FIFO,BIT(28),1);
    bool ok=dpk_measure(p);
    bb_set(p,R_UPD_CLK,B_IQK_RFC_ON,0);
    rf_set(p,RR_MOD,RR_MOD_MASK,3);
    bool restored=nctl_shot(p,0x3119,true);
    bb_set(p,R_UPD_CLK,B_IQK_RFC_ON,0);
    bb_set(p,R_TXPWRB,B_TXPWRB_ON,0);
    bb_set(p,R_TXPWRB_H,B_TXPWRB_RDY,0);
    for (unsigned i=0; i<COUNT(bb); ++i) bb_set(p,bb[i],UINT32_MAX,keep_bb[i]);
    for (unsigned i=0; i<COUNT(rf); ++i) rf_set(p,rf[i],RF_MASK,keep_rf[i]);
    bb_set(p,R_P0_NRBW,B_P0_NRBW_DBG,0);
    bb_set(p,R_ADC_FIFO,BIT(16),1);
    bb_set(p,R_ADC_FIFO,BIT(20),0);
    bb_set(p,R_ADC_FIFO,BIT(24),1);
    bb_set(p,R_ADC_FIFO,BIT(28),0);
    bb_set(p,R_UPD_CLK,UINT32_MAX,0);
    bb_set(p,R_P0_RXCK,B_P0_TXCK_ALL,0);
    bb_set(p,R_ADC_FIFO,BIT(16),0);
    bb_set(p,R_ADC_FIFO,BIT(24),0);
    bb_set(p,R_P0_AGC_CTL,B_P0_AGC_EN,1);
    bb_set(p,R_P0_TSSI_TRK,B_P0_TSSI_TRK_EN,0);
    bb_set(p,R_NCTL_RPT,UINT32_MAX,0);
    bb_set(p,R_KIP_SYSCFG,UINT32_MAX,0x80000000);
    bb_set(p,R_DPK_WR,BIT(18),1);
    if (!ok || !restored) bb_set(p,R_DPD_CH0A,B_DPD_MEN,0);
    return ok && restored && !p->failed;
}
