#ifndef ZOS_USER_ELF_H
#define ZOS_USER_ELF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ZOS_USER_PAGE_SIZE 4096u
#define ZOS_USER_BASE 0x400000u
#define ZOS_USER_IMAGE_PAGES 16u
#define ZOS_USER_IMAGE_BYTES (ZOS_USER_IMAGE_PAGES * ZOS_USER_PAGE_SIZE)

enum zos_user_permission {
    ZOS_USER_EXEC = 1, ZOS_USER_WRITE = 2, ZOS_USER_READ = 4
};

struct zos_user_elf {
    uint64_t entry;
    /* ELF PF_* bits, or zero for a page that must remain unmapped. */
    uint8_t permissions[ZOS_USER_IMAGE_PAGES];
};

/* Load a fixed-address, statically linked x86-64 executable. The image,
 * output layout, and page backing must be separate. Failure leaves both
 * outputs untouched. The caller maps only populated pages and adds a stack. */
bool zos_user_elf_load(const uint8_t *image, size_t size, struct zos_user_elf *layout,
                       uint8_t memory[ZOS_USER_IMAGE_BYTES]);

#endif
