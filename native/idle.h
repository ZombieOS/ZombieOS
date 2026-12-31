#ifndef ZOS_IDLE_H
#define ZOS_IDLE_H
#include <stdint.h>

/* Monotonic microseconds, or zero if no clock could be calibrated. */
uint64_t zos_frame_now_us(void);
#endif
