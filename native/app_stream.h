#ifndef ZOS_APP_STREAM_H
#define ZOS_APP_STREAM_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

/* One owned stream for the duration of one app event. The OS
 * supplies a stable, non-null module identity on every operation. */
enum {
    ZOS_STREAM_READY = 1, ZOS_STREAM_UNAVAILABLE = -1, ZOS_STREAM_TLS_ERROR = -2,
    ZOS_STREAM_OFFLINE = -3, ZOS_STREAM_DNS_ERROR = -4, ZOS_STREAM_TCP_ERROR = -5,
    ZOS_STREAM_BUSY = -6,
    ZOS_STREAM_TLS_CLOCK = -7, ZOS_STREAM_TLS_ENTROPY = -8,
    ZOS_STREAM_TLS_CERT_TIME = -9, ZOS_STREAM_TLS_HOSTNAME = -10,
    ZOS_STREAM_TLS_ISSUER = -11, ZOS_STREAM_TLS_CERTIFICATE = -12,
    ZOS_STREAM_TLS_NEGOTIATION = -13, ZOS_STREAM_TLS_IO = -14
};
bool zos_app_stream_busy(void);
int zos_app_stream_open(const void *owner, const uint8_t *host, size_t host_len, uint16_t port);
int zos_app_stream_open_tcp(const void *owner, const uint8_t *host, size_t host_len, uint16_t port);
int zos_app_stream_read(const void *owner, uint8_t *dst, size_t capacity);
int zos_app_stream_write(const void *owner, const uint8_t *src, size_t length);
void zos_app_stream_close(const void *owner);

#endif
