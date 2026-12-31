#ifndef ZOS_COMPOSITOR_H
#define ZOS_COMPOSITOR_H
#include <stdint.h>
#include <stdbool.h>
#include "../user/include/zos_window.h"

struct zos_pixel_bounds { uintptr_t left, top, right, bottom; };
struct zos_clip_state { struct zos_pixel_bounds previous; bool active; };
struct zos_clip_state zos_ui_push_clip(uintptr_t x,uintptr_t y,uintptr_t w,uintptr_t h);
void zos_ui_pop_clip(struct zos_clip_state saved);
uint32_t zos_firmware_display_info(unsigned field);
uintptr_t zos_ui_output(uint32_t index, uint32_t field);
struct zos_pixel_bounds zos_ui_bounds(void);
void zos_ui_rgba_row(uintptr_t x,uintptr_t y,unsigned dest_width,const uint8_t *rgba,unsigned src_width);
void zos_ui_blit_surface(uintptr_t x, uintptr_t y, uint32_t rows,
                         const struct zos_surface *surface, const uint8_t *pixels);
void zos_ui_damage(uintptr_t x, uintptr_t y, uintptr_t width, uintptr_t height);
#endif
