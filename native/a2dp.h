#ifndef ZOS_A2DP_H
#define ZOS_A2DP_H
#include <stdint.h>

/* Stereo signed 16-bit little-endian PCM, 48000 Hz. Op 0 is readiness, 1
 * copies up to frames and returns the count, 2 pads the last SBC block then
 * returns nonzero while queued audio or controller transfers remain. Op 3
 * discards unencoded PCM when a player stops or replaces its stream. */
uint32_t zos_a2dp_pcm(unsigned op, const int16_t *samples, unsigned frames);

/* Single encrypted BR/EDR link. ACL excludes the H4 transport prefix. */
enum { BT_RESET, BT_LINK, BT_BUFFERS, BT_CREDITS, BT_INPUT, BT_OUTPUT,
       BT_TICK, BT_STATE, BT_TONE, BT_FAULT, BT_PLAYING, BT_PUMP,
       BT_HID_READY, BT_HID_KEY, BT_HID_POINTER, BT_HID_UNPLUG };
uint32_t zos_a2dp(uint32_t op, uintptr_t buffer, uint32_t value);
#endif
