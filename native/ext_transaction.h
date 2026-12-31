#ifndef ZOS_EXT_TRANSACTION_H
#define ZOS_EXT_TRANSACTION_H

#include <stdbool.h>
#include <stdint.h>

enum { EXT_BLOCK_MAX = 4096, EXT_CHANGES = 16, EXT_JOURNAL_MAP = 32 };

struct ext_block_change {
    uint32_t block;
    uint8_t data[EXT_BLOCK_MAX];
};

struct ext_transaction {
    uint32_t base, length, blocks, block_size;
    uint32_t super_block, super_offset;
    uint32_t journal_map[EXT_JOURNAL_MAP];
    uint32_t changed_count;
    struct ext_block_change changed[EXT_CHANGES];
};

bool zos_ext_block_io(const struct ext_transaction *t, bool write, uint32_t block, uint8_t *data);
bool zos_ext_journal(struct ext_transaction *t, bool probe);
bool zos_storage_io(uint32_t op, uint32_t lba, void *sector);

#endif
