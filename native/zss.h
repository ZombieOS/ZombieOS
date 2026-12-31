#ifndef ZOS_ZSS_H
#define ZOS_ZSS_H

/* Native Z# window styles are read from authenticated package resources.
 * Parse bounded spans, including files without a trailing NUL. Unknown CSS
 * declarations and compound selectors do not alter a native control. */
#include "package.h"
#include <stdbool.h>

#define ZOS_ZSS_MAX_BYTES 65536u

struct zos_zss_style {
    uint32_t bg, fg, border;
    unsigned radius, font_px, padding;
    unsigned border_px, width, height;
    uint32_t caret, selection_bg, selection_fg;
    int align; /* -1 left, 0 center, 1 right */
    unsigned width_percent;
};

struct zss_token { const uint8_t *s; size_t n; };

static inline bool zss_word_char(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
}

static inline struct zss_token zss_next(struct zos_span *f) {
    while (f->size) {
        uint8_t c = f->data[0];
        if (c == ' ' || (c >= 9 && c <= 13)) {
            ++f->data; --f->size;
        } else if (c == '/' && f->size >= 2 && f->data[1] == '*') {
            size_t i = 2;
            while (i + 1 < f->size && !(f->data[i] == '*' && f->data[i+1] == '/')) ++i;
            if (i + 1 >= f->size) { f->size = 0; break; }
            f->data += i + 2; f->size -= i + 2;
        } else break;
    }
    if (!f->size) return (struct zss_token){0};
    const uint8_t *s = f->data;
    size_t n = 1;
    if (zss_word_char(*s) || *s == '#')
        while (n < f->size && zss_word_char(s[n])) ++n;
    f->data += n; f->size -= n;
    return (struct zss_token){s, n};
}

static inline bool zss_is(struct zss_token t, const char *s) {
    if (!s || !t.n) return false;
    for (size_t i = 0; i < t.n; ++i) if (!s[i] || t.s[i] != (uint8_t)s[i]) return false;
    return !s[t.n];
}

static inline bool zss_symbol(struct zss_token t, char c) {
    return t.n == 1 && t.s[0] == (uint8_t)c;
}

static inline bool zss_color(struct zss_token t, uint32_t *out) {
    if (t.n != 7 || t.s[0] != '#') return false;
    uint32_t rgb = 0;
    for (size_t i = 1; i < t.n; ++i) {
        unsigned c = t.s[i], d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return false;
        rgb = rgb * 16 + d;
    }
    *out = rgb;
    return true;
}

static inline bool zss_pixels(struct zss_token t, unsigned *out) {
    if (!t.n) return false;
    size_t digits = 0;
    unsigned v = 0;
    while (digits < t.n && t.s[digits] >= '0' && t.s[digits] <= '9') {
        if (v > 8192 / 10) return false;
        v = v * 10 + (unsigned)(t.s[digits++] - '0');
    }
    if (!digits) return false;
    if (t.n != digits) {
        if (t.n - digits != 2) return false;
        if (t.s[digits] == 'z' && t.s[digits+1] == 'u') v *= 4;
        else if (t.s[digits] != 'p' || t.s[digits+1] != 'x') return false;
    }
    if (v > 8192) return false;
    *out = v;
    return true;
}

static inline void zss_declaration(struct zos_zss_style *s, struct zss_token key,
                                   const struct zss_token *v, unsigned n) {
    if (n == 3 && zss_is(key, "border") && zss_is(v[1], "solid")) {
        unsigned width;
        uint32_t color;
        if (zss_pixels(v[0], &width) && zss_color(v[2], &color)) {
            s->border_px = width;
            s->border = color;
        }
    }
    if (n==2 && zss_is(key,"width") && zss_symbol(v[1],'%')) {
        unsigned percent=0;
        if (v[0].n<=3 && zss_pixels(v[0],&percent) && percent>0 && percent<=100) {
            s->width_percent=percent;
            s->width=0;
        }
        return;
    }
    if (n != 1) return;
    if (zss_is(key, "background") || zss_is(key, "background-color")) zss_color(v[0], &s->bg);
    else if (zss_is(key, "color")) zss_color(v[0], &s->fg);
    else if (zss_is(key, "caret-color")) zss_color(v[0], &s->caret);
    else if (zss_is(key, "selection-background")) zss_color(v[0], &s->selection_bg);
    else if (zss_is(key, "selection-color")) zss_color(v[0], &s->selection_fg);
    else if (zss_is(key, "text-align")) {
        if (zss_is(v[0], "left")) s->align = -1;
        else if (zss_is(v[0], "right")) s->align = 1;
        else if (zss_is(v[0], "center")) s->align = 0;
    }
    else if (zss_is(key, "border-color")) zss_color(v[0], &s->border);
    else if (zss_is(key, "border-radius")) zss_pixels(v[0], &s->radius);
    else if (zss_is(key, "font-size")) zss_pixels(v[0], &s->font_px);
    else if (zss_is(key, "padding")) zss_pixels(v[0], &s->padding);
    else if (zss_is(key, "width")) { if (zss_pixels(v[0], &s->width)) s->width_percent=0; }
    else if (zss_is(key, "height")) zss_pixels(v[0], &s->height);
}

static inline void zss_skip_block(struct zos_span *f) {
    unsigned depth = 1;
    while (depth && f->size) {
        struct zss_token t = zss_next(f);
        if (zss_symbol(t, '{')) ++depth;
        if (zss_symbol(t, '}')) --depth;
    }
}

static inline bool zss_selector(const struct zss_token *tokens, unsigned n, const char *window,
                                const char *element, const char *state) {
    if (n >= 4 && n <= 5 && zss_symbol(tokens[n-2], ':')) {
        if (!zss_is(tokens[n-1], state)) return false;
        n -= 2;
    }
    if ((n != 2 && n != 3) || !zss_symbol(tokens[0], '.')) return false;
    return (n == 2 || zss_is(tokens[1], window)) && zss_is(tokens[n-1], element);
}

static inline void zos_zss_apply(struct zos_span sheet, const char *window, const char *element,
                                 const char *state, struct zos_zss_style *style) {
    if (!sheet.data || sheet.size > ZOS_ZSS_MAX_BYTES || !element || !style) return;
    while (sheet.size) {
        struct zss_token selector[5], t;
        unsigned n = 0;
        while ((t = zss_next(&sheet)).n && !zss_symbol(t, '{')) {
            if (n < 5) selector[n] = t;
            ++n;
        }
        if (!t.n) break;
        if (!zss_selector(selector, n, window, element, state)) { zss_skip_block(&sheet); continue; }
        for (;;) {
            struct zss_token key = zss_next(&sheet);
            if (!key.n || zss_symbol(key, '}')) break;
            if (zss_symbol(key, ';')) continue;
            t = zss_next(&sheet);
            if (!t.n || zss_symbol(t, '}')) break;
            bool colon = zss_symbol(t, ':');
            struct zss_token values[3];
            n = 0;
            while ((t = zss_next(&sheet)).n && !zss_symbol(t, ';') && !zss_symbol(t, '}')) {
                if (n < 3) values[n] = t;
                ++n;
            }
            if (colon && t.n) zss_declaration(style, key, values, n);
            if (!t.n || zss_symbol(t, '}')) break;
        }
    }
}
#endif
