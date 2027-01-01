#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../src/http_internal.h"
#include "forge/http.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LIMIT FR_HTTP_MAX_BODY
#define COUNT(array) (sizeof(array) / sizeof(*(array)))

static fr_http_client_error_t error;

static void request_is(const char *method, const char *url, const char *header, const char *body,
                       const char *host, int port, const char *expected) {
    fr_http_client_request_t r;
    assert(fr_http_client_prepare(method, url, &header, header != NULL, body, &r, &error));
    assert(strcmp(r.host, host) == 0 && r.port == port);
    assert(r.length == strlen(expected) && memcmp(r.text, expected, r.length) == 0);
    free(r.text);
}

static int rejects(const char *method, const char *url, const char *header) {
    fr_http_client_request_t r;
    error.code = 0;
    return !fr_http_client_prepare(method, url, &header, header != NULL, "", &r, &error) &&
           !r.text && error.code == FR_HTTP_INVALID && *error.message;
}

static void test_requests(void) {
    request_is("GET", "http://127.0.0.1", NULL, NULL, "127.0.0.1", 80,
               "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    request_is("GET", "HTTP://127.0.0.1:8080?name=two%20words#part", NULL, NULL, "127.0.0.1", 8080,
               "GET /?name=two%20words HTTP/1.1\r\nHost: 127.0.0.1:8080\r\nConnection: close\r\n\r\n");
    request_is("POST", "127.0.0.1:65535/data", NULL, "abc", "127.0.0.1", 65535,
               "POST /data HTTP/1.1\r\nHost: 127.0.0.1:65535\r\nContent-Length: 3\r\nConnection: close\r\n\r\nabc");
    request_is("POST", "127.0.0.1:1#section", NULL, "", "127.0.0.1", 1,
               "POST / HTTP/1.1\r\nHost: 127.0.0.1:1\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    request_is("GET", "http://my-host.example/a", "X-Empty:", NULL, "my-host.example", 80,
               "GET /a HTTP/1.1\r\nHost: my-host.example\r\nX-Empty:\r\nConnection: close\r\n\r\n");
    request_is("DELETE", "https://[::1]:8443/a", "Accept: text/plain", NULL, "::1", 8443,
               "DELETE /a HTTP/1.1\r\nHost: [::1]:8443\r\nAccept: text/plain\r\nConnection: close\r\n\r\n");
    fr_http_client_request_t r;
    assert(fr_http_client_prepare("HEAD", "https://localhost", NULL, 0, NULL, &r, &error));
    assert(r.tls && r.port == 443 && r.head && !r.address);
    free(r.text);

    char url[2048] = "http://127.0.0.1/";
    size_t prefix = strlen(url);
    memset(url + prefix, 'a', sizeof(url) - prefix - 1);
    url[sizeof(url) - 1] = '\0';
    char expected[4096];
    snprintf(expected, sizeof(expected), "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
             url + prefix - 1);
    request_is("GET", url, NULL, NULL, "127.0.0.1", 80, expected);

    static const char *const urls[] = {
        NULL, "", "http://", "https://", "http:///path", "ftp://host/", "http://127.0.0.256/", "127.1", "2130706433",
        "0x7f000001", "127.0.0.0x1", "127.0.0.1.", "127.0.0.1:", "127.0.0.1:0", "127.0.0.1:65536", "127.0.0.1:http",
        "127.0.0.1/two words", "127.0.0.1/item%", "127.0.0.1/a\r\nX: 1", "127.0.0.1/a\nb", "127.0.0.1/a#b\r\nX: 1",
        "127.0.0.1/a#b\nc", "host\r\nX: 1/", "host\n",
        "user@host/", "user:1@host/", "host\\evil/", "a..b", ".a", ".", "h\xc3\xb6st/", "[::1", "[::1]x", "[::1]:",
        "[]", "[127.0.0.1]", "[fe80::1%25lo]", "::1",
    };
    for (size_t i = 0; i < COUNT(urls); ++i) assert(rejects("GET", urls[i], NULL));
    char host[300];
    memset(host, 'a', sizeof(host));
    host[256] = '\0';
    assert(rejects("GET", host, NULL));

    static const char *const methods[] = {NULL, "", "GET ", "G\r\nX", "GET\n", "GET / HTTP/1.1\r\nX: 1", "CONNECT"};
    for (size_t i = 0; i < COUNT(methods); ++i) assert(rejects(methods[i], "localhost", NULL));
    static const char *const headers[] = {
        "", "Name", ": value", "Na me: x", "Name : x", " Name: x", "X: a\r\nY: b", "X: a\r\n", "X: a\r", "X: a\n",
        "X: a\nY: b", "X: a\r\n\r\nGET / HTTP/1.1", "X: \x01", "X: \x7f", "Host: other", "host: other",
        "Content-Length: 5", "TRANSFER-ENCODING: chunked", "Connection: keep-alive",
    };
    for (size_t i = 0; i < COUNT(headers); ++i) assert(rejects("GET", "localhost", headers[i]));
    static const char *const null_header[] = {NULL};
    assert(!fr_http_client_prepare("GET", "localhost", null_header, 1, "", &r, &error));
    assert(!fr_http_client_prepare("GET", "localhost", NULL, 1, "", &r, &error));
    assert(!fr_http_client_prepare("GET", "localhost", NULL, -1, "", &r, &error));
}

