/* SPDX-License-Identifier: BSD-3-Clause
 * Shared RTL8851B Wi-Fi/Bluetooth antenna arbitration. Adapted from Linux
 * v6.15 rtw89/{coex,mac,rtw8851b}.c, copyright Realtek Corporation. */
static bool lte_idle(const struct rtl8851be_io *io) {
    for (unsigned n = 0; n < 1000; ++n) {
        uint8_t v = io->r8(io->base,R_AX_LTE_CTRL+3);
        if (v == 255) return false;
        if (v & BIT(5)) return true;
        io->delay_us(50);
    }
    return false;
}
static bool lte_read(const struct rtl8851be_io *io, unsigned reg, uint32_t *v) {
    if (!lte_idle(io)) return false;
    io->w32(io->base,R_AX_LTE_CTRL,0x800f0000 | reg);
    if (!lte_idle(io)) return false;
    *v = io->r32(io->base,R_AX_LTE_RDATA);
    return rtl8851be_valid_reg(*v);
}
static bool lte_write(const struct rtl8851be_io *io, unsigned reg, uint32_t v) {
    if (!lte_idle(io)) return false;
    io->w32(io->base,R_AX_LTE_WDATA,v);
    io->w32(io->base,R_AX_LTE_CTRL,0xc00f0000 | reg);
    return lte_idle(io);
}
static bool grants(const struct rtl8851be_io *io, uint32_t mode) {
    uint32_t v;
    return lte_read(io,R_AX_LTE_SW_CFG_1,&v) &&
           lte_write(io,R_AX_LTE_SW_CFG_1,(v & ~0xff00u) | mode);
}
static void change8(const struct rtl8851be_io *io, unsigned reg, unsigned clear, unsigned set) {
    io->w8(io->base,reg,(io->r8(io->base,reg) & ~clear) | set);
}
static bool scoreboard(const struct rtl8851be_io *io, uint32_t wl) {
    /* Read low bits belong to Bluetooth. Written low bits belong to WLAN.
     * Retain firmware's high bits, with the awake throughput notification. */
    uint32_t bt = io->r32(io->base,R_AX_SCOREBOARD);
    if (!rtl8851be_valid_reg(bt)) return false;
    io->w32(io->base,R_AX_SCOREBOARD,(bt & 0x7e000000u) | 0x81000000u | wl);
    io->delay_us(1000);
    return true;
}
static bool peer_calibrating(const struct rtl8851be_io *io) {
    uint32_t bt = io->r32(io->base,R_AX_SCOREBOARD);
    return !rtl8851be_valid_reg(bt) || (bt & (BIT(5) | BIT(6))) != 0;
}
static bool coex_acquire(struct rtl8851be_phy *p) {
    const struct rtl8851be_io *io = p->io;
    /* Linux waits up to 100 ms for the Bluetooth RF calibration to finish.
     * Never force a WLAN grant while a peer calibration remains active. */
    for (unsigned n = 0; peer_calibrating(io); ++n) {
        if (n >= 100) return false;
        delay(p,1000);
    }
    p->coex_on = true;
    if (!scoreboard(io,3 | BIT(11)) || peer_calibrating(io)) return false;
    change8(io,R_AX_GPIO_MUXCFG,B_AX_BTMODE_MASK,B_AX_ENBT);
    change8(io,R_AX_BT_COEX_CFG_2+1,0,B_AX_GNT_BT_POLARITY >> 8);
    change8(io,R_AX_CSR_MODE,0,B_AX_STATIS_BT_EN | B_AX_WL_ACT_MSK);
    change8(io,R_AX_CSR_MODE+2,0,B_AX_BT_CNT_RST >> 16);
    uint16_t cca = io->r16(io->base,R_AX_CCA_CFG_0);
    io->w16(io->base,R_AX_CCA_CFG_0,(cca | B_AX_BTCCA_EN) & ~B_AX_BTCCA_BRK_TXOP_EN);
    uint32_t lte;
    if (!lte_read(io,R_AX_LTE_SW_CFG_2,&lte) ||
        !lte_write(io,R_AX_LTE_SW_CFG_2,lte & B_AX_WL_RX_CTRL)) return false;
    change8(io,R_AX_TDMA_MODE,0,B_AX_RTK_BT_ENABLE);
    change8(io,R_AX_BT_COEX_CFG_5,B_AX_BT_RPT_SAMPLE_RATE_MASK,
            5u << __builtin_ctz(B_AX_BT_RPT_SAMPLE_RATE_MASK));
    change8(io,R_AX_SYS_SDIO_CTRL+3,0,4);
    io->w16(io->base,R_AX_BT_PLT,B_AX_PLT_EN);
    return grants(io,0x7700); /* S0 BT low, S0 WLAN high for RF calibration */
}
static void coex_radio_masks(struct rtl8851be_phy *p) {
    bool shared = p->board->rfe % 3 == 1;
    unsigned first = shared ? 3 : 0;
    rf_set(p,RR_WLSEL,RF_MASK,0);
    rf_set(p,RR_LUTWE,RF_MASK,BIT(17));
    for (unsigned i = 0; i < 3; ++i) {
        rf_set(p,RR_LUTWA,RF_MASK,first+i);
        rf_set(p,RR_LUTWD0,RF_MASK,i == 0 ? 0x5ff : i == 1 ? (shared ? 0x55f : 0x5ff) : 0x5df);
    }
    rf_set(p,RR_LUTWE,RF_MASK,0);
    write_reg(p,R_BTC_BREAK_TABLE,0xf0ffffff);
    masked(p,R_BTC_BT_COEX_MSK_TABLE,B_BTC_PRI_MASK_TX_RESP_V1,1);
    masked(p,R_AX_WL_PRI_MSK,B_AX_PTA_WL_PRI_MASK_BCNQ,1);
}
static bool coex_release(struct rtl8851be_phy *p) {
    const struct rtl8851be_io *io = p->io;
    io->w16(io->base,R_AX_BT_PLT,B_AX_PLT_EN | B_AX_RX_PLT_GNT_BT_RX | B_AX_RX_PLT_GNT_BT_TX |
            B_AX_TX_PLT_GNT_BT_RX | B_AX_TX_PLT_GNT_BT_TX);
    return grants(io,0) && scoreboard(io,3);
}
void rtl8851be_phy_stop(struct rtl8851be_phy *p) {
    if (!p) return;
    p->ready = false;
    if (!p->coex_on) return;
    const struct rtl8851be_io *io = p->io;
    /* Return control to the BT side first; it keeps working after WLAN
     * power-down or a stalled WLAN calibration/indirect register port. */
    change8(io,R_AX_SYS_SDIO_CTRL+3,4,0);
    grants(io,0);
    scoreboard(io,0);
    p->coex_on = false;
}
