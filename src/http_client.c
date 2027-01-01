#include "forge/http.h"
#include "http_internal.h"
#include "error_util.h"
#include "text_buffer.h"
#include "forge/platform.h"
#include "forge_runtime.h"
#include <ctype.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(FORGE_OS_WINDOWS)
#define client_poll WSAPoll
#define connect_pending(err) ((err) == WSAEWOULDBLOCK)
#else
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#define client_poll poll
/* An interrupted connect continues in the background as well. */
#define connect_pending(err) ((err) == EINPROGRESS || (err) == EINTR)
#endif

#define RESPONSE_LIMIT FR_HTTP_MAX_BODY /* On the wire, status line and headers included. */
#define CHUNK_LINE_LIMIT 8192
#define NO_DEADLINE INT64_MAX

#if defined(__GNUC__)
__attribute__((format(printf, 3, 4)))
#endif
static int fail(fr_http_client_error_t *error, int code, const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(error->message, sizeof(error->message), format, args);
    va_end(args);
    error->code = code;
    return 0;
}

static int fail_connection(fr_http_client_error_t *error, const char *what, int system_error) {
    error->system_error = system_error;
    return fail(error, FR_HTTP_CONNECTION, "%s", what);
}

static int timed_out(fr_http_client_error_t *error) {
    return fail(error, FR_HTTP_TIMEOUT, "request timed out");
}

/* ---- Request ---- */

static int valid_request_target(const char *p, const char *end) {
    for (; p < end; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c == '%') {
            if (end - p < 3 || !isxdigit((unsigned char)p[1]) || !isxdigit((unsigned char)p[2]))
                return 0;
            p += 2;
        } else if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') || strchr("-._~!$&'()*+,;=:@/?", c))) {
            return 0;
        }
    }
    return 1;
}

/* A name of letters, digits, '-', '_' and '.'. One that ends in a number must be
 * a dotted IPv4 address: resolvers also read 127.1 or 0x7f000001 as addresses. */
static int valid_host(fr_http_client_request_t *r) {
    struct in_addr v4;
    r->address = inet_pton(AF_INET, r->host, &v4) == 1;
    if (r->address) {
        /* Require canonical dotted decimal even on permissive platforms. */
        char canonical[INET_ADDRSTRLEN];
        return inet_ntop(AF_INET, &v4, canonical, sizeof(canonical)) &&
               strcmp(canonical, r->host) == 0;
    }
    for (const char *p = r->host; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c == '.' ? p == r->host || p[-1] == '.' : !(c < 0x80 && isalnum(c)) && c != '-' && c != '_')
            return 0;
    }
    size_t len = strlen(r->host);
    if (r->host[len - 1] == '.') len--;
    const char *label = r->host + len;
    while (label > r->host && label[-1] != '.') label--;
    size_t label_len = (size_t)(r->host + len - label);
    if (label_len > 1 && label[0] == '0' && (label[1] | 0x20) == 'x') return 0;
    return strspn(label, "0123456789") < label_len;
}

/* Fills in host, port and tls from the URL up to target. */
static int parse_authority(const char *authority, const char *target, fr_http_client_request_t *r) {
    int v6 = *authority == '[';
    const char *host = authority + v6;
    const char *host_end = memchr(host, v6 ? ']' : ':', (size_t)(target - host));
    if (!host_end) {
        if (v6) return 0;
        host_end = target;
    }
    size_t host_len = (size_t)(host_end - host);
    if (host_len == 0 || host_len >= sizeof(r->host)) return 0;
    memcpy(r->host, host, host_len);
    r->host[host_len] = '\0';
    struct in6_addr address;
    if (v6) r->address = strchr(r->host, ':') &&
                         !r->host[strspn(r->host, "0123456789abcdefABCDEF:.")] &&
                         inet_pton(AF_INET6, r->host, &address) == 1;
    if (v6 ? !r->address : !valid_host(r)) return 0;

    r->port = r->tls ? 443 : 80;
    const char *p = host_end + v6;
    if (p == target) return 1;
    if (*p++ != ':') return 0;
    int port = 0;
    for (; p < target; ++p) {
        if (*p < '0' || *p > '9') return 0;
        port = port * 10 + (*p - '0');
        if (port > 65535) return 0;
    }
    r->port = port;
    return port > 0;
}

