/* Retain the SDK's pixel conversion, framebuffer validation and normal fast
 * paths. Adapt its graphics entry points for a clipped desktop backbuffer. */
#define zk_graphics_clear stock_clear
#define zk_graphics_rectangle stock_rect
#define zk_graphics_circle stock_circle
#define zk_graphics_text stock_text
#define zk_graphics_number stock_number
#include "kernel_runtime.c"
#undef zk_graphics_clear
#undef zk_graphics_rectangle
#undef zk_graphics_circle
#undef zk_graphics_text
#undef zk_graphics_number
#include "compositor.h"
#include "desktop_pages.h"

enum { MAX_OUTPUTS = 8, MAX_DESKTOP_WIDTH = 16384 };
struct output {
    struct limine_framebuffer *fb;
    unsigned left;
    bool same_format, presented;
    uint8_t digital_input;
    char name[14];
};
static struct output outputs[MAX_OUTPUTS];
static unsigned output_count;
static struct limine_framebuffer *display;
static struct limine_framebuffer desktop, viewport, game;
static uintptr_t view_x, view_y;
static struct zos_pixel_bounds clip;
static bool clipped, tried_frame, tried_game;
enum { GAME_WIDTH = 960, GAME_HEIGHT = 600, MAX_HEIGHT = 16384 };
/* The SDK accepts at most 16384 pixels on either axis. A zero right bound
 * marks a clean row. Reads/writes to the physical display respect its pitch. */
static struct span { uint16_t left, right; } *dirty;
static uintptr_t dirty_first = MAX_HEIGHT, dirty_end;

static uintptr_t smaller(uintptr_t a, uintptr_t b) { return a < b ? a : b; }
static uintptr_t larger(uintptr_t a, uintptr_t b) { return a > b ? a : b; }
static uintptr_t end_at(uintptr_t start, uintptr_t size) {
    return size > UINTPTR_MAX - start ? UINTPTR_MAX : start + size;
}
static uint32_t *pixel_at(const struct limine_framebuffer *fb, uintptr_t x, uintptr_t y) {
    return (uint32_t *)((uintptr_t)fb->address + y * fb->pitch) + x;
}

struct zos_pixel_bounds zos_ui_bounds(void) {
    if (clipped) return clip;
    return (struct zos_pixel_bounds){0, 0, screen ? screen->width : 0, screen ? screen->height : 0};
}

static struct zos_pixel_bounds restrict_box(uintptr_t x, uintptr_t y, uintptr_t w, uintptr_t h) {
    struct zos_pixel_bounds b = zos_ui_bounds();
    b.left = larger(b.left, x);
    b.top = larger(b.top, y);
    b.right = smaller(b.right, end_at(x, w));
    b.bottom = smaller(b.bottom, end_at(y, h));
    return b;
}

struct zos_clip_state zos_ui_push_clip(uintptr_t x,uintptr_t y,uintptr_t w,uintptr_t h) {
    struct zos_clip_state saved={clip,clipped};
    clip=restrict_box(x,y,w,h);
    clipped=true;
    return saved;
}
void zos_ui_pop_clip(struct zos_clip_state saved) {
    clip=saved.previous;
    clipped=saved.active;
}

void zos_ui_damage(uintptr_t x, uintptr_t y, uintptr_t w, uintptr_t h) {
    if (!desktop.address || !screen || screen == &game) return;
    struct zos_pixel_bounds b = restrict_box(x, y, w, h);
    if (b.left >= b.right || b.top >= b.bottom) return;
    uintptr_t top = view_y + b.top, bottom = view_y + b.bottom;
    uint16_t left = (uint16_t)(view_x + b.left), right = (uint16_t)(view_x + b.right);
    dirty_first = smaller(dirty_first, top);
    dirty_end = larger(dirty_end, bottom);
    for (uintptr_t row = top; row < bottom; ++row) {
        struct span *s = &dirty[row];
        if (!s->right || left < s->left) s->left = left;
        if (right > s->right) s->right = right;
    }
}

void zos_ui_full(void) {
    if (display) screen = desktop.address ? &desktop : display;
    view_x = view_y = 0;
    clipped = false;
}

