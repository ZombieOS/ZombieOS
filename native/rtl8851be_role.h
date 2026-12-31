/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ZOS_RTL8851BE_ROLE_H
#define ZOS_RTL8851BE_ROLE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A done request must complete with the firmware's matching, successful DACK.
 * A transport failure invalidates the role until the next firmware reset. */
typedef bool (*rtl8851be_role_command)(void *, const void *, size_t, bool done);
struct rtl8851be_role {
    void *context;
    rtl8851be_role_command command;
    uint8_t local[6], bssid[6], sequence;
    bool valid, associated;
};
/* Zero the role after resetting the adapter. All commands use MACID/port 0. */
bool rtl8851be_role_start(struct rtl8851be_role *, void *context,
                         rtl8851be_role_command, const uint8_t local[6]);
bool rtl8851be_role_target(struct rtl8851be_role *, const uint8_t bssid[6]);
bool rtl8851be_role_join(struct rtl8851be_role *, unsigned aid, unsigned legacy_rates,
                        unsigned channel);
bool rtl8851be_role_leave(struct rtl8851be_role *);
#endif
