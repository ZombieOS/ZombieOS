/* Paint the built-in indexed artwork straight into the kernel framebuffer. */
#include "zsharp_kernel_runtime.h"
#include <limine.h>
#include <string.h>
#include "compositor.h"

extern const uint8_t *zos_kernel_file(size_t *);
extern bool zos_ui_load_font(const uint8_t *, size_t);
static const uint8_t *wallpaper;
static size_t wallpaper_size;
extern uint32_t zos_fb_pack_rgb(uint32_t rgb);
extern const struct limine_framebuffer *zos_ui_framebuffer(void);

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* Walk the length-delimited trailers once, before the desktop starts. Limine's
 * original file stays resident on installed and live boots, even after eject. */
bool zos_desktop_assets_init(void) {
    size_t n = 0;
    const uint8_t *file = zos_kernel_file(&n);
    if (!file || n < 16 || memcmp(file+n-16, "ZOS51FW1", 8)) return false;
    size_t wlan = le32(file+n-8);
    if (wlan > n-16) return false;
    n -= 16 + wlan;
    if (n < 12 || memcmp(file+n-12, "ZOSBTFW1", 8)) return false;
    size_t bt = le32(file+n-4);
    if (bt > n-12) return false;
    n -= 12 + bt;
    if (n < 16 || memcmp(file+n-16, "ZOSART01", 8)) return false;
    size_t bmp = le32(file+n-8), atlas = le32(file+n-4);
    if (!bmp || bmp > n-16 || atlas > n-16-bmp) return false;
    const uint8_t *font = file + (n-16-atlas);
    if (!zos_ui_load_font(font, atlas)) return false;
    wallpaper = font - bmp;
    wallpaper_size = bmp;
    return true;
}

void zos_draw_backdrop(void) {
    const struct limine_framebuffer *fb = zos_ui_framebuffer();
    if (!fb || !fb->width || !fb->height) return;
    const uint8_t *bmp = wallpaper;
    const size_t size = wallpaper_size;
    const unsigned palette_offset = 14 + 40;
    if (size < palette_offset + 1024 || bmp[0] != 'B' || bmp[1] != 'M' ||
        le32(bmp + 14) != 40 || le32(bmp + 26) != 0x00080001 || le32(bmp + 30) != 0)
        return;
    const uint32_t width = le32(bmp + 18), height = le32(bmp + 22);
    const uint32_t offset = le32(bmp + 10);
    if (!width || width > 8192 || !height || height > 8192 ||
        offset < palette_offset + 1024 || offset > size) return;
    const unsigned stride = (width + 3) & ~3u;
    if ((uint64_t)stride * height > size - offset) return;

    uint32_t palette[256];
    for (unsigned i = 0; i < 256; ++i) {
        const uint8_t *bgr = bmp + palette_offset + 4 * i;
        palette[i] = zos_fb_pack_rgb((uint32_t)bgr[2] << 16 | (uint32_t)bgr[1] << 8 | bgr[0]);
    }

    /* Fit the image to each physical output independently. The desktop surface
     * includes all outputs, but damaged rectangles are in desktop coordinates. */
    struct zos_pixel_bounds clip = zos_ui_bounds();
    unsigned count = (unsigned)zos_ui_output(0, 0);
    for (unsigned i = 0; i < count; ++i) {
        uintptr_t left = zos_ui_output(i, 3), w = zos_ui_output(i, 1), h = zos_ui_output(i, 2);
        if (!w || !h) continue;
        uintptr_t x1 = clip.left > left ? clip.left : left;
        uintptr_t x2 = clip.right < left + w ? clip.right : left + w;
        uintptr_t bottom = clip.bottom < h ? clip.bottom : h;
        if (x1 >= x2 || clip.top >= bottom) continue;
        zos_ui_damage(x1, clip.top, x2 - x1, bottom - clip.top);
        const uint64_t sw = (uint64_t)width << 16, sh = (uint64_t)height << 16;
        const uint64_t dx = sw / w, dy = sh / h, step = dx < dy ? dx : dy;
        const uint64_t x0 = (sw - step * w + step) / 2 + (x1 - left) * step;
        uint64_t sy = (sh - step * h + step) / 2 + clip.top * step;
        for (uintptr_t y = clip.top; y < bottom; ++y, sy += step) {
            const uint8_t *src = bmp + offset + (height - 1 - (sy >> 16)) * stride;
            volatile uint32_t *dest = (volatile uint32_t *)((uint8_t *)fb->address + y * fb->pitch);
            uint64_t sx = x0;
            for (uintptr_t x = x1; x < x2; ++x, sx += step)
                dest[x] = palette[src[sx >> 16]];
        }
    }
}