uintptr_t zos_memory_bytes(uint8_t kind, uintptr_t dma_used) {
    if (kind == 8) return zos_desktop_allocation_bytes(desktop.address);
    if (kind == 9) return zos_desktop_allocation_bytes(game.address);
    return zos_desktop_memory_bytes(kind, dma_used);
}

static void report_memory(uintptr_t dma_used) {
    static const char *const fields[] = {
        "ZOS_RAM_ACCOUNT total=", " used=", " available=", " kernel=", " boot=",
        " dma=", " arena=", " pages=", " backbuffer=", " game=", " general_free="
    };
    for (uint8_t kind = 0; kind < sizeof(fields)/sizeof(*fields); ++kind) {
        zk_serial_write(fields[kind]);
        zk_serial_number(zos_memory_bytes(kind, dma_used));
    }
    zk_serial_write("\n");
}

/* Additional Limine scanouts may have different pitches or RGB masks. They
 * remain firmware-owned devices, even when they share a graphics adapter. */
static bool valid_output(const struct limine_framebuffer *fb) {
    if (!fb || !fb->address || ((uintptr_t)fb->address & 3) ||
        fb->memory_model != LIMINE_FRAMEBUFFER_RGB || fb->bpp != 32 ||
        fb->width < 640 || fb->height < 400 || fb->width > MAX_DESKTOP_WIDTH ||
        fb->height > MAX_HEIGHT || (fb->pitch & 3) || fb->pitch < 4 * fb->width ||
        fb->pitch > 1024 * 1024 || (uintptr_t)fb->address > UINTPTR_MAX - fb->pitch * fb->height)
        return false;
    uint8_t bits[] = {fb->red_mask_size, fb->green_mask_size, fb->blue_mask_size};
    uint8_t shifts[] = {fb->red_mask_shift, fb->green_mask_shift, fb->blue_mask_shift};
    uint32_t used = 0;
    for (unsigned i = 0; i < 3; ++i) {
        if (!bits[i] || bits[i] > 8 || bits[i] + shifts[i] > 32) return false;
        uint32_t mask = ((1u << bits[i]) - 1) << shifts[i];
        if (used & mask) return false;
        used |= mask;
    }
    return true;
}

static void read_display_id(struct output *o) {
    const uint8_t *edid = o->fb->edid;
    const uint8_t header[] = {0,255,255,255,255,255,255,0};
    if (!edid || o->fb->edid_size < 128) return;
    for (unsigned i = 0; i < sizeof header; ++i) if (edid[i] != header[i]) return;
    uint8_t sum = 0;
    for (unsigned i = 0; i < 128; ++i) sum += edid[i];
    if (sum) return;
    if (edid[18] == 1 && edid[19] >= 4 && (edid[20] & 0x80))
        o->digital_input = edid[20] & 15;
    for (unsigned pos = 54; pos < 126; pos += 18) {
        if (edid[pos] || edid[pos+1] || edid[pos+2] || edid[pos+3] != 0xfc || edid[pos+4]) continue;
        unsigned len = 0;
        const uint8_t *name = &edid[pos+5];
        while (len < 13 && name[len] >= 32 && name[len] < 127) ++len;
        while (len && name[len-1] == ' ') --len;
        for (unsigned i = 0; i < len; ++i) o->name[i] = (char)name[i];
        return;
    }
}

