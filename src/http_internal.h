#ifndef FORGE_HTTP_INTERNAL_H
#define FORGE_HTTP_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include "forge/platform.h"

/* Keep standalone stdlib compatible with its older pinned runtime. Matched
 * newer runtime headers/archives opt into affinity-aware automatic sizing. */
static inline int fr_http_default_cpu_count(void) {
#if defined(FORGE_PLATFORM_HAS_AVAILABLE_CPU_COUNT)
    return fr_platform_available_cpu_count();
#else
    return fr_platform_cpu_count();
#endif
}

typedef struct fr_http_server_state {
    int64_t listen_sock;
    int64_t port;
    char *cached_resp;
    size_t cached_len;
    int sendfile_fd;
    size_t sendfile_len;
    void *tls_ctx;
} fr_http_server_state_t;

typedef struct {
    char host[16]; /* fr_tcp_connect accepts an IPv4 address. */
    int port;
    char *header;
    size_t header_len;
    size_t body_len;
} fr_http_client_request_t;

int fr_http_client_prepare(const char *url, const char *body, fr_http_client_request_t *request);

fr_http_server_state_t *fr_http_state(int64_t server);

size_t fr_http_parse_request_line(const char *buf, size_t len, char *method, size_t method_cap,
                                  char *path, size_t path_cap);
/* raw[0..header_len) ends with the blank line "\r\n\r\n". Parses the request
 * line and header fields; *body_len receives Content-Length (0 if absent). */
int fr_http_parse_head(const char *raw, size_t header_len, char *method, size_t method_cap,
                       char *path, size_t path_cap, size_t *body_len);

int fr_http_discard_headers(int client);
int fr_http_send_prepared(int client, fr_http_server_state_t *srv);
int fr_http_accept_nb(int listen_fd);
void fr_http_tune_server(void);
void fr_http_epoll_event_loop(int listen_fd, fr_http_server_state_t *srv);
void fr_http_spawn_workers(int64_t server, fr_http_server_state_t *srv, int threads,
                           void (*loop_fn)(int listen_fd, fr_http_server_state_t *srv));

#endif
