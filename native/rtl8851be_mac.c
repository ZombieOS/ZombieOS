/* SPDX-License-Identifier: BSD-3-Clause
 * RTL8851B single-channel PCIe packet memory and station MAC.
 * Derived from Realtek rtw89 mac.c and rtw8851b.c (Linux v6.15).
 * Copyright 2019-2023 Realtek Corporation. See native/licenses/rtw88.txt.
 */
#include "rtl8851be_mac.h"
#include "rtl8851be_mac_regs.h"

static void update(const struct rtl8851be_io *io, unsigned reg, uint32_t clear, uint32_t set) {
    io->w32(io->base, reg, (io->r32(io->base, reg) & ~clear) | set);
}

static bool wait_field(const struct rtl8851be_io *io, unsigned reg, uint32_t mask, uint32_t want) {
    for (unsigned i = 0; i < 2000; ++i) {
        uint32_t value = io->r32(io->base, reg);
        if (!rtl8851be_valid_reg(value)) return false;
        if ((value & mask) == want) return true;
        io->delay_us(1);
    }
    return false;
}

static void field(const struct rtl8851be_io *io, unsigned reg, uint32_t mask, unsigned value) {
    update(io, reg, mask, (value << __builtin_ctz(mask)) & mask);
}

static uint32_t quota(unsigned lo, unsigned hi) { return lo | (hi << 16); }

static void receive_filter(const struct rtl8851be_io *io, bool station) {
    /* The AX scan path clears all three address/beacon checks. Leaving the
     * broadcast or A1 check set can hide APs outside the current address CAM. */
    uint32_t value = (3u << 24) | ((89u * 128u / 512u) << __builtin_ctz(B_AX_RX_MPDU_MAX_LEN_MASK)) |
                     B_AX_A_MC | B_AX_A_UC_CAM_MATCH | B_AX_A_BC_CAM_MATCH | B_AX_A_PWR_MGNT | B_AX_A_FTM_REQ;
    if (station) value |= B_AX_A_A1_MATCH | B_AX_A_BC | B_AX_A_BCN_CHK_EN;
    io->w32(io->base,R_AX_RX_FLTR_OPT,value);
}

/* The download workspace is replaced with the chip's normal SCC quotas.
 * WDE queue 2 is reserved. RTL8851B has no second-band queues. */
static bool packet_buffers(const struct rtl8851be_io *io) {
    const uint32_t engines = B_AX_DLE_WDE_EN | B_AX_DLE_PLE_EN;
    update(io, R_AX_DMAC_FUNC_EN, engines, 0);
    update(io, R_AX_DMAC_CLK_EN, 0, B_AX_DLE_WDE_CLK_EN | B_AX_DLE_PLE_CLK_EN | B_AX_AXIDMA_CLK_EN);
    update(io, R_AX_WDE_PKTBUF_CFG, 0x1fff3f03, 512u << 16);
    update(io, R_AX_PLE_PKTBUF_CFG, 0x1fff3f03, (496u << 16) | (4u << 8) | 1);
    io->w32(io->base, R_AX_WDE_QTA0_CFG, quota(448, 448));
    io->w32(io->base, R_AX_WDE_QTA0_CFG + 4, quota(48, 48));
    io->w32(io->base, R_AX_WDE_QTA0_CFG + 12, 0);
    io->w32(io->base, R_AX_WDE_QTA0_CFG + 16, quota(16, 16));
    static const uint8_t min_pages[] = {147,0,16,20,17,13,89,0,32,14,8};
    static const uint8_t max_pages[] = {147,0,16,20,157,13,229,0,172,14,24};
    for (unsigned i = 0; i < sizeof(min_pages); ++i)
        io->w32(io->base, R_AX_PLE_QTA0_CFG + 4*i, quota(min_pages[i], max_pages[i]));
    update(io, R_AX_DMAC_FUNC_EN, 0, engines);
    return wait_field(io, R_AX_WDE_INI_STATUS, 3, 3) && wait_field(io, R_AX_PLE_INI_STATUS, 3, 3);
}