/* Feeds length bytes in steps, each time in a buffer of exactly the received
 * size. Returns the error code, 0 for a complete response. The caller frees data. */
static int parse(fr_http_client_response_t *r, const char *bytes, size_t length, size_t step, int head) {
    *r = (fr_http_client_response_t){.head = head};
    int state = 0;
    while (!state) {
        size_t n = length - r->used < step ? length - r->used : step;
        if (n) {
            r->data = realloc(r->data, r->used + n);
            assert(r->data);
            memcpy(r->data + r->used, bytes + r->used, n);
            r->used += n;
        }
        error.code = 0;
        state = fr_http_client_feed(r, n == 0, &error);
        assert(n || state); /* The end of the stream always decides. */
    }
    assert((state < 0) == (error.code != 0));
    return error.code;
}

static int parse_code(const char *bytes, size_t step) {
    fr_http_client_response_t r;
    int code = parse(&r, bytes, strlen(bytes), step, 0);
    free(r.data);
    return code;
}

#define OK "HTTP/1.1 200 OK\r\n"
#define CHUNKED OK "Transfer-Encoding: chunked\r\n\r\n"

static void test_responses(void) {
    static const struct { const char *bytes; int head, status; const char *headers, *body; int needs_end; } good[] = {
        {OK "Content-Length: 5\r\n\r\nreply", 0, 200, "Content-Length: 5\r\n", "reply", 0},
        {OK "content-length:\t5 \r\n\r\nreplyextra", 0, 200, "content-length:\t5 \r\n", "reply", 0},
        {OK "\r\nuntil close", 0, 200, "", "until close", 1},
        {"HTTP/1.0 404\r\nA: 1\r\nB:\r\n\r\ngone", 0, 404, "A: 1\r\nB:\r\n", "gone", 1},
        {OK "Content-Length: 0\r\n\r\n", 0, 200, "Content-Length: 0\r\n", "", 0},
        {"HTTP/1.1 204 No Content\r\n\r\n", 0, 204, "", "", 0},
        {"HTTP/1.1 304 Not Modified\r\nContent-Length: 9\r\n\r\n", 0, 304, "Content-Length: 9\r\n", "", 0},
        {OK "Content-Length: 9\r\n\r\n", 1, 200, "Content-Length: 9\r\n", "", 0},
        {OK "Transfer-Encoding: chunked\r\n\r\n", 1, 200, "Transfer-Encoding: chunked\r\n", "", 0},
        {"HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 103 Early\r\nLink: x\r\n\r\n" OK "Content-Length: 1\r\n\r\nx",
         0, 200, "Content-Length: 1\r\n", "x", 0},
        {CHUNKED "5\r\nhello\r\n1;a=b\r\n \r\n00A \t\r\nwide world\r\n0\r\n\r\n",
         0, 200, "Transfer-Encoding: chunked\r\n", "hello wide world", 0},
        {OK "Transfer-Encoding: CHUNKED\r\n\r\n3\r\na\r\n\r\n0;x\r\nTrailer: 1\r\n\r\n",
         0, 200, "Transfer-Encoding: CHUNKED\r\n", "a\r\n", 0},
        {CHUNKED "0\r\n\r\n", 0, 200, "Transfer-Encoding: chunked\r\n", "", 0},
        {"HTTP/1.1 302 Found\r\nLocation: http://other/\r\nContent-Length: 0\r\n\r\n",
         0, 302, "Location: http://other/\r\nContent-Length: 0\r\n", "", 0},
    };
    for (size_t i = 0; i < COUNT(good); ++i) {
        size_t length = strlen(good[i].bytes);
        for (size_t step = 1; step <= length; ++step) {
            fr_http_client_response_t r;
            assert(parse(&r, good[i].bytes, length, step, good[i].head) == 0);
            assert(r.status == good[i].status);
            assert(r.headers_len == strlen(good[i].headers) && !memcmp(r.data + r.headers, good[i].headers, r.headers_len));
            assert(r.body_len == strlen(good[i].body) && !memcmp(r.data + r.body, good[i].body, r.body_len));
            free(r.data);
        }
        /* No prefix passes for a response, except where only the end of the stream marks it. */
        const char *body = strstr(good[i].bytes, "\r\n\r\n");
        for (size_t cut = 0; cut < length; ++cut) {
            if (good[i].needs_end && cut >= (size_t)(body - good[i].bytes) + 4) break;
            if (strstr(good[i].bytes, "extra") && cut >= length - 5) break;
            fr_http_client_response_t r;
            assert(parse(&r, good[i].bytes, cut, length, good[i].head) == FR_HTTP_PROTOCOL);
            free(r.data);
        }
    }

    static const char *const bad[] = {
        "SSH-2.0-x\r\n\r\n", "HTTP/2 200 OK\r\n\r\n", "HTTP/1.1  200 OK\r\n\r\n", "HTTP/1.1 20 OK\r\n\r\n",
        "HTTP/1.1 2000 OK\r\n\r\n", "HTTP/1.1 099 X\r\n\r\n", "HTTP/1.1 2x0 OK\r\n\r\n", "\r\n\r\n",
        "HTTP/1.1 200 O\nK\r\n\r\n", "HTTP/1.1 101 Switch\r\nUpgrade: x\r\n\r\n",
        OK "NoColon\r\n\r\n", OK "Bad Name: x\r\n\r\n", OK "Name : x\r\n\r\n", OK "A: 1\r\n folded\r\n\r\n",
        OK "A: 1\nB: 2\r\n\r\n", OK "A: \x01\r\n\r\n",
        OK "Content-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
        OK "Transfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\n0\r\n\r\n",
        OK "Content-Length: 5\r\nContent-Length: 6\r\n\r\nreply!", OK "Content-Length: 5\r\ncontent-length: 5\r\n\r\nreply",
        OK "Content-Length: 5, 5\r\n\r\nreply", OK "Content-Length: +5\r\n\r\nreply", OK "Content-Length: -1\r\n\r\n",
        OK "Content-Length:\r\n\r\n", OK "Content-Length: 0x5\r\n\r\nreply",
        OK "Content-Length: 99999999999999999999x\r\n\r\n",
        OK "Transfer-Encoding: gzip, chunked\r\n\r\n0\r\n\r\n", OK "Transfer-Encoding: identity\r\n\r\n",
        OK "Transfer-Encoding: xchunked\r\n\r\n0\r\n\r\n",
        OK "Transfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
        "HTTP/1.0 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
        CHUNKED "\r\n", CHUNKED "g\r\n", CHUNKED " 5\r\nhello\r\n", CHUNKED "-1\r\n", CHUNKED "0x5\r\nhello\r\n",
        CHUNKED "5\nhello\r\n0\r\n\r\n", CHUNKED "5\r\nhelloX\r\n0\r\n\r\n", CHUNKED "5\r\nhello\n0\r\n\r\n",
        CHUNKED "5 5\r\nhello\r\n", CHUNKED "5;\x01\r\nhello\r\n", CHUNKED "5;a\rb\r\nhello\r\n",
        CHUNKED "0\r\nbad\r\n\r\n", CHUNKED "0\r\nA: 1\n\r\n", CHUNKED "0\r\nA: a\rb\r\n\r\n",
    };
    for (size_t i = 0; i < COUNT(bad); ++i)
        for (size_t step = 1; step <= strlen(bad[i]); ++step) assert(parse_code(bad[i], step) == FR_HTTP_PROTOCOL);
    static const char nul[] = OK "A: \0b\r\n\r\n";
    fr_http_client_response_t r;
    assert(parse(&r, nul, sizeof(nul) - 1, 1, 0) == FR_HTTP_PROTOCOL);
    free(r.data);

    static const char *const large[] = {
        OK "Content-Length: 8388608\r\n\r\n", OK "Content-Length: 99999999999999999999999\r\n\r\n",
        CHUNKED "800001\r\n", CHUNKED "fffffffffffffffffffff\r\n", CHUNKED "10000000000000005\r\nhello\r\n0\r\n\r\n",
    };
    for (size_t i = 0; i < COUNT(large); ++i) assert(parse_code(large[i], 1) == FR_HTTP_TOO_LARGE);

    char line[8300] = CHUNKED "1;";
    memset(line + strlen(CHUNKED "1;"), 'a', 8200);
    assert(parse_code(line, 1000) == FR_HTTP_PROTOCOL);
}

