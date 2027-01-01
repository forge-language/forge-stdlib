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

#include <pthread.h>
#include <unistd.h>
static _Thread_local int notify_fd = -1;
static _Atomic size_t received;
static _Thread_local size_t recv_limit;
static _Thread_local int blocked_fd = -1;
int __real_pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex);
int __wrap_pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex) {
    if (blocked_fd >= 0) {
        assert(write(blocked_fd, "w", 1) == 1);
        blocked_fd = -1;
    }
    return __real_pthread_cond_wait(cond, mutex);
}
ssize_t __real_fr_sock_recv(int fd, void *buf, size_t len);
ssize_t __wrap_fr_sock_recv(int fd, void *buf, size_t len) {
    if (recv_limit && len > recv_limit) len = recv_limit;
    ssize_t n = __real_fr_sock_recv(fd, buf, len);
    if (notify_fd >= 0 && n > 0) {
        received += (size_t)n;
        assert(write(notify_fd, "r", 1) == 1);
    }
    return n;
}

enum arena_failure { NO_FAILURE, FAIL_CREATE, FAIL_ALLOC };
static enum arena_failure failure;
static fr_arena_t *active_arena;
static fr_arena_t *held[8];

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
    int64_t next = -1;
    if (!method) {
        assert(fr_sock_set_recv_timeout(peer, 2000) == 0);
#ifdef FORGE_OS_WINDOWS
        assert(shutdown(peer, SD_SEND) == 0);
#else
        assert(shutdown(peer, SHUT_WR) == 0);
#endif
        next = fr_tcp_connect("127.0.0.1", port);
        assert(next >= 0 && fr_tcp_send(next, "GET /next HTTP/1.1\r\n\r\n") == 22);
    }

    int64_t request = fr_http_accept(server);
    if (method) {
        assert(request >= 0);
        assert(strcmp(fr_http_req_method(request), method) == 0);
        assert(strcmp(fr_http_req_path(request), path) == 0);
        assert(strcmp(fr_http_req_body(request), body) == 0);
        fr_http_close(request);
    } else {
        assert(request >= 0 && !strcmp(fr_http_req_path(request), "/next"));
        char byte;
        assert(fr_sock_recv(peer, &byte, 1) == 0);
        fr_http_close(request);
        fr_tcp_close(next);
    }
    fr_tcp_close(peer);
}

#ifdef FORGE_TEST_HTTP_FRAGMENTS
#include "forge/thread.h"
#include <poll.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdatomic.h>

extern int64_t (*fr_http_test_clock)(void);
static _Atomic int64_t now;
static int signals[2];
static int64_t clock_ms(void) { return now; }
static void *wait_accept(void *arg) {
    notify_fd = signals[1];
    assert(fr_http_accept(*(int *)arg) == -1);
    return NULL;
}
static int start(int port, const char *data) {
    int fd = fr_tcp_connect("127.0.0.1", port);
    assert(fd >= 0 && fr_sock_set_recv_timeout(fd, 3000) == 0);
    if (*data) assert(fr_tcp_send(fd, data) == (int64_t)strlen(data));
    return fd;
}
static void closed(int fd) {
    char c;
    assert(recv(fd, &c, 1, 0) == 0);
    fr_tcp_close(fd);
}
#define LARGE (8 * 1024 * 1024)
static void *reader(void *arg) {
    int fd = *(int *)arg;
    char header[256] = {0}, buf[32768];
    size_t n = 0;
    while (!strstr(header, "\r\n\r\n")) {
        assert(n < sizeof(header)-1 && recv(fd, header+n, 1, 0) == 1);
        n++;
    }
    assert(strstr(header, "Content-Length: 8388608\r\n"));
    n = 0;
    for (;;) {
        ssize_t got = recv(fd, buf, sizeof(buf), 0);
        assert(got >= 0);
        if (!got) break;
        for (ssize_t i = 0; i < got; i++) assert(buf[i] == 'x');
        n += got;
    }
    assert(n == LARGE);
    fr_tcp_close(fd);
    return NULL;
}
static void send_bytes(int fd, size_t len) {
    char buf[32768];
    memset(buf, 'b', sizeof(buf));
    while (len) {
        ssize_t sent = fr_sock_send(fd, buf, len < sizeof(buf) ? len : sizeof(buf));
        assert(sent > 0);
        len -= sent;
    }
}
static void *send_body(void *arg) {
    send_bytes(*(int *)arg, LARGE);
    return NULL;
}

