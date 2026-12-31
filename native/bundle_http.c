#include "bundle_http.h"
#include "app_stream.h"
#include "network.h"
#include "tcp.h"

extern int zos_tls_open_bundle(void);
extern int zos_tls_write(const uint8_t *, size_t);
extern int zos_tls_read(uint8_t *, size_t);
extern void zos_tls_close(void);
extern void zk_time_sleep_ms(uint32_t);

#define HOST "www.zombieos.com"
#define SITE_HEADERS "Host: " HOST "\r\nConnection: close\r\nAccept-Encoding: identity\r\n"
static const char preflight[] = "HEAD / HTTP/1.1\r\n" SITE_HEADERS "\r\n";
static const char get[] = "GET /downloads/optional-apps.zip HTTP/1.1\r\n" SITE_HEADERS "Range: bytes=";
static uint8_t headers[8192];
static size_t body_pos, buffered;
static uint32_t remaining;
static bool socket_open, range_ready;

struct span { const uint8_t *p; size_t n; };

static bool equal(struct span value, const char *literal) {
    size_t i = 0;
    for (; i < value.n && literal[i]; ++i) {
        unsigned c = value.p[i];
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c != (uint8_t)literal[i]) return false;
    }
    return i == value.n && !literal[i];
}

static bool decimal(struct span *value, uint32_t *out) {
    uint32_t result = 0;
    size_t i = 0;
    while (i < value->n && value->p[i] >= '0' && value->p[i] <= '9') {
        unsigned digit = value->p[i++] - '0';
        if (result > (UINT32_MAX - digit) / 10) return false;
        result = result * 10 + digit;
    }
    if (!i) return false;
    value->p += i;
    value->n -= i;
    *out = result;
    return true;
}

static bool consume(struct span *value, uint8_t c) {
    if (!value->n || value->p[0] != c) return false;
    ++value->p;
    --value->n;
    return true;
}

static bool content_range(struct span value, uint32_t size, uint32_t start, uint32_t end) {
    uint32_t first, last, total;
    if (value.n < 6 || !equal((struct span){value.p, 6}, "bytes ")) return false;
    value.p += 6;
    value.n -= 6;
    return decimal(&value, &first) && consume(&value, '-') &&
           decimal(&value, &last) && consume(&value, '/') &&
           decimal(&value, &total) && !value.n &&
           first == start && last == end && total == size;
}

static bool next_line(struct span *input, struct span *line) {
    for (size_t i = 0; i + 1 < input->n; ++i) {
        uint8_t c = input->p[i];
        if (c == '\r' && input->p[i+1] == '\n') {
            *line = (struct span){input->p, i};
            input->p += i + 2;
            input->n -= i + 2;
            return true;
        }
        if ((c < ' ' && c != '\t') || c == 127) break;
    }
    return false;
}

static bool header_name(uint8_t c) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
    const char *token = "!#$%&'*+-.^_`|~";
    for (; *token; ++token) if (c == (uint8_t)*token) return true;
    return false;
}

static bool parse_headers(size_t bytes, uint32_t size, uint32_t start, uint32_t length) {
    struct span input = {headers, bytes}, line;
    if (!next_line(&input, &line) || line.n < 13 ||
        (!equal((struct span){line.p, 9}, "http/1.1 ") &&
         !equal((struct span){line.p, 9}, "http/1.0 ")) || line.p[12] != ' ') return false;
    struct span code = {line.p + 9, 3};
    uint32_t status;
    if (!decimal(&code, &status) || code.n ||
        (length ? status != 206 : (status < 200 || status >= 400))) return false;

    bool saw_length = false, saw_range = false;
    while (next_line(&input, &line)) {
        if (!line.n) return !input.n && (!length || (saw_length && saw_range));
        size_t colon = 0;
        while (colon < line.n && header_name(line.p[colon])) ++colon;
        if (!colon || colon == line.n || line.p[colon] != ':') return false;
        struct span key = {line.p, colon}, value = {line.p + colon + 1, line.n - colon - 1};
        while (value.n && (*value.p == ' ' || *value.p == '\t')) { ++value.p; --value.n; }
        while (value.n && (value.p[value.n-1] == ' ' || value.p[value.n-1] == '\t')) --value.n;
        if (!length) continue; /* HEAD never carries a response body. */
        if (equal(key, "content-length")) {
            uint32_t n;
            if (saw_length || !decimal(&value, &n) || value.n || n != length) return false;
            saw_length = true;
        } else if (equal(key, "content-range")) {
            if (saw_range || !content_range(value, size, start, start + length - 1)) return false;
            saw_range = true;
        } else if (equal(key, "transfer-encoding") ||
                   (equal(key, "content-encoding") && !equal(value, "identity"))) return false;
    }
    return false;
}

