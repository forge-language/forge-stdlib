#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "forge/http.h"
#include "http_internal.h"
#include "text_buffer.h"
#include "forge/tcp.h"
#include "forge/platform.h"
#include "forge/thread.h"
#include "forge_runtime.h"
#include "forge/arena.h"
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(FORGE_OS_WINDOWS)
#include <io.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <strings.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#if defined(FORGE_OS_LINUX)
#include <sys/epoll.h>
#include <sys/sendfile.h>
#include <sys/mman.h>
#include <unistd.h>
#elif defined(FORGE_OS_MACOS)
#include <sys/event.h>
#include <unistd.h>
#endif

#define HTTP_ACCEPT_BURST 256
#define HTTP_NATIVE_QUEUE_HIGH_WATER 2048
#define FR_HTTP_MAX_REQS 4096
#define FR_HTTP_MAX_SERVERS 256
#define FR_HTTP_MAX_BODY (8 * 1024 * 1024)
/* Idle-read timeout applied to accepted request sockets (SO_RCVTIMEO), matching
 * the convention used by serve_client/http_routing/http_tls/http_uring: a client
 * that stops sending mid-request (Slowloris) gets its recv() unblocked and the
 * connection torn down instead of tying up a coroutine/worker forever. */
#define HTTP_IO_TIMEOUT_MS 5000

typedef struct {
    int64_t sock;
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
    if (server < 0 || server >= FR_HTTP_MAX_SERVERS) return NULL;
    return &g_servers[server];
}

/* Find the first "\r\n\r\n" occurring anywhere in buf[0..len). Unlike checking
 * only the tail of the most recently read chunk, this correctly detects the
 * terminator even when a single recv() returned the end of the headers AND
 * some/all of the body in the same call (the common case for real clients). */
