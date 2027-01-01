#ifndef FORGE_UDP_H
#define FORGE_UDP_H

#include <stdint.h>

int64_t fr_udp_bind(int64_t port);
int64_t fr_udp_send(int64_t sock, const char *host, int64_t port, const char *data);
/* The caller frees the result. */
char *fr_udp_recv(int64_t sock);
/* Owned by the current arena until it is reset or destroyed; ends at the first
 * NUL byte of the datagram. */
char *fr_udp_recv_text(int64_t sock);
/* Last sender; "" before the first datagram and after close. */
const char *fr_udp_peer(int64_t sock);
/* Current-arena copy of fr_udp_peer; NULL on allocation failure. */
char *fr_udp_peer_text(int64_t sock);
void fr_udp_close(int64_t sock);

int fr_udp_try_send(int64_t sock, const char *host, int64_t port, const char *data, int64_t *out, int64_t *err_code, const char **err_msg);
int fr_udp_try_recv(int64_t sock, const char **out, int64_t *err_code, const char **err_msg);

#endif
