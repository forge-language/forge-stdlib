#include "forge/json.h"
#include "forge/arena.h"
#include "forge/string.h"
#include "error_util.h"
#include "text_buffer.h"
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The public API returns NUL-terminated strings, so decoded U+0000 is
 * rejected along with malformed escapes rather than returning truncated data.
 * This validates the selected string, not the entire JSON document. */
static int json_hex4(const char *p, const char *end, uint32_t *value) {
    if ((size_t)(end - p) < 4) return 0;
    uint32_t result = 0;
    for (int i = 0; i < 4; i++) {
        unsigned char c = (unsigned char)p[i];
        unsigned digit;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
        else return 0;
        result = (result << 4) | digit;
    }
    *value = result;
    return 1;
}
static char *json_decode_string(const char *start, const char *end) {
    char *out = fr_arena_alloc(fr_arena_tls(), (size_t)(end - start), 1);
    if (!out) { errno = ENOMEM; return NULL; }
    if (end - start < 2 || *start != '"' || end[-1] != '"') {
        errno = EINVAL; return NULL;
    }
    char *write = out;
    const char *limit = end - 1;
    for (const char *p = start + 1; p < limit;) {
        unsigned char c = (unsigned char)*p++;
        if (c == '"' || c < 0x20) { errno = EINVAL; return NULL; }
        if (c != '\\') { *write++ = (char)c; continue; }
        if (p >= limit) { errno = EINVAL; return NULL; }
        c = (unsigned char)*p++;
        switch (c) {
        case '"': case '\\': case '/': *write++ = (char)c; break;
        case 'b': *write++ = '\b'; break;
        case 'f': *write++ = '\f'; break;
        case 'n': *write++ = '\n'; break;
        case 'r': *write++ = '\r'; break;
        case 't': *write++ = '\t'; break;
        case 'u': {
            uint32_t value;
            if (!json_hex4(p,limit,&value)) { errno = EINVAL; return NULL; }
            p += 4;
            if (value >= 0xd800 && value <= 0xdbff) {
                uint32_t low;
                if (limit - p < 6 || p[0] != '\\' || p[1] != 'u' ||
                    !json_hex4(p+2,limit,&low) || low < 0xdc00 || low > 0xdfff) {
                    errno = EINVAL; return NULL;
                }
                p += 6;
                value = 0x10000 + ((value - 0xd800) << 10) + low - 0xdc00;
            } else if (value >= 0xdc00 && value <= 0xdfff) {
                errno = EINVAL; return NULL;
            }
            if (value == 0) { errno = EINVAL; return NULL; }
            if (value < 0x80) *write++ = (char)value;
            else if (value < 0x800) {
                *write++ = (char)(0xc0 | (value >> 6));
                *write++ = (char)(0x80 | (value & 0x3f));
            } else if (value < 0x10000) {
                *write++ = (char)(0xe0 | (value >> 12));
                *write++ = (char)(0x80 | ((value >> 6) & 0x3f));
                *write++ = (char)(0x80 | (value & 0x3f));
            } else {
                *write++ = (char)(0xf0 | (value >> 18));
                *write++ = (char)(0x80 | ((value >> 12) & 0x3f));
                *write++ = (char)(0x80 | ((value >> 6) & 0x3f));
                *write++ = (char)(0x80 | (value & 0x3f));
            }
            break;
        }
        default: errno = EINVAL; return NULL;
        }
    }
    *write = '\0'; errno = 0; return out;
}

static size_t json_escape_size(const char *s, size_t *raw_size) {
    size_t size = 0;
    size_t raw = 0;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        size_t length = 1;
        switch (*p) {
        case '"': case '\\': case '\n': case '\r':
        case '\t': case '\b': case '\f': length = 2; break;
        default: if (*p < 0x20) length = 6;
        }
        if (length > SIZE_MAX - size) return SIZE_MAX;
        size += length;
        raw++;
    }
    *raw_size = raw;
    return size;
}