struct accepting { int server, request; };
static void *accept_one(void *arg) {
    struct accepting *a = arg;
    notify_fd = signals[1];
    a->request = fr_http_accept(a->server);
    return NULL;
}
/* Returns once the accepting thread has read `total` bytes. */
static void consumed(size_t total) {
    char c;
    while (received < total) assert(read(signals[0], &c, 1) == 1);
}

/* With 8 MiB of budget left, the incomplete request that is receiving is also
 * the largest, so it is the one evicted; the smaller one still completes. */
static void receiver_eviction(int server, int port) {
    const char *large_head = "POST /large HTTP/1.1\r\nContent-Length: 8388608\r\n\r\n";
    const char *small_head = "POST /small HTTP/1.1\r\nContent-Length: 2097153\r\n\r\n";
    const size_t large_part = 6 * 1024 * 1024, small_part = LARGE - large_part;
    assert(!pipe(signals));
    received = 0;
    struct accepting a = {server, -1};
    fr_thread_t *worker;
    assert(!fr_thread_start(&worker, accept_one, &a));
    int large = start(port, large_head);
    send_bytes(large, large_part);
    size_t total = strlen(large_head) + large_part;
    consumed(total);
    int small = start(port, small_head);
    send_bytes(small, small_part);
    total += strlen(small_head) + small_part;
    consumed(total);
    send_bytes(large, 1);
    closed(large);
    send_bytes(small, 1);
    assert(!fr_thread_join(worker));
    assert(a.request >= 0 && !strcmp(fr_http_req_path(a.request), "/small"));
    assert(strlen(fr_http_req_body(a.request)) == small_part + 1);
    fr_http_close(a.request);
    closed(small);
    close(signals[0]); close(signals[1]);
}

static void full_budget(int server, int port) {
    int requests[8], peers[8];
    for (int i = 0; i < 8; i++) {
        peers[i] = start(port, "POST / HTTP/1.1\r\nContent-Length: 8388608\r\n\r\n");
        fr_thread_t *sender;
        assert(fr_thread_start(&sender, send_body, &peers[i]) == 0);
        requests[i] = fr_http_accept(server);
        assert(requests[i] >= 0 && fr_thread_join(sender) == 0);
        held[i] = active_arena;
        active_arena = NULL;
    }
    check_request(server, port, "POST / HTTP/1.1\r\nContent-Length: 1\r\n\r\nx", NULL, NULL, NULL);
    for (int i = 7; i >= 0; i--) {
        const char *body = fr_http_req_body(requests[i]);
        assert(strlen(body) == LARGE && body[0] == 'b' && body[LARGE-1] == 'b');
        active_arena = held[i];
        fr_http_close(requests[i]);
        assert(!active_arena);
        closed(peers[i]);
        if (i == 7) receiver_eviction(server, port);
    }
}

#include <sys/wait.h>
#include <dirent.h>

static void exit_drain(int server, int port, int explicit_close) {
    int peer = start(port, "GET / HTTP/1.1\r\n\r\n");
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        fr_tcp_close(peer);
        int request = fr_http_accept(server);
        assert(request >= 0);
        int limit = 16384;
        assert(!setsockopt(request, SOL_SOCKET, SO_SNDBUF, &limit, sizeof(limit)));
        char *data = malloc(LARGE+1);
        assert(data);
        memset(data, 'x', LARGE);
        data[LARGE] = 0;
        fr_http_respond(request, 200, data);
        fr_http_close(request);
        if (explicit_close) fr_http_server_close(server);
        free(data);
        exit(0);
    }
    reader(&peer);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}

