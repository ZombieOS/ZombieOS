#include "desktop_pages.h"
#include "zsharp_kernel_runtime.h"
#include <limine.h>

enum { PAGE_SIZE = 4096 };
struct region { uintptr_t begin, end; };
static struct region live[48], dma;
static uintptr_t offset;
static size_t allocated;
static bool ready;
static struct {
    size_t total, kernel, boot_held, dma_capacity, general_capacity;
} ram;

static bool overlaps(struct region r, uintptr_t start, uintptr_t end) {
    return r.end > start && end > r.begin && r.begin < r.end;
}

static uintptr_t page_floor(uintptr_t address) { return address & ~(uintptr_t)(PAGE_SIZE - 1); }
static uintptr_t page_ceil(uintptr_t address) {
    return address > UINTPTR_MAX - (PAGE_SIZE - 1) ? UINTPTR_MAX : page_floor(address + PAGE_SIZE - 1);
}

static size_t whole_pages(uintptr_t first, uintptr_t limit) {
    first = page_ceil(first);
    limit = page_floor(limit);
    return limit > first ? limit - first : 0;
}

static struct region usable_region(uintptr_t base, uintptr_t end) {
    if (base < 0x100000) base = 0x100000;
    if (end > UINTPTR_MAX - offset) end = UINTPTR_MAX - offset;
    return (struct region){ page_ceil(base), page_floor(end) };
}

void zos_desktop_memory_init(uintptr_t dma_begin, uintptr_t dma_end) {
    if (ready || dma_end < dma_begin) return;
    dma = (struct region){dma_begin, dma_end};
    offset = zk_boot_direct_map_offset();
    /* Limine's disjoint physical map is immutable after boot. ACPI memory,
     * firmware/device reservations, bad RAM and framebuffer/VRAM are outside
     * these OS-accounted totals. The loader's pages are still held by ZOS. */
    size_t usable = 0, loader = 0;
    for (uintptr_t i = 0; i < zk_boot_memory_map_count(); ++i) {
        uintptr_t base = zk_boot_memory_map_base(i), len = zk_boot_memory_map_length(i);
        if (len > UINTPTR_MAX - base) continue;
        uintptr_t limit = base + len;
        switch (zk_boot_memory_map_type(i)) {
        case LIMINE_MEMMAP_EXECUTABLE_AND_MODULES: ram.kernel += len; break;
        case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE: loader += len; break;
        case LIMINE_MEMMAP_USABLE: {
            usable += len;
            if (overlaps(dma, base, limit)) {
                uintptr_t a = base < dma.begin ? dma.begin : base;
                uintptr_t b = limit < dma.end ? limit : dma.end;
                ram.dma_capacity += b - a;
            }
            struct region r = usable_region(base, limit);
            if (r.end <= r.begin) break;
            if (overlaps(dma, r.begin, r.end)) {
                ram.general_capacity += whole_pages(r.begin, dma.begin < r.begin ? r.begin : dma.begin);
                ram.general_capacity += whole_pages(dma.end > r.end ? r.end : dma.end, r.end);
            } else ram.general_capacity += r.end - r.begin;
            break;
        }
        default: break;
        }
    }
    ram.total = usable + loader + ram.kernel;
    /* Also hold low conventional RAM and fragments that neither arena can use. */
    ram.boot_held = loader + usable - ram.general_capacity - ram.dma_capacity;
    ready = true;
}

/* Keep room for the compositor and other desktop services even if several
 * guest processes grow at once. On small machines the reserve scales down. */
static size_t guest_budget(void) {
    size_t reserve=page_ceil(ram.general_capacity/16);
    if (reserve>(32u<<20)) reserve=32u<<20;
    size_t free_bytes=ram.general_capacity-allocated;
    return free_bytes>reserve ? free_bytes-reserve : 0;
}

