/* Every JSON getter, path and array API on arbitrary documents. Input layout:
 * key/path NUL document; a missing NUL uses the whole input as both. */
#include "forge/arena.h"
#include "forge/json.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char *text = malloc(size + 1);
    if (!text) return 0;
    memcpy(text, data, size);
    text[size] = '\0';
    const char *key = text, *json = text;
    char *split = memchr(text, '\0', size);
    if (split && split < text + size) json = split + 1;

    (void)fr_json_get_string(json, key);
    (void)fr_json_get_int(json, key);
    (void)fr_json_get_path_raw(json, key);
    (void)fr_json_get_path_string(json, key);
    (void)fr_json_get_path_int(json, key);
    int64_t count = fr_json_array_len(json);
    for (int64_t i = -1; i <= (count < 8 ? count : 8); ++i) (void)fr_json_array_item(json, i);
    free(fr_json_stringify_str(key, json));
    free(fr_json_stringify_int(key, (int64_t)size));
    fr_arena_tls_reset();
    free(text);
    return 0;
}
