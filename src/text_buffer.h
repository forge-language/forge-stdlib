#ifndef FORGE_TEXT_BUFFER_H
#define FORGE_TEXT_BUFFER_H

#include <stdint.h>
#include <stdlib.h>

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

#endif
