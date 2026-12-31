/* SPDX-License-Identifier: BSD-3-Clause
 * RTL8821CE firmware upload protocol from Realtek rtw88/mac.c and mac.h.
 * Copyright (c) 2018-2019 Realtek Corporation. See native/licenses/rtw88.txt.
 * A successful transfer validates all device-memory checksums. Booting
 * the WLAN CPU and establishing firmware readiness are subsequent steps.
 */
#include "rtl8821ce_fw.h"
#include "sha256.h"

enum {
    NIC_TX_PAYLOAD = 0x18780000 + 48,
    DMA_SOURCE = 0x1200, DMA_DESTINATION = 0x1204, DMA_CONTROL = 0x1208,
    CHUNK_BYTES = 4096, HEADER_BYTES = 64, CHECK_BYTES = 8
};
#define OWN UINT32_C(0x80000000)
#define CHECK_ENABLE UINT32_C(0x20000000)
#define CHECK_FAILED UINT32_C(0x08000000)
#define CHECK_RESET UINT32_C(0x02000000)
#define CHECK_CONTINUE UINT32_C(0x01000000)

struct segment {
    const uint8_t *data;
    size_t length;
    uint32_t address;
};

static uint32_t le32(const uint8_t *p) {
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool image_segments(const uint8_t *image, size_t size, struct segment segments[3]) {
    /* This release targets the 8821C CE's known v24.11 image. Authenticate
     * the complete container before offering any part to the PCI transport. */
    static const uint8_t digest[32] = {
        0x2e,0xf4,0x09,0xbc,0x41,0x85,0x49,0xfc,0xf2,0x94,0x06,0x1d,0xd0,0xca,0xe1,0xfc,
        0x22,0xfd,0x9d,0xa7,0x9b,0x60,0x52,0x49,0x50,0xb2,0x5d,0xe1,0x87,0x32,0xf3,0xf0
    };
    if (!image || size != 139472 || image[0] != 0x21 || image[1] != 0x88 ||
        image[4] != 24 || image[5] != 0 || image[6] != 11 || !(image[24] & 16)) return false;
    /* File order is data, instruction, then extended memory. Each segment's
     * terminal eight checksum bytes are included in every hardware transfer. */
    static const struct {
        unsigned address_field, size_field;
        uint32_t base;
    } layout[3] = {{32, 36, 0x00200000}, {60, 48, 0x00030000}, {56, 52, 0x00100000}};
    size_t at = HEADER_BYTES;
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t address = le32(image + layout[i].address_field) & UINT32_C(0x7fffffff);
        uint32_t length = le32(image + layout[i].size_field);
        if (address != layout[i].base || !length || size - at < CHECK_BYTES ||
            length > size - at - CHECK_BYTES) return false;
        segments[i] = (struct segment){image + at, length + CHECK_BYTES, address};
        at += segments[i].length;
    }
    if (at != size) return false;
    uint8_t actual[32];
    struct sha256 hash;
    zos_sha256_init(&hash);
    zos_sha256_update(&hash, image, size);
    zos_sha256_finish(&hash, actual);
    for (unsigned i = 0; i < 32; ++i) if (actual[i] != digest[i]) return false;
    return true;
}

static bool dma_idle(const struct rtl8821ce_io *io, uint32_t *result, unsigned *budget) {
    for (unsigned t = 0; t <= 25; ++t) {
        uint32_t value = io->read32(io->base, DMA_CONTROL);
        if (value == UINT32_MAX) return false;
        if (!(value & OWN)) { *result = value; return true; }
        if (!*budget || t == 25) break;
        --*budget;
        io->wait_ms(1);
    }
    return false;
}

static void update8(const struct rtl8821ce_io *io, unsigned reg, uint8_t mask, uint8_t value) {
    io->write8(io->base, reg, (io->read8(io->base, reg) & ~mask) | (value & mask));
}

static bool wait32(const struct rtl8821ce_io *io, unsigned reg,
                   uint32_t mask, uint32_t expected, unsigned ms) {
    for (unsigned n = 0;; ++n) {
        uint32_t value = io->read32(io->base, reg);
        if (value == UINT32_MAX) return false;
        if ((value & mask) == expected) return true;
        if (n == ms) return false;
        io->wait_ms(1);
    }
}

