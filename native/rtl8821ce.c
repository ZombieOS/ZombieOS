/* SPDX-License-Identifier: BSD-3-Clause
 * Portions based on rtw88, Copyright (c) 2018-2019 Realtek Corporation.
 * License text: native/licenses/rtw88.txt.
 * RTL8821CE (PCIe) MAC power and read-only Wi-Fi eFuse access.
 * Register definitions and power sequencing from Realtek's rtw88 driver:
 * https://github.com/torvalds/linux/tree/v6.18/drivers/net/wireless/realtek/rtw88
 * These operations never start the PCI DMA engines or enable RF transmission.
 */
#include "rtl8821ce.h"

enum {
    POWER_CTRL = 0x04, POWER_REQUEST = 0x05, POWER_STATE = 0x06,
    EFUSE_CMD = 0x30, EFUSE_BANK = 0x35, EFUSE_LDO = 0x37,
    HCI_OPTION = 0x74, SYS_ID = 0xf0, MAC_CONTROL = 0x100,
    EFUSE_BYTES = 512, EFUSE_USABLE = EFUSE_BYTES - 96
};

static void update(const struct rtl8821ce_io *io, unsigned reg,
                   uint8_t mask, uint8_t value) {
    uint8_t old = io->read8(io->base, reg);
    io->write8(io->base, reg, (old & ~mask) | (value & mask));
}

static bool poll_power(const struct rtl8821ce_io *io, unsigned reg,
                       uint8_t mask, uint8_t wanted) {
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        for (unsigned t = 0; t < 25; ++t) {
            uint8_t value = io->read8(io->base, reg);
            if (value == 0xff) return false;
            if ((value & mask) == wanted) return true;
            io->wait_ms(1);
        }
        if (attempt == 0) {
            update(io, POWER_CTRL, 8, 8);
            update(io, POWER_CTRL, 8, 0);
        }
    }
    return false;
}

static bool wake_mac(const struct rtl8821ce_io *io) {
    io->write8(io->base, 0x1c, 0); /* unlock MAC system configuration */
    update(io, HCI_OPTION + 1, 1, 1);
    update(io, 0x67, 0x30, 0x30); /* PA and LNA pins use WLAN/BT mux */
    update(io, 0x4f, 6, 0);
    update(io, 0x40, 4, 4);
    update(io, 0x02, 3, 0); /* hold baseband and RF in reset */
    update(io, 0x1f, 7, 0);
    update(io, 0xef, 7, 0);

    update(io, POWER_REQUEST, 0x98, 0);
    io->write8(io->base, 0x300, 0);
    io->write8(io->base, 0x301, 0);
    update(io, POWER_REQUEST, 0x1c, 0);
    update(io, HCI_OPTION + 1, 1, 1);
    bool ready = poll_power(io, POWER_STATE, 2, 2);
    update(io, HCI_OPTION + 1, 1, 0);
    if (!ready) return false;
    update(io, POWER_STATE, 1, 1);
    update(io, POWER_REQUEST, 0x98, 0);
    update(io, POWER_REQUEST, 1, 1);
    if (!poll_power(io, POWER_REQUEST, 1, 0)) return false;
    update(io, 0x20, 8, 8);
    update(io, HCI_OPTION, 0x20, 0x20);
    update(io, 0x22, 2, 0);
    update(io, 0x62, 0xe0, 0xe0);
    update(io, 0x61, 0xe0, 0);
    update(io, 0x7c, 2, 0);
    return io->read8(io->base, MAC_CONTROL) != 0xea;
}

static bool sleep_mac(const struct rtl8821ce_io *io) {
    update(io, 0x93, 8, 0);
    io->write8(io->base, 0x1f, 0);
    update(io, 0x49, 2, 0);
    update(io, POWER_STATE, 1, 1);
    update(io, 0x02, 2, 0);
    update(io, POWER_REQUEST, 2, 2);
    if (!poll_power(io, POWER_REQUEST, 2, 0)) return false;
    update(io, 0x20, 8, 0);
    update(io, 0x67, 0x20, 0);
    update(io, POWER_REQUEST, 4, 4);
    update(io, 0x81, 0xc0, 0);
    update(io, 0x90, 2, 0);
    return true;
}

