/* The same client contract for every http_serve_* mode: head limits, deadlines
 * on a fake clock, slow clients and teardown. A served request proves that the
 * single accept loop has already accepted every earlier connection. */
#define _GNU_SOURCE
#include "forge/http.h"
#include "forge/platform.h"
#include "forge/tcp.h"
#include "forge/thread.h"
#include <arpa/inet.h>
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define LARGE (8 * 1024 * 1024)
enum mode { PREPARED, OK, FOREVER, MT, SENDFILE, HYBRID, URING, ROUTING, TLS, MODES };
static const char *names[] = {"prepared", "ok", "forever", "mt", "sendfile", "hybrid", "uring", "routing", "tls"};

extern int64_t (*fr_http_test_clock)(void);
static _Atomic int64_t *now; /* Shared with forked servers. */
static int64_t clock_ms(void) { return *now; }

/* Routing opens its own listener: hand it one whose port is known. */
static _Thread_local int next_listener = -1;
int64_t __real_fr_tcp_listen(int64_t port);
int64_t __wrap_fr_tcp_listen(int64_t port) {
    int fd = next_listener;
    next_listener = -1;
    return fd >= 0 ? fd : __real_fr_tcp_listen(port);
}

static char cert[64], key[64];

typedef struct {
    int fd;
    void *tls;
} peer_t;

#ifdef FORGE_HAS_TLS
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

static atomic_int contexts; /* Live SSL_CTX references. */
SSL_CTX *__real_SSL_CTX_new(const SSL_METHOD *method);
SSL_CTX *__wrap_SSL_CTX_new(const SSL_METHOD *method) {
    contexts++;
    return __real_SSL_CTX_new(method);
}
int __real_SSL_CTX_up_ref(SSL_CTX *ctx);
int __wrap_SSL_CTX_up_ref(SSL_CTX *ctx) {
    contexts++;
    return __real_SSL_CTX_up_ref(ctx);
}
void __real_SSL_CTX_free(SSL_CTX *ctx);
void __wrap_SSL_CTX_free(SSL_CTX *ctx) {
    if (ctx) contexts--;
    __real_SSL_CTX_free(ctx);
}
static SSL_CTX *client_ctx;

static void make_certificate(void) {
    EVP_PKEY_CTX *gen = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
    EVP_PKEY *pair = NULL;
    assert(gen && EVP_PKEY_keygen_init(gen) == 1);
    assert(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(gen, NID_X9_62_prime256v1) == 1);
    assert(EVP_PKEY_keygen(gen, &pair) == 1);
    X509 *x = X509_new();
    assert(x && ASN1_INTEGER_set(X509_get_serialNumber(x), 1));
    X509_gmtime_adj(X509_getm_notBefore(x), 0);
    X509_gmtime_adj(X509_getm_notAfter(x), 86400);
    X509_set_pubkey(x, pair);
    X509_NAME *name = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char *)"localhost", -1, -1, 0);
    X509_set_issuer_name(x, name);
    assert(X509_sign(x, pair, EVP_sha256()));
    FILE *f = fopen(cert, "w");
    assert(f && PEM_write_X509(f, x) && !fclose(f));
    f = fopen(key, "w");
    assert(f && PEM_write_PrivateKey(f, pair, NULL, NULL, 0, NULL, NULL) && !fclose(f));
    X509_free(x);
    EVP_PKEY_free(pair);
    EVP_PKEY_CTX_free(gen);
}
#endif

static int tcp_peer(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0), small = 4096;
    assert(fd >= 0);
    struct timeval limit = {20, 0};
    assert(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)));
    assert(!setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit)));
    /* Keeps an unread response from fitting into kernel buffers. */
    assert(!setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small)));
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr))) {
        assert(errno == EINTR);
        struct pollfd ready = {fd, POLLOUT, 0};
        int error, result;
        socklen_t size = sizeof(error);
        do result = poll(&ready, 1, 20000); while (result < 0 && errno == EINTR);
        assert(result == 1 && !getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) && !error);
    }
    return fd;
}