#ifdef FORGE_TEST_HTTP_TRANSPORT
#include "forge/arena.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

/* The client polls whenever it has nothing left to do, so the server under test
 * runs inside poll: one step per call, on a clock that only the test moves. */
extern int64_t (*fr_http_test_clock)(void);
static int64_t now;
static int64_t test_clock(void) { return now; }

static struct {
    int listener, peer;
    const char *reply;
    size_t length, sent, step; /* step bytes per poll. */
    int hold;                  /* Keep the connection open after the reply. */
    int64_t delay;             /* Passes at each poll. */
    int refuse_body;           /* Answer after the head and read no further. */
    int closed;
    char request[512];
    size_t received;
} server;
static int silent_connects, interrupts, fail_allocation;

void *__real_fr_arena_alloc(fr_arena_t *arena, size_t size, int zero);
void *__wrap_fr_arena_alloc(fr_arena_t *arena, size_t size, int zero) {
    return fail_allocation && !--fail_allocation ? NULL : __real_fr_arena_alloc(arena, size, zero);
}

/* The system calls below the client. Only its sockets name IPPROTO_TCP. */
static struct {
    int fd, opened, closed;
    int calls, short_writes, interrupted, blocked, failed;
    size_t sent;
} transport;
static int send_faults;               /* Interrupt, shorten and block sends in turn. */
static size_t send_limit = SIZE_MAX;  /* The send after this many bytes fails. */

