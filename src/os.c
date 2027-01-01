#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#endif
#include "forge/os.h"
#include "forge/arena.h"
#include "forge_runtime.h"
#include "os_internal.h"
#include "text_buffer.h"
#include "error_util.h"
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wchar.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

#define COMMAND_ARG_LIMIT 256
#define COMMAND_TEXT_LIMIT 65536
typedef struct {
    size_t argc;
    char *argv[COMMAND_ARG_LIMIT + 2];
} os_command_t;

/* Bounded inspection avoids allocating for unexpectedly large source strings. */
static char *command_copy(const char *text) {
    if (!text) return NULL;
    size_t len = 0;
    while (len <= COMMAND_TEXT_LIMIT && text[len]) len++;
    if (len > COMMAND_TEXT_LIMIT) return NULL;
    char *copy = malloc(len + 1);
    if (copy) memcpy(copy, text, len + 1);
    return copy;
}

#include "forge/handle.h"

static void command_destroy(void *ptr) {
    os_command_t *command = ptr;
    for (size_t i = 0; i < command->argc; i++) free(command->argv[i]);
    free(command);
}

int64_t fr_os_command(const char *program) {
    if (!program || !*program) return 0;
    os_command_t *command = calloc(1, sizeof(*command));
    if (!command) return 0;
    command->argv[0] = command_copy(program);
    if (!command->argv[0]) { free(command); return 0; }
    command->argc = 1;
    int64_t h = fr_handle_new(FR_HANDLE_COMMAND, command, command_destroy);
    if (!h) command_destroy(command);
    return h;
}

int64_t fr_os_command_arg(int64_t handle, const char *arg) {
    os_command_t *command = fr_handle_pin(handle, FR_HANDLE_COMMAND);
    if (!command) return 0;
    char *copy = command->argc <= COMMAND_ARG_LIMIT ? command_copy(arg) : NULL;
    if (copy) command->argv[command->argc++] = copy;
    fr_handle_unpin(handle);
    return copy != NULL;
}

void fr_os_command_free(int64_t handle) {
    if (!fr_handle_pin(handle, FR_HANDLE_COMMAND)) return;
    fr_handle_retire_deferred(handle);
    fr_handle_unpin(handle);
}

#ifdef _WIN32
static wchar_t *utf8_to_wide(const char *text) {
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, NULL, 0);
    if (!count) return NULL;
    wchar_t *out = malloc((size_t)count * sizeof(*out));
    if (out && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, out, count)) {
        free(out);
        out = NULL;
    }
    return out;
}

static char *wide_arena_path(const wchar_t *path) {
    int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1,
                                    NULL, 0, NULL, NULL);
    if (!count) return NULL;
    char *out = fr_arena_alloc(fr_arena_tls(), (size_t)count, 1);
    if (!out || !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1,
                                    out, count, NULL, NULL)) return NULL;
    return out;
}

/* Quote every argument using the Microsoft C runtime argv rules. Backslashes
 * double before quotes and the closing quote; elsewhere they remain literal. */
static wchar_t *command_line(const os_command_t *command) {
    const size_t cap = 32767;
    wchar_t *line = malloc(cap * sizeof(*line));
    if (!line) return NULL;
    size_t used = 0;
    for (size_t i = 0; i < command->argc; i++) {
        wchar_t *arg = utf8_to_wide(command->argv[i]);
        if (!arg) { free(line); return NULL; }
        size_t len = wcslen(arg);
        size_t quoted = 2, scan = 0;
        while (scan < len) {
            size_t slashes = 0;
            while (scan < len && arg[scan] == L'\\') { slashes++; scan++; }
            if (scan == len) quoted += slashes * 2;
            else if (arg[scan++] == L'"') quoted += slashes * 2 + 2;
            else quoted += slashes + 1;
        }
        size_t needed = quoted + (i ? 1 : 0);
        if (needed >= cap - used) { free(arg); free(line); return NULL; }
        if (i) line[used++] = L' ';
        line[used++] = L'"';
        size_t pos = 0;
        while (pos < len) {
            size_t slashes = 0;
            while (pos < len && arg[pos] == L'\\') { slashes++; pos++; }
            if (pos == len || arg[pos] == L'"') {
                for (size_t j = 0; j < slashes * 2; j++) line[used++] = L'\\';
                if (pos < len) { line[used++] = L'\\'; line[used++] = arg[pos++]; }
            } else {
                for (size_t j = 0; j < slashes; j++) line[used++] = L'\\';
                line[used++] = arg[pos++];
            }
        }
        line[used++] = L'"';
        free(arg);
    }
    line[used] = L'\0';
    return line;
}
#endif

