/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ZOS_RTL8851BE_MAC_H
#define ZOS_RTL8851BE_MAC_H
#include "rtl8851be.h"
bool rtl8851be_mac_receive(const struct rtl8851be_io *io);
bool rtl8851be_mac_tables(const struct rtl8851be_io *io, bool secure_boot);
bool rtl8851be_mac_port(const struct rtl8851be_io *io, bool associated, unsigned beacon_interval);
bool rtl8851be_mac_quiet(const struct rtl8851be_io *io);
bool rtl8851be_mac_station(const struct rtl8851be_io *io);
#endif
