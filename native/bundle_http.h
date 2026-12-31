#ifndef ZOS_BUNDLE_HTTP_H
#define ZOS_BUNDLE_HTTP_H

#include <stddef.h>
#include <stdint.h>

/* One synchronous, bounded HTTPS stream. A range is relative to the pinned
 * release ZIP. The caller authenticates its contents before publishing them. */
int zos_bundle_http_preflight(void);
int zos_bundle_http_open_range(uint32_t archive_size, uint32_t start, uint32_t length);
int zos_bundle_http_read(uint8_t *out, size_t capacity);
void zos_bundle_http_close(void);

#endif