static fr_thread_t *closer;
static void *close_server(void *arg) {
    fr_http_server_close(*(int *)arg);
    return NULL;
}
static void join_closer(void) { assert(!fr_thread_join(closer)); }

/* Exit must not tear down a table that an explicit close is still draining.
 * Run before the parent's first accept, so join_closer is registered ahead of
 * the library's exit handler and therefore runs after it. */
static void exit_during_close(int server, int port) {
    int partial = start(port, "G");
    int peer = start(port, "GET / HTTP/1.1\r\n\r\n");
    int blocked[2];
    assert(!pipe(blocked));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        fr_tcp_close(peer);
        close(blocked[0]);
        assert(!atexit(join_closer));
        int request = fr_http_accept(server);
        assert(request >= 0);
        int limit = 16384;
        assert(!setsockopt(request, SOL_SOCKET, SO_SNDBUF, &limit, sizeof(limit)));
        char *data = malloc(LARGE+1);
        assert(data);
        memset(data, 'x', LARGE);
        data[LARGE] = 0;
        fr_http_respond(request, 200, data);
        fr_http_close(request);
        free(data);
        assert(!fr_thread_start(&closer, close_server, &server));
        closed(partial); /* The closer owns teardown and is draining. */
        blocked_fd = blocked[1];
        exit(0);
    }
    fr_tcp_close(partial);
    close(blocked[1]);
    char byte;
    assert(read(blocked[0], &byte, 1) == 1); /* Exit is waiting: let the drain finish. */
    close(blocked[0]);
    reader(&peer);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}

static int fd_count(void) {
    DIR *dir = opendir("/proc/self/fd");
    assert(dir);
    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) if (entry->d_name[0] != '.') count++;
    assert(!closedir(dir));
    return count - 1; /* Exclude the directory itself. */
}

static long rss(void) {
    FILE *f = fopen("/proc/self/statm", "r");
    long pages;
    assert(f && fscanf(f, "%*s %ld", &pages) == 1);
    assert(!fclose(f));
    return pages * sysconf(_SC_PAGESIZE) / 1024;
}

static void *answer(void *arg) {
    int request = fr_http_accept(*(int *)arg);
    assert(request >= 0 && !strcmp(fr_http_req_method(request), "GET"));
    assert(!strcmp(fr_http_req_body(request), ""));
    fr_http_respond(request, 200, fr_http_req_path(request));
    fr_http_close(request);
    return NULL;
}

static void expect_answer(int peer, const char *path) {
    char wire[256] = {0};
    size_t used = 0;
    for (;;) {
        assert(used < sizeof(wire) - 1);
        ssize_t n = recv(peer, wire + used, sizeof(wire) - 1 - used, 0);
        assert(n >= 0);
        if (!n) break;
        used += n;
    }
    char *body = strstr(wire, "\r\n\r\n");
    assert(!strncmp(wire, "HTTP/1.1 200 ", 13) && body && !strcmp(body + 4, path));
    fr_tcp_close(peer);
}

