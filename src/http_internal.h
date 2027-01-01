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

typedef struct fr_http_response fr_http_response_t;
/* fields holds extra header lines, each ending in CRLF. NULL if out of memory. */
fr_http_response_t *fr_http_response_new(const char *fields, const char *body);

typedef struct fr_http_server_state {
    int64_t port;
    fr_http_response_t *response;
    /* Chooses a response from a complete head; NULL drops the client. */
    fr_http_response_t *(*route)(const char *head, size_t len);
    void *tls_ctx;
} fr_http_server_state_t;

#define FR_HTTP_MAX_BODY ((size_t)8 * 1024 * 1024)

/* Monotonic milliseconds. */
int64_t fr_http_ms(void);

/* A client request ready to send, body included. text is malloc'd. */
typedef struct {
    char host[256]; /* Name or address, without the brackets of an IPv6 address. */
    int port, tls;
    int address; /* host is an address, not a name. */
    int head;    /* HEAD: the response has no body whatever its fields say. */
    char *text;
    size_t length;
} fr_http_client_request_t;

typedef struct {
    int code; /* FR_HTTP_*, 0 for none. */
    int system_error; /* Explains message further unless 0. */
    char message[256];
} fr_http_client_error_t;

/* Each header is one "Name: value" line. Returns 1, or 0 with *error set. */
int fr_http_client_prepare(const char *method, const char *url, const char *const *headers,
                           int64_t header_count, const char *body, fr_http_client_request_t *request,
                           fr_http_client_error_t *error);

/* A response as it arrives. Start from zero, with head copied from the request.
 * Append received bytes to data[0..used) and call fr_http_client_feed after each
 * append, once more with ended set at end of stream. It returns 1 once the
 * response is complete, 0 if it needs more, or -1 with *error set. Offsets are
 * into data; a chunked body is decoded in place. */
typedef struct {
    char *data;
    size_t used, capacity;
    int head, status;
    enum { FR_HTTP_AT_HEAD, FR_HTTP_AT_LENGTH, FR_HTTP_AT_CHUNK, FR_HTTP_AT_TRAILER, FR_HTTP_AT_EOF } state;
    size_t start, scanned; /* Current head, and how far its end was searched for. */
    size_t headers, headers_len; /* Field lines, each with its CRLF. */
    size_t body, body_len;
    size_t want; /* Content-Length. */
    size_t next; /* First chunked byte not decoded yet. */
} fr_http_client_response_t;
int fr_http_client_feed(fr_http_client_response_t *response, int ended, fr_http_client_error_t *error);

fr_http_server_state_t *fr_http_state(int64_t server);

const char *find_header_terminator(const char *buf, size_t len, size_t previous_len);
int fr_http_ci_equal(const char *a, const char *b, size_t n);
int fr_http_is_tchar(unsigned char c);
typedef struct {
    const char *name, *value; /* Value without surrounding blanks. */
    size_t name_len, value_len;
} fr_http_field_t;
/* Reads the field line at p, which must end in CRLF before end. Returns the
 * start of the next line, or NULL if the line is malformed. */
const char *fr_http_next_field(const char *p, const char *end, fr_http_field_t *field);
int fr_http_field_is(const fr_http_field_t *field, const char *lowercase_name);
/* Content-Length: 0, -1 if not a plain number, -2 if over FR_HTTP_MAX_BODY. */
int fr_http_field_length(const fr_http_field_t *field, size_t *length);
size_t fr_http_parse_request_line(const char *buf, size_t len, char *method, size_t method_cap,
                                  char *path, size_t path_cap);
/* raw[0..header_len) ends with the blank line "\r\n\r\n". Parses the request
 * line and header fields; *body_len receives Content-Length (0 if absent). */
int fr_http_parse_head(const char *raw, size_t header_len, char *method, size_t method_cap,
                       char *path, size_t path_cap, size_t *body_len);

/* Serves every request with the prepared response or the route's. threads counts
 * accept loops (0: one per CPU). With pool_workers > 0 complete requests are
 * answered on a scheduler pool. */
enum { FR_HTTP_TLS = 1, FR_HTTP_URING = 2 };
void fr_http_serve_workers(int64_t server, int64_t threads, int pool_workers, int flags);

/* Nonblocking TLS. read and write return the bytes transferred, 0 when the
 * socket must first become ready for *events, -1 on failure, or FR_HTTP_ENDED
 * when the peer ended the stream properly. */
#define FR_HTTP_ENDED (-2)
#ifdef FORGE_HAS_TLS
int fr_http_tls_init(void);
#endif
void *fr_http_tls_ctx_ref(void *ctx);
void fr_http_tls_ctx_free(void *ctx);
void *fr_http_tls_open(void *ctx, int fd);
ssize_t fr_http_tls_read(void *tls, void *buf, size_t len, short *events);
ssize_t fr_http_tls_write(void *tls, const void *buf, size_t len, short *events);
void fr_http_tls_close(void *tls);
/* Client side of a connected socket. Certificates are checked against the
 * default trust store and host. NULL on failure; close it as above. */
void *fr_http_tls_connect(int fd, const char *host, int address, const char **error);
/* 1 once connected and verified, 0 to wait for *events, or -1 with *error. */
int fr_http_tls_handshake(void *tls, short *events, const char **error);

/* Accepts through io_uring. fd becomes readable once an armed accept is done;
 * accept then behaves like fr_sock_accept_nb. */
typedef struct fr_http_uring fr_http_uring_t;
fr_http_uring_t *fr_http_uring_open(int listener);
int fr_http_uring_fd(const fr_http_uring_t *uring);
int fr_http_uring_arm(fr_http_uring_t *uring);
int fr_http_uring_accept(fr_http_uring_t *uring);
void fr_http_uring_close(fr_http_uring_t *uring);

#endif
