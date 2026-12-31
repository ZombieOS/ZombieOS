#ifndef ZOS_TCP_H
#define ZOS_TCP_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Single active IPv4 client socket. IPv4 is in network numeric order, ports
 * are host integers. Reads return 0 only after the peer's in-order FIN. */
bool zos_tcp_idle(void);
/* The desktop installs this hook only while running a resumable application
 * stream operation. False cancels the current wait and unwinds its caller. */
void zos_tcp_set_wait(bool (*wait)(void));
bool zos_tcp_wait_once(void);
int zos_tcp_connect(uint32_t peer, uint16_t port, uint32_t timeout_ms);
/* For an established application stream, enforce the timeout of each I/O
 * operation independently of time spent consuming previous bytes. */
void zos_tcp_use_io_timeouts(void);
int zos_tcp_read(uint8_t *out, size_t capacity, uint32_t timeout_ms);
int zos_tcp_write(const uint8_t *data, size_t length, uint32_t timeout_ms);
void zos_tcp_close(void);
#endif
