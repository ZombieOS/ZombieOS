#include "firebase.h"

/* Public browser key from ZombieOS/Main-ZombieOS-Website, js/cleaned/firebase.js.
 * Firebase identifies the project with this public value. It authorizes no user. */
static const char host[] = "identitytoolkit.googleapis.com";
static const char request_line[] =
    "POST /v1/accounts:signInWithPassword?key=AIzaSyDG0hSabeqYdGgSISOgvSnkOwATXDLiV9g HTTP/1.1\r\n";
static const char headers[] =
    "Host: identitytoolkit.googleapis.com\r\n"
    "Content-Type: application/json\r\nAccept: application/json\r\n"
    "Accept-Encoding: identity\r\nConnection: close\r\nContent-Length: ";

struct bytes { uint8_t *p; size_t n, cap; };
struct span { const uint8_t *p; size_t n; };

static void erase(void *p, size_t n) {
    volatile uint8_t *v = p;
    while (n--) *v++ = 0;
}

static int put(struct bytes *b, const void *src, size_t n) {
    const uint8_t *s = src;
    if (n > b->cap - b->n) return 0;
    while (n--) b->p[b->n++] = *s++;
    return 1;
}

#define LIT(b, s) put((b), (s), sizeof(s) - 1)

static int equal(struct span s, const char *literal, int fold) {
    size_t i = 0;
    for (; i < s.n && literal[i]; ++i) {
        unsigned a = s.p[i], b = (uint8_t)literal[i];
        if (fold && a >= 'A' && a <= 'Z') a += 'a' - 'A';
        if (a != b) return 0;
    }
    return i == s.n && !literal[i];
}

static int utf8_width(const uint8_t *p, size_t n) {
    if (!n) return 0;
    uint8_t a = p[0];
    if (a < 0x80) return 1;
    unsigned count = a >= 0xf0 ? 4 : (a >= 0xe0 ? 3 : 2);
    if (a < 0xc2 || a > 0xf4 || n < count) return 0;
    for (unsigned i = 1; i < count; ++i)
        if ((p[i] & 0xc0) != 0x80) return 0;
    if ((a == 0xe0 && p[1] < 0xa0) || (a == 0xed && p[1] > 0x9f) ||
        (a == 0xf0 && p[1] < 0x90) || (a == 0xf4 && p[1] > 0x8f)) return 0;
    return (int)count;
}

static int email_shape(const uint8_t *p, size_t n) {
    size_t at = n;
    if (!p || n < 3 || n >= ZOS_FB_EMAIL_CAP) return 0;
    for (size_t i = 0; i < n;) {
        int width = utf8_width(p + i, n - i);
        if (!width || p[i] <= ' ' || p[i] == 127) return 0;
        if (p[i] == '@') {
            if (at != n) return 0;
            at = i;
        }
        i += (size_t)width;
    }
    return at > 0 && at < n - 1;
}

static int quote(struct bytes *out, const uint8_t *p, size_t n) {
    static const char hex[] = "0123456789abcdef";
    if (!LIT(out, "\"")) return 0;
    while (n) {
        int width = utf8_width(p, n);
        if (!width) return 0;
        if (*p < 0x20) {
            uint8_t esc[] = {'\\','u','0','0',(uint8_t)hex[*p >> 4],(uint8_t)hex[*p & 15]};
            if (!put(out, esc, sizeof esc)) return 0;
        } else {
            if ((*p == '"' || *p == '\\') && !LIT(out, "\\")) return 0;
            if (!put(out, p, (size_t)width)) return 0;
        }
        p += width;
        n -= (size_t)width;
    }
    return LIT(out, "\"");
}

static int build(struct zos_fb_workspace *w, struct span email, struct span password, size_t *length) {
    struct bytes body = {w->response, 0, sizeof w->response};
    struct bytes req = {w->request, 0, sizeof w->request};
    if (!LIT(&body, "{\"email\":") || !quote(&body, email.p, email.n) ||
        !LIT(&body, ",\"password\":") || !quote(&body, password.p, password.n) ||
        !LIT(&body, ",\"returnSecureToken\":true}")) return 0;
    if (!LIT(&req, request_line) || !LIT(&req, headers)) return 0;
    uint8_t digits[12];
    size_t n = body.n, i = sizeof digits;
    do { digits[--i] = (uint8_t)('0' + n % 10); n /= 10; } while (n);
    if (!put(&req, digits + i, sizeof digits - i) || !LIT(&req, "\r\n\r\n") ||
        !put(&req, body.p, body.n)) return 0;
    erase(body.p, body.n);
    *length = req.n;
    return 1;
}