int __real_socket(int family, int type, int protocol);
int __wrap_socket(int family, int type, int protocol) {
    int fd = __real_socket(family, type, protocol);
    if (fd >= 0 && protocol == IPPROTO_TCP) {
        transport.fd = fd;
        transport.opened++;
    }
    return fd;
}

int __real_close(int fd);
int __wrap_close(int fd) {
    if (fd == transport.fd) {
        transport.fd = -1;
        transport.closed++;
    }
    int result = __real_close(fd);
    assert(!result); /* A second close finds no descriptor. */
    return result;
}

ssize_t __real_send(int fd, const void *data, size_t length, int flags);
ssize_t __wrap_send(int fd, const void *data, size_t length, int flags) {
    if (fd != transport.fd) return __real_send(fd, data, length, flags);
    /* fr_sock_send reports the bytes before an error first, so the client meets
     * the error on its next send, and must not send again after that. */
    assert(length > 0 && transport.failed < 2);
    if (transport.sent == send_limit) {
        transport.failed++;
        errno = EPIPE;
        return -1;
    }
    if (length > send_limit - transport.sent) length = send_limit - transport.sent;
    if (send_faults) {
        /* Blocks twice in a row: the first follows sent bytes, so only the second
         * reaches the client as a send that did nothing. */
        int step = transport.calls++ % 5;
        if (step == 0 || step >= 3) {
            if (step) transport.blocked++;
            else transport.interrupted++;
            errno = step ? EAGAIN : EINTR;
            return -1;
        }
        if (length > 7) {
            length = 7;
            transport.short_writes++;
        }
    }
    ssize_t n = __real_send(fd, data, length, flags);
    if (n > 0) transport.sent += (size_t)n;
    return n;
}

