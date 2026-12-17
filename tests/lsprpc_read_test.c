#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#include "forge/lsprpc.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

static void redirect(FILE *stream, FILE *replacement) {
    assert(fflush(replacement) == 0);
    rewind(replacement);
#if defined(_WIN32)
    assert(_dup2(_fileno(replacement), _fileno(stream)) == 0);
#else
    assert(dup2(fileno(replacement), fileno(stream)) == fileno(stream));
#endif
    clearerr(stream);
}

static FILE *input_file(const void *data, size_t size) {
    FILE *input = tmpfile();
    assert(input);
    assert(fwrite(data, 1, size, input) == size);
    redirect(stdin, input);
    return input;
}

static void check_empty(void) {
    assert(strcmp(fr_lsp_read_message(), "") == 0);
    assert(strcmp(fr_lsp_read_message(), "") == 0);
}

static void check_valid(void) {
    FILE *input = tmpfile();
    assert(input);
    fputs("Content-Length: 2\r\nX-Test: yes\r\n\r\n{}", input);
    fputs("content-length:\t5\n\nhello", input);
    fputs("Content-Length: 1048576\r\n\r\n", input);
    char chunk[1024];
    memset(chunk, 'x', sizeof(chunk));
    for (int i = 0; i < 1024; ++i)
        assert(fwrite(chunk, 1, sizeof(chunk), input) == sizeof(chunk));
    redirect(stdin, input);

    assert(strcmp(fr_lsp_read_message(), "{}") == 0);
    assert(strcmp(fr_lsp_read_message(), "hello") == 0);
    const char *body = fr_lsp_read_message();
    assert(strlen(body) == 1048576 && body[0] == 'x' && body[1048575] == 'x');
    check_empty();
    fclose(input);
}

static void check_writer(void) {
    static const char body[] = "{\r\n  \"ok\": true\r\n}";
    static const char expected[] =
        "Content-Length: 18\r\n\r\n{\r\n  \"ok\": true\r\n}";
    FILE *capture = tmpfile();
    assert(capture);
    redirect(stdout, capture);
#if defined(_WIN32)
    assert(_setmode(_fileno(stdout), _O_TEXT) != -1);
#endif
    fr_lsp_write_message(body);
#if defined(_WIN32)
    assert(_setmode(_fileno(stdout), _O_BINARY) == _O_TEXT);
#endif
    assert(fseek(capture, 0, SEEK_SET) == 0);
    char actual[sizeof(expected)];
    assert(fread(actual, 1, sizeof(expected) - 1, capture) == sizeof(expected) - 1);
    assert(memcmp(actual, expected, sizeof(expected) - 1) == 0);
    assert(fgetc(capture) == EOF);
    fclose(capture);
}

int main(int argc, char **argv) {
    if (argc == 1) {
        check_valid();
        return 0;
    }
    if (strcmp(argv[1], "writer") == 0) {
        check_writer();
        return 0;
    }

    FILE *input;
    if (strcmp(argv[1], "bad_length") == 0) {
        static const char data[] = "Content-Length: 2x\r\n\r\nokContent-Length: 2\r\n\r\n{}";
        input = input_file(data, sizeof(data) - 1);
    } else if (strcmp(argv[1], "missing_length") == 0) {
        static const char data[] = "X-Test: yes\r\n\r\nbodyContent-Length: 2\r\n\r\n{}";
        input = input_file(data, sizeof(data) - 1);
    } else if (strcmp(argv[1], "duplicate_length") == 0) {
        static const char data[] = "Content-Length: 2\r\nContent-Length: 2\r\n\r\n{}";
        input = input_file(data, sizeof(data) - 1);
    } else if (strcmp(argv[1], "zero_length") == 0) {
        static const char data[] = "Content-Length: 0\r\n\r\n";
        input = input_file(data, sizeof(data) - 1);
    } else if (strcmp(argv[1], "oversized") == 0) {
        static const char data[] = "Content-Length: 1048577\r\n\r\n";
        input = input_file(data, sizeof(data) - 1);
    } else if (strcmp(argv[1], "truncated") == 0) {
        static const char data[] = "Content-Length: 5\r\n\r\nabc";
        input = input_file(data, sizeof(data) - 1);
    } else if (strcmp(argv[1], "nul_body") == 0) {
        static const char data[] = "Content-Length: 2\r\n\r\na\0";
        input = input_file(data, sizeof(data) - 1);
    } else if (strcmp(argv[1], "nul_header") == 0) {
        static const char data[] = "Content-Length: 2\0\r\n\r\n{}";
        input = input_file(data, sizeof(data) - 1);
    } else if (strcmp(argv[1], "stray_cr") == 0) {
        static const char data[] = "Content-Length: 2\rX: yes\r\n\r\n{}";
        input = input_file(data, sizeof(data) - 1);
    } else if (strcmp(argv[1], "header_limit") == 0) {
        char data[8200];
        memset(data, 'a', sizeof(data));
        input = input_file(data, sizeof(data));
    } else {
        return 2;
    }
    check_empty();
    fclose(input);
    return 0;
}
