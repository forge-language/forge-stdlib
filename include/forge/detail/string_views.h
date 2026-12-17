#ifndef FORGE_DETAIL_STRING_VIEWS_H
#define FORGE_DETAIL_STRING_VIEWS_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "forge/handle.h"

typedef struct { const char *data; size_t len; fr_arena_t *source; } fr_detail_str_view;
typedef struct { char *data; size_t len, cap; fr_arena_t *arena; } fr_detail_str_builder;

static inline int64_t fr_detail_str_view_len(int64_t handle) {
    const fr_detail_str_view *view = (const fr_detail_str_view *)fr_handle_pin(handle, FR_HANDLE_VIEW);
    if (!view) return 0;
    int64_t len = (int64_t)view->len;
    fr_handle_unpin(handle);
    return len;
}

static inline int64_t fr_detail_str_view_at(int64_t handle, int64_t index) {
    const fr_detail_str_view *view = (const fr_detail_str_view *)fr_handle_pin(handle, FR_HANDLE_VIEW);
    if (!view) return -1;
    int64_t result = index >= 0 && (uint64_t)index < view->len ? (unsigned char)view->data[index] : -1;
    fr_handle_unpin(handle);
    return result;
}

static inline int64_t fr_detail_str_view_at_unchecked(int64_t handle, int64_t index) {
    /* Codegen proves the index and holds a pin across the loop. */
    const fr_detail_str_view *view = (const fr_detail_str_view *)fr_handle_held(handle, FR_HANDLE_VIEW);
    return view ? (unsigned char)view->data[index] : -1;
}

static inline int fr_detail_str_view_range(const fr_detail_str_view *view,
                                           int64_t start, int64_t len,
                                           size_t *offset, size_t *count) {
    if (!view || start < 0 || len < 0) return 0;
    *offset = (uint64_t)start < view->len ? (size_t)start : view->len;
    size_t remaining = view->len - *offset;
    *count = (uint64_t)len < remaining ? (size_t)len : remaining;
    return 1;
}

static inline int fr_detail_str_view_matches(int64_t handle, int64_t start,
                                             const char *text) {
    const fr_detail_str_view *view = (const fr_detail_str_view *)fr_handle_pin(handle, FR_HANDLE_VIEW);
    if (!view) return 0;
    int result = 0;
    if (text && start >= 0 && (uint64_t)start <= view->len) {
        size_t len = strlen(text);
        result = len <= view->len - (size_t)start && (!len || !memcmp(view->data + start, text, len));
    }
    fr_handle_unpin(handle);
    return result;
}
#endif