static int append(fr_http_client_request_t *r, size_t *capacity, const char *text, size_t length) {
    if (!text_reserve(&r->text, capacity, r->length, length)) return 0;
    memcpy(r->text + r->length, text, length);
    r->length += length;
    return 1;
}
#define APPEND(text, length) \
    do { if (!append(r, &capacity, text, length)) goto no_memory; } while (0)
#define APPEND_TEXT(text) APPEND(text, strlen(text))

int fr_http_client_prepare(const char *method, const char *url, const char *const *headers,
                           int64_t header_count, const char *body, fr_http_client_request_t *r,
                           fr_http_client_error_t *error) {
    static const char *const reserved[] = {"host", "connection", "content-length", "transfer-encoding"};
    *r = (fr_http_client_request_t){0};
    if (!method) method = "";
    if (!url) url = "";
    if (!body) body = "";
    const char *m = method;
    while (fr_http_is_tchar((unsigned char)*m)) ++m;
    /* CONNECT would turn the connection into a tunnel. */
    if (*m || m == method || strcmp(method, "CONNECT") == 0)
        return fail(error, FR_HTTP_INVALID, "invalid HTTP method");
    r->head = strcmp(method, "HEAD") == 0;

    if (fr_http_ci_equal(url, "https://", 8)) {
        r->tls = 1;
        url += 8;
    } else if (fr_http_ci_equal(url, "http://", 7)) url += 7;
    const char *target = url + strcspn(url, "/?#");
    const char *end = target + strcspn(target, "#");
    if (!parse_authority(url, target, r) || !valid_request_target(target, end) ||
        (*end == '#' && !valid_request_target(end + 1, end + strlen(end))))
        return fail(error, FR_HTTP_INVALID, "invalid URL");
    if (header_count < 0 || (header_count > 0 && !headers))
        return fail(error, FR_HTTP_INVALID, "invalid HTTP headers");

    size_t capacity = 0, body_len = strlen(body);
    APPEND_TEXT(method);
    APPEND_TEXT(*target == '/' ? " " : " /");
    APPEND(target, (size_t)(end - target));
    APPEND_TEXT(" HTTP/1.1\r\nHost: ");
    APPEND(url, (size_t)(target - url));
    APPEND_TEXT("\r\n");
    for (int64_t i = 0; i < header_count; ++i) {
        size_t line = r->length;
        APPEND_TEXT(headers[i] ? headers[i] : "");
        APPEND_TEXT("\r\n");
        /* A line break inside the header leaves more than one line here. */
        fr_http_field_t field;
        if (fr_http_next_field(r->text + line, r->text + r->length, &field) != r->text + r->length) {
            fail(error, FR_HTTP_INVALID, "invalid HTTP header at index %lld", (long long)i);
            goto failed;
        }
        for (size_t k = 0; k < sizeof(reserved) / sizeof(*reserved); ++k)
            if (fr_http_field_is(&field, reserved[k])) {
                fail(error, FR_HTTP_INVALID, "HTTP header %s is set automatically", reserved[k]);
                goto failed;
            }
    }
    if (body_len || !strcmp(method, "POST") || !strcmp(method, "PUT") || !strcmp(method, "PATCH")) {
        char length_field[64];
        snprintf(length_field, sizeof(length_field), "Content-Length: %zu\r\n", body_len);
        APPEND_TEXT(length_field);
    }
    APPEND_TEXT("Connection: close\r\n\r\n");
    APPEND(body, body_len);
    return 1;
no_memory:
    fail(error, FR_HTTP_NO_MEMORY, "out of memory");
failed:
    free(r->text);
    r->text = NULL;
    return 0;
}