#ifndef _WIN32
static int spawn_path(pid_t *child, const char *path, char **argv,
                      const posix_spawn_file_actions_t *actions) {
    int rc;
    do { rc = posix_spawn(child, path, actions, NULL, argv, environ); } while (rc == EINTR);
    return rc;
}

/* posix_spawnp may run ENOEXEC files through /bin/sh (macOS libc does; glibc
 * does not). Resolve PATH here and use posix_spawn, which never falls back, so
 * a shebang-less file fails the same way on every POSIX platform. */
static int spawn_no_shell(pid_t *child, char **argv,
                          const posix_spawn_file_actions_t *actions) {
    const char *name = argv[0];
    if (!*name) return ENOENT;
    if (strchr(name, '/')) return spawn_path(child, name, argv, actions);
    const char *path = getenv("PATH");
    if (!path || !*path) path = "/usr/bin:/bin";
    size_t name_len = strlen(name);
    int result = ENOENT;
    for (const char *dir = path;; dir++) {
        const char *end = strchr(dir, ':');
        size_t dir_len = end ? (size_t)(end - dir) : strlen(dir);
        char *full = malloc(dir_len + name_len + 3);
        if (!full) return ENOMEM;
        if (dir_len) memcpy(full, dir, dir_len); else full[dir_len++] = '.';
        full[dir_len] = '/';
        memcpy(full + dir_len + 1, name, name_len + 1);
        int rc = spawn_path(child, full, argv, actions);
        free(full);
        if (rc != ENOENT && rc != ENOTDIR && rc != EACCES) return rc;
        if (rc == EACCES) result = EACCES;
        if (!end) return result;
        dir = end;
    }
}
#endif

/* Keeps the first cap - 1 bytes and drains the rest so the child never blocks. */
static void capture_append(char *out, size_t cap, size_t *len, const char *buf, size_t n) {
    size_t room = cap - 1 - *len;
    if (n > room) n = room;
    memcpy(out + *len, buf, n);
    *len += n;
}

/* out == NULL inherits stdout; otherwise stdout is captured NUL-terminated. */
static int64_t command_exec(os_command_t *command, char *out, size_t cap) {
    size_t len = 0;
    if (out) out[0] = '\0';
#ifdef _WIN32
    wchar_t *line = command_line(command);
    if (!line) return 126;
    HANDLE read_end = NULL, write_end = NULL;
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), NULL, TRUE};
    if (out && (!CreatePipe(&read_end, &write_end, &inherit, 0) ||
                !SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0))) {
        if (read_end) CloseHandle(read_end);
        if (write_end) CloseHandle(write_end);
        free(line);
        return 126;
    }
    STARTUPINFOW startup = {0};
    PROCESS_INFORMATION process = {0};
    startup.cb = sizeof(startup);
    if (out) {
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        startup.hStdOutput = write_end;
        startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    }
    BOOL ok = CreateProcessW(NULL, line, NULL, NULL, out != NULL, 0, NULL, NULL, &startup, &process);
    DWORD error = ok ? 0 : GetLastError();
    free(line);
    if (write_end) CloseHandle(write_end);
    if (!ok) {
        if (read_end) CloseHandle(read_end);
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? 127 : 126;
    }
    CloseHandle(process.hThread);
    if (out) {
        char buf[4096];
        DWORD n;
        while (ReadFile(read_end, buf, sizeof(buf), &n, NULL) && n > 0)
            capture_append(out, cap, &len, buf, n);
        out[len] = '\0';
        CloseHandle(read_end);
    }
    DWORD code = 126;
    if (WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0)
        GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hProcess);
    return (int64_t)code;
