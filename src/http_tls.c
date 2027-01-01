#include "forge/http.h"
#include "http_internal.h"
#include "forge/platform.h"

#if defined(FORGE_HAS_TLS)

#include <limits.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <string.h>

/* OpenSSL's own socket BIO writes without MSG_NOSIGNAL, so a departed peer
 * would raise SIGPIPE. */
static BIO_METHOD *socket_io;

static int bio_result(BIO *bio, ssize_t n) {
    BIO_clear_retry_flags(bio);
    if (n < 0 && fr_sock_would_block(fr_sock_err())) BIO_set_retry_read(bio);
    return (int)n;
}
static int bio_read(BIO *bio, char *buf, int len) {
    return bio_result(bio, fr_sock_recv((int)(intptr_t)BIO_get_data(bio), buf, (size_t)len));
}
static int bio_write(BIO *bio, const char *buf, int len) {
    int n = bio_result(bio, fr_sock_send((int)(intptr_t)BIO_get_data(bio), buf, (size_t)len));
    if (BIO_should_retry(bio)) {
        BIO_clear_retry_flags(bio);
        BIO_set_retry_write(bio);
    }
    return n;
}
static long bio_ctrl(BIO *bio, int command, long number, void *pointer) {
    (void)bio; (void)number; (void)pointer;
    return command == BIO_CTRL_FLUSH;
}

static void tls_setup(void) {
    if (OPENSSL_init_ssl(0, NULL) != 1) return;
    BIO_METHOD *method = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "forge socket");
    if (!method) return;
    if (!BIO_meth_set_read(method, bio_read) || !BIO_meth_set_write(method, bio_write) ||
        !BIO_meth_set_ctrl(method, bio_ctrl)) {
        BIO_meth_free(method);
        return;
    }
    socket_io = method;
}

#if defined(FORGE_OS_WINDOWS)
static INIT_ONCE tls_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK tls_init(PINIT_ONCE once, PVOID arg, PVOID *context) {
    (void)once; (void)arg; (void)context;
    tls_setup();
    return TRUE;
}
#define tls_init_once() InitOnceExecuteOnce(&tls_once, tls_init, NULL, NULL)
#else
#include <poll.h>
#include <pthread.h>
static pthread_once_t tls_once = PTHREAD_ONCE_INIT;
#define tls_init_once() pthread_once(&tls_once, tls_setup)
#endif

int fr_http_tls_init(void) {
    tls_init_once();
    return socket_io != NULL;
}

static SSL_CTX *tls_context(const char *cert, const char *key) {
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) return NULL;
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_mode(ctx, SSL_MODE_AUTO_RETRY | SSL_MODE_ENABLE_PARTIAL_WRITE |
                          SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION | SSL_OP_SINGLE_ECDH_USE | SSL_OP_SINGLE_DH_USE);
#if defined(TLS1_3_VERSION)
    SSL_CTX_set_num_tickets(ctx, 0);
    SSL_CTX_set_ciphersuites(ctx, "TLS_AES_128_GCM_SHA256:TLS_AES_256_GCM_SHA384");
#endif
    SSL_CTX_set_cipher_list(ctx, "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256");
    if (SSL_CTX_use_certificate_file(ctx, cert, SSL_FILETYPE_PEM) == 1 &&
        SSL_CTX_use_PrivateKey_file(ctx, key, SSL_FILETYPE_PEM) == 1 &&
        SSL_CTX_check_private_key(ctx) == 1) return ctx;
    SSL_CTX_free(ctx);
    return NULL;
}

int64_t fr_http_listen_tls(int64_t port, const char *cert, const char *key) {
    if (!cert || !key || !fr_http_tls_init()) return -1;
    SSL_CTX *ctx = tls_context(cert, key);
    if (!ctx) return -1;
    int64_t sock = fr_http_listen(port);
    fr_http_server_state_t *srv = fr_http_state(sock);
    if (!srv) {
        SSL_CTX_free(ctx);
        return -1;
    }
    srv->tls_ctx = ctx; /* Freed by fr_http_server_close. */
    return sock;
}

void *fr_http_tls_ctx_ref(void *ctx) {
    return ctx && SSL_CTX_up_ref(ctx) == 1 ? ctx : NULL;
}

void fr_http_tls_ctx_free(void *ctx) {
    SSL_CTX_free(ctx);
}

static SSL *tls_new(SSL_CTX *ctx, int fd) {
    SSL *ssl = SSL_new(ctx);
    BIO *bio = ssl ? BIO_new(socket_io) : NULL;
    if (!bio) {
        SSL_free(ssl);
        return NULL;
    }
    BIO_set_data(bio, (void *)(intptr_t)fd);
    BIO_set_init(bio, 1);
    SSL_set_bio(ssl, bio, bio);
    fr_sock_set_tcp_nodelay(fd);
    return ssl;
}

void *fr_http_tls_open(void *ctx, int fd) {
    SSL *ssl = tls_new(ctx, fd);
    if (ssl) SSL_set_accept_state(ssl); /* The first read performs the handshake. */
    return ssl;
}

/* As fr_http_tls_read. A stream that stops without close_notify is a failure:
 * the peer may have been cut off. */
