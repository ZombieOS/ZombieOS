#ifndef ZOS_RTL8821CE_PCIE_H
#define ZOS_RTL8821CE_PCIE_H
#include "rtl8821ce.h"
#include <stddef.h>

#define RTL8821CE_DMA_BYTES (256u * 1024u)
typedef void (*rtl8821ce_write16)(void *, unsigned, uint16_t);
/* Prepare with bus mastering disabled and MAC powered. The kernel retains
 * the complete coherent allocation for the lifetime of the controller. */
bool rtl8821ce_pcie_prepare(const struct rtl8821ce_io *io, rtl8821ce_write16 write16,
                            uintptr_t physical, void *memory);
bool rtl8821ce_pcie_firmware(const uint8_t *image, size_t size);
bool rtl8821ce_pcie_start(const uint8_t board[512]);
bool rtl8821ce_pcie_h2c(const uint8_t command[32]);
unsigned rtl8821ce_pcie_error(void);
void rtl8821ce_pcie_stop(void);
#endif
