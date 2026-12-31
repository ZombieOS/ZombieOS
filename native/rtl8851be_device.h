/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ZOS_RTL8851BE_DEVICE_H
#define ZOS_RTL8851BE_DEVICE_H
#include "rtl8851be.h"
unsigned rtl8851be_device_start(const struct rtl8851be_io *, struct rtl8851be_board *,
                                uintptr_t physical, void *memory, bool (*master)(bool));
bool rtl8851be_listening(void);
bool rtl8851be_reusable(void);
void rtl8851be_no_dma(void);
unsigned rtl8851be_progress(void);
unsigned rtl8851be_detail(void);
#endif
