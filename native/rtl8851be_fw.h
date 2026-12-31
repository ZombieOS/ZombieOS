/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ZOS_RTL8851BE_FW_H
#define ZOS_RTL8851BE_FW_H
#include <stddef.h>
#include "rtl8851be.h"

enum rtl8851be_fw_result {
    RTL8851BE_FW_OK, RTL8851BE_FW_IMAGE, RTL8851BE_FW_CUT, RTL8851BE_FW_MSS,
    RTL8851BE_FW_NOMEM, RTL8851BE_FW_HEADER, RTL8851BE_FW_PATH,
    RTL8851BE_FW_TRANSFER, RTL8851BE_FW_CHECKSUM, RTL8851BE_FW_SECURITY,
    RTL8851BE_FW_TIMEOUT, RTL8851BE_FW_CHIP_GONE
};
typedef bool (*rtl8851be_fw_sender)(void *, const void *, size_t, bool section);
/* This exact NIC build has no alternate MSS signatures and IDMEM share mode 0. */
bool rtl8851be_fw_idmem(const struct rtl8851be_board *, uint8_t *mode);
enum rtl8851be_fw_result rtl8851be_fw_download(const struct rtl8851be_io *,
    const struct rtl8851be_board *, void *context, rtl8851be_fw_sender);
#endif