static void put(peer_t *p, const char *data, size_t len) {
#ifdef FORGE_HAS_TLS
    if (p->tls) {
        assert(SSL_write(p->tls, data, (int)len) == (int)len);
        return;
    }
#endif
    assert(send(p->fd, data, len, MSG_NOSIGNAL) == (ssize_t)len);
}

static peer_t open_peer(enum mode mode, int port, const char *data) {
    peer_t p = {tcp_peer(port), NULL};
#ifdef FORGE_HAS_TLS
    if (mode == TLS) {
        p.tls = SSL_new(client_ctx);
        assert(p.tls && SSL_set_fd(p.tls, p.fd) == 1 && SSL_connect(p.tls) == 1);
    }
#else
    (void)mode;
#endif
    put(&p, data, strlen(data));
    return p;
}

/* 0 at the end of the stream, however the server ended it; a timeout fails. */
static size_t get(peer_t *p, char *data, size_t len) {
    errno = 0;
    ssize_t n;
#ifdef FORGE_HAS_TLS
    if (p->tls) n = SSL_read(p->tls, data, (int)len);
    else
#endif
    n = recv(p->fd, data, len, 0);
    assert(n > 0 || !fr_sock_would_block(errno));
    return n > 0 ? (size_t)n : 0;
}

static void close_peer(peer_t *p) {
#ifdef FORGE_HAS_TLS
    if (p->tls) SSL_free(p->tls);
#endif
    close(p->fd);
}

static size_t drain(peer_t *p) {
    static char buf[65536];
    size_t total = 0, n;
    while ((n = get(p, buf, sizeof(buf)))) total += n;
    close_peer(p);
    return total;
}

