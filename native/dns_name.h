#ifndef ZOS_DNS_NAME_H
#define ZOS_DNS_NAME_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Use the same ASCII A-label hostname for resolution, SNI and peer validation. */
static inline bool zos_dns_normalize(const uint8_t *p, size_t n, char out[254]) {
    if (!p || !n || n > 253) return false;
    size_t label = 0;
    bool nonnumeric = false;
    for (size_t i = 0; i < n; ++i) {
        uint8_t c = p[i];
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c == '.') {
            if (!label || p[i-1] == '-') return false;
            label = 0;
        } else {
            bool letter = c >= 'a' && c <= 'z';
            if (!letter && !(c >= '0' && c <= '9') && c != '-') return false;
            if ((!label && c == '-') || ++label > 63) return false;
            if (letter || c == '-') nonnumeric = true;
        }
        out[i] = (char)c;
    }
    out[n] = 0;
    return label && p[n-1] != '-' && nonnumeric;
}
/* Parse exactly four decimal octets. Leading zeroes have historically been
 * interpreted as octal by some clients, so reject that ambiguous spelling. */
static inline bool zos_ipv4_literal(const uint8_t *text, size_t length, uint32_t *address) {
    if (!text || !address || length < 7 || length > 15) return false;
    size_t pos = 0;
    uint32_t ip = 0;
    for (unsigned part = 0; part < 4; ++part) {
        size_t start = pos;
        unsigned value = 0;
        while (pos < length && text[pos] >= '0' && text[pos] <= '9') {
            value = value * 10 + (text[pos++] - '0');
            if (value > 255 || (pos - start > 1 && text[start] == '0')) return false;
        }
        if (pos == start) return false;
        ip = (ip << 8) | value;
        if (part < 3 && (pos == length || text[pos++] != '.')) return false;
    }
    if (pos != length) return false;
    *address = ip;
    return true;
}
#endif
