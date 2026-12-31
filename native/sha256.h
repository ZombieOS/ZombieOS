#ifndef ZOS_SHA256_H
#define ZOS_SHA256_H

#include <stddef.h>
#include <stdint.h>

struct sha256 {
    uint32_t h[8];
    uint64_t count;
    uint8_t buf[64];
};

void zos_sha256_init(struct sha256 *s);
void zos_sha256_update(struct sha256 *s, const uint8_t *bytes, size_t n);
void zos_sha256_finish(struct sha256 *s, uint8_t digest[32]);

#endif
