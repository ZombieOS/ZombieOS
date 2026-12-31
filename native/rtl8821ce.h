#ifndef ZOS_RTL8821CE_H
#define ZOS_RTL8821CE_H

#include <stdbool.h>
#include <stdint.h>

/* Host tests supply an emulated register file. The kernel supplies uncached
 * MMIO for a single verified PCI function. No DMA is needed for these steps. */
struct rtl8821ce_io {
    void *base;
    uint8_t (*read8)(void *, unsigned);
    uint32_t (*read32)(void *, unsigned);
    void (*write8)(void *, unsigned, uint8_t);
    void (*write32)(void *, unsigned, uint32_t);
    void (*wait_ms)(unsigned);
    void (*write16)(void *, unsigned, uint16_t); /* optional for the EEPROM-only transport */
};

enum rtl8821ce_result {
    RTL8821CE_OK, RTL8821CE_NO_MMIO, RTL8821CE_POWER_TIMEOUT,
    RTL8821CE_EFUSE_BUSY, RTL8821CE_EFUSE_TIMEOUT, RTL8821CE_BAD_MAP,
    RTL8821CE_BAD_BOARD, RTL8821CE_SUSPEND_TIMEOUT
};

bool rtl8821ce_power_on(const struct rtl8821ce_io *io);
bool rtl8821ce_power_off(const struct rtl8821ce_io *io);

enum rtl8821ce_result rtl8821ce_read_board(const struct rtl8821ce_io *io,
                                           uint8_t board[512]);
/* USB caller has powered the MAC using the USB-specific sequence. */
enum rtl8821ce_result rtl8821cu_read_board(const struct rtl8821ce_io *io, uint8_t board[512]);

/* Factory diagnostics for related PCI parts. Requires a powered, idle MAC.
 * The physical and logical eFuse layouts depend on the PCI device ID. */
struct rtl88_factory {
    uint8_t mac[6], cut, rfe, channel_plan;
};
enum rtl8821ce_result rtl88_read_factory(const struct rtl8821ce_io *io,
                                        uint16_t device, struct rtl88_factory *out);
#endif
