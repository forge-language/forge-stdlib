#ifndef FORGE_HTTP_H
#define FORGE_HTTP_H

#include <stdint.h>

/* HTTP client. url is http:// or https://, with http assumed for none; the host
 * is a name, an IPv4 address or an IPv6 address in brackets. https needs OpenSSL
 * and always verifies the certificate, against OpenSSL's default trust store, and
 * the host. Redirects are returned, not followed. A response may have 8 MiB,
 * status line and headers included. Resolving a name blocks the calling thread
 * (or offload worker for fr_http_exchange_coro) and can outlast a timeout, which
 * is then reported afterwards. */
char *fr_http_get(const char *url);
char *fr_http_post(const char *url, const char *body);
/* fr_http_get/post results are malloc'd (caller frees); *_text results belong to
 * the current arena until it is reset or destroyed. They have no time limit, end
 * at the first NUL and give NULL for any failure, including an incomplete or
 * malformed response. The status is not reported. */
char *fr_http_get_text(const char *url);
char *fr_http_post_text(const char *url, const char *body);

enum {
    FR_HTTP_INVALID = 1,   /* Unusable method, URL, header or timeout. */
    FR_HTTP_RESOLVE = 2,   /* The host name was not found. */
    FR_HTTP_CONNECTION = 3, /* No address accepted, or the connection broke. */
    FR_HTTP_TIMEOUT = 4,
    FR_HTTP_TLS_FAILED = 5, /* Handshake, certificate or host, or no TLS in this build. */
    FR_HTTP_PROTOCOL = 6,  /* Malformed, ambiguous or incomplete response, or a NUL in it. */
    FR_HTTP_TOO_LARGE = 7,
    FR_HTTP_NO_MEMORY = 8
};
/* Sends one request; timeout_ms, at least 1, covers all of it. Each header is a
 * "Name: value" line without line break; Host, Connection, Content-Length and
 * Transfer-Encoding are set here and rejected there. Returns 3 with *out set to
 * the status in decimal, the response's header lines, each ending in CRLF, and
 * the decoded body, all in the current arena; or -1 with a code above and a
 * message. forge/http_client.fg builds http_request on this. */
int64_t fr_http_exchange(const char *method, const char *url, const char *const *headers,
                         int64_t header_count, const char *body, int64_t timeout_ms,
                         const char ***out, int64_t *err_code, const char **err_msg);
struct fr_coro;
int fr_http_exchange_coro(struct fr_coro *coro, const char *method, const char *url,
                          const char *const *headers, int64_t header_count,
                          const char *body, int64_t timeout_ms,
                          const char ***out, int64_t *err_code, const char **err_msg,
                          int64_t *rc);
int64_t fr_http_listen(int64_t port);
/* Also takes a TCP listener, which then belongs to HTTP: close it with
 * fr_http_server_close. */
int64_t fr_http_accept(int64_t server);
int fr_http_accept_coro(struct fr_coro *coro, int64_t server, int64_t *out);
const char *fr_http_req_method(int64_t req);
const char *fr_http_req_path(int64_t req);
const char *fr_http_req_body(int64_t req);
/* Current-arena copies of the borrowed getters above; NULL on allocation failure. */
char *fr_http_req_method_text(int64_t req);
char *fr_http_req_path_text(int64_t req);
char *fr_http_req_body_text(int64_t req);
void fr_http_respond(int64_t req, int64_t status, const char *body);
void fr_http_close(int64_t req);
void fr_http_server_close(int64_t server);
void fr_http_prepare(int64_t server, const char *body);
void fr_http_prepare_sendfile(int64_t server, const char *body);
void fr_http_serve_prepared(int64_t server);
void fr_http_serve_forever(int64_t server);
void fr_http_serve_mt(int64_t server, int64_t threads);
void fr_http_serve_hybrid(int64_t server, int64_t threads);
void fr_http_serve_ok(int64_t server, const char *body);

/* Advanced serve modes (Linux / optional TLS) */
void fr_http_serve_uring(int64_t server, int64_t threads);
int64_t fr_http_listen_tls(int64_t port, const char *cert, const char *key);
void fr_http_serve_tls_mt(int64_t server, int64_t threads);
void fr_http_serve_routing_mt(int64_t port, int64_t threads);

int fr_http_has_sendfile(void);
int fr_http_has_uring(void);
int fr_http_has_tls(void);

#endif
