/* The image builder owns a fixed FAT32 layout. Resolve exact package extents
 * from immutable catalogue sizes. Never write through a directory pointer. */
#include "optional_bundle.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern bool zos_appdisk_transfer(uint32_t, uint32_t, uint32_t, uintptr_t, uint32_t);

enum {
    ESP = 4096, SECTORS = 71680, RESERVED = 32, FAT_SECTORS = 552,
    FAT0 = ESP + RESERVED, FAT1 = FAT0 + FAT_SECTORS, DATA = FAT1 + FAT_SECTORS,
    CLUSTERS = ESP + SECTORS - DATA, LAST = CLUSTERS + 1, LIMIT = LAST + 1,
    DIRECTORY = 3, DIRECTORY_END = 11, FIRST_PACKAGE = 12, INDEX_LIMIT = 127,
    SECTOR_BYTES = 512, FAT_BYTES = FAT_SECTORS * SECTOR_BYTES,
    PENDING = 0xa1, CLEANED = 0xa2, EOC = 0x0fffffff
};
static uint32_t drive, max_size;
static uintptr_t physical;
static uint8_t *workspace;
static uint32_t *fat[2];
static uint8_t *sector, *verify;
static bool mounted;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)p[0] | (uint16_t)(p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)rd16(p) | (uint32_t)rd16(p + 2) << 16; }
static void wr32(uint8_t *p, uint32_t n) { for (unsigned i = 0; i < 4; ++i) p[i] = n >> (8*i); }
static bool equal(const uint8_t *a, const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n; ++i) if (a[i] != b[i]) return false;
    return true;
}
static bool io(unsigned op, uint32_t lba, uint8_t *ptr, uint32_t count) {
    if (lba < ESP || lba >= ESP + SECTORS || count > ESP + SECTORS - lba) return false;
    return zos_appdisk_transfer(op, drive, lba, physical + ((uintptr_t)ptr - (uintptr_t)workspace), count);
}
static bool read_blocks(uint32_t lba, uint8_t *ptr, uint32_t count) {
    while (count) {
        unsigned step = count > 128 ? 128 : count;
        if (!io(0, lba, ptr, step)) return false;
        count -= step;
        lba += step;
        ptr += step * SECTOR_BYTES;
    }
    return true;
}
static bool commit_sector(uint32_t lba, uint8_t *p) {
    return io(1, lba, p, 1) && zos_appdisk_transfer(2, drive, 0, 0, 0) &&
           io(0, lba, verify, 1) && equal(p, verify, SECTOR_BYTES);
}
static uint32_t data_lba(uint32_t cluster) { return DATA + cluster - 2; }
static uint32_t entry_cluster(const uint8_t *e) { return (uint32_t)rd16(e+20) << 16 | rd16(e+26); }
static uint32_t link(unsigned mirror, uint32_t c) { return fat[mirror][c] & EOC; }

static bool geometry(void) {
    if (!io(0, ESP, sector, 1)) return false;
    return rd16(sector+510) == 0xaa55 && rd16(sector+11) == 512 && sector[13] == 1 &&
           rd16(sector+14) == RESERVED && sector[16] == 2 && rd16(sector+17) == 0 &&
           rd16(sector+19) == 0 && rd16(sector+22) == 0 && rd32(sector+28) == ESP &&
           rd32(sector+32) == SECTORS && rd32(sector+36) == FAT_SECTORS &&
           rd32(sector+40) == 0 && rd32(sector+44) == 2 &&
           rd16(sector+48) == 1 && rd16(sector+50) == 6;
}

static bool directories(void) {
    if (!io(0, data_lba(2), sector, 1)) return false;
    unsigned hits = 0;
    for (unsigned off = 0; off < 512 && sector[off]; off += 32) {
        const uint8_t *e = sector + off;
        if (equal(e, (const uint8_t *)"ZAPPS      ", 11)) {
            if (e[11] != 16 || entry_cluster(e) != DIRECTORY) return false;
            ++hits;
        }
    }
    if (hits != 1) return false;
    for (unsigned copy = 0; copy < 2; ++copy) {
        if (!io(0, copy ? FAT1 : FAT0, (uint8_t *)fat[copy], 1)) return false;
        if (link(copy,2) < 0x0ffffff8) return false;
        for (unsigned c = DIRECTORY; c <= DIRECTORY_END; ++c) {
            uint32_t v = link(copy,c);
            if (c == DIRECTORY_END ? v < 0x0ffffff8 : v != c+1) return false;
        }
    }
    return true;
}

struct file {
    uint32_t index, first, end, size, dir_lba, slot;
};

