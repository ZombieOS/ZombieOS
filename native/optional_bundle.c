/* Optional software occupies a reserved part of the installer's ZOS data GPT
 * partition. Accounts use sectors 0..1 and removal journals use 2..17.
 * The last 33 sectors on disk belong to backup GPT. Nothing is written until
 * setup supplies its confirmed install target or boot matches its GPT GUID. */
#include "optional_bundle.h"
#include "sha256.h"
#include "package.h"
#include "bundle_http.h"
#include <string.h>

extern bool zos_appdisk_transfer(uint32_t, uint32_t, uint32_t, uintptr_t, uint32_t);
enum { HEADER = 75776 + 18, FIRST_PACKAGE = HEADER + 1, SECTOR = 512 };
enum { NO_ERROR, NO_TARGET, NO_SPACE, DISK_ERROR, INVALID_RELEASE, NETWORK_ERROR };
static uint32_t drive, limit, capacity, item_index, received, done;
static unsigned error;
static bool mounted, installed, fetching, stream_open;
static uint8_t *scratch;
static uintptr_t scratch_dma;

static void clear(uint8_t *data, size_t n) {
    for (size_t i = 0; i < n; ++i) data[i] = 0;
}
static bool equal(const uint8_t *a, const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n; ++i) if (a[i] != b[i]) return false;
    return true;
}
static uint32_t blocks(uint32_t bytes) { return (bytes + SECTOR-1) / SECTOR; }

static uint32_t item_lba(uint32_t index) {
    uint32_t sector = FIRST_PACKAGE;
    for (uint32_t i = 0; i < index; ++i) sector += blocks(zos_optional_catalog[i].size);
    return sector;
}
static uint32_t total_bytes(void) {
    uint32_t total = 0;
    for (uint32_t i = 0; i < zos_optional_count; ++i) total += zos_optional_catalog[i].size;
    return total;
}
static bool transfer(unsigned op, uint32_t lba, uint8_t *buffer, uint32_t count) {
    if (lba < HEADER || lba >= limit || count > limit - lba || !count) return false;
    if (lba == HEADER) {
        if (count != 1 || (buffer != scratch && buffer != scratch + SECTOR)) return false;
        return zos_appdisk_transfer(op, drive, lba, scratch_dma + (buffer - scratch), 1);
    }
    uint8_t *window = scratch + 2 * SECTOR;
    while (count) {
        unsigned step = count > ZOS_STORE_WINDOW_SECTORS ? ZOS_STORE_WINDOW_SECTORS : count;
        if (op == 1) memcpy(window, buffer, step * SECTOR);
        if (!zos_appdisk_transfer(op, drive, lba, scratch_dma + 2 * SECTOR, step)) return false;
        if (op == 0) memcpy(buffer, window, step * SECTOR);
        lba += step;
        buffer += step * SECTOR;
        count -= step;
    }
    return true;
}
static bool flush(void) { return zos_appdisk_transfer(2,drive,0,0,0); }

