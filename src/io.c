#include "forge/io.h"
#include "forge/arena.h"
#include "text_buffer.h"
#include "error_util.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

static char *io_copy(const char *s, size_t len) {
    char *out = fr_arena_alloc(fr_arena_tls(), len + 1, 1);
    if (out) {
        if (len) memcpy(out, s, len);
        out[len] = '\0';
    }
    return out;
}

void fr_print_int(int64_t value) {
    printf("%lld", (long long)value);
}

void fr_print_str(const char *value) {
    if (value) fputs(value, stdout);
    fflush(stdout);
}

void fr_println(void) {
    putchar('\n');
    fflush(stdout);
}

void fr_print(const char *value) {
    if (value) fputs(value, stdout);
    fflush(stdout);
}

void fr_eprint(const char *value) {
    if (value) fputs(value, stderr);
}

void fr_eprintln(const char *value) {
    if (value) fputs(value, stderr);
    fputc('\n', stderr);
}

void fr_io_eprint_int(int64_t value) {
    fprintf(stderr, "%lld", (long long)value);
}

void fr_io_flush(void) {
    fflush(stdout);
}

void fr_io_flush_err(void) {
    fflush(stderr);
}

char *fr_io_read_line(void) {
    char buf[4096];
    if (!fgets(buf, sizeof(buf), stdin)) return io_copy("", 0);
    size_t len = strlen(buf);
    while (len && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) --len;
    return io_copy(buf, len);
}

int64_t fr_io_read_char(void) {
    int ch = fgetc(stdin);
    if (ch == EOF) return -1;
    return (int64_t)ch;
}

char *fr_io_read_stdin(void) {
    size_t cap = 4096, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return io_copy("", 0);
    char chunk[1024];
    for (;;) {
        char *dst = cap - len >= sizeof(chunk) ? buf + len : chunk;
        if (!fgets(dst, sizeof(chunk), stdin)) break;
        size_t n = strlen(dst);
        if (dst == chunk) {
            if (!text_reserve(&buf, &cap, len, n)) {
                free(buf);
                return io_copy("", 0);
            }
            memcpy(buf + len, chunk, n);
        }
        len += n;
    }
    char *out = io_copy(buf, len);
    free(buf);
    return out;
}

char *fr_io_prompt(const char *msg) {
    if (msg) fputs(msg, stdout);
    fflush(stdout);
    return fr_io_read_line();
}

int64_t fr_io_write_fd(int64_t fd, const char *text) {
    if (fd < 0 || fd > INT_MAX) {
        errno = EBADF;
        return -1;
    }
    if (!text) text = "";
    size_t n = strlen(text);
#if defined(_WIN32)
    int wrote = _write((int)fd, text, n > INT_MAX ? INT_MAX : (unsigned)n);
#else
    ssize_t wrote = write((int)fd, text, n);
#endif
    if (wrote < 0) return -1;
    return (int64_t)wrote;
}

char *fr_io_read_fd(int64_t fd, int64_t max_bytes) {
    if (fd < 0 || fd > INT_MAX) {
        char *empty = io_copy("", 0);
        if (empty) errno = EBADF;
        return empty;
    }
    if (max_bytes <= 0) max_bytes = 4096;
    if (max_bytes > 1024 * 1024) max_bytes = 1024 * 1024;
    char *buf = (char *)malloc((size_t)max_bytes + 1);
    if (!buf) return io_copy("", 0);
#if defined(_WIN32)
    int n = (int)_read((int)fd, buf, (unsigned)max_bytes);
#else
    ssize_t n = read((int)fd, buf, (size_t)max_bytes);
#endif
    if (n <= 0) {
        free(buf);
        return io_copy("", 0);
    }
    buf[n] = '\0';
    char *out = io_copy(buf, strlen(buf));
    free(buf);
    return out;
}

int64_t fr_io_stdin_fd(void) { return 0; }
int64_t fr_io_stdout_fd(void) { return 1; }
int64_t fr_io_stderr_fd(void) { return 2; }

int fr_io_try_read_line(const char **out, int64_t *err_code, const char **err_msg) {
    char buf[4096];
    errno = 0;
    if (!fgets(buf, sizeof(buf), stdin)) {
        if (ferror(stdin)) {
            int e = errno ? errno : EIO;
            fr_set_err(err_code, err_msg, e, NULL);
        } else {
            fr_set_err(err_code, err_msg, 0, "end of file");
        }
        return 0;
    }
    size_t len = strlen(buf);
    while (len && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) --len;
    char *copy = io_copy(buf, len);
    if (!copy) { fr_set_err(err_code, err_msg, ENOMEM, "out of memory"); return 0; }
    if (out) *out = copy;
    return 1;
}
