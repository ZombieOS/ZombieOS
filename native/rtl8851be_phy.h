/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ZOS_RTL8851BE_PHY_H
#define ZOS_RTL8851BE_PHY_H
#include "rtl8851be.h"
enum { RTL8851BE_RF_PAGE_WORDS = 147 };

enum rtl8851be_phy_stage {
    RTL8851BE_PHY_UNSUPPORTED, RTL8851BE_PHY_BASEBAND, RTL8851BE_PHY_RADIO,
    RTL8851BE_PHY_H2C, RTL8851BE_PHY_NCTL, RTL8851BE_PHY_CALIBRATION,
    RTL8851BE_PHY_RX_READY, RTL8851BE_PHY_COEX
};
typedef bool (*rtl8851be_rf_page_fn)(void *ctx, unsigned page,
                                     const uint32_t *words, unsigned count);
struct rtl8851be_phy {
    const struct rtl8851be_io *io;
    const struct rtl8851be_board *board;
    uint8_t lna[7], tia[2], rpl20, rpl40[3], rpl80[11];
    int8_t offset_base, rssi_base;
    uint8_t channel, tx_channel, dpk_thermal, lo_thermal;
    bool failed, ready, coex_on;
};
/* The AX PHY window extends to BAR offset 0x1ffff. Hold normal station TX
 * throughout passive operation. The PHY manages the shared-antenna grants. */
bool rtl8851be_phy_enable(const struct rtl8851be_io *, const struct rtl8851be_board *);
enum rtl8851be_phy_stage rtl8851be_phy_init(struct rtl8851be_phy *,
    const struct rtl8851be_io *, const struct rtl8851be_board *, rtl8851be_rf_page_fn, void *);
bool rtl8851be_phy_rx_channel(struct rtl8851be_phy *, unsigned channel);
bool rtl8851be_phy_tx_capable(const struct rtl8851be_phy *);
/* Caller has applied regulatory limits and holds the station TX scheduler. */
bool rtl8851be_phy_tx_calibrate(struct rtl8851be_phy *, unsigned channel);
/* Every two seconds while associated. If false, close the station gate
 * before the next frame. A thermal excursion requires a fresh PHY attach. */
bool rtl8851be_phy_tx_track(struct rtl8851be_phy *);
void rtl8851be_phy_stop(struct rtl8851be_phy *);
#endif