/* ---- Response ---- */

static int malformed(fr_http_client_error_t *error, const char *what) {
    return fail(error, FR_HTTP_PROTOCOL, "%s", what) - 1;
}

static int too_large(fr_http_client_error_t *error) {
    return fail(error, FR_HTTP_TOO_LARGE, "HTTP response exceeds the 8 MiB limit") - 1;
}

/* Reads the head that ends before body and chooses how the body is delimited
 * (RFC 9112, section 6.3), refusing every head that leaves it open. */
static int parse_response_head(fr_http_client_response_t *r, size_t body, fr_http_client_error_t *error) {
    const char *p = r->data + r->start, *end = r->data + body - 2;
    const char *eol = memchr(p, '\r', (size_t)(end - p));
    if (!eol || eol[1] != '\n' || eol - p < 12 || memcmp(p, "HTTP/1.", 7) != 0 ||
        p[7] < '0' || p[7] > '9' || p[8] != ' ' || (eol - p > 12 && p[12] != ' '))
        return malformed(error, "malformed HTTP status line");
    int minor = p[7] - '0';
    r->status = 0;
    for (int i = 9; i < 12; ++i) {
        if (p[i] < '0' || p[i] > '9') return malformed(error, "malformed HTTP status line");
        r->status = r->status * 10 + (p[i] - '0');
    }
    if (r->status < 100) return malformed(error, "malformed HTTP status line");
    for (const char *c = p + 12; c < eol; ++c)
        if (((unsigned char)*c < 0x20 && *c != '\t') || *c == 0x7F)
            return malformed(error, "malformed HTTP status line");

    p = eol + 2;
    r->headers = (size_t)(p - r->data);
    r->headers_len = (size_t)(end - p);
    r->body = body;
    int lengths = 0, chunked = 0;
    size_t length = 0;
    while (p < end) {
        fr_http_field_t field;
        p = fr_http_next_field(p, end, &field);
        if (!p) return malformed(error, "malformed HTTP header");
        if (fr_http_field_is(&field, "content-length")) {
            int bad = fr_http_field_length(&field, &length);
            if (bad == -1 || lengths++) return malformed(error, "ambiguous HTTP body length");
        } else if (fr_http_field_is(&field, "transfer-encoding")) {
            if (chunked++ || field.value_len != 7 || !fr_http_ci_equal(field.value, "chunked", 7))
                return malformed(error, "unsupported HTTP transfer encoding");
        }
    }
    if (chunked && (lengths || minor == 0)) return malformed(error, "ambiguous HTTP body length");
    if (r->status == 101) return malformed(error, "unexpected HTTP protocol switch");
    r->want = 0;
    r->next = body;
    if (r->head || r->status < 200 || r->status == 204 || r->status == 304) r->state = FR_HTTP_AT_LENGTH;
    else if (chunked) r->state = FR_HTTP_AT_CHUNK;
    else if (!lengths) r->state = FR_HTTP_AT_EOF;
    else {
        if (length > RESPONSE_LIMIT - body) return too_large(error);
        r->want = length;
        r->state = FR_HTTP_AT_LENGTH;
    }
    return 0;
}

/* The size in a line of hex digits, optional blanks and optional ";extension". */
static int parse_chunk_size(const char *p, const char *eol, size_t *size, fr_http_client_error_t *error) {
    const char *digits = p;
    size_t n = 0;
    for (; p < eol && isxdigit((unsigned char)*p); ++p) {
        int digit = *p <= '9' ? *p - '0' : (*p | 0x20) - 'a' + 10;
        if (n <= RESPONSE_LIMIT) n = n * 16 + (size_t)digit;
    }
    if (p == digits) return malformed(error, "malformed HTTP chunk size");
    while (p < eol && (*p == ' ' || *p == '\t')) ++p;
    if (p < eol && *p != ';') return malformed(error, "malformed HTTP chunk size");
    for (; p < eol; ++p)
        if (((unsigned char)*p < 0x20 && *p != '\t') || *p == 0x7F)
            return malformed(error, "malformed HTTP chunk size");
    *size = n;
    return n > RESPONSE_LIMIT ? too_large(error) : 0;
}