struct cursor { const uint8_t *p, *end; };

enum line_state { LINE_INCOMPLETE, LINE_READY, LINE_INVALID };

static enum line_state line(struct cursor *c, struct span *s) {
    const uint8_t *start = c->p;
    while (c->p < c->end) {
        uint8_t ch = *c->p++;
        if (ch == '\r') {
            if (c->p == c->end) return LINE_INCOMPLETE;
            if (*c->p++ != '\n') return LINE_INVALID;
            *s = (struct span){start, (size_t)(c->p - start) - 2};
            return LINE_READY;
        }
        if (ch == '\n') return LINE_INVALID;
    }
    return LINE_INCOMPLETE;
}

static int hex_digit(uint8_t ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static int decimal(uint8_t c) { return c >= '0' && c <= '9'; }

static int number(struct span s, unsigned radix, size_t *out) {
    size_t v = 0;
    if (!s.n) return 0;
    for (size_t i = 0; i < s.n; ++i) {
        int d = hex_digit(s.p[i]);
        if (d < 0 || (unsigned)d >= radix || v > (SIZE_MAX - (unsigned)d) / radix) return 0;
        v = v * radix + (unsigned)d;
    }
    *out = v;
    return 1;
}

static int tokenchar(uint8_t a) {
    static const char symbols[] = "!#$%&'*+-.^_`|~";
    if ((a >= 'A' && a <= 'Z') || (a >= 'a' && a <= 'z') || decimal(a)) return 1;
    for (size_t i = 0; i < sizeof symbols - 1; ++i)
        if (a == (uint8_t)symbols[i]) return 1;
    return 0;
}

static int header(struct span s, struct span *name, struct span *value) {
    size_t i = 0;
    while (i < s.n && tokenchar(s.p[i])) ++i;
    if (!i || i >= s.n || s.p[i] != ':') return 0;
    *name = (struct span){s.p, i};
    ++i;
    while (i < s.n && (s.p[i] == ' ' || s.p[i] == '\t')) ++i;
    while (s.n > i && (s.p[s.n-1] == ' ' || s.p[s.n-1] == '\t')) --s.n;
    *value = (struct span){s.p + i, s.n - i};
    for (; i < s.n; ++i)
        if ((s.p[i] < ' ' && s.p[i] != '\t') || s.p[i] == 127) return 0;
    return 1;
}

/* Accept the HTTP chunk extension grammar without interpreting extensions. */
static int chunk_size(struct span s, size_t *length) {
    size_t i = 0;
    while (i < s.n && hex_digit(s.p[i]) >= 0) ++i;
    if (!number((struct span){s.p, i}, 16, length)) return 0;
    while (i < s.n) {
        while (i < s.n && (s.p[i] == ' ' || s.p[i] == '\t')) ++i;
        if (i == s.n || s.p[i++] != ';') return 0;
        while (i < s.n && (s.p[i] == ' ' || s.p[i] == '\t')) ++i;
        size_t start = i;
        while (i < s.n && tokenchar(s.p[i])) ++i;
        if (start == i) return 0;
        while (i < s.n && (s.p[i] == ' ' || s.p[i] == '\t')) ++i;
        if (i == s.n || s.p[i] == ';') continue;
        if (s.p[i++] != '=') return 0;
        while (i < s.n && (s.p[i] == ' ' || s.p[i] == '\t')) ++i;
        if (i < s.n && s.p[i] == '"') {
            ++i;
            for (;;) {
                if (i == s.n) return 0;
                uint8_t ch = s.p[i++];
                if (ch == '"') break;
                if (ch == '\\') {
                    if (i == s.n) return 0;
                    ch = s.p[i++];
                }
                if ((ch < 32 && ch != '\t') || ch == 127) return 0;
            }
        } else {
            start = i;
            while (i < s.n && tokenchar(s.p[i])) ++i;
            if (start == i) return 0;
        }
    }
    return 1;
}

static enum zos_fb_frame incomplete_line(enum line_state state) {
    return state == LINE_INVALID ? ZOS_FB_FRAME_INVALID : ZOS_FB_FRAME_MORE;
}

static enum zos_fb_frame chunks(struct cursor c, struct span *body, uint8_t *dst) {
    struct bytes out = {dst, 0, (size_t)(c.end - c.p)};
    struct span s, name, value;
    for (;;) {
        enum line_state state = line(&c, &s);
        if (state != LINE_READY) return incomplete_line(state);
        size_t length;
        if (!chunk_size(s, &length) || length > ZOS_FB_RESPONSE_CAP) return ZOS_FB_FRAME_INVALID;
        if (!length) break;
        if (length > (size_t)(c.end - c.p)) return ZOS_FB_FRAME_MORE;
        if (dst && !put(&out, c.p, length)) return ZOS_FB_FRAME_INVALID;
        c.p += length;
        if (c.p == c.end) return ZOS_FB_FRAME_MORE;
        if (*c.p++ != '\r') return ZOS_FB_FRAME_INVALID;
        if (c.p == c.end) return ZOS_FB_FRAME_MORE;
        if (*c.p++ != '\n') return ZOS_FB_FRAME_INVALID;
    }
    for (;;) {
        enum line_state state = line(&c, &s);
        if (state != LINE_READY) return incomplete_line(state);
        if (!s.n) {
            if (c.p != c.end) return ZOS_FB_FRAME_INVALID;
            *body = (struct span){dst, out.n};
            return ZOS_FB_FRAME_COMPLETE;
        }
        if (!header(s, &name, &value) || equal(name, "content-length", 1) ||
            equal(name, "transfer-encoding", 1) || equal(name, "content-encoding", 1))
            return ZOS_FB_FRAME_INVALID;
    }
}

static enum zos_fb_frame frame(const uint8_t *buf, size_t n, unsigned *status,
                               struct span *body, uint8_t *writable) {
    if (!n) return ZOS_FB_FRAME_MORE;
    if (!buf || n > ZOS_FB_RESPONSE_CAP) return ZOS_FB_FRAME_INVALID;
    struct cursor c = {buf, buf + n};
    struct span s, name, value;
    enum line_state state = line(&c, &s);
    if (state != LINE_READY) return incomplete_line(state);
    if (s.n < 12 || !equal((struct span){s.p, 9}, "HTTP/1.1 ", 0) ||
        !decimal(s.p[9]) || !decimal(s.p[10]) || !decimal(s.p[11]) ||
        (s.n > 12 && s.p[12] != ' ')) return ZOS_FB_FRAME_INVALID;
    for (size_t i = 12; i < s.n; ++i)
        if (s.p[i] < ' ' || s.p[i] == 127) return ZOS_FB_FRAME_INVALID;
    *status = (s.p[9]-'0')*100u + (s.p[10]-'0')*10u + s.p[11]-'0';
    if (*status < 200 || *status > 599) return ZOS_FB_FRAME_INVALID;
    size_t content_len = 0;
    int have_len = 0, chunked = 0, encoding = 0;
    for (;;) {
        state = line(&c, &s);
        if (state != LINE_READY) return incomplete_line(state);
        if (!s.n) break;
        if (!header(s, &name, &value)) return ZOS_FB_FRAME_INVALID;
        if (equal(name, "content-length", 1)) {
            if (have_len || chunked || !number(value, 10, &content_len)) return ZOS_FB_FRAME_INVALID;
            have_len = 1;
        } else if (equal(name, "transfer-encoding", 1)) {
            if (chunked || have_len || !equal(value, "chunked", 1)) return ZOS_FB_FRAME_INVALID;
            chunked = 1;
        } else if (equal(name, "content-encoding", 1)) {
            if (encoding || !equal(value, "identity", 1)) return ZOS_FB_FRAME_INVALID;
            encoding = 1;
        }
    }
    if (chunked) return chunks(c, body, writable ? writable + (c.p - buf) : 0);
    *body = (struct span){c.p, (size_t)(c.end - c.p)};
    if (!have_len) return ZOS_FB_FRAME_EOF;
    if (content_len > ZOS_FB_RESPONSE_CAP - (size_t)(c.p - buf) ||
        body->n > content_len) return ZOS_FB_FRAME_INVALID;
    return body->n == content_len ? ZOS_FB_FRAME_COMPLETE : ZOS_FB_FRAME_MORE;
}

enum zos_fb_frame zos_fb_http_frame(const uint8_t *response, size_t len) {
    struct span body;
    unsigned status;
    enum zos_fb_frame state = frame(response, len, &status, &body, 0);
    if (state == ZOS_FB_FRAME_MORE && len == ZOS_FB_RESPONSE_CAP) return ZOS_FB_FRAME_INVALID;
    return state;
}

struct text_out { uint8_t *p; size_t cap, n; int control; };

static void append_text(struct text_out *o, const uint8_t *p, size_t n) {
    if (!o) return;
    if (n == 1 && (*p < ' ' || *p == 127)) o->control = 1;
    for (size_t i = 0; i < n; ++i) {
        if (o->n < o->cap) o->p[o->n] = p[i];
        ++o->n;
    }
}

static int take(struct cursor *c, uint8_t ch) {
    if (c->p == c->end || *c->p != ch) return 0;
    ++c->p;
    return 1;
}

static void whitespace(struct cursor *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\r' ||
           *c->p == '\n' || *c->p == '\t')) ++c->p;
}

