#ifndef ZOS_FIREBASE_H
#define ZOS_FIREBASE_H

#include <stddef.h>
#include <stdint.h>

#define ZOS_FB_REQUEST_CAP 8192u
#define ZOS_FB_RESPONSE_CAP 32768u
#define ZOS_FB_EMAIL_CAP 255u
#define ZOS_FB_UID_CAP 129u

struct zos_fb_workspace {
    uint8_t request[ZOS_FB_REQUEST_CAP];
    uint8_t response[ZOS_FB_RESPONSE_CAP];
};

struct zos_fb_identity {
    char uid[ZOS_FB_UID_CAP];
    char email[ZOS_FB_EMAIL_CAP];
};

enum zos_fb_result {
    ZOS_FB_OK,
    ZOS_FB_INVALID_INPUT,
    ZOS_FB_DENIED,
    ZOS_FB_MFA_REQUIRED,
    ZOS_FB_PROVIDER_DISABLED,
    ZOS_FB_RATE_LIMITED,
    ZOS_FB_TEMPORARY,
    ZOS_FB_CONFIG_ERROR,
    ZOS_FB_CERT_ERROR,
    ZOS_FB_TRANSPORT_ERROR,
    ZOS_FB_PROTOCOL_ERROR
};

enum zos_fb_transport_result {
    ZOS_FB_TRANSPORT_UNAVAILABLE,
    ZOS_FB_TRANSPORT_VERIFIED,
    ZOS_FB_TRANSPORT_CERT_ERROR
};

/* Inspect bytes received so far without modifying them. An exact Content-Length
 * body or terminated chunk stream can finish before the server closes TLS.
 * EOF requires a clean TLS close_notify. Never accept TCP EOF by itself. */
enum zos_fb_frame {
    ZOS_FB_FRAME_MORE,
    ZOS_FB_FRAME_COMPLETE,
    ZOS_FB_FRAME_EOF,
    ZOS_FB_FRAME_INVALID
};

enum zos_fb_frame zos_fb_http_frame(const uint8_t *response, size_t len);

/* Establish TLS on port 443 with the supplied hostname, trusted certificate
 * chain, time and hostname verification before transmitting any bytes. Never
 * follow redirects or log data. VERIFIED means a complete, authenticated
 * HTTP/1.1 response, including clean TLS closure for close-delimited bodies.
 * Release transport-owned copies of sensitive plaintext before returning. */
typedef enum zos_fb_transport_result (*zos_fb_exchange)(
    void *opaque, const char *hostname, const uint8_t *request, size_t request_len,
    uint8_t *response, size_t capacity, size_t *response_len);

/* Inputs are caller-owned UTF-8 bytes. The caller clears its password input.
 * Workspace and identity must be distinct objects disjoint from the inputs.
 * Workspace is erased on return. Only OK returns an authenticated identity.
 * The application deliberately does not retain bearer or refresh tokens. */
enum zos_fb_result zos_fb_sign_in(
    zos_fb_exchange exchange, void *opaque,
    const uint8_t *email, size_t email_len, const uint8_t *password, size_t password_len,
    struct zos_fb_workspace *workspace, struct zos_fb_identity *identity);

#endif
