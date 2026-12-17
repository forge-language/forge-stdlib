#include "forge/http.h"
#include "forge/platform.h"
#include "forge/tcp.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#ifndef FORGE_OS_WINDOWS
#include <arpa/inet.h>
#include <sys/socket.h>
#endif

#ifdef FORGE_TEST_HTTP_FRAGMENTS
#include "forge/arena.h"

static size_t recv_limit;
ssize_t __real_fr_sock_recv(int fd, void *buf, size_t len);
ssize_t __wrap_fr_sock_recv(int fd, void *buf, size_t len) {
    if (recv_limit && len > recv_limit) len = recv_limit;
    return __real_fr_sock_recv(fd, buf, len);
}

enum arena_failure { NO_FAILURE, FAIL_CREATE, FAIL_ALLOC };
static enum arena_failure failure;
static fr_arena_t *active_arena;

fr_arena_t *__real_fr_arena_create(size_t capacity);
fr_arena_t *__wrap_fr_arena_create(size_t capacity) {
    assert(!active_arena);
    if (failure == FAIL_CREATE) {
        failure = NO_FAILURE;
        return NULL;
    }
    active_arena = __real_fr_arena_create(capacity);
    return active_arena;
}

void *__real_fr_arena_alloc(fr_arena_t *arena, size_t size, size_t align);
void *__wrap_fr_arena_alloc(fr_arena_t *arena, size_t size, size_t align) {
    if (failure == FAIL_ALLOC) {
        assert(arena && arena == active_arena);
        failure = NO_FAILURE;
        return NULL;
    }
    return __real_fr_arena_alloc(arena, size, align);
}

void __real_fr_arena_destroy(fr_arena_t *arena);
void __wrap_fr_arena_destroy(fr_arena_t *arena) {
    assert(arena && arena == active_arena);
    active_arena = NULL;
    __real_fr_arena_destroy(arena);
}
#endif

static void check_request(fr_socket_t server, int port, const char *wire,
                          const char *method, const char *path, const char *body) {
    int64_t peer = fr_tcp_connect("127.0.0.1", port);
    assert(peer >= 0);
    while (*wire) {
        int64_t sent = fr_tcp_send(peer, wire);
        assert(sent > 0);
        wire += (size_t)sent;
    }
    fr_tcp_close(peer);

    int64_t request = fr_http_accept(server);
    if (method) {
        assert(request >= 0);
        assert(strcmp(fr_http_req_method(request), method) == 0);
        assert(strcmp(fr_http_req_path(request), path) == 0);
        assert(strcmp(fr_http_req_body(request), body) == 0);
        fr_http_close(request);
    } else {
        assert(request == -1);
    }
}

int main(void) {
    fr_net_init();
    fr_socket_t server = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    assert(server != FR_SOCK_INVALID);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(server, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(server, 4) == 0);
#ifdef FORGE_OS_WINDOWS
    int len = sizeof(addr);
#else
    socklen_t len = sizeof(addr);
#endif
    assert(getsockname(server, (struct sockaddr *)&addr, &len) == 0);
    int port = ntohs(addr.sin_port);

    check_request(server, port, "OPTIONS * HTTP/1.1\r\n\r\n", "OPTIONS", "*", "");
    check_request(server, port, "POST /note HTTP/1.0\r\ncOnTeNt-LeNgTh:\t3 \r\n\r\nabc",
                  "POST", "/note", "abc");
    check_request(server, port, "GET / HTTP/1.1\r\n\r\nunused", "GET", "/", "");
    check_request(server, port, "POST / HTTP/1.1\r\nContent-Length: 0\r\n\r\nunused", "POST", "/", "");
    check_request(server, port, "POST / HTTP/1.1\r\nContent-Length: 2\r\nContent-Length: 2\r\n\r\nab",
                  "POST", "/", "ab");
    check_request(server, port, "POST / HTTP/1.1\r\nContent-Length: 3\r\n\r\na", NULL, NULL, NULL);
    check_request(server, port, "POST / HTTP/1.1\r\nContent-Length: two\r\n\r\n", NULL, NULL, NULL);
    check_request(server, port, "POST / HTTP/1.1\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\n", NULL, NULL, NULL);
    check_request(server, port, "POST / HTTP/1.1\r\nContent-Length : 0\r\n\r\n", NULL, NULL, NULL);
    check_request(server, port, "POST / HTTP/1.1\r\nContent-Length: 8388609\r\n\r\n", NULL, NULL, NULL);
    check_request(server, port, "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n", NULL, NULL, NULL);
    char path[513], wire[600];
    memset(path, 'a', sizeof(path));
    path[0] = '/';
    path[511] = '\0';
    snprintf(wire, sizeof(wire), "GET %s HTTP/1.1\r\n\r\n", path);
    check_request(server, port, wire, "GET", path, "");
    path[511] = 'a';
    path[512] = '\0';
    snprintf(wire, sizeof(wire), "GET %s HTTP/1.1\r\n\r\n", path);
    check_request(server, port, wire, NULL, NULL, NULL);
    char payload[5001], post[5100];
    memset(payload, 'a', sizeof(payload) - 1);
    payload[sizeof(payload) - 1] = '\0';
    snprintf(post, sizeof(post), "POST / HTTP/1.1\r\nContent-Length: 5000\r\n\r\n%s", payload);
    check_request(server, port, post, "POST", "/", payload);
    check_request(server, port, "GET /ok HTTP/1.1\r\n\r\n", "GET", "/ok", "");
#ifdef FORGE_TEST_HTTP_FRAGMENTS
    const char *request = "POST /note HTTP/1.1\r\nContent-Length: 3\r\n\r\nabc";
    const enum arena_failure failures[] = {FAIL_CREATE, FAIL_ALLOC};
    for (size_t i = 0; i < sizeof(failures) / sizeof(*failures); i++) {
        failure = failures[i];
        check_request(server, port, request, NULL, NULL, NULL);
        assert(failure == NO_FAILURE && !active_arena);
        check_request(server, port, request, "POST", "/note", "abc");
        assert(!active_arena);
    }
    for (recv_limit = 1; recv_limit <= 8; ++recv_limit)
        check_request(server, port, "POST / HTTP/1.1\r\nContent-Length: 3\r\n\r\nabc", "POST", "/", "abc");
#endif
    fr_tcp_close((int64_t)server);
    return 0;
}
