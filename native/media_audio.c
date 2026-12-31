#include "media_audio.h"
#include "desktop_pages.h"
#include "a2dp.h"

extern uint32_t zos_usb_pcm(uint32_t op, uintptr_t samples, uint32_t frames);
extern void zk_serial_write(const char *message);

enum { OUTPUT_RATE = 48000, CHUNK = 1536 };
struct wave_format {
    const uint8_t *data;
    size_t size;
    unsigned channels, bits, rate, stride;
};
static struct {
    const void *owner;
    uint8_t *data;
    struct wave_format format;
    size_t frame;
    unsigned fraction, begin, end;
    bool bluetooth;
    int16_t pcm[CHUNK * 2];
} stream;

static unsigned read16(const uint8_t *p) { return p[0] + ((unsigned)p[1] << 8); }
static uint32_t read32(const uint8_t *p) { return read16(p) | ((uint32_t)read16(p + 2) << 16); }
static bool tag(const uint8_t *p, const char *s) {
    return p[0] == s[0] && p[1] == s[1] && p[2] == s[2] && p[3] == s[3];
}

static bool parse(const uint8_t *p, size_t bytes, struct wave_format *f) {
    if (!p || bytes < 12 || bytes > ZOS_MEDIA_MAX_WAV || !tag(p, "RIFF") || !tag(p + 8, "WAVE"))
        return false;
    size_t size = read32(p + 4);
    if (size < 4 || size > bytes - 8) return false;
    size += 8;
    for (size_t at = 12; at < size;) {
        if (size - at < 8) return false;
        size_t n = read32(p + at + 4);
        const uint8_t *v = p + at + 8;
        size_t padded = n + (n & 1u);
        if (padded > size - at - 8) return false;
        if (tag(p + at, "fmt ")) {
            if (f->rate || n < 16 || read16(v) != 1) return false;
            f->channels = read16(v + 2);
            f->rate = read32(v + 4);
            f->bits = read16(v + 14);
            f->stride = read16(v + 12);
            if ((f->channels != 1 && f->channels != 2) || (f->bits != 8 && f->bits != 16) ||
                f->rate < 8000 || f->rate > 48000 || f->stride != f->channels * f->bits / 8 ||
                read32(v + 8) != f->rate * f->stride) return false;
        } else if (tag(p + at, "data")) {
            if (f->data) return false;
            f->data = v;
            f->size = n;
        }
        at += 8 + padded;
    }
    return f->rate && f->data && f->size && f->size % f->stride == 0;
}

static void release_stream(void) {
    zos_desktop_free(stream.data);
    stream.data = 0;
    stream.format.data = 0;
    stream.owner = 0;
}

enum zos_media_result zos_media_play_wav(const void *owner, const uint8_t *wav, size_t bytes) {
    struct wave_format f = {0};
    if (!owner || !parse(wav, bytes, &f)) return ZOS_MEDIA_FORMAT;
    bool bluetooth = zos_a2dp_pcm(0, 0, 0) != 0;
    if (!bluetooth && !zos_usb_pcm(0, 0, 0)) return ZOS_MEDIA_NO_OUTPUT;
    uint8_t *data = zos_desktop_alloc(f.size);
    if (!data) return ZOS_MEDIA_MEMORY;
    for (size_t i = 0; i < f.size; i++) data[i] = f.data[i];
    zos_media_stop(stream.owner);
    f.data = data;
    stream.format = f;
    stream.data = data;
    stream.bluetooth = bluetooth;
    stream.owner = owner;
    stream.frame = stream.fraction = stream.begin = stream.end = 0;
    zk_serial_write(bluetooth ? "ZOS_MEDIA_START bluetooth\n" : "ZOS_MEDIA_START usb\n");
    zos_media_poll();
    return ZOS_MEDIA_OK;
}

bool zos_media_playing(const void *owner) { return owner && owner == stream.owner; }
void zos_media_stop(const void *owner) {
    if (!zos_media_playing(owner)) return;
    if (stream.bluetooth) zos_a2dp_pcm(3, 0, 0);
    release_stream();
}

static int sample(const uint8_t *p, unsigned bits) {
    if (bits == 8) return ((int)*p - 128) * 256;
    unsigned n = read16(p);
    return n >= 32768 ? (int)n - 65536 : (int)n;
}

static void render(void) {
    const struct wave_format *f = &stream.format;
    size_t count = f->size / f->stride;
    stream.begin = stream.end = 0;
    while (stream.end < CHUNK && stream.frame < count) {
        const uint8_t *a = f->data + stream.frame * f->stride;
        const uint8_t *b = stream.frame + 1 < count ? a + f->stride : a;
        for (unsigned c = 0; c < f->channels; c++) {
            unsigned byte = c * (f->bits / 8);
            int first = sample(a + byte, f->bits), second = sample(b + byte, f->bits);
            /* Widen before multiplying; a full-scale 8 kHz edge spans 65535. */
            stream.pcm[2 * stream.end + c] = first +
                (int)((int64_t)(second - first) * stream.fraction / OUTPUT_RATE);
        }
        if (f->channels == 1) stream.pcm[2 * stream.end + 1] = stream.pcm[2 * stream.end];
        stream.end++;
        stream.fraction += f->rate;
        stream.frame += stream.fraction / OUTPUT_RATE;
        stream.fraction %= OUTPUT_RATE;
    }
}

static unsigned output(unsigned op, const int16_t *p, unsigned frames) {
    if (stream.bluetooth) return zos_a2dp_pcm(op, p, frames);
    return zos_usb_pcm(op, (uintptr_t)p, frames);
}
void zos_media_poll(void) {
    if (!stream.owner) return;
    if (!output(0, 0, 0)) {
        zk_serial_write("ZOS_MEDIA_OUTPUT_LOST\n");
        release_stream();
        return;
    }
    for (unsigned i = 0; i < 2; i++) {
        if (stream.begin == stream.end) render();
        unsigned remaining = stream.end - stream.begin;
        if (!remaining) {
            if (!output(2, 0, 0)) {
                zk_serial_write("ZOS_MEDIA_DONE\n");
                release_stream();
            }
            return;
        }
        unsigned used = output(1, stream.pcm + 2 * stream.begin, remaining);
        if (used > remaining) {
            release_stream();
            return;
        }
        stream.begin += used;
        if (used < remaining) return;
    }
}
