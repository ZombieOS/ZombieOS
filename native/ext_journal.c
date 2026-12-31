/* One ordered transaction in a clean internal JBD2 v2 journal. After a failed
 * flush/write, leave the on-disk log for a journal-aware recovery tool. */
#include "ext_transaction.h"
#include <string.h>

#define JBD_MAGIC UINT32_C(0xc03b3998)
enum { DESCRIPTOR = 1, COMMIT = 2, SUPER_V2 = 4, RECOVER = 4 };
static uint8_t journal_super[EXT_BLOCK_MAX], old_super[EXT_BLOCK_MAX];
static uint8_t scratch[EXT_BLOCK_MAX], descriptor[EXT_BLOCK_MAX];

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static void put_be32(uint8_t *p, uint32_t x) {
    p[0] = x >> 24; p[1] = x >> 16; p[2] = x >> 8; p[3] = x;
}
static uint32_t crc32c(uint32_t seed, const uint8_t *p, unsigned size) {
    while (size--) {
        seed ^= *p++;
        for (unsigned i = 0; i < 8; ++i)
            seed = (seed >> 1) ^ ((0u - (seed & 1u)) & UINT32_C(0x82f63b78));
    }
    return seed;
}
static void recovery_flag(uint8_t *sb, bool enabled) {
    if (enabled) sb[96] |= RECOVER;
    else sb[96] &= (uint8_t)~RECOVER;
    if (sb[101] & 4) {
        uint32_t crc = crc32c(UINT32_MAX, sb, 1020);
        for (unsigned i = 0; i < 4; ++i) sb[1020+i] = crc >> (8*i);
    }
}
static uint32_t set_super_checksum(void) {
    put_be32(journal_super+252, 0);
    uint32_t sum = crc32c(UINT32_MAX, journal_super, 1024);
    put_be32(journal_super+252,sum);
    return sum;
}
static bool flush(void) { return zos_storage_io(2, 0, NULL); }
static bool log_write(const struct ext_transaction *t, unsigned pos, uint8_t *bytes) {
    return pos < EXT_JOURNAL_MAP && zos_ext_block_io(t, true, t->journal_map[pos], bytes);
}