unsigned rtl8821c_boot_firmware(const uint8_t *image, size_t size,
                                const struct rtl8821ce_fw_transport *bus) {
    const struct rtl8821ce_io *io = bus->io;
    void *p = io->base;
    io->write32(p, 0x1080, io->read32(p, 0x1080) | 0x10100u);
    update8(io,3,0xd8,0xd8); update8(io,0x1103,0x0f,0x0c);
    if (io->read32(p,0x80) & (1u << 20)) {
        io->write32(p,0x80,io->read32(p,0x80) & ~(1u << 20));
        io->write32(p,0x40,io->read32(p,0x40) & ~(1u << 19));
    }
    if (!wait32(io,0x1700,1u << 29,1u << 29,100)) return 2;
    io->write32(p,0x1700,0x800f0038u);
    if (!wait32(io,0x1700,1u << 29,1u << 29,100)) return 2;
    uint32_t coex = io->read32(p,0x1708);
    update8(io,3,4,0); update8(io,0x1d,1,0);
    uint8_t priority = io->read8(p,0x10d), control = io->read8(p,0x100), beacon = io->read8(p,0x550);
    uint16_t pages = (uint16_t)io->read32(p,0x230);
    uint32_t quotas = io->read32(p,0x22c) | 0x80000000u;
    io->write8(p,0x10d,0xc0); io->write8(p,0x100,5); io->write32(p,0x1330,0x80000000u);
    io->write16(p,0x230,0x200); io->write32(p,0x22c,quotas);
    io->write8(p,0x550,(beacon & ~8u) | 0x10);
    update8(io,0x1082,1,0); update8(io,9,0x40,0);
    update8(io,0x1082,1,1); update8(io,9,0x40,0x40);
    io->write16(p,0x80,(uint16_t)((io->read32(p,0x80) & 0x3800u) | 1u));
    enum rtl8821ce_fw_result result = rtl8821ce_fw_stage(image,size,NULL,bus);
    io->write8(p,0x10d,priority); io->write8(p,0x100,control); io->write32(p,0x1330,0x80000000u);
    io->write16(p,0x230,pages); io->write32(p,0x22c,quotas); io->write8(p,0x550,beacon);
    uint16_t mcu = (uint16_t)io->read32(p,0x80);
    if (result != RTL8821CE_FW_TRANSFERRED || (mcu & 0x50) != 0x50) {
        update8(io,0x80,1,0);
        return 10 + (unsigned)result;
    }
    io->write32(p,0x210,4);
    io->write16(p,0x80,(uint16_t)((mcu | 0x4000u) & ~1u));
    update8(io,0x1d,1,1); update8(io,3,4,4);
    if (!wait32(io,0x1700,1u << 29,1u << 29,100)) return 2;
    io->write32(p,0x1704,coex); io->write32(p,0x1700,0xc00f0038u);
    return wait32(io,0x80,0xcfffu,0xc078u,250) ? 0 : 3;
}

static enum rtl8821ce_fw_result transfer(const struct rtl8821ce_fw_transport *bus,
                                         const struct segment *part, unsigned *budget) {
    const struct rtl8821ce_io *io = bus->io;
    uint32_t state;
    if (!dma_idle(io, &state, budget)) return RTL8821CE_FW_DMA_TIMEOUT;
    io->write32(io->base, DMA_CONTROL, state | CHECK_RESET);
    for (size_t at = 0; at < part->length;) {
        size_t size = part->length - at;
        if (size > CHUNK_BYTES) size = CHUNK_BYTES;
        if (!bus->stage_page(bus->context, part->data + at, size)) return RTL8821CE_FW_PAGE_TIMEOUT;
        if (!dma_idle(io, &state, budget)) return RTL8821CE_FW_DMA_TIMEOUT;
        io->write32(io->base, DMA_SOURCE, NIC_TX_PAYLOAD);
        io->write32(io->base, DMA_DESTINATION, part->address + (uint32_t)at);
        io->write32(io->base, DMA_CONTROL,
                    OWN | CHECK_ENABLE | (at ? CHECK_CONTINUE : 0) | (uint32_t)size);
        if (!dma_idle(io, &state, budget)) return RTL8821CE_FW_DMA_TIMEOUT;
        at += size;
    }
    /* The checksum flag is meaningful once the entire section is complete. */
    uint8_t ok = part->address < 0x200000 ? 0x10 : 0x40;
    uint8_t done = ok >> 1;
    uint8_t control = io->read8(io->base, 0x80);
    if (control == 0xff) return RTL8821CE_FW_DMA_TIMEOUT;
    if (state & CHECK_FAILED) {
        io->write8(io->base, 0x80, (control | done) & ~ok);
        return RTL8821CE_FW_CHECKSUM_ERROR;
    }
    io->write8(io->base, 0x80, control | done | ok);
    return RTL8821CE_FW_TRANSFERRED;
}

enum rtl8821ce_fw_result rtl8821ce_fw_stage(const uint8_t *image, size_t size,
    struct rtl8821ce_fw_info *info, const struct rtl8821ce_fw_transport *transport) {
    struct segment segments[3];
    if (info) *info = (struct rtl8821ce_fw_info){0, 0};
    if (!image_segments(image, size, segments)) return RTL8821CE_FW_INVALID;
    if (info) *info = (struct rtl8821ce_fw_info){image[4], image[6]};
    if (!transport || !transport->io || !transport->stage_page)
        return RTL8821CE_FW_NEEDS_TRANSPORT;
    unsigned wait_budget = 250;
    for (unsigned i = 0; i < 3; ++i) {
        enum rtl8821ce_fw_result result = transfer(transport, &segments[i], &wait_budget);
        if (result != RTL8821CE_FW_TRANSFERRED) return result;
    }
    return RTL8821CE_FW_TRANSFERRED;
}
