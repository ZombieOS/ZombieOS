#include "zsharp_kernel_runtime.h"
#include <limine.h>
#include "compositor.h"

extern const struct limine_framebuffer *zos_ui_framebuffer(void);
extern uint32_t zos_fb_pack_rgb(uint32_t rgb);
extern void __real_zk_graphics_text(uintptr_t, uintptr_t, const char *, uint32_t, uintptr_t);
extern void __real_zk_graphics_number(uintptr_t, uintptr_t, uint64_t, uint32_t, uintptr_t);

enum { FIRST_SIZE = 12, LAST_SIZE = 32, FIRST_CHAR = 32, LAST_CHAR = 126,
       CHAR_COUNT = LAST_CHAR - FIRST_CHAR + 1, SIZE_COUNT = LAST_SIZE - FIRST_SIZE + 1 };
struct __attribute__((packed)) glyph {
    uint32_t bitmap_offset;
    uint16_t advance_64;
    uint8_t width, height;
    int8_t left, top;
};
_Static_assert(sizeof(struct glyph) == 10, "font metric record ABI");

#if __STDC_HOSTED__
/* The standalone compositor tests link the identical atlas directly. */
extern const uint8_t zos_ui_atlas[];
#else
static const uint8_t *zos_ui_atlas;
bool zos_ui_load_font(const uint8_t *data, size_t bytes) {
    const struct glyph *metrics = (const void *)data;
    const size_t count = SIZE_COUNT * CHAR_COUNT;
    if (bytes < count * sizeof(*metrics)) return false;
    bytes -= count * sizeof(*metrics);
    for (size_t i = 0; i < count; ++i) {
        const struct glyph *g = &metrics[i];
        size_t pixels = ((size_t)g->width * g->height + 1) / 2;
        if (g->bitmap_offset > bytes || pixels > bytes - g->bitmap_offset) return false;
    }
    zos_ui_atlas = data;
    return true;
}
#endif

static const struct glyph *lookup(uintptr_t size, unsigned ch) {
    if (ch < FIRST_CHAR || ch > LAST_CHAR) ch = '?';
    const struct glyph *metrics = (const void *)zos_ui_atlas;
    return &metrics[(size - FIRST_SIZE) * CHAR_COUNT + ch - FIRST_CHAR];
}

struct ink {
    uint32_t pixel, rgb_mask;
    unsigned max[3], shift[3], channel[3];
};

static struct ink prepare_ink(const struct limine_framebuffer *fb, uint32_t rgb) {
    struct ink f = {
        .pixel = zos_fb_pack_rgb(rgb),
        .max = {(1u << fb->red_mask_size) - 1, (1u << fb->green_mask_size) - 1,
                (1u << fb->blue_mask_size) - 1},
        .shift = {fb->red_mask_shift, fb->green_mask_shift, fb->blue_mask_shift}
    };
    for (int i = 0; i < 3; ++i) {
        f.channel[i] = (f.pixel >> f.shift[i]) & f.max[i];
        f.rgb_mask |= f.max[i] << f.shift[i];
    }
    return f;
}

static uint32_t blend(const struct ink *ink, uint32_t old, uint32_t alpha) {
    uint32_t pixel = old & ~ink->rgb_mask;
    if (alpha == 15) return pixel | ink->pixel;
    for (int i = 0; i < 3; ++i) {
        uint32_t bg = (old >> ink->shift[i]) & ink->max[i];
        uint32_t mixed = (ink->channel[i] * alpha + bg * (15 - alpha) + 7) / 15;
        pixel |= mixed << ink->shift[i];
    }
    return pixel;
}

