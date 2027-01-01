#ifndef FORGE_JSON_H
#define FORGE_JSON_H

#include <stdint.h>

/* String getters return arena-backed UTF-8. Malformed string escapes, lone
 * surrogates and decoded U+0000 return "" with errno=EINVAL (allocation failure:
 * ENOMEM). The NUL-terminated API cannot represent U+0000, although JSON permits
 * it. Successful string decoding clears errno. Missing values remain "";
 * these getters do not validate the complete JSON document. The int getters
 * return 0 for a missing or unreadable value as well as for a real 0, cut a
 * fraction off and clamp to the int64 range; use fr_json_try_get_* to tell. */
const char *fr_json_get_string(const char *json, const char *key);
int64_t fr_json_get_int(const char *json, const char *key);
char *fr_json_stringify_str(const char *key, const char *value);
char *fr_json_stringify_int(const char *key, int64_t value);

const char *fr_json_get_path_raw(const char *json, const char *path);
const char *fr_json_get_path_string(const char *json, const char *path);
int64_t fr_json_get_path_int(const char *json, const char *path);
int64_t fr_json_array_len(const char *json_array);
const char *fr_json_array_item(const char *json_array, int64_t index);

/* Checked access. These read the complete document by the RFC 8259 grammar and
 * return 1, or 0 with one of these codes and a message in the current arena.
 * NaN and Infinity are malformed, as is text that is not UTF-8. */
enum {
    FR_JSON_MALFORMED = 1,
    FR_JSON_MISSING = 2,
    FR_JSON_WRONG_TYPE = 3,
    /* Valid JSON that does not fit: a number outside int64 or double, text with
     * U+0000 or a lone surrogate, or nesting deeper than FR_JSON_MAX_DEPTH. */
    FR_JSON_OUT_OF_RANGE = 4,
    FR_JSON_NO_MEMORY = 5,
    FR_JSON_MAX_DEPTH = 512
};

/* The first member of the top-level object with this name. An int is written
 * without fraction or exponent; a float accepts any number. */
int fr_json_try_get_string(const char *json, const char *key, const char **out, int64_t *err_code, const char **err_msg);
int fr_json_try_get_int(const char *json, const char *key, int64_t *out, int64_t *err_code, const char **err_msg);
int fr_json_try_get_float(const char *json, const char *key, double *out, int64_t *err_code, const char **err_msg);
int fr_json_try_get_bool(const char *json, const char *key, int *out, int64_t *err_code, const char **err_msg);
/* The document's tokens in order, without commas and colons, for json_value.fg:
 * { } [ ] t f n alone, or i (integer), d (other number) or " (a name or string)
 * followed by the number as written or the decoded text. Returns the number of
 * items, or -1 for a failure. */
int64_t fr_json_tokens(const char *json, const char ***out, int64_t *err_code, const char **err_msg);
/* text as a JSON string, quotes included. */
int fr_json_quote(const char *text, const char **out, int64_t *err_code, const char **err_msg);

#endif
