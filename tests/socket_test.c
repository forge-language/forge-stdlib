/* Descriptor kinds, port ranges, adoption and concurrent socket lifecycle. */
#define _GNU_SOURCE
#include "forge/http.h"
#include "forge/platform.h"
#include "forge/tcp.h"
#include "forge/udp.h"
#include <arpa/inet.h>
#include <assert.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

static int fail_realloc;
void *__real_realloc(void *p, size_t size);
void *__wrap_realloc(void *p, size_t size) {
    return fail_realloc ? NULL : __real_realloc(p, size);
}

static atomic_int closes;
static int reopen;
static int64_t reopened;
void __real_fr_sock_close(int fd);
void __wrap_fr_sock_close(int fd) {
    closes++;
    __real_fr_sock_close(fd);
    if (!reopen) return;
    /* The number is free again before the closing call has returned. */
    reopen = 0;
    reopened = fr_udp_bind(0);
    assert(reopened == fd);
}

static int is_open(int64_t fd) { return fcntl((int)fd, F_GETFD) >= 0; }

static int port_of(int64_t fd) {
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    assert(getsockname((int)fd, (struct sockaddr *)&addr, &len) == 0);
    return ntohs(addr.sin_port);
}

static void failed_registration(void) {
    int next = dup(0);
    assert(next >= 0 && close(next) == 0);
    fail_realloc = 1;
    assert(fr_tcp_listen(0) == -1 && fr_udp_bind(0) == -1);
    fail_realloc = 0;
    assert(!is_open(next));
}

enum { UDP = 4 };

/* A connected client whose request the server has accepted. */
static int64_t request(int64_t server, int64_t *client) {
    static const char wire[] = "GET /kept HTTP/1.1\r\n\r\n";
    *client = fr_tcp_connect("127.0.0.1", port_of(server));
    assert(*client >= 0 && fr_tcp_send(*client, wire) == sizeof(wire) - 1);
    int64_t req = fr_http_accept(server);
    assert(req >= 0 && !strcmp(fr_http_req_path(req), "/kept"));
    return req;
}

static void answer(int64_t req, int64_t client) {
    fr_http_respond(req, 200, "reply");
    fr_http_close(req);
    char *text = fr_tcp_recv(client);
    assert(text && strstr(text, "\r\n\r\nreply"));
    free(text);
    fr_tcp_close(client);
}

/* A second close must not reach whatever now holds the number. */
static void close_twice(int64_t fd, void (*close_fn)(int64_t)) {
    close_fn(fd);
    assert(!is_open(fd));
    assert(dup2(0, (int)fd) == fd);
    close_fn(fd);
    assert(is_open(fd));
    close((int)fd);
}

/* A socket opened on the number while the close is returning stays registered. */
static void close_reopen(int64_t fd, void (*close_fn)(int64_t)) {
    reopen = 1;
    close_fn(fd);
    assert(!reopen);
    assert(fr_udp_send(reopened, "127.0.0.1", port_of(reopened), "new") == 3);
    fr_udp_close(reopened);
    assert(!is_open(fd));
}

static void closing(void) {
    for (int again = 0; again < 2; again++) {
        void (*check)(int64_t, void (*)(int64_t)) = again ? close_reopen : close_twice;
        check(fr_tcp_listen(0), fr_tcp_close);
        check(fr_udp_bind(0), fr_udp_close);
        check(fr_http_listen(0), fr_http_server_close);
        int64_t server = fr_http_listen(0), client;
        int64_t req = request(server, &client);
        check(req, fr_http_close);
        check(client, fr_tcp_close);
        fr_http_server_close(server);
    }
}

static void adoption(void) {
    int pair[2], pipes[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && pipe(pipes) == 0);
    int raw = socket(AF_INET, SOCK_STREAM, 0), datagram = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET};
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(raw >= 0 && datagram >= 0);
    assert(bind(raw, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(raw, 4) == 0);

    assert(fr_tcp_adopt(-1, FR_TCP_STREAM) == -1);
    assert(fr_tcp_adopt(INT64_MAX, FR_TCP_STREAM) == -1);
    assert(fr_tcp_adopt(((int64_t)1 << 32) + pair[0], FR_TCP_STREAM) == -1);
    assert(fr_tcp_adopt(pair[0], 0) == -1);
    assert(fr_tcp_adopt(pair[0], FR_TCP_STREAM | FR_TCP_LISTENER) == -1);
    assert(fr_tcp_adopt(pair[0], UDP) == -1);
    assert(fr_tcp_adopt(pair[0], FR_TCP_LISTENER) == -1);
    assert(fr_tcp_adopt(raw, FR_TCP_STREAM) == -1);
    assert(fr_tcp_adopt(datagram, FR_TCP_STREAM) == -1);
    assert(fr_tcp_adopt(pipes[0], FR_TCP_STREAM) == -1);

    assert(fr_tcp_adopt(pair[0], FR_TCP_STREAM) == pair[0]);
    assert(fr_tcp_adopt(pair[0], FR_TCP_STREAM) == pair[0]);
    assert(fr_tcp_send(pair[0], "adopted") == 7);
    char text[8] = "";
    assert(recv(pair[1], text, 7, MSG_WAITALL) == 7 && !strcmp(text, "adopted"));
    close_twice(pair[0], fr_tcp_close);

    /* HTTP takes an adopted listener over from tcp_*. */
    assert(fr_tcp_adopt(raw, FR_TCP_LISTENER) == raw);
    int64_t client, req = request(raw, &client);
    assert(fr_tcp_adopt(raw, FR_TCP_LISTENER) == -1);
    assert(fr_tcp_adopt(req, FR_TCP_STREAM) == -1);
    answer(req, client);
    close_twice(raw, fr_http_server_close);

    close(pair[1]);
    close(datagram);
    close(pipes[0]);
    close(pipes[1]);
}