static void *allocate(size_t bytes,bool guest) {
    if (!ready || !bytes || bytes > UINTPTR_MAX - (PAGE_SIZE - 1)) return 0;
    bytes = page_ceil(bytes);
    if (guest && bytes>guest_budget()) return NULL;
    unsigned slot = 0;
    for (; slot < sizeof(live)/sizeof(*live) && live[slot].end; ++slot) {}
    if (slot == sizeof(live)/sizeof(*live)) return 0;
    for (uintptr_t i = 0; i < zk_boot_memory_map_count(); ++i) {
        if (zk_boot_memory_map_type(i) != LIMINE_MEMMAP_USABLE) continue;
        uintptr_t base = zk_boot_memory_map_base(i), length = zk_boot_memory_map_length(i);
        if (length > UINTPTR_MAX - base) continue;
        struct region r = usable_region(base, base + length);
        uintptr_t start = r.begin;
        while (start < r.end && bytes <= r.end - start) {
            const uintptr_t end = start + bytes;
            uintptr_t next = start;
            if (overlaps(dma, start, end)) next = dma.end;
            for (unsigned j = 0; j < sizeof(live)/sizeof(*live); ++j)
                if (overlaps(live[j], start, end) && live[j].end > next) next = live[j].end;
            if (next != start) { start = page_ceil(next); continue; }
            live[slot] = (struct region){start, end};
            allocated += bytes;
            void *address = (void *)(offset + start);
            if (!guest) __builtin_memset(address, 0, bytes);
            return address;
        }
    }
    return 0;
}

void *zos_desktop_alloc(size_t bytes) { return allocate(bytes,false); }
void *zos_desktop_guest_reserve(size_t bytes) { return allocate(bytes,true); }

static struct region *block(const void *address) {
    uintptr_t virtual = (uintptr_t)address;
    if (address && virtual >= offset)
        for (unsigned i = 0; i < sizeof(live)/sizeof(*live); ++i)
            if (live[i].end && live[i].begin == virtual - offset) return &live[i];
    return 0;
}

bool zos_desktop_guest_resize(void *address, size_t bytes) {
    struct region *r = block(address);
    if (!r || !bytes || bytes > UINTPTR_MAX - (PAGE_SIZE - 1)) return false;
    bytes = page_ceil(bytes);
    if (bytes > UINTPTR_MAX - r->begin) return false;
    uintptr_t end = r->begin + bytes;
    if (end <= r->end) {
        allocated -= r->end - end;
        r->end = end;
        return true;
    }
    if (end-r->end>guest_budget() || overlaps(dma, r->end, end)) return false;
    for (unsigned i = 0; i < sizeof(live)/sizeof(*live); ++i)
        if (overlaps(live[i], r->end, end)) return false;
    for (uintptr_t i = 0; i < zk_boot_memory_map_count(); ++i) {
        if (zk_boot_memory_map_type(i) != LIMINE_MEMMAP_USABLE) continue;
        uintptr_t base = zk_boot_memory_map_base(i), length = zk_boot_memory_map_length(i);
        if (length > UINTPTR_MAX - base) continue;
        struct region region = usable_region(base, base + length);
        if (region.begin <= r->begin && end <= region.end) {
            allocated += end - r->end;
            r->end = end;
            return true;
        }
    }
    return false;
}

void zos_desktop_free(void *address) {
    struct region *r = block(address);
    if (r) {
        allocated -= r->end - r->begin;
        *r = (struct region){0, 0};
    }
}

size_t zos_desktop_allocation_bytes(const void *address) {
    struct region *r = block(address);
    return r ? r->end - r->begin : 0;
}

uintptr_t zos_ram_allocate(uintptr_t bytes) {
    return (uintptr_t)zos_desktop_alloc(bytes);
}

void zos_ram_wipe_release(uintptr_t address) {
    size_t bytes = zos_desktop_allocation_bytes((void *)address);
    volatile unsigned char *data = (volatile unsigned char *)address;
    for (size_t i = 0; i < bytes; ++i) data[i] = 0;
    zos_desktop_free((void *)address);
}

size_t zos_desktop_allocated_bytes(void) { return allocated; }

size_t zos_desktop_memory_bytes(uint8_t kind, uintptr_t dma_used) {
    if (dma_used > ram.dma_capacity) dma_used = ram.dma_capacity;
    size_t used = ram.kernel + ram.boot_held + dma_used + allocated;
    switch (kind) {
    case 0: return ram.total;
    case 1: return used;
    case 2: return ram.total - used;
    case 3: return ram.kernel;
    case 4: return ram.boot_held;
    case 5: return dma_used;
    case 6: return ram.dma_capacity;
    case 7: return allocated;
    case 10: return ram.general_capacity - allocated;
    default: return 0;
    }
}
