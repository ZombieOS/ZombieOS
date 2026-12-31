#ifndef ZOS_MEDIA_AUDIO_H
#define ZOS_MEDIA_AUDIO_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ZOS_MEDIA_MAX_WAV (8u * 1024u * 1024u)
enum zos_media_result {
    ZOS_MEDIA_OK = 1, ZOS_MEDIA_FORMAT = 0,
    ZOS_MEDIA_NO_OUTPUT = -1, ZOS_MEDIA_MEMORY = -2
};

/* A successful call takes a private copy of the samples. Only that owner can
 * stop this playback. A failed request leaves the current stream alone. */
enum zos_media_result zos_media_play_wav(const void *owner, const uint8_t *wav, size_t length);
void zos_media_stop(const void *owner);
bool zos_media_playing(const void *owner);
void zos_media_poll(void);
#endif
