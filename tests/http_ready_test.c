/* A coroutine that is stopped after a request was delivered to it, but before it
 * took the request, returns the request to the server. These tests hold that
 * window open: the only worker runs `stopper`, which traps once the next accept
 * is where the test wants it. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "forge/http.h"
#include "forge/platform.h"
#include "forge/tcp.h"
#include "forge/thread.h"
#include "forge_runtime.h"
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* _exit: the exit handler would wait for the accept that is stuck. */
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); _exit(1); } } while (0)
#define LIMIT_MS 10000 /* Reached only by a failing test. */

static enum { BLOCKING, COROUTINE, BEHIND_SERVE, AFTER_SERVE, CANCELLED, CLOSED } mode;
static int server;
static atomic_int delivered, polls, taken;
static _Thread_local int announce_wait;
/* delivery: the first coroutine has its request. polling: an accept started to
 * poll after that. blocked: an accept waits for the poller. resume: lets a
 * finished poll return in the modes that cancel every waiter. */
static sem_t delivery, polling, blocked, resume;

static void await(sem_t *event) {
    struct timespec limit;
    clock_gettime(CLOCK_REALTIME, &limit);
    limit.tv_sec += LIMIT_MS / 1000;
    int result;
    while ((result = sem_timedwait(event, &limit)) && errno == EINTR) {}
    CHECK(result == 0);
}

int __real_fr_coro_ext_complete(int64_t process, fr_coro_t *coro, uint64_t ticket, int64_t value);
int __wrap_fr_coro_ext_complete(int64_t process, fr_coro_t *coro, uint64_t ticket, int64_t value) {
    int result = __real_fr_coro_ext_complete(process, coro, ticket, value);
    if (result && value >= 0 && !atomic_exchange(&delivered, 1)) sem_post(&delivery);
    return result;
}

int __real_poll(struct pollfd *fds, nfds_t count, int timeout);
int __wrap_poll(struct pollfd *fds, nfds_t count, int timeout) {
    if (fds[0].fd != server || !atomic_load(&delivered)) return __real_poll(fds, count, timeout);
    atomic_fetch_add(&polls, 1);
    sem_post(&polling);
    int ready = __real_poll(fds, count, LIMIT_MS);
    CHECK(ready > 0); /* No client sends anything: only a wake ends this poll. */
    if (mode == CANCELLED || mode == CLOSED) await(&resume);
    return ready;
}
int __wrap___poll_chk(struct pollfd *fds, nfds_t count, int timeout, size_t size) {
    (void)size;
    return __wrap_poll(fds, count, timeout);
}

void __real_fr_cond_wait(fr_cond_t *cond, fr_mutex_t *mutex);
void __wrap_fr_cond_wait(fr_cond_t *cond, fr_mutex_t *mutex) {
    if (announce_wait) {
        announce_wait = 0;
        sem_post(&blocked);
    }
    __real_fr_cond_wait(cond, mutex);
}

static void answer(int64_t request) {
    CHECK(request >= 0 && !strcmp(fr_http_req_path(request), "/returned"));
    atomic_fetch_add(&taken, 1);
    fr_http_respond(request, 200, "taken");
    fr_http_close(request);
}

static void *accept_blocking(void *unused) {
    (void)unused;
    announce_wait = mode == BEHIND_SERVE;
    answer(fr_http_accept(server));
    return NULL;
}

static void *serve(void *unused) {
    (void)unused;
    fr_http_serve_forever(server);
    return NULL;
}

static fr_coro_status_t accept_coro(fr_coro_t *coro, void *unused) {
    (void)unused;
    int64_t request;
    if (!fr_http_accept_coro(coro, server, &request)) return FR_CORO_WAITING_EXT;
    answer(request);
    return FR_CORO_DONE;
}

