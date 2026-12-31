/* SPDX-License-Identifier: BSD-3-Clause
 * RTL8851B WLAN CPU boot sequence, based on Realtek's rtw89 mac.c (Linux v6.15).
 * Copyright 2019-2020 Realtek Corporation. See native/licenses/rtw88.txt.
 */
#include "rtl8851be.h"

enum {
    SYS_CLK = 0x08, PLATFORM = 0x88, H2C_CTRL = 0x160, C2H_CTRL = 0x164,
    H2C = 0x168, C2H = 0x16c, FW_CTRL = 0x1e0, BOOT_REASON = 0x1e6,
    UDM1 = 0x1f4, UDM2 = 0x1f8, SEC_CTRL = 0xc00,
    PLATFORM_EN = 1, CPU_EN = 2, APB_WRAP = 4, CPU_CLK = 1 << 14,
    FWDL_EN = 1, H2C_READY = 2, FWDL_READY = 4, FWDL_STATE = 0xe0,
    IDMEM_SIZE = 3 << 16, IDMEM_AX = 2 << 16
};

/* The caller owns the MAC. A successful firmware session retains the running
 * WLAN CPU. A handshake-only probe always unwinds the temporary settings. */
bool rtl8851be_rom_session(const struct rtl8851be_io *io, int share_mode,
                           bool (*run)(void *), void *context) {
    if (share_mode < -1 || share_mode > 15) return false;
    const unsigned mailboxes[] = {UDM1, UDM2, H2C_CTRL, C2H_CTRL, H2C, C2H};
    uint32_t saved[sizeof(mailboxes) / sizeof(mailboxes[0])];
    void *base = io->base;
    uint32_t platform = io->r32(base, PLATFORM);
    uint32_t clock = io->r32(base, SYS_CLK);
    uint32_t fw = io->r32(base, FW_CTRL);
    uint32_t security = io->r32(base, SEC_CTRL);
    uint16_t reason = io->r16(base, BOOT_REASON);
    if (!rtl8851be_valid_reg(platform) || !rtl8851be_valid_reg(clock) ||
        !rtl8851be_valid_reg(fw) || !rtl8851be_valid_reg(security) ||
        ((platform & CPU_EN) && !run) || reason == UINT16_MAX) return false;
    for (unsigned i = 0; i < sizeof(saved) / sizeof(saved[0]); ++i)
        saved[i] = io->r32(base, mailboxes[i]);

    /* rtw89_mac_disable_cpu_ax: reset the APB watchdog wrapper and platform
     * before letting the WLAN ROM accept a fresh download. */
    uint32_t reset_fw = fw & ~(FWDL_EN | H2C_READY | FWDL_READY);
    /* Only the owned attach path can stop a bootloader's running WLAN CPU.
     * Its old code and mailboxes cannot be resumed after a new download. */
    if (platform & CPU_EN) {
        platform &= ~CPU_EN;
        io->w32(base, PLATFORM, platform);
        uint32_t stopped = io->r32(base, PLATFORM);
        if (!rtl8851be_valid_reg(stopped) || (stopped & CPU_EN)) return false;
    }
    io->w32(base, FW_CTRL, reset_fw);
    io->w32(base, SYS_CLK, clock & ~CPU_CLK);
    io->w32(base, PLATFORM, platform & ~APB_WRAP);
    io->w32(base, PLATFORM, platform | APB_WRAP);
    io->w32(base, PLATFORM, (platform | APB_WRAP) & ~PLATFORM_EN);
    uint32_t running = platform | APB_WRAP | PLATFORM_EN;
    io->w32(base, PLATFORM, running);
    for (unsigned i = 0; i < sizeof(saved) / sizeof(saved[0]); ++i)
        io->w32(base, mailboxes[i], 0);
    io->w32(base, SYS_CLK, clock | CPU_CLK);
    io->w32(base, FW_CTRL, (reset_fw & ~FWDL_STATE) | FWDL_EN);
    io->w32(base, SEC_CTRL, (security & ~IDMEM_SIZE) | IDMEM_AX);
    io->w16(base, BOOT_REASON, reason & ~7u);
    io->w32(base, PLATFORM, running | CPU_EN);
    if (share_mode >= 0) {
        uint32_t control = io->r32(base, FW_CTRL);
        if (rtl8851be_valid_reg(control))
            io->w32(base, FW_CTRL, (control & ~0x0f000000u) |
                    ((uint32_t)share_mode << 24) | (1u << 23));
    }

    bool ready = false;
    for (unsigned i = 0; i < 4000; ++i) {
        uint32_t status = io->r32(base, FW_CTRL);
        if (!rtl8851be_valid_reg(status)) break;
        if (status & H2C_READY) { ready = true; break; }
        io->delay_us(100);
    }
    if (ready && run) {
        if (run(context)) return true;
        ready = false;
    }
    io->w32(base, PLATFORM, running);
    io->w32(base, FW_CTRL, reset_fw);
    io->w32(base, SYS_CLK, clock & ~CPU_CLK);
    io->w32(base, PLATFORM, running & ~APB_WRAP);
    io->w32(base, PLATFORM, running);
    io->w32(base, SEC_CTRL, security);
    io->w16(base, BOOT_REASON, reason);
    for (unsigned i = 0; i < sizeof(saved) / sizeof(saved[0]); ++i)
        io->w32(base, mailboxes[i], saved[i]);
    io->w32(base, FW_CTRL, fw);
    io->w32(base, SYS_CLK, clock);
    io->w32(base, PLATFORM, platform);
    return ready;
}

bool rtl8851be_rom_ready(const struct rtl8851be_io *io) {
    return rtl8851be_rom_session(io, -1, 0, 0);
}
