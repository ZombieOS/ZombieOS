#ifndef ZOS_WINDOW_H
#define ZOS_WINDOW_H
#include <stdint.h>

/* Window ABI. OPEN's first argument advertises supported extensions. A
 * module built for an older host sees zero and can use its existing painter. */
#define ZOS_APP_FEATURE_SURFACE 1u
#define ZOS_APP_FEATURE_RANDOM_BYTES 2u
#define ZOS_APP_BLIT_SURFACE 22u
#define ZOS_APP_RANDOM_BYTES 23u
enum zos_surface_format {
    ZOS_RGBA8 = 0,               /* straight alpha */
    ZOS_BGRA8_PREMULTIPLIED = 1  /* premultiplied sRGB bytes */
};

/* All fields are little-endian uint32_t. pixels is a guest byte offset to
 * top-down rows. pitch includes padding. For an unscaled dirty rectangle,
 * point pixels at its first pixel and retain the full backing store's pitch.
 * For a scaled image, first_row selects the starting destination scanline
 * without changing the sampling phase when only part of the image is visible. */
struct zos_surface {
    uint32_t pixels, width, height, pitch, format;
    uint32_t dest_width, dest_height, first_row;
};

#if defined(__riscv) && __riscv_xlen == 32
/* Call only during DRAW, after observing ZOS_APP_FEATURE_SURFACE at OPEN.
 * x and y are the position of the requested slice within the app window. */
static inline void zos_blit_surface(const struct zos_surface *surface,
                                    uint32_t x, uint32_t y, uint32_t rows) {
    register uintptr_t a0 __asm__("a0") = (uintptr_t)surface;
    register uintptr_t a1 __asm__("a1") = x;
    register uintptr_t a2 __asm__("a2") = y;
    register uintptr_t a3 __asm__("a3") = rows;
    register uintptr_t a7 __asm__("a7") = ZOS_APP_BLIT_SURFACE;
    __asm__ volatile ("ecall" : "+r"(a0) : "r"(a1), "r"(a2), "r"(a3), "r"(a7) : "memory");
}
#endif
#endif
