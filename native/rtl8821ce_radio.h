#ifndef ZOS_RTL8821CE_RADIO_H
#define ZOS_RTL8821CE_RADIO_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Kernel station transport. MPDUs exclude FCS, and carry software CCMP. */
bool zos_wlan_ready(void);
bool zos_wlan_channel(unsigned channel);
bool zos_wlan_mac(uint8_t mac[6]);
bool zos_wlan_set_rates(uint16_t basic_mask, unsigned tx_rate);
bool zos_wlan_link(const uint8_t bssid[6], unsigned aid);
bool zos_wlan_tx(const uint8_t *mpdu, size_t len);
int zos_wlan_rx(uint8_t *mpdu, size_t cap, int *rssi);
#endif