static int request_complete(void) {
    /* What was sent before a failure is all that the server gets. */
    if (transport.failed) return server.peer >= 0 && server.received == transport.sent;
    char *end = memmem(server.request, server.received, "\r\n\r\n", 4);
    if (!end) return 0;
    const char *length = memmem(server.request, server.received, "Content-Length: ", 16);
    size_t body = length && !server.refuse_body ? strtoul(length + 16, NULL, 10) : 0;
    return (size_t)(server.request + server.received - end) - 4 >= body;
}

int __real_poll(struct pollfd *fds, nfds_t count, int timeout);

/* With wait set the client has sent everything, so what is missing here is only
 * on its way. Returns 1 if the client has something new to read. */
static int serve_step(int wait) {
    while (!request_complete()) {
        int fd = server.peer < 0 ? server.listener : server.peer;
        int ready = __real_poll(&(struct pollfd){.fd = fd, .events = POLLIN}, 1, wait ? 5000 : 0);
        assert(ready > 0 || !wait);
        if (ready <= 0) return 0;
        if (server.peer < 0) {
            server.peer = accept4(fd, NULL, NULL, SOCK_NONBLOCK);
            assert(server.peer >= 0);
            continue;
        }
        ssize_t n = recv(fd, server.request + server.received, sizeof(server.request) - server.received, 0);
        assert(n > 0 || (n == 0 && !server.received));
        if (n == 0) { /* A connection that the client gave up. */
            close(server.peer);
            server.peer = -1;
        }
        server.received += (size_t)n;
    }
    if (server.closed) return 1;
    size_t n = server.length - server.sent < server.step ? server.length - server.sent : server.step;
    if (n) {
        ssize_t sent = send(server.peer, server.reply + server.sent, n, MSG_NOSIGNAL);
        assert(sent > 0 || errno == EAGAIN);
        if (sent > 0) server.sent += (size_t)sent;
    }
    if (server.sent == server.length && !server.hold) {
        shutdown(server.peer, SHUT_WR);
        server.closed = 1;
    }
    return n || server.closed;
}

int __wrap_poll(struct pollfd *fds, nfds_t count, int timeout) {
    assert(count == 1 && timeout > 0);
    if (interrupts) {
        interrupts--;
        errno = EINTR;
        return -1;
    }
    if (silent_connects) { /* An address that never answers. */
        silent_connects--;
        now += timeout;
        return 0;
    }
    int answered = serve_step(!(fds->events & POLLOUT));
    now += server.delay < timeout ? server.delay : timeout;
    if (answered || fds->events & POLLOUT) {
        int ready = __real_poll(fds, count, 5000);
        assert(ready > 0);
        return ready;
    }
    now += timeout; /* The server has nothing more to say. */
    return 0;
}

int __wrap___poll_chk(struct pollfd *fds, nfds_t count, int timeout, size_t fdslen) {
    (void)fdslen;
    return __wrap_poll(fds, count, timeout);
}

static struct addrinfo *addresses;
static int64_t resolve_time;
static int resolve_error, resolved, freed;

