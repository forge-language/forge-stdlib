#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "forge/http.h"
#include "http_internal.h"
#include "sockets.h"
#include "text_buffer.h"
#include "forge/tcp.h"
#include "forge/platform.h"
#include "forge/thread.h"
#include "forge_runtime.h"
#include "forge/arena.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(FORGE_OS_WINDOWS)
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#if defined(FORGE_OS_LINUX)
#include <signal.h>
#include <sys/sendfile.h>
#include <sys/mman.h>
#endif

#define HTTP_NATIVE_QUEUE_HIGH_WATER 2048
#define FR_HTTP_MAX_REQS 4096
#define FR_HTTP_MAX_SERVERS 256
#define HTTP_BUDGET (64 * 1024 * 1024)
#define HTTP_PENDING 256
#ifdef FORGE_OS_WINDOWS
static SRWLOCK registry = SRWLOCK_INIT;
static CONDITION_VARIABLE unlinked = CONDITION_VARIABLE_INIT;
#define wait_unlinked() SleepConditionVariableSRW(&unlinked, &registry, INFINITE, 0)
#define signal_unlinked() WakeAllConditionVariable(&unlinked)
#define lock_registry() AcquireSRWLockExclusive(&registry)
#define unlock_registry() ReleaseSRWLockExclusive(&registry)
#define http_poll WSAPoll
#define socket_error() WSAGetLastError()
#else
#include <pthread.h>
#include <poll.h>
#include <time.h>
static pthread_mutex_t registry = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t unlinked = PTHREAD_COND_INITIALIZER;
#define wait_unlinked() pthread_cond_wait(&unlinked, &registry)
#define signal_unlinked() pthread_cond_broadcast(&unlinked)
#define lock_registry() pthread_mutex_lock(&registry)
#define unlock_registry() pthread_mutex_unlock(&registry)
#define http_poll poll
#define socket_error() errno
#endif

/* Shared by its server and every request still sending it. */
struct fr_http_response {
    atomic_int refs;
    int file; /* sendfile source with the same bytes as data, or -1. */
    size_t length;
    char data[];
};

typedef struct http_coro_waiter http_coro_waiter_t;

typedef struct http_table {
    struct http_table *next;
    fr_mutex_t *lock;
    fr_cond_t *changed;
    int listener, wake[2], polling, closing, users, live_head;
    size_t count, bytes;
    int pending[HTTP_PENDING]; /* In acceptance order. */
    int ready[HTTP_PENDING]; /* Completed requests returned by stopped coroutines. */
    size_t ready_count;
    fr_thread_t *accept_thread;
    http_coro_waiter_t *wait_head, *wait_tail;
    uint64_t sequence, completed; /* completed counts queued responses sent in full. */
    void *tls_ctx; /* Own reference; set while serving TLS. */
    fr_http_uring_t *uring;
} http_table;

#ifdef FR_HAS_CORO_SUSPEND
struct http_coro_waiter {
    fr_coro_t *coro;
    uint64_t ticket;
    int64_t proc_handle;
    http_table *table; /* Protected by registry lock. */
    int in_list;       /* Protected by table->lock. */
    atomic_int refs;
    struct http_coro_waiter *next;
};
#endif

typedef struct {
    http_table *owner;
    int64_t accepted;
    uint64_t order;
    int returned, next_live;
    short events; /* What a pending socket waits for. */
    void *tls;
    fr_http_response_t *response; /* Owns output when set; otherwise output is charged. */
    char *input, *output;
    size_t used, want, length, sent;
    char method[16];
    char path[512];
    char *body;
    /* Per-request arena backing `body` (and any future per-request scratch
     * data). Scoped to exactly this request's lifetime (created lazily in
     * parse_http_request, destroyed in fr_http_close) rather than sharing a
     * thread-local arena, since concurrent requests can time-share one OS
     * thread under the M:N coroutine scheduler -- a shared per-thread arena
     * reset on close would clobber another still-live request's body. */
    fr_arena_t *arena;
} fr_http_req_t;

static fr_http_req_t g_reqs[FR_HTTP_MAX_REQS];
static fr_http_server_state_t g_servers[FR_HTTP_MAX_SERVERS];

fr_http_server_state_t *fr_http_state(int64_t server) {
    if (server >= FR_HTTP_MAX_SERVERS || !fr_socket_is(server, SOCKET_HTTP_SERVER)) return NULL;
    return &g_servers[server];
}

fr_http_response_t *fr_http_response_new(const char *fields, const char *body) {
    size_t blen = strlen(body), cap = strlen(fields) + 128;
    fr_http_response_t *resp = malloc(sizeof(*resp) + cap + blen);
    if (!resp) return NULL;
    int n = snprintf(resp->data, cap, "HTTP/1.1 200 OK\r\n%sContent-Length: %zu\r\nConnection: close\r\n\r\n",
                     fields, blen);
    memcpy(resp->data + n, body, blen);
    atomic_init(&resp->refs, 1);
    resp->file = -1;
    resp->length = (size_t)n + blen;
    return resp;
}

static void response_free(fr_http_response_t *resp) {
    if (!resp || atomic_fetch_sub(&resp->refs, 1) != 1) return;
#if defined(FORGE_OS_LINUX)
    if (resp->file >= 0) close(resp->file);
#endif
    free(resp);
}

/* Find the first "\r\n\r\n" occurring anywhere in buf[0..len). Unlike checking
 * only the tail of the most recently read chunk, this correctly detects the
 * terminator even when a single recv() returned the end of the headers AND
 * some/all of the body in the same call (the common case for real clients). */
const char *find_header_terminator(const char *buf, size_t len, size_t previous_len) {
    if (len < 4) return NULL;
    const char *p = buf + (previous_len > 3 ? previous_len - 3 : 0);
    const char *limit = buf + (len - 3);
    while (p < limit) {
        p = memchr(p, '\r', (size_t)(limit - p));
        if (!p) return NULL;
        if (memcmp(p, "\r\n\r\n", 4) == 0) return p;
        ++p;
    }
    return NULL;
}