static void blit(const struct limine_framebuffer *fb, const struct glyph *g,
                 const struct ink *ink, uintptr_t x, uintptr_t y, uintptr_t right) {
    const uint8_t *bitmap = zos_ui_atlas + SIZE_COUNT * CHAR_COUNT * sizeof(*g) + g->bitmap_offset;
    // The SDK limits the framebuffer to 16384x16384; entry points check the
    // origins before narrowing, and glyph offsets are small signed bearings.
    int start_x = (int)x + g->left, start_y = (int)y + g->top;
    struct zos_pixel_bounds bounds = zos_ui_bounds();
    if (right > bounds.right) right = bounds.right;
    int x0 = start_x < 0 ? 0 : start_x, y0 = start_y < 0 ? 0 : start_y;
    int x1 = start_x + g->width, y1 = start_y + g->height;
    if (x0 < x1 && y0 < y1) zos_ui_damage(x0, y0, x1 - x0, y1 - y0);
    for (unsigned row = 0; row < g->height; ++row) {
        int py = start_y + (int)row;
        if (py < 0 || (uintptr_t)py < bounds.top) continue;
        if ((uintptr_t)py >= bounds.bottom) break;
        volatile uint32_t *line = (volatile uint32_t *)((uintptr_t)fb->address + (uintptr_t)py * fb->pitch);
        for (unsigned col = 0; col < g->width; ++col) {
            int px = start_x + (int)col;
            if (px < 0 || (uintptr_t)px < bounds.left) continue;
            if ((uintptr_t)px >= right) break;
            unsigned index = row * g->width + col;
            uint8_t pair = bitmap[index >> 1];
            uint8_t alpha = (index & 1) ? (pair & 15) : (pair >> 4);
            if (alpha) line[px] = blend(ink, line[px], alpha);
        }
    }
}

uint32_t zos_ui_glyph_width(uint8_t ch, uint32_t size) {
    if (size < FIRST_SIZE || size > LAST_SIZE) return 0;
    return (lookup(size, ch)->advance_64 + 32u) / 64u;
}

uint32_t zos_ui_glyph(uint8_t ch, uintptr_t x, uintptr_t y, uint32_t rgb,
                      uint32_t size, uintptr_t right) {
    const struct limine_framebuffer *fb = zos_ui_framebuffer();
    if (!fb || size < FIRST_SIZE || size > LAST_SIZE || y >= fb->height) return 0;
    if (right > fb->width) right = fb->width;
    const struct glyph *g = lookup(size, ch);
    uint32_t advance = (g->advance_64 + 32u) / 64u;
    if (x >= right || advance > right - x) return 0;
    struct ink ink = prepare_ink(fb, rgb);
    blit(fb, g, &ink, x, y, right);
    return advance;
}

void __wrap_zk_graphics_text(uintptr_t x, uintptr_t y, const char *s, uint32_t rgb, uintptr_t size) {
    if (size < FIRST_SIZE || size > LAST_SIZE) {
        __real_zk_graphics_text(x, y, s, rgb, size);
        return;
    }
    const struct limine_framebuffer *fb = zos_ui_framebuffer();
    if (!s || !fb || x >= fb->width || y >= fb->height) return;
    struct ink ink = prepare_ink(fb, rgb);
    uint32_t origin = (uint32_t)x * 64, pen = origin;
    for (; *s; ++s) {
        if (*s == '\n' || *s == '\r') {
            pen = origin;
            if (*s == '\n') y += size + size / 6;
            if (y >= fb->height) return;
        } else if ((pen + 32) / 64 < fb->width) {
            const struct glyph *g = lookup(size, (unsigned char)*s);
            blit(fb, g, &ink, (pen + 32) / 64, y, fb->width);
            pen += g->advance_64;
        }
    }
}