int __wrap_getaddrinfo(const char *host, const char *port, const struct addrinfo *hints, struct addrinfo **out) {
    assert(strcmp(host, "service.test") == 0 && strcmp(port, "8000") == 0);
    assert(hints->ai_family == AF_UNSPEC && hints->ai_socktype == SOCK_STREAM && !hints->ai_flags);
    ++resolved;
    now += resolve_time;
    if (!resolve_error) *out = addresses;
    return resolve_error;
}
void __wrap_freeaddrinfo(struct addrinfo *list) {
    assert(list == addresses);
    ++freed;
}

static int bound(int family, int listening, struct sockaddr_storage *address, socklen_t *size) {
    *address = (struct sockaddr_storage){0};
    if (family == AF_INET) {
        struct sockaddr_in *v4 = (struct sockaddr_in *)address;
        *v4 = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        *size = sizeof(*v4);
    } else {
        struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)address;
        *v6 = (struct sockaddr_in6){.sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT};
        *size = sizeof(*v6);
    }
    int fd = socket(family, SOCK_STREAM | SOCK_NONBLOCK, 0);
    assert(fd >= 0);
    if (bind(fd, (struct sockaddr *)address, *size)) {
        assert(family == AF_INET6 && errno == EADDRNOTAVAIL); /* No IPv6 on this machine. */
        close(fd);
        return -1;
    }
    assert(!getsockname(fd, (struct sockaddr *)address, size) && (!listening || !listen(fd, 4)));
    return fd;
}

static void reset(const char *reply, size_t length) {
    if (server.peer >= 0) close(server.peer);
    int listener = server.listener;
    memset(&server, 0, sizeof(server));
    server.listener = listener;
    server.peer = -1;
    server.reply = reply;
    server.length = length;
    server.step = SIZE_MAX;
    memset(&transport, 0, sizeof(transport));
    transport.fd = -1;
    resolved = freed = 0;
    resolve_time = 0;
}

static const char **parts;
static int64_t code;
static const char *message;

static int exchange_with(const char *method, const char *body, int64_t timeout) {
    static const char *const headers[] = {"X-Test: 1"};
    code = 0;
    message = NULL;
    int64_t n = fr_http_exchange(method, "http://service.test:8000/data", headers, 1, body, timeout, &parts, &code, &message);
    assert(n == 3 ? !code : n == -1 && code && message && *message);
    assert(freed == resolved - (resolve_error != 0));
    assert(transport.opened == transport.closed);
    return n == 3;
}

static int exchange(const char *reply, int64_t timeout) {
    size_t step = server.step;
    int64_t delay = server.delay;
    int hold = server.hold;
    reset(reply, strlen(reply));
    if (step) server.step = step;
    server.delay = delay;
    server.hold = hold;
    return exchange_with("POST", "abc", timeout);
}

/* reply is an answer with status 404 and the body "gone". */
static void test_sends(const char *reply, const char *request, size_t length) {
    send_faults = 1;
    assert(exchange(reply, 1000) && !strcmp(parts[0], "404") && !strcmp(parts[2], "gone"));
    assert(transport.short_writes > 1 && transport.interrupted > 1 && transport.blocked > 1);
    assert(transport.sent == length && transport.opened == 1 && transport.closed == 1);
    assert(server.received == length && !memcmp(server.request, request, length));

    /* A failed send ends the request, not the wait for an early answer. */
    for (int faults = 0; faults < 2; ++faults)
        for (send_limit = 0; send_limit < length; ++send_limit)
            for (int answered = 0; answered < 2; ++answered) {
                send_faults = faults;
                server.step = 1; /* Polls between the bytes leave time for a wrong retry. */
                assert(exchange(answered ? reply : "", 1000) == answered);
                if (answered) assert(!strcmp(parts[0], "404") && !strcmp(parts[2], "gone"));
                else assert(code == FR_HTTP_PROTOCOL);
                assert(transport.failed && transport.sent == send_limit);
                assert(transport.opened == 1 && transport.closed == 1);
                assert(server.received == send_limit && !memcmp(server.request, request, send_limit));
            }
    send_limit = SIZE_MAX;
    send_faults = 0;
    server.step = SIZE_MAX;
}

