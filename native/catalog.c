#include "catalog.h"
#include "optional_bundle.h"
#include "sha256.h"

extern const uint8_t *zos_live_packages(size_t *size);

static const struct zos_catalog_item *optional;
static uint32_t optional_count;
static bool live_checked;
static const struct zos_catalog_item *live_item;
static const uint8_t *live_payload;

static bool digest_matches(const uint8_t digest[32], const struct zos_catalog_item *item) {
    for (unsigned i = 0; i < sizeof item->digest; ++i)
        if (digest[i] != item->digest[i]) return false;
    return true;
}

// The optional live module contains one raw package. Its release-catalog
// offset refers to the website ZIP and must never be used on this module.
static const struct zos_catalog_item *single_live_item(void) {
    if (zos_catalog_count || optional_count) return NULL;
    if (live_checked) return live_item;
    live_checked = true;
    size_t size = 0;
    const uint8_t *payload = zos_live_packages(&size);
    if (!payload || !size) return NULL;

    struct sha256 hash;
    uint8_t digest[32];
    bool hashed = false;
    for (uint32_t i = 0; i < zos_optional_count; ++i) {
        const struct zos_catalog_item *item = &zos_optional_catalog[i];
        if (item->size != size) continue;
        if (!hashed) {
            zos_sha256_init(&hash);
            zos_sha256_update(&hash, payload, size);
            zos_sha256_finish(&hash, digest);
            hashed = true;
        }
        if (digest_matches(digest, item)) {
            live_item = item;
            live_payload = payload;
            break;
        }
    }
    return live_item;
}

void zos_catalog_set_optional(const struct zos_catalog_item *items, uint32_t count) {
    optional = items;
    optional_count = count;
}
static const struct zos_catalog_item *item_at(uint32_t index) {
    if (index < zos_catalog_count) return &zos_catalog[index];
    index -= zos_catalog_count;
    if (index < optional_count) return &optional[index];
    return index == 0 ? single_live_item() : NULL;
}

uintptr_t zos_catalog_entry(uint32_t index, uint32_t field) {
    if (field == 5) return zos_catalog_count + optional_count + (single_live_item() != NULL);
    const struct zos_catalog_item *item = item_at(index);
    if (!item) return 0;
    switch (field) {
    case 0: {
        if (!zos_catalog_count && !optional_count) return (uintptr_t)live_payload;
        if (index >= zos_catalog_count) return 0;
        size_t bytes = 0;
        const uint8_t *live = zos_live_packages(&bytes);
        if (!live || item->offset > bytes || item->size > bytes - item->offset) return 0;
        return (uintptr_t)(live + item->offset);
    }
    case 1: return item->size;
    case 2: return item->kind;
    case 3: return (uintptr_t)item->name;
    case 4: return (uintptr_t)item->key;
    case 6: return item->kind == 2 ? 1 : item->category;
    default: return 0;
    }
}

uintptr_t zos_catalog_verify(uint32_t index, uintptr_t address) {
    const struct zos_catalog_item *item = item_at(index);
    if (!address || !item) return 0;
    struct sha256 context;
    uint8_t digest[32];
    zos_sha256_init(&context);
    zos_sha256_update(&context, (const uint8_t *)address, item->size);
    zos_sha256_finish(&context, digest);
    return digest_matches(digest, item) ? address : 0;
}
