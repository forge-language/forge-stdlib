#include "forge/platform.h"
#include "forge/fs.h"
#include "forge/http.h"
#include "forge/os.h"
#include "forge/string.h"
#include "forge/tcp.h"
#include "forge/thread.h"
#include "forge/threading.h"
#include "forge_runtime.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static int bound_port(int64_t server) {
    struct sockaddr_in addr;
#if defined(_WIN32)
    int len = sizeof(addr);
#else
    socklen_t len = sizeof(addr);
#endif
    CHECK(getsockname((fr_socket_t)server, (struct sockaddr *)&addr, &len) == 0);
    return (int)ntohs(addr.sin_port);
}

static int64_t double_it(int64_t x) { return x * 2; }

static int64_t reset_and_return(int64_t x) {
    char *s = fr_str_concat("temp-", "val");
    CHECK(s != NULL);
    fr_str_arena_reset();
    return x + 10;
}

static void test_thread_join_result_standalone(void) {
    int64_t h = fr_threading_spawn(double_it, 21);
    CHECK(h > 0);
    int64_t out = 0;
    CHECK(fr_thread_join_result(h, &out) == 1 && out == 42);
    CHECK(fr_thread_join_result(h, &out) == 0);
    CHECK(fr_threading_join(h) == -1);
}

static atomic_int pool_inline_done;
static fr_coro_status_t pool_join_coro(fr_coro_t *c, void *unused) {
    (void)c; (void)unused;
    char *keep = fr_str_concat("keep-", "me");
    CHECK(keep && strcmp(keep, "keep-me") == 0);
    int64_t h = fr_threading_spawn(reset_and_return, 32);
    CHECK(h > 0);
    int64_t out = 0;
    CHECK(fr_thread_join_result(h, &out) == 1 && out == 42);
    CHECK(fr_thread_join_result(h, &out) == 0);
    CHECK(strcmp(keep, "keep-me") == 0);
    atomic_store(&pool_inline_done, 1);
    return FR_CORO_DONE;
}

static void test_thread_join_result_pool(void) {
    atomic_store(&pool_inline_done, 0);
    fr_scheduler_t *s = fr_scheduler_create(1);
    fr_process_t *p = fr_process_create("thr");
    CHECK(s && p);
    fr_scheduler_add_process(s, p);
    CHECK(fr_coro_spawn(p, pool_join_coro, NULL, 0));
    fr_scheduler_run(s);
    CHECK(atomic_load(&pool_inline_done) == 1);
    fr_scheduler_destroy(s);

    /* 1,000 jobs spawned before any join all return Some. */
    enum { N = 1000 };
    s = fr_scheduler_create(4);
    CHECK(s);
    fr_scheduler_start(s);
    int64_t handles[N];
    for (int i = 0; i < N; i++) {
        handles[i] = fr_threading_spawn(double_it, i);
        CHECK(handles[i] > 0);
    }
    for (int i = 0; i < N; i++) {
        int64_t out = -1;
        CHECK(fr_thread_join_result(handles[i], &out) == 1 && out == (int64_t)i * 2);
    }
    CHECK(fr_thread_join_result(handles[0], NULL) == 0);
    /* Detached spawns on the pool must not retain unjoined results. */
    for (int i = 0; i < 64; i++) CHECK(fr_threading_spawn_detached(double_it, i) == 0);
    fr_scheduler_run(s);
    fr_scheduler_destroy(s);
}

typedef struct {
    int64_t server;
    int port;
    atomic_int sibling_ran;
    atomic_int accepted_ok;
    atomic_int closed_woke;
} accept_test_t;

static fr_coro_status_t accept_coro_fn(fr_coro_t *c, void *state) {
    accept_test_t *st = (accept_test_t *)state;
    int64_t req = -1;
    switch (fr_coro_step(c)) {
    default:
    case 1:
        if (!fr_http_accept_coro(c, st->server, &req)) {
            fr_coro_set_step(c, 1);
            return FR_CORO_WAITING_EXT;
        }
        if (req >= 0) {
            const char *path = fr_http_req_path(req);
            CHECK(strcmp(path, "/hello") == 0);
            fr_http_respond(req, 200, "world");
            fr_http_close(req);
            atomic_fetch_add(&st->accepted_ok, 1);
        } else {
            atomic_store(&st->closed_woke, 1);
        }
        return FR_CORO_DONE;
    }
}

static fr_coro_status_t sibling_sender_coro(fr_coro_t *c, void *state) {
    accept_test_t *st = (accept_test_t *)state;
    const char **parts = NULL;
    int64_t err_code = 0, rc = 0;
    const char *err_msg = NULL;
    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/hello", st->port);
    switch (fr_coro_step(c)) {
    default:
        atomic_store(&st->sibling_ran, 1);
        /* fall through */
    case 1:
        if (!fr_http_exchange_coro(c, "GET", url, NULL, 0, "", 5000, &parts, &err_code, &err_msg, &rc)) {
            fr_coro_set_step(c, 1);
            return FR_CORO_WAITING_OFFLOAD;
        }
        CHECK(rc == 3 && parts && strcmp(parts[0], "200") == 0 && strcmp(parts[2], "world") == 0);
        return FR_CORO_DONE;
    }
}

