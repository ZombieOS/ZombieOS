/* GCC's fortified string builtins can be emitted in a freestanding link. */
#include "zsharp_kernel_runtime.h"

extern void *memcpy(void *dest, const void *src, size_t n);
extern void *memset(void *dest, int byte, size_t n);

void *__memcpy_chk(void *dest, const void *src, size_t n, size_t capacity) {
    if (n > capacity) zk_trap("bounded copy exceeded destination capacity");
    return memcpy(dest, src, n);
}

void *__memset_chk(void *dest, int byte, size_t n, size_t capacity) {
    if (n > capacity) zk_trap("bounded fill exceeded destination capacity");
    return memset(dest, byte, n);
}
