#ifndef ZOS_WLAN_RADIO_H
#define ZOS_WLAN_RADIO_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* All backends provide FCS-stripped 802.11 frames to the same station.
 * A passive radio can omit the rates and transmit callbacks. */
struct wlan_radio_ops {
    bool (*ready)(void);
    bool (*channel)(unsigned);
    bool (*mac)(uint8_t mac[6]);
    bool (*link)(const uint8_t bssid[6], unsigned aid);
    bool (*rates)(uint16_t basic_mask, unsigned tx_rate);
    bool (*tx)(const uint8_t *, size_t);
    int (*rx)(uint8_t *, size_t, int *rssi);
    /* Firmware-managed station tables need the target before authentication. */
    bool (*target)(const uint8_t bssid[6], unsigned supported_rates, unsigned beacon_interval,
                   int max_dbm);
};
bool zos_wlan_select(const struct wlan_radio_ops *);
/* A removable radio takes an idle station and restores the previous PCI
 * backend on removal. Detach never calls into the departing USB device. */
bool zos_wlan_usb_select(const struct wlan_radio_ops *);
void zos_wlan_unselect(const struct wlan_radio_ops *);
/* Firmware-managed radios return Ethernet packets, perform association
 * themselves and install the station's authenticated pairwise/group keys. */
struct wlan_fullmac_ops {
    bool (*ready)(void);
    bool (*mac)(uint8_t *);
    bool (*scan)(void);
    bool (*results)(void);
    bool (*join)(const uint8_t *, const uint8_t *, unsigned, bool);
    void (*leave)(void);
    int (*associated)(const uint8_t *);
    bool (*key)(const uint8_t *, unsigned, const uint8_t *, const uint8_t *, bool);
    bool (*send)(const uint8_t *, size_t);
    int (*receive)(uint8_t *, size_t);
};
bool zos_wlan_fullmac_attach(const struct wlan_fullmac_ops *);
void zos_wlan_fullmac_detach(const struct wlan_fullmac_ops *);
void zos_wlan_fullmac_bss(const uint8_t *bssid, const uint8_t *ssid, unsigned ssid_len,
                         unsigned channel, int rssi, bool privacy, const uint8_t *ies,
                         unsigned ie_len);
#endif