/* Decodes the chunks that are complete. As fr_http_client_feed. */
static int decode_chunks(fr_http_client_response_t *r, fr_http_client_error_t *error) {
    const char *end = r->data + r->used;
    for (;;) {
        const char *p = r->data + r->next, *lf = memchr(p, '\n', (size_t)(end - p));
        if ((size_t)((lf ? lf : end) - p) > CHUNK_LINE_LIMIT) return malformed(error, "HTTP chunk line too long");
        if (!lf) return 0;
        if (lf == p || lf[-1] != '\r') return malformed(error, "malformed HTTP chunk");
        if (r->state == FR_HTTP_AT_TRAILER) {
            fr_http_field_t field;
            if (lf == p + 1) return 1;
            if (fr_http_next_field(p, lf + 1, &field) != lf + 1) return malformed(error, "malformed HTTP trailer");
            r->next = (size_t)(lf + 1 - r->data);
            continue;
        }
        size_t size = 0;
        if (parse_chunk_size(p, lf - 1, &size, error)) return -1;
        const char *content = lf + 1;
        if (!size) r->state = FR_HTTP_AT_TRAILER;
        else {
            if ((size_t)(end - content) < size + 2) return 0;
            if (content[size] != '\r' || content[size + 1] != '\n') return malformed(error, "malformed HTTP chunk");
            memmove(r->data + r->body + r->body_len, content, size);
            r->body_len += size;
            content += size + 2;
        }
        r->next = (size_t)(content - r->data);
    }
}

int fr_http_client_feed(fr_http_client_response_t *r, int ended, fr_http_client_error_t *error) {
    while (r->state == FR_HTTP_AT_HEAD) {
        const char *end = r->used == r->start ? NULL :
            find_header_terminator(r->data + r->start, r->used - r->start, r->scanned - r->start);
        r->scanned = r->used;
        if (!end) return ended ? malformed(error, "HTTP response ended early") : 0;
        size_t body = (size_t)(end - r->data) + 4;
        if (parse_response_head(r, body, error)) return -1;
        if (r->status < 200) { /* 100 Continue and the like precede the response. */
            r->state = FR_HTTP_AT_HEAD;
            r->start = r->scanned = body;
        }
    }
    int done = 0;
    switch (r->state) {
    case FR_HTTP_AT_LENGTH: /* Bytes after the body belong to no request of ours. */
        done = r->used - r->body >= r->want;
        r->body_len = r->want;
        break;
    case FR_HTTP_AT_EOF:
        done = ended;
        r->body_len = r->used - r->body;
        break;
    default:
        done = decode_chunks(r, error);
    }
    return done || !ended ? done : malformed(error, "HTTP response ended early");
}

/* ---- Exchange ---- */

typedef struct {
    int fd;
    void *tls;
    int64_t deadline;
} client_link_t;

/* 1 when ready, 0 at the deadline, or -1. */
static int wait_until(int fd, short events, int64_t deadline) {
    for (;;) {
        int64_t left = deadline - fr_http_ms();
        if (left <= 0) return 0;
        struct pollfd p = {.fd = (fr_socket_t)fd, .events = events};
        int n = client_poll(&p, 1, left > INT_MAX ? INT_MAX : (int)left);
        if (n > 0) return 1;
#if !defined(FORGE_OS_WINDOWS)
        if (n < 0 && errno == EINTR) continue;
#endif
        if (n < 0) return -1;
    }
}

