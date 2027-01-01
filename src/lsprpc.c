#include "forge/lsprpc.h"
#include "text_buffer.h"
#include <stdio.h>
#include <string.h>
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif

#define FR_LSP_HEADER_LIMIT 8192
#define FR_LSP_BODY_LIMIT (1024 * 1024)
static char g_lsp_read_buf[FR_LSP_BODY_LIMIT + 1];
static int g_lsp_read_done;

static int fr_lsp_length_header(const char *s) {
    static const char lower[] = "content-length:";
    static const char upper[] = "CONTENT-LENGTH:";
    for (size_t i = 0; i < sizeof(lower) - 1; i++) {
        if (s[i] != lower[i] && s[i] != upper[i]) return 0;
    }
    return 1;
}

static int fr_lsp_read_header_line(char *line, size_t cap, size_t *total) {
    size_t remaining = FR_LSP_HEADER_LIMIT - *total;
    if (!remaining) return -1;
    if (cap > remaining + 1) cap = remaining + 1;
    if (!fgets(line, (int)cap, stdin)) return -1;
    size_t n = strlen(line);
    if (!n || line[n - 1] != '\n') return -1;
    *total += n;
    n--;
    if (n > 0 && line[n - 1] == '\r') n--;
    if (memchr(line, '\r', n)) return -1;
    line[n] = '\0';
    return (int)n;
}

static size_t fr_lsp_content_length(const char *p) {
    size_t length = 0;
    while (*p == ' ' || *p == '\t') p++;
    if (*p < '0' || *p > '9') return 0;
    while (*p >= '0' && *p <= '9') {
        length = length * 10 + (size_t)(*p++ - '0');
        if (length > FR_LSP_BODY_LIMIT) return 0;
    }
    while (*p == ' ' || *p == '\t') p++;
    return *p ? 0 : length;
}

const char *fr_lsp_read_message(void) {
    char line[FR_LSP_HEADER_LIMIT + 1];
    size_t total = 0, content_length = 0;

    g_lsp_read_buf[0] = '\0';
    if (g_lsp_read_done) return g_lsp_read_buf;

#if defined(_WIN32)
    static int binary_ready;
    if (!binary_ready) {
        int fd = _fileno(stdin);
        if (fd < 0 || _setmode(fd, _O_BINARY) == -1) goto fail;
        binary_ready = 1;
    }
#endif

    for (;;) {
        int length = fr_lsp_read_header_line(line, sizeof(line), &total);
        if (length < 0) goto fail;
        if (length == 0) break;
        if (fr_lsp_length_header(line)) {
            if (content_length) goto fail;
            content_length = fr_lsp_content_length(line + 15);
            if (!content_length) goto fail;
        }
    }
    if (!content_length) goto fail;
    if (fread(g_lsp_read_buf, 1, content_length, stdin) != content_length)
        goto fail;
    if (memchr(g_lsp_read_buf, '\0', content_length)) goto fail;
    g_lsp_read_buf[content_length] = '\0';
    return g_lsp_read_buf;

fail:
    g_lsp_read_done = 1;
    g_lsp_read_buf[0] = '\0';
    return g_lsp_read_buf;
}

void fr_lsp_write_message(const char *body) {
    if (!body) body = "";
    size_t len = strlen(body);
#if defined(_WIN32)
    if (fflush(stdout) == EOF) return;
    int fd = _fileno(stdout);
    if (fd < 0) return;
    int previous_mode = _setmode(fd, _O_BINARY);
    if (previous_mode < 0) return;
#endif
    fprintf(stdout, "Content-Length: %zu\r\n\r\n", len);
    fwrite(body, 1, len, stdout);
    fflush(stdout);
#if defined(_WIN32)
    _setmode(fd, previous_mode);
#endif
}

/* Incremental transport framing only. Never parses JSON or dispatches methods.
 * Do not mix lsp_read with lsp_poll on the same standard-input stream. */
#if !defined(_WIN32)
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
static unsigned char pending[FR_LSP_HEADER_LIMIT + FR_LSP_BODY_LIMIT];
static size_t pending_start, pending_size;
/* A nonzero offset describes a validated header in the current frame. */
static size_t body_offset, body_length;
static char message[FR_LSP_BODY_LIMIT + 1];
static int input_ready, input_eof, input_error;
static int fragmented_body;
static size_t header_scan = 3;