static fr_thread_t *acceptor, *serving;
static fr_coro_status_t stopper(fr_coro_t *coro, void *unused) {
    (void)coro;
    (void)unused;
    await(&delivery);
    if (mode == BEHIND_SERVE || mode == AFTER_SERVE) CHECK(!fr_thread_start(&serving, serve, NULL));
    if (mode == BLOCKING) CHECK(!fr_thread_start(&acceptor, accept_blocking, NULL));
    await(&polling);
    if (mode == BEHIND_SERVE) {
        CHECK(!fr_thread_start(&acceptor, accept_blocking, NULL));
        await(&blocked);
    }
    fr_trap("stopped before taking the request");
}

static void run(int next_mode) {
    mode = next_mode;
    delivered = polls = taken = 0;
    acceptor = serving = NULL;
    CHECK(!sem_init(&delivery, 0, 0) && !sem_init(&polling, 0, 0));
    CHECK(!sem_init(&blocked, 0, 0) && !sem_init(&resume, 0, 0));
    server = (int)fr_http_listen(0);
    CHECK(server >= 0);
    fr_http_prepare(server, "served");
    struct sockaddr_in address;
    socklen_t size = sizeof(address);
    CHECK(!getsockname(server, (struct sockaddr *)&address, &size));
    int client = (int)fr_tcp_connect("127.0.0.1", ntohs(address.sin_port));
    CHECK(client >= 0 && !fr_sock_set_recv_timeout(client, LIMIT_MS));
    CHECK(fr_tcp_send(client, "GET /returned HTTP/1.1\r\n\r\n") > 0);

    fr_scheduler_t *scheduler = fr_scheduler_create(1);
    /* A supervised trap stops its process and leaves the others running. */
    fr_process_t *supervisor = fr_supervisor_create("supervisor", FR_RESTART_PROCESS);
    fr_process_t *doomed = fr_process_create("doomed"), *healthy = fr_process_create("healthy");
    CHECK(scheduler && supervisor && doomed && healthy);
    fr_supervisor_add_child(supervisor, doomed);
    fr_scheduler_add_process(scheduler, supervisor);
    fr_scheduler_add_process(scheduler, doomed);
    fr_scheduler_add_process(scheduler, healthy);
    CHECK(fr_coro_spawn(doomed, accept_coro, NULL, 0));
    if (mode == COROUTINE) CHECK(fr_coro_spawn(healthy, accept_coro, NULL, 0));
    if (mode == CANCELLED || mode == CLOSED) CHECK(fr_coro_spawn(doomed, accept_coro, NULL, 0));
    CHECK(fr_coro_spawn(doomed, stopper, NULL, 0));
    fr_scheduler_run(scheduler);
    CHECK(fr_process_failed(doomed) && !fr_process_failed(healthy));
    fr_scheduler_destroy(scheduler);
    if (acceptor) CHECK(!fr_thread_join(acceptor));

    /* The serve loop polls again: it saw the returned request and left it. */
    if (mode == AFTER_SERVE) await(&polling);
    /* The request came back while the last waiter was cancelled: it stays queued. */
    if (mode == CANCELLED || mode == CLOSED) sem_post(&resume);
    if (mode == CANCELLED || mode == AFTER_SERVE) answer(fr_http_accept(server));
    if (!serving) CHECK(polls == 1);
    fr_http_server_close(server);
    if (serving) CHECK(!fr_thread_join(serving));
    CHECK(taken == (mode != CLOSED));

    char reply[256] = {0};
    size_t used = 0;
    ssize_t n;
    while ((n = fr_sock_recv(client, reply + used, sizeof(reply) - 1 - used)) > 0) used += (size_t)n;
    CHECK(n == 0);
    if (mode == CLOSED) CHECK(used == 0);
    else CHECK(strstr(reply, "\r\n\r\ntaken"));
    fr_tcp_close(client);
    sem_destroy(&delivery);
    sem_destroy(&polling);
    sem_destroy(&blocked);
    sem_destroy(&resume);
}

int main(int argc, char **argv) {
    fr_net_init();
    if (argc > 1) run(atoi(argv[1]));
    else for (int next = BLOCKING; next <= CLOSED; next++) run(next);
    return 0;
}