/* Connects by the deadline. Returns the socket, or -1 with the system error. */
static int connect_address(const struct addrinfo *address, int64_t deadline, int *system_error) {
    fr_socket_t s = socket(address->ai_family, SOCK_STREAM, IPPROTO_TCP);
    if (s == FR_SOCK_INVALID) {
        *system_error = fr_sock_err();
        return -1;
    }
    int fd = (int)s, err = 0;
    fr_sock_set_tcp_nodelay(fd);
    if (fr_sock_set_nonblocking(fd)) err = fr_sock_err();
    else if (connect(s, address->ai_addr, (socklen_t)address->ai_addrlen)) {
        err = fr_sock_err();
        if (connect_pending(err)) {
            int ready = wait_until(fd, POLLOUT, deadline);
            socklen_t size = sizeof(err);
            if (!ready) err = ETIMEDOUT;
            else if (ready < 0 || getsockopt(s, SOL_SOCKET, SO_ERROR, (void *)&err, &size)) err = fr_sock_err();
        }
    }
    if (!err) return fd;
    fr_sock_close(fd);
    *system_error = err;
    return -1;
}

/* Tries every address of the host in the resolver's order. Each gets an equal
 * share of the time left, so that one that never answers leaves some for the rest. */
static int connect_host(const fr_http_client_request_t *r, int64_t deadline, fr_http_client_error_t *error) {
    fr_platform_init();
    struct addrinfo hints = {0}, *list = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (r->address) hints.ai_flags = AI_NUMERICHOST;
    char port[8];
    snprintf(port, sizeof(port), "%d", r->port);
    /* Blocks without a limit of its own; coroutine calls run on the offload pool. */
    int failed = getaddrinfo(r->host, port, &hints, &list);
    if (failed) return fail(error, FR_HTTP_RESOLVE, "cannot resolve host: %s", gai_strerror(failed)) - 1;
    int64_t count = 0;
    for (struct addrinfo *a = list; a; a = a->ai_next) count++;
    int fd = -1, system_error = 0;
    for (struct addrinfo *a = list; a && fd < 0; a = a->ai_next, count--) {
        int64_t now = fr_http_ms(), limit = deadline;
        if (now >= deadline) break;
        if (deadline != NO_DEADLINE) limit = now + (deadline - now + count - 1) / count;
        fd = connect_address(a, limit, &system_error);
    }
    freeaddrinfo(list);
    if (fd < 0) {
        if (fr_http_ms() >= deadline) timed_out(error);
        else fail_connection(error, "cannot connect", system_error);
    }
    return fd;
}

/* As fr_http_tls_read and fr_http_tls_write, on either kind of connection. */
static ssize_t link_read(client_link_t *link, char *buf, size_t len, short *events) {
    if (link->tls) return fr_http_tls_read(link->tls, buf, len, events);
    ssize_t n = fr_sock_recv(link->fd, buf, len);
    *events = POLLIN;
    if (n == 0) return FR_HTTP_ENDED;
    return n < 0 && fr_sock_would_block(fr_sock_err()) ? 0 : n;
}

static ssize_t link_write(client_link_t *link, const char *buf, size_t len, short *events) {
    if (link->tls) return fr_http_tls_write(link->tls, buf, len, events);
    ssize_t n = fr_sock_send(link->fd, buf, len);
    *events = POLLOUT;
    return n < 0 && fr_sock_would_block(fr_sock_err()) ? 0 : n;
}

static int wait_link(client_link_t *link, short events, fr_http_client_error_t *error) {
    int ready = wait_until(link->fd, events, link->deadline);
    if (ready > 0) return 1;
    return ready ? fail_connection(error, "cannot wait for connection", fr_sock_err()) : timed_out(error);
}

