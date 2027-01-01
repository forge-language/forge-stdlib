#ifndef FORGE_LSPRPC_H
#define FORGE_LSPRPC_H
#include <stdint.h>

/* Returns the next complete 1..1 MiB body, accepting LF or CRLF headers.
 * Empty means EOF or a framing/I/O error; the reader then stays empty without
 * consuming more input. Headers are limited to 8 KiB. Do not mix with poll. */
const char *fr_lsp_read_message(void);
void fr_lsp_write_message(const char *body);

/* poll: 1 complete frame, 0 incomplete/no input, -1 clean EOF,
 * -2 invalid/truncated input or I/O error, -3 unsupported platform.
 * Header bound 8 KiB, body bound 1 MiB. Do not mix with lsp_read. */
int64_t fr_lsp_poll(int64_t timeout_ms);
const char *fr_lsp_message(void);
/* Current-arena copies of fr_lsp_read_message and fr_lsp_message; NULL on
 * allocation failure. */
char *fr_lsp_read_message_text(void);
char *fr_lsp_message_text(void);

#endif
