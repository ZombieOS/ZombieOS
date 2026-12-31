/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ZOS_RTL8851BE_POWER_H
#define ZOS_RTL8851BE_POWER_H
#include "rtl8851be.h"

bool rtl8851be_power_capable(const struct rtl8851be_board *);
/* With normal CMAC TX gated, set and read back 1T/20 MHz power on channel 1–11.
 * cap_dbm is the AP's maximum EIRP in dBm, or 127 when it supplies no ceiling.
 * The calibrated station may transmit only after this and radio calibration succeed. */
bool rtl8851be_power_channel(const struct rtl8851be_io *, const struct rtl8851be_board *,
                            unsigned channel, int cap_dbm);
#endif