static int start_tls(client_link_t *link, const fr_http_client_request_t *r, fr_http_client_error_t *error) {
    const char *reason = "";
    int state = -1;
    short events;
    link->tls = fr_http_tls_connect(link->fd, r->host, r->address, &reason);
    while (link->tls && !(state = fr_http_tls_handshake(link->tls, &events, &reason)))
        if (!wait_link(link, events, error)) return 0;
    return state > 0 ? 1 : fail(error, FR_HTTP_TLS_FAILED, "TLS connection failed: %s", reason);
}

/* Sends the request and reads the response at the same time: a server may answer
 * and stop reading before it has the whole body. */
static int transfer(client_link_t *link, const fr_http_client_request_t *r, fr_http_client_response_t *response,
                    fr_http_client_error_t *error) {
    size_t sent = 0;
    for (;;) {
        if (fr_http_ms() >= link->deadline) return timed_out(error);
        short in = 0, out = 0;
        if (sent < r->length) {
            ssize_t n = link_write(link, r->text + sent, r->length - sent, &out);
            /* After a failed send the response may still be waiting. */
            sent = n < 0 ? r->length : sent + (size_t)n;
            if (sent == r->length) out = 0;
        }
        if (!text_reserve(&response->data, &response->capacity, response->used, 1))
            return fail(error, FR_HTTP_NO_MEMORY, "out of memory");
        /* One byte past the limit is enough to detect an oversized response. */
        size_t room = response->capacity - response->used - 1;
        if (room > RESPONSE_LIMIT + 1 - response->used) room = RESPONSE_LIMIT + 1 - response->used;
        ssize_t n = link_read(link, response->data + response->used, room, &in);
        if (n == 0) {
            if (!wait_link(link, in | out, error)) return 0;
            continue;
        }
        if (n < 0 && n != FR_HTTP_ENDED) {
            if (link->tls) return fail(error, FR_HTTP_CONNECTION, "TLS connection broke off");
            return fail_connection(error, "connection broke off", fr_sock_err());
        }
        if (n > 0) response->used += (size_t)n;
        int done = response->used > RESPONSE_LIMIT ? too_large(error) : fr_http_client_feed(response, n < 0, error);
        if (done) return done > 0;
    }
}

/* timeout_ms 0 sets no limit. response->data is malloc'd, also on failure, and
 * has room for one more byte after the received ones. */
static int client_exchange(const char *method, const char *url, const char *const *headers, int64_t header_count,
                           const char *body, int64_t timeout_ms, fr_http_client_response_t *response,
                           fr_http_client_error_t *error) {
    int64_t now = fr_http_ms();
    client_link_t link = {-1, NULL, timeout_ms && timeout_ms < NO_DEADLINE - now ? now + timeout_ms : NO_DEADLINE};
    fr_http_client_request_t request;
    if (!fr_http_client_prepare(method, url, headers, header_count, body, &request, error)) return 0;
    response->head = request.head;
    int ok = 0;
    if (request.tls && !fr_http_has_tls())
        fail(error, FR_HTTP_TLS_FAILED, "TLS is not available in this build");
    else if ((link.fd = connect_host(&request, link.deadline, error)) >= 0)
        ok = (!request.tls || start_tls(&link, &request, error)) && transfer(&link, &request, response, error);
    if (link.tls) fr_http_tls_close(link.tls);
    fr_sock_close(link.fd);
    free(request.text);
    return ok;
}

static char *body_of(const char *method, const char *url, const char *body) {
    fr_http_client_response_t r = {0};
    fr_http_client_error_t error;
    if (!client_exchange(method, url, NULL, 0, body, 0, &r, &error)) {
        free(r.data);
        return NULL;
    }
    memmove(r.data, r.data + r.body, r.body_len);
    r.data[r.body_len] = '\0';
    return r.data;
}

char *fr_http_get(const char *url) {
    return body_of("GET", url, NULL);
}

char *fr_http_post(const char *url, const char *body) {
    return body_of("POST", url, body);
}

char *fr_http_get_text(const char *url) {
    return text_to_arena(fr_http_get(url));
}