#else
    int pipefd[2] = {-1, -1};
    posix_spawn_file_actions_t actions;
    if (out) {
        /* Close-on-exec keeps concurrent spawns from inheriting the write end;
         * dup2 in the child clears the flag on its stdout. */
        if (pipe(pipefd) != 0) return 126;
        if (fcntl(pipefd[0], F_SETFD, FD_CLOEXEC) < 0 || fcntl(pipefd[1], F_SETFD, FD_CLOEXEC) < 0 ||
            posix_spawn_file_actions_init(&actions) != 0) {
            close(pipefd[0]); close(pipefd[1]);
            return 126;
        }
        if (posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO) != 0) {
            posix_spawn_file_actions_destroy(&actions);
            close(pipefd[0]); close(pipefd[1]);
            return 126;
        }
    }
    pid_t child;
    int rc = spawn_no_shell(&child, command->argv, out ? &actions : NULL);
    if (out) {
        posix_spawn_file_actions_destroy(&actions);
        close(pipefd[1]);
        if (rc == 0) {
            char buf[4096];
            ssize_t n;
            do {
                n = read(pipefd[0], buf, sizeof(buf));
                if (n > 0) capture_append(out, cap, &len, buf, (size_t)n);
            } while (n > 0 || (n < 0 && errno == EINTR));
            out[len] = '\0';
        }
        close(pipefd[0]);
    }
    if (rc != 0) return rc == ENOENT || rc == ENOTDIR ? 127 : 126;
    int status;
    pid_t waited;
    do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
    if (waited < 0) return 126;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 126;
#endif
}

static int64_t command_run_pinned(int64_t handle, char *out, size_t cap) {
    os_command_t *command = fr_handle_pin(handle, FR_HANDLE_COMMAND);
    if (!command) return 126;
    int64_t result = command_exec(command, out, cap);
    fr_handle_unpin(handle);
    return result;
}

int64_t fr_os_command_run(int64_t handle) {
    return command_run_pinned(handle, NULL, 0);
}

int64_t fr_os_command_capture(int64_t handle, char *out, size_t cap) {
    return command_run_pinned(handle, out, cap);
}

int fr_os_try_command_run(int64_t handle, int64_t *out, int64_t *err_code, const char **err_msg) {
    os_command_t *command = fr_handle_pin(handle, FR_HANDLE_COMMAND);
    if (!command) { fr_set_err(err_code, err_msg, EINVAL, "invalid command handle"); return 0; }
#ifdef _WIN32
    wchar_t *line = command_line(command);
    if (!line) {
        fr_handle_unpin(handle);
        fr_set_err(err_code, err_msg, ENOMEM, "invalid command line");
        return 0;
    }
    STARTUPINFOW startup = {0};
    PROCESS_INFORMATION process = {0};
    startup.cb = sizeof(startup);
    BOOL ok = CreateProcessW(NULL, line, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process);
    DWORD error = ok ? 0 : GetLastError();
    free(line);
    if (!ok) {
        fr_handle_unpin(handle);
        fr_set_err(err_code, err_msg, (int64_t)error, NULL);
        return 0;
    }
    CloseHandle(process.hThread);
    DWORD code = 0;
    if (WaitForSingleObject(process.hProcess, INFINITE) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(process.hProcess, &code)) {
        DWORD werr = GetLastError();
        CloseHandle(process.hProcess);
        fr_handle_unpin(handle);
        fr_set_err(err_code, err_msg, (int64_t)werr, NULL);
        return 0;
    }
    CloseHandle(process.hProcess);
    fr_handle_unpin(handle);
    if (out) *out = (int64_t)code;
    return 1;
#else
    pid_t child;
    int rc = spawn_no_shell(&child, command->argv, NULL);
    fr_handle_unpin(handle);
    if (rc != 0) { fr_set_err(err_code, err_msg, rc, NULL); return 0; }
    int status;
    pid_t waited;
    do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
    if (waited < 0) { fr_set_err(err_code, err_msg, errno ? errno : EIO, NULL); return 0; }
    int64_t code = WIFEXITED(status) ? WEXITSTATUS(status)
                 : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 126;
    if (out) *out = code;
    return 1;
#endif
}