static int unit(struct cursor *c, uint32_t *value) {
    if (c->end - c->p < 4) return 0;
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        int d = hex_digit(*c->p++);
        if (d < 0) return 0;
        v = (v << 4) | (uint32_t)d;
    }
    *value = v;
    return 1;
}

static int unicode_escape(struct cursor *c, struct text_out *out) {
    uint32_t v, tail;
    if (!unit(c, &v)) return 0;
    if (v >= 0xd800 && v <= 0xdbff) {
        if (!take(c, '\\') || !take(c, 'u') || !unit(c, &tail) ||
            tail < 0xdc00 || tail > 0xdfff) return 0;
        v = 0x10000 + ((v - 0xd800) << 10) + tail - 0xdc00;
    } else if (v >= 0xdc00 && v <= 0xdfff) return 0;
    uint8_t bytes[4];
    size_t n = v < 0x80 ? 1 : (v < 0x800 ? 2 : (v < 0x10000 ? 3 : 4));
    for (size_t i = n-1; i; --i) { bytes[i] = (uint8_t)(0x80 | (v & 63)); v >>= 6; }
    static const uint8_t prefix[] = {0,0,0xc0,0xe0,0xf0};
    bytes[0] = (uint8_t)(prefix[n] | v);
    append_text(out, bytes, n);
    return 1;
}

