#ifndef FORGE_TCP_H
#define FORGE_TCP_H

#include <stdint.h>

/* Sockets are integers, but every call takes only a socket that this library
 * opened, or a caller adopted, as the kind the call expects; otherwise it
 * returns its usual failure value and leaves the descriptor alone. Listen and
 * bind take ports 0..65535, connect and send 1..65535. */
int64_t fr_tcp_listen(int64_t port);
int64_t fr_tcp_listen_reuseport(int64_t port);
int64_t fr_tcp_accept(int64_t sock);
enum { FR_TCP_STREAM = 1, FR_TCP_LISTENER = 2 };
/* Lets the calls here use a stream socket opened elsewhere, and fr_http_accept a
 * listener. Returns fd, or -1 if the socket does not match kind or is already in
 * use as another one. The library owns it from then on: close it with
 * fr_tcp_close, or fr_http_server_close once fr_http_accept has taken it. */
int64_t fr_tcp_adopt(int64_t fd, int64_t kind);
int64_t fr_tcp_connect(const char *host, int64_t port);
int64_t fr_tcp_send(int64_t sock, const char *data);
/* Reads until EOF; the caller frees the result. NULL on error or when the
 * stream exceeds 8 MiB. */
char *fr_tcp_recv(int64_t sock);
/* Same, but owned by the current arena until it is reset or destroyed. */
char *fr_tcp_recv_text(int64_t sock);
/* One receive of at most max_bytes (clamped to 8 MiB), arena-owned. Empty on
 * EOF only. NULL on error, max_bytes <= 0, or a chunk containing NUL; that
 * whole chunk is consumed. */
char *fr_tcp_recv_some(int64_t sock, int64_t max_bytes);
void fr_tcp_close(int64_t sock);
void fr_net_init(void);

int fr_tcp_try_connect(const char *host, int64_t port, int64_t *out, int64_t *err_code, const char **err_msg);
int fr_tcp_try_listen(int64_t port, int64_t *out, int64_t *err_code, const char **err_msg);
int fr_tcp_try_send(int64_t sock, const char *data, int64_t *out, int64_t *err_code, const char **err_msg);
int fr_tcp_try_recv(int64_t sock, const char **out, int64_t *err_code, const char **err_msg);

#endif