char *fr_os_temp_file(void) {
#ifdef _WIN32
    wchar_t directory[MAX_PATH], path[MAX_PATH];
    DWORD len = GetTempPathW(MAX_PATH, directory);
    if (!len || len >= MAX_PATH || !GetTempFileNameW(directory, L"frg", 0, path)) return NULL;
    char *out = wide_arena_path(path);
    if (!out) DeleteFileW(path);
    return out;
#else
    char path[] = "/tmp/forge-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return NULL;
    /* Retrying close after EINTR can close an unrelated descriptor on Linux. */
    if (close(fd) < 0 && errno != EINTR) { unlink(path); return NULL; }
    char *out = fr_arena_strdup(fr_arena_tls(), path);
    if (!out) unlink(path);
    return out;
#endif
}

char *fr_os_executable_path(void) {
#ifdef _WIN32
    for (DWORD cap = 256; cap <= 32768; cap *= 2) {
        wchar_t *path = malloc((size_t)cap * sizeof(*path));
        if (!path) return NULL;
        DWORD len = GetModuleFileNameW(NULL, path, cap);
        if (len && len < cap) {
            char *out = wide_arena_path(path);
            free(path);
            return out;
        }
        free(path);
        if (!len) return NULL;
    }
    return NULL;
#elif defined(__linux__)
    for (size_t cap = 256; cap <= 1024 * 1024; cap *= 2) {
        char *path = malloc(cap + 1);
        if (!path) return NULL;
        ssize_t len = readlink("/proc/self/exe", path, cap);
        if (len >= 0 && (size_t)len < cap) {
            path[len] = '\0';
            char *out = fr_arena_strdup(fr_arena_tls(), path);
            free(path);
            return out;
        }
        free(path);
        if (len < 0) return NULL;
    }
    return NULL;
#elif defined(__APPLE__)
    uint32_t cap = 0;
    _NSGetExecutablePath(NULL, &cap);
    if (!cap) return NULL;
    char *path = malloc(cap);
    if (!path) return NULL;
    char *out = NULL;
    if (_NSGetExecutablePath(path, &cap) == 0) {
        char *resolved = realpath(path, NULL);
        if (resolved) { out = fr_arena_strdup(fr_arena_tls(), resolved); free(resolved); }
    }
    free(path);
    return out;
#else
    return NULL;
#endif
}