static size_t response_size(enum mode mode) {
    char head[256];
    if (mode == ROUTING)
        return (size_t)snprintf(head, sizeof(head), "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                "Content-Length: 22\r\nConnection: close\r\n\r\n{\"msg\":\"Hello, World\"}");
    return (size_t)snprintf(head, sizeof(head),
                            "HTTP/1.1 200 OK\r\nContent-Length: %d\r\nConnection: close\r\n\r\n", LARGE) + LARGE;
}

static const char request[] = "GET / HTTP/1.1\r\n\r\n";

static void served(enum mode mode, int port, const char *wire) {
    peer_t p = open_peer(mode, port, wire);
    size_t got = drain(&p);
    if (got != response_size(mode)) fprintf(stderr, "%s: %zu bytes\n", names[mode], got);
    assert(got == response_size(mode));
}

/* A request head of exactly len bytes. */
static char *head_of(size_t len, const char *body) {
    char *wire = malloc(len + strlen(body) + 1);
    assert(wire);
    int n = sprintf(wire, "GET / HTTP/1.1\r\nX: ");
    memset(wire + n, 'a', len - (size_t)n - 4);
    sprintf(wire + len - 4, "\r\n\r\n%s", body);
    return wire;
}

static void heads(enum mode mode, int port) {
    const struct { size_t len; const char *body; int ok; } cases[] = {
        {64, "body in the same packet", 1}, {6000, "", 1}, {6000, "body", 1},
        {8191, "x", 1}, {8192, "", 1}, {8193, "", 0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char *wire = head_of(cases[i].len, cases[i].body);
        if (cases[i].ok) served(mode, port, wire);
        else {
            peer_t p = open_peer(mode, port, wire);
            assert(drain(&p) == 0);
        }
        free(wire);
    }
    peer_t split = open_peer(mode, port, "GET / HTTP/1.1\r\n\r");
    served(mode, port, request);
    put(&split, "\n", 1);
    assert(drain(&split) == response_size(mode));
}

static peer_t unread(enum mode mode, int port) {
    peer_t p = open_peer(mode, port, request);
    char byte;
    assert(get(&p, &byte, 1) == 1); /* The response is under way. */
    return p;
}

static void slow_clients(enum mode mode, int port) {
    enum { SILENT = 256, UNREAD = 16 };
    peer_t slow[UNREAD];
    int silent[SILENT];
    for (int i = 0; i < UNREAD; i++) slow[i] = unread(mode, port);
    for (int i = 0; i < SILENT; i++) silent[i] = tcp_peer(port);
    served(mode, port, request); /* The clock stands still: nothing expired. */
    for (int i = 0; i < SILENT; i++) close(silent[i]);
    assert(drain(&slow[0]) == response_size(mode) - 1); /* A slow reader still gets it all. */
    for (int i = 1; i < UNREAD; i++) close_peer(&slow[i]);
    for (int i = 0; i < 4; i++) { /* Peers that leave during the response. */
        peer_t p = unread(mode, port);
        close_peer(&p);
    }
    served(mode, port, request);
}

static void deadlines(enum mode mode, int port) {
    int silent = tcp_peer(port);
    peer_t drip = open_peer(mode, port, "G");
    served(mode, port, request);
    *now += 3000;
    put(&drip, "E", 1);
    served(mode, port, request);
    char byte;
    assert(recv(silent, &byte, 1, MSG_DONTWAIT) < 0 && fr_sock_would_block(errno));
    *now += 1999;
    served(mode, port, request);
    assert(recv(silent, &byte, 1, MSG_DONTWAIT) < 0 && fr_sock_would_block(errno));
    *now += 1; /* 5000 ms in total, whatever arrived meanwhile. */
    served(mode, port, request);
    assert(recv(silent, &byte, 1, 0) <= 0 && !fr_sock_would_block(errno));
    close(silent);
    assert(drain(&drip) == 0);
    if (mode == ROUTING) return; /* Its responses always fit the socket buffer. */
    peer_t slow = unread(mode, port);
    *now += 30000;
    peer_t fresh = unread(mode, port); /* Queues output, which wakes the writer. */
    assert(drain(&fresh) == response_size(mode) - 1);
    assert(drain(&slow) < response_size(mode) - 1);
}

typedef struct {
    enum mode mode;
    int server, port, threads;
    atomic_int stop;
} serving_t;

static void prepare(serving_t *s, char *body) {
    struct sockaddr_in addr;
    socklen_t size = sizeof(addr);
    s->server = (int)(s->mode == TLS ? fr_http_listen_tls(0, cert, key)
                      : s->mode == ROUTING ? __real_fr_tcp_listen(0) : fr_http_listen(0));
    assert(s->server >= 0 && !getsockname(s->server, (struct sockaddr *)&addr, &size));
    s->port = ntohs(addr.sin_port);
    if (s->mode == SENDFILE) fr_http_prepare_sendfile(s->server, body);
    else if (s->mode != OK) fr_http_prepare(s->server, body);
}

static char *large;
static void *serve(void *arg) {
    serving_t *s = arg;
    switch (s->mode) {
    case PREPARED: while (!s->stop) fr_http_serve_prepared(s->server); break;
    case OK: while (!s->stop) fr_http_serve_ok(s->server, large); break;
    case FOREVER: fr_http_serve_forever(s->server); break;
    case MT: case SENDFILE: fr_http_serve_mt(s->server, s->threads); break;
    case HYBRID: fr_http_serve_hybrid(s->server, s->threads); break;
    case URING: fr_http_serve_uring(s->server, s->threads); break;
    case ROUTING:
        next_listener = s->server;
        fr_http_serve_routing_mt(0, s->threads);
        break;
    case TLS: fr_http_serve_tls_mt(s->server, s->threads); break;
    case MODES: assert(0);
    }
    return NULL;
}

static int fd_count(void) {
    DIR *dir = opendir("/proc/self/fd");
    assert(dir);
    int count = 0;
    while (readdir(dir)) count++;
    closedir(dir);
    return count;
}

/* One accept loop in this process, then teardown with clients pending. */
static void single(enum mode mode) {
    serving_t s = {.mode = mode, .threads = 1};
    prepare(&s, large);
    fr_thread_t *thread;
    assert(!fr_thread_start(&thread, serve, &s));
    heads(mode, s.port);
    slow_clients(mode, s.port);
    deadlines(mode, s.port);
    peer_t partial = open_peer(mode, s.port, "G");
    served(mode, s.port, request);
    s.stop = 1;
    fr_http_server_close(s.server);
    assert(!fr_thread_join(thread));
    assert(drain(&partial) == 0);
}

/* Several accept loops never return, so they run in a child. */
static void several(enum mode mode) {
    serving_t s = {.mode = mode, .threads = 2};
    prepare(&s, large);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        signal(SIGPIPE, SIG_DFL); /* A departed peer must not kill the server. */
        serve(&s);
        _exit(1);
    }
    next_listener = -1;
    fr_http_server_close(s.server);
    heads(mode, s.port);
    slow_clients(mode, s.port);
    int status;
    assert(waitpid(child, &status, WNOHANG) == 0);
    kill(child, SIGKILL);
    assert(waitpid(child, &status, 0) == child);
}

/* The one-shot modes return after one complete response. */
static void one_shot(void) {
    serving_t s = {.mode = PREPARED};
    prepare(&s, "once");
    peer_t partial = open_peer(PREPARED, s.port, "G");
    peer_t first = open_peer(PREPARED, s.port, request);
    fr_http_serve_prepared(s.server);
    assert(drain(&first) > 4);
    put(&partial, request + 1, sizeof(request) - 2);
    fr_http_serve_ok(s.server, "ignored: already prepared");
    assert(drain(&partial) > 4);
    fr_http_server_close(s.server);
}

#ifdef FORGE_HAS_TLS
static void *listen_close(void *arg) {
    (void)arg;
    int64_t server = fr_http_listen_tls(0, cert, key);
    assert(server >= 0);
    fr_http_server_close(server);
    return NULL;
}

static void tls_lifecycle(void) {
    fr_thread_t *threads[8]; /* First use: OpenSSL is initialized here. */
    for (int i = 0; i < 8; i++) assert(!fr_thread_start(&threads[i], listen_close, NULL));
    for (int i = 0; i < 8; i++) assert(!fr_thread_join(threads[i]));
    assert(contexts == 0);
    int descriptors = fd_count();
    for (int i = 0; i < 64; i++) listen_close(NULL);
    assert(fr_http_listen_tls(0, "/nonexistent.pem", key) == -1);
    assert(fr_http_listen_tls(0, cert, "/nonexistent.pem") == -1);
    serving_t occupied = {.mode = TLS};
    prepare(&occupied, "busy");
    assert(fr_http_listen_tls(occupied.port, cert, key) == -1);
    assert(contexts == 1);
    fr_http_server_close(occupied.server);
    assert(contexts == 0 && fd_count() == descriptors);

    client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx);
}
#endif