static http_table *tables;
static fr_thread_t *writer;
static int writer_wake[2], exiting, registered;
#ifdef FORGE_TEST_HTTP_CLOCK
int64_t (*fr_http_test_clock)(void);
#endif
int64_t fr_http_ms(void) {
#ifdef FORGE_TEST_HTTP_CLOCK
    if (fr_http_test_clock) return fr_http_test_clock();
#endif
#ifdef FORGE_OS_WINDOWS
    return GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

static int wake_pair(int pair[2]) {
#ifdef FORGE_OS_WINDOWS
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int len = sizeof(addr);
    pair[0] = (int)socket(AF_INET, SOCK_DGRAM, 0);
    pair[1] = (int)socket(AF_INET, SOCK_DGRAM, 0);
    if (bind(pair[0], (struct sockaddr *)&addr, len) ||
        getsockname(pair[0], (struct sockaddr *)&addr, &len) ||
        connect(pair[1], (struct sockaddr *)&addr, len)) goto fail;
#else
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return -1;
#endif
    if (!fr_sock_set_nonblocking(pair[0]) && !fr_sock_set_nonblocking(pair[1])) return 0;
#ifdef FORGE_OS_WINDOWS
fail:
#endif
    fr_sock_close(pair[0]);
    fr_sock_close(pair[1]);
    return -1;
}

static void wake(int pair[2]) {
    fr_sock_send(pair[1], "w", 1);
}

#if defined(FORGE_OS_LINUX)
/* sendfile has no MSG_NOSIGNAL: absorb the SIGPIPE a departed peer raises. */
static ssize_t send_file(int fd, int file, size_t len) {
    sigset_t sigpipe, before, pending;
    sigemptyset(&sigpipe);
    sigaddset(&sigpipe, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &sigpipe, &before);
    sigpending(&pending);
    off_t offset = 0;
    ssize_t n = 1;
    while (n > 0 && (size_t)offset < len) {
        n = sendfile(fd, file, &offset, len - (size_t)offset);
        if (n < 0 && errno == EINTR) n = 1;
    }
    int err = errno;
    if (n < 0 && err == EPIPE && !sigismember(&pending, SIGPIPE))
        while (sigtimedwait(&sigpipe, NULL, &(struct timespec){0}) < 0 && errno == EINTR) {}
    pthread_sigmask(SIG_SETMASK, &before, NULL);
    return n > 0 || (n < 0 && fr_sock_would_block(err)) ? (ssize_t)offset : -1;
}
#endif

/* Bytes sent, 0 if the socket must first become ready for r->events, or -1. */
static ssize_t send_some(int fd, fr_http_req_t *r, const char *data, size_t len) {
    if (r->tls) return fr_http_tls_write(r->tls, data, len, &r->events);
    r->events = POLLOUT;
    ssize_t n = fr_sock_send(fd, data, len);
    if (n > 0) return n;
    return n < 0 && fr_sock_would_block(socket_error()) ? 0 : -1;
}

static void clear_server(fr_http_server_state_t *srv) {
    response_free(srv->response);
    fr_http_tls_ctx_free(srv->tls_ctx);
    *srv = (fr_http_server_state_t){0};
}

/* Caller holds the registry. Returns 1 for a server, turning a TCP listener into
 * one first: from then on only fr_http_server_close may close it, since the
 * listener's table must go with it. port is what extra workers join; -1 makes
 * them share this listener. */
static int claim_server(int64_t server, int64_t port) {
    if (fr_socket_is(server, SOCKET_HTTP_SERVER)) return 1;
    if (!fr_socket_change(server, SOCKET_LISTENER, SOCKET_HTTP_SERVER)) return 0;
    if (server < FR_HTTP_MAX_SERVERS) {
        clear_server(&g_servers[server]); /* A raw close can leave the slot filled. */
        g_servers[server].port = port;
    }
    return 1;
}

int64_t fr_http_listen(int64_t port) {
    int64_t sock = fr_tcp_listen(port);
    if (sock < 0) return -1;
    if (sock >= FR_HTTP_MAX_SERVERS) {
        fr_tcp_close(sock);
        return -1;
    }
    if (port == 0) {
        struct sockaddr_in addr;
#if defined(FORGE_OS_WINDOWS)
        int addr_len = sizeof(addr);
#else
        socklen_t addr_len = sizeof(addr);
#endif
        if (getsockname((fr_socket_t)sock, (struct sockaddr *)&addr, &addr_len) < 0) {
            fr_tcp_close(sock);
            return -1;
        }
        /* Additional workers must join this port, not request new ports. */
        port = ntohs(addr.sin_port);
    }
    lock_registry();
    int claimed = claim_server(sock, port);
    unlock_registry();
    return claimed ? sock : -1;
}

int fr_http_ci_equal(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return 0;
    }
    return 1;
}

int fr_http_is_tchar(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c != '\0' && strchr("!#$%&'*+-.^_`|~", c) != NULL);
}

size_t fr_http_parse_request_line(const char *buf, size_t len, char *method, size_t method_cap,
                                  char *path, size_t path_cap) {
    size_t i = 0;
    while (i < len && fr_http_is_tchar((unsigned char)buf[i])) i++;
    size_t method_len = i;
    if (method_len == 0 || method_len >= method_cap || i >= len || buf[i] != ' ') return 0;

    size_t target = ++i;
    while (i < len && (unsigned char)buf[i] > 0x20 && (unsigned char)buf[i] != 0x7F) i++;
    size_t target_len = i - target;
    if (target_len == 0 || target_len >= path_cap) return 0;

    const size_t version_len = sizeof(" HTTP/1.0\r\n") - 1;
    const char *v = buf + i;
    if (len - i < version_len || memcmp(v, " HTTP/1.", 8) != 0 || v[8] < '0' || v[8] > '9' ||
        v[9] != '\r' || v[10] != '\n')
        return 0;

    memcpy(method, buf, method_len);
    method[method_len] = '\0';
    memcpy(path, buf + target, target_len);
    path[target_len] = '\0';
    return i + version_len;
}

const char *fr_http_next_field(const char *p, const char *end, fr_http_field_t *field) {
    const char *eol = memchr(p, '\r', (size_t)(end - p));
    if (!eol || end - eol < 2 || eol[1] != '\n') return NULL;
    const char *q = p;
    while (q < eol && fr_http_is_tchar((unsigned char)*q)) q++;
    if (q == p || q == eol || *q != ':') return NULL;
    const char *v = q + 1, *ve = eol;
    for (const char *c = v; c < eol; c++) {
        unsigned char ch = (unsigned char)*c;
        if ((ch < 0x20 && ch != '\t') || ch == 0x7F) return NULL;
    }
    while (v < ve && (*v == ' ' || *v == '\t')) v++;
    while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
    *field = (fr_http_field_t){p, v, (size_t)(q - p), (size_t)(ve - v)};
    return eol + 2;
}