static void test_exchange(void) {
    struct sockaddr_storage good, dead, good6;
    socklen_t good_size, dead_size, good6_size;
    int listener = bound(AF_INET, 1, &good, &good_size), closed = bound(AF_INET, 0, &dead, &dead_size);
    int listener6 = bound(AF_INET6, 1, &good6, &good6_size);
    struct addrinfo second = {.ai_family = AF_INET, .ai_addr = (struct sockaddr *)&good, .ai_addrlen = good_size};
    struct addrinfo first = {.ai_family = AF_INET, .ai_addr = (struct sockaddr *)&dead, .ai_addrlen = dead_size,
                             .ai_next = &second};
    fr_http_test_clock = test_clock;
    addresses = &second;
    server.listener = listener;
    server.peer = -1;

    static const char reply[] = "HTTP/1.1 404 Not Found\r\nContent-Length: 4\r\nX: y\r\n\r\ngone";
    static const char request[] = "POST /data HTTP/1.1\r\nHost: service.test:8000\r\nX-Test: 1\r\n"
                                  "Content-Length: 3\r\nConnection: close\r\n\r\nabc";
    interrupts = 1;
    assert(exchange(reply, 1000) && !interrupts);
    assert(!strcmp(parts[0], "404") && !strcmp(parts[1], "Content-Length: 4\r\nX: y\r\n") && !strcmp(parts[2], "gone"));
    assert(server.received == sizeof(request) - 1 && !memcmp(server.request, request, server.received));

    test_sends(reply, request, sizeof(request) - 1);

    /* A complete response ends the exchange although the server stays connected. */
    server.hold = 1;
    server.step = 1;
    assert(exchange(CHUNKED "5\r\nhello\r\n0\r\n\r\n", 1000) && !strcmp(parts[2], "hello"));
    server.hold = 0;
    assert(!exchange(OK "Content-Length: 9\r\n\r\nshort", 1000) && code == FR_HTTP_PROTOCOL);
    assert(!exchange("", 1000) && code == FR_HTTP_PROTOCOL);

    /* The next address is used when one refuses or never answers. */
    addresses = &first;
    assert(exchange(reply, 1000) && !strcmp(parts[0], "404") && transport.opened == 2);
    now = 0;
    silent_connects = 1;
    assert(exchange(reply, 1000) && now == 500 && !silent_connects);
    if (listener6 >= 0) {
        struct addrinfo v6 = {.ai_family = AF_INET6, .ai_addr = (struct sockaddr *)&good6, .ai_addrlen = good6_size};
        first.ai_next = &v6;
        server.listener = listener6;
        assert(exchange(reply, 1000) && !strcmp(parts[2], "gone"));
        server.listener = listener;
        close(listener6);
    }
    first.ai_next = NULL;
    assert(!exchange(reply, 1000) && code == FR_HTTP_CONNECTION && strstr(message, "cannot connect: "));
    assert(transport.opened == 1 && transport.closed == 1 && !transport.sent && !server.received);
    addresses = &second;

    /* One deadline covers everything, however steadily bytes arrive. */
    now = 0;
    server.delay = 100;
    server.step = 1;
    assert(!exchange(reply, 1000) && code == FR_HTTP_TIMEOUT && now == 1000 && server.sent && server.sent < 11);
    now = 0;
    server.delay = 0;
    server.hold = 1;
    server.step = SIZE_MAX;
    assert(!exchange(OK "Content-Length: 9\r\n\r\nstall", 1000) && code == FR_HTTP_TIMEOUT && now == 1000);
    now = 0;
    server.hold = 1;
    assert(!exchange("", 1000) && code == FR_HTTP_TIMEOUT && now == 1000);
    now = 0;
    silent_connects = 1;
    assert(!exchange(reply, 1000) && code == FR_HTTP_TIMEOUT && now == 1000 && !silent_connects);
    now = 0;
    reset(reply, strlen(reply));
    resolve_time = 1000; /* The resolver cannot be interrupted, but its time counts. */
    assert(!exchange_with("GET", "", 1000) && code == FR_HTTP_TIMEOUT && !server.received);
    resolve_time = 0;
    server.hold = 0;
    assert(exchange(reply, INT64_MAX));
    assert(!exchange(reply, 0) && code == FR_HTTP_INVALID && !resolved && !transport.opened);
    assert(!exchange(reply, -1) && code == FR_HTTP_INVALID && !resolved);
    resolve_error = EAI_NONAME;
    assert(!exchange(reply, 1000) && code == FR_HTTP_RESOLVE);
    resolve_error = 0;

    /* 8 MiB on the wire, status line and headers included. */
    char *huge = malloc(LIMIT + 1), *body = malloc(LIMIT + 1);
    assert(huge && body);
    memset(huge, 'x', LIMIT + 1);
    memcpy(huge, OK "\r\n", strlen(OK "\r\n"));
    for (size_t over = 0; over < 2; ++over) {
        reset(huge, LIMIT + over);
        assert(exchange_with("GET", "", 1000) == !over);
        if (over) assert(code == FR_HTTP_TOO_LARGE);
        else assert(strlen(parts[2]) == LIMIT - strlen(OK "\r\n"));
        fr_arena_tls_reset();
    }
    /* A server may answer without reading the body. */
    memset(body, 'b', LIMIT);
    body[LIMIT] = '\0';
    reset(reply, strlen(reply));
    server.refuse_body = 1;
    assert(exchange_with("POST", body, 1000) && !strcmp(parts[0], "404"));
    free(huge);
    free(body);

    static const char nul[] = OK "Content-Length: 3\r\n\r\na\0b";
    reset(nul, sizeof(nul) - 1);
    assert(!exchange_with("GET", "", 1000) && code == FR_HTTP_PROTOCOL && strstr(message, "NUL"));
    reset(OK "Content-Length: 9\r\n\r\n", strlen(OK "Content-Length: 9\r\n\r\n"));
    server.hold = 1;
    assert(exchange_with("HEAD", "", 1000) && !*parts[2]);

    for (int i = 1; i <= 4; ++i) {
        fail_allocation = i;
        assert(!exchange(reply, 1000) && code == FR_HTTP_NO_MEMORY && !strcmp(message, "out of memory"));
        assert(!fail_allocation);
    }

    if (!fr_http_has_tls()) {
        resolved = 0;
        assert(fr_http_exchange("GET", "https://service.test:8000/", NULL, 0, "", 1000, &parts, &code, &message) == -1);
        assert(code == FR_HTTP_TLS_FAILED && !strcmp(message, "TLS is not available in this build") && !resolved);
    }

    /* The older calls run on the same engine. */
    server.hold = 0;
    server.step = SIZE_MAX;
    reset(reply, strlen(reply));
    char *text = fr_http_post("http://service.test:8000/data", "abc");
    assert(text && !strcmp(text, "gone") && transport.opened == 1 && transport.closed == 1);
    free(text);
    reset("", 0);
    send_limit = 4;
    assert(!fr_http_post("http://service.test:8000/data", "abc"));
    assert(transport.failed && transport.sent == 4 && transport.opened == 1 && transport.closed == 1);
    send_limit = SIZE_MAX;
    reset(CHUNKED "2\r\nok\r\n0\r\n\r\n", strlen(CHUNKED "2\r\nok\r\n0\r\n\r\n"));
    text = fr_http_get("http://service.test:8000/data");
    assert(text && !strcmp(text, "ok") && !memcmp(server.request, "GET /data ", 10));
    free(text);
    reset(OK "Content-Length: 9\r\n\r\nshort", strlen(OK "Content-Length: 9\r\n\r\nshort"));
    assert(!fr_http_get("http://service.test:8000/data"));
    reset("", 0);
    assert(!fr_http_get("127.0.0.1:65536") && !transport.opened);

    if (server.peer >= 0) close(server.peer);
    close(listener);
    close(closed);
    fr_arena_tls_reset();
}
#endif

int main(void) {
    test_requests();
    test_responses();
#ifdef FORGE_TEST_HTTP_TRANSPORT
    test_exchange();
#endif
    return 0;
}