static bool host_flow_control(const struct rtl8851be_io *io) {
    update(io, R_AX_HCI_FC_CTRL, B_AX_HCI_FC_EN | B_AX_HCI_FC_CH12_EN, 0);
    for (unsigned ch = 0; ch < 4; ++ch)
        io->w32(io->base, R_AX_ACH0_PAGE_CTRL + 4*ch, quota(5,343));
    io->w32(io->base, R_AX_ACH0_PAGE_CTRL + 32, quota(4,344));
    io->w32(io->base, R_AX_ACH0_PAGE_CTRL + 36, quota(4,344));
    io->w32(io->base, R_AX_PUB_PAGE_CTRL1, 448);
    io->w32(io->base, R_AX_PUB_PAGE_CTRL2, 448);
    io->w32(io->base, R_AX_WP_PAGE_CTRL2, 0);
    io->w32(io->base, R_AX_CH_PAGE_CTRL, quota(2,40));
    io->w32(io->base, R_AX_WP_PAGE_CTRL1, 0);
    update(io, R_AX_HCI_FC_CTRL, 0xfffu, B_AX_HCI_FC_CH12_EN | B_AX_HCI_FC_EN | (1u << 4));
    return wait_field(io, R_AX_HCI_FC_CTRL, 0xfffu, 0x19);
}

