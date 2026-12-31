/* SPDX-License-Identifier: Apache-2.0 */
#ifndef ZOS_BT_SBC_H
#define ZOS_BT_SBC_H

#include <stdint.h>
#include <stddef.h>

enum { ZOS_SBC_MAX_BITPOOL = 53, ZOS_SBC_MAX_FRAME = 12 + 2 * ZOS_SBC_MAX_BITPOOL };

/* Single stream, 48 kHz. pcm points to 128 interleaved signed stereo frames.
 * dst holds at least 12 + 2 * bitpool bytes. Returns zero on invalid input. */
void zos_sbc_reset(void);
size_t zos_sbc_encode(const int16_t *pcm, uint8_t *dst, unsigned bitpool);

#endif