static bool slot(const struct file *f, bool allow_deleted, uint8_t **entry) {
    if (!io(0, f->dir_lba, sector, 1)) return false;
    uint8_t *e = sector + f->slot * 32;
    bool deleted = e[0] == 0xe5;
    if (deleted ? (!allow_deleted || (e[12] != PENDING && e[12] != CLEANED))
                : e[0] != 'P' || e[12] != 0) return false;
    uint32_t number = f->index;
    for (int i = 7; i >= 1; --i, number /= 10)
        if (e[i] != '0' + number % 10) return false;
    if (!equal(e+8, (const uint8_t *)"PKG", 3) || e[11] != 32 ||
        entry_cluster(e) != f->first || rd32(e+28) != f->size) return false;
    *entry = e;
    return true;
}

static bool expected_chain(const struct file *f, bool partial) {
    unsigned first_sector = f->first / 128, n = (f->end-1)/128 - first_sector + 1;
    for (unsigned j = 0; j < 2; ++j) {
        if (!read_blocks((j ? FAT1 : FAT0) + first_sector,
                         (uint8_t *)fat[j] + first_sector*512, n)) return false;
        for (uint32_t c = f->first; c < f->end; ++c) {
            uint32_t v = link(j,c);
            if ((partial && v == 0) || (c+1 == f->end ? v >= 0x0ffffff8 : v == c+1)) continue;
            return false;
        }
    }
    return true;
}

#define BITS ((LIMIT + 63)/64)
static uint64_t seen[BITS], pending[BITS];
static unsigned lowest;
static bool queue_dir(uint32_t c) {
    if (c < 2 || c >= LIMIT) return false;
    unsigned word = c/64;
    uint64_t bit = UINT64_C(1) << (c%64);
    if (seen[word] & bit) return false;
    seen[word] |= bit;
    pending[word] |= bit;
    if (word < lowest) lowest = word;
    return true;
}
static unsigned pop_dir(void) {
    while (lowest < BITS && !pending[lowest]) ++lowest;
    if (lowest == BITS) return 0;
    unsigned bit = __builtin_ctzll(pending[lowest]);
    pending[lowest] &= pending[lowest]-1;
    return lowest*64 + bit;
}

/* Reject an edited/reused extent. A second owner can reference any cluster
 * through another FAT chain or can point directly at it from a directory. */
static bool exclusive(const struct file *f) {
    if (!read_blocks(FAT0,(uint8_t *)fat[0],FAT_SECTORS) ||
        !read_blocks(FAT1,(uint8_t *)fat[1],FAT_SECTORS)) return false;
    for (uint32_t c = 2; c < LIMIT; ++c) {
        if (c >= f->first && c < f->end) continue;
        uint32_t v = link(0,c);
        if (v != link(1,c) || (v >= f->first && v < f->end)) return false;
    }
    for (unsigned i = 0; i < BITS; ++i) seen[i] = pending[i] = 0;
    lowest = BITS;
    if (!queue_dir(2)) return false;
    uint32_t c;
    while ((c = pop_dir()) != 0) {
        if (c >= f->first && c < f->end) return false;
        uint32_t following = link(0,c);
        if (following < 0x0ffffff8 && (following < 2 || following >= LIMIT)) return false;
        uint32_t lba = data_lba(c);
        if (!io(0, lba, sector, 1)) return false;
        bool full = true;
        for (unsigned off = 0; off < 512; off += 32) {
            uint8_t *e = sector + off;
            if (!e[0]) { full = false; break; }
            if (e[0] == 0xe5 || e[11] == 15 || (e[11] & 8)) continue;
            if (lba == f->dir_lba && off == f->slot * 32) continue;
            uint32_t start = entry_cluster(e);
            if (start >= f->first && start < f->end) return false;
            if (e[11] & 16) {
                if (equal(e,(const uint8_t *)".          ",11) ||
                    equal(e,(const uint8_t *)"..         ",11)) continue;
                if (!queue_dir(start)) return false;
            }
        }
        if (full && following < 0x0ffffff8 && !queue_dir(following)) return false;
    }
    return true;
}
static bool fsinfo(unsigned relative, uint32_t free_count, uint32_t next_free, bool write) {
    uint32_t lba = ESP + relative;
    if (!io(0,lba,sector,1) || rd32(sector) != 0x41615252 ||
        rd32(sector+484) != 0x61417272 || rd32(sector+508) != 0xaa550000) return false;
    if (!write || (rd32(sector+488) == free_count && rd32(sector+492) == next_free)) return true;
    wr32(sector+488,free_count);
    wr32(sector+492,next_free);
    return commit_sector(lba,sector);
}

