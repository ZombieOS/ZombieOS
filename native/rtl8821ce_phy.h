#ifndef ZOS_RTL8821CE_PHY_H
#define ZOS_RTL8821CE_PHY_H

#include "rtl8821ce.h"

/* Powered RTL8821CE PCIe, RAM firmware running, TX idle, BAR covering 0x2bff.
 * Both routines run on the driver thread and may sleep. Set a channel before
 * starting the RX/TX queues. A false result leaves the queues disabled by caller. */
bool rtl8821ce_phy_pcie_config(const struct rtl8821ce_io *io);
bool rtl8821ce_phy_init(const struct rtl8821ce_io *io, const uint8_t board[512]);
bool rtl8821cu_phy_init(const struct rtl8821ce_io *io, const uint8_t board[512]);
bool rtl8821ce_phy_channel(const struct rtl8821ce_io *io, const uint8_t board[512],
                          unsigned channel);

/* Called on the selected channel before the first station authentication. */
bool rtl8821ce_phy_iqk(const struct rtl8821ce_io *io,
                      bool (*send_h2c)(const uint8_t command[32]));

#endif