int fr_http_field_is(const fr_http_field_t *field, const char *name) {
    return field->name_len == strlen(name) && fr_http_ci_equal(field->name, name, field->name_len);
}

int fr_http_field_length(const fr_http_field_t *field, size_t *out) {
    size_t n = 0;
    if (!field->value_len) return -1;
    for (size_t i = 0; i < field->value_len; i++) {
        char c = field->value[i];
        if (c < '0' || c > '9') return -1;
        /* Stay above the limit without overflowing, and check the other digits. */
        if (n <= FR_HTTP_MAX_BODY) n = n * 10 + (size_t)(c - '0');
    }
    *out = n;
    return n > FR_HTTP_MAX_BODY ? -2 : 0;
}

static int parse_header_fields(const char *p, const char *end, size_t *out_len) {
    int have_len = 0;
    size_t length = 0;
    while (p < end) {
        fr_http_field_t field;
        p = fr_http_next_field(p, end, &field);
        if (!p || fr_http_field_is(&field, "transfer-encoding")) return -1;
        if (fr_http_field_is(&field, "content-length")) {
            size_t n;
            if (fr_http_field_length(&field, &n) || (have_len && n != length)) return -1;
            have_len = 1;
            length = n;
        }
    }
    *out_len = length;
    return 0;
}

int fr_http_parse_head(const char *raw, size_t header_len, char *method, size_t method_cap,
                       char *path, size_t path_cap, size_t *body_len) {
    size_t line_len = fr_http_parse_request_line(raw, header_len, method, method_cap, path, path_cap);
    if (line_len == 0 || parse_header_fields(raw + line_len, raw + header_len - 2, body_len) < 0)
        return -1;
    return 0;
}

static void http_exit(void);

static http_table *lookup(int fd) {
    for (http_table *t = tables; t; t = t->next)
        if (t->listener == fd) return t;
    return NULL;
}

static http_table *create_table(int fd) {
    if (exiting || fr_sock_set_nonblocking(fd)) return NULL;
#ifdef FORGE_HAS_TLS
    /* Register OpenSSL cleanup first so http_exit joins the writer before it runs. */
    if (!registered) fr_http_tls_init();
#endif
    if (!registered && atexit(http_exit)) return NULL;
    registered = 1;
    http_table *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->lock = fr_mutex_create();
    t->changed = fr_cond_create();
    if (!t->lock || !t->changed || wake_pair(t->wake)) {
        if (t->lock) fr_mutex_destroy(t->lock);
        if (t->changed) fr_cond_destroy(t->changed);
        free(t);
        return NULL;
    }
    t->listener = fd;
    t->next = tables;
    tables = t;
    return t;
}

static void remove_pending(http_table *t, size_t i) {
    memmove(t->pending+i, t->pending+i+1, (--t->count-i)*sizeof(int));
    fr_cond_broadcast(t->changed);
}

static void drop_output(http_table *t, fr_http_req_t *r) {
    if (r->response) response_free(r->response);
    else {
        t->bytes -= r->length;
        free(r->output);
    }
    r->response = NULL;
    r->output = NULL;
    r->length = r->sent = 0;
}

/* Drops any registry entry, such as one a raw close left behind. Another table
 * can accept a released number next and does not share this one's lock: going
 * through the socket registry on both sides orders their uses of the slot. */
static void forget_socket(int fd) {
    fr_socket_remove(fd, ~0);
}

static void release(int fd) {
    fr_http_req_t *r = &g_reqs[fd];
    response_free(r->response);
    if (r->tls) fr_http_tls_close(r->tls);
    free(r->input);
    *r = (fr_http_req_t){0};
    forget_socket(fd);
    fr_sock_close(fd);
}

static void discard(http_table *t, size_t i) {
    int fd = t->pending[i];
    fr_http_req_t *r = &g_reqs[fd];
    remove_pending(t, i);
    if (!r->output && t->polling) wake(t->wake);
    drop_output(t, r);
    if (r->returned) {
        shutdown(fd, 1);
        return;
    }
    if (r->want) t->bytes -= r->used;
    release(fd);
}

static int reserve_bytes(http_table *t, int fd, size_t n) {
    if (n > HTTP_BUDGET) return -1;
    while (n > HTTP_BUDGET - t->bytes) {
        size_t victim = t->count, largest = 0;
        for (size_t i = 0; i < t->count; i++) {
            fr_http_req_t *r = &g_reqs[t->pending[i]];
            size_t bytes = r->response ? 0 : r->output ? r->length : (r->want ? r->used : 0);
            if (bytes > largest) {
                largest = bytes;
                victim = i;
            }
        }
        /* The receiver is not discarded here: its caller drops it on failure. */
        if (!largest || t->pending[victim] == fd) return -1;
        discard(t, victim);
    }
    t->bytes += n;
    return 0;
}

static void make_slot(http_table *t) {
    if (t->count < HTTP_PENDING) return;
    size_t oldest = 0;
    for (size_t i = 0; i < t->count; i++) {
        fr_http_req_t *r = &g_reqs[t->pending[i]];
        if (!r->output) { oldest = i; break; }
        if (r->order < g_reqs[t->pending[oldest]].order) oldest = i;
    }
    discard(t, oldest);
}

static void add_pending(http_table *t, int fd) {
    make_slot(t);
    t->pending[t->count++] = fd;
}

/* With srv set the request is complete at the end of its head, whose fields
 * are not checked: the response does not depend on them. */
