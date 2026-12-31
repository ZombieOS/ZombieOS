#ifndef ZOS_APP_VM_H
#define ZOS_APP_VM_H
#include "package.h"
#include <stdbool.h>

/* The package buffer remains immutable and live until close. Pointer coordinates
 * are relative to the same content rectangle passed to draw. Keys: left,
 * right, up, down, space, enter in bits 0..5; a left click is an edge. */
size_t zos_app_vm_state_bytes(void);
void zos_app_vm_select(void *state);
int zos_app_vm_open(const struct zos_package *pkg);
bool zos_app_vm_grant(unsigned session, unsigned index);
size_t zos_app_vm_text_bytes(void *state);
int zos_app_vm_tick(uint32_t keys, uint32_t elapsed_ms, uint32_t pointer_x, uint32_t pointer_y,
                    uint32_t click);
/* Borrowed until this VM is closed. Dimensions are client-area pixels. */
const char *zos_app_vm_window(uint32_t *width, uint32_t *height);
void zos_app_vm_draw(uint32_t x, uint32_t y, uint32_t width, uint32_t height);
int zos_app_vm_key(uint32_t key);
bool zos_app_vm_wants_keys(void);
bool zos_app_vm_key_busy(void);
bool zos_app_vm_can_close(void);
bool zos_app_vm_handles_escape(void);
const char *zos_app_vm_error(void);
void zos_app_vm_close(void);
#endif