bool rtl8821ce_power_on(const struct rtl8821ce_io *io) {
    if (io->read32(io->base, SYS_ID) == UINT32_MAX) return false;
    if (io->read8(io->base, MAC_CONTROL) != 0xea) {
        /* A warm reboot can leave a previous WLAN firmware in low power.
         * Wake its control interface and cycle the MAC before adopting DMA. */
        if (io->read8(io->base, 0x80) == 0x78 && io->read8(io->base, 0x81) == 0xc0)
            io->write8(io->base, 0x3d9, (io->read8(io->base, 0x3d9) ^ 0x80u) & 0x80u);
        if (!sleep_mac(io)) return false;
    }
    return wake_mac(io);
}

bool rtl8821ce_power_off(const struct rtl8821ce_io *io) {
    return sleep_mac(io);
}

struct reader {
    const struct rtl8821ce_io *io;
    unsigned pos, wait_budget, limit;
    uint32_t control;
};

static enum rtl8821ce_result next_byte(struct reader *r, uint8_t *byte) {
    if (r->pos >= r->limit) return RTL8821CE_BAD_MAP;
    const struct rtl8821ce_io *io = r->io;
    /* Bit 31 cleared issues a read. Never write a one to that bit. */
    uint32_t command = (r->control & ~UINT32_C(0x8003ffff)) | (r->pos++ << 8);
    io->write32(io->base, EFUSE_CMD, command);
    for (unsigned t = 0; t < 20; ++t) {
        /* Most completed bytes are available within microseconds. Avoid
         * introducing an unconditional 1 ms stall for every OTP byte. */
        for (unsigned spin = 0; spin < 32; ++spin) {
            uint32_t value = io->read32(io->base, EFUSE_CMD);
            if (value == UINT32_MAX) return RTL8821CE_NO_MMIO;
            if ((value & UINT32_C(0x8003ff00)) ==
                (UINT32_C(0x80000000) | ((r->pos - 1) << 8))) {
                r->control = value;
                *byte = (uint8_t)value;
                return RTL8821CE_OK;
            }
        }
        if (!r->wait_budget) break;
        --r->wait_budget;
        io->wait_ms(1);
    }
    return RTL8821CE_EFUSE_TIMEOUT;
}

static enum rtl8821ce_result unpack(struct reader *r, uint8_t *board,
                                    unsigned size, unsigned mac) {
    while (r->pos < r->limit) {
        uint8_t header;
        enum rtl8821ce_result result = next_byte(r, &header);
        if (result) return result;
        if (header == 0xff) break;
        unsigned block = header >> 4;
        if ((header & 0x1f) == 0x0f) {
            unsigned low = header >> 5;
            result = next_byte(r, &header);
            if (result) return result;
            if (header == 0xff) break;
            block = low | ((header & 0xf0) >> 1);
        }
        for (unsigned word = 0; word < 4; ++word) {
            if (header & (1u << word)) continue;
            unsigned at = block * 8 + word * 2;
            if (at + 1 >= size) return RTL8821CE_BAD_MAP;
            result = next_byte(r, &board[at]);
            if (result) return result;
            result = next_byte(r, &board[at + 1]);
            if (result) return result;
        }
    }
    /* A nonzero, individual station MAC and Realtek EEPROM signature
     * distinguish programmed Wi-Fi calibration from an erased/wrong bank. */
    unsigned mac_bits = 0;
    for (unsigned i = 0; i < 6; ++i) mac_bits |= board[mac + i];
    return board[0] == 0x29 && board[1] == 0x81 &&
           mac_bits && !(board[mac] & 1) ? RTL8821CE_OK : RTL8821CE_BAD_BOARD;
}

