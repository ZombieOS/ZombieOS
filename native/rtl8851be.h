/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ZOS_RTL8851BE_H
#define ZOS_RTL8851BE_H
#include <stdbool.h>
#include <stdint.h>

enum rtl8851be_stage {
    RTL8851BE_PCI = 1, RTL8851BE_NO_BAR, RTL8851BE_NO_SILICON,
    RTL8851BE_POWER, RTL8851BE_EFUSE, RTL8851BE_BAD_MAC,
    RTL8851BE_BOARD, RTL8851BE_STOP
};
struct rtl8851be_calibration {
    uint8_t country[2], thermal, rx_gain[5]; /* CCK, 2G OFDM, 5G low/mid/high */
    uint8_t tssi_cck[6], tssi_2g[5], tssi_5g[14];
    uint8_t tssi_trim[8], gain_comp[4], thermal_trim, pa_bias;
};
struct rtl8851be_board {
    uint8_t mac[6], rfe, crystal, channel_plan, cut, mss[2], rom, packet_memory;
    struct rtl8851be_calibration cal;
};
struct rtl8851be_io {
    void *base;
    uint8_t (*r8)(void *, unsigned);
    uint16_t (*r16)(void *, unsigned);
    uint32_t (*r32)(void *, unsigned);
    void (*w8)(void *, unsigned, uint8_t);
    void (*w16)(void *, unsigned, uint16_t);
    void (*w32)(void *, unsigned, uint32_t);
    void (*delay_us)(unsigned);
};
bool rtl8851be_valid_reg(uint32_t value);
bool rtl8851be_rom_ready(const struct rtl8851be_io *io);
/* A successful attach keeps the owned MAC powered. A failed attach must stop
 * its PCI transport before returning so power and register cleanup can run. */
typedef bool (*rtl8851be_attach_fn)(void *, const struct rtl8851be_io *, struct rtl8851be_board *);
bool rtl8851be_rom_session(const struct rtl8851be_io *, int share_mode, bool (*run)(void *), void *);
unsigned rtl8851be_open_board(const struct rtl8851be_io *, struct rtl8851be_board *,
                              rtl8851be_attach_fn attach, void *context);
unsigned rtl8851be_read_board(const struct rtl8851be_io *, struct rtl8851be_board *,
                              bool inherited_master);
#endif
