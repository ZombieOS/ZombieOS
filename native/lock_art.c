/* Lock and sign-in presentations share the desktop's wallpaper and font. */
#include "zsharp_kernel_runtime.h"
#include <limine.h>
#include "compositor.h"

extern const struct limine_framebuffer *zos_ui_framebuffer(void);
extern void zos_draw_backdrop(void);
extern void zos_lock_center_text(const char *, uintptr_t, uint32_t, unsigned, unsigned);

static const uint32_t white = 0xf4fbf6;

/* The source wallpaper is static. Sample it on a small grid once per sign-in
 * background draw, then interpolate for a soft-focus surface at any resolution. */
enum { cols = 42, rows = 28 };
static uint32_t grid[rows][cols];

static uint32_t mix(uint32_t a, uint32_t b, unsigned t) {
    unsigned s = 256 - t;
    return ((((a & 0xff00ff) * s + (b & 0xff00ff) * t) >> 8) & 0xff00ff) |
           ((((a & 0x00ff00) * s + (b & 0x00ff00) * t) >> 8) & 0x00ff00);
}

static void soften(const struct limine_framebuffer *fb) {
    unsigned w = fb->width, h = fb->height;
    unsigned shift[3] = {fb->red_mask_shift, fb->green_mask_shift, fb->blue_mask_shift};
    unsigned mask[3] = {(1u << fb->red_mask_size)-1, (1u << fb->green_mask_size)-1,
                        (1u << fb->blue_mask_size)-1};
    for (unsigned gy = 0; gy < rows; gy++) {
        for (unsigned gx = 0; gx < cols; gx++) {
            unsigned ch[3] = {0,0,0};
            for (int iy = -1; iy <= 1; iy++) {
                int y = (int)(gy*(h-1)/(rows-1)) + iy*(int)(h/(rows-1))/2;
                if (y<0) y=0;
                if ((unsigned)y>=h) y=(int)h-1;
                const uint32_t *line = (const uint32_t *)((uintptr_t)fb->address + (unsigned)y*fb->pitch);
                for (int ix = -1; ix <= 1; ix++) {
                    int x = (int)(gx*(w-1)/(cols-1)) + ix*(int)(w/(cols-1))/2;
                    if (x<0) x=0;
                    if ((unsigned)x>=w) x=(int)w-1;
                    uint32_t p = line[x];
                    for (unsigned k=0;k<3;k++) ch[k] += (p >> shift[k]) & mask[k];
                }
            }
            /* Interpolate the display's own channel values. */
            grid[gy][gx] = (ch[0]/16 << 16) | (ch[1]/16 << 8) | (ch[2]/16);
        }
    }
    for (unsigned y=0; y<h; ++y) {
        uint32_t *dest = (uint32_t *)((uintptr_t)fb->address + y*fb->pitch);
        unsigned sy = y*(rows-1)*256/h, gy = sy>>8, fy = sy&255;
        uint32_t strip[cols];
        for (unsigned gx=0;gx<cols;gx++) strip[gx]=mix(grid[gy][gx],grid[gy+1][gx],fy);
        uint32_t step = ((cols-1)*65536u)/w, sx = 0;
        for (unsigned x=0;x<w;x++,sx+=step) {
            unsigned i = sx>>16;
            uint32_t rgb = mix(strip[i],strip[i+1],(sx>>8)&255);
            dest[x] = ((rgb>>16) << shift[0]) | (((rgb>>8)&255)<<shift[1]) | ((rgb&255)<<shift[2]);
        }
    }
}

static void append(char **p, const char *s) { while (*s) *(*p)++=*s++; }

static void display_date(uint32_t clock, uintptr_t y) {
    static const char *const months[]={"January","February","March","April","May","June","July","August","September","October","November","December"};
    static const char *const days[]={"Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday"};
    static const unsigned month_offset[]={0,3,2,5,0,3,5,1,4,6,2,4};
    unsigned month = (clock >> 16) & 15, day = (clock >> 11) & 31;
    if (!month || month>12 || !day || day>31) return;
    unsigned year = 2000 + (clock >> 20) - (month<=2);
    unsigned weekday = (year + year/4 - year/100 + year/400 + month_offset[month-1] + day) % 7;
    char date[40], *p = date;
    append(&p,days[weekday]); append(&p,", "); append(&p,months[month-1]); *p++=' ';
    if (day>=10) *p++='0'+day/10;
    *p++='0'+day%10; *p=0;
    zos_lock_center_text(date,y,white,20,1);
}

void zos_lock_art(uint32_t mode, uint32_t clock) {
    const struct limine_framebuffer *fb = zos_ui_framebuffer();
    if (!fb || fb->width < 640 || fb->height < 400) return;
    zos_draw_backdrop();
    if (mode == 1) {
        struct limine_framebuffer primary = *fb;
        primary.width = zos_ui_output(0, 1);
        primary.height = zos_ui_output(0, 2);
        soften(&primary);
        return;
    }
    unsigned primary_height = zos_ui_output(0, 2);
    unsigned y = primary_height/5;
    if (!clock) {
        zos_lock_center_text("ZombieOS",y,white,32,2);
    } else {
        unsigned hour=(clock>>6)&31, minute=clock&63;
        char time[6] = {'0'+hour/10, '0'+hour%10, ':', '0'+minute/10, '0'+minute%10, 0};
        unsigned scale = primary_height<600 ? 2 : 3;
        zos_lock_center_text(time,y,white,32,scale);
        display_date(clock,y+32*scale+3);
    }
    zos_lock_center_text("Click or press a key to sign in",primary_height-68,white,15,1);
}