void zos_bundle_http_close(void) {
    if (socket_open) {
        zos_tls_close();
        zos_tcp_close();
    }
    socket_open = range_ready = false;
    body_pos = buffered = remaining = 0;
    zos_bundle_lookup_end();
}

static bool connect_site(void) {
    if (zos_app_stream_busy()) return false;
    zos_net_poll();
    if (!zos_net_service(1, 0)) return false;
    uint64_t deadline = zos_net_now_ms() + 6000;
    uint32_t ip;
    while (!(ip = zos_bundle_addr()) && zos_net_now_ms() < deadline) {
        zk_time_sleep_ms(1);
        zos_net_tick(1);
        if (!zos_net_service(1, 0)) return false;
    }
    if (!ip || !zos_tcp_connect(ip, 443, 6000)) return false;
    socket_open = true;
    return zos_tls_open_bundle() == 1;
}

static bool request(const uint8_t *req, size_t n, uint32_t size, uint32_t start, uint32_t length) {
    zos_bundle_http_close();
    if (!connect_site() || zos_tls_write(req, n) != (int)n) goto failed;
    size_t used = 0;
    while (used < sizeof headers) {
        int got = zos_tls_read(headers + used, sizeof headers - used);
        if (got <= 0 || (size_t)got > sizeof headers - used) break;
        size_t scan = used > 3 ? used - 3 : 0;
        used += (size_t)got;
        for (; scan + 4 <= used; ++scan) {
            if (headers[scan] != '\r' || headers[scan+1] != '\n' ||
                headers[scan+2] != '\r' || headers[scan+3] != '\n') continue;
            size_t end = scan + 4;
            if (!parse_headers(end, size, start, length) || used - end > length) goto failed;
            body_pos = end;
            buffered = used - end;
            remaining = length;
            range_ready = length != 0;
            return true;
        }
    }
failed:
    zos_bundle_http_close();
    return false;
}

int zos_bundle_http_preflight(void) {
    bool ok = request((const uint8_t *)preflight, sizeof preflight - 1, 0, 0, 0);
    zos_bundle_http_close();
    return ok;
}

static size_t write_number(uint8_t *out, uint32_t value) {
    uint32_t divisor = 1;
    while (value / divisor >= 10) divisor *= 10;
    size_t n = 0;
    do {
        out[n++] = (uint8_t)('0' + value / divisor);
        value %= divisor;
        divisor /= 10;
    } while (divisor);
    return n;
}

int zos_bundle_http_open_range(uint32_t size, uint32_t start, uint32_t length) {
    if (!length || start >= size || length > size - start) {
        zos_bundle_http_close();
        return 0;
    }
    uint8_t req[sizeof get + 25];
    size_t n = sizeof get - 1;
    for (size_t i = 0; i < n; ++i) req[i] = get[i];
    n += write_number(req + n, start);
    req[n++] = '-';
    n += write_number(req + n, start + length - 1);
    req[n++] = '\r'; req[n++] = '\n'; req[n++] = '\r'; req[n++] = '\n';
    return request(req, n, size, start, length);
}

int zos_bundle_http_read(uint8_t *out, size_t capacity) {
    if (!range_ready || !out || !capacity) return -1;
    if (!remaining) return 0;
    if (capacity > remaining) capacity = remaining;
    if (capacity > 16384) capacity = 16384;
    int got;
    if (buffered) {
        if (capacity > buffered) capacity = buffered;
        for (size_t i = 0; i < capacity; ++i) out[i] = headers[body_pos+i];
        body_pos += capacity;
        buffered -= capacity;
        got = (int)capacity;
    } else {
        got = zos_tls_read(out, capacity);
        if (got <= 0 || (size_t)got > capacity) {
            zos_bundle_http_close();
            return -1;
        }
    }
    remaining -= (uint32_t)got;
    return got;
}
