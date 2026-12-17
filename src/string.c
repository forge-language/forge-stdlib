#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#define FORGE_STRING_NO_INLINE
#include "forge/string.h"
#include "forge/arena.h"
#include "text_buffer.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

void fr_str_arena_reset(void) {
    fr_arena_tls_reset();
}

static char *str_alloc(size_t n) {
    return (char *)fr_arena_alloc(fr_arena_tls(), n, 1);
}

typedef fr_detail_str_view str_view_t;
typedef fr_detail_str_builder str_builder_t;

#ifdef FORGE_TEST_VIEW_HOOK
void (*fr_test_view_hook)(void);
#endif

int64_t fr_str_view(const char *s) {
    fr_arena_t *a = fr_arena_tls(), *source;
    if (!fr_arena_enter_construct(a)) return 0;
    int64_t h = 0;
    if (fr_arena_enter_source(s, &source)) {
#ifdef FORGE_TEST_VIEW_HOOK
        if (fr_test_view_hook) fr_test_view_hook();
#endif
        str_view_t *v = fr_arena_alloc(a, sizeof(*v), 0);
        if (v) {
            *v = (str_view_t){s, s ? strlen(s) : 0, source};
            h = fr_arena_publish(a, source, FR_HANDLE_VIEW, v);
        }
        fr_arena_leave_construct(source);
    }
    fr_arena_leave_construct(a);
    return h;
}

int64_t fr_str_view_len(int64_t handle) {
    return fr_detail_str_view_len(handle);
}

int64_t fr_str_view_at(int64_t handle, int64_t index) {
    return fr_detail_str_view_at(handle, index);
}

char *fr_str_view_sub(int64_t handle, int64_t start, int64_t len) {
    const str_view_t *view = fr_handle_held(handle, FR_HANDLE_VIEW);
    int borrowed = view != NULL;
    if (!borrowed) view = fr_handle_pin(handle, FR_HANDLE_VIEW);
    size_t offset, count;
    char *out = NULL;
    if (fr_detail_str_view_range(view, start, len, &offset, &count)) {
        out = str_alloc(count + 1);
        if (out && count) memcpy(out, view->data + offset, count);
        if (out) out[count] = '\0';
    }
    if (view && !borrowed) fr_handle_unpin(handle);
    return out;
}

int fr_str_view_matches(int64_t handle, int64_t start, const char *text) {
    return fr_detail_str_view_matches(handle, start, text);
}

int64_t fr_str_view_append_byte(int64_t handle, int64_t ch) {
    fr_arena_t *a = fr_arena_tls();
    if (!fr_arena_enter_construct(a)) return 0;
    const str_view_t *v = fr_handle_pin(handle, FR_HANDLE_VIEW);
    int64_t h = 0;
    if (v && (!v->source || fr_arena_enter_construct(v->source))) {
        unsigned char byte = (unsigned char)ch;
        if (v->len <= SIZE_MAX - sizeof(str_view_t) - 2) {
            size_t len = v->len + (byte != 0);
            str_view_t *result = fr_arena_alloc(a, sizeof(*result) + len + 1, 0);
            if (result) {
                char *snapshot = (char *)(result + 1);
                if (v->len) memcpy(snapshot, v->data, v->len);
                if (byte) snapshot[v->len] = (char)byte;
                snapshot[len] = '\0';
                *result = (str_view_t){snapshot, len, a};
                h = fr_arena_publish(a, NULL, FR_HANDLE_VIEW, result);
            }
        }
        fr_arena_leave_construct(v->source);
    }
    if (v) fr_handle_unpin(handle);
    fr_arena_leave_construct(a);
    return h;
}

int64_t fr_str_builder(void) { return fr_str_builder_with_capacity(0); }

int64_t fr_str_builder_with_capacity(int64_t capacity) {
    if (capacity < 0 || (uint64_t)capacity > SIZE_MAX - 1) return 0;
    fr_arena_t *a = fr_arena_tls();
    if (!fr_arena_enter_construct(a)) return 0;
    int64_t h = 0;
    str_builder_t *b = fr_arena_alloc(a, sizeof(*b), 0);
    if (b) {
        size_t cap = capacity ? (size_t)capacity + 1 : 0;
        *b = (str_builder_t){cap ? fr_arena_alloc(a, cap, 1) : NULL, 0, cap, a};
        if (!cap || b->data) h = fr_arena_publish(a, NULL, FR_HANDLE_BUILDER, b);
    }
    fr_arena_leave_construct(a);
    return h;
}

static int builder_reserve(str_builder_t *builder, size_t extra) {
    size_t needed;
    if (!text_size(builder->len, extra, &needed)) return 0;
    if (needed <= builder->cap) return 1;
    size_t cap = text_capacity(builder->cap, needed);
    char *data = fr_arena_alloc(builder->arena, cap, 1);
    if (!data) return 0;
    if (builder->len) memcpy(data, builder->data, builder->len);
    builder->data = data;
    builder->cap = cap;
    return 1;
}

static int64_t builder_append_bytes(int64_t handle, const char *data, size_t len) {
    str_builder_t *builder = fr_handle_pin(handle, FR_HANDLE_BUILDER);
    if (!builder) return 0;
    int ok = builder_reserve(builder, len);
    if (ok) {
        if (len) memmove(builder->data + builder->len, data, len);
        builder->len += len;
    }
    fr_handle_unpin(handle);
    return ok ? handle : 0;
}

int64_t fr_str_builder_append(int64_t handle, const char *s) {
    return builder_append_bytes(handle, s, s ? strlen(s) : 0);
}