static void high_descriptors(void) {
    struct rlimit limit;
    assert(getrlimit(RLIMIT_NOFILE, &limit) == 0);
    if (limit.rlim_cur < 512) {
        limit.rlim_cur = 512;
        assert(setrlimit(RLIMIT_NOFILE, &limit) == 0);
    }
    int64_t from[2] = {fr_udp_bind(0), fr_udp_bind(0)}, to[2];
    int low[300], count = 0;
    while ((low[count] = dup(0)) < 300) count++;
    close(low[count]);
    for (int i = 0; i < 2; i++) {
        to[i] = fr_udp_bind(0);
        assert(to[i] == 300 + i);
    }
    for (int i = 0; i < 2; i++) assert(fr_udp_send(from[i], "127.0.0.1", port_of(to[i]), "x") == 1);
    for (int i = 0; i < 2; i++) assert(fr_udp_recv_text(to[i]));
    for (int i = 0; i < 2; i++) {
        char expected[64];
        snprintf(expected, sizeof(expected), "127.0.0.1:%d", port_of(from[i]));
        char *copy = fr_udp_peer_text(to[i]);
        assert(!strcmp(fr_udp_peer(to[i]), expected) && copy && !strcmp(copy, expected));
    }
    fr_udp_close(to[0]);
    assert(fr_udp_bind(0) == to[0] && !*fr_udp_peer(to[0]) && *fr_udp_peer(to[1]));
    for (int i = 0; i < 2; i++) {
        fr_udp_close(to[i]);
        fr_udp_close(from[i]);
    }
    while (count) close(low[--count]);
}

enum { THREADS = 8, ROUNDS = 50 };
static pthread_barrier_t barrier;
static int64_t shared, shared_request;

static void *lifecycle(void *arg) {
    (void)arg;
    pthread_barrier_wait(&barrier);
    for (int i = 0; i < ROUNDS; i++) {
        int64_t listener = fr_tcp_listen(0), udp = fr_udp_bind(0), server = fr_http_listen(0), client;
        assert(listener >= 0 && udp >= 0 && server >= 0);
        int64_t near = fr_tcp_connect("127.0.0.1", port_of(listener)), far = fr_tcp_accept(listener);
        assert(near >= 0 && far >= 0 && fr_tcp_send(near, "tcp") == 3);
        char *text = fr_tcp_recv_some(far, 3);
        assert(text && !strcmp(text, "tcp"));
        assert(fr_udp_send(udp, "127.0.0.1", port_of(udp), "udp") == 3);
        text = fr_udp_recv_text(udp);
        assert(text && !strcmp(text, "udp"));
        int64_t req = request(server, &client);
        answer(req, client);
        fr_http_server_close(server);
        fr_udp_close(udp);
        fr_tcp_close(far);
        fr_tcp_close(near);
        fr_tcp_close(listener);
    }
    return NULL;
}

static void *close_shared(void *arg) {
    (void)arg;
    pthread_barrier_wait(&barrier);
    fr_tcp_close(shared);
    fr_http_close(shared_request);
    return NULL;
}

static void together(void *(*fn)(void *)) {
    pthread_t threads[THREADS];
    assert(pthread_barrier_init(&barrier, NULL, THREADS) == 0);
    for (int i = 0; i < THREADS; i++) assert(pthread_create(&threads[i], NULL, fn, NULL) == 0);
    for (int i = 0; i < THREADS; i++) assert(pthread_join(threads[i], NULL) == 0);
    pthread_barrier_destroy(&barrier);
}

static void concurrent(void) {
    shared = fr_tcp_listen(0);
    assert(shared >= 0);
    together(lifecycle);
    assert(is_open(shared));

    int64_t server = fr_http_listen(0), client;
    shared_request = request(server, &client);
    int before = closes;
    together(close_shared);
    assert(closes == before + 2 && !is_open(shared) && !is_open(shared_request));
    fr_tcp_close(client);
    fr_http_server_close(server);
}

int main(void) {
    failed_registration(); /* First: the registry has not grown yet. */
    closing();
    adoption();
    high_descriptors();
    concurrent();
    return 0;
}