static int json_string(struct cursor *c, struct text_out *out) {
    if (!take(c, '"')) return 0;
    while (c->p < c->end) {
        if (take(c, '"')) return 1;
        if (!take(c, '\\')) {
            int width = utf8_width(c->p, (size_t)(c->end - c->p));
            if (!width || *c->p < ' ') return 0;
            append_text(out, c->p, (size_t)width);
            c->p += width;
            continue;
        }
        if (c->p == c->end) return 0;
        uint8_t ch = *c->p++;
        switch (ch) {
        case 'u': if (!unicode_escape(c, out)) return 0; continue;
        case 'n': ch = '\n'; break;
        case 'r': ch = '\r'; break;
        case 't': ch = '\t'; break;
        case 'b': ch = 8; break;
        case 'f': ch = 12; break;
        case '"': case '\\': case '/': break;
        default: return 0;
        }
        append_text(out, &ch, 1);
    }
    return 0;
}

enum field { F_UNKNOWN, F_UID, F_EMAIL, F_TOKEN, F_MFA, F_ERROR, F_MESSAGE };
enum scope { IGNORE, TOP, ERROR_OBJ };
struct parsed {
    struct zos_fb_identity identity;
    uint8_t message[128];
    size_t email_len, message_len;
    unsigned seen;
};

static enum field field_name(struct span key, enum scope scope) {
    if (scope == ERROR_OBJ && equal(key, "message", 0)) return F_MESSAGE;
    if (scope != TOP) return F_UNKNOWN;
    if (equal(key, "localId", 0)) return F_UID;
    if (equal(key, "email", 0)) return F_EMAIL;
    if (equal(key, "idToken", 0)) return F_TOKEN;
    if (equal(key, "mfaPendingCredential", 0)) return F_MFA;
    if (equal(key, "error", 0)) return F_ERROR;
    return F_UNKNOWN;
}