bool zos_ext_journal(struct ext_transaction *t, bool probe) {
    unsigned n = t->changed_count;
    if (t->block_size < 1024 || t->block_size > EXT_BLOCK_MAX ||
        t->super_offset > t->block_size - 1024 || n > EXT_CHANGES || (!probe && !n))
        return false;
    for (unsigned i = 0; i < EXT_JOURNAL_MAP; ++i) {
        uint32_t b = t->journal_map[i];
        if (!b || b >= t->blocks || b == t->super_block) return false;
        for (unsigned j = 0; j < i; ++j) if (b == t->journal_map[j]) return false;
    }
    if (!zos_ext_block_io(t, false, t->journal_map[0], journal_super) ||
        !zos_ext_block_io(t, false, t->super_block, old_super)) return false;
    uint8_t *sb = old_super + t->super_offset;
    uint32_t features = be32(journal_super+40);
    bool csum3 = (features & 16) != 0, wide = (features & 2) != 0;
    uint32_t seed = crc32c(UINT32_MAX, journal_super+48,16);
    if (csum3) {
        uint32_t previous = be32(journal_super+252);
        if (journal_super[80] != 4 || set_super_checksum() != previous) return false;
    }
    if (be32(journal_super) != JBD_MAGIC || be32(journal_super+4) != SUPER_V2 ||
        be32(journal_super+12) != t->block_size || be32(journal_super+16) < EXT_JOURNAL_MAP ||
        be32(journal_super+20) != 1 || be32(journal_super+28) || be32(journal_super+32) ||
        be32(journal_super+36) || (features & ~19u) || be32(journal_super+44) ||
        be32(journal_super+64) != 1 || memcmp(journal_super+48, sb+104, 16) ||
        sb[56] != 0x53 || sb[57] != 0xef || (sb[96] & RECOVER)) return false;
    if (probe) return true;
    uint32_t seq = be32(journal_super+24);
    const unsigned size = t->block_size;
    uint8_t *final_super = old_super;
    memset(descriptor, 0, size);
    put_be32(descriptor, JBD_MAGIC);
    put_be32(descriptor+4, DESCRIPTOR);
    put_be32(descriptor+8, seq);
    unsigned cursor = 12;
    uint32_t seq_seed = crc32c(seed, descriptor+8,4);
    for (unsigned i = 0; i < n; ++i) {
        struct ext_block_change *change = &t->changed[i];
        if (change->block >= t->blocks) return false;
        for (unsigned j = 0; j < i; ++j) if (t->changed[j].block == change->block) return false;
        for (unsigned j = 0; j < EXT_JOURNAL_MAP; ++j)
            if (t->journal_map[j] == change->block) return false;
        unsigned flags = i ? 2 : 0;
        if (i+1 == n) flags |= 8;
        memcpy(scratch, change->data, size);
        if (change->block == t->super_block) recovery_flag(scratch+t->super_offset, true);
        if (be32(scratch) == JBD_MAGIC) { flags |= 1; memset(scratch, 0, 4); }
        put_be32(descriptor+cursor, change->block);
        put_be32(descriptor+cursor+4, flags);
        if (csum3) put_be32(descriptor+cursor+12, crc32c(seq_seed, scratch, size));
        cursor += csum3 ? 16 : wide ? 12 : 8;
        if (!i) { memcpy(descriptor+cursor, journal_super+48, 16); cursor += 16; }
        if (change->block == t->super_block) final_super = change->data;
    }
    if (csum3) put_be32(descriptor+size-4, crc32c(seed,descriptor,size));
    /* Clear stale descriptor/commit/next-header before publishing the log.
     * File data staged by the caller becomes durable at this barrier too. */
    memset(scratch, 0, size);
    if (!log_write(t, 1, scratch) || !log_write(t, n+2, scratch) ||
        !log_write(t, n+3, scratch) || !flush()) return false;
    memcpy(scratch, old_super, size);
    recovery_flag(scratch+t->super_offset, true);
    if (!zos_ext_block_io(t, true, t->super_block, scratch) || !flush()) return false;
    put_be32(journal_super+28, 1);
    if (csum3) set_super_checksum();
    if (!log_write(t, 0, journal_super) || !flush()) return false;
    if (!log_write(t, 1, descriptor)) return false;
    for (unsigned i = 0; i < n; ++i) {
        struct ext_block_change *change = &t->changed[i];
        memcpy(scratch, change->data, size);
        if (change->block == t->super_block) recovery_flag(scratch+t->super_offset, true);
        if (be32(scratch) == JBD_MAGIC) memset(scratch, 0, 4);
        if (!log_write(t, i+2, scratch)) return false;
    }
    if (!flush()) return false;
    memset(scratch, 0, size);
    put_be32(scratch, JBD_MAGIC); put_be32(scratch+4, COMMIT); put_be32(scratch+8, seq);
    if (csum3) put_be32(scratch+16,crc32c(seed,scratch,size));
    if (!log_write(t,n+2,scratch) || !flush()) return false;
    for (unsigned i = 0; i < n; ++i) {
        struct ext_block_change *change = &t->changed[i];
        memcpy(scratch, change->data, size);
        if (change->block == t->super_block) recovery_flag(scratch+t->super_offset, true);
        if (!zos_ext_block_io(t, true, change->block, scratch)) return false;
    }
    if (!flush()) return false;
    put_be32(journal_super+24, seq+1);
    put_be32(journal_super+28, 0);
    if (csum3) set_super_checksum();
    if (!log_write(t, 0, journal_super) || !flush()) return false;
    return zos_ext_block_io(t, true, t->super_block, final_super) && flush();
}