static int parse_http_request(http_table *t, int fd, const fr_http_server_state_t *srv) {
    fr_http_req_t *r = &g_reqs[fd];
    char buf[65536];
again:;
    size_t cap = r->want ? r->want-r->used : 8192-r->used;
    if (cap > sizeof(buf)) cap = sizeof(buf);
    ssize_t n;
    if (r->tls) {
        n = fr_http_tls_read(r->tls, buf, cap, &r->events);
        if (!n) return 0;
    } else {
        n = fr_sock_recv(fd, buf, cap);
        if (n < 0 && fr_sock_would_block(socket_error())) return 0;
    }
    if (n <= 0 || fr_http_ms()-r->accepted >= (r->want ? 30000 : 5000)) return -1;
    if (r->want && reserve_bytes(t, fd, (size_t)n)) return -1;
    char *p = realloc(r->input, r->used+n);
    if (!p) {
        if (r->want) t->bytes -= n;
        return -1;
    }
    r->input = p;
    memcpy(p+r->used, buf, n);
    r->used += n;
    if (!r->want) {
        const char *end = find_header_terminator(p, r->used, r->used-n);
        if (!end) {
            if (r->used == 8192) return -1;
            if (r->tls) goto again; /* Decrypted bytes do not wake poll. */
            return 0;
        }
        size_t head = (size_t)(end-p)+4;
        if (srv) {
            if (srv->route && !(r->response = srv->route(p, head))) return -1;
            r->used = 0;
            goto complete;
        }
        if (fr_http_parse_head(p, head, r->method, sizeof(r->method), r->path,
                               sizeof(r->path), &r->want)) return -1;
        size_t body = r->used-head;
        if (body > r->want) body = r->want;
        memmove(p, p+head, body);
        r->used = 0;
        if (reserve_bytes(t, fd, body)) return -1;
        r->used = body;
    }
    if (r->used < r->want) {
        if (r->tls) goto again;
        return 0;
    }
    if (r->want) {
        r->arena = fr_arena_create(r->want+1);
        if (!r->arena) return -1;
        r->body = fr_arena_alloc(r->arena, r->want+1, 1);
        if (!r->body) { fr_arena_destroy(r->arena); return -1; }
        memcpy(r->body, p, r->want);
        r->body[r->want] = 0;
    }
complete:
    /* Serve modes keep their requests to themselves. */
    if (!srv && fr_socket_add(fd, SOCKET_HTTP_REQUEST)) {
        if (r->arena) fr_arena_destroy(r->arena);
        return -1;
    }
    free(p);
    r->input = NULL;
    r->returned = 1;
    r->next_live = t->live_head;
    t->live_head = fd+1;
    return 1;
}

static int pop_ready_locked(http_table *t) {
    if (!t->ready_count) return -1;
    int fd = t->ready[0];
    memmove(t->ready, t->ready + 1, (--t->ready_count) * sizeof(int));
    return fd;
}

/* srv is set by the serve modes, which leave returned requests to other accepts.
 * With seen, also returns -1 once a queued response has been sent in full since
 * *seen was read. With stop_no_waiters, returns -2 once no coroutine waits. */
static int accept_complete(http_table *t, const fr_http_server_state_t *srv,
                           const uint64_t *seen, int stop_no_waiters) {
    while (!t->closing && (!seen || t->completed == *seen)) {
        if (stop_no_waiters && !t->wait_head) return -2;
        if (!srv && t->ready_count) return pop_ready_locked(t);
        if (t->uring && fr_http_uring_arm(t->uring)) {
            fr_http_uring_close(t->uring);
            t->uring = NULL;
        }
        int source = t->uring ? fr_http_uring_fd(t->uring) : t->listener;
        struct pollfd fds[HTTP_PENDING+2] = {{source, POLLIN, 0}, {t->wake[0], POLLIN, 0}};
        int count = 2, timeout = 30000;
        int64_t now = fr_http_ms();
        for (size_t i = 0; i < t->count;) {
            int fd = t->pending[i];
            fr_http_req_t *r = &g_reqs[fd];
            if (!r->output) {
                int64_t left = r->accepted + (r->want ? 30000 : 5000) - now;
                if (left <= 0) { discard(t, i); continue; }
                if (left < timeout) timeout = (int)left;
                fds[count++] = (struct pollfd){fd, r->events, 0};
            }
            i++;
        }
        fr_mutex_unlock(t->lock);
        int ready = http_poll(fds, count, timeout);
        int err = socket_error();
        fr_mutex_lock(t->lock);
        if (t->closing) break;
        if (ready < 0 && err == EINTR) continue;
        if (ready < 0 || (fds[0].revents & (POLLERR|POLLHUP|POLLNVAL))) break;
        if (fds[1].revents) {
            char bytes[256];
            fr_sock_recv(t->wake[0], bytes, sizeof(bytes));
            continue;
        }
        for (int j = 2; j < count; j++) {
            if (!fds[j].revents) continue;
            int fd = (int)fds[j].fd;
            size_t i = 0;
            while (i < t->count && t->pending[i] != fd) i++;
            if (i == t->count) continue;
            fr_http_req_t *r = &g_reqs[fd];
            int result = fr_http_ms()-r->accepted >= (r->want ? 30000 : 5000) ? -1 : parse_http_request(t, fd, srv);
            if (!result) continue;
            while (t->pending[i] != fd) i--;
            if (result < 0) discard(t, i);
            else { remove_pending(t, i); return fd; }
        }
        if (fds[0].revents & POLLIN) {
            int fd = t->uring ? fr_http_uring_accept(t->uring) : fr_sock_accept_nb(t->listener);
            if (fd < 0) {
                int error = socket_error();
                if (fr_sock_would_block(error) || error == EINTR || error == ECONNABORTED) continue;
                if (!srv || error == EBADF || error == EINVAL || error == ECANCELED) break;
                /* Servers outlive a shortage of descriptors or memory. */
                fr_mutex_unlock(t->lock);
                fr_platform_sleep_us(1000);
                fr_mutex_lock(t->lock);
                continue;
            }
            int64_t accepted = fr_http_ms();
            if (fd >= FR_HTTP_MAX_REQS || fr_sock_set_nonblocking(fd)) { fr_sock_close(fd); continue; }
            void *tls = t->tls_ctx ? fr_http_tls_open(t->tls_ctx, fd) : NULL;
            if (t->tls_ctx && !tls) { fr_sock_close(fd); continue; }
            forget_socket(fd);
            g_reqs[fd] = (fr_http_req_t){.owner=t, .accepted=accepted, .order=++t->sequence,
                                         .events=POLLIN, .tls=tls};
            add_pending(t, fd);
        }
    }
    return -1;
}

