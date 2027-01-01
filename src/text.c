/* Whole-text operations. A NULL string reads as empty text. Results live in the
 * current arena; NULL or a negative count reports a failed allocation. */
#define FORGE_STRING_NO_INLINE
#include "forge/string.h"
#include "text_buffer.h"

static const char *text(const char *s) { return s ? s : ""; }

static void *allocate(size_t count, size_t width, size_t align) {
    return count > SIZE_MAX / width ? NULL : fr_arena_alloc(fr_arena_tls(), count * width, align);
}

static size_t occurrences(const char *s, const char *part, size_t length) {
    size_t count = 0;
    if (length)
        while ((s = strstr(s, part)) != NULL) {
            ++count;
            s += length;
        }
    return count;
}

int64_t fr_str_split(const char *s, const char *separator, const char ***out) {
    s = text(s);
    separator = text(separator);
    size_t width = strlen(separator), count = occurrences(s, separator, width) + 1;
    const char **parts = allocate(count, sizeof(*parts), 0);
    char *rest = parts ? text_copy(s) : NULL;
    if (!rest) return -1;
    /* Every part ends inside one copy, where its separator began. */
    for (size_t i = 0; i + 1 < count; ++i) {
        char *end = strstr(rest, separator);
        *end = '\0';
        parts[i] = rest;
        rest = end + width;
    }
    parts[count - 1] = rest;
    *out = parts;
    return (int64_t)count;
}

char *fr_str_join(const char *const *parts, int64_t count, const char *separator) {
    separator = text(separator);
    size_t width = strlen(separator), length = 0, size;
    for (int64_t i = 0; i < count; ++i) {
        if (!text_size(length, strlen(text(parts[i])), &size)) return NULL;
        length = size - 1;
        if (i + 1 < count) {
            if (!text_size(length, width, &size)) return NULL;
            length = size - 1;
        }
    }
    char *out = allocate(length + 1, 1, 1), *end = out;
    if (!out) return NULL;
    for (int64_t i = 0; i < count; ++i) {
        size_t n = strlen(text(parts[i]));
        memcpy(end, text(parts[i]), n);
        end += n;
        if (i + 1 < count) {
            memcpy(end, separator, width);
            end += width;
        }
    }
    *end = '\0';
    return out;
}

char *fr_str_replace(const char *s, const char *from, const char *to) {
    s = text(s);
    from = text(from);
    to = text(to);
    size_t old = strlen(from), new = strlen(to), count = occurrences(s, from, old), size;
    if (new && count > SIZE_MAX / new) return NULL;
    if (!text_size(strlen(s) - count * old, count * new, &size)) return NULL;
    char *out = allocate(size, 1, 1), *end = out;
    if (!out) return NULL;
    while (count--) {
        const char *match = strstr(s, from);
        memcpy(end, s, (size_t)(match - s));
        end += match - s;
        memcpy(end, to, new);
        end += new;
        s = match + old;
    }
    strcpy(end, s);
    return out;
}

int64_t fr_str_find(const char *s, const char *part) {
    s = text(s);
    const char *match = strstr(s, text(part));
    return match ? (int64_t)(match - s) : -1;
}

int fr_str_starts_with(const char *s, const char *prefix) {
    prefix = text(prefix);
    return strncmp(text(s), prefix, strlen(prefix)) == 0;
}

int fr_str_ends_with(const char *s, const char *suffix) {
    s = text(s);
    suffix = text(suffix);
    size_t length = strlen(s), tail = strlen(suffix);
    return tail <= length && memcmp(s + length - tail, suffix, tail) == 0;
}

/* Independent of the C locale, unlike toupper and tolower. */
static char *change_case(const char *s, char first) {
    char *out = text_copy(text(s));
    for (char *p = out; p && *p; ++p)
        if (*p >= first && *p <= first + 25) *p ^= 'a' ^ 'A';
    return out;
}

char *fr_str_upper(const char *s) { return change_case(s, 'a'); }
char *fr_str_lower(const char *s) { return change_case(s, 'A'); }

int64_t fr_char_count(const char *s) {
    int64_t count = 0;
    int valid;
    for (s = text(s); *s; s += text_character(s, &valid)) ++count;
    return count;
}

int fr_char_at(const char *s, int64_t index, const char **out) {
    int valid;
    if (index < 0) return 0;
    for (s = text(s); *s && index; --index) s += text_character(s, &valid);
    if (!*s) return 0;
    size_t length = text_character(s, &valid);
    if (!valid) return 0;
    char *copy = allocate(length + 1, 1, 1);
    if (!copy) return 0;
    memcpy(copy, s, length);
    copy[length] = '\0';
    *out = copy;
    return 1;
}

int64_t fr_chars(const char *s, const char ***out) {
    static const char replacement[] = "\xef\xbf\xbd";
    size_t count = 0, size = 0;
    int valid;
    for (const char *p = text(s); *p; ++count) {
        size_t length = text_character(p, &valid);
        size_t stored = (valid ? length : sizeof(replacement) - 1) + 1;
        if (stored > SIZE_MAX - size) return -1;
        size += stored;
        p += length;
    }
    *out = NULL;
    if (!count) return 0;
    const char **items = allocate(count, sizeof(*items), 0);
    char *end = items ? allocate(size, 1, 1) : NULL;
    if (!end) return -1;
    for (size_t i = 0; i < count; ++i) {
        size_t length = text_character(s, &valid);
        size_t stored = valid ? length : sizeof(replacement) - 1;
        items[i] = end;
        memcpy(end, valid ? s : replacement, stored);
        end += stored;
        *end++ = '\0';
        s += length;
    }
    *out = items;
    return (int64_t)count;
}