static void discover_outputs(void) {
    outputs[0].fb = display;
    outputs[0].same_format = true;
    output_count = 1;
    read_display_id(&outputs[0]);
    struct limine_framebuffer_response *reply = framebuffer_request.response;
    if (!reply || !reply->framebuffers) return;
    for (unsigned i = 0; i < reply->framebuffer_count && i < 128 && output_count < MAX_OUTPUTS; ++i) {
        struct limine_framebuffer *fb = reply->framebuffers[i];
        if (fb == display || !valid_output(fb) || fb->width > MAX_DESKTOP_WIDTH - desktop.width) continue;
        uintptr_t address = (uintptr_t)fb->address;
        bool duplicate = false;
        for (unsigned j = 0; j < output_count; ++j) {
            const struct limine_framebuffer *other = outputs[j].fb;
            uintptr_t base = (uintptr_t)other->address;
            if (address < end_at(base, other->pitch * other->height) &&
                base < address + fb->pitch * fb->height) duplicate = true;
        }
        if (duplicate) continue;
        struct output *o = &outputs[output_count++];
        o->left = desktop.width;
        o->fb = fb;
        o->same_format = fb->red_mask_shift == desktop.red_mask_shift && fb->red_mask_size == desktop.red_mask_size &&
                         fb->green_mask_shift == desktop.green_mask_shift && fb->green_mask_size == desktop.green_mask_size &&
                         fb->blue_mask_shift == desktop.blue_mask_shift && fb->blue_mask_size == desktop.blue_mask_size;
        read_display_id(o);
        desktop.width += fb->width;
        desktop.height = larger(desktop.height, fb->height);
    }
}

uintptr_t zos_ui_output(uint32_t index, uint32_t field) {
    if (field == 0) return output_count ? output_count : (screen != NULL);
    if (field == 7) return framebuffer_request.response ? framebuffer_request.response->framebuffer_count : 0;
    if (field >= 8 && field <= 10) return zos_firmware_display_info(field - 8);
    if (field == 5) {
        for (unsigned i = 1; i < output_count; ++i)
            if (index < outputs[i].left) return i-1;
        return output_count ? output_count-1 : 0;
    }
    if (index >= output_count && (index || output_count)) return 0;
    struct limine_framebuffer *fb = output_count ? outputs[index].fb : screen;
    if (!fb) return 0;
    switch (field) {
    case 1: return fb->width;
    case 2: return fb->height;
    case 3: return outputs[index].left;
    case 4: return outputs[index].name[0] ? (uintptr_t)outputs[index].name : 0;
    case 6: return outputs[index].digital_input;
    case 11: return !desktop.address || outputs[index].presented;
    default: return 0;
    }
}

static void allocate_desktop(void) {
    desktop.pitch = desktop.width * 4;
    size_t pixels = desktop.pitch * desktop.height;
    /* Keep one zeroed damage span per actual scanline alongside the pixels. */
    desktop.address = zos_desktop_alloc(pixels + desktop.height * sizeof(*dirty));
    dirty = desktop.address ? (struct span *)((uint8_t *)desktop.address + pixels) : NULL;
}

void zos_ui_begin(uintptr_t dma_begin, uintptr_t dma_end, uintptr_t dma_used) {
    zos_desktop_memory_init(dma_begin, dma_end);
    if (tried_frame || !screen) { zos_ui_full(); return; }
    tried_frame = true;
    display = screen;
    desktop = *screen;
    discover_outputs();
    allocate_desktop();
    if (!desktop.address && output_count > 1) {
        zk_serial_write("ZOS_DISPLAY_PRIMARY_ONLY low_memory\n");
        output_count = 1;
        desktop = *display;
        allocate_desktop();
    }
    zk_serial_write("ZOS_DISPLAY_HANDOFF buffers="); zk_serial_number(zos_ui_output(0,7));
    if (zos_ui_output(0,8) != UINT32_MAX) {
        zk_serial_write(" edids="); zk_serial_number(zos_ui_output(0,8));
        zk_serial_write(" gops="); zk_serial_number(zos_ui_output(0,9));
        zk_serial_write(" largest_group="); zk_serial_number(zos_ui_output(0,10));
    }
    zk_serial_write("\n");
    zk_serial_write("ZOS_DISPLAY_LAYOUT outputs="); zk_serial_number(output_count);
    zk_serial_write(" width="); zk_serial_number(desktop.width);
    zk_serial_write(" height="); zk_serial_number(desktop.height); zk_serial_write("\n");
    if (!desktop.address) {
        zk_serial_write("ZOS_FRAME_DIRECT low_memory\n");
        report_memory(dma_used);
        return;
    }
    /* Splash or text drawn before Begin survives the switch to buffered rendering. */
    for (uintptr_t row = 0; row < display->height; ++row) {
        const volatile uint32_t *from = pixel_at(display, 0, row);
        uint32_t *to = pixel_at(&desktop, 0, row);
        for (uintptr_t x = 0; x < display->width; ++x) to[x] = from[x];
    }
    zos_ui_full();
    zk_serial_write("ZOS_FRAME_BUFFERED\n");
    report_memory(dma_used);
}

