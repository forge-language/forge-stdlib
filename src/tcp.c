#include "forge/tcp.h"
#include "text_buffer.h"
#include "forge/platform.h"
#include "sockets.h"
#include "error_util.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define TCP_RECV_LIMIT ((size_t)8 * 1024 * 1024)

#if !defined(FORGE_OS_WINDOWS)
#ifndef SO_REUSEPORT
#define SO_REUSEPORT 15
#endif
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

void fr_net_init(void) {
    fr_platform_init();
}

static int set_reuseaddr(fr_socket_t fd) {
    int yes = 1;
#if defined(FORGE_OS_WINDOWS)
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof(yes));
#else
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#endif
}

static int set_reuseport(fr_socket_t fd) {
#if defined(FORGE_OS_LINUX) || defined(FORGE_OS_MACOS)
    int yes = 1;
    return setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &yes, sizeof(yes));
#else
    (void)fd;
    return 0;
#endif
}

static void tune_listen_socket(fr_socket_t fd) {
#if defined(FORGE_OS_LINUX) || defined(FORGE_OS_MACOS)
    int buf = 65536;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
#endif
}

static int64_t tcp_listen_common(int64_t port, int reuseport) {
    if (!bind_port_valid(port)) return -1;
    fr_platform_init();
    fr_socket_t fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == FR_SOCK_INVALID) return -1;
    set_reuseaddr(fd);
    if (reuseport) set_reuseport(fd);
    tune_listen_socket(fd);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { fr_sock_close(fd); return -1; }
    if (listen(fd, 8192) < 0) { fr_sock_close(fd); return -1; }
    return socket_opened(fd, SOCKET_LISTENER);
}

int64_t fr_tcp_listen(int64_t port) {
    return tcp_listen_common(port, 0);
}

int64_t fr_tcp_listen_reuseport(int64_t port) {
    return tcp_listen_common(port, 1);
}

int64_t fr_tcp_adopt(int64_t fd, int64_t kind) {
    if (fd < 0 || fd > INT_MAX || (kind != FR_TCP_STREAM && kind != FR_TCP_LISTENER)) return -1;
    fr_platform_init();
    int type = 0, listening = 0;
    socklen_t type_len = sizeof(type), listening_len = sizeof(listening);
    if (getsockopt((fr_socket_t)fd, SOL_SOCKET, SO_TYPE, (void *)&type, &type_len) ||
        type != SOCK_STREAM) return -1;
    /* Not every system can report this; the caller's word stands there. */
    if (!getsockopt((fr_socket_t)fd, SOL_SOCKET, SO_ACCEPTCONN, (void *)&listening, &listening_len) &&
        (listening != 0) != (kind == FR_TCP_LISTENER)) return -1;
    return fr_socket_adopt(fd, (int)kind) ? -1 : fd;
}

int64_t fr_tcp_accept(int64_t sock) {
    if (!fr_socket_is(sock, SOCKET_LISTENER)) return -1;
    fr_socket_t client = accept((fr_socket_t)sock, NULL, NULL);
    if (client == FR_SOCK_INVALID) return -1;
    fr_sock_set_tcp_nodelay(client);
    return socket_opened(client, SOCKET_STREAM);
}

int64_t fr_tcp_connect(const char *host, int64_t port) {
    if (!host || !peer_port_valid(port)) return -1;
    fr_platform_init();
    fr_socket_t fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == FR_SOCK_INVALID) return -1;
    fr_sock_set_tcp_nodelay(fd);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) <= 0) {
        fr_sock_close(fd);
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fr_sock_close(fd);
        return -1;
    }
    return socket_opened(fd, SOCKET_STREAM);
}

int64_t fr_tcp_send(int64_t sock, const char *data) {
    if (!data || !fr_socket_is(sock, SOCKET_STREAM)) return -1;
    size_t total = strlen(data);
    ssize_t sent = fr_sock_send(sock, data, total);
    return sent < 0 ? -1 : (int64_t)sent;
}

char *fr_tcp_recv(int64_t sock) {
    if (!fr_socket_is(sock, SOCKET_STREAM)) return NULL;
    size_t cap = 4096, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return NULL;
    for (;;) {
        if (!text_reserve(&buf, &cap, len, 1)) { free(buf); return NULL; }
        /* One byte past the limit is enough to detect an oversized stream. */
        size_t room = cap - len - 1;
        if (room > TCP_RECV_LIMIT + 1 - len) room = TCP_RECV_LIMIT + 1 - len;
        ssize_t n = fr_sock_recv(sock, buf + len, room);
        if (n < 0) { free(buf); return NULL; }
        if (n == 0) break;
        len += (size_t)n;
        if (len > TCP_RECV_LIMIT) { free(buf); return NULL; }
    }
    buf[len] = '\0';
    return buf;
}

char *fr_tcp_recv_text(int64_t sock) {
    return text_to_arena(fr_tcp_recv(sock));
}