static fr_coro_status_t sibling_closer_coro(fr_coro_t *c, void *state) {
    (void)c;
    accept_test_t *st = (accept_test_t *)state;
    fr_http_server_close(st->server);
    return FR_CORO_DONE;
}

static void test_http_accept_siblings_pending_and_close(void) {
    /* Already-pending client connected before coroutine calls http_accept. */
    int64_t server = fr_http_listen(0);
    CHECK(server >= 0);
    int port = bound_port(server);

    accept_test_t shared = {.server = server, .port = port};
    atomic_init(&shared.sibling_ran, 0);
    atomic_init(&shared.accepted_ok, 0);
    atomic_init(&shared.closed_woke, 0);

    int64_t pending_cli = fr_tcp_connect("127.0.0.1", port);
    CHECK(pending_cli >= 0);
    CHECK(fr_tcp_send(pending_cli, "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n") > 0);

    fr_scheduler_t *s = fr_scheduler_create(1);
    fr_process_t *p = fr_process_create("http-coro");
    CHECK(s && p);
    fr_scheduler_add_process(s, p);
    accept_test_t *copy = (accept_test_t *)malloc(sizeof(shared));
    CHECK(copy);
    *copy = shared;
    CHECK(fr_coro_spawn(p, accept_coro_fn, copy, sizeof(shared)));
    fr_scheduler_run(s);
    char *pre_resp = fr_tcp_recv(pending_cli);
    CHECK(pre_resp && strstr(pre_resp, "world") != NULL);
    free(pre_resp);
    fr_tcp_close(pending_cli);
    fr_scheduler_destroy(s);
    fr_http_server_close(server);
}

typedef struct {
    accept_test_t *shared;
} accept_ptr_t;

static fr_coro_status_t accept_ptr_coro(fr_coro_t *c, void *state) {
    accept_ptr_t *ps = (accept_ptr_t *)state;
    return accept_coro_fn(c, ps->shared);
}

static fr_coro_status_t sibling_ptr_coro(fr_coro_t *c, void *state) {
    accept_ptr_t *ps = (accept_ptr_t *)state;
    return sibling_sender_coro(c, ps->shared);
}

static fr_coro_status_t closer_ptr_coro(fr_coro_t *c, void *state) {
    accept_ptr_t *ps = (accept_ptr_t *)state;
    return sibling_closer_coro(c, ps->shared);
}

static void test_http_accept_sibling_and_close_while_waiting(void) {
    /* Sibling runs while acceptor waits on 1 worker. */
    int64_t server = fr_http_listen(0);
    CHECK(server >= 0);
    accept_test_t shared = {.server = server, .port = bound_port(server)};
    atomic_init(&shared.sibling_ran, 0);
    atomic_init(&shared.accepted_ok, 0);
    atomic_init(&shared.closed_woke, 0);

    fr_scheduler_t *s = fr_scheduler_create(1);
    fr_process_t *p = fr_process_create("sib");
    CHECK(s && p);
    fr_scheduler_add_process(s, p);
    accept_ptr_t *s1 = (accept_ptr_t *)malloc(sizeof(*s1));
    accept_ptr_t *s2 = (accept_ptr_t *)malloc(sizeof(*s2));
    CHECK(s1 && s2);
    s1->shared = &shared;
    s2->shared = &shared;
    CHECK(fr_coro_spawn(p, accept_ptr_coro, s1, sizeof(*s1)));
    CHECK(fr_coro_spawn(p, sibling_ptr_coro, s2, sizeof(*s2)));
    fr_scheduler_run(s);
    CHECK(atomic_load(&shared.sibling_ran) == 1 && atomic_load(&shared.accepted_ok) == 1);
    fr_scheduler_destroy(s);

    /* http_server_close while a coroutine waits in http_accept. */
    atomic_store(&shared.closed_woke, 0);
    s = fr_scheduler_create(1);
    p = fr_process_create("close-wait");
    CHECK(s && p);
    fr_scheduler_add_process(s, p);
    s1 = (accept_ptr_t *)malloc(sizeof(*s1));
    s2 = (accept_ptr_t *)malloc(sizeof(*s2));
    CHECK(s1 && s2);
    s1->shared = &shared;
    s2->shared = &shared;
    CHECK(fr_coro_spawn(p, accept_ptr_coro, s1, sizeof(*s1)));
    CHECK(fr_coro_spawn(p, closer_ptr_coro, s2, sizeof(*s2)));
    fr_scheduler_run(s);
    CHECK(atomic_load(&shared.closed_woke) == 1);
    fr_scheduler_destroy(s);
}