bool rtl8851be_mac_receive(const struct rtl8851be_io *io) {
    if (!io || !rtl8851be_valid_reg(io->r32(io->base,R_AX_CMAC_FUNC_EN))) return false;
    uint32_t dmac = B_AX_MAC_FUNC_EN | B_AX_DMAC_FUNC_EN | B_AX_MAC_SEC_EN | B_AX_DISPATCHER_EN |
                    B_AX_DLE_CPUIO_EN | B_AX_PKT_IN_EN | B_AX_DMAC_TBL_EN | B_AX_PKT_BUF_EN |
                    B_AX_STA_SCH_EN | B_AX_TXPKT_CTRL_EN | B_AX_WD_RLS_EN | B_AX_MPDU_PROC_EN | B_AX_DMAC_CRPRT;
    uint32_t clocks = B_AX_MAC_SEC_CLK_EN | B_AX_DISPATCHER_CLK_EN | B_AX_DLE_CPUIO_CLK_EN |
                      B_AX_PKT_IN_CLK_EN | B_AX_STA_SCH_CLK_EN | B_AX_TXPKT_CTRL_CLK_EN |
                      B_AX_WD_RLS_CLK_EN | B_AX_BBRPT_CLK_EN;
    io->w32(io->base, R_AX_DMAC_FUNC_EN, dmac);
    io->w32(io->base, R_AX_DMAC_CLK_EN, clocks);
    update(io, R_AX_CK_EN, 0, B_AX_CMAC_CKEN | B_AX_PHYINTF_CKEN | B_AX_CMAC_DMA_CKEN |
           B_AX_PTCLTOP_CKEN | B_AX_SCHEDULER_CKEN | B_AX_TMAC_CKEN | B_AX_RMAC_CKEN);
    /* Passive scan listens for AP beacons. Disable the hardware transmit
     * gate, including automatic ACKs, until transmit calibration is ready. */
    update(io, R_AX_CMAC_FUNC_EN, B_AX_CMAC_TXEN | B_AX_TMAC_EN, B_AX_CMAC_EN | B_AX_CMAC_RXEN | B_AX_PHYINTF_EN |
           B_AX_CMAC_DMA_EN | B_AX_PTCLTOP_EN | B_AX_SCHEDULER_EN | B_AX_RMAC_EN | B_AX_CMAC_CRPRT);
    update(io, R_AX_SPS_DIG_ON_CTRL0, 0, B_AX_OCP_L1_MASK);
    if (!packet_buffers(io) || !host_flow_control(io)) return false;
    update(io, R_AX_SS_CTRL, 0, B_AX_SS_EN);
    if (!wait_field(io, R_AX_SS_CTRL, B_AX_SS_INIT_DONE_1, B_AX_SS_INIT_DONE_1)) return false;
    update(io, R_AX_SS_CTRL, B_AX_SS_NONEMPTY_SS2FINFO_EN, B_AX_SS_WARM_INIT_FLG);
    update(io, R_AX_ADDR_CAM_CTRL, 0, (0x7fu << 16) | B_AX_ADDR_CAM_EN | B_AX_ADDR_CAM_CLR);
    if (!wait_field(io, R_AX_ADDR_CAM_CTRL, B_AX_ADDR_CAM_CLR, 0)) return false;
    field(io, R_AX_RESPBA_CAM_CTRL, B_AX_BACAM_RST_MASK, S_AX_BACAM_RST_ALL);
    if (!wait_field(io,R_AX_RESPBA_CAM_CTRL,B_AX_BACAM_RST_MASK,0)) return false;
    update(io,R_AX_RESPBA_CAM_CTRL,0,B_AX_SSN_SEL);
    field(io,R_AX_DLK_PROTECT_CTL,B_AX_RX_DLK_DATA_TIME_MASK,15);
    field(io,R_AX_DLK_PROTECT_CTL,B_AX_RX_DLK_CCA_TIME_MASK,32);
    update(io,R_AX_RXDMA_CTRL_0,RX_FULL_MODE,0);
    /* Scheduler defaults run before PHY coexistence selects PTA ownership.
     * Subsequent station activation must preserve the shared-antenna grant. */
    update(io,R_AX_CCA_CFG_0,B_AX_BTCCA_EN,0);
    io->w32(io->base, R_AX_ACTION_FWD0, TRXCFG_MPDU_PROC_ACT_FRWD);
    io->w32(io->base, R_AX_TF_FWD, TRXCFG_MPDU_PROC_TF_FRWD);
    io->w32(io->base, R_AX_CUT_AMSDU_CTRL, TRXCFG_MPDU_PROC_CUT_CTRL);
    update(io, R_AX_MPDU_PROC, 0, B_AX_APPEND_FCS | B_AX_A_ICV_ERR);
    /* Software CCMP supplies and verifies the MIC using the station's keys. */
    update(io,R_AX_SEC_ENG_CTRL,B_AX_SEC_TX_ENC | B_AX_SEC_RX_DEC | B_AX_TX_PARTIAL_MODE,0);
    field(io,R_AX_WDRLS_CFG,B_AX_WDRLS_MODE_MASK,0);
    update(io,R_AX_RLSRPT0_CFG0,0,B_AX_RLSRPT0_FLTR_MAP_MASK);
    field(io,R_AX_RLSRPT0_CFG1,B_AX_RLSRPT0_AGGNUM_MASK,30);
    field(io,R_AX_RLSRPT0_CFG1,B_AX_RLSRPT0_TO_MASK,255);
    io->w32(io->base, R_AX_MGNT_FLTR, RX_FLTR_FRAME_TO_HOST);
    io->w32(io->base, R_AX_CTRL_FLTR, 0);
    io->w32(io->base, R_AX_DATA_FLTR, 0);
    receive_filter(io,false);
    io->w16(io->base, R_AX_PLCP_HDR_FLTR, B_AX_CCK_CRC_CHK | B_AX_CCK_SIG_CHK | B_AX_LSIG_PARITY_CHK_EN |
            B_AX_SIGA_CRC_CHK | B_AX_VHT_MU_SIGB_CRC_CHK | B_AX_HE_SIGB_CRC_CHK);
    io->w8(io->base, R_AX_RCR, (io->r8(io->base, R_AX_RCR) & ~B_AX_CH_EN_MASK) | 1);
    return wait_field(io, R_AX_CMAC_FUNC_EN, B_AX_CMAC_RXEN | B_AX_CMAC_TXEN, B_AX_CMAC_RXEN);
}

