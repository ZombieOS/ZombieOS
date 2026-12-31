#ifndef ZOS_RTL8821CE_FW_H
#define ZOS_RTL8821CE_FW_H

#include <stddef.h>
#include "rtl8821ce.h"

struct rtl8821ce_fw_info {
    unsigned version, subversion;
};

enum rtl8821ce_fw_result {
    RTL8821CE_FW_INVALID, RTL8821CE_FW_NEEDS_TRANSPORT, RTL8821CE_FW_TRANSFERRED,
    RTL8821CE_FW_PAGE_TIMEOUT, RTL8821CE_FW_DMA_TIMEOUT, RTL8821CE_FW_CHECKSUM_ERROR
};

/* A transport may be supplied only once the host owns the PCIe rings, the
 * MCU is stopped and the chip is in firmware download mode. stage_page must
 * copy a complete chunk to NIC TX reserved page zero via BCNQ and confirm
 * BCN_VALID before returning true. Offset 48 follows the chipset TX header.
 * No callback means validate the image only: no register or DMA accesses. */
struct rtl8821ce_fw_transport {
    const struct rtl8821ce_io *io; /* includes BAR2's second page */
    bool (*stage_page)(void *context, const uint8_t *bytes, size_t size);
    void *context;
};

enum rtl8821ce_fw_result rtl8821ce_fw_stage(const uint8_t *image, size_t size,
    struct rtl8821ce_fw_info *info, const struct rtl8821ce_fw_transport *transport);
/* Start the shared 3081 CPU and verify its hardware-ready signature. Zero
 * means ready. The caller provides the transport-specific beacon queue. */
unsigned rtl8821c_boot_firmware(const uint8_t *image, size_t size,
                                const struct rtl8821ce_fw_transport *bus);
#endif
