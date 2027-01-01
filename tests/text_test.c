#define _POSIX_C_SOURCE 200809L
#include "forge/arena.h"
#include "forge/docstore.h"
#include "forge/fs.h"
#include "forge/http.h"
#include "forge/lsprpc.h"
#include "forge/os.h"
#include "forge/process.h"
#include "forge/tcp.h"
#include "forge/udp.h"
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define LIMIT ((size_t)8 * 1024 * 1024)

static int fail_arena, frees;

void *__real_fr_arena_alloc(fr_arena_t *a, size_t size, size_t align);
void *__wrap_fr_arena_alloc(fr_arena_t *a, size_t size, size_t align) {
    return fail_arena ? NULL : __real_fr_arena_alloc(a, size, align);
}

void __real_free(void *p);
void __wrap_free(void *p) {
    if (p) ++frees;
    __real_free(p);
}

typedef struct { int fd; size_t len; } feed_t;

static void *feed(void *arg) {
    feed_t *f = arg;
    char chunk[65536];
    memset(chunk, 'x', sizeof(chunk));
    for (size_t left = f->len; left;) {
        ssize_t n = send(f->fd, chunk, left < sizeof(chunk) ? left : sizeof(chunk), MSG_NOSIGNAL);
        if (n <= 0) break; /* the reader gave up on an oversized stream */
        left -= (size_t)n;
    }
    close(f->fd);
    return NULL;
}

/* A peer that sends len bytes and then EOF. */
static int stream(size_t len, pthread_t *thread, feed_t *f) {
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    assert(fr_tcp_adopt(fds[0], FR_TCP_STREAM) == fds[0]);
    *f = (feed_t){fds[1], len};
    assert(pthread_create(thread, NULL, feed, f) == 0);
    return fds[0];
}

static void check_stream(char *(*recv_fn)(int64_t), size_t len, int owned) {
    pthread_t thread;
    feed_t f;
    int fd = stream(len, &thread, &f);
    frees = 0;
    char *text = recv_fn(fd);
    if (len > LIMIT) assert(!text && frees == 1);
    else assert(text && strlen(text) == len);
    if (owned) free(text);
    fr_tcp_close(fd);
    assert(pthread_join(thread, NULL) == 0);
}

static void tcp_limits(void) {
    const size_t sizes[] = {0, 1, LIMIT, LIMIT + 1};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i) {
        check_stream(fr_tcp_recv, sizes[i], 1);
        check_stream(fr_tcp_recv_text, sizes[i], 0);
        fr_arena_tls_reset();
    }
    assert(!fr_tcp_recv_text(-1));
}