int64_t fr_os_same_file(const char *left, const char *right) {
    if (!left || !right) return 0;
#ifdef _WIN32
    wchar_t *left_path = utf8_to_wide(left), *right_path = utf8_to_wide(right);
    if (!left_path || !right_path) { free(left_path); free(right_path); return 0; }
    DWORD shared = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE a = CreateFileW(left_path, FILE_READ_ATTRIBUTES, shared, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    HANDLE b = CreateFileW(right_path, FILE_READ_ATTRIBUTES, shared, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(left_path);
    free(right_path);
    BY_HANDLE_FILE_INFORMATION ai, bi;
    int same = a != INVALID_HANDLE_VALUE && b != INVALID_HANDLE_VALUE &&
        GetFileInformationByHandle(a, &ai) && GetFileInformationByHandle(b, &bi) &&
        ai.dwVolumeSerialNumber == bi.dwVolumeSerialNumber &&
        ai.nFileIndexHigh == bi.nFileIndexHigh && ai.nFileIndexLow == bi.nFileIndexLow;
    if (a != INVALID_HANDLE_VALUE) CloseHandle(a);
    if (b != INVALID_HANDLE_VALUE) CloseHandle(b);
    return same;
#else
    struct stat a, b;
    return stat(left, &a) == 0 && stat(right, &b) == 0 &&
        a.st_dev == b.st_dev && a.st_ino == b.st_ino;
#endif
}

static int g_argc = 0;
static char **g_argv = NULL;

void fr_os_set_args(int argc, char **argv) {
    g_argc = argc;
    g_argv = argv;
}

void fr_os_exit(int64_t code) {
    exit((int)code);
}

const char *fr_os_getenv(const char *name) {
    if (!name) return "";
    const char *v = getenv(name);
    return v ? v : "";
}

int64_t fr_os_argc(void) {
    return g_argc;
}

const char *fr_os_argv(int64_t index) {
    if (index < 0 || index >= g_argc || !g_argv) return "";
    return g_argv[index] ? g_argv[index] : "";
}

#ifdef FR_HAS_CORO_SUSPEND
typedef struct {
    int64_t handle;
    int ok;
    int64_t out;
    int64_t err_code;
    char *err_msg;
} os_cmd_offload_t;

static void os_cmd_offload_free(void *arg) {
    os_cmd_offload_t *ctx = (os_cmd_offload_t *)arg;
    if (!ctx) return;
    free(ctx->err_msg);
    free(ctx);
}

static void os_cmd_offload_run(void *arg) {
    os_cmd_offload_t *ctx = (os_cmd_offload_t *)arg;
    const char *msg = NULL;
    ctx->ok = fr_os_try_command_run(ctx->handle, &ctx->out, &ctx->err_code, &msg);
    if (!ctx->ok && msg) {
        size_t n = strlen(msg) + 1;
        ctx->err_msg = (char *)malloc(n);
        if (ctx->err_msg) memcpy(ctx->err_msg, msg, n);
    }
}

int fr_os_try_command_run_coro(struct fr_coro *coro, int64_t handle, int64_t *out,
                               int64_t *err_code, const char **err_msg, int *ok) {
    void *done = NULL;
    int pending = 0;
    if (fr_coro_offload_poll(coro, &done, &pending)) {
        os_cmd_offload_t *ctx = (os_cmd_offload_t *)done;
        if (ctx->ok) {
            if (out) *out = ctx->out;
            if (ok) *ok = 1;
        } else {
            const char *m = ctx->err_msg ? text_copy(ctx->err_msg) : NULL;
            fr_set_err(err_code, err_msg, ctx->err_code ? ctx->err_code : ENOMEM,
                       m ? m : (ctx->err_msg ? "out of memory" : "system error"));
            if (ok) *ok = 0;
        }
        os_cmd_offload_free(ctx);
        return 1;
    }
    if (pending) return 0;
    int r = fr_coro_offload_reserve(coro);
    if (r == 0) return 0;
    if (r < 0) {
        fr_set_err(err_code, err_msg, ECANCELED, "scheduler stopping");
        if (ok) *ok = 0;
        return 1;
    }
    os_cmd_offload_t *ctx = (os_cmd_offload_t *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        fr_coro_offload_cancel_reserve(coro);
        fr_set_err(err_code, err_msg, ENOMEM, "out of memory");
        if (ok) *ok = 0;
        return 1;
    }
    ctx->handle = handle;
    if (fr_coro_offload_submit(coro, os_cmd_offload_run, ctx, os_cmd_offload_free) != 0) {
        os_cmd_offload_free(ctx);
        fr_set_err(err_code, err_msg, ECANCELED, "scheduler stopping");
        if (ok) *ok = 0;
        return 1;
    }
    return 0;
}
#endif
