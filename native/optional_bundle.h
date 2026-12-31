#ifndef ZOS_OPTIONAL_BUNDLE_H
#define ZOS_OPTIONAL_BUNDLE_H
#include <stdbool.h>
#include "catalog.h"

/* The builder pins the immutable website ZIP and its supported stored members
 * in the kernel. Offsets name raw member bytes inside that ZIP. */
extern const struct zos_catalog_item zos_optional_catalog[];
extern const uint32_t zos_optional_count, zos_optional_skipped, zos_optional_zip_size;
extern const uint8_t zos_optional_digest[32];

enum zos_bundle_op {
    BUNDLE_LARGEST = 3, BUNDLE_INSTALLED, BUNDLE_COUNT, BUNDLE_SKIPPED,
    BUNDLE_ERROR, BUNDLE_START, BUNDLE_STEP, BUNDLE_CANCEL, BUNDLE_PROGRESS,
    BUNDLE_DONE_BYTES, BUNDLE_TOTAL_BYTES
};
/* Two independent metadata sectors followed by a DMA transfer window.
 * Package storage comes from ordinary pages for the duration of the operation. */
enum { ZOS_STORE_WINDOW_SECTORS = 32, ZOS_STORE_SECTORS = 2 + ZOS_STORE_WINDOW_SECTORS };
void zos_bundle_unmount(void);
void zos_bundle_mount(uint32_t drive, uint32_t sectors, uint8_t *scratch,
                      uintptr_t scratch_dma, uint32_t capacity);
uintptr_t zos_bundle_control(unsigned operation);
unsigned zos_bundle_step(uint8_t *package);
uintptr_t zos_bundle_file(unsigned operation, unsigned index, unsigned size, uint8_t *package);
#endif
