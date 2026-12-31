#include <stddef.h>
#include "onig/oniguruma.h"

size_t zos_notes_strlen(const char *s) {
    const char *p = s;
    while (*p) ++p;
    return (size_t)(p - s);
}

int zos_notes_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return (unsigned char)*a - (unsigned char)*b;
}

/* Oniguruma calls this only to format optional parse warnings for a callback.
 * NotesOS doesn't install a warning callback or a freestanding printf. */
void onig_snprintf_with_pattern(OnigUChar *out, int n, OnigEncoding enc,
                                OnigUChar *start, OnigUChar *end,
                                const char *fmt, ...) {
    (void)enc; (void)start; (void)end; (void)fmt;
    if (n > 0) out[0] = 0;
}