static enum rtl8821ce_result read_bank(const struct rtl8821ce_io *io,
                                       unsigned limit, uint8_t *board, unsigned size,
                                       unsigned mac) {
    const uint8_t bank = io->read8(io->base, EFUSE_BANK);
    if (bank == 0xff) return RTL8821CE_NO_MMIO;
    update(io, EFUSE_BANK, 3, 0);
    enum rtl8821ce_result result = RTL8821CE_EFUSE_BUSY;
    if ((io->read8(io->base, EFUSE_BANK) & 3) == 0) {
        struct reader r = {io, 0, 500, limit, io->read32(io->base, EFUSE_CMD)};
        for (unsigned i = 0; i < size; ++i) board[i] = 0xff;
        result = r.control == UINT32_MAX ? RTL8821CE_NO_MMIO : unpack(&r, board, size, mac);
    }
    update(io, EFUSE_BANK, 3, bank);
    return result;
}

enum rtl8821ce_result rtl8821ce_read_board(const struct rtl8821ce_io *io,
                                           uint8_t board[512]) {
    uint32_t id = io->read32(io->base, SYS_ID);
    uint8_t mac = io->read8(io->base, MAC_CONTROL);
    if (id == UINT32_MAX) return RTL8821CE_NO_MMIO;

    enum rtl8821ce_result result = RTL8821CE_POWER_TIMEOUT;
    bool cold = mac == 0xea;
    if (!cold || wake_mac(io)) {
        result = RTL8821CE_EFUSE_BUSY;
        /* The programming supply must be off. Do not interrupt a write. */
        if (!(io->read8(io->base, EFUSE_LDO) & 0x80)) {
            result = read_bank(io, EFUSE_USABLE, board, EFUSE_BYTES, 0xd0);
        }
    }
    if (cold && !sleep_mac(io)) result = RTL8821CE_SUSPEND_TIMEOUT;
    return result;
}

enum rtl8821ce_result rtl8821cu_read_board(const struct rtl8821ce_io *io, uint8_t board[512]) {
    if (io->read8(io->base, EFUSE_LDO) & 0x80) return RTL8821CE_EFUSE_BUSY;
    return read_bank(io, EFUSE_USABLE, board, EFUSE_BYTES, 0x107);
}

enum rtl8821ce_result rtl88_read_factory(const struct rtl8821ce_io *io,
                                        uint16_t device, struct rtl88_factory *out) {
    bool n = device == 0xd723;
    bool ac_c = device == 0xc822 || device == 0xc82f;
    if (!n && !ac_c && device != 0xb822) return RTL8821CE_NO_MMIO;
    uint32_t id = io->read32(io->base, SYS_ID);
    if (id == UINT32_MAX || id == 0xeaeaeaeau || id == 0xdeadbeefu)
        return RTL8821CE_NO_MMIO;
    if (io->read8(io->base, MAC_CONTROL) == 0xea) return RTL8821CE_POWER_TIMEOUT;
    /* Do not change the programming supply, or borrow an active grant. The
     * 8822C's programming supply moved from EFUSE_TEST to ANAPARLDO_POW_MAC. */
    if (io->read8(io->base, ac_c ? 0x29 : EFUSE_LDO) & (ac_c ? 1u : 0x80u))
        return RTL8821CE_EFUSE_BUSY;
    uint8_t function = 0, clock = 0;
    if (n) {
        if (io->read8(io->base, 0xcf) != 0) return RTL8821CE_EFUSE_BUSY;
        function = io->read8(io->base, 3);
        clock = io->read8(io->base, 8);
        io->write8(io->base, 0xcf, 0x69);
        update(io, 3, 0x10, 0x10); /* FEN_ELDR */
        update(io, 8, 0x22, 0x22); /* LOADER_CLK_EN and ANA8M */
    }
    uint8_t board[768];
    unsigned mac = ac_c ? 0x120 : 0xd0;
    unsigned limit = n ? 512 - 97 : ac_c ? 512 - 124 : 1024 - 96;
    enum rtl8821ce_result result = read_bank(io, limit, board, n ? 512 : 768, mac);
    if (n) {
        io->write8(io->base, 0xcf, 0);
        update(io, 8, 0x22, clock);
        update(io, 3, 0x10, function);
    }
    if (result == RTL8821CE_OK) {
        for (unsigned i = 0; i < 6; ++i) out->mac[i] = board[mac + i];
        out->cut = (id >> 12) & 15;
        out->rfe = board[0xca];
        out->channel_plan = board[0xb8];
    }
    return result;
}