static fr_coro_status_t trap_coro(fr_coro_t *c, void *unused) {
    (void)c; (void)unused;
    fr_trap("stop-me");
}

static void test_http_accept_stopped_coro_returns_request(void) {
    int64_t server = fr_http_listen(0);
    CHECK(server >= 0);
    int port = bound_port(server);

    /* Park a coroutine in a supervised process, fail the process, then send a client
     * and verify a fresh accept receives it (request never lost, table stays healthy). */
    accept_test_t shared = {.server = server, .port = port};
    atomic_init(&shared.accepted_ok, 0);
    atomic_init(&shared.closed_woke, 0);

    fr_scheduler_t *s = fr_scheduler_create(1);
    fr_process_t *sup = fr_supervisor_create("sup", FR_RESTART_PROCESS);
    fr_process_t *p = fr_process_create("doomed");
    CHECK(s && sup && p);
    fr_supervisor_add_child(sup, p);
    fr_scheduler_add_process(s, sup);
    fr_scheduler_add_process(s, p);
    accept_ptr_t *s1 = (accept_ptr_t *)malloc(sizeof(*s1));
    CHECK(s1);
    s1->shared = &shared;
    CHECK(fr_coro_spawn(p, accept_ptr_coro, s1, sizeof(*s1)));
    CHECK(fr_coro_spawn(p, trap_coro, NULL, 0));
    fr_scheduler_run(s);
    CHECK(fr_process_failed(p) && atomic_load(&shared.accepted_ok) == 0);
    fr_scheduler_destroy(s);

    /* Now send a request and verify synchronous accept still gets it cleanly. */
    int64_t cli = fr_tcp_connect("127.0.0.1", port);
    CHECK(cli >= 0);
    CHECK(fr_tcp_send(cli, "GET /after HTTP/1.1\r\nHost: localhost\r\n\r\n") > 0);
    int64_t req = fr_http_accept(server);
    CHECK(req >= 0 && strcmp(fr_http_req_path(req), "/after") == 0);
    fr_http_respond(req, 200, "recovered");
    fr_http_close(req);
    char *resp = fr_tcp_recv(cli);
    CHECK(resp && strstr(resp, "recovered") != NULL);
    free(resp);
    fr_tcp_close(cli);
    fr_http_server_close(server);
}

typedef struct {
    char *path;
    atomic_int ok;
} fs_coro_state_t;

static fr_coro_status_t fs_offload_coro(fr_coro_t *c, void *state) {
    fs_coro_state_t *st = (fs_coro_state_t *)state;
    int64_t written = 0, err_code = 0;
    const char *text = NULL, *err_msg = NULL;
    int ok = 0;
    switch (fr_coro_step(c)) {
    default:
    case 1:
        if (!fr_fs_try_write_coro(c, st->path, "hello-offload", &written, &err_code, &err_msg, &ok)) {
            fr_coro_set_step(c, 1);
            return FR_CORO_WAITING_OFFLOAD;
        }
        CHECK(ok == 1 && written == 13);
        /* fall through */
    case 2:
        if (!fr_fs_try_read_coro(c, st->path, &text, &err_code, &err_msg, &ok)) {
            fr_coro_set_step(c, 2);
            return FR_CORO_WAITING_OFFLOAD;
        }
        CHECK(ok == 1 && text && strcmp(text, "hello-offload") == 0);
        /* fall through */
    case 3:
        if (!fr_fs_try_remove_coro(c, st->path, &written, &err_code, &err_msg, &ok)) {
            fr_coro_set_step(c, 3);
            return FR_CORO_WAITING_OFFLOAD;
        }
        CHECK(ok == 1);
        atomic_store(&st->ok, 1);
        return FR_CORO_DONE;
    }
}

static void test_fs_offload_coro(void) {
    char *tmp = fr_os_temp_file();
    CHECK(tmp != NULL);
    size_t len = strlen(tmp) + 1;
    char *path = (char *)malloc(len);
    CHECK(path != NULL);
    memcpy(path, tmp, len);
    fs_coro_state_t *st = (fs_coro_state_t *)calloc(1, sizeof(*st));
    CHECK(st);
    st->path = path;
    atomic_init(&st->ok, 0);

    fr_scheduler_t *s = fr_scheduler_create(1);
    fr_process_t *p = fr_process_create("fs-offload");
    CHECK(s && p);
    fr_scheduler_add_process(s, p);
    CHECK(fr_coro_spawn(p, fs_offload_coro, st, sizeof(*st)));
    fr_scheduler_run(s);
    CHECK(atomic_load(&st->ok) == 1);
    fr_scheduler_destroy(s);
    free(path);
}

int main(void) {
    fr_net_init();
    test_thread_join_result_standalone();
    test_thread_join_result_pool();
    test_http_accept_siblings_pending_and_close();
    test_http_accept_sibling_and_close_while_waiting();
    test_http_accept_stopped_coro_returns_request();
    test_fs_offload_coro();
    puts("coro_io tests passed");
    return 0;
}
