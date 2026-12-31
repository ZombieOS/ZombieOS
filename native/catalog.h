#ifndef ZOS_CATALOG_H
#define ZOS_CATALOG_H

#include <stdint.h>

struct zos_catalog_item {
    uint32_t offset, size;
    uint8_t kind;
    const char *name;
    uint8_t key[32], digest[32];
    uint8_t category;
};

extern const struct zos_catalog_item zos_catalog[];
extern const uint32_t zos_catalog_count;
void zos_catalog_set_optional(const struct zos_catalog_item *items, uint32_t count);

#endif