static bool remove_file(const struct file *f) {
    uint8_t *e;
    if (!slot(f,true,&e)) return false;
    bool partial = e[0] == 0xe5;
    if (partial && e[12] == CLEANED) return true;
    if (!expected_chain(f,partial) || !exclusive(f) ||
        !fsinfo(1,0,0,false) || !fsinfo(7,0,0,false)) return false;

    /* A persisted removal record precedes this operation. Leave the original
     * extent/size in the deleted slot until both FAT copies are durable. */
    if (!partial) {
        if (!slot(f,false,&e)) return false;
        e[0] = 0xe5;
        e[12] = PENDING;
        if (!commit_sector(f->dir_lba,sector)) return false;
    }
    if (!fsinfo(1,UINT32_MAX,UINT32_MAX,true) || !fsinfo(7,UINT32_MAX,UINT32_MAX,true)) return false;
    for (uint32_t s = f->first/128; s <= (f->end-1)/128; ++s) {
        unsigned low = f->first > s*128 ? f->first : s*128;
        unsigned high = f->end < (s+1)*128 ? f->end : (s+1)*128;
        for (unsigned mirror = 0; mirror < 2; ++mirror) {
            bool changed = false;
            for (unsigned c = low; c < high; ++c) {
                if (link(mirror,c)) { fat[mirror][c] &= ~EOC; changed = true; }
            }
            if (changed && !commit_sector((mirror ? FAT1 : FAT0) + s,
                                          (uint8_t *)fat[mirror] + s*512)) return false;
        }
    }
    uint32_t available = 0, next = UINT32_MAX;
    for (uint32_t c = 2; c < LIMIT; ++c) {
        if (!link(0,c)) {
            if (next == UINT32_MAX) next = c;
            ++available;
        }
    }
    if (!fsinfo(1,available,next,true) || !fsinfo(7,available,next,true) ||
        !slot(f,true,&e) || e[0] != 0xe5 || e[12] != PENDING) return false;
    e[12] = CLEANED;
    return commit_sector(f->dir_lba,sector);
}

uintptr_t zos_appdisk(uint32_t op, uint32_t index, uint32_t first, uint32_t size,
                      uintptr_t phys, uintptr_t virt) {
    /* The core-only image has no FAT package chains to traverse. */
    uint32_t fat_bytes = zos_catalog_count ? 2*FAT_BYTES : 0;
    if (op == 14) return ZOS_STORE_SECTORS + fat_bytes/SECTOR_BYTES;
    if (op == BUNDLE_STEP) return zos_bundle_step((uint8_t *)virt);
    if (op >= BUNDLE_LARGEST) return zos_bundle_control(op);
    if (op == 0) {
        mounted = false;
        zos_bundle_unmount();
        if (!phys || !virt || size > 4*1024*1024) return 0;
        drive = index;
        max_size = size;
        physical = phys;
        workspace = (uint8_t *)virt;
        if (fat_bytes) {
            fat[0] = (uint32_t *)workspace;
            fat[1] = (uint32_t *)(workspace + FAT_BYTES);
        }
        sector = workspace + fat_bytes;
        verify = sector + 512;
        mounted = geometry() && (!fat_bytes || directories());
        if (mounted)
            zos_bundle_mount(drive, first, sector, phys + fat_bytes, max_size);
        return mounted;
    }
    if (mounted && index >= zos_catalog_count)
        return zos_bundle_file(op,index-zos_catalog_count,size,(uint8_t *)virt);
    if (!mounted || index >= INDEX_LIMIT || first < FIRST_PACKAGE ||
        !size || size > max_size || first >= LIMIT) return 0;
    uint32_t length = (size+511)/512;
    if (length > LIMIT-first || !geometry() || !directories()) return 0;
    struct file f = {index,first,first+length,size,data_lba(DIRECTORY+(index+2)/16),(index+2)%16};
    if (op == 2) return remove_file(&f);
    uint8_t *e;
    if (op != 1 || !virt || !slot(&f,false,&e) || !expected_chain(&f,false)) return 0;
    uint8_t *window = verify + SECTOR_BYTES;
    for (uint32_t offset = 0; offset < length;) {
        unsigned step = length - offset;
        if (step > ZOS_STORE_WINDOW_SECTORS) step = ZOS_STORE_WINDOW_SECTORS;
        if (!read_blocks(data_lba(first) + offset,window,step)) return 0;
        memcpy((uint8_t *)virt + offset*SECTOR_BYTES,window,step*SECTOR_BYTES);
        offset += step;
    }
    return virt;
}
