#ifndef FORGE_SOCKETS_H
#define FORGE_SOCKETS_H

#include "forge/platform.h"
#include "forge/tcp.h"

/* Which descriptors callers of this library own, and as what. The lock is a
 * leaf: no function here calls out while holding it. */
enum {
    SOCKET_STREAM = FR_TCP_STREAM,
    SOCKET_LISTENER = FR_TCP_LISTENER,
    SOCKET_UDP = 4,
    SOCKET_HTTP_REQUEST = 8,
    SOCKET_HTTP_SERVER = 16,
};
#define SOCKET_PEER_SIZE 64

/* Records a descriptor the library just opened, replacing whatever a raw close
 * left behind. Returns 0, or -1 if out of memory. */
int fr_socket_add(int64_t fd, int kind);
/* Same for a caller's descriptor; also -1 if it is recorded as another kind. */
int fr_socket_adopt(int64_t fd, int kind);
int fr_socket_is(int64_t fd, int kinds);
/* These return 1 if fd was recorded as one of the kinds, else 0 without effect.
 * Remove before closing: the number can be reopened before the close returns. */
int fr_socket_change(int64_t fd, int kinds, int to);
int fr_socket_remove(int64_t fd, int kinds);

/* Last sender on a UDP socket, "" for any other descriptor. The storage is never
 * freed, but later receives on the same descriptor number overwrite it. */
const char *fr_socket_peer(int64_t fd);
void fr_socket_copy_peer(int64_t fd, char out[SOCKET_PEER_SIZE]);
void fr_socket_set_peer(int64_t fd, const char *peer);

/* Returns fd once recorded; closes it and returns -1 on failure. */
static inline int64_t socket_opened(fr_socket_t fd, int kind) {
    if (!fr_socket_add((int64_t)fd, kind)) return (int64_t)fd;
    fr_sock_close((int)fd);
    return -1;
}

/* Port 0 asks for an ephemeral port, so it is no destination. */
static inline int bind_port_valid(int64_t port) { return port >= 0 && port <= 65535; }
static inline int peer_port_valid(int64_t port) { return port >= 1 && port <= 65535; }

#endif
