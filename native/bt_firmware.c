/* SPDX-License-Identifier: Apache-2.0
 * Packetize the selected Realtek USB patch and configuration directly from
 * read-only firmware. The binaries in the ISO remain unmodified. */
#include <stdint.h>
#include <stddef.h>
#include <string.h>

extern uintptr_t zos_bt_asset(uint32_t index, uintptr_t *length);

static unsigned le16(const uint8_t *p) { return p[0] | (unsigned)p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | (uint32_t)le16(p + 2) << 16; }

struct bytes { const uint8_t *data; size_t len; };

static struct bytes asset(unsigned index) {
    uintptr_t length = 0;
    const uint8_t *data = (const uint8_t *)zos_bt_asset(index, &length);
    return (struct bytes){data, length};
}

static uint32_t packet(const struct bytes *chunks, unsigned count, uint32_t fragment, uintptr_t dst) {
    size_t total = 0;
    for (unsigned i = 0; i < count; ++i) total += chunks[i].len;
    if (!dst || fragment > total / 252) return 0;
    size_t skip = (size_t)fragment * 252;
    size_t length = total - skip;
    uint8_t index = fragment ? (uint8_t)(1 + (fragment - 1) % 127) : 0;
    if (length >= 252) length = 252;
    else index |= 0x80; /* Includes the empty terminator for an exact multiple. */
    uint8_t *out = (uint8_t *)dst;
    out[0] = 0x20; out[1] = 0xfc; out[2] = (uint8_t)(1 + length); out[3] = index;
    size_t written = 0;
    for (unsigned i = 0; i < count && written < length; ++i) {
        if (skip >= chunks[i].len) { skip -= chunks[i].len; continue; }
        size_t part = chunks[i].len - skip;
        if (part > length - written) part = length - written;
        __builtin_memcpy(out + 4 + written, chunks[i].data + skip, part);
        written += part;
        skip = 0;
    }
    return (uint32_t)length + 4;
}

/* linux-firmware a271878708b964934ecbc014e683f01237fd5f63, rtl_bt:
 * rtl8851bu_fw.bin has one ECO 1 snippet, followed by an empty section and
 * the project-36 trailer. rtl8851bu_config.bin links to rtl8761bu_config.bin.
 * This release has no key-dependent subimages or transport substitutions. */
static uint32_t fragment_8851(uint32_t rom, uint32_t fragment, uintptr_t dst) {
    struct bytes image = asset(2), config = asset(3);
    const uint8_t *fw = image.data, *cfg = config.data;
    size_t size = image.len, cfg_size = config.len;
    const size_t header = 40, snippet = 49701;
    if (rom != 0 || size != header + snippet + 19 || cfg_size != 6 ||
        le32(fw) != 0x54425452 || le32(fw+4) != 0x65726f43 ||
        le32(fw+8) != 0x0134b244 || le32(fw+12) != 0x00024be8 ||
        le32(fw+16) != 2 || le32(fw+20) != 1 || le32(fw+24) != snippet+12 ||
        le32(fw+28) != 1 || le32(fw+32) != 0x0f01 || le32(fw+36) != snippet ||
        le32(fw+header+snippet) != 8 || le32(fw+header+snippet+4) != 0 ||
        fw[size-7] != 36 || le16(fw+size-6) != 1 || le32(fw+size-4) != 0x77fd0451 ||
        le32(cfg) != 0x8723ab55 || le16(cfg+4) != 0) return 0;
    const struct bytes chunks[] = {{fw+header,snippet},{cfg,cfg_size}};
    return packet(chunks, 2, fragment, dst);
}

uint32_t zos_bt_fw_fragment(uint32_t chip, uint32_t rom, uint32_t fragment, uintptr_t dst) {
    if (chip == 0x8851) return fragment_8851(rom, fragment, dst);
    if (chip != 0x8821 && chip != 0x8761) return 0;
    const int bu = chip == 0x8761;
    struct bytes image = asset(bu ? 4 : 0), cfg = asset(bu ? 3 : 1);
    const uint8_t *fw = image.data, *config = cfg.data;
    size_t size = image.len, cfg_size = cfg.len;
    uint32_t version = bu ? 0xdfc6d922 : 0x75b8f098;
    uint32_t extension = bu ? 0x00010eff : 0x00010aff;
    if (!dst || (bu ? rom > 1 : rom != 1) || size < 30 || cfg_size != (bu ? 6u : 10u)) return 0;
    if (le32(fw) != 0x6c616552 || le32(fw + 4) != 0x68636574 ||
        le32(fw + 8) != version || le32(fw + size - 4) != 0x77fd0451 ||
        le32(fw + size - 8) != extension ||
        le32(config) != 0x8723ab55 || le16(config + 4) != cfg_size - 6) return 0;
    unsigned entries = le16(fw + 12);
    if (!entries || entries > (size - 22) / 8) return 0;
    for (unsigned i = 0; i < entries; i++) {
        if (le16(fw + 14 + 2 * i) != rom + 1) continue;
        size_t length = le16(fw + 14 + 2 * entries + 2 * i);
        size_t offset = le32(fw + 14 + 4 * entries + 4 * i);
        if (offset < 14 + 8 * entries || offset > size - 8 ||
            length < 4 || length > size - 8 - offset) return 0;
        const struct bytes chunks[] = {{fw+offset,length-4},{fw+8,4},{config,cfg_size}};
        return packet(chunks, 3, fragment, dst);
    }
    return 0;
}