static const char *find_header_terminator(const char *buf, size_t len, size_t previous_len) {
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

/* Reads into buf until the header terminator is found anywhere in the
 * accumulated data. On success, *out_total_len is the number of bytes read so
 * far (headers plus any body bytes that arrived in the same recv()s) and
 * *out_header_len is the offset of the first byte after "\r\n\r\n" — i.e. where
 * the body (if any already buffered) begins. */
static int recv_until_headers(int fd, char *buf, size_t cap,
                              size_t *out_total_len, size_t *out_header_len) {
    size_t len = 0;
    while (len + 1 < cap) {
        ssize_t n = fr_sock_recv(fd, buf + len, cap - len - 1);
        if (n < 0) return -1;
        if (n == 0) break;
        len += (size_t)n;
        buf[len] = '\0';
        const char *term = find_header_terminator(buf, len, len - (size_t)n);
        if (term) {
            *out_total_len = len;
            *out_header_len = (size_t)(term - buf) + 4;
            return 0;
        }
    }
    return -1;
}

static int tcp_send_all(fr_socket_t fd, const void *data, size_t len) {
    const char *p = data;
    while (len) {
#if defined(FORGE_OS_WINDOWS)
        int n = send(fd, p, len > INT_MAX ? INT_MAX : (int)len, 0);
        if (n < 0 && WSAGetLastError() == WSAEINTR) continue;
#else
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
#endif
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int fr_http_discard_headers(int client) {
    /* 8KB, matching common server defaults (e.g. nginx's
     * large_client_header_buffers) -- 512 bytes is too small for real
     * browser requests once cookies/User-Agent/Accept-* headers are
     * included, causing them to be truncated/rejected. Stack-allocated to
     * match the convention already used by fr_http_accept's read buffer. */
    char buf[8192];
    size_t len = 0;
    while (len + 1 < sizeof(buf)) {
        ssize_t n = fr_sock_recv(client, buf + len, sizeof(buf) - len - 1);
        if (n < 0) {
#if !defined(FORGE_OS_WINDOWS)
            if (errno == EINTR) continue;
#endif
            return -1;
        }
        if (n == 0) return -1;
        len += (size_t)n;
        buf[len] = '\0';
        if (find_header_terminator(buf, len, len - (size_t)n)) {
            return 0;
        }
    }
    return -1;
}

int fr_http_send_prepared(int client, fr_http_server_state_t *srv) {
    if (!srv || !srv->cached_resp || srv->cached_len == 0) return -1;
#if defined(FORGE_OS_LINUX)
    if (srv->sendfile_fd >= 0 && srv->sendfile_len > 0) {
        off_t offset = 0;
        int would_block_retries = 0;
        while ((size_t)offset < srv->sendfile_len) {
            ssize_t n = sendfile(client, srv->sendfile_fd, &offset,
                                 srv->sendfile_len - (size_t)offset);
            if (n > 0) {
                would_block_retries = 0;
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && fr_sock_would_block(errno)) {
                if (++would_block_retries >= 100000) return -1;
                fr_platform_sleep_us(50);
                continue;
            }
            return -1;
        }
        return 0;
    }
#endif
    return tcp_send_all(client, srv->cached_resp, srv->cached_len);
}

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

int fr_http_client_prepare(const char *url, const char *body, fr_http_client_request_t *r) {
    if (!url || !r) return 0;
#ifdef FORGE_OS_WINDOWS
    if (_strnicmp(url, "http://", 7) == 0) url += 7;
#else
    if (strncasecmp(url, "http://", 7) == 0) url += 7;
#endif
    const char *target = url + strcspn(url, "/?#");
    const char *end = target + strcspn(target, "#");
    size_t authority_len = (size_t)(target - url), target_len = (size_t)(end - target);
    if (authority_len > INT_MAX || target_len > INT_MAX || !valid_request_target(target, end)) return 0;
    const char *colon = memchr(url, ':', authority_len);
    size_t host_len = (size_t)((colon ? colon : target) - url);
    if (host_len == 0 || host_len >= sizeof(r->host)) return 0;
    memcpy(r->host, url, host_len);
    r->host[host_len] = '\0';
    struct in_addr addr;
    if (inet_pton(AF_INET, r->host, &addr) != 1) return 0;

    r->port = 80;
    if (colon) {
        int port = 0;
        for (const char *p = colon + 1; p < target; ++p) {
            if (*p < '0' || *p > '9') return 0;
            port = port * 10 + (*p - '0');
            if (port > 65535) return 0;
        }
        if (!port) return 0;
        r->port = port;
    }
    r->body_len = body ? strlen(body) : 0;
    char length_field[32 + sizeof(size_t) * 3] = "";
    if (body) {
        int n = snprintf(length_field, sizeof(length_field), "Content-Length: %zu\r\n", r->body_len);
        if (n < 0 || (size_t)n >= sizeof(length_field)) return 0;
    }
    size_t capacity;
    if (!text_size((size_t)(end - url), sizeof(length_field) +
                   sizeof("POST / HTTP/1.1\r\nHost: \r\nConnection: close\r\n\r\n"), &capacity)) return 0;
    char *header = malloc(capacity);
    if (!header) return 0;
    int n = snprintf(header, capacity, "%s %s%.*s HTTP/1.1\r\nHost: %.*s\r\n%sConnection: close\r\n\r\n",
                     body ? "POST" : "GET", *target == '/' ? "" : "/", (int)target_len, target,
                     (int)authority_len, url, length_field);
    if (n < 0 || (size_t)n >= capacity) { free(header); return 0; }
    r->header = header;
    r->header_len = (size_t)n;
    return 1;
}

static char *http_exchange(const char *url, const char *body) {
    fr_http_client_request_t r;
    if (!fr_http_client_prepare(url, body, &r)) return NULL;
    int64_t sock = fr_tcp_connect(r.host, r.port);
    if (sock < 0) { free(r.header); return NULL; }

    int sent = tcp_send_all((fr_socket_t)sock, r.header, r.header_len);
    free(r.header);
    if (sent == 0 && r.body_len) sent = tcp_send_all((fr_socket_t)sock, body, r.body_len);
    char *resp = sent == 0 ? fr_tcp_recv(sock) : NULL;
    fr_tcp_close(sock);
    if (resp) {
        char *start = strstr(resp, "\r\n\r\n");
        if (start) memmove(resp, start + 4, strlen(start + 4) + 1);
    }
    return resp;
}

char *fr_http_get(const char *url) {
    return http_exchange(url, NULL);
}

char *fr_http_post(const char *url, const char *body) {
    return http_exchange(url, body ? body : "");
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
    g_servers[sock].listen_sock = sock;
    g_servers[sock].port = port;
    g_servers[sock].cached_resp = NULL;
    g_servers[sock].cached_len = 0;
    g_servers[sock].sendfile_fd = -1;
    g_servers[sock].sendfile_len = 0;
    g_servers[sock].tls_ctx = NULL;
    return sock;
}

static int header_ci_equal(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return 0;
    }
    return 1;
}

static int is_tchar(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c != '\0' && strchr("!#$%&'*+-.^_`|~", c) != NULL);
}

size_t fr_http_parse_request_line(const char *buf, size_t len, char *method, size_t method_cap,
                                  char *path, size_t path_cap) {
    size_t i = 0;
    while (i < len && is_tchar((unsigned char)buf[i])) i++;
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

static int parse_header_fields(const char *p, const char *end, size_t *out_len) {
    int have_len = 0;
    size_t length = 0;
    while (p < end) {
        const char *eol = memchr(p, '\r', (size_t)(end - p));
        if (!eol || end - eol < 2 || eol[1] != '\n') return -1;

        const char *q = p;
        while (q < eol && is_tchar((unsigned char)*q)) q++;
        if (q == p || q == eol || *q != ':') return -1;
        size_t name_len = (size_t)(q - p);

        const char *v = q + 1;
        if (name_len == 17 && header_ci_equal(p, "transfer-encoding", 17)) return -1;
        if (name_len == 14 && header_ci_equal(p, "content-length", 14)) {
            const char *ve = eol;
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
            size_t n = 0;
            if (v == ve) return -1;
            for (; v < ve; v++) {
                if (*v < '0' || *v > '9') return -1;
                n = n * 10 + (size_t)(*v - '0');
                if (n > FR_HTTP_MAX_BODY) return -1;
            }
            if (have_len && n != length) return -1;
            have_len = 1;
            length = n;
        } else {
            int invalid = 0;
            for (const char *c = v; c < eol; c++) {
                unsigned char ch = (unsigned char)*c;
                invalid |= (ch < 0x20 && ch != '\t') || ch == 0x7F;
            }
            if (invalid) return -1;
        }
        p = eol + 2;
    }
    *out_len = length;
    return 0;
}

/* raw[0..total_len) holds everything read so far; raw[0..header_len) is the
 * headers (including the trailing "\r\n\r\n"); raw[header_len..total_len) is
 * whatever body bytes already arrived in the same recv()s as the headers. If
 * Content-Length says there is more body than that, the remainder is read
 * from fd (which already has the idle-read timeout set on it). Returns -1,
 * with no arena left allocated, unless the whole request was received. */
int fr_http_parse_head(const char *raw, size_t header_len, char *method, size_t method_cap,
                       char *path, size_t path_cap, size_t *body_len) {
    size_t line_len = fr_http_parse_request_line(raw, header_len, method, method_cap, path, path_cap);
    if (line_len == 0 || parse_header_fields(raw + line_len, raw + header_len - 2, body_len) < 0)
        return -1;
    return 0;
}

static int parse_http_request(int fd, const char *raw, size_t total_len,
                              size_t header_len, fr_http_req_t *req) {
    size_t want = 0;
    if (fr_http_parse_head(raw, header_len, req->method, sizeof(req->method),
                           req->path, sizeof(req->path), &want) < 0)
        return -1;
    if (want == 0) return 0;

    req->arena = fr_arena_create(0);
    char *body = req->arena ? (char *)fr_arena_alloc(req->arena, want + 1, 1) : NULL;
    if (!body) goto fail;

    size_t got = total_len - header_len;
    if (got > want) got = want;
    memcpy(body, raw + header_len, got);
    while (got < want) {
        ssize_t n = fr_sock_recv(fd, body + got, want - got);
        if (n <= 0) goto fail;
        got += (size_t)n;
    }
    body[want] = '\0';
    req->body = body;
    return 0;

fail:
    if (req->arena) fr_arena_destroy(req->arena);
    req->arena = NULL;
    return -1;
}

int64_t fr_http_accept(int64_t server) {
    int64_t client = fr_tcp_accept(server);
    if (client < 0) return -1;
    if (client >= FR_HTTP_MAX_REQS) {
        fr_tcp_close(client);
        return -1;
    }

    if (fr_sock_set_blocking((int)client) != 0 ||
        fr_sock_set_timeout((int)client, HTTP_IO_TIMEOUT_MS) != 0) {
        fr_tcp_close(client);
        return -1;
    }

    char buf[4096];
    size_t total_len = 0, header_len = 0;
    fr_http_req_t req = {0};
    if (recv_until_headers((int)client, buf, sizeof(buf), &total_len, &header_len) < 0 ||
        parse_http_request((int)client, buf, total_len, header_len, &req) < 0) {
        fr_tcp_close(client);
        return -1;
    }

    req.sock = client;
    g_reqs[client] = req;
    return client;
}

const char *fr_http_req_method(int64_t req) {
    if (req < 0 || req >= FR_HTTP_MAX_REQS) return "";
    return g_reqs[req].method;
}

const char *fr_http_req_path(int64_t req) {
    if (req < 0 || req >= FR_HTTP_MAX_REQS) return "";
    return g_reqs[req].path;
}

const char *fr_http_req_body(int64_t req) {
    if (req < 0 || req >= FR_HTTP_MAX_REQS || !g_reqs[req].body) return "";
    return g_reqs[req].body;
}

void fr_http_respond(int64_t req, int64_t status, const char *body) {
    if (req < 0 || req >= FR_HTTP_MAX_REQS) return;
    const char *text = "OK";
    if (status == 404) text = "Not Found";
    else if (status == 500) text = "Internal Server Error";

    size_t blen = body ? strlen(body) : 0;
    char out[576];
    int hlen = snprintf(out, sizeof(out),
                        "HTTP/1.1 %lld %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                        (long long)status, text, blen);
    if (hlen < 0 || (size_t)hlen >= sizeof(out)) return;

    if (blen > 0 && (size_t)hlen + blen < sizeof(out)) {
        memcpy(out + hlen, body, blen);
        tcp_send_all((fr_socket_t)g_reqs[req].sock, out, (size_t)hlen + blen);
    } else {
        tcp_send_all((fr_socket_t)g_reqs[req].sock, out, (size_t)hlen);
        if (blen > 0) tcp_send_all((fr_socket_t)g_reqs[req].sock, body, blen);
    }
}

void fr_http_close(int64_t req) {
    if (req < 0 || req >= FR_HTTP_MAX_REQS) return;
    /* Destroy this request's own arena (if one was created) instead of
     * resetting a shared thread-local arena: other requests may be
     * concurrently live on the same OS thread (M:N coroutine scheduler),
     * and resetting a shared arena here would silently corrupt their
     * still-in-use body pointers. */
    if (g_reqs[req].arena) {
        fr_arena_destroy(g_reqs[req].arena);
        g_reqs[req].arena = NULL;
    }
    int64_t sock = g_reqs[req].sock;
    g_reqs[req].sock = -1;
    g_reqs[req].body = NULL;
    fr_tcp_close(sock);
}

void fr_http_server_close(int64_t server) {
    if (server >= 0 && server < FR_HTTP_MAX_SERVERS) {
        free(g_servers[server].cached_resp);
        g_servers[server].cached_resp = NULL;
        g_servers[server].cached_len = 0;
        if (g_servers[server].sendfile_fd >= 0) {
#if defined(FORGE_OS_WINDOWS)
            _close(g_servers[server].sendfile_fd);
#else
            close(g_servers[server].sendfile_fd);
#endif
            g_servers[server].sendfile_fd = -1;
            g_servers[server].sendfile_len = 0;
        }
    }
    fr_tcp_close(server);
}

void fr_http_prepare(int64_t server, const char *body) {
    if (server < 0 || server >= FR_HTTP_MAX_SERVERS) return;
    free(g_servers[server].cached_resp);
    g_servers[server].cached_resp = NULL;
    g_servers[server].cached_len = 0;

    size_t blen = body ? strlen(body) : 0;
    size_t cap = 128 + blen;
    char *out = (char *)malloc(cap);
    if (!out) return;
    int n = snprintf(out, cap,
                     "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%.*s",
                     blen, (int)blen, body ? body : "");
    if (n <= 0) { free(out); return; }
    g_servers[server].cached_resp = out;
    g_servers[server].cached_len = (size_t)n;
}

void fr_http_prepare_sendfile(int64_t server, const char *body) {
    fr_http_prepare(server, body);
    if (server < 0 || server >= FR_HTTP_MAX_SERVERS) return;
    fr_http_server_state_t *srv = &g_servers[server];
    if (!srv->cached_resp || srv->cached_len == 0) return;

#if defined(FORGE_OS_LINUX)
    if (srv->sendfile_fd >= 0) {
        close(srv->sendfile_fd);
        srv->sendfile_fd = -1;
        srv->sendfile_len = 0;
    }
    int fd = (int)memfd_create("forge_http_resp", MFD_CLOEXEC);
    if (fd < 0) return;
    ssize_t wrote = 0;
    while ((size_t)wrote < srv->cached_len) {
        ssize_t n = write(fd, srv->cached_resp + wrote, srv->cached_len - (size_t)wrote);
        if (n <= 0) {
            close(fd);
            return;
        }
        wrote += n;
    }
    srv->sendfile_fd = fd;
    srv->sendfile_len = srv->cached_len;
#else
    (void)body;
#endif
}

void fr_http_serve_prepared(int64_t server) {
    if (server < 0 || server >= FR_HTTP_MAX_SERVERS) return;
    fr_http_server_state_t *srv = &g_servers[server];
    if (!srv->cached_resp || srv->cached_len == 0) return;

    int client = (int)fr_tcp_accept(server);
    if (client < 0) return;

    char discard[4096];
    fr_sock_recv(client, discard, sizeof(discard));
    fr_http_send_prepared(client, srv);
    fr_sock_close(client);
}

int fr_http_accept_nb(int listen_fd) {
#if defined(FORGE_OS_LINUX)
    return fr_sock_accept_nb(listen_fd);
#else
    fr_socket_t client = accept((fr_socket_t)listen_fd, NULL, NULL);
    if (client == FR_SOCK_INVALID) return -1;
    fr_sock_set_nonblocking((int)client);
    return (int)client;
#endif
}

static void serve_client(fr_http_server_state_t *srv, int client) {
    if (fr_sock_set_blocking(client) != 0 ||
        fr_sock_set_timeout(client, 5000) != 0) {
        fr_sock_close(client);
        return;
    }
    if (fr_http_discard_headers(client) < 0) {
        fr_sock_close(client);
        return;
    }
    if (fr_http_send_prepared(client, srv) < 0) {
        fr_sock_close(client);
        return;
    }
    fr_sock_close(client);
}

typedef struct {
    int client;
    fr_http_server_state_t *srv;
} http_serve_ctx_t;

static fr_scheduler_t *g_http_sched;

static void http_serve_task(void *arg) {
    http_serve_ctx_t *ctx = (http_serve_ctx_t *)arg;
    if (!ctx) return;
    serve_client(ctx->srv, ctx->client);
    free(ctx);
}

static int http_submit_client(fr_http_server_state_t *srv, int client) {
    if (!g_http_sched) {
        serve_client(srv, client);
        return 0;
    }
    if (fr_sched_pool_queued(g_http_sched) >= HTTP_NATIVE_QUEUE_HIGH_WATER) {
        fr_sock_close(client);
        return -1;
    }

    http_serve_ctx_t *ctx = (http_serve_ctx_t *)malloc(sizeof(http_serve_ctx_t));
    if (!ctx) {
        fr_sock_close(client);
        return -1;
    }
    ctx->client = client;
    ctx->srv = srv;
    if (fr_sched_pool_submit(g_http_sched, http_serve_task, ctx) != 0) {
        free(ctx);
        fr_sock_close(client);
        return -1;
    }
    return 0;
}

static int accept_one_client(int listen_fd) {
    int client = fr_http_accept_nb(listen_fd);
    if (client >= 0) return client;
#if !defined(FORGE_OS_WINDOWS)
    int err = errno;
    if (fr_sock_would_block(err)) return -1;
    if (err == EMFILE || err == ENFILE) {
        fr_platform_sleep_us(1000);
        return -2;
    }
#endif
    return -1;
}

static void accept_clients(int listen_fd, fr_http_server_state_t *srv) {
    for (int burst = 0; burst < HTTP_ACCEPT_BURST; burst++) {
        int client = accept_one_client(listen_fd);
        if (client == -2) break;
        if (client < 0) break;
        http_submit_client(srv, client);
    }
}

void fr_http_tune_server(void) {
    fr_platform_tune_for_server();
}

#if !defined(FORGE_OS_LINUX)
static void drain_accept_queue(int listen_fd, fr_http_server_state_t *srv) {
    accept_clients(listen_fd, srv);
}
#endif

#if defined(FORGE_OS_LINUX)
static void http_serve_event_loop(int listen_fd, fr_http_server_state_t *srv) {
    int epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) return;
    fr_sock_set_nonblocking(listen_fd);
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = listen_fd;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, listen_fd, &ev) < 0) {
        close(epfd);
        return;
    }
    struct epoll_event events[128];
    for (;;) {
        int n = epoll_wait(epfd, events, 128, -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            continue;
        }
        for (int i = 0; i < n; i++) {
            if (events[i].data.fd != listen_fd) continue;
            accept_clients(listen_fd, srv);
        }
    }
}
#elif defined(FORGE_OS_MACOS)
static void http_serve_event_loop(int listen_fd, fr_http_server_state_t *srv) {
    int kq = kqueue();
    if (kq < 0) return;
    fr_sock_set_nonblocking(listen_fd);
    struct kevent change;
    EV_SET(&change, listen_fd, EVFILT_READ, EV_ADD, 0, 0, NULL);
    kevent(kq, &change, 1, NULL, 0, NULL);
    struct kevent events[64];
    for (;;) {
        int n = kevent(kq, NULL, 0, events, 64, NULL);
        if (n < 0) continue;
        for (int i = 0; i < n; i++) {
            if ((int)events[i].ident == listen_fd) drain_accept_queue(listen_fd, srv);
        }
    }
}
#else
static void http_serve_event_loop(int listen_fd, fr_http_server_state_t *srv) {
    fr_sock_set_nonblocking(listen_fd);
    for (;;) drain_accept_queue(listen_fd, srv);
}
#endif