int main(void) {
    cpu_set_t all, one;
    assert(!sched_getaffinity(0, sizeof(all), &all));
    CPU_ZERO(&one);
    for (int cpu = 0; !CPU_COUNT(&one); cpu++) if (CPU_ISSET(cpu, &all)) CPU_SET(cpu, &one);
    signal(SIGPIPE, SIG_IGN);
    now = mmap(NULL, sizeof(*now), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(now != MAP_FAILED);
    fr_http_test_clock = clock_ms;
    large = malloc(LARGE + 1);
    assert(large);
    memset(large, 'x', LARGE);
    large[LARGE] = 0;
#ifdef FORGE_HAS_TLS
    assert(fr_make_temp_path(cert, sizeof(cert), "forge-cert", ".pem") == 0);
    assert(fr_make_temp_path(key, sizeof(key), "forge-key", ".pem") == 0);
    make_certificate();
    tls_lifecycle();
#endif
    one_shot();
    int modes = fr_http_has_tls() ? MODES : TLS;
    /* Forked servers first: a child must not inherit running threads' state. */
    for (int mode = MT; mode < modes; mode++) several((enum mode)mode);
    assert(!sched_setaffinity(0, sizeof(one), &one)); /* Hybrid sizes its accept loops by CPU. */
    int descriptors = 0;
    for (int mode = 0; mode < modes; mode++) {
        single((enum mode)mode);
        if (!descriptors) descriptors = fd_count(); /* After the writer started. */
        assert(fd_count() == descriptors);
        fprintf(stderr, "%s: ok\n", names[mode]);
    }
#ifdef FORGE_HAS_TLS
    assert(contexts == 1);
    SSL_CTX_free(client_ctx);
    unlink(cert);
    unlink(key);
#endif
    free(large);
    return 0;
}
