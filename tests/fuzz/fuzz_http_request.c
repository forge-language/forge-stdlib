/* Server request-line and header parser on arbitrary heads. */
#include "../../src/http_internal.h"
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    /* fr_http_accept passes only heads ending in the first CRLFCRLF. */
    const uint8_t *end = NULL;
    for (size_t i = 0; i + 4 <= size; ++i)
        if (!memcmp(data + i, "\r\n\r\n", 4)) { end = data + i + 4; break; }
    if (!end) return 0;
    size_t len = (size_t)(end - data);
    char *head = malloc(len);
    if (!head) return 0;
    memcpy(head, data, len);
    char method[16], path[512];
    size_t body_len = 0;
    if (fr_http_parse_head(head, len, method, sizeof(method), path, sizeof(path), &body_len) == 0) {
        assert(strlen(method) > 0 && strlen(method) < sizeof(method));
        assert(strlen(path) > 0 && strlen(path) < sizeof(path));
        assert(body_len <= 8 * 1024 * 1024);
    }
    free(head);
    return 0;
}
