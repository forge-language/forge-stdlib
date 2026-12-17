#include "../src/http_internal.h"
#include "forge/http.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static void header_is(const char *url, const char *body, int port, const char *expected) {
    fr_http_client_request_t r;
    assert(fr_http_client_prepare(url, body, &r));
    assert(strcmp(r.host, "127.0.0.1") == 0 && r.port == port);
    assert(r.header_len == strlen(expected) && strcmp(r.header, expected) == 0);
    assert(r.body_len == (body ? strlen(body) : 0));
    free(r.header);
}

static void test_headers(void) {
    header_is("http://127.0.0.1", NULL, 80,
              "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    header_is("HTTP://127.0.0.1:8080?name=two%20words#part", NULL, 8080,
              "GET /?name=two%20words HTTP/1.1\r\nHost: 127.0.0.1:8080\r\nConnection: close\r\n\r\n");
    header_is("127.0.0.1:65535/data", "abc", 65535,
              "POST /data HTTP/1.1\r\nHost: 127.0.0.1:65535\r\nContent-Length: 3\r\nConnection: close\r\n\r\n");
    header_is("127.0.0.1:1#section", "", 1,
              "POST / HTTP/1.1\r\nHost: 127.0.0.1:1\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");

    char url[2048] = "http://127.0.0.1/";
    size_t prefix = strlen(url);
    memset(url + prefix, 'a', sizeof(url) - prefix - 1);
    url[sizeof(url) - 1] = '\0';
    fr_http_client_request_t r;
    assert(fr_http_client_prepare(url, NULL, &r));
    size_t path_len = strlen(url + prefix - 1);
    assert(strncmp(r.header, "GET ", 4) == 0);
    assert(strncmp(r.header + 4, url + prefix - 1, path_len) == 0);
    assert(strcmp(r.header + 4 + path_len, " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n") == 0);
    free(r.header);

    const char *invalid[] = {NULL, "", "http://", "http://localhost", "http://127.0.0.256/",
                             "127.0.0.1:", "127.0.0.1:0", "127.0.0.1:65536", "127.0.0.1:http",
                             "https://127.0.0.1/", "127.0.0.1/two words", "127.0.0.1/item%"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i)
        assert(!fr_http_client_prepare(invalid[i], NULL, &r));
}

#ifdef FORGE_TEST_HTTP_TRANSPORT
static char sent[256];
static size_t sent_len, send_limit;
static int connected, received, closed, connect_ok, interrupted;

int64_t __wrap_fr_tcp_connect(const char *host, int64_t port) {
    assert(strcmp(host, "127.0.0.1") == 0 && port == 8000);
    ++connected;
    return connect_ok ? 42 : -1;
}

ssize_t __wrap_send(int fd, const void *data, size_t len, int flags) {
    (void)flags;
    assert(fd == 42 && len > 0);
    if (sent_len && !interrupted) {
        interrupted = 1;
        errno = EINTR;
        return -1;
    }
    if (sent_len == send_limit) { errno = EPIPE; return -1; }
    if (len > 7) len = 7;
    if (len > send_limit - sent_len) len = send_limit - sent_len;
    assert(len <= sizeof(sent) - sent_len);
    memcpy(sent + sent_len, data, len);
    sent_len += len;
    return (ssize_t)len;
}

char *__wrap_fr_tcp_recv(int64_t fd) {
    assert(fd == 42);
    ++received;
    static const char response[] = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nreply";
    char *buf = malloc(sizeof(response));
    assert(buf);
    return memcpy(buf, response, sizeof(response));
}

void __wrap_fr_tcp_close(int64_t fd) {
    assert(fd == 42);
    ++closed;
}

static void reset_transport(size_t limit, int can_connect) {
    sent_len = 0;
    send_limit = limit;
    connected = received = closed = interrupted = 0;
    connect_ok = can_connect;
}

static void test_exchange(void) {
    const char *url = "http://127.0.0.1:8000/data";
    const char expected[] = "POST /data HTTP/1.1\r\nHost: 127.0.0.1:8000\r\n"
                            "Content-Length: 3\r\nConnection: close\r\n\r\nabc";
    reset_transport(sizeof(sent), 1);
    char *response = fr_http_post(url, "abc");
    assert(response && strcmp(response, "reply") == 0);
    free(response);
    assert(sent_len == sizeof(expected) - 1 && memcmp(sent, expected, sent_len) == 0);
    assert(connected == 1 && received == 1 && closed == 1 && interrupted);

    const size_t limits[] = {4, sizeof(expected) - 3};
    for (size_t i = 0; i < sizeof(limits) / sizeof(*limits); ++i) {
        reset_transport(limits[i], 1);
        assert(!fr_http_post(url, "abc"));
        assert(sent_len == limits[i] && connected == 1 && received == 0 && closed == 1);
    }
    reset_transport(0, 0);
    assert(!fr_http_get(url));
    assert(connected == 1 && sent_len == 0 && received == 0 && closed == 0);
    reset_transport(0, 0);
    assert(!fr_http_get("127.0.0.1:65536"));
    assert(connected == 0);
}
#endif

int main(void) {
    test_headers();
#ifdef FORGE_TEST_HTTP_TRANSPORT
    test_exchange();
#endif
    return 0;
}