static int bound_port(int fd) {
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    assert(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    return ntohs(addr.sin_port);
}

static void tcp_some(void) {
    int listener = (int)fr_tcp_listen(0);
    assert(listener >= 0);
    int fds[2];
    fds[1] = (int)fr_tcp_connect("127.0.0.1", bound_port(listener));
    fds[0] = (int)fr_tcp_accept(listener);
    assert(fds[0] >= 0 && fds[1] >= 0);
    fr_tcp_close(listener);
    assert(!fr_tcp_recv_some(-1, 1) && !fr_tcp_recv_some(fds[0], 0) && !fr_tcp_recv_some(fds[0], -1));
    assert(send(fds[1], "abcdef", 6, 0) == 6);
    char *first = fr_tcp_recv_some(fds[0], 4);
    char *rest = fr_tcp_recv_some(fds[0], INT64_MAX);
    assert(first && rest && strcmp(first, "abcd") == 0 && strcmp(rest, "ef") == 0);
    /* A chunk holding NUL is neither EOF nor a shortened string; the stream
     * stays usable for the bytes that follow. */
    assert(send(fds[1], "\0ab", 3, 0) == 3);
    assert(!fr_tcp_recv_some(fds[0], 16));
    assert(send(fds[1], "a\0b", 3, 0) == 3);
    assert(!fr_tcp_recv_some(fds[0], 16));
    assert(send(fds[1], "after", 5, 0) == 5);
    char *after = fr_tcp_recv_some(fds[0], 16);
    assert(after && strcmp(after, "after") == 0);
    fr_tcp_close(fds[1]);
    char *eof = fr_tcp_recv_some(fds[0], 16);
    assert(eof && !*eof);
    fr_tcp_close(fds[0]);
    assert(!fr_tcp_recv_some(fds[0], 16));
    fr_arena_tls_reset();
}

static void udp(void) {
    int64_t sock = fr_udp_bind(0);
    assert(sock >= 0);
    int port = bound_port((int)sock);
    assert(fr_udp_send(sock, "127.0.0.1", port, "datagram") == 8);
    char *text = fr_udp_recv_text(sock);
    assert(text && strcmp(text, "datagram") == 0);
    assert(fr_udp_send(sock, "127.0.0.1", port, "") == 0);
    text = fr_udp_recv_text(sock);
    assert(text && !*text);
    assert(fr_udp_send(sock, "127.0.0.1", port, "owned") == 5);
    char *owned = fr_udp_recv(sock);
    assert(owned && strcmp(owned, "owned") == 0);
    free(owned);
    assert(fr_udp_send(sock, "127.0.0.1", port, "lost") == 4);
    fail_arena = 1;
    frees = 0;
    assert(!fr_udp_recv_text(sock) && frees == 1);
    fail_arena = 0;
    fr_udp_close(sock);
    assert(!fr_udp_recv_text(-1));
    fr_arena_tls_reset();
}

static void fs(void) {
    const char *file = fr_os_temp_file();
    assert(file && fr_fs_write(file, ""));
    char *text = fr_fs_read_text(file);
    assert(text && !*text);
    FILE *binary = fopen(file, "wb");
    assert(binary && fwrite("ab\0cd", 1, 5, binary) == 5 && fclose(binary) == 0);
    text = fr_fs_read_text(file);
    assert(text && strcmp(text, "ab") == 0);

    char dir[] = "/tmp/forge-text-XXXXXX";
    assert(mkdtemp(dir));
    char *list = fr_fs_list_dir_text(dir);
    assert(list && !*list);
    char child[64];
    snprintf(child, sizeof(child), "%s/entry", dir);
    assert(fr_fs_write(child, "body"));
    list = fr_fs_list_dir_text(dir);
    assert(list && strcmp(list, "entry") == 0);

    fail_arena = 1;
    frees = 0;
    assert(!fr_fs_read_text(child) && frees == 1);
    frees = 0;
    assert(!fr_fs_list_dir_text(dir) && frees == 1);
    fail_arena = 0;

    assert(fr_fs_remove(child) && rmdir(dir) == 0 && fr_fs_remove(file));
    assert(!fr_fs_read_text(file) && !fr_fs_list_dir_text(dir));
    assert(!fr_fs_read_text(NULL) && !fr_fs_list_dir_text(NULL));
    fr_arena_tls_reset();
}

static void tcp_alloc_failure(void) {
    for (int some = 0; some < 2; ++some) {
        int fds[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        assert(fr_tcp_adopt(fds[0], FR_TCP_STREAM) == fds[0]);
        assert(send(fds[1], "data", 4, 0) == 4 && shutdown(fds[1], SHUT_WR) == 0);
        fail_arena = 1;
        frees = 0;
        assert(!(some ? fr_tcp_recv_some(fds[0], 16) : fr_tcp_recv_text(fds[0])) && frees == 1);
        fail_arena = 0;
        fr_tcp_close(fds[0]);
        close(fds[1]);
    }
}

static void *serve(void *arg) {
    int listener = *(int *)arg;
    for (int i = 0; i < 4; ++i) {
        int client = accept(listener, NULL, NULL);
        assert(client >= 0);
        char request[1024];
        size_t len = 0;
        /* Both POSTs carry "hi"; read all of it so close does not reset. */
        for (;;) {
            ssize_t n = recv(client, request + len, sizeof(request) - len - 1, 0);
            assert(n > 0);
            len += (size_t)n;
            request[len] = '\0';
            char *end = strstr(request, "\r\n\r\n");
            if (end && (request[0] == 'G' || strlen(end + 4) == 2)) break;
        }
        const char *reply = i == 1 ? "HTTP/1.1 200 OK\r\n\r\n" : "HTTP/1.1 200 OK\r\n\r\nreply";
        assert(send(client, reply, strlen(reply), MSG_NOSIGNAL) == (ssize_t)strlen(reply));
        close(client);
    }
    return NULL;
}

static void http(void) {
    int listener = (int)fr_tcp_listen(0);
    assert(listener >= 0);
    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/", bound_port(listener));
    pthread_t thread;
    assert(pthread_create(&thread, NULL, serve, &listener) == 0);
    char *got = fr_http_get_text(url);
    assert(got && strcmp(got, "reply") == 0);
    char *empty = fr_http_post_text(url, "hi");
    assert(empty && !*empty);
    fail_arena = 1;
    assert(!fr_http_get_text(url));
    assert(!fr_http_post_text(url, "hi"));
    fail_arena = 0;
    assert(pthread_join(thread, NULL) == 0);
    fr_tcp_close(listener);
    assert(!fr_http_get_text(NULL) && !fr_http_post_text(NULL, NULL));
    fr_arena_tls_reset();
}

/* Borrowed getters keep their storage; *_text copies survive later operations,
 * return "" for missing values, NULL on arena failure and free nothing. */
#define COPY_FAILS(call)          \
    do {                          \
        fail_arena = 1;           \
        frees = 0;                \
        assert(!(call));          \
        assert(frees == 0);       \
        fail_arena = 0;           \
    } while (0)

static void peer_getter(void) {
    int64_t sock = fr_udp_bind(0), first = fr_udp_bind(0), second = fr_udp_bind(0);
    assert(sock >= 0 && first >= 0 && second >= 0);
    char *silent = fr_udp_peer_text(sock);
    assert(silent && !*silent);
    int port = bound_port((int)sock);
    assert(fr_udp_send(first, "127.0.0.1", port, "a") == 1 && fr_udp_recv_text(sock));
    char expected[64];
    snprintf(expected, sizeof(expected), "127.0.0.1:%d", bound_port((int)first));
    char *peer = fr_udp_peer_text(sock);
    COPY_FAILS(fr_udp_peer_text(sock));
    assert(fr_udp_send(second, "127.0.0.1", port, "b") == 1 && fr_udp_recv_text(sock));
    assert(peer && strcmp(peer, expected) == 0);
    fr_udp_close(sock);
    fr_udp_close(first);
    fr_udp_close(second);
}

static int64_t finished_job(const char *script) {
    int64_t job = fr_proc_start_forge("/bin/sh", "-c", script, "", "", "");
    assert(job > 0);
    int done;
    while (!(done = (int)fr_proc_poll(job))) poll(NULL, 0, 1); /* bounded by the CTest timeout */
    assert(done == 1);
    return job;
}

static void process_getters(void) {
    char *unused = fr_proc_output_text();
    assert(unused && !*unused);
    assert(fr_proc_run("printf first") == 0);
    char *output = fr_proc_output_text();
    COPY_FAILS(fr_proc_output_text());
    assert(fr_proc_run("printf other") == 0);
    assert(output && strcmp(output, "first") == 0);

    int64_t job = finished_job("printf out; printf err >&2");
    char *out = fr_proc_stdout_text(job);
    char *err = fr_proc_stderr_text(job);
    COPY_FAILS(fr_proc_stdout_text(job));
    COPY_FAILS(fr_proc_stderr_text(job));
    assert(fr_proc_release(job));
    int64_t next = finished_job("printf new; printf bad >&2");
    assert(out && strcmp(out, "out") == 0 && err && strcmp(err, "err") == 0);
    assert(fr_proc_release(next));
    char *released_out = fr_proc_stdout_text(job);
    char *released_err = fr_proc_stderr_text(job);
    assert(released_out && !*released_out && released_err && !*released_err);
}

/* Replaces standard input with a pipe holding two frames, then EOF. */
static void feed_stdin(const char *frames) {
    int fds[2];
    assert(pipe(fds) == 0);
    assert(write(fds[1], frames, strlen(frames)) == (ssize_t)strlen(frames));
    assert(close(fds[1]) == 0 && dup2(fds[0], STDIN_FILENO) == STDIN_FILENO && close(fds[0]) == 0);
}

#define FRAMES "Content-Length: 5\r\n\r\nfirstContent-Length: 5\r\n\r\nother"

static void lsp_getters(void) {
    char *unread = fr_lsp_message_text();
    assert(unread && !*unread);
    feed_stdin(FRAMES);
    assert(fr_lsp_poll(1000) == 1);
    char *message = fr_lsp_message_text();
    COPY_FAILS(fr_lsp_message_text());
    assert(fr_lsp_poll(1000) == 1);
    assert(message && strcmp(message, "first") == 0);

    feed_stdin(FRAMES "Content-Length: 4\r\n\r\nlost");
    char *first = fr_lsp_read_message_text();
    char *second = fr_lsp_read_message_text();
    assert(first && strcmp(first, "first") == 0 && second && strcmp(second, "other") == 0);
    COPY_FAILS(fr_lsp_read_message_text());
    char *eof = fr_lsp_read_message_text();
    assert(eof && !*eof && strcmp(first, "first") == 0);
}

int main(void) {
    tcp_limits();
    tcp_some();
    tcp_alloc_failure();
    udp();
    fs();
    http();
    peer_getter();
    process_getters();
    lsp_getters();
    fr_arena_tls_reset();
    return 0;
}
