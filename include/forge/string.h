#ifndef FORGE_STRING_H
#define FORGE_STRING_H

#include <stdint.h>
#include "forge/detail/string_views.h"

#ifdef __cplusplus
extern "C" {
#endif

int64_t fr_str_len(const char *s);
char *fr_str_concat(const char *a, const char *b);
int fr_str_eq(const char *a, const char *b);
char *fr_str_sub(const char *s, int64_t start, int64_t len);
int fr_str_contains(const char *haystack, const char *needle);
char *fr_str_trim(const char *s);
int64_t fr_str_char_at(const char *s, int64_t i);
char *fr_str_append(const char *s, int64_t ch);
char *fr_str_append_str(const char *s, const char *t);
char *fr_str_from_int(int64_t n);

/* Numbers. Text is an optional sign and decimal digits; a float may also have
 * one '.' and an exponent. Anything else, surrounding space included, and
 * values that do not fit return 0 and leave *out alone; success returns 1.
 * A float too close to zero reads as zero. */
int fr_str_to_int(const char *s, int64_t *out);
int fr_str_to_float(const char *s, double *out);
/* The shortest text that reads back as the same value, spelled as JavaScript
 * does (1e+21, 1e-7), plus -0, NaN, Infinity and -Infinity. */
char *fr_str_from_float(double value);

/* Text. NULL reads as empty. Offsets are bytes; case changes ASCII only. An
 * empty separator or `from` matches nowhere. Lists and strings are placed in
 * the current arena; a failed allocation gives -1 or NULL. */
int64_t fr_str_split(const char *s, const char *separator, const char ***out);
char *fr_str_join(const char *const *parts, int64_t count, const char *separator);
char *fr_str_replace(const char *s, const char *from, const char *to);
int64_t fr_str_find(const char *s, const char *part);
int fr_str_starts_with(const char *s, const char *prefix);
int fr_str_ends_with(const char *s, const char *suffix);
char *fr_str_upper(const char *s);
char *fr_str_lower(const char *s);

/* Unicode code points. Each maximal invalid UTF-8 sequence is one character:
 * fr_chars gives U+FFFD for it, fr_char_at returns 0, as for a bad index. */
int64_t fr_char_count(const char *s);
int fr_char_at(const char *s, int64_t index, const char **out);
int64_t fr_chars(const char *s, const char ***out);
void fr_str_arena_reset(void);
/* Opaque handles in the current coroutine arena, otherwise the thread arena:
 * valid only until fr_str_arena_reset(). Views
 * borrow immutable bytes. Resetting either owning arena invalidates a view.
 * Literal or external bytes must outlive the view. Constructors return zero
 * on failure, including when either arena is closing. */
int64_t fr_str_view(const char *s);
int64_t fr_str_view_len(int64_t view);
int64_t fr_str_view_at(int64_t view, int64_t index);
/* Keep the exported functions for existing binaries and function pointers.
 * Newly compiled callers expose the same checked reads to their optimizer.
 * Function-like aliases evaluate each argument once. Define
 * FORGE_STRING_NO_INLINE before including this header to use the ABI calls. */
#ifndef FORGE_STRING_NO_INLINE
#define fr_str_view_len(view) fr_detail_str_view_len((view))
#define fr_str_view_at(view, index) fr_detail_str_view_at((view), (index))
#endif
/* Byte ranges clamp at the cached end. Negative start/length and zero handles
 * fail (NULL for sub, zero for append); starts beyond the end produce an empty
 * range. matches returns zero for an invalid start or NULL text, and accepts
 * an empty text at the end. JavaScript sub requires a valid UTF-8 range. */
char *fr_str_view_sub(int64_t view, int64_t start, int64_t len);
int fr_str_view_matches(int64_t view, int64_t start, const char *text);
/* Copy one legacy append result using the source view's cached byte length.
 * Native byte narrowing/NUL visibility match fr_str_append. JavaScript keeps
 * its existing String.fromCharCode behavior and measures the UTF-8 view bytes.
 * The returned view and immutable snapshot live until arena reset. */
int64_t fr_str_view_append_byte(int64_t view, int64_t ch);
#ifndef FORGE_STRING_NO_INLINE
#define fr_str_view_matches(view, start, text) \
    fr_detail_str_view_matches((view), (start), (text))
#endif
/* Arena-backed geometric growth; append returns the same handle or zero on
 * failure. char accepts bytes 1..255 (NUL is rejected). finish copies an
 * immutable snapshot, so further appends cannot modify previously returned
 * strings. Native strings may contain arbitrary nonzero bytes. JavaScript
 * finish requires complete, valid UTF-8 and throws for malformed byte sequences.
 * Builders, snapshots and views are all invalidated by arena reset. */
int64_t fr_str_builder(void);
/* Allocate a builder with room for at least capacity bytes. Returns zero for
 * a negative capacity or allocation failure; the builder remains mutable. */
int64_t fr_str_builder_with_capacity(int64_t capacity);
int64_t fr_str_builder_append(int64_t builder, const char *s);
int64_t fr_str_builder_append_view(int64_t builder, int64_t view,
                                   int64_t start, int64_t len);
int64_t fr_str_builder_char(int64_t builder, int64_t ch);
/* Borrowed only until the builder arena resets. */
static inline const char *fr_detail_str_builder_current(int64_t handle) {
    fr_detail_str_builder *b = (fr_detail_str_builder *)fr_handle_pin(handle, FR_HANDLE_BUILDER);
    if (!b) return NULL;
    const char *result = NULL;
    if (!b->data) result = "";
    else if (b->len < b->cap) {
        b->data[b->len] = '\0';
        result = b->data;
    }
    fr_handle_unpin(handle);
    return result;
}
char *fr_str_builder_finish(int64_t builder);
/* Return an immutable snapshot by detaching the current buffer, then reset the
 * builder to empty. The returned string and subsequent builder contents do not
 * alias; both remain valid until arena reset. Returns NULL for an invalid
 * handle or allocation failure. */
char *fr_str_builder_finish_take(int64_t builder);

#ifdef __cplusplus
}
#endif

#endif
