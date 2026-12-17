/* Client request preparation: a prepared header must be a single well-formed
 * head. Input layout: url NUL body; without a NUL there is no body. */
#include "../../src/http_internal.h"
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static size_t count(const char *s, size_t len, const char *needle) {
    size_t n = 0, k = strlen(needle);
    for (size_t i = 0; i + k <= len; ++i) n += !memcmp(s + i, needle, k);
    return n;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char *text = malloc(size + 1);
    if (!text) return 0;
    memcpy(text, data, size);
    text[size] = '\0';
    char *split = memchr(text, '\0', size);
    const char *body = split && split < text + size ? split + 1 : NULL;
    fr_http_client_request_t r;
    if (fr_http_client_prepare(text, body, &r)) {
        assert(r.header_len == strlen(r.header));
        assert(count(r.header, r.header_len, "\r\n\r\n") == 1);
        assert(r.header_len >= 4 && !memcmp(r.header + r.header_len - 4, "\r\n\r\n", 4));
        const char *line_end = strstr(r.header, "\r\n");
        assert(line_end && !memchr(r.header, '\n', (size_t)(line_end - r.header)) &&
               !memchr(r.header, '\r', (size_t)(line_end - r.header)));
        const char *host = strstr(line_end, "\r\nHost: ");
        assert(host == line_end);
        host += strlen("\r\nHost: ");
        const char *host_end = strstr(host, "\r\n");
        assert(host_end && !memchr(host, '\n', (size_t)(host_end - host)) &&
               !memchr(host, '\r', (size_t)(host_end - host)));
        assert(r.port > 0 && r.port <= 65535 && strlen(r.host) < sizeof(r.host));
        assert(r.body_len == (body ? strlen(body) : 0));
        free(r.header);
    }
    free(text);
    return 0;
}