static int value(struct cursor *, struct parsed *, enum field, unsigned);

static int object(struct cursor *c, struct parsed *p, enum scope scope, unsigned depth) {
    if (!take(c, '{') || depth > 16) return 0;
    whitespace(c);
    if (take(c, '}')) return 1;
    do {
        uint8_t key[24];
        struct text_out out = {key, sizeof key, 0, 0};
        whitespace(c);
        int ok = json_string(c, &out);
        enum field f = ok && out.n <= out.cap ? field_name((struct span){key, out.n}, scope) : F_UNKNOWN;
        erase(key, sizeof key);
        if (!ok) return 0;
        whitespace(c);
        if (!take(c, ':') || !value(c, p, f, depth + 1)) return 0;
        whitespace(c);
    } while (take(c, ','));
    return take(c, '}');
}

static int skip_literal(struct cursor *c, const char *lit) {
    while (*lit)
        if (!take(c, (uint8_t)*lit++)) return 0;
    return 1;
}

static int digits(struct cursor *c) {
    const uint8_t *start = c->p;
    while (c->p != c->end && decimal(*c->p)) ++c->p;
    return start != c->p;
}

static int json_number(struct cursor *c) {
    take(c, '-');
    if (!take(c, '0') && !digits(c)) return 0;
    if (take(c, '.') && !digits(c)) return 0;
    if (take(c, 'e') || take(c, 'E')) {
        if (!take(c, '+')) take(c, '-');
        if (!digits(c)) return 0;
    }
    return 1;
}

static int value(struct cursor *c, struct parsed *p, enum field f, unsigned depth) {
    if (depth > 16) return 0;
    whitespace(c);
    if (c->p == c->end) return 0;
    if (f != F_UNKNOWN) {
        unsigned flag = 1u << f;
        if (p->seen & flag) return 0;
        p->seen |= flag;
        if (f == F_ERROR) return object(c, p, ERROR_OBJ, depth);
        struct text_out out = {0,0,0,0};
        if (f == F_UID) {out.p = (uint8_t *)p->identity.uid; out.cap = sizeof p->identity.uid - 1;}
        if (f == F_EMAIL) {out.p = (uint8_t *)p->identity.email; out.cap = sizeof p->identity.email - 1;}
        if (f == F_MESSAGE) {out.p = p->message; out.cap = sizeof p->message;}
        if (!json_string(c, &out) || !out.n || out.control) return 0;
        if ((f == F_UID || f == F_EMAIL) && out.n > out.cap) return 0;
        if (f == F_EMAIL) p->email_len = out.n;
        if (f == F_MESSAGE) p->message_len = out.n < out.cap ? out.n : out.cap;
        return 1;
    }
    switch (*c->p) {
    case '"': return json_string(c, 0);
    case '{': return object(c, p, IGNORE, depth);
    case '[':
        ++c->p;
        whitespace(c);
        if (take(c, ']')) return 1;
        do {
            if (!value(c, p, F_UNKNOWN, depth+1)) return 0;
            whitespace(c);
        } while (take(c, ','));
        return take(c, ']');
    case 'n': return skip_literal(c, "null");
    case 't': return skip_literal(c, "true");
    case 'f': return skip_literal(c, "false");
    default: return json_number(c);
    }
}

static enum zos_fb_result service_error(const struct parsed *p) {
    struct span message = {p->message, 0};
    while (message.n < p->message_len && message.p[message.n] != ' ' &&
           message.p[message.n] != ':') ++message.n;
    if (equal(message, "TOO_MANY_ATTEMPTS_TRY_LATER", 0) ||
        equal(message, "QUOTA_EXCEEDED", 0)) return ZOS_FB_RATE_LIMITED;
    if (equal(message, "OPERATION_NOT_ALLOWED", 0) ||
        equal(message, "PASSWORD_LOGIN_DISABLED", 0)) return ZOS_FB_PROVIDER_DISABLED;
    if (equal(message, "MFA_REQUIRED", 0)) return ZOS_FB_MFA_REQUIRED;
    if (equal(message, "API_KEY_INVALID", 0) || equal(message, "PROJECT_NOT_FOUND", 0) ||
        equal(message, "CONFIGURATION_NOT_FOUND", 0)) return ZOS_FB_CONFIG_ERROR;
    if (equal(message, "INVALID_LOGIN_CREDENTIALS", 0) || equal(message, "INVALID_PASSWORD", 0) ||
        equal(message, "EMAIL_NOT_FOUND", 0) || equal(message, "INVALID_EMAIL", 0) ||
        equal(message, "USER_DISABLED", 0) || equal(message, "INVALID_CREDENTIAL", 0)) return ZOS_FB_DENIED;
    return ZOS_FB_PROTOCOL_ERROR;
}