char *fr_http_post_text(const char *url, const char *body) {
    return text_to_arena(fr_http_post(url, body));
}

int64_t fr_http_exchange(const char *method, const char *url, const char *const *headers,
                         int64_t header_count, const char *body, int64_t timeout_ms,
                         const char ***out, int64_t *err_code, const char **err_msg) {
    fr_http_client_response_t r = {0};
    fr_http_client_error_t error = {0};
    const char **items = NULL;
    if (timeout_ms <= 0) fail(&error, FR_HTTP_INVALID, "HTTP timeout must be at least 1 ms");
    else if (client_exchange(method, url, headers, header_count, body, timeout_ms, &r, &error)) {
        char status[16];
        snprintf(status, sizeof(status), "%d", r.status);
        r.data[r.headers + r.headers_len] = '\0'; /* On the blank line. */
        r.data[r.body + r.body_len] = '\0';
        if (memchr(r.data + r.body, '\0', r.body_len))
            fail(&error, FR_HTTP_PROTOCOL, "HTTP body contains a NUL byte");
        else if (!(items = fr_arena_alloc(fr_arena_tls(), 3 * sizeof(*items), 0)) ||
                 !(items[0] = text_copy(status)) || !(items[1] = text_copy(r.data + r.headers)) ||
                 !(items[2] = text_copy(r.data + r.body)))
            fail(&error, FR_HTTP_NO_MEMORY, "out of memory");
    }
    free(r.data);
    if (!error.code) {
        *out = items;
        return 3;
    }
    if (error.system_error) {
        const char *reason;
        size_t used = strlen(error.message);
        fr_set_err(NULL, &reason, error.system_error, NULL);
        snprintf(error.message + used, sizeof(error.message) - used, ": %s", reason);
    }
    const char *message = text_copy(error.message);
    fr_set_err(err_code, err_msg, message ? error.code : FR_HTTP_NO_MEMORY, message ? message : "out of memory");
    return -1;
}

#ifdef FR_HAS_CORO_SUSPEND
static char *http_heap_dup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *copy = (char *)malloc(n);
    if (copy) memcpy(copy, s, n);
    return copy;
}

typedef struct {
    char *method;
    char *url;
    char **headers;
    int64_t header_count;
    char *body;
    int64_t timeout_ms;
    int ok;
    fr_http_client_response_t r;
    fr_http_client_error_t error;
} http_exchange_ctx_t;

static void http_exchange_ctx_free(void *arg) {
    http_exchange_ctx_t *ctx = (http_exchange_ctx_t *)arg;
    if (!ctx) return;
    free(ctx->method);
    free(ctx->url);
    if (ctx->headers) {
        for (int64_t i = 0; i < ctx->header_count; i++) free(ctx->headers[i]);
        free(ctx->headers);
    }
    free(ctx->body);
    free(ctx->r.data);
    free(ctx);
}

static void http_exchange_offload_run(void *arg) {
    http_exchange_ctx_t *ctx = (http_exchange_ctx_t *)arg;
    if (ctx->timeout_ms <= 0) {
        fail(&ctx->error, FR_HTTP_INVALID, "HTTP timeout must be at least 1 ms");
        ctx->ok = 0;
        return;
    }
    ctx->ok = client_exchange(ctx->method, ctx->url, (const char *const *)ctx->headers,
                              ctx->header_count, ctx->body, ctx->timeout_ms, &ctx->r, &ctx->error);
}