/* Normal AX MACID 0 table defaults. The upper aperture is PCI BAR2 +
 * 0x40000; the caller validates this mapping before starting the radio.
 * On secure-boot parts the firmware retains ownership of these tables. */
bool rtl8851be_mac_tables(const struct rtl8851be_io *io, bool secure_boot) {
    if (!io || !wait_field(io,R_AX_DMAC_FUNC_EN,B_AX_DMAC_TBL_EN,B_AX_DMAC_TBL_EN)) return false;
    if (secure_boot) return true;
    for (unsigned i=0; i<4; ++i) {
        io->w32(io->base,R_AX_FILTER_MODEL_ADDR,0x18800000u+i*4);
        io->w32(io->base,R_AX_INDIR_ACCESS_ENTRY,0);
    }
    const uint32_t words[] = {4,0x400a0004,0,0,0,0x0e43000b,0,0x000b8109};
    io->w32(io->base,R_AX_FILTER_MODEL_ADDR,0x18840000u);
    for (unsigned i=0; i<sizeof(words)/sizeof(*words); ++i)
        io->w32(io->base,R_AX_INDIR_ACCESS_ENTRY+i*4,words[i]);
    return wait_field(io,R_AX_INDIR_ACCESS_ENTRY,UINT32_MAX,words[0]) &&
           wait_field(io,R_AX_INDIR_ACCESS_ENTRY+28,UINT32_MAX,words[7]);
}

bool rtl8851be_mac_port(const struct rtl8851be_io *io, bool associated, unsigned beacon_interval) {
    if (!io || beacon_interval>65535 || !rtl8851be_valid_reg(io->r32(io->base,R_AX_PORT_CFG_P0))) return false;
    if (!beacon_interval) beacon_interval=100;
    if (io->r32(io->base,R_AX_PORT_CFG_P0) & B_AX_PORT_FUNC_EN) {
        /* Vendor port change waits one current beacon period before TSF reset. */
        unsigned previous = io->r16(io->base,R_AX_BCN_SPACE_CFG_P0);
        io->delay_us((previous+1)*1024u);
        update(io,R_AX_PORT_CFG_P0,B_AX_PORT_FUNC_EN | B_AX_BRK_SETUP,0);
        update(io,R_AX_PORT_CFG_P0,0,B_AX_TSFTR_RST);
        io->w32(io->base,R_AX_BCN_CNT_TMR_P0,0);
    }
    uint32_t infra = B_AX_TBTT_PROHIB_EN | B_AX_BRK_SETUP | B_AX_RX_BSSID_FIT_EN | B_AX_TSF_UDT_EN;
    uint32_t mask = infra | B_AX_NET_TYPE_MASK | B_AX_BCNTX_EN | B_AX_TXBCN_RPT_EN | B_AX_RXBCN_RPT_EN;
    uint32_t mode = associated ? (infra | (2u << __builtin_ctz(B_AX_NET_TYPE_MASK))) : 0;
    update(io,R_AX_PORT_CFG_P0,mask,mode);
    field(io,R_AX_BCN_SPACE_CFG_P0,B_AX_BCN_SPACE_MASK,beacon_interval);
    field(io,R_AX_TBTT_PROHIB_P0,B_AX_TBTT_SETUP_MASK,2);
    field(io,R_AX_TBTT_PROHIB_P0,B_AX_TBTT_HOLD_MASK,200);
    field(io,R_AX_BCN_AREA_P0,B_AX_BCN_MSK_AREA_MASK,0);
    field(io,R_AX_TBTTERLYINT_CFG_P0,B_AX_TBTTERLY_MASK,5);
    field(io,R_AX_TBTT_SHIFT_P0,B_AX_TBTT_SHIFT_OFST_MASK,0);
    update(io,R_AX_PORT_CFG_P0,0,B_AX_PORT_FUNC_EN);
    io->delay_us(20);
    field(io,R_AX_BCNERLYINT_CFG_P0,B_AX_BCNERLY_MASK,160);
    return wait_field(io,R_AX_PORT_CFG_P0,mask | B_AX_PORT_FUNC_EN,mode | B_AX_PORT_FUNC_EN);
}

