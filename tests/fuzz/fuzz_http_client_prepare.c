/* Client request preparation: a prepared request must be one well-formed head
 * followed by the body. Input layout: url NUL body NUL header NUL method; the
 * method defaults to GET, or POST with a body, and a missing header is not sent. */
#include "../../src/http_internal.h"
#include "forge/http.h"
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char *text = malloc(size + 1);
    if (!text) return 0;
    memcpy(text, data, size);
    text[size] = '\0';
    const char *part[4] = {text};
    for (int i = 1; i < 4 && part[i - 1]; ++i) {
        const char *end = memchr(part[i - 1], '\0', (size_t)(text + size - part[i - 1]));
        part[i] = end ? end + 1 : NULL;
    }
    const char *body = part[1] ? part[1] : "";
    fr_http_client_request_t r;
    fr_http_client_error_t error = {0};
    if (fr_http_client_prepare(part[3] ? part[3] : part[1] ? "POST" : "GET", text, &part[2], part[2] != NULL,
                               body, &r, &error)) {
        const char *end = find_header_terminator(r.text, r.length, 0);
        assert(end && r.port > 0 && r.port <= 65535 && *r.host);
        assert((size_t)(r.text + r.length - end) - 4 == strlen(body) && !memcmp(end + 4, body, strlen(body)));
        size_t line = 0, fields = 0, hosts = 0, length = 0;
        while (r.text[line] != '\r') assert(r.text[line++] >= ' ');
        assert(r.text[line + 1] == '\n');
        for (const char *p = r.text + line + 2; p < end + 2; ++fields) {
            fr_http_field_t field;
            p = fr_http_next_field(p, end + 2, &field);
            assert(p);
            hosts += (size_t)fr_http_field_is(&field, "host");
            assert(!fr_http_field_is(&field, "transfer-encoding"));
            if (fr_http_field_is(&field, "content-length")) {
                assert(!length++ && field.value_len < 20 && strtoul(field.value, NULL, 10) == strlen(body));
            }
        }
        assert(hosts == 1 && fields == 2 + (part[2] != NULL) + length && (length || !*body));
        free(r.text);
    } else assert(error.code == FR_HTTP_INVALID && !r.text);
    free(text);
    return 0;
}
