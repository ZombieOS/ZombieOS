#ifndef ZOS_DESKTOP_PAGES_H
#define ZOS_DESKTOP_PAGES_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Single-CPU, boot-lifetime general RAM. Excludes the range reserved for DMA. */
void zos_desktop_memory_init(uintptr_t dma_begin, uintptr_t dma_end);
void *zos_desktop_alloc(size_t bytes);
/* Integer-address ABI for general allocations owned by Z# kernel services. */
uintptr_t zos_ram_allocate(uintptr_t bytes);
void zos_ram_wipe_release(uintptr_t address);
/* Reserved pages may contain prior contents. The module loader must initialize
 * every new byte before exposing it to a guest. Both APIs enforce system headroom. */
void *zos_desktop_guest_reserve(size_t bytes);
bool zos_desktop_guest_resize(void *address, size_t bytes);
void zos_desktop_free(void *address);
size_t zos_desktop_allocation_bytes(const void *address);
size_t zos_desktop_allocated_bytes(void);
size_t zos_desktop_memory_bytes(uint8_t kind, uintptr_t dma_used);
#endif