/* Returns the listener's table locked and pinned against teardown, or NULL. */
static http_table *enter_table(int64_t server, const fr_http_server_state_t *srv, int flags) {
    lock_registry();
    if (!claim_server(server, -1)) { unlock_registry(); return NULL; }
    http_table *t = lookup((int)server);
    if (!t) t = create_table((int)server);
    if (!t) { unlock_registry(); return NULL; }
    fr_mutex_lock(t->lock);
    int ok = !t->closing;
    if (ok && (flags & FR_HTTP_TLS) && !t->tls_ctx)
        ok = (t->tls_ctx = fr_http_tls_ctx_ref(srv->tls_ctx)) != NULL;
    if (ok && (flags & FR_HTTP_URING) && !t->uring) t->uring = fr_http_uring_open(t->listener);
    if (ok) t->users++;
    else fr_mutex_unlock(t->lock); /* Before the registry: teardown may free the table. */
    unlock_registry();
    return ok ? t : NULL;
}

static void leave_table(http_table *t) {
    t->users--;
    fr_cond_broadcast(t->changed);
    fr_mutex_unlock(t->lock);
}

static void discard_returned_locked(http_table *t, int fd) {
    fr_socket_remove(fd, SOCKET_HTTP_REQUEST);
    fr_http_req_t *r = &g_reqs[fd];
    if (!r->returned) return;
    if (r->arena) fr_arena_destroy(r->arena);
    int *link = &t->live_head;
    while (*link && *link != fd + 1) link = &g_reqs[*link - 1].next_live;
    if (*link == fd + 1) *link = r->next_live;
    t->bytes -= r->used;
    r->used = 0;
    r->body = NULL;
    r->arena = NULL;
    r->returned = 0;
    if (!r->output) release(fd);
}

static void push_ready_locked(http_table *t, int fd) {
    if (t->closing || t->ready_count >= HTTP_PENDING) {
        discard_returned_locked(t, fd);
        return;
    }
    t->ready[t->ready_count++] = fd;
    if (t->polling) wake(t->wake);
    fr_cond_broadcast(t->changed);
}

/* As accept_complete, for one of several callers: the others wait while one polls. */
static int next_request(http_table *t, const fr_http_server_state_t *srv, const uint64_t *seen,
                        int stop_no_waiters) {
    while (t->polling) {
        if (t->closing) return -1;
        if (stop_no_waiters && !t->wait_head) return -2;
        if (!srv && t->ready_count) return pop_ready_locked(t);
        fr_cond_wait(t->changed, t->lock);
    }
    t->polling = 1;
    int result = accept_complete(t, srv, seen, stop_no_waiters);
    t->polling = 0;
    fr_cond_broadcast(t->changed);
    return result;
}

int64_t fr_http_accept(int64_t server) {
    http_table *t = enter_table(server, NULL, 0);
    if (!t) return -1;
    int result = next_request(t, NULL, NULL, 0);
    leave_table(t);
    return result;
}

#ifdef FR_HAS_CORO_SUSPEND
static void waiter_unref(http_coro_waiter_t *w) {
    if (w && atomic_fetch_sub(&w->refs, 1) == 1) free(w);
}

static void http_waiter_drop(void *arg, int taken, int delivered, int64_t value) {
    http_coro_waiter_t *w = (http_coro_waiter_t *)arg;
    if (!taken) {
        if (delivered && value >= 0 && value < FR_HTTP_MAX_REQS) {
            int close_outside = 0;
            lock_registry();
            fr_http_req_t *r = &g_reqs[value];
            http_table *t = r->owner;
            if (t) {
                fr_mutex_lock(t->lock);
                if (r->returned) push_ready_locked(t, (int)value);
                fr_mutex_unlock(t->lock);
            } else {
                close_outside = 1;
            }
            unlock_registry();
            if (close_outside) fr_http_close(value);
        } else if (!delivered) {
            int dropped_list_ref = 0;
            lock_registry();
            http_table *t = w->table;
            if (t) {
                fr_mutex_lock(t->lock);
                if (w->in_list) {
                    http_coro_waiter_t *prev = NULL, *cur = t->wait_head;
                    while (cur && cur != w) { prev = cur; cur = cur->next; }
                    if (cur == w) {
                        if (prev) prev->next = w->next;
                        else t->wait_head = w->next;
                        if (t->wait_tail == w) t->wait_tail = prev;
                    }
                    w->next = NULL;
                    w->in_list = 0;
                    w->table = NULL;
                    dropped_list_ref = 1;
                    if (t->polling) wake(t->wake);
                    fr_cond_broadcast(t->changed);
                }
                fr_mutex_unlock(t->lock);
            }
            unlock_registry();
            if (dropped_list_ref) waiter_unref(w);
        }
    }
    waiter_unref(w);
}

/* Ends the first waiter's wait with value: a request, or -1. Returns 1 if the
 * waiter got it. Unlocks the table meanwhile, since the completion takes the
 * scheduler lock and the registry comes before the table. */
static int complete_waiter(http_table *t, int64_t value) {
    http_coro_waiter_t *w = t->wait_head;
    t->wait_head = w->next;
    if (!t->wait_head) t->wait_tail = NULL;
    w->next = NULL;
    w->in_list = 0;
    fr_mutex_unlock(t->lock);
    int delivered = fr_coro_ext_complete(w->proc_handle, w->coro, w->ticket, value);
    lock_registry();
    w->table = NULL;
    unlock_registry();
    waiter_unref(w);
    fr_mutex_lock(t->lock);
    return delivered;
}

static void *http_accept_thread_main(void *arg) {
    http_table *t = (http_table *)arg;
    fr_mutex_lock(t->lock);
    while (!t->closing) {
        if (!t->wait_head) {
            fr_cond_wait(t->changed, t->lock);
            continue;
        }
        int fd = next_request(t, NULL, NULL, 1);
        if (fd >= 0) {
            if (!t->wait_head || !complete_waiter(t, fd)) push_ready_locked(t, fd);
        } else if (fd == -1) {
            while (t->wait_head) complete_waiter(t, -1);
        }
    }
    while (t->wait_head) complete_waiter(t, -1);
    fr_mutex_unlock(t->lock);
    return NULL;
}