void fr_http_epoll_event_loop(int listen_fd, fr_http_server_state_t *srv) {
    http_serve_event_loop(listen_fd, srv);
}

void fr_http_serve_forever(int64_t server) {
    if (server < 0 || server >= FR_HTTP_MAX_SERVERS) return;
    fr_http_server_state_t *srv = &g_servers[server];
    if (!srv->cached_resp || srv->cached_len == 0) return;
    http_serve_event_loop((int)server, srv);
}

void fr_http_serve_ok(int64_t server, const char *body) {
    if (server < 0 || server >= FR_HTTP_MAX_SERVERS) return;
    fr_http_server_state_t *srv = &g_servers[server];
    if (!srv->cached_resp) fr_http_prepare(server, body);
    fr_http_serve_prepared(server);
}

typedef struct {
    int listen_fd;
    fr_http_server_state_t *srv;
    int worker_id;
    void (*loop_fn)(int listen_fd, fr_http_server_state_t *srv);
} http_worker_ctx_t;

static void *http_worker_main(void *arg) {
    http_worker_ctx_t *ctx = (http_worker_ctx_t *)arg;
    /* Preserve the starting thread's affinity; ordinals are not CPU IDs. */
    ctx->loop_fn(ctx->listen_fd, ctx->srv);
    return NULL;
}

