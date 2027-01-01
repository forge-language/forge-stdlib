/* Client response parser: the result does not depend on how the bytes are split.
 * The first byte chooses the split and whether the request was a HEAD. */
#include "../../src/http_internal.h"
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static int parse(fr_http_client_response_t *r, const uint8_t *data, size_t size, size_t step, int head) {
    fr_http_client_error_t error = {0};
    *r = (fr_http_client_response_t){.head = head};
    for (;;) {
        size_t n = size - r->used < step ? size - r->used : step;
        if (n) {
            char *grown = realloc(r->data, r->used + n);
            if (!grown) abort();
            r->data = grown;
            memcpy(grown + r->used, data + r->used, n);
            r->used += n;
        }
        int state = fr_http_client_feed(r, n == 0, &error);
        assert((state < 0) == (error.code != 0));
        if (state > 0) {
            assert(r->status >= 200 && r->status <= 999);
            assert(r->headers + r->headers_len + 2 == r->body && r->body + r->body_len <= r->used);
        }
        if (state) return state > 0 ? 0 : error.code;
        assert(n);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!size) return 0;
    int head = data[0] & 1;
    size_t step = (size_t)(data[0] >> 1) + 1;
    fr_http_client_response_t whole, split;
    int expected = parse(&whole, data + 1, size - 1, SIZE_MAX, head);
    int code = parse(&split, data + 1, size - 1, step, head);
    assert(code == expected);
    if (!code) {
        assert(whole.status == split.status && whole.body == split.body && whole.body_len == split.body_len);
        assert(!whole.body_len || !memcmp(whole.data + whole.body, split.data + split.body, whole.body_len));
    }
    free(whole.data);
    free(split.data);
    return 0;
}