int fr_http_accept_coro(struct fr_coro *coro, int64_t server, int64_t *out) {
    int64_t ready_fd = -1;
    int waiting = 0;
    if (fr_coro_ext_poll(coro, &ready_fd, &waiting)) {
        if (out) *out = ready_fd;
        return 1;
    }
    if (waiting) return 0;
    http_table *t = enter_table(server, NULL, 0);
    if (!t) {
        if (out) *out = -1;
        return 1;
    }
    int fd = pop_ready_locked(t);
    if (fd >= 0) {
        leave_table(t);
        if (out) *out = fd;
        return 1;
    }
    if (!t->accept_thread) {
        if (fr_thread_start(&t->accept_thread, http_accept_thread_main, t) != 0) {
            t->accept_thread = NULL;
            leave_table(t);
            if (out) *out = -1;
            return 1;
        }
    }
    http_coro_waiter_t *w = (http_coro_waiter_t *)calloc(1, sizeof(*w));
    if (!w) {
        leave_table(t);
        if (out) *out = -1;
        return 1;
    }
    w->coro = coro;
    w->proc_handle = fr_process_handle(fr_coro_process(coro));
    w->table = t;
    w->in_list = 1;
    atomic_init(&w->refs, 2);
    w->ticket = fr_coro_ext_begin(coro, http_waiter_drop, w);
    if (!w->ticket) {
        free(w);
        leave_table(t);
        if (out) *out = -1;
        return 1;
    }
    if (t->wait_tail) t->wait_tail->next = w;
    else t->wait_head = w;
    t->wait_tail = w;
    if (t->polling) wake(t->wake);
    fr_cond_broadcast(t->changed);
    leave_table(t);
    return 0;
}
#endif

const char *fr_http_req_method(int64_t req) {
    return fr_socket_is(req, SOCKET_HTTP_REQUEST) ? g_reqs[req].method : "";
}

const char *fr_http_req_path(int64_t req) {
    return fr_socket_is(req, SOCKET_HTTP_REQUEST) ? g_reqs[req].path : "";
}

const char *fr_http_req_body(int64_t req) {
    if (!fr_socket_is(req, SOCKET_HTTP_REQUEST) || !g_reqs[req].body) return "";
    return g_reqs[req].body;
}
char *fr_http_req_method_text(int64_t req) {
    return text_copy(fr_http_req_method(req));
}
char *fr_http_req_path_text(int64_t req) {
    return text_copy(fr_http_req_path(req));
}
char *fr_http_req_body_text(int64_t req) {
    return text_copy(fr_http_req_body(req));
}

static void *write_pending(void *unused) {
    (void)unused;
    struct pollfd fds[FR_HTTP_MAX_REQS+1];
    for (;;) {
        lock_registry();
        int count = 1, timeout = 30000;
        fds[0] = (struct pollfd){writer_wake[0], POLLIN, 0};
        for (http_table *t = tables; t; t = t->next) {
            fr_mutex_lock(t->lock);
            for (size_t i = 0; i < t->count;) {
                int fd = t->pending[i];
                fr_http_req_t *r = &g_reqs[fd];
                if (!r->output) { i++; continue; }
                int64_t left = r->accepted+30000-fr_http_ms();
                if (left <= 0) { discard(t, i); continue; }
                ssize_t n = send_some(fd, r, r->output+r->sent, r->length-r->sent);
                if (n > 0) r->sent += n;
                if (r->sent == r->length) {
                    t->completed++;
                    if (t->polling) wake(t->wake);
                }
                if (r->sent == r->length || n < 0) {
                    discard(t, i);
                    continue;
                }
                if (left < timeout) timeout = (int)left;
                fds[count++] = (struct pollfd){fd, r->events, 0};
                i++;
            }
            fr_mutex_unlock(t->lock);
        }
        int done = exiting && count == 1;
        unlock_registry();
        if (done) return NULL;
        if (http_poll(fds, count, count == 1 ? -1 : timeout) > 0 && fds[0].revents) {
            char buf[256];
            fr_sock_recv(writer_wake[0], buf, sizeof(buf));
        }
    }
}

static int start_writer(void) {
    if (writer) return 0;
    if (wake_pair(writer_wake)) return -1;
    if (!fr_thread_start(&writer, write_pending, NULL)) return 0;
    fr_sock_close(writer_wake[0]);
    fr_sock_close(writer_wake[1]);
    return -1;
}