static void json_escape_write(const char *s, size_t raw_size,
                              size_t escaped_size, char *out) {
    if (raw_size == escaped_size) {
        if (raw_size == 1) out[0] = *s;
        else if (raw_size) memcpy(out, s, raw_size);
        return;
    }
    size_t size = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        char escaped;
        switch (c) {
        case '"':  escaped = '"'; break;
        case '\\': escaped = '\\'; break;
        case '\n': escaped = 'n'; break;
        case '\r': escaped = 'r'; break;
        case '\t': escaped = 't'; break;
        case '\b': escaped = 'b'; break;
        case '\f': escaped = 'f'; break;
        default:
            if (c >= 0x20) {
                out[size++] = (char)c;
                continue;
            }
            escaped = '\0';
        }
        out[size++] = '\\';
        if (escaped) {
            out[size++] = escaped;
        } else {
            static const char hex[] = "0123456789abcdef";
            out[size++] = 'u';
            out[size++] = '0';
            out[size++] = '0';
            out[size++] = hex[c >> 4];
            out[size++] = hex[c & 15];
        }
    }
}

static char *json_pair(const char *key, const char *value, bool string_value) {
    size_t keyraw = 0, valraw = 0;
    size_t keylen = json_escape_size(key, &keyraw);
    size_t vallen = string_value ? json_escape_size(value, &valraw) : strlen(value);
    size_t content;
    size_t punctuation = string_value ? 7 : 5;
    if (!text_size(keylen, vallen, &content) || content > SIZE_MAX - punctuation)
        return NULL;
    char *out = malloc(content + punctuation);
    if (!out) return NULL;
    char *p = out;
    *p++ = '{';
    *p++ = '"';
    json_escape_write(key, keyraw, keylen, p);
    p += keylen;
    *p++ = '"';
    *p++ = ':';
    if (string_value) {
        *p++ = '"';
        json_escape_write(value, valraw, vallen, p);
        p += vallen;
        *p++ = '"';
    } else {
        memcpy(p, value, vallen);
        p += vallen;
    }
    *p++ = '}';
    *p = '\0';
    return out;
}

char *fr_json_stringify_str(const char *key, const char *value) {
    return json_pair(key, value, true);
}

char *fr_json_stringify_int(const char *key, int64_t value) {
    char number[32];
    snprintf(number, sizeof(number), "%lld", (long long)value);
    return json_pair(key, number, false);
}

/* ---- depth-aware path/array accessors ----
 * Results are allocated from the thread-local arena (fr_arena_tls), not a
 * shared static buffer: callers routinely hold onto several results at once
 * (e.g. multiple json_get_path_str calls stored in different locals), and a
 * single shared buffer would silently overwrite earlier results. */