void __wrap_zk_graphics_number(uintptr_t x, uintptr_t y, uint64_t value, uint32_t rgb, uintptr_t size) {
    if (size < FIRST_SIZE || size > LAST_SIZE) {
        __real_zk_graphics_number(x, y, value, rgb, size);
        return;
    }
    char digits[21];
    char *p = digits + sizeof(digits) - 1;
    *p = '\0';
    do {
        *--p = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    __wrap_zk_graphics_text(x, y, p, rgb, size);
}

/* The lock clock reuses Inter's 32 px glyphs, with bilinear coverage at 2x or
 * 3x. Small captions share the usual text path. All inputs are trusted labels. */
static unsigned clock_coverage(const struct glyph *g, int x, int y) {
    if (x < 0 || y < 0 || x >= g->width || y >= g->height) return 0;
    unsigned i = (unsigned)y * g->width + (unsigned)x;
    const uint8_t *data = zos_ui_atlas + SIZE_COUNT * CHAR_COUNT * sizeof(*g) + g->bitmap_offset;
    uint8_t packed = data[i / 2];
    return i % 2 ? packed & 15 : packed >> 4;
}

void zos_ui_scaled_text(uintptr_t x, uintptr_t y, const char *s, uint32_t color,
                        unsigned size, unsigned scale, uintptr_t right) {
    const struct limine_framebuffer *fb = zos_ui_framebuffer();
    if (!s || !fb || x >= fb->width || y >= fb->height || size < FIRST_SIZE || size > LAST_SIZE ||
        scale < 1 || scale > 3) return;
    struct zos_pixel_bounds bounds = zos_ui_bounds();
    if (right > bounds.right) right = bounds.right;
    if (x >= right) return;
    zos_ui_damage(x, y, right - x, (size + 4) * scale);
    struct ink ink = prepare_ink(fb, color);
    uintptr_t pen64 = x * 64;
    for (; *s; ++s) {
        const struct glyph *g = lookup(size, (unsigned char)*s);
        if ((pen64 + 32) / 64 >= right) break;
        int left = (int)((pen64 + 32) / 64) + g->left * (int)scale;
        int top = (int)y + g->top * (int)scale;
        for (unsigned row = 0; row < (g->height + 1u) * scale; ++row) {
            int py = top + (int)row - (int)scale;
            if (py < 0 || (unsigned)py < bounds.top || (unsigned)py >= bounds.bottom) continue;
            uint32_t *line = (uint32_t *)((uintptr_t)fb->address + (unsigned)py * fb->pitch);
            for (unsigned col = 0; col < (g->width + 1u) * scale; ++col) {
                int px = left + (int)col - (int)scale;
                if (px < 0 || (unsigned)px < bounds.left || (unsigned)px >= right) continue;
                int u = (int)(col / scale) - 1, v = (int)(row / scale) - 1;
                unsigned wx = col % scale, wy = row % scale;
                unsigned a = clock_coverage(g,u,v)*(scale-wx) + clock_coverage(g,u+1,v)*wx;
                unsigned b = clock_coverage(g,u,v+1)*(scale-wx) + clock_coverage(g,u+1,v+1)*wx;
                unsigned alpha = (a*(scale-wy) + b*wy + scale*scale/2) / (scale*scale);
                if (alpha) line[px] = blend(&ink, line[px], alpha);
            }
        }
        pen64 += g->advance_64 * scale;
    }
}

void zos_lock_center_text(const char *s, uintptr_t y, uint32_t color, unsigned size, unsigned scale) {
    const struct limine_framebuffer *fb = zos_ui_framebuffer();
    if (!fb || y >= fb->height || size < FIRST_SIZE || size > LAST_SIZE || scale < 1 || scale > 3)
        return;
    uintptr_t width64 = 0;
    for (const char *p = s; *p; ++p) width64 += lookup(size, (unsigned char)*p)->advance_64 * scale;
    uintptr_t primary_width = zos_ui_output(0, 1);
    uintptr_t x = primary_width > (width64 + 32) / 64 ? (primary_width - (width64 + 32) / 64) / 2 : 0;
    if (scale == 1) {
        __wrap_zk_graphics_text(x, y, s, color, size);
        return;
    }
    zos_ui_scaled_text(x, y, s, color, size, scale, primary_width);
}