void fr_http_respond(int64_t req, int64_t status, const char *body) {
    if (!fr_socket_is(req, SOCKET_HTTP_REQUEST)) return;
    const char *text = "OK";
    if (status == 404) text = "Not Found";
    else if (status == 500) text = "Internal Server Error";

    size_t blen = body ? strlen(body) : 0;
    char out[576];
    int hlen = snprintf(out, sizeof(out),
                        "HTTP/1.1 %lld %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                        (long long)status, text, blen);
    if (hlen < 0 || (size_t)hlen >= sizeof(out)) return;

    lock_registry();
    fr_http_req_t *r = &g_reqs[req];
    http_table *t = r->owner;
    if (!t || !r->returned) { unlock_registry(); return; }
    fr_mutex_lock(t->lock);
    if (t->closing || r->output || fr_http_ms()-r->accepted >= 30000) goto done;
    ssize_t n = send_some((int)req, r, out, (size_t)hlen);
    if (n < 0) goto done;
    size_t offset = (size_t)n;
    size_t head = (size_t)hlen-offset;
    if (!head && blen) {
        n = send_some((int)req, r, body, blen);
        if (n < 0) goto done;
        body += n;
        blen -= (size_t)n;
    }
    if (!head && !blen) goto done;
    if (blen > HTTP_BUDGET-head || start_writer() || reserve_bytes(t, req, head+blen)) goto failed;
    r->output = malloc(head+blen);
    if (!r->output) { t->bytes -= head+blen; goto failed; }
    memcpy(r->output, out+offset, head);
    if (blen) memcpy(r->output+head, body, blen);
    r->length = head+blen;
    add_pending(t, (int)req);
    wake(writer_wake);
    goto done;
failed:
    shutdown(req, 1);
done:
    fr_mutex_unlock(t->lock);
    unlock_registry();
}

static void close_request(int req) {
    /* Destroy this request's own arena (if one was created) instead of
     * resetting a shared thread-local arena: other requests may be
     * concurrently live on the same OS thread (M:N coroutine scheduler),
     * and resetting a shared arena here would silently corrupt their
     * still-in-use body pointers. */
    lock_registry();
    fr_http_req_t *r = &g_reqs[req];
    http_table *t = r->owner;
    if (t) fr_mutex_lock(t->lock);
    if (r->returned) {
        if (r->arena) fr_arena_destroy(r->arena);
        if (t) {
            int *link = &t->live_head;
            while (*link != req+1) link = &g_reqs[*link-1].next_live;
            *link = r->next_live;
            t->bytes -= r->used;
        }
        r->used = 0;
        r->body = NULL;
        r->arena = NULL;
        r->returned = 0;
        if (!r->output) release(req);
    }
    if (t) fr_mutex_unlock(t->lock);
    unlock_registry();
}

void fr_http_close(int64_t req) {
    if (fr_socket_remove(req, SOCKET_HTTP_REQUEST)) close_request((int)req);
}

/* Caller holds the registry and owns teardown: t->closing was clear. */
static void stop_table(http_table *t) {
    fr_mutex_lock(t->lock);
    t->closing = 1;
    wake(t->wake);
    fr_cond_broadcast(t->changed);
    fr_thread_t *accept_thread = t->accept_thread;
    t->accept_thread = NULL;
    fr_mutex_unlock(t->lock);
    unlock_registry();
    if (accept_thread) fr_thread_join(accept_thread);
    fr_mutex_lock(t->lock);
    while (t->users) fr_cond_wait(t->changed, t->lock);
    while (t->ready_count) {
        int fd = pop_ready_locked(t);
        discard_returned_locked(t, fd);
    }
    for (size_t i = t->count; i > 0; i--)
        if (!g_reqs[t->pending[i-1]].output) discard(t, i-1);
    fr_mutex_unlock(t->lock);
    lock_registry();
    if (writer) wake(writer_wake);
    fr_mutex_lock(t->lock);
    unlock_registry();
    while (t->count) fr_cond_wait(t->changed, t->lock);
    fr_mutex_unlock(t->lock);
    lock_registry();
    if (t->uring) fr_http_uring_close(t->uring);
    fr_http_tls_ctx_free(t->tls_ctx);
    http_table **link = &tables;
    while (*link != t) link = &(*link)->next;
    *link = t->next;
    signal_unlinked(); /* Waiters resume once the registry is released. */
    for (int id = t->live_head; id; id = g_reqs[id-1].next_live)
        g_reqs[id-1].owner = NULL;
    fr_sock_close(t->wake[0]);
    fr_sock_close(t->wake[1]);
    fr_mutex_destroy(t->lock);
    fr_cond_destroy(t->changed);
    free(t);
}

static void http_exit(void) {
    lock_registry();
    while (tables) {
        if (tables->closing) wait_unlinked();
        else stop_table(tables);
    }
    exiting = 1;
    if (writer) wake(writer_wake);
    unlock_registry();
    if (writer) {
        fr_thread_join(writer);
        fr_sock_close(writer_wake[0]);
        fr_sock_close(writer_wake[1]);
    }
}

void fr_http_server_close(int64_t server) {
    if (!fr_socket_remove(server, SOCKET_LISTENER | SOCKET_HTTP_SERVER)) return;
    lock_registry();
    http_table *t = lookup((int)server);
    if (t && t->closing) { unlock_registry(); return; } /* http_exit owns teardown. */
    if (t) stop_table(t);
    if (server < FR_HTTP_MAX_SERVERS) clear_server(&g_servers[server]);
    fr_sock_close((int)server);
    unlock_registry();
}

static void set_response(int64_t server, fr_http_response_t *resp) {
    lock_registry();
    fr_http_response_t *old = g_servers[server].response;
    g_servers[server].response = resp;
    unlock_registry();
    response_free(old);
}

void fr_http_prepare(int64_t server, const char *body) {
    if (!fr_http_state(server)) return;
    set_response(server, fr_http_response_new("", body ? body : ""));
}

void fr_http_prepare_sendfile(int64_t server, const char *body) {
    if (!fr_http_state(server)) return;
    fr_http_response_t *resp = fr_http_response_new("", body ? body : "");
#if defined(FORGE_OS_LINUX)
    int fd = resp ? memfd_create("forge_http_resp", MFD_CLOEXEC) : -1;
    size_t wrote = 0;
    while (fd >= 0 && wrote < resp->length) {
        ssize_t n = write(fd, resp->data + wrote, resp->length - wrote);
        if (n <= 0) {
            close(fd);
            fd = -1;
        } else wrote += (size_t)n;
    }
    if (resp) resp->file = fd;
#endif
    set_response(server, resp);
}

/* Attach what a returned request will be sent, unless its route already did. */
static void take_response(int req, const fr_http_server_state_t *srv) {
    lock_registry();
    fr_http_req_t *r = &g_reqs[req];
    if (!r->response && srv->response) {
        r->response = srv->response;
        atomic_fetch_add(&r->response->refs, 1);
    }
    unlock_registry();
}

/* Sends what the socket accepts, leaves the rest to the writer thread and
 * closes the request. Never blocks. Returns 1 if everything was sent. */
static int answer(int req) {
    /* The caller owns a returned request, so sending needs no lock. */
    fr_http_req_t *r = &g_reqs[req];
    fr_http_response_t *resp = r->response;
    ssize_t n = -1;
    if (resp && fr_http_ms()-r->accepted < 30000) {
#if defined(FORGE_OS_LINUX)
        if (resp->file >= 0 && !r->tls) {
            r->events = POLLOUT;
            n = send_file(req, resp->file, resp->length);
        } else
#endif
        n = send_some(req, r, resp->data, resp->length);
    }
    int done = n >= 0 && (size_t)n == resp->length;
    if (n >= 0 && !done) {
        lock_registry();
        http_table *t = r->owner;
        if (t) {
            fr_mutex_lock(t->lock);
            if (!t->closing && !start_writer()) {
                r->output = resp->data;
                r->length = resp->length;
                r->sent = (size_t)n;
                add_pending(t, req);
                wake(writer_wake);
            }
            fr_mutex_unlock(t->lock);
        }
        unlock_registry();
    }
    close_request(req);
    return done;
}

static void answer_task(void *arg) {
    answer((int)(intptr_t)arg);
}

void fr_http_serve_prepared(int64_t server) {
    fr_http_server_state_t *srv = fr_http_state(server);
    if (!srv || !srv->response) return;
    http_table *t = enter_table(server, srv, 0);
    if (!t) return;
    uint64_t seen = t->completed;
    int req, done = 0;
    while (!done && (req = next_request(t, srv, &seen, 0)) >= 0) {
        fr_mutex_unlock(t->lock);
        take_response(req, srv);
        done = answer(req);
        fr_mutex_lock(t->lock);
    }
    leave_table(t);
}

void fr_http_serve_ok(int64_t server, const char *body) {
    fr_http_server_state_t *srv = fr_http_state(server);
    if (!srv) return;
    if (!srv->response) fr_http_prepare(server, body);
    fr_http_serve_prepared(server);
}

typedef struct {
    int listen_fd;
    fr_http_server_state_t *srv;
    fr_scheduler_t *pool; /* NULL answers on the accepting thread. */
    int flags;
} http_worker_ctx_t;

static void serve_loop(const http_worker_ctx_t *ctx) {
    http_table *t = enter_table(ctx->listen_fd, ctx->srv, ctx->flags);
    if (!t) return;
    int req;
    while ((req = next_request(t, ctx->srv, NULL, 0)) >= 0) {
        fr_mutex_unlock(t->lock);
        take_response(req, ctx->srv);
        if (!ctx->pool) answer(req);
        else if (fr_sched_pool_queued(ctx->pool) >= HTTP_NATIVE_QUEUE_HIGH_WATER ||
                 fr_sched_pool_submit(ctx->pool, answer_task, (void *)(intptr_t)req))
            close_request(req);
        fr_mutex_lock(t->lock);
    }
    leave_table(t);
}

static void *http_worker_main(void *arg) {
    /* Preserve the starting thread's affinity; ordinals are not CPU IDs. */
    serve_loop(arg);
    return NULL;
}

static void spawn_workers(int64_t server, int threads, fr_scheduler_t *pool, int flags) {
    fr_http_server_state_t *srv = &g_servers[server];
    http_worker_ctx_t self = {(int)server, srv, pool, flags};
    fr_platform_tune_for_server();

    int cpus = fr_http_default_cpu_count();
    if (cpus < 1) cpus = 1;
    int accept_workers = threads > 0 ? threads : cpus;

    if (accept_workers == 1) {
        serve_loop(&self);
        return;
    }

    /* Keep the listening queue alive across worker startup. Some systems permit
     * enabling reuseport on a bound listener; others require it before bind.
     * In either case correctness does not depend on enabling it here: if an
     * additional bind fails, workers can accept from the original socket.
     * Do not enable it in http_listen: that would change exclusive-bind behavior
     * before the caller elects to start a multi-worker server. */
    http_worker_ctx_t *ctxs = (http_worker_ctx_t *)calloc((size_t)accept_workers, sizeof(http_worker_ctx_t));
    if (!ctxs) {
        serve_loop(&self);
        return;
    }

    int started = 0;
    for (int i = 0; i < accept_workers; i++) {
        int64_t fd = i == 0 ? server : fr_tcp_listen_reuseport(srv->port);
        if (fd < 0) {
#if defined(FORGE_OS_LINUX) || defined(FORGE_OS_MACOS)
            fd = server;
#else
            /* Without separate listeners one accept loop is enough. */
            break;
#endif
        }
        ctxs[started] = self;
        ctxs[started].listen_fd = (int)fd;
        fr_thread_t *tid = NULL;
        if (fr_thread_start(&tid, http_worker_main, &ctxs[started]) != 0) {
            if (fd != server) fr_tcp_close(fd);
            if (i == 0) {
                free(ctxs);
                serve_loop(&self);
                return;
            }
            continue;
        }
        fr_thread_detach(tid);
        started++;
        if (i == 0) {
            /* Allocation/first-thread fallback remains exclusive. Only enable
             * sharing after a worker actually owns the original listener. */
#if defined(SO_REUSEPORT) && (defined(FORGE_OS_LINUX) || defined(FORGE_OS_MACOS))
            int reuseport = 1;
            setsockopt((int)server, SOL_SOCKET, SO_REUSEPORT, &reuseport, sizeof(reuseport));
#endif
        }
    }

    /* Worker zero owns the original listening queue. Keep its context and all
     * other detached-worker contexts alive for the lifetime of the service. */
    fr_platform_sleep_forever();
}

void fr_http_serve_workers(int64_t server, int64_t threads, int pool_workers, int flags) {
    fr_http_server_state_t *srv = fr_http_state(server);
    if (!srv || (!srv->response && !srv->route)) return;
    fr_scheduler_t *pool = pool_workers > 0 ? fr_scheduler_create(pool_workers) : NULL;
    if (pool) {
        fr_scheduler_start(pool);
        if (fr_scheduler_global() != pool) { /* No worker started. */
            fr_scheduler_destroy(pool);
            pool = NULL;
        }
    }
    spawn_workers(server, (int)threads, pool, flags);
    /* Only an inline accept loop returns, once the server is closed. */
    if (pool) {
        fr_scheduler_run(pool); /* Finish queued answers, then stop. */
        fr_scheduler_destroy(pool);
    }
}

void fr_http_serve_forever(int64_t server) {
    fr_http_server_state_t *srv = fr_http_state(server);
    if (!srv || !srv->response) return;
    serve_loop(&(http_worker_ctx_t){(int)server, srv, NULL, 0});
}

void fr_http_serve_mt(int64_t server, int64_t threads) {
    fr_http_serve_workers(server, threads, 0, 0);
}

void fr_http_serve_hybrid(int64_t server, int64_t threads) {
    int pool = threads > 0 ? (int)threads : fr_http_default_cpu_count();
    fr_http_serve_workers(server, 0, pool, 0);
}

int fr_http_has_sendfile(void) {
#if defined(FORGE_OS_LINUX)
    return 1;
#else
    return 0;
#endif
}

int fr_http_has_uring(void) {
#if defined(FORGE_HAS_IO_URING)
    return 1;
#else
    return 0;
#endif
}

int fr_http_has_tls(void) {
#if defined(FORGE_HAS_TLS)
    return 1;
#else
    return 0;
#endif
}
