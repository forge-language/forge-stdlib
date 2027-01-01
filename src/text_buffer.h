#ifndef FORGE_TEXT_BUFFER_H
#define FORGE_TEXT_BUFFER_H

#include "forge/arena.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Capacity includes the terminating NUL. */
static inline int text_size(size_t length, size_t extra, size_t *size) {
    if (length == SIZE_MAX || extra > SIZE_MAX - length - 1) return 0;
    *size = length + extra + 1;
    return 1;
}

static inline size_t text_capacity(size_t capacity, size_t needed) {
    if (!capacity) capacity = 64;
    while (capacity < needed) {
        if (capacity > SIZE_MAX / 2) return needed;
        capacity *= 2;
    }
    return capacity;
}

static inline int text_reserve(char **buffer, size_t *capacity, size_t length, size_t extra) {
    size_t needed;
    if (!text_size(length, extra, &needed)) return 0;
    if (needed <= *capacity) return 1;
    size_t next = text_capacity(*capacity, needed);
    char *grown = realloc(*buffer, next);
    if (!grown) return 0;
    *buffer = grown;
    *capacity = next;
    return 1;
}

/* Copies borrowed text into the current arena and leaves the source alone. NULL
 * stays NULL, also on allocation failure. Text ends at the first NUL. */
static inline char *text_copy(const char *borrowed) {
    if (!borrowed) return NULL;
    size_t size = strlen(borrowed) + 1;
    char *out = fr_arena_alloc(fr_arena_tls(), size, 1);
    if (out) memcpy(out, borrowed, size);
    return out;
}

/* As text_copy, for a malloc'd string that is always freed. */
static inline char *text_to_arena(char *owned) {
    char *out = text_copy(owned);
    free(owned);
    return out;
}

/* Bytes in the character at p, which is not the end of the text. An invalid
 * sequence counts up to the first byte that cannot continue it, as in the
 * WHATWG decoder. The terminating NUL never continues a sequence, so this does
 * not read beyond it. */
static inline size_t text_character(const char *p, int *valid) {
    const unsigned char *s = (const unsigned char *)p;
    unsigned char low = 0x80, high = 0xbf;
    size_t extra;
    *valid = 1;
    if (*s < 0x80) return 1;
    if (*s >= 0xc2 && *s <= 0xdf) extra = 1;
    else if (*s >= 0xe0 && *s <= 0xef) {
        extra = 2;
        if (*s == 0xe0) low = 0xa0;
        if (*s == 0xed) high = 0x9f;
    } else if (*s >= 0xf0 && *s <= 0xf4) {
        extra = 3;
        if (*s == 0xf0) low = 0x90;
        if (*s == 0xf4) high = 0x8f;
    } else {
        *valid = 0;
        return 1;
    }
    for (size_t i = 1; i <= extra; ++i) {
        if (s[i] < low || s[i] > high) {
            *valid = 0;
            return i;
        }
        low = 0x80;
        high = 0xbf;
    }
    return extra + 1;
}

#endif