static void exercise(int server, int port) {
    fr_http_test_clock = clock_ms;
    const char *get = "GET /ok HTTP/1.1\r\n\r\n";
    int a = start(port, "G"), b = start(port, "POST /b HTTP/1.1\r\nContent-Length: 3\r\n\r\na");
    int c = start(port, get), d = start(port, "GET /other HTTP/1.1\r\n\r\n");
    fr_thread_t *worker;
    assert(fr_thread_start(&worker, answer, &server) == 0);
    answer(&server);
    assert(fr_thread_join(worker) == 0);
    expect_answer(c, "/ok");
    expect_answer(d, "/other");
    assert(fr_tcp_send(b, "bc") == 2);
    int r = fr_http_accept(server);
    assert(r >= 0 && !strcmp(fr_http_req_body(r), "abc"));
    fr_http_close(r); closed(b);
    now += 5001;
    check_request(server, port, get, "GET", "/ok", "");
    closed(a);
    int idle[256];
    assert(listen(server, 512) == 0);
    for (int i = 0; i < 256; i++) idle[i] = start(port, "");
    c = start(port, get);
    answer(&server);
    expect_answer(c, "/ok");
    closed(idle[0]);
    for (int i = 1; i < 256; i++) fr_tcp_close(idle[i]);
    char *data = malloc(LARGE+1);
    assert(data);
    memset(data, 'x', LARGE); data[LARGE] = 0;
    int slow[256];
    long baseline = rss(), peak = baseline;
    for (int i = 0; i < 256; i++) {
        slow[i] = start(port, get);
        r = fr_http_accept(server);
        assert(r >= 0);
        fr_http_respond(r, 200, data);
        fr_http_close(r);
        long current = rss();
        if (current > peak) peak = current;
    }
    fprintf(stderr, "unread RSS KiB: %ld to %ld\n", baseline, peak);
#ifndef FORGE_HTTP_INSTRUMENTED
    assert(peak - baseline <= 96 * 1024);
#endif
    c = start(port, get);
    answer(&server);
    expect_answer(c, "/ok");
    now += 30001;
    for (int i = 0; i < 256; i++) fr_tcp_close(slow[i]);
    a = start(port, get);
    r = fr_http_accept(server);
    assert(r >= 0);
    fr_http_respond(r, 200, data);
    fr_http_close(r);
    free(data);
    fr_thread_t *read_thread, *accept_thread;
    assert(fr_thread_start(&read_thread, reader, &a) == 0);
    assert(pipe(signals) == 0);
    b = start(port, "G");
    assert(fr_thread_start(&accept_thread, wait_accept, &server) == 0);
    struct pollfd event = {signals[0], POLLIN, 0};
    assert(poll(&event, 1, 3000) == 1);
    fr_http_server_close(server);
    assert(fr_thread_join(accept_thread) == 0 && fr_thread_join(read_thread) == 0);
    closed(b);
    close(signals[0]); close(signals[1]);
}
#endif

static fr_socket_t listener(int *port) {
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
    *port = ntohs(addr.sin_port);
    assert(fr_tcp_adopt((int64_t)server, FR_TCP_LISTENER) == (int64_t)server);
    return server;
}

int main(void) {
    fr_net_init();
    int port;
#ifdef FORGE_TEST_HTTP_FRAGMENTS
    int overlap = listener(&port);
    exit_during_close(overlap, port);
    fr_http_server_close(overlap);
    int descriptors = fd_count();
    long before = rss();
    for (int i = 0; i < 256; i++) {
        int s = listener(&port);
        int peer = start(port, "G");
        check_request(s, port, "GET / HTTP/1.1\r\n\r\n", "GET", "/", "");
        fr_http_server_close(s);
        closed(peer);
        assert(fd_count() == descriptors);
    }
    long after = rss();
    fprintf(stderr, "256 cycles: fds %d to %d, RSS KiB %ld to %ld\n", descriptors, fd_count(), before, after);
#ifndef FORGE_HTTP_INSTRUMENTED
    assert(after - before < 4096);
#endif
#endif
    fr_socket_t server = listener(&port);
#ifdef FORGE_TEST_HTTP_FRAGMENTS
    exit_drain(server, port, 1);
    exit_drain(server, port, 0);
#endif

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
    recv_limit = 0;
    exercise(server, port);
    server = listener(&port);
    full_budget(server, port);
    fr_http_server_close(server);
#else
    fr_http_server_close(server);
#endif
    return 0;
}