static int parse_header(const unsigned char *frame) {
    size_t header_end = 0;
    for (size_t i = header_scan; i < pending_size; i++) {
        if (frame[i - 3] == '\r' && frame[i - 2] == '\n' &&
            frame[i - 1] == '\r' && frame[i] == '\n') {
            header_end = i + 1; break;
        }
    }
    if (!header_end) {
        if (pending_size > header_scan) header_scan = pending_size;
        return pending_size >= FR_LSP_HEADER_LIMIT ? -2 : 0;
    }
    if (header_end > FR_LSP_HEADER_LIMIT) return -2;
    if (memchr(frame, 0, header_end)) return -2;
    char header[FR_LSP_HEADER_LIMIT + 1];
    memcpy(header, frame, header_end); header[header_end] = 0;
    size_t length = 0;
    char *line = header;
    while (*line) {
        char *end = strstr(line, "\r\n");
        if (!end) return -2;
        *end = 0;
        if (fr_lsp_length_header(line)) {
            if (length) return -2;
            length = fr_lsp_content_length(line + 15);
            if (!length) return -2;
        }
        line = end + 2;
    }
    if (!length) return -2;
    body_offset = header_end;
    body_length = length;
    return 1;
}

static int parse_frame(void) {
    const unsigned char *frame = pending + pending_start;
    if (!body_offset) {
        int header = parse_header(frame);
        if (header <= 0) return header;
    }
    if (pending_size < body_offset + body_length) return 0;
    if (memchr(frame + body_offset, 0, body_length)) return -2;
    memcpy(message, frame + body_offset, body_length); message[body_length] = 0;
    pending_size -= body_offset + body_length;
    pending_start += body_offset + body_length;
    body_offset = 0;
    fragmented_body = 0;
    header_scan = 3;
    return 1;
}

int64_t fr_lsp_poll(int64_t timeout_ms) {
    if (input_error) return input_error;
    if (!input_ready) {
        int flags = fcntl(STDIN_FILENO, F_GETFL);
        if (flags < 0 || fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK) < 0)
            return input_error = -2;
        input_ready = 1;
    }
    int frame = parse_frame();
    if (frame) { if (frame < 0) input_error = frame; return frame; }
    if (input_eof) return pending_size ? -2 : -1;
    struct pollfd fd = { STDIN_FILENO, POLLIN, 0 };
    int timeout = timeout_ms < 0 ? 0 : timeout_ms > 1000 ? 1000 : (int)timeout_ms;
    int ready = poll(&fd, 1, timeout);
    if (ready < 0) return errno == EINTR ? 0 : (input_error = -2);
    if (!ready) return 0;
    /* Keep coalesced frames in place until the next read needs the buffer. */
    if (pending_start) {
        if (pending_size) memmove(pending, pending + pending_start, pending_size);
        pending_start = 0;
    }
    size_t budget = 65536;
    const size_t chunk = 4096;
    int short_read = 0;
    while (budget) {
        size_t capacity = sizeof(pending) - pending_size;
        if (!capacity) return input_error = -2;
        size_t count = capacity < chunk ? capacity : chunk;
        if (body_offset && !fragmented_body) {
            size_t remaining = body_offset + body_length - pending_size;
            if (remaining >= 2 * chunk) count = remaining - remaining % chunk;
        }
        if (count > budget) count = budget;
        ssize_t got = read(STDIN_FILENO, pending + pending_size, count);
        if (got > 0) {
            short_read = count > chunk && (size_t)got <= chunk;
            pending_size += (size_t)got; budget -= (size_t)got;
            frame = parse_frame();
            if (frame) { if (frame < 0) input_error = frame; return frame; }
        } else if (!got) {
            input_eof = 1; return pending_size ? -2 : -1;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (short_read) fragmented_body = 1;
            return 0;
        } else return input_error = -2;
    }
    return 0;
}
const char *fr_lsp_message(void) { return message; }
#else
int64_t fr_lsp_poll(int64_t timeout_ms) { (void)timeout_ms; return -3; }
const char *fr_lsp_message(void) { return ""; }
#endif

char *fr_lsp_read_message_text(void) { return text_copy(fr_lsp_read_message()); }
char *fr_lsp_message_text(void) { return text_copy(fr_lsp_message()); }
