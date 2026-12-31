#include "app_stream.h"
#include "dns_name.h"
#include "network.h"
#include "tcp.h"

extern int zos_tls_open_host(const uint8_t *, size_t);
extern int zos_tls_write(const uint8_t *, size_t);
extern int zos_tls_read(uint8_t *, size_t);
extern void zos_tls_close(void);

static const void *stream_owner;
static bool stream_secure;
static bool opening;

bool zos_app_stream_busy(void) { return opening || stream_owner!=NULL; }

static int connect_stream(const void *owner, const uint8_t *host, size_t host_len, uint16_t port, bool secure) {
    char name[254];
    uint32_t address = 0;
    if (!owner || !port) return ZOS_STREAM_UNAVAILABLE;
    bool literal = zos_ipv4_literal(host, host_len, &address);
    if (literal) {
        if (!address) return ZOS_STREAM_UNAVAILABLE;
        for (size_t i = 0; i < host_len; ++i) name[i] = (char)host[i];
        name[host_len] = 0;
    } else if (!zos_dns_normalize(host, host_len, name)) {
        return ZOS_STREAM_UNAVAILABLE;
    }

    zos_net_poll();
    uint64_t start = zos_net_now_ms();
    /* A newly associated station may still be negotiating its lease. Keep
     * DHCP and DNS inside the original six-second resolution budget. */
    while (!zos_ipv4_local()) {
        if (!zos_net_service(1, 0) || zos_net_now_ms() - start >= 6000)
            return ZOS_STREAM_OFFLINE;
        if (!zos_tcp_wait_once()) return ZOS_STREAM_UNAVAILABLE;
    }
    if (!literal) {
        if (!zos_net_service(5, 0) || !zos_host_lookup_begin((const uint8_t *)name, host_len))
            return ZOS_STREAM_DNS_ERROR;
        while (!(address = zos_host_lookup_addr()) && zos_net_now_ms() - start < 6000) {
            if (!zos_tcp_wait_once()) {
                zos_host_lookup_end();
                return ZOS_STREAM_UNAVAILABLE;
            }
            if (!zos_ipv4_local()) break;
        }
        zos_host_lookup_end();
        if (!zos_ipv4_local()) return ZOS_STREAM_OFFLINE;
        if (!address) return ZOS_STREAM_DNS_ERROR;
    }
    if (!zos_tcp_connect(address, port, 6000))
        return zos_ipv4_local() ? ZOS_STREAM_TCP_ERROR : ZOS_STREAM_OFFLINE;
    if (secure) {
        int tls = zos_tls_open_host((const uint8_t *)name, host_len);
        if (tls != ZOS_STREAM_READY) {
            zos_tls_close();
            zos_tcp_close();
            if (!zos_ipv4_local()) return ZOS_STREAM_OFFLINE;
            return tls <= ZOS_STREAM_TLS_CLOCK && tls >= ZOS_STREAM_TLS_IO ? tls : ZOS_STREAM_TLS_ERROR;
        }
    }
    /* A document can take longer than a handshake or a kernel transaction.
     * The app owns this socket until its event finishes or its window closes. */
    zos_tcp_use_io_timeouts();
    stream_secure = secure;
    stream_owner = owner;
    return ZOS_STREAM_READY;
}

static int open_stream(const void *owner,const uint8_t *host,size_t len,uint16_t port,bool secure) {
    if (zos_app_stream_busy() || !zos_tcp_idle()) return ZOS_STREAM_BUSY;
    opening=true;
    int result=connect_stream(owner,host,len,port,secure);
    opening=false;
    return result;
}

/* Existing modules always get authenticated TLS from the original open service. */
int zos_app_stream_open(const void *owner, const uint8_t *host, size_t length, uint16_t port) {
    return open_stream(owner, host, length, port, true);
}

int zos_app_stream_open_tcp(const void *owner, const uint8_t *host, size_t length, uint16_t port) {
    return open_stream(owner, host, length, port, false);
}

int zos_app_stream_read(const void *owner, uint8_t *dst, size_t capacity) {
    if (!owner || stream_owner != owner || !dst || capacity > 32768) return -1;
    return stream_secure ? zos_tls_read(dst, capacity) : zos_tcp_read(dst, capacity, 6000);
}

int zos_app_stream_write(const void *owner, const uint8_t *src, size_t length) {
    if (!owner || stream_owner != owner || !src || length > 32768) return -1;
    return stream_secure ? zos_tls_write(src, length) : zos_tcp_write(src, length, 6000);
}

void zos_app_stream_close(const void *owner) {
    if (owner && stream_owner == owner) {
        if (stream_secure) zos_tls_close();
        zos_tcp_close();
        stream_owner = 0;
    }
}
