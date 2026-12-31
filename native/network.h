#ifndef ZOS_NETWORK_H
#define ZOS_NETWORK_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* All IPv4 values are host integers in network numeric order. The single CPU
 * serializes calls. A false send result means that ARP or TX is still pending. */
uint32_t zos_ipv4_local(void);
uint32_t zos_identity_addr(void);
uint32_t zos_bundle_addr(void);
void zos_bundle_lookup_end(void);
bool zos_host_lookup_begin(const uint8_t *host, size_t n);
uint32_t zos_host_lookup_addr(void);
void zos_host_lookup_end(void);
bool zos_ipv4_send(uint32_t remote, uint8_t protocol, const uint8_t *payload, size_t length);
uint64_t zos_net_now_ms(void);
void zos_net_poll(void);
void zos_net_tick(uint32_t elapsed_ms);
uint32_t zos_net_service(uint32_t operation, uint32_t value);
void zos_tcp_input(uint32_t src, uint32_t dst, const uint8_t *segment, size_t length);
#endif
