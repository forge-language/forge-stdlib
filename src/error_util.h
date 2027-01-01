#ifndef FORGE_STDLIB_ERROR_UTIL_H
#define FORGE_STDLIB_ERROR_UTIL_H

#include "forge/arena.h"
#include <errno.h>
#include <stdint.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#endif

static inline void fr_set_err(int64_t *err_code, const char **err_msg, int64_t code, const char *fallback) {
    if (err_code) *err_code = code;
    if (!err_msg) return;
    if (fallback) {
        *err_msg = fallback;
        return;
    }
    char buf[256];
    buf[0] = '\0';
#if defined(_WIN32)
    if (code > 0 && FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                   NULL, (DWORD)code, 0, buf, (DWORD)sizeof(buf), NULL)) {
        size_t n = strlen(buf);
        while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
    } else if (code > 0) {
        strerror_s(buf, sizeof(buf), (int)code);
    }
#elif defined(__GLIBC__) && (defined(_GNU_SOURCE) || (!defined(_POSIX_C_SOURCE) && !defined(_XOPEN_SOURCE)))
    const char *s = strerror_r((int)code, buf, sizeof(buf));
    if (s && s != buf) {
        size_t n = strlen(s);
        if (n >= sizeof(buf)) n = sizeof(buf) - 1;
        memcpy(buf, s, n);
        buf[n] = '\0';
    }
#else
    if (strerror_r((int)code, buf, sizeof(buf)) != 0) buf[0] = '\0';
#endif
    if (!buf[0]) {
        *err_msg = "system error";
        return;
    }
    char *copy = fr_arena_strdup(fr_arena_tls(), buf);
    *err_msg = copy ? copy : "out of memory";
}

#endif
