#ifndef ZOS_APP_IO_H
#define ZOS_APP_IO_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum zos_io_op { ZOS_IO_HTTPS, ZOS_IO_TCP, ZOS_IO_READ, ZOS_IO_WRITE, ZOS_IO_CLOSE };
/* False means the validated buffer remains borrowed until resume completes
 * or cancel returns. Only one stream can own the kernel transport. */
bool zos_app_io_start(const void *owner, enum zos_io_op op, const uint8_t *src,
                      uint8_t *dst, size_t len, uint16_t port, uint32_t *result);
bool zos_app_io_resume(const void *owner, uint32_t *result);
void zos_app_io_cancel(const void *owner);
#endif