void fr_http_spawn_workers(int64_t server, fr_http_server_state_t *srv, int threads,
                           void (*loop_fn)(int listen_fd, fr_http_server_state_t *srv)) {
    if (!srv || !loop_fn) return;
    fr_http_tune_server();

    int cpus = fr_http_default_cpu_count();
    if (cpus < 1) cpus = 1;
    int accept_workers = (int)(threads > 0 ? threads : cpus);

    if (accept_workers == 1) {
        loop_fn((int)server, srv);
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
        loop_fn((int)server, srv);
        return;
    }

    int started = 0;
    for (int i = 0; i < accept_workers; i++) {
        int64_t fd = i == 0 ? server : fr_tcp_listen_reuseport(srv->port);
        if (fd < 0) {
#if defined(FORGE_OS_LINUX) || defined(FORGE_OS_MACOS)
            fd = server;
#else
            /* The generic accept loop polls; do not multiply idle spinning
             * when this platform cannot provide separate worker listeners. */
            break;
#endif
        }
        ctxs[started].listen_fd = (int)fd;
        ctxs[started].srv = srv;
        ctxs[started].worker_id = started;
        ctxs[started].loop_fn = loop_fn;
        fr_thread_t *tid = NULL;
        if (fr_thread_start(&tid, http_worker_main, &ctxs[started]) != 0) {
            if (fd != server) fr_sock_close((int)fd);
            if (i == 0) {
                free(ctxs);
                loop_fn((int)server, srv);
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

void fr_http_serve_mt(int64_t server, int64_t threads) {
    if (server < 0 || server >= FR_HTTP_MAX_SERVERS) return;
    fr_http_server_state_t *srv = &g_servers[server];
    if (!srv->cached_resp || srv->cached_len == 0) return;
    fr_http_spawn_workers(server, srv, threads, http_serve_event_loop);
}

void fr_http_serve_hybrid(int64_t server, int64_t threads) {
    if (server < 0 || server >= FR_HTTP_MAX_SERVERS) return;
    fr_http_server_state_t *srv = &g_servers[server];
    if (!srv->cached_resp || srv->cached_len == 0) return;

    int cpus = fr_http_default_cpu_count();
    if (cpus < 1) cpus = 1;
    int pool_workers = (int)(threads > 0 ? threads : cpus);

    g_http_sched = fr_scheduler_create(pool_workers);
    if (!g_http_sched) {
        fr_http_serve_mt(server, threads);
        return;
    }
    fr_scheduler_start(g_http_sched);
    fr_http_spawn_workers(server, srv, 0, http_serve_event_loop);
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
