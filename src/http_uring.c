#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "forge/http.h"
#include "http_internal.h"
#include "forge/platform.h"

#if defined(FORGE_HAS_IO_URING) && defined(FORGE_OS_LINUX)

#include <errno.h>
#include <liburing.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>

/* One accept at a time, linked behind a readiness poll because an accept on a
 * nonblocking listener completes at once with EAGAIN. The ring descriptor
 * stands in for the listener in the pending table's poll set. */
struct fr_http_uring {
    struct io_uring ring;
    int listener, armed;
};
enum { READY = 1, ACCEPTED, CANCELLED };

fr_http_uring_t *fr_http_uring_open(int listener) {
    fr_http_uring_t *u = malloc(sizeof(*u));
    if (!u) return NULL;
    if (io_uring_queue_init(4, &u->ring, 0) < 0) {
        free(u);
        return NULL;
    }
    u->listener = listener;
    u->armed = 0;
    return u;
}

int fr_http_uring_fd(const fr_http_uring_t *u) {
    return u->ring.ring_fd;
}

int fr_http_uring_arm(fr_http_uring_t *u) {
    if (u->armed) return 0;
    struct io_uring_sqe *ready = io_uring_get_sqe(&u->ring);
    struct io_uring_sqe *sqe = io_uring_get_sqe(&u->ring);
    if (!ready || !sqe) return -1;
    io_uring_prep_poll_add(ready, u->listener, POLLIN);
    io_uring_sqe_set_data(ready, (void *)READY);
    io_uring_sqe_set_flags(ready, IOSQE_IO_LINK);
    io_uring_prep_accept(sqe, u->listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    io_uring_sqe_set_data(sqe, (void *)ACCEPTED);
    int submitted = io_uring_submit(&u->ring);
    u->armed = submitted == 2;
    return u->armed ? 0 : -1;
}

/* Consumes one completion; returns 1 if it was the accept's. */
static int take(fr_http_uring_t *u, struct io_uring_cqe *cqe, int *result) {
    int accepted = io_uring_cqe_get_data(cqe) == (void *)ACCEPTED;
    if (accepted) {
        *result = cqe->res;
        u->armed = 0;
    }
    io_uring_cqe_seen(&u->ring, cqe);
    return accepted;
}

int fr_http_uring_accept(fr_http_uring_t *u) {
    struct io_uring_cqe *cqe;
    int result = -EAGAIN;
    while (io_uring_peek_cqe(&u->ring, &cqe) == 0 && !take(u, cqe, &result)) {}
    if (result >= 0) return result;
    errno = -result;
    return -1;
}

void fr_http_uring_close(fr_http_uring_t *u) {
    /* Wait out the accept: it holds the listener open and may own a client. */
    struct io_uring_sqe *sqe = u->armed ? io_uring_get_sqe(&u->ring) : NULL;
    if (sqe) {
        io_uring_prep_cancel(sqe, (void *)READY, 0);
        io_uring_sqe_set_data(sqe, (void *)CANCELLED);
        int ok = io_uring_submit(&u->ring) == 1, client = -1;
        while (ok && u->armed) {
            struct io_uring_cqe *cqe;
            int err = io_uring_wait_cqe(&u->ring, &cqe);
            if (err == -EINTR) continue;
            if (err) break;
            take(u, cqe, &client);
        }
        if (client >= 0) fr_sock_close(client);
    }
    io_uring_queue_exit(&u->ring);
    free(u);
}

void fr_http_serve_uring(int64_t server, int64_t threads) {
    int pool = threads > 0 ? (int)threads : fr_http_default_cpu_count() * 2;
    fr_http_serve_workers(server, threads, pool, FR_HTTP_URING);
}

#else

void fr_http_serve_uring(int64_t server, int64_t threads) {
    fr_http_serve_mt(server, threads);
}

/* Without a ring the pending table polls the listener itself. */
fr_http_uring_t *fr_http_uring_open(int listener) { (void)listener; return NULL; }
int fr_http_uring_fd(const fr_http_uring_t *u) { (void)u; return -1; }
int fr_http_uring_arm(fr_http_uring_t *u) { (void)u; return -1; }
int fr_http_uring_accept(fr_http_uring_t *u) { (void)u; return -1; }
void fr_http_uring_close(fr_http_uring_t *u) { (void)u; }

#endif
