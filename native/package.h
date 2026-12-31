#ifndef ZOS_PACKAGE_H
#define ZOS_PACKAGE_H

#include <stddef.h>
#include <stdint.h>

#define ZOS_PACKAGE_MAX_BYTES (4u * 1024u * 1024u)
#define ZOS_PACKAGE_MAX_FILES 512u
#define ZOS_PACKAGE_MAX_PATH 512u

/* These formats share the startup header. The VM checks individual records
 * and rejects unsupported room flags, declarations and opcodes before use. */
static inline int zos_supported_bytecode(uint32_t version) {
    unsigned minor = version >> 16;
    return (version & 0xffffu) == 0 && minor >= 26 && minor <= 34;
}

enum zos_package_result {
    ZOS_PKG_OK = 0,
    ZOS_PKG_UNSUPPORTED = 1,
    ZOS_PKG_INVALID = 2,
    ZOS_PKG_INTEGRITY = 3,
    ZOS_PKG_NO_BYTECODE = 4,
    ZOS_PKG_LIMIT = 5,
    ZOS_PKG_NOT_FOUND = 6
};

enum zos_package_kind { ZOS_PKG_APP = 1, ZOS_PKG_GAME = 2 };
enum zos_script_kind { ZOS_SCRIPT_REGULAR, ZOS_SCRIPT_WINDOW, ZOS_SCRIPT_GAME };

struct zos_span {
    const uint8_t *data;
    size_t size;
};

/* All views borrow the caller's immutable package buffer for the session. */
struct zos_package {
    unsigned kind;
    struct zos_span pid, name, bytecode;
    uint32_t version[4];
    uint32_t file_count;
    struct zos_span entries;
};

int zos_package_open(const uint8_t *bytes, size_t size, struct zos_package *out);
/* The verified startup's script kind, or -1 for an invalid package. */
int zos_package_startup_kind(const struct zos_package *package);
int zos_package_find(const struct zos_package *package, const char *path, struct zos_span *out);
/* Iterate package->entries from an already verified package, in archive order. */
int zos_package_next(struct zos_span *entries, struct zos_span *path, struct zos_span *content);
int zos_package_verify_bytecode(const struct zos_package *package, struct zos_span bytecode);

#endif