int fr_http_exchange_coro(struct fr_coro *coro, const char *method, const char *url,
                          const char *const *headers, int64_t header_count,
                          const char *body, int64_t timeout_ms,
                          const char ***out, int64_t *err_code, const char **err_msg,
                          int64_t *rc) {
    void *done = NULL;
    int pending = 0;
    if (fr_coro_offload_poll(coro, &done, &pending)) {
        http_exchange_ctx_t *ctx = (http_exchange_ctx_t *)done;
        const char **items = NULL;
        if (ctx->ok) {
            char status[16];
            snprintf(status, sizeof(status), "%d", ctx->r.status);
            ctx->r.data[ctx->r.headers + ctx->r.headers_len] = '\0';
            ctx->r.data[ctx->r.body + ctx->r.body_len] = '\0';
            if (memchr(ctx->r.data + ctx->r.body, '\0', ctx->r.body_len))
                fail(&ctx->error, FR_HTTP_PROTOCOL, "HTTP body contains a NUL byte");
            else if (!(items = fr_arena_alloc(fr_arena_tls(), 3 * sizeof(*items), 0)) ||
                     !(items[0] = text_copy(status)) ||
                     !(items[1] = text_copy(ctx->r.data + ctx->r.headers)) ||
                     !(items[2] = text_copy(ctx->r.data + ctx->r.body)))
                fail(&ctx->error, FR_HTTP_NO_MEMORY, "out of memory");
        }
        if (!ctx->error.code) {
            *out = items;
            if (rc) *rc = 3;
        } else {
            if (ctx->error.system_error) {
                const char *reason;
                size_t used = strlen(ctx->error.message);
                fr_set_err(NULL, &reason, ctx->error.system_error, NULL);
                snprintf(ctx->error.message + used, sizeof(ctx->error.message) - used, ": %s", reason);
            }
            const char *message = text_copy(ctx->error.message);
            fr_set_err(err_code, err_msg, message ? ctx->error.code : FR_HTTP_NO_MEMORY,
                       message ? message : "out of memory");
            if (rc) *rc = -1;
        }
        http_exchange_ctx_free(ctx);
        return 1;
    }
    if (pending) return 0;
    int r = fr_coro_offload_reserve(coro);
    if (r == 0) return 0;
    if (r < 0) {
        fr_set_err(err_code, err_msg, FR_HTTP_CONNECTION, "scheduler stopping");
        if (rc) *rc = -1;
        return 1;
    }
    http_exchange_ctx_t *ctx = (http_exchange_ctx_t *)calloc(1, sizeof(*ctx));
    int alloc_fail = !ctx;
    if (!alloc_fail && method && !(ctx->method = http_heap_dup(method))) alloc_fail = 1;
    if (!alloc_fail && url && !(ctx->url = http_heap_dup(url))) alloc_fail = 1;
    if (!alloc_fail && body && !(ctx->body = http_heap_dup(body))) alloc_fail = 1;
    if (!alloc_fail && header_count > 0 && headers) {
        if ((uint64_t)header_count > SIZE_MAX / sizeof(char *)) {
            alloc_fail = 1;
        } else {
            ctx->headers = (char **)calloc((size_t)header_count, sizeof(char *));
            if (!ctx->headers) alloc_fail = 1;
            else {
                ctx->header_count = header_count;
                for (int64_t i = 0; i < header_count; i++) {
                    if (headers[i] && !(ctx->headers[i] = http_heap_dup(headers[i]))) {
                        alloc_fail = 1;
                        break;
                    }
                }
            }
        }
    } else if (!alloc_fail) {
        ctx->header_count = header_count;
    }
    if (alloc_fail) {
        fr_coro_offload_cancel_reserve(coro);
        http_exchange_ctx_free(ctx);
        fr_set_err(err_code, err_msg, FR_HTTP_NO_MEMORY, "out of memory");
        if (rc) *rc = -1;
        return 1;
    }
    ctx->timeout_ms = timeout_ms;
    if (fr_coro_offload_submit(coro, http_exchange_offload_run, ctx, http_exchange_ctx_free) != 0) {
        http_exchange_ctx_free(ctx);
        fr_set_err(err_code, err_msg, FR_HTTP_CONNECTION, "scheduler stopping");
        if (rc) *rc = -1;
        return 1;
    }
    return 0;
}
#endif