static uint32_t remap_channel(uint32_t pixel, uint8_t from_shift, uint8_t from_bits,
                              uint8_t to_shift, uint8_t to_bits) {
    uint32_t from_max = (1u << from_bits) - 1, to_max = (1u << to_bits) - 1;
    uint32_t value = (pixel >> from_shift) & from_max;
    return (from_max == to_max ? value : (value * to_max + from_max / 2) / from_max) << to_shift;
}

static void present_row(struct output *o, uintptr_t y, struct span damage) {
    const struct limine_framebuffer *fb = o->fb;
    uintptr_t x = larger(damage.left, o->left), end = smaller(damage.right, o->left + fb->width);
    if (y >= fb->height || x >= end) return;
    o->presented = true;
    const uint32_t *source = pixel_at(&desktop, x, y);
    volatile uint32_t *dest = pixel_at(fb, x - o->left, y);
    uintptr_t count = end - x;
    if (o->same_format) {
        __asm__ volatile("rep movsl" : "+S"(source), "+D"(dest), "+c"(count) : : "memory");
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        uint32_t p = source[i];
        dest[i] = remap_channel(p, desktop.red_mask_shift, desktop.red_mask_size, fb->red_mask_shift, fb->red_mask_size)
                | remap_channel(p, desktop.green_mask_shift, desktop.green_mask_size, fb->green_mask_shift, fb->green_mask_size)
                | remap_channel(p, desktop.blue_mask_shift, desktop.blue_mask_size, fb->blue_mask_shift, fb->blue_mask_size);
    }
}

void zos_ui_present(void) {
    zos_ui_full();
    for (uintptr_t y = dirty_first; y < dirty_end; ++y) {
        struct span s = dirty[y];
        if (s.right) {
            for (unsigned i = 0; i < output_count; ++i) present_row(&outputs[i], y, s);
            dirty[y].right = 0;
        }
    }
    dirty_first = MAX_HEIGHT;
    dirty_end = 0;
}

void zos_ui_viewport(uintptr_t x, uintptr_t y, uintptr_t width, uintptr_t height) {
    zos_ui_full();
    if (!screen) return;
    struct zos_pixel_bounds b = restrict_box(x, y, width, height);
    viewport = *screen;
    bool visible = b.left < b.right && b.top < b.bottom;
    viewport.width = visible ? b.right - b.left : 0;
    viewport.height = visible ? b.bottom - b.top : 0;
    if (visible) viewport.address = pixel_at(screen, x, y);
    view_x = x;
    view_y = y;
    screen = &viewport;
}

void zos_ui_clip(uintptr_t x, uintptr_t y, uintptr_t width, uintptr_t height) {
    zos_ui_full();
    clip = restrict_box(x, y, width, height);
    clipped = true;
}

void zos_ui_game(void) {
    zos_ui_full();
    if (!screen) return;
    if (!tried_game) {
        tried_game = true;
        game = *screen;
        game.width = GAME_WIDTH;
        game.height = GAME_HEIGHT;
        game.pitch = GAME_WIDTH * 4;
        game.address = zos_desktop_alloc(game.pitch * GAME_HEIGHT);
        if (!game.address) {
            game.width = game.height = 0;
            zk_serial_write("ZOS_GAME_SURFACE_UNAVAILABLE\n");
        }
    }
    screen = &game;
}

void zos_ui_close_game(void) {
    if (screen == &game) zos_ui_full();
    zos_desktop_free(game.address);
    game = (struct limine_framebuffer){0};
    tried_game = false;
}

