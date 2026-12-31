#ifndef ZOS_RTL8821CE_MAC_H
#define ZOS_RTL8821CE_MAC_H

#include "rtl8821ce.h"

/* PCIe rings and 3081 firmware must be running before MAC setup. */
bool rtl8821ce_mac_init(const struct rtl8821ce_io *io, const uint8_t mac[6]);
bool rtl8821cu_mac_init(const struct rtl8821ce_io *io, const uint8_t mac[6], unsigned out_pipes);
/* Send the FIFO boundary and this board's radio configuration on the H2C ring. */
bool rtl8821ce_mac_fw_info(const struct rtl8821ce_io *io, const uint8_t board[512],
                           bool (*send)(const uint8_t packet[32]));
/* NULL clears the port for scanning. Set the actual AP and negotiated AID
 * only after receiving a successful association response. */
void rtl8821ce_mac_link(const struct rtl8821ce_io *io, const uint8_t bssid[6],
                        unsigned aid);
/* Apply the board's 2.4 GHz antenna routing after RF/HCI setup. */
bool rtl8821ce_mac_coexist_2g(const struct rtl8821ce_io *io, const uint8_t board[512]);

#endif