int64_t fr_str_builder_append_view(int64_t handle, int64_t view_handle,
                                   int64_t start, int64_t len) {
    const str_view_t *view = fr_handle_pin(view_handle, FR_HANDLE_VIEW);
    if (!view) return 0;
    size_t offset, count;
    int64_t h = 0;
    if (fr_detail_str_view_range(view, start, len, &offset, &count))
        h = builder_append_bytes(handle, count ? view->data + offset : NULL, count);
    fr_handle_unpin(view_handle);
    return h;
}

int64_t fr_str_builder_char(int64_t handle, int64_t ch) {
    if (ch <= 0 || ch > 255) return 0;
    char byte = (char)ch;
    return builder_append_bytes(handle, &byte, 1);
}

char *fr_str_builder_finish(int64_t handle) {
    const str_builder_t *builder = fr_handle_pin(handle, FR_HANDLE_BUILDER);
    if (!builder) return NULL;
    char *snapshot = str_alloc(builder->len + 1);
    if (snapshot && builder->len) memcpy(snapshot, builder->data, builder->len);
    if (snapshot) snapshot[builder->len] = '\0';
    fr_handle_unpin(handle);
    return snapshot;
}

char *fr_str_builder_finish_take(int64_t handle) {
    str_builder_t *builder = fr_handle_pin(handle, FR_HANDLE_BUILDER);
    if (!builder) return NULL;
    char *result = builder->data ? builder->data : str_alloc(1);
    if (result) {
        result[builder->len] = '\0';
        *builder = (str_builder_t){.arena = builder->arena};
    }
    fr_handle_unpin(handle);
    return result;
}

int64_t fr_str_len(const char *s) {
    return s ? (int64_t)strlen(s) : 0;
}

char *fr_str_concat(const char *a, const char *b) {
    size_t la = a ? strlen(a) : 0;
    size_t lb = b ? strlen(b) : 0;
    size_t needed;
    if (!text_size(la, lb, &needed)) return NULL;
    char *out = str_alloc(needed);
    if (!out) return NULL;
    if (la) memcpy(out, a, la);
    if (lb) memcpy(out + la, b, lb);
    out[la + lb] = '\0';
    return out;
}

int fr_str_eq(const char *a, const char *b) {
    if (!a || !b) return a == b;
    return strcmp(a, b) == 0;
}

char *fr_str_sub(const char *s, int64_t start, int64_t len) {
    if (!s || start < 0 || len < 0) return NULL;
    uint64_t end = (uint64_t)start + (uint64_t)len;
    size_t bound = end > SIZE_MAX ? SIZE_MAX : (size_t)end;
    const str_view_t view = {s, len ? strnlen(s, bound) : 0, NULL};
    size_t offset, count;
    if (!fr_detail_str_view_range(&view, start, len, &offset, &count)) return NULL;
    char *out = str_alloc(count + 1);
    if (!out) return NULL;
    if (count) memcpy(out, s + offset, count);
    out[count] = '\0';
    return out;
}

int fr_str_contains(const char *haystack, const char *needle) {
    if (!haystack || !needle) return 0;
    return strstr(haystack, needle) != NULL;
}

char *fr_str_trim(const char *s) {
    if (!s) return NULL;
    while (*s && isspace((unsigned char)*s)) s++;
    if (!*s) {
        char *empty = str_alloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    const char *end = s + strlen(s) - 1;
    while (end > s && isspace((unsigned char)*end)) end--;
    size_t len = (size_t)(end - s + 1);
    char *out = str_alloc(len + 1);
    if (!out) return NULL;
    memcpy(out, s, len);
    out[len] = '\0';
    return out;
}

int64_t fr_str_char_at(const char *s, int64_t i) {
    if (!s || i < 0 || (uint64_t)i >= (uint64_t)SIZE_MAX) return -1;
    size_t index = (size_t)i;
    size_t len = strnlen(s, index + 1);
    return index < len ? (unsigned char)s[index] : -1;
}

char *fr_str_append(const char *s, int64_t ch) {
    size_t len = s ? strlen(s) : 0;
    size_t needed;
    if (!text_size(len, 1, &needed)) return NULL;
    char *out = str_alloc(needed);
    if (!out) return NULL;
    if (len) memcpy(out, s, len);
    out[len] = (char)ch;
    out[len + 1] = '\0';
    return out;
}

char *fr_str_append_str(const char *s, const char *t) {
    return fr_str_concat(s, t);
}

char *fr_str_from_int(int64_t n) {
    static const char pairs[] =
        "0001020304050607080910111213141516171819"
        "2021222324252627282930313233343536373839"
        "4041424344454647484950515253545556575859"
        "6061626364656667686970717273747576777879"
        "8081828384858687888990919293949596979899";
    char buf[sizeof("-9223372036854775808")];
    char *p = buf + sizeof(buf);
    *--p = '\0';
    /* Unsigned negation also handles INT64_MIN. */
    uint64_t magnitude = n < 0 ? -(uint64_t)n : (uint64_t)n;
    while (magnitude >= 100) {
        unsigned index = 2 * (unsigned)(magnitude % 100);
        *--p = pairs[index + 1];
        *--p = pairs[index];
        magnitude /= 100;
    }
    unsigned last = (unsigned)magnitude;
    *--p = (char)('0' + last % 10);
    if (last >= 10) *--p = (char)('0' + last / 10);
    if (n < 0) *--p = '-';
    size_t size = (size_t)(buf + sizeof(buf) - p);
    char *out = str_alloc(size);
    if (out) memcpy(out, p, size);
    return out;
}
