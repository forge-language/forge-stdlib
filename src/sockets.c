#include "sockets.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

#if defined(FORGE_OS_WINDOWS)
static SRWLOCK sockets_lock = SRWLOCK_INIT;
#define lock_sockets() AcquireSRWLockExclusive(&sockets_lock)
#define unlock_sockets() ReleaseSRWLockExclusive(&sockets_lock)
#else
#include <pthread.h>
static pthread_mutex_t sockets_lock = PTHREAD_MUTEX_INITIALIZER;
#define lock_sockets() pthread_mutex_lock(&sockets_lock)
#define unlock_sockets() pthread_mutex_unlock(&sockets_lock)
#endif

/* Indexed by descriptor; grows to the highest one recorded. */
static struct {
    int kind; /* 0 if not recorded. */
    char *peer; /* Allocated by the first UDP use and kept: callers borrow it. */
} *sockets;
static size_t capacity;

static int kind_of(int64_t fd) {
    return fd >= 0 && (uint64_t)fd < capacity ? sockets[fd].kind : 0;
}

static int record(int64_t fd, int kind) {
    if (fd < 0 || fd > INT_MAX) return -1;
    if ((size_t)fd >= capacity) {
        size_t grown = capacity ? capacity : 64;
        while (grown <= (size_t)fd) grown *= 2;
        if (grown > SIZE_MAX / sizeof(*sockets)) return -1;
        void *next = realloc(sockets, grown * sizeof(*sockets));
        if (!next) return -1;
        sockets = next;
        for (; capacity < grown; capacity++) {
            sockets[capacity].kind = 0;
            sockets[capacity].peer = NULL;
        }
    }
    if (kind == SOCKET_UDP) {
        if (!sockets[fd].peer) sockets[fd].peer = malloc(SOCKET_PEER_SIZE);
        if (!sockets[fd].peer) return -1;
        sockets[fd].peer[0] = '\0';
    }
    sockets[fd].kind = kind;
    return 0;
}

int fr_socket_add(int64_t fd, int kind) {
    lock_sockets();
    int result = record(fd, kind);
    unlock_sockets();
    return result;
}

int fr_socket_adopt(int64_t fd, int kind) {
    lock_sockets();
    int current = kind_of(fd);
    int result = current ? (current == kind ? 0 : -1) : record(fd, kind);
    unlock_sockets();
    return result;
}

int fr_socket_is(int64_t fd, int kinds) {
    lock_sockets();
    int result = (kind_of(fd) & kinds) != 0;
    unlock_sockets();
    return result;
}

int fr_socket_change(int64_t fd, int kinds, int to) {
    lock_sockets();
    int result = (kind_of(fd) & kinds) != 0;
    if (result) sockets[fd].kind = to;
    unlock_sockets();
    return result;
}

int fr_socket_remove(int64_t fd, int kinds) {
    return fr_socket_change(fd, kinds, 0);
}

const char *fr_socket_peer(int64_t fd) {
    lock_sockets();
    const char *peer = kind_of(fd) == SOCKET_UDP ? sockets[fd].peer : "";
    unlock_sockets();
    return peer;
}

void fr_socket_copy_peer(int64_t fd, char out[SOCKET_PEER_SIZE]) {
    lock_sockets();
    snprintf(out, SOCKET_PEER_SIZE, "%s", kind_of(fd) == SOCKET_UDP ? sockets[fd].peer : "");
    unlock_sockets();
}

void fr_socket_set_peer(int64_t fd, const char *peer) {
    lock_sockets();
    if (kind_of(fd) == SOCKET_UDP) snprintf(sockets[fd].peer, SOCKET_PEER_SIZE, "%s", peer);
    unlock_sockets();
}