static const char *json_skip_ws(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

/* p follows the opening quote. Return end when the closing quote is missing. */
static const char *json_closing_quote(const char *p, const char *end) {
    const char *quote = memchr(p, '"', (size_t)(end - p));
    if (!quote) return end;
    if (quote == p || quote[-1] != '\\') return quote;
    while (p < end) {
        if (*p == '\\' && p + 1 < end) { p += 2; continue; }
        if (*p == '"') return p;
        p++;
    }
    return end;
}

/* Returns pointer just past the JSON value starting at p (p < end). */
static const char *json_value_end(const char *p, const char *end) {
    if (p >= end) return p;
    char c = *p;

    if (c == '"') {
        const char *quote = json_closing_quote(p + 1, end);
        return quote < end ? quote + 1 : end;
    }

    if (c == '{' || c == '[') {
        char open = c;
        char close = (c == '{') ? '}' : ']';
        int depth = 0;
        while (p < end) {
            char ch = *p;
            if (ch == '"') {
                const char *quote = json_closing_quote(p + 1, end);
                p = quote < end ? quote + 1 : end;
                continue;
            }
            if (ch == open) {
                depth++;
            } else if (ch == close) {
                depth--;
                p++;
                if (depth == 0) break;
                continue;
            }
            p++;
        }
        return p;
    }

    while (p < end) {
        char ch = *p;
        if (ch == ',' || ch == '}' || ch == ']' ||
            ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') break;
        p++;
    }
    return p;
}

/* Finds the direct child `key`'s value span inside the object [obj_start,obj_end)
   (obj_start must point at '{'). Returns 1 and sets val_start/val_end on success. */
static int json_find_child(const char *obj_start, const char *obj_end,
                           const char *key, size_t keylen, const char **val_start, const char **val_end) {
    const char *p = obj_start;
    if (p >= obj_end || *p != '{') return 0;
    p++;

    while (p < obj_end) {
        p = json_skip_ws(p, obj_end);
        if (p >= obj_end || *p == '}') break;
        if (*p == ',') { p++; continue; }
        if (*p != '"') { p++; continue; }

        const char *kstart = p + 1;
        const char *kp = json_closing_quote(kstart, obj_end);
        if (kp >= obj_end) { errno = EINVAL; return 0; }
        size_t klen = (size_t)(kp - kstart);
        bool matches;
        if (memchr(kstart,'\\',klen)) {
            const char *decoded = json_decode_string(kstart-1,kp+1);
            if (!decoded) return 0;
            matches = strlen(decoded) == keylen && memcmp(decoded, key, keylen) == 0;
        } else {
            matches = klen == keylen && memcmp(kstart, key, keylen) == 0;
        }
        p = kp + 1;
        p = json_skip_ws(p, obj_end);
        if (p < obj_end && *p == ':') p++;
        p = json_skip_ws(p, obj_end);

        const char *vstart = p;
        const char *vend = json_value_end(p, obj_end);

        if (matches) {
            *val_start = vstart;
            *val_end = vend;
            return 1;
        }
        p = vend;
    }
    return 0;
}

/* Top-level member lookup shared by the shallow getters: nested values and
 * string contents are skipped, so only direct children of the root match. */
static int json_top_value(const char *json, const char *key,
                          const char **val_start, const char **val_end) {
    if (!json || !key) return 0;
    const char *end = json + strlen(json);
    const char *start = json_skip_ws(json, end);
    return json_find_child(start, end, key, strlen(key), val_start, val_end);
}

/* Accepts an integer, optionally inside quotes; anything else is EINVAL. */
static int64_t json_parse_int(const char *p) {
    if (*p == '"') p++;
    if (*p != '-' && (*p < '0' || *p > '9')) { errno = EINVAL; return 0; }
    errno = 0;
    return strtoll(p, NULL, 10);
}

const char *fr_json_get_string(const char *json, const char *key) {
    errno = 0;
    const char *start, *end;
    if (!json_top_value(json, key, &start, &end) || *start != '"') return "";
    const char *decoded = json_decode_string(start, end);
    return decoded ? decoded : "";
}

int64_t fr_json_get_int(const char *json, const char *key) {
    errno = 0;
    const char *start, *end;
    if (!json_top_value(json, key, &start, &end)) return 0;
    return json_parse_int(start);
}

static const char *json_copy_value(const char *start, const char *end) {
    size_t len = (size_t)(end - start);
    char *out = fr_arena_alloc(fr_arena_tls(), len + 1, 1);
    if (!out) { errno = ENOMEM; return ""; }
    memcpy(out, start, len);
    out[len] = '\0';
    return out;
}

static const char *json_get_path(const char *json, const char *path, bool decode) {
    if (!json || !path) return "";

    const char *cur_start = json;
    const char *cur_end = json + strlen(json);
    const char *seg = path;
    const char *pend = path + strlen(path);

    while (seg < pend) {
        const char *dot = seg;
        while (dot < pend && *dot != '.') dot++;
        size_t seglen = (size_t)(dot - seg);

        const char *ostart = json_skip_ws(cur_start, cur_end);
        if (ostart >= cur_end || *ostart != '{') return "";

        const char *val_start = NULL, *val_end = NULL;
        if (!json_find_child(ostart, cur_end, seg, seglen, &val_start, &val_end)) return "";

        cur_start = val_start;
        cur_end = val_end;
        seg = dot + 1;
    }

    if (decode && cur_start < cur_end && *cur_start == '"') {
        const char *value = json_decode_string(cur_start, cur_end);
        return value ? value : "";
    }
    return json_copy_value(cur_start, cur_end);
}

const char *fr_json_get_path_raw(const char *json, const char *path) {
    return json_get_path(json, path, false);
}

const char *fr_json_get_path_string(const char *json, const char *path) {
    errno = 0;
    return json_get_path(json, path, true);
}

int64_t fr_json_get_path_int(const char *json, const char *path) {
    errno = 0;
    const char *raw = fr_json_get_path_raw(json, path);
    if (!*raw) return 0;
    return json_parse_int(raw);
}

int64_t fr_json_array_len(const char *json_array) {
    if (!json_array) return 0;
    const char *end = json_array + strlen(json_array);
    const char *p = json_skip_ws(json_array, end);
    if (p >= end || *p != '[') return 0;
    p++;

    p = json_skip_ws(p, end);
    if (p < end && *p == ']') return 0;

    int64_t count = 0;
    while (p < end) {
        p = json_skip_ws(p, end);
        if (p >= end || *p == ']') break;
        const char *vend = json_value_end(p, end);
        count++;
        p = json_skip_ws(vend, end);
        if (p < end && *p == ',') { p++; continue; }
        break;
    }
    return count;
}

const char *fr_json_array_item(const char *json_array, int64_t index) {
    if (!json_array || index < 0) return "";

    const char *end = json_array + strlen(json_array);
    const char *p = json_skip_ws(json_array, end);
    if (p >= end || *p != '[') return "";
    p++;

    int64_t i = 0;
    while (p < end) {
        p = json_skip_ws(p, end);
        if (p >= end || *p == ']') break;
        const char *vstart = p;
        const char *vend = json_value_end(p, end);

        if (i == index) return json_copy_value(vstart, vend);

        i++;
        p = json_skip_ws(vend, end);
        if (p < end && *p == ',') { p++; continue; }
        break;
    }
    return "";
}

/* ---- checked access ----
 * Unlike the getters above, everything below reads the whole document by the
 * JSON grammar first, so an answer never comes from malformed text. */

static int json_fail(int64_t *err_code, const char **err_msg, int code, const char *format, ...) {
    char message[96];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    const char *copy = fr_arena_strdup(fr_arena_tls(), message);
    if (!copy) code = FR_JSON_NO_MEMORY;
    fr_set_err(err_code, err_msg, code, copy ? copy : "out of memory");
    return 0;
}

/* json_next returns the brackets as themselves and these for everything else. */
enum { JSON_END = 0, JSON_NAME = 'k', JSON_TEXT = '"', JSON_INT = 'i', JSON_FLOAT = 'd',
       JSON_TRUE = 't', JSON_FALSE = 'f', JSON_NULL = 'n', JSON_MALFORMED = -1, JSON_TOO_DEEP = -2 };

typedef struct {
    const char *text, *start, *p; /* The last token is [start, p), or start is where it failed. */
    enum { JSON_STARTED, JSON_OPENED, JSON_NAMED, JSON_ENDED } state; /* What came before p. */
    int depth;
    char open[FR_JSON_MAX_DEPTH];
} JsonScan;

static void json_scan(JsonScan *s, const char *json) {
    s->text = s->start = s->p = json ? json : "";
    s->state = JSON_STARTED;
    s->depth = 0;
}

static const char *json_space(const char *p) { return p + strspn(p, " \t\n\r"); }
static bool json_digit(char c) { return c >= '0' && c <= '9'; }
static const char *json_digits(const char *p) {
    while (json_digit(*p)) p++;
    return p;
}

/* The end of the string whose opening quote is at p, or NULL. The terminating
 * NUL fails every test here, so no read passes it. */
static const char *json_strict_string(const char *p) {
    for (p++; *p != '"';) {
        int valid;
        if ((unsigned char)*p < 0x20) return NULL;
        if (*p != '\\') {
            p += text_character(p, &valid);
            if (!valid) return NULL;
        } else if (*++p == 'u') {
            if (strspn(p + 1, "0123456789abcdefABCDEF") < 4) return NULL;
            p += 5;
        } else {
            if (!*p || !strchr("\"\\/bfnrt", *p)) return NULL;
            p++;
        }
    }
    return p + 1;
}

/* Reads a word or number at s->p. */
static int json_scalar(JsonScan *s) {
    static const char *const words[] = {"true", "false", "null"};
    for (size_t i = 0; i < sizeof(words) / sizeof(*words); i++) {
        size_t length = strlen(words[i]);
        if (strncmp(s->p, words[i], length) != 0) continue;
        s->p += length;
        return *words[i];
    }
    const char *p = s->p + (*s->p == '-');
    if (!json_digit(*p)) return JSON_MALFORMED;
    int kind = JSON_INT;
    p = *p == '0' ? p + 1 : json_digits(p);
    if (*p == '.' && json_digit(p[1])) {
        kind = JSON_FLOAT;
        p = json_digits(p + 1);
    }
    if (*p == 'e' || *p == 'E') {
        const char *power = p + 1;
        if (*power == '-' || *power == '+') power++;
        if (json_digit(*power)) {
            kind = JSON_FLOAT;
            p = json_digits(power);
        }
    }
    s->p = p;
    return kind;
}

static int json_next(JsonScan *s) {
    s->start = s->p = json_space(s->p);
    /* Both closing brackets follow their opening ones by two in ASCII. */
    char close = s->depth ? (char)(s->open[s->depth - 1] + 2) : '\0';
    if ((s->state == JSON_OPENED || s->state == JSON_ENDED) && *s->p == close) {
        if (!close) return JSON_END;
        s->p++;
        s->depth--;
        s->state = JSON_ENDED;
        return close;
    }
    if (s->state == JSON_ENDED) {
        if (!close || *s->p != ',') return JSON_MALFORMED;
        s->start = s->p = json_space(s->p + 1);
    } else if (s->state == JSON_NAMED) {
        if (*s->p != ':') return JSON_MALFORMED;
        s->start = s->p = json_space(s->p + 1);
    }
    bool name = close == '}' && s->state != JSON_NAMED;
    char c = *s->p;
    if (c == '"') {
        const char *end = json_strict_string(s->p);
        if (!end) return JSON_MALFORMED;
        s->p = end;
        s->state = name ? JSON_NAMED : JSON_ENDED;
        return name ? JSON_NAME : JSON_TEXT;
    }
    if (name) return JSON_MALFORMED;
    if (c == '{' || c == '[') {
        if (s->depth == FR_JSON_MAX_DEPTH) return JSON_TOO_DEEP;
        s->open[s->depth++] = c;
        s->p++;
        s->state = JSON_OPENED;
        return c;
    }
    s->state = JSON_ENDED;
    return json_scalar(s);
}

static int json_scan_failed(const JsonScan *s, int kind, int64_t *err_code, const char **err_msg) {
    if (kind == JSON_TOO_DEEP)
        return json_fail(err_code, err_msg, FR_JSON_OUT_OF_RANGE, "JSON nested deeper than %d levels", FR_JSON_MAX_DEPTH);
    return json_fail(err_code, err_msg, FR_JSON_MALFORMED, "malformed JSON at byte %zu", (size_t)(s->start - s->text));
}

/* Finds the first member called key and checks that its token is one of kinds. */
static int json_try_member(const char *json, const char *key, const char *kinds, const char *what,
                           const char **start, const char **end, int64_t *err_code, const char **err_msg) {
    JsonScan s;
    json_scan(&s, json);
    if (!key) key = "";
    size_t length = strlen(key);
    int root = 0, found = 0, kind;
    bool next = false;
    while ((kind = json_next(&s)) > 0) {
        if (!root) root = kind;
        if (next) {
            found = kind;
            *start = s.start;
            *end = s.p;
            next = false;
        } else if (kind == JSON_NAME && s.depth == 1 && !found) {
            const char *name = s.start + 1;
            size_t size = (size_t)(s.p - name) - 1;
            if (memchr(name, '\\', size)) {
                name = json_decode_string(s.start, s.p);
                if (!name && errno == ENOMEM)
                    return json_fail(err_code, err_msg, FR_JSON_NO_MEMORY, "out of memory");
                /* No key can equal a name that text cannot hold. */
                next = name && strcmp(name, key) == 0;
            } else {
                next = size == length && memcmp(name, key, size) == 0;
            }
        }
    }
    if (kind < 0) return json_scan_failed(&s, kind, err_code, err_msg);
    if (root != '{') return json_fail(err_code, err_msg, FR_JSON_WRONG_TYPE, "JSON document is not an object");
    if (!found) return json_fail(err_code, err_msg, FR_JSON_MISSING, "JSON member is missing");
    if (!strchr(kinds, found)) return json_fail(err_code, err_msg, FR_JSON_WRONG_TYPE, "JSON member is not %s", what);
    return 1;
}

static int json_unfit(const char *what, int64_t *err_code, const char **err_msg) {
    if (errno == ENOMEM) return json_fail(err_code, err_msg, FR_JSON_NO_MEMORY, "out of memory");
    return json_fail(err_code, err_msg, FR_JSON_OUT_OF_RANGE, "JSON member does not fit in %s", what);
}

int fr_json_try_get_string(const char *json, const char *key, const char **out, int64_t *err_code, const char **err_msg) {
    const char *start, *end, *what = "a string";
    if (!json_try_member(json, key, "\"", what, &start, &end, err_code, err_msg)) return 0;
    const char *value = json_decode_string(start, end);
    if (!value) return json_unfit(what, err_code, err_msg);
    *out = value;
    return 1;
}

int fr_json_try_get_int(const char *json, const char *key, int64_t *out, int64_t *err_code, const char **err_msg) {
    const char *start, *end, *what = "an int";
    if (!json_try_member(json, key, "i", what, &start, &end, err_code, err_msg)) return 0;
    errno = 0;
    const char *number = json_copy_value(start, end);
    return fr_str_to_int(number, out) || json_unfit(what, err_code, err_msg);
}

int fr_json_try_get_float(const char *json, const char *key, double *out, int64_t *err_code, const char **err_msg) {
    const char *start, *end, *what = "a float";
    if (!json_try_member(json, key, "id", what, &start, &end, err_code, err_msg)) return 0;
    errno = 0;
    const char *number = json_copy_value(start, end);
    return fr_str_to_float(number, out) || json_unfit(what, err_code, err_msg);
}

int fr_json_try_get_bool(const char *json, const char *key, int *out, int64_t *err_code, const char **err_msg) {
    const char *start, *end;
    if (!json_try_member(json, key, "tf", "a bool", &start, &end, err_code, err_msg)) return 0;
    *out = *start == 't';
    return 1;
}

int64_t fr_json_tokens(const char *json, const char ***out, int64_t *err_code, const char **err_msg) {
    static const char kinds[][2] = {"{", "}", "[", "]", "\"", "i", "d", "t", "f", "n"};
    JsonScan s;
    int kind;
    size_t count = 0, used = 0;
    json_scan(&s, json);
    while ((kind = json_next(&s)) > 0) count += strchr("k\"id", kind) ? 2 : 1;
    if (kind < 0) return json_scan_failed(&s, kind, err_code, err_msg) - 1;
    const char **items = count > SIZE_MAX / sizeof(*items) ? NULL :
        fr_arena_alloc(fr_arena_tls(), count * sizeof(*items), 0);
    if (!items) return json_fail(err_code, err_msg, FR_JSON_NO_MEMORY, "out of memory") - 1;
    json_scan(&s, json);
    while ((kind = json_next(&s)) > 0) {
        const char *value = NULL;
        errno = 0;
        if (kind == JSON_NAME) kind = JSON_TEXT;
        if (kind == JSON_TEXT) value = json_decode_string(s.start, s.p);
        else if (kind == JSON_INT || kind == JSON_FLOAT) value = json_copy_value(s.start, s.p);
        if (errno == ENOMEM) return json_fail(err_code, err_msg, FR_JSON_NO_MEMORY, "out of memory") - 1;
        if (kind == JSON_TEXT && !value)
            return json_fail(err_code, err_msg, FR_JSON_OUT_OF_RANGE, "unsupported character in JSON text at byte %zu",
                             (size_t)(s.start - s.text)) - 1;
        size_t i = 0;
        while (*kinds[i] != kind) i++;
        items[used++] = kinds[i];
        if (value) items[used++] = value;
    }
    *out = items;
    return (int64_t)count;
}

int fr_json_quote(const char *text, const char **out, int64_t *err_code, const char **err_msg) {
    int valid = 1;
    if (!text) text = "";
    for (const char *p = text; *p && valid; p += text_character(p, &valid)) {}
    if (!valid) return json_fail(err_code, err_msg, FR_JSON_OUT_OF_RANGE, "text is not valid UTF-8");
    size_t raw, size = json_escape_size(text, &raw), total;
    char *quoted = text_size(size, 2, &total) ? fr_arena_alloc(fr_arena_tls(), total, 1) : NULL;
    if (!quoted) return json_fail(err_code, err_msg, FR_JSON_NO_MEMORY, "out of memory");
    quoted[0] = '"';
    json_escape_write(text, raw, size, quoted + 1);
    memcpy(quoted + 1 + size, "\"", 2);
    *out = quoted;
    return 1;
}
