#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#include "forge/io.h"
#include "forge/os.h"
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#include <io.h>
#define test_fileno _fileno
#else
#include <unistd.h>
#define test_fileno fileno
#endif

int main(void) {
    FILE *fd_file = tmpfile();
    assert(fd_file);
    int fd = test_fileno(fd_file);
    assert(fd >= 0 && fr_io_write_fd(fd, "fd") == 2);
    assert(fseek(fd_file, 0, SEEK_SET) == 0);
    char *fd_text = fr_io_read_fd(fd, 2);
    assert(fd_text && strcmp(fd_text, "fd") == 0);
    assert(fclose(fd_file) == 0);

    const int64_t invalid_fds[] = {-1, INT64_MIN, INT64_MAX,
                                   (int64_t)INT_MAX + 1};
    for (size_t i = 0; i < sizeof(invalid_fds) / sizeof(invalid_fds[0]); ++i) {
        errno = 0;
        assert(fr_io_write_fd(invalid_fds[i], "x") == -1 && errno == EBADF);
        errno = 0;
        char *empty = fr_io_read_fd(invalid_fds[i], 1);
        assert(empty && *empty == '\0' && errno == EBADF);
    }

    char *path = fr_os_temp_file();
    assert(path);
    FILE *file = fopen(path, "wb");
    assert(file && fputs("first\r\n", file) >= 0);

    char block[1023];
    memset(block, 'a', sizeof(block));
    for (int i = 0; i < 4; ++i)
        assert(fwrite(block, 1, sizeof(block), file) == sizeof(block));
    /* The visible prefix still fits in the original buffer. The next
     * chunk crosses its capacity and must survive the reallocation. */
    block[0] = 'x';
    block[1] = '\0';
    assert(fwrite(block, 1, sizeof(block), file) == sizeof(block));
    memset(block, 'b', sizeof(block));
    assert(fwrite(block, 1, sizeof(block), file) == sizeof(block));
    assert(fputs("!\n", file) >= 0 && fclose(file) == 0);

    assert(freopen(path, "rb", stdin));
    char *line = fr_io_read_line();
    char *text = fr_io_read_stdin();
    assert(line && text && strlen(text) == 5 * sizeof(block) + 3);
    assert(strspn(text, "a") == 4 * sizeof(block));
    const char *tail = text + 4 * sizeof(block);
    assert(*tail == 'x' && strspn(tail + 1, "b") == sizeof(block));
    assert(strcmp(tail + 1 + sizeof(block), "!\n") == 0);
    char *empty = fr_io_read_stdin();
    assert(empty && *empty == '\0' && strcmp(line, "first") == 0);
    assert(fclose(stdin) == 0 && remove(path) == 0);
    return 0;
}