bool rtl8851be_mac_quiet(const struct rtl8851be_io *io) {
    if (!io || !rtl8851be_valid_reg(io->r32(io->base,R_AX_CMAC_FUNC_EN))) return false;
    update(io,R_AX_CMAC_FUNC_EN,B_AX_CMAC_TXEN | B_AX_TMAC_EN,0);
    io->w32(io->base,R_AX_DATA_FLTR,0);
    receive_filter(io,false);
    return wait_field(io,R_AX_CMAC_FUNC_EN,B_AX_CMAC_TXEN | B_AX_TMAC_EN,0) &&
           wait_field(io,R_AX_PTCL_TX_CTN_SEL,B_AX_PTCL_TX_ON_STAT,0);
}

bool rtl8851be_mac_station(const struct rtl8851be_io *io) {
    if (!io || !wait_field(io,R_AX_SS_CTRL,B_AX_SS_INIT_DONE_1,B_AX_SS_INIT_DONE_1) ||
        !wait_field(io,R_AX_CMAC_FUNC_EN,B_AX_CMAC_RXEN,B_AX_CMAC_RXEN)) return false;
    field(io,R_AX_PREBKF_CFG_1,B_AX_SIFS_MACTXEN_T1_MASK,SIFS_MACTXEN_T1);
    update(io,R_AX_SCH_EXT_CTRL,0,B_AX_PORT_RST_TSF_ADV);
    field(io,R_AX_PREBKF_CFG_0,B_AX_PREBKF_TIME_MASK,SCH_PREBKF_24US);
    uint32_t cca_set = B_AX_TB_CHK_BASIC_NAV | B_AX_TB_CHK_BTCCA | B_AX_TB_CHK_EDCCA |
        B_AX_TB_CHK_CCA_P20 | B_AX_SIFS_CHK_BTCCA | B_AX_SIFS_CHK_CCA_P20 | B_AX_CTN_CHK_INTRA_NAV |
        B_AX_CTN_CHK_BASIC_NAV | B_AX_CTN_CHK_BTCCA | B_AX_CTN_CHK_EDCCA | B_AX_CTN_CHK_CCA_S80 |
        B_AX_CTN_CHK_CCA_S40 | B_AX_CTN_CHK_CCA_S20 | B_AX_CTN_CHK_CCA_P20;
    uint32_t cca_clear = B_AX_TB_CHK_TX_NAV | B_AX_TB_CHK_CCA_S80 | B_AX_TB_CHK_CCA_S40 |
        B_AX_TB_CHK_CCA_S20 | B_AX_SIFS_CHK_CCA_S80 | B_AX_SIFS_CHK_CCA_S40 | B_AX_SIFS_CHK_CCA_S20 |
        B_AX_CTN_CHK_TXNAV | B_AX_SIFS_CHK_EDCCA;
    update(io,R_AX_CCA_CONTROL,cca_clear,cca_set);
    update(io,R_AX_RSP_CHK_SIG,0,B_AX_RSP_CHK_TXNAV | B_AX_RSP_CHK_INTRA_NAV | B_AX_RSP_CHK_BASIC_NAV);
    update(io,R_AX_TRXPTCL_RESP_0,0,B_AX_RSP_CHK_SEC_CCA_80 | B_AX_RSP_CHK_SEC_CCA_40 |
           B_AX_RSP_CHK_SEC_CCA_20 | B_AX_RSP_CHK_BTCCA | B_AX_RSP_CHK_EDCCA | B_AX_RSP_CHK_CCA);
    update(io,R_AX_WMAC_NAV_CTL,0,B_AX_WMAC_PLCP_UP_NAV_EN | B_AX_WMAC_TF_UP_NAV_EN | B_AX_WMAC_NAV_UPPER_EN);
    field(io,R_AX_WMAC_NAV_CTL,B_AX_WMAC_NAV_UPPER_MASK,NAV_25MS);
    update(io,R_AX_RX_SR_CTRL,B_AX_SR_EN,0);
    update(io,R_AX_BSSID_SRC_CTRL,0,B_AX_PLCP_SRC_EN);
    update(io,R_AX_MAC_LOOPBACK,B_AX_MACLBK_EN,0);
    field(io,R_AX_TCR0,B_AX_TCR_UDF_THSD_MASK,TCR_UDF_THSD);
    field(io,R_AX_TXD_FIFO_CTRL,B_AX_TXDFIFO_HIGH_MCS_THRE_MASK,TXDFIFO_HIGH_MCS_THRE);
    field(io,R_AX_TXD_FIFO_CTRL,B_AX_TXDFIFO_LOW_MCS_THRE_MASK,TXDFIFO_LOW_MCS_THRE);
    field(io,R_AX_TRXPTCL_RESP_0,B_AX_WMAC_SPEC_SIFS_CCK_MASK,WMAC_SPEC_SIFS_CCK);
    field(io,R_AX_TRXPTCL_RESP_0,B_AX_WMAC_SPEC_SIFS_OFDM_MASK,WMAC_SPEC_SIFS_OFDM_52B);
    update(io,R_AX_RXTRIG_TEST_USER_2,0,B_AX_RXTRIG_FCSCHK_EN);
    update(io,R_AX_TRXPTCL_RRSR_CTL_0,B_AX_WMAC_RESP_REF_RATE_SEL,0);
    field(io,R_AX_TRXPTCL_RRSR_CTL_0,B_AX_WMAC_RESP_RSC_MASK,2);
    update(io,R_AX_TX_SUB_CARRIER_VALUE,B_AX_TXSC_20M_MASK | B_AX_TXSC_40M_MASK | B_AX_TXSC_80M_MASK,0);
    field(io,R_AX_PTCL_RRSR1,B_AX_RRSR_RATE_EN_MASK,RRSR_OFDM_CCK_EN);
    field(io,R_AX_SIFS_SETTING,B_AX_HW_CTS2SELF_PKT_LEN_TH_MASK,S_AX_CTS2S_TH_1K);
    field(io,R_AX_SIFS_SETTING,B_AX_HW_CTS2SELF_PKT_LEN_TH_TWW_MASK,S_AX_CTS2S_TH_SEC_256B);
    update(io,R_AX_SIFS_SETTING,0,B_AX_HW_CTS2SELF_EN);
    field(io,R_AX_PTCL_FSM_MON,B_AX_PTCL_TX_ARB_TO_THR_MASK,S_AX_PTCL_TO_2MS);
    update(io,R_AX_PTCL_FSM_MON,B_AX_PTCL_TX_ARB_TO_MODE,0);
    update(io,R_AX_PTCL_COMMON_SETTING_0,B_AX_PTCL_TRIGGER_SS_EN_0 | B_AX_PTCL_TRIGGER_SS_EN_1 |
           B_AX_PTCL_TRIGGER_SS_EN_UL,B_AX_CMAC_TX_MODE_0 | B_AX_CMAC_TX_MODE_1);
    field(io,R_AX_PTCLRPT_FULL_HDL,B_AX_SPE_RPT_PATH_MASK,FWD_TO_WLCPU);
    field(io,R_AX_AGG_LEN_VHT_0,B_AX_AMPDU_MAX_LEN_VHT_MASK,0x3ff80);
    io->w32(io->base,R_AX_DATA_FLTR,RX_FLTR_FRAME_TO_HOST);
    receive_filter(io,true);
    update(io,R_AX_CMAC_FUNC_EN,0,B_AX_CMAC_TXEN | B_AX_TMAC_EN);
    return wait_field(io,R_AX_CMAC_FUNC_EN,B_AX_CMAC_TXEN | B_AX_TMAC_EN,B_AX_CMAC_TXEN | B_AX_TMAC_EN);
}
