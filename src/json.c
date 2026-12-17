#include "forge/json.h"
#include "forge/arena.h"
#include "text_buffer.h"
#include <stdio.h>
#include <errno.h>
#include <stdbool.h>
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

static const char *find_key_value(const char *json, const char *key, char quote) {
    if (!json || !key) return NULL;
    size_t keylen = strlen(key), needed;
    if (!text_size(keylen, 2, &needed)) { errno = ENOMEM; return NULL; }
    char local[256];
    char *pattern = needed <= sizeof(local) ? local : malloc(needed);
    if (!pattern) { errno = ENOMEM; return NULL; }
    pattern[0] = '"';
    memcpy(pattern + 1, key, keylen);
    pattern[keylen + 1] = '"';
    pattern[keylen + 2] = '\0';
    const char *p = strstr(json, pattern);
    if (pattern != local) free(pattern);
    if (!p) return NULL;
    p += needed - 1;
    while (*p == ' ' || *p == ':' || *p == '\t') p++;
    if (quote == '\0') {
        /* No specific quote required: value is a bare token (e.g. a
         * number). Skip an optional leading quote so callers that
         * accept quoted numeric strings still work. */
        if (*p == '"') p++;
        return p;
    }
    if (*p != quote) return NULL;
    return p + 1;
}

const char *fr_json_get_string(const char *json, const char *key) {
    errno = 0;
    const char *start = find_key_value(json, key, '"');
    if (!start) return "";
    const char *end = start;
    while (*end && *end != '"') {
        if (*end == '\\' && end[1]) end += 2;
        else end++;
    }
    if (*end != '"') { errno = EINVAL; return ""; }
    const char *decoded = json_decode_string(start-1,end+1);
    return decoded ? decoded : "";
}

int64_t fr_json_get_int(const char *json, const char *key) {
    const char *start = find_key_value(json, key, '\0');
    if (!start) return 0;
    return atoll(start);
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
    const char *raw = fr_json_get_path_raw(json, path);
    const char *p = raw;
    if (*p == '"') p++;
    return atoll(p);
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