static uint8_t ascii_lower(uint8_t c) {
    return c >= 'A' && c <= 'Z' ? (uint8_t)(c + 'a' - 'A') : c;
}

static enum zos_fb_result classify(unsigned status, struct span body, struct span submitted,
                                   struct parsed *p) {
    if (status == 429) return ZOS_FB_RATE_LIMITED;
    if (status >= 500 && status <= 599) return ZOS_FB_TEMPORARY;
    /* The Identity Toolkit API can forbid an application key (for example a
     * web-only referrer restriction). Its password rejections use HTTP 400. */
    if (status == 403) return ZOS_FB_CONFIG_ERROR;
    if (status != 200 && status != 400 && status != 401) return ZOS_FB_PROTOCOL_ERROR;
    struct cursor c = {body.p, body.p + body.n};
    whitespace(&c);
    if (!object(&c, p, TOP, 0)) return ZOS_FB_PROTOCOL_ERROR;
    whitespace(&c);
    if (c.p != c.end) return ZOS_FB_PROTOCOL_ERROR;
    if (p->seen & (1u << F_ERROR))
        return status == 200 ? ZOS_FB_PROTOCOL_ERROR : service_error(p);
    if (status != 200) return ZOS_FB_PROTOCOL_ERROR;
    if (p->seen & (1u << F_MFA)) return ZOS_FB_MFA_REQUIRED;
    unsigned required = (1u << F_UID) | (1u << F_EMAIL) | (1u << F_TOKEN);
    if ((p->seen & required) != required ||
        !email_shape((const uint8_t *)p->identity.email, p->email_len) ||
        submitted.n != p->email_len) return ZOS_FB_PROTOCOL_ERROR;
    for (size_t i = 0; i < submitted.n; ++i)
        if (ascii_lower(submitted.p[i]) != ascii_lower((uint8_t)p->identity.email[i]))
            return ZOS_FB_PROTOCOL_ERROR;
    return ZOS_FB_OK;
}

enum zos_fb_result zos_fb_sign_in(
    zos_fb_exchange exchange, void *opaque,
    const uint8_t *email, size_t email_len, const uint8_t *password, size_t password_len,
    struct zos_fb_workspace *w, struct zos_fb_identity *identity) {
    struct parsed parsed = {0};
    struct span address = {email, email_len};
    enum zos_fb_result result = ZOS_FB_INVALID_INPUT;
    if (identity) erase(identity, sizeof *identity);
    if (!w) return result;
    if (!identity || !email_shape(email, email_len) || !password || !password_len ||
        password_len > 1024) goto done;
    size_t request_len, response_len = 0;
    if (!build(w, address, (struct span){password, password_len}, &request_len)) goto done;
    if (!exchange) { result = ZOS_FB_TRANSPORT_ERROR; goto done; }
    enum zos_fb_transport_result tr = exchange(opaque, host, w->request, request_len,
                                               w->response, sizeof w->response, &response_len);
    erase(w->request, request_len);
    if (tr != ZOS_FB_TRANSPORT_VERIFIED) {
        result = tr == ZOS_FB_TRANSPORT_CERT_ERROR ? ZOS_FB_CERT_ERROR : ZOS_FB_TRANSPORT_ERROR;
        goto done;
    }
    unsigned status;
    struct span body;
    result = ZOS_FB_PROTOCOL_ERROR;
    enum zos_fb_frame framed = frame(w->response, response_len, &status, &body, w->response);
    if (framed != ZOS_FB_FRAME_COMPLETE && framed != ZOS_FB_FRAME_EOF) goto done;
    result = classify(status, body, address, &parsed);
    if (result == ZOS_FB_OK) *identity = parsed.identity;
done:
    erase(&parsed, sizeof parsed);
    erase(w, sizeof *w);
    return result;
}
