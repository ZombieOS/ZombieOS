#include "firebase.h"
#include "app_stream.h"
#include "network.h"
#include "tcp.h"

int zos_tls_open(void);
int zos_tls_write(const uint8_t *data, size_t bytes);
int zos_tls_read(uint8_t *out, size_t bytes);
void zos_tls_close(void);
void zos_website_subject(const uint8_t *uid, size_t size, uint8_t out[32]);

/* The framebuffer/UI and this transport run on the same bootstrap CPU. */
static struct zos_fb_workspace scratch;

static void erase(void *p, size_t n) {
    volatile uint8_t *b = p;
    while (n--) *b++ = 0;
}

static bool expected_origin(const char *host) {
    static const char expected[] = "identitytoolkit.googleapis.com";
    if (!host) return false;
    for (size_t i = 0; i < sizeof expected; ++i)
        if (host[i] != expected[i]) return false;
    return true;
}

static enum zos_fb_transport_result exchange(void *unused, const char *host,
        const uint8_t *request, size_t request_len, uint8_t *buf, size_t capacity, size_t *out_len) {
    (void)unused;
    *out_len = 0;
    if (zos_app_stream_busy()) return ZOS_FB_TRANSPORT_UNAVAILABLE;
    uint32_t ip = zos_identity_addr();
    if (!expected_origin(host) || !ip || !zos_tcp_connect(ip, 443, 6000))
        return ZOS_FB_TRANSPORT_UNAVAILABLE;

    enum zos_fb_transport_result result = ZOS_FB_TRANSPORT_UNAVAILABLE;
    size_t used = 0;
    if (!zos_tls_open()) {
        result = ZOS_FB_TRANSPORT_CERT_ERROR;
    } else if (zos_tls_write(request, request_len) == (int)request_len) {
        uint64_t start = zos_net_now_ms();
        while (used < capacity && zos_net_now_ms() - start < 15000) {
            int n = zos_tls_read(buf + used, capacity - used);
            if (n < 0 || (size_t)n > capacity - used) break;
            used += (size_t)n;
            enum zos_fb_frame frame = zos_fb_http_frame(buf, used);
            if (frame == ZOS_FB_FRAME_COMPLETE || (n == 0 && frame == ZOS_FB_FRAME_EOF)) {
                result = ZOS_FB_TRANSPORT_VERIFIED;
                *out_len = used;
                break;
            }
            if (n == 0 || frame == ZOS_FB_FRAME_INVALID) break;
        }
    }
    zos_tls_close();
    zos_tcp_close();
    return result;
}

/* Layout returned to Z#: project+UID digest, 20-byte display label, label length.
 * Labels are cosmetic. Sign-in compares only the website-verified identity. */
uint32_t zos_site_identity(uintptr_t email, uint32_t email_len, uintptr_t password,
                           uint32_t password_len, uintptr_t out) {
    if (!out) return ZOS_FB_INVALID_INPUT;
    uint8_t *result = (uint8_t *)out;
    erase(result,53);
    struct zos_fb_identity id = {0};
    enum zos_fb_result rc = zos_fb_sign_in(exchange, NULL, (const uint8_t *)email, email_len,
        (const uint8_t *)password, password_len, &scratch, &id);
    if (rc == ZOS_FB_OK) {
        size_t n = 0;
        while (n < sizeof id.uid && id.uid[n]) ++n;
        if (!n || n == sizeof id.uid) {
            rc = ZOS_FB_PROTOCOL_ERROR;
        } else {
            zos_website_subject((const uint8_t *)id.uid, n, result);
            unsigned length = 0;
            for (size_t i = 0; i < sizeof id.email && length < 20; ++i) {
                uint8_t c = (uint8_t)id.email[i];
                if (!c || c == '@') break;
                bool valid = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                             (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
                result[32+length++] = valid ? c : '_';
            }
            if (!length) {
                static const char fallback[] = "ZOS user";
                for (size_t i = 0; i < sizeof fallback-1; i++) result[32+length++] = fallback[i];
            }
            result[52] = (uint8_t)length;
        }
    }
    erase(&id,sizeof id);
    return rc;
}