static bool valid_layout(void) {
    if (zos_optional_count > 127 || zos_catalog_count > 127 - zos_optional_count) return false;
    uint32_t previous_end = 0;
    for (uint32_t i = 0; i < zos_optional_count; ++i) {
        const struct zos_catalog_item *item = &zos_optional_catalog[i];
        if (!item->size || item->size > ZOS_PACKAGE_MAX_BYTES || item->size > capacity ||
            item->offset < previous_end || item->offset > zos_optional_zip_size ||
            item->size > zos_optional_zip_size - item->offset) return false;
        previous_end = item->offset + item->size;
    }
    return true;
}
static void expected_header(uint8_t *out) {
    const char magic[] = "ZOSAPP01";
    clear(out, SECTOR);
    for (unsigned i = 0; i < 8; ++i) out[i] = (uint8_t)magic[i];
    for (unsigned i = 0; i < 32; ++i) out[8+i] = zos_optional_digest[i];
    out[40] = (uint8_t)zos_optional_count;
    out[41] = 1;
}
static bool hash_matches(const struct zos_catalog_item *item, const uint8_t *package) {
    struct sha256 hash;
    uint8_t digest[32];
    zos_sha256_init(&hash);
    zos_sha256_update(&hash, package, item->size);
    zos_sha256_finish(&hash, digest);
    return equal(digest, item->digest, sizeof digest);
}
static void close_range(void) {
    if (stream_open) zos_bundle_http_close();
    stream_open = false;
}
static void cancel(void) {
    close_range();
    fetching = false;
    received = 0;
}
void zos_bundle_unmount(void) {
    cancel();
    mounted = installed = false;
    done = 0;
    error = NO_TARGET;
    zos_catalog_set_optional(NULL,0);
}
void zos_bundle_mount(uint32_t which, uint32_t sectors, uint8_t *buffer,
                      uintptr_t dma, uint32_t max_bytes) {
    zos_bundle_unmount();
    drive = which;
    limit = sectors > 33 ? sectors - 33 : 0;
    scratch = buffer;
    scratch_dma = dma;
    capacity = max_bytes;
    if (!valid_layout()) { error = INVALID_RELEASE; return; }
    if (item_lba(zos_optional_count) > limit) { error = NO_SPACE; return; }
    if (!transfer(0,HEADER,scratch,1)) { error = DISK_ERROR; return; }
    uint8_t *expected = scratch + SECTOR;
    expected_header(expected);
    installed = equal(scratch,expected,SECTOR);
    if (installed) {
        zos_catalog_set_optional(zos_optional_catalog,zos_optional_count);
        done = total_bytes();
    } else {
        /* Power loss on the final blank-to-commit write can leave a mixture
         * of old and new bytes. Accept it for a fresh retry. Preserve a cache
         * header owned by a different release or an unknown data layout. */
        for (unsigned i = 0; i < SECTOR; ++i) {
            if (scratch[i] && scratch[i] != expected[i]) { error = INVALID_RELEASE; return; }
        }
    }
    mounted = true;
    error = NO_ERROR;
}
static bool start(void) {
    if (!mounted) return false;
    cancel();
    error = NO_ERROR;
    if (installed) return true;
    done = received = item_index = 0;
    fetching = true;
    return true;
}
static unsigned fail(unsigned reason) {
    cancel();
    error = reason;
    return 0;
}
unsigned zos_bundle_step(uint8_t *package) {
    if (installed) return 2;
    if (!fetching) return 0;
    if (!package) return fail(NO_SPACE);
    if (item_index == zos_optional_count) {
        expected_header(scratch);
        uint8_t *check = scratch + SECTOR;
        if (!transfer(1,HEADER,scratch,1) || !flush() ||
            !transfer(0,HEADER,check,1) || !equal(scratch,check,SECTOR))
            return fail(DISK_ERROR);
        zos_catalog_set_optional(zos_optional_catalog,zos_optional_count);
        fetching = false;
        installed = true;
        return 2;
    }
    const struct zos_catalog_item *item = &zos_optional_catalog[item_index];
    if (!stream_open) {
        if (!zos_bundle_http_open_range(zos_optional_zip_size,item->offset,item->size))
            return fail(NETWORK_ERROR);
        stream_open = true;
    }
    if (received < item->size) {
        unsigned room = item->size - received;
        if (room > 16384) room = 16384;
        int n = zos_bundle_http_read(package + received,room);
        if (n <= 0 || (unsigned)n > room) return fail(NETWORK_ERROR);
        received += (unsigned)n;
        done += (unsigned)n;
        return 1;
    }
    uint8_t extra;
    if (zos_bundle_http_read(&extra,1) != 0) return fail(NETWORK_ERROR);
    close_range();
    if (!hash_matches(item,package)) return fail(INVALID_RELEASE);
    struct zos_package parsed;
    if (zos_package_open(package,item->size,&parsed) != ZOS_PKG_OK || parsed.kind != item->kind)
        return fail(INVALID_RELEASE);
    uint32_t length = blocks(item->size), lba = item_lba(item_index);
    clear(package + item->size, length * SECTOR - item->size);
    if (!transfer(1,lba,package,length) || !flush() || !transfer(0,lba,package,length) ||
        !hash_matches(item,package)) return fail(DISK_ERROR);
    ++item_index;
    received = 0;
    return 1;
}
uintptr_t zos_bundle_control(unsigned op) {
    switch (op) {
    case BUNDLE_LARGEST: {
        uint32_t largest = 0;
        for (uint32_t i = 0; i < zos_optional_count; ++i)
            if (zos_optional_catalog[i].size > largest) largest = zos_optional_catalog[i].size;
        return largest;
    }
    case BUNDLE_INSTALLED: return installed;
    case BUNDLE_COUNT: return zos_optional_count;
    case BUNDLE_SKIPPED: return zos_optional_skipped;
    case BUNDLE_ERROR: return mounted || error ? error : NO_TARGET;
    case BUNDLE_START: return start();
    case BUNDLE_CANCEL: cancel(); return 1;
    case BUNDLE_PROGRESS: {
        uint32_t total = total_bytes();
        return total ? (uint64_t)done * 100 / total : (installed ? 100 : 0);
    }
    case BUNDLE_DONE_BYTES: return done;
    case BUNDLE_TOTAL_BYTES: return total_bytes();
    default: return 0;
    }
}
uintptr_t zos_bundle_file(unsigned op, unsigned index, unsigned size, uint8_t *package) {
    if (!package || !installed || index >= zos_optional_count || size != zos_optional_catalog[index].size)
        return 0;
    uint32_t lba = item_lba(index), length = blocks(size);
    if (!transfer(0,lba,package,length)) return 0;
    if (op == 1) return (uintptr_t)package; /* Catalog verifies digest before dispatch. */
    if (op != 2) return 0;
    /* Both persistent removal snapshots precede this call. Retain the
     * reserved extent for the release, while clearing the package itself. */
    size_t bytes = (size_t)length * SECTOR;
    size_t i = 0;
    while (i < bytes && !package[i]) ++i;
    if (i == bytes) return 1;
    clear(package,bytes);
    if (!transfer(1,lba,package,length) || !flush() || !transfer(0,lba,package,length)) return 0;
    for (i = 0; i < bytes; ++i) if (package[i]) return 0;
    return 1;
}