static ssize_t tls_result(SSL *ssl, int n, short *events) {
    if (n > 0) return n;
    int err = SSL_get_error(ssl, n);
    if (err == SSL_ERROR_ZERO_RETURN) return FR_HTTP_ENDED;
    if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) return -1;
    *events = err == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT;
    return 0;
}

ssize_t fr_http_tls_read(void *tls, void *buf, size_t len, short *events) {
    ERR_clear_error();
    *events = POLLIN;
    return tls_result(tls, SSL_read(tls, buf, len > INT_MAX ? INT_MAX : (int)len), events);
}

ssize_t fr_http_tls_write(void *tls, const void *buf, size_t len, short *events) {
    /* SSL_write takes one record at a time: continue until the socket is full. */
    size_t sent = 0;
    while (sent < len) {
        size_t left = len - sent;
        ERR_clear_error();
        ssize_t n = tls_result(tls, SSL_write(tls, (const char *)buf + sent, left > INT_MAX ? INT_MAX : (int)left), events);
        if (n <= 0) return sent ? (ssize_t)sent : n;
        sent += (size_t)n;
    }
    return (ssize_t)sent;
}

void fr_http_tls_close(void *tls) {
    SSL_set_shutdown(tls, SSL_SENT_SHUTDOWN | SSL_RECEIVED_SHUTDOWN);
    SSL_free(tls);
}

/* Sets the identity the certificate must carry. Subject common names and
 * wildcards such as f*.example do not count. */
static int tls_expect(SSL *ssl, const char *host, int address) {
    if (address) return X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), host) == 1;
    char name[256];
    size_t len = strlen(host);
    if (len && host[len - 1] == '.') len--; /* Neither SNI nor certificates have the root dot. */
    if (!len || len >= sizeof(name)) return 0;
    memcpy(name, host, len);
    name[len] = '\0';
    SSL_set_hostflags(ssl, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS | X509_CHECK_FLAG_NEVER_CHECK_SUBJECT);
    return SSL_set1_host(ssl, name) == 1 && SSL_set_tlsext_host_name(ssl, name) == 1;
}

void *fr_http_tls_connect(int fd, const char *host, int address, const char **error) {
    *error = "TLS setup failed";
    if (!fr_http_tls_init()) return NULL;
    /* ponytail: reads the trust store for every request; share the context if
     * that ever shows up next to the handshake. */
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return NULL;
    SSL *ssl = NULL;
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    if (SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) == 1 &&
        SSL_CTX_set_default_verify_paths(ctx) == 1) ssl = tls_new(ctx, fd);
    SSL_CTX_free(ctx); /* The connection holds its own reference. */
    if (ssl && !tls_expect(ssl, host, address)) {
        SSL_free(ssl);
        ssl = NULL;
    }
    if (ssl) SSL_set_connect_state(ssl);
    return ssl;
}

int fr_http_tls_handshake(void *tls, short *events, const char **error) {
    ERR_clear_error();
    ssize_t n = tls_result(tls, SSL_do_handshake(tls), events);
    if (n >= 0) return n > 0;
    long verified = SSL_get_verify_result(tls);
    const char *reason = verified == X509_V_OK ? ERR_reason_error_string(ERR_peek_error())
                                               : X509_verify_cert_error_string(verified);
    *error = reason ? reason : "connection closed";
    return -1;
}

void fr_http_serve_tls_mt(int64_t server, int64_t threads) {
    fr_http_server_state_t *srv = fr_http_state(server);
    if (!srv || !srv->tls_ctx) return;
    int pool = (int)threads;
    if (threads <= 0) {
        pool = fr_http_default_cpu_count() * 4;
        if (pool < 32) pool = 32;
        if (pool > 256) pool = 256;
    }
    fr_http_serve_workers(server, threads, pool, FR_HTTP_TLS);
}

#else

int64_t fr_http_listen_tls(int64_t port, const char *cert, const char *key) {
    (void)port;
    (void)cert;
    (void)key;
    return -1;
}

void fr_http_serve_tls_mt(int64_t server, int64_t threads) {
    (void)server;
    (void)threads;
}

/* No context exists without OpenSSL, so the rest is never reached. */
void *fr_http_tls_ctx_ref(void *ctx) { (void)ctx; return NULL; }
void fr_http_tls_ctx_free(void *ctx) { (void)ctx; }
void *fr_http_tls_open(void *ctx, int fd) { (void)ctx; (void)fd; return NULL; }
ssize_t fr_http_tls_read(void *tls, void *buf, size_t len, short *events) {
    (void)tls; (void)buf; (void)len; (void)events;
    return -1;
}
ssize_t fr_http_tls_write(void *tls, const void *buf, size_t len, short *events) {
    (void)tls; (void)buf; (void)len; (void)events;
    return -1;
}
void fr_http_tls_close(void *tls) { (void)tls; }
void *fr_http_tls_connect(int fd, const char *host, int address, const char **error) {
    (void)fd; (void)host; (void)address;
    *error = "TLS is not available in this build";
    return NULL;
}
int fr_http_tls_handshake(void *tls, short *events, const char **error) {
    (void)tls; (void)events; (void)error;
    return -1;
}

#endif