char *fr_tcp_recv_some(int64_t sock, int64_t max_bytes) {
    if (max_bytes <= 0 || !fr_socket_is(sock, SOCKET_STREAM)) return NULL;
    size_t max = (uint64_t)max_bytes < TCP_RECV_LIMIT ? (size_t)max_bytes : TCP_RECV_LIMIT;
    /* Receive outside the arena so it only retains the bytes that arrived. */
    char *buf = (char *)malloc(max + 1);
    if (!buf) return NULL;
    ssize_t n = fr_sock_recv(sock, buf, max);
    /* Text cannot carry NUL, and a shortened chunk would pass for data or EOF. */
    if (n < 0 || memchr(buf, '\0', (size_t)n)) { free(buf); return NULL; }
    buf[n] = '\0';
    return text_to_arena(buf);
}

void fr_tcp_close(int64_t sock) {
    if (fr_socket_remove(sock, SOCKET_STREAM | SOCKET_LISTENER)) fr_sock_close((int)sock);
}

int fr_tcp_try_listen(int64_t port, int64_t *out, int64_t *err_code, const char **err_msg) {
    if (!bind_port_valid(port)) { fr_set_err(err_code, err_msg, EINVAL, "invalid port"); return 0; }
    fr_platform_init();
    fr_socket_t fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == FR_SOCK_INVALID) { fr_set_err(err_code, err_msg, fr_sock_err(), NULL); return 0; }
    set_reuseaddr(fd);
    tune_listen_socket(fd);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int e = fr_sock_err();
        fr_sock_close(fd);
        fr_set_err(err_code, err_msg, e, NULL);
        return 0;
    }
    if (listen(fd, 8192) < 0) {
        int e = fr_sock_err();
        fr_sock_close(fd);
        fr_set_err(err_code, err_msg, e, NULL);
        return 0;
    }
    int64_t sock = socket_opened(fd, SOCKET_LISTENER);
    if (sock < 0) { fr_set_err(err_code, err_msg, ENOMEM, "out of memory"); return 0; }
    if (out) *out = sock;
    return 1;
}

int fr_tcp_try_connect(const char *host, int64_t port, int64_t *out, int64_t *err_code, const char **err_msg) {
    if (!host || !peer_port_valid(port)) { fr_set_err(err_code, err_msg, EINVAL, "invalid host or port"); return 0; }
    fr_platform_init();
    fr_socket_t fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == FR_SOCK_INVALID) { fr_set_err(err_code, err_msg, fr_sock_err(), NULL); return 0; }
    fr_sock_set_tcp_nodelay(fd);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) <= 0) {
        fr_sock_close(fd);
        fr_set_err(err_code, err_msg, EINVAL, "invalid address");
        return 0;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int e = fr_sock_err();
        fr_sock_close(fd);
        fr_set_err(err_code, err_msg, e, NULL);
        return 0;
    }
    int64_t sock = socket_opened(fd, SOCKET_STREAM);
    if (sock < 0) { fr_set_err(err_code, err_msg, ENOMEM, "out of memory"); return 0; }
    if (out) *out = sock;
    return 1;
}

int fr_tcp_try_send(int64_t sock, const char *data, int64_t *out, int64_t *err_code, const char **err_msg) {
    if (!data) { fr_set_err(err_code, err_msg, EINVAL, "invalid data"); return 0; }
    if (!fr_socket_is(sock, SOCKET_STREAM)) { fr_set_err(err_code, err_msg, EBADF, "invalid socket"); return 0; }
    size_t total = strlen(data), sent = 0;
    while (sent < total) {
        ssize_t n = fr_sock_send((int)sock, data + sent, total - sent);
        if (n < 0) {
            int e = fr_sock_err();
#if !defined(FORGE_OS_WINDOWS)
            if (e == EINTR) continue;
#endif
            fr_set_err(err_code, err_msg, e ? e : EIO, NULL);
            return 0;
        }
        if (n == 0) {
            fr_set_err(err_code, err_msg, EPIPE, "partial send");
            return 0;
        }
        sent += (size_t)n;
    }
    if (out) *out = (int64_t)sent;
    return 1;
}

int fr_tcp_try_recv(int64_t sock, const char **out, int64_t *err_code, const char **err_msg) {
    if (!fr_socket_is(sock, SOCKET_STREAM)) { fr_set_err(err_code, err_msg, EBADF, "invalid socket"); return 0; }
    size_t cap = 4096, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) { fr_set_err(err_code, err_msg, ENOMEM, "out of memory"); return 0; }
    for (;;) {
        if (!text_reserve(&buf, &cap, len, 1)) {
            free(buf);
            fr_set_err(err_code, err_msg, ENOMEM, "out of memory");
            return 0;
        }
        size_t room = cap - len - 1;
        if (room > TCP_RECV_LIMIT + 1 - len) room = TCP_RECV_LIMIT + 1 - len;
        ssize_t n = fr_sock_recv((int)sock, buf + len, room);
        if (n < 0) {
            int e = fr_sock_err();
#if !defined(FORGE_OS_WINDOWS)
            if (e == EINTR) continue;
#endif
            free(buf);
            fr_set_err(err_code, err_msg, e ? e : EIO, NULL);
            return 0;
        }
        if (n == 0) break;
        len += (size_t)n;
        if (len > TCP_RECV_LIMIT) {
            free(buf);
            fr_set_err(err_code, err_msg, EFBIG, "stream exceeds 8 MiB limit");
            return 0;
        }
    }
    buf[len] = '\0';
    char *arena = text_to_arena(buf);
    if (!arena) { fr_set_err(err_code, err_msg, ENOMEM, "out of memory"); return 0; }
    if (out) *out = arena;
    return 1;
}