void zos_ui_blit_game(uintptr_t x, uintptr_t y, uintptr_t w, uintptr_t h) {
    zos_ui_full();
    if (!screen || !game.address || !w || !h || x >= screen->width || y >= screen->height) return;
    uintptr_t cols = smaller(w, screen->width - x), rows = smaller(h, screen->height - y);
    zos_ui_damage(x, y, cols, rows);
    /* Fixed-point nearest neighbour. Compute steps once per frame, never divide per pixel. */
    uint64_t stepx = ((uint64_t)GAME_WIDTH << 32) / w;
    uint64_t stepy = ((uint64_t)GAME_HEIGHT << 32) / h;
    for (uintptr_t row = 0; row < rows; ++row) {
        const uint32_t *src = pixel_at(&game, 0, (row * stepy) >> 32);
        uint32_t *dst = pixel_at(screen, x, y + row);
        for (uintptr_t col = 0; col < cols; ++col) dst[col] = src[(col * stepx) >> 32];
    }
}

const struct limine_framebuffer *zos_ui_framebuffer(void) { return screen; }
uint32_t zos_fb_pack_rgb(uint32_t rgb) { return screen ? rgb_color(rgb) : 0; }

/* Draw a checked application pixel row into the current clipped surface.
 * Source and destination widths may differ. Clipping preserves the scale. */
static void composite_row(uintptr_t x, uintptr_t y, uintptr_t left, uintptr_t right,
                          unsigned dest_width, const uint8_t *pixels, unsigned src_width,
                          bool premultiplied_bgra) {
    uint32_t *dst=pixel_at(screen,left,y);
    uint64_t first=(left-x)*(uint64_t)src_width;
    unsigned source=(unsigned)(first/dest_width), step=src_width/dest_width;
    uint64_t fraction=first%dest_width, remainder=src_width%dest_width;
    for (uintptr_t i=left; i<right; ++i,++dst) {
        const uint8_t *p=pixels+(size_t)4*source;
        source+=step;
        fraction+=remainder;
        if (fraction>=dest_width) { fraction-=dest_width; ++source; }
        uint32_t a=p[3];
        if (!a) continue;
        unsigned red=p[premultiplied_bgra ? 2 : 0], green=p[1], blue=p[premultiplied_bgra ? 0 : 2];
        if (a!=255) {
            uint32_t old=*dst;
            unsigned r=remap_channel(old,screen->red_mask_shift,screen->red_mask_size,0,8);
            unsigned g=remap_channel(old,screen->green_mask_shift,screen->green_mask_size,0,8);
            unsigned b0=remap_channel(old,screen->blue_mask_shift,screen->blue_mask_size,0,8);
            unsigned factor=premultiplied_bgra ? 255 : a;
            red=smaller(255,(red*factor+r*(255-a)+127)/255);
            green=smaller(255,(green*factor+g*(255-a)+127)/255);
            blue=smaller(255,(blue*factor+b0*(255-a)+127)/255);
        }
        *dst=rgb_color((red<<16)|(green<<8)|blue);
    }
}

void zos_ui_blit_surface(uintptr_t x, uintptr_t y, uint32_t rows,
                         const struct zos_surface *s, const uint8_t *pixels) {
    if (!screen || !pixels || !s->width || !s->height || !s->dest_width ||
        s->first_row >= s->dest_height || s->format > ZOS_BGRA8_PREMULTIPLIED) return;
    rows=smaller(rows,s->dest_height-s->first_row);
    struct zos_pixel_bounds b=restrict_box(x,y,s->dest_width,rows);
    if (b.left >= b.right || b.top >= b.bottom) return;
    zos_ui_damage(b.left,b.top,b.right-b.left,b.bottom-b.top);
    for (uintptr_t row=b.top; row<b.bottom; ++row) {
        uint64_t source_row=((uint64_t)s->first_row+(row-y))*s->height/s->dest_height;
        composite_row(x,row,b.left,b.right,s->dest_width,pixels+source_row*s->pitch,s->width,
                      s->format == ZOS_BGRA8_PREMULTIPLIED);
    }
}

