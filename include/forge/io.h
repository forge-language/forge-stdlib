#ifndef FORGE_IO_H
#define FORGE_IO_H

#include <stdint.h>

void fr_print_int(int64_t value);
void fr_print_str(const char *value);
void fr_println(void);
void fr_print(const char *value);
void fr_eprint(const char *value);
void fr_eprintln(const char *value);

void fr_io_eprint_int(int64_t value);
void fr_io_flush(void);
void fr_io_flush_err(void);

char *fr_io_read_line(void);
int64_t fr_io_read_char(void);
char *fr_io_read_stdin(void);
char *fr_io_prompt(const char *msg);

/* Descriptors outside [0, INT_MAX] return -1 with errno set to EBADF. */
int64_t fr_io_write_fd(int64_t fd, const char *text);
/* EOF and errors return an arena-allocated empty string, or NULL if allocation fails.
 * A descriptor outside [0, INT_MAX] sets EBADF when the empty string is returned. */
char *fr_io_read_fd(int64_t fd, int64_t max_bytes);

int64_t fr_io_stdin_fd(void);
int64_t fr_io_stdout_fd(void);
int64_t fr_io_stderr_fd(void);

int fr_io_try_read_line(const char **out, int64_t *err_code, const char **err_msg);

#endif