void zos_ui_rgba_row(uintptr_t x,uintptr_t y,unsigned dest_width,const uint8_t *rgba,unsigned src_width) {
    const struct zos_surface s={.width=src_width,.height=1,.dest_width=dest_width,.dest_height=1};
    zos_ui_blit_surface(x,y,1,&s,rgba);
}

static void fill_clipped(uintptr_t x, uintptr_t y, uintptr_t w, uintptr_t h, uint32_t pixel) {
    struct zos_pixel_bounds b = restrict_box(x, y, w, h);
    if (b.left < b.right && b.top < b.bottom)
        rectangle_color(b.left, b.top, b.right - b.left, b.bottom - b.top, pixel);
}

void zk_graphics_rectangle(uintptr_t x, uintptr_t y, uintptr_t w, uintptr_t h, uint32_t rgb) {
    zos_ui_damage(x, y, w, h);
    if (clipped && screen) fill_clipped(x, y, w, h, rgb_color(rgb));
    else stock_rect(x, y, w, h, rgb);
}

void zk_graphics_clear(uint32_t rgb) {
    if (screen) zk_graphics_rectangle(0, 0, screen->width, screen->height, rgb);
}

void zk_graphics_circle(uintptr_t x, uintptr_t y, uintptr_t r, uint32_t rgb) {
    if (!screen) return;
    uintptr_t left = x > r ? x - r : 0, top = y > r ? y - r : 0;
    uintptr_t width = end_at(end_at(x, r) - left, 1);
    uintptr_t height = end_at(end_at(y, r) - top, 1);
    zos_ui_damage(left, top, width, height);
    if (!clipped) { stock_circle(x, y, r, rgb); return; }
    struct zos_pixel_bounds b = restrict_box(left, top, width, height);
    uint32_t packed = rgb_color(rgb);
    unsigned __int128 radius2 = (unsigned __int128)r * r;
    for (uintptr_t row = b.top; row < b.bottom; ++row) {
        uintptr_t dy = row < y ? y - row : row - y;
        unsigned __int128 budget = radius2 - (unsigned __int128)dy * dy;
        volatile uint32_t *dest = pixel_at(screen, 0, row);
        for (uintptr_t col = b.left; col < b.right; ++col) {
            uintptr_t dx = col < x ? x - col : col - x;
            if ((unsigned __int128)dx * dx <= budget) dest[col] = packed;
        }
    }
}

/* Small pixel-font fallback used outside the antialiased atlas size range. */
void zk_graphics_text(uintptr_t x, uintptr_t y, const char *s, uint32_t rgb, uintptr_t scale) {
    if (!screen || !s || !scale || x >= screen->width || y >= screen->height) return;
    const uintptr_t origin = x;
    uint32_t packed = rgb_color(rgb);
    for (; *s; ++s) {
        if (*s == '\r' || *s == '\n') {
            x = origin;
            if (*s == '\n' && (!scaled_coordinate(y, 8, scale, &y) || y >= screen->height)) break;
        } else {
            if (x < screen->width) {
                uintptr_t width = scale > UINTPTR_MAX/5 ? UINTPTR_MAX : scale*5;
                uintptr_t height = scale > UINTPTR_MAX/7 ? UINTPTR_MAX : scale*7;
                zos_ui_damage(x, y, width, height);
                if (!clipped) glyph_color(x, y, (unsigned char)*s, packed, scale);
                else for (unsigned row = 0; row < 7; ++row) {
                    uint8_t bits = glyph_row((unsigned char)*s, row);
                    uintptr_t py;
                    if (!scaled_coordinate(y, row, scale, &py)) continue;
                    for (unsigned col = 0; col < 5; ++col) {
                        uintptr_t px;
                        if ((bits & (1u << (4-col))) && scaled_coordinate(x, col, scale, &px))
                            fill_clipped(px, py, scale, scale, packed);
                    }
                }
            }
            if (!scaled_coordinate(x, 6, scale, &x)) break;
        }
    }
}

void zk_graphics_number(uintptr_t x, uintptr_t y, uint64_t v, uint32_t rgb, uintptr_t scale) {
    char buffer[21];
    zk_graphics_text(x, y, format_number(v, buffer), rgb, scale);
}
