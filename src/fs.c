#include "forge/fs.h"
#include "forge/arena.h"
#include "forge/platform.h"
#include "forge_runtime.h"
#include "text_buffer.h"
#include "error_util.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <direct.h>
#include <io.h>
#include <sys/stat.h>
#include <windows.h>
#define fr_mkdir(p) _mkdir(p)
typedef struct _stat64 fr_fs_stat_t;
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#define fr_mkdir(p) mkdir(p, 0755)
typedef struct stat fr_fs_stat_t;
#endif

static int fs_stat(const char *path, fr_fs_stat_t *st) {
    if (!path || !st) return -1;
#if defined(_WIN32)
    return _stat64(path, st);
#else
    return stat(path, st);
#endif
}

static char *read_bytes(const char *path, size_t *length) {
    if (!path) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0 || (uintmax_t)sz >= SIZE_MAX || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    int failed = n != (size_t)sz || fgetc(f) != EOF || ferror(f);
    buf[n] = '\0';
    if (fclose(f) != 0 || failed) { free(buf); return NULL; }
    if (length) *length = n;
    return buf;
}

char *fr_fs_read(const char *path) {
    return read_bytes(path, NULL);
}

char *fr_fs_read_text(const char *path) {
    return text_to_arena(fr_fs_read(path));
}

static int write_file(const char *path, const char *content, size_t length, const char *mode) {
    if (!path) return 0;
    FILE *f = fopen(path, mode);
    if (!f) return 0;
    int written = !length || fwrite(content, 1, length, f) == length;
    return fclose(f) == 0 && written;
}

int fr_fs_write(const char *path, const char *content) {
    return write_file(path, content, content ? strlen(content) : 0, "wb");
}

int fr_fs_append(const char *path, const char *content) {
    return write_file(path, content, content ? strlen(content) : 0, "ab");
}

int fr_fs_exists(const char *path) {
    fr_fs_stat_t st;
    return fs_stat(path, &st) == 0;
}

int fr_fs_remove(const char *path) {
    if (!path) return 0;
    return remove(path) == 0;
}

int64_t fr_fs_size(const char *path) {
    fr_fs_stat_t st;
    if (fs_stat(path, &st) != 0) return -1;
#if defined(_WIN32)
    if ((st.st_mode & _S_IFREG) == 0) return -1;
#else
    if (!S_ISREG(st.st_mode)) return -1;
#endif
    return (int64_t)st.st_size;
}

int fr_fs_is_file(const char *path) {
    fr_fs_stat_t st;
    if (fs_stat(path, &st) != 0) return 0;
#if defined(_WIN32)
    return (st.st_mode & _S_IFREG) != 0;
#else
    return S_ISREG(st.st_mode) ? 1 : 0;
#endif
}

int fr_fs_is_dir(const char *path) {
    fr_fs_stat_t st;
    if (fs_stat(path, &st) != 0) return 0;
#if defined(_WIN32)
    return (st.st_mode & _S_IFDIR) != 0;
#else
    return S_ISDIR(st.st_mode) ? 1 : 0;
#endif
}

int fr_fs_mkdir(const char *path) {
    if (!path || !*path) return 0;
    return fr_mkdir(path) == 0 ? 1 : 0;
}

int fr_fs_rename(const char *old_path, const char *new_path) {
    if (!old_path || !new_path) return 0;
    return rename(old_path, new_path) == 0 ? 1 : 0;
}

int fr_fs_copy(const char *src, const char *dst) {
    size_t length;
    char *data = read_bytes(src, &length);
    if (!data) return 0;
    int ok = write_file(dst, data, length, "wb");
    free(data);
    return ok;
}

static char *fs_list_grow(char *buf, size_t *cap, size_t *len, const char *name) {
    size_t nlen = strlen(name);
    /* The existing terminator has room for the optional newline. */
    if (!text_reserve(&buf, cap, *len + (*len != 0), nlen)) {
        free(buf);
        return NULL;
    }
    if (*len > 0) {
        buf[*len] = '\n';
        (*len)++;
    }
    memcpy(buf + *len, name, nlen);
    *len += nlen;
    buf[*len] = '\0';
    return buf;
}

char *fr_fs_list_dir(const char *path) {
    if (!path) return NULL;
#if defined(_WIN32)
    char local_pattern[1024];
    char *pattern = local_pattern;
    static const char suffix[] = "\\*";
    size_t plen = strlen(path);
    if (plen > SIZE_MAX - sizeof(suffix)) return NULL;
    size_t pattern_size = plen + sizeof(suffix);
    if (pattern_size > sizeof(local_pattern)) {
        pattern = (char *)malloc(pattern_size);
        if (!pattern) return NULL;
    }
    memcpy(pattern, path, plen);
    memcpy(pattern + plen, suffix, sizeof(suffix));
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    DWORD error = h == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    if (pattern != local_pattern) free(pattern);
    if (h == INVALID_HANDLE_VALUE) { SetLastError(error); return NULL; }
    size_t cap = 256, len = 0;
    char *out = (char *)malloc(cap);
    if (!out) { FindClose(h); return NULL; }
    out[0] = '\0';
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
        out = fs_list_grow(out, &cap, &len, fd.cFileName);
        if (!out) { FindClose(h); return NULL; }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return out;
#else
    DIR *d = opendir(path);
    if (!d) return NULL;
    size_t cap = 256, len = 0;
    char *out = (char *)malloc(cap);
    if (!out) { closedir(d); return NULL; }
    out[0] = '\0';
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        out = fs_list_grow(out, &cap, &len, ent->d_name);
        if (!out) { closedir(d); return NULL; }
    }
    closedir(d);
    return out;
#endif
}

char *fr_fs_list_dir_text(const char *path) {
    return text_to_arena(fr_fs_list_dir(path));
}

char *fr_fs_temp_path(const char *prefix, const char *suffix) {
    char path[4096];
    if (fr_make_temp_path(path, sizeof(path), prefix, suffix) != 0) return NULL;
    return fr_arena_strdup(fr_arena_tls(), path);
}

static char *read_bytes_err(const char *path, size_t *length, int64_t *err_code, const char **err_msg) {
    if (!path) { fr_set_err(err_code, err_msg, EINVAL, "invalid path"); return NULL; }
    FILE *f = fopen(path, "rb");
    if (!f) { fr_set_err(err_code, err_msg, errno ? errno : EIO, NULL); return NULL; }
    if (fseek(f, 0, SEEK_END) != 0) {
        int e = errno ? errno : EIO;
        fclose(f);
        fr_set_err(err_code, err_msg, e, NULL);
        return NULL;
    }
    long sz = ftell(f);
    if (sz < 0 || (uintmax_t)sz >= SIZE_MAX || fseek(f, 0, SEEK_SET) != 0) {
        int e = errno ? errno : EIO;
        fclose(f);
        fr_set_err(err_code, err_msg, e, NULL);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); fr_set_err(err_code, err_msg, ENOMEM, "out of memory"); return NULL; }
    size_t n = sz ? fread(buf, 1, (size_t)sz, f) : 0;
    int read_err = ferror(f) ? (errno ? errno : EIO) : 0;
    int extra = !read_err && n == (size_t)sz ? fgetc(f) : EOF;
    if (!read_err && ferror(f)) read_err = errno ? errno : EIO;
    int close_rc = fclose(f);
    int close_err = close_rc != 0 ? (errno ? errno : EIO) : 0;
    if (read_err || close_err || n != (size_t)sz || extra != EOF) {
        free(buf);
        fr_set_err(err_code, err_msg, read_err ? read_err : close_err ? close_err : EIO, NULL);
        return NULL;
    }
    buf[n] = '\0';
    if (length) *length = n;
    return buf;
}

int fr_fs_try_read(const char *path, const char **out, int64_t *err_code, const char **err_msg) {
    char *raw = read_bytes_err(path, NULL, err_code, err_msg);
    if (!raw) return 0;
    char *arena = text_to_arena(raw);
    if (!arena) { fr_set_err(err_code, err_msg, ENOMEM, "out of memory"); return 0; }
    if (out) *out = arena;
    return 1;
}

static int write_file_err(const char *path, const char *content, size_t length, const char *mode,
                          int64_t *out, int64_t *err_code, const char **err_msg) {
    if (!path) { fr_set_err(err_code, err_msg, EINVAL, "invalid path"); return 0; }
    FILE *f = fopen(path, mode);
    if (!f) { fr_set_err(err_code, err_msg, errno ? errno : EIO, NULL); return 0; }
    int err = 0;
    if (length && fwrite(content, 1, length, f) != length) err = errno ? errno : EIO;
    if (!err && fflush(f) != 0) err = errno ? errno : EIO;
    if (fclose(f) != 0 && !err) err = errno ? errno : EIO;
    if (err) { fr_set_err(err_code, err_msg, err, NULL); return 0; }
    if (out) *out = (int64_t)length;
    return 1;
}

int fr_fs_try_write(const char *path, const char *content, int64_t *out, int64_t *err_code, const char **err_msg) {
    return write_file_err(path, content, content ? strlen(content) : 0, "wb", out, err_code, err_msg);
}

int fr_fs_try_append(const char *path, const char *content, int64_t *out, int64_t *err_code, const char **err_msg) {
    return write_file_err(path, content, content ? strlen(content) : 0, "ab", out, err_code, err_msg);
}

int fr_fs_try_remove(const char *path, int64_t *out, int64_t *err_code, const char **err_msg) {
    if (!path) { fr_set_err(err_code, err_msg, EINVAL, "invalid path"); return 0; }
    if (remove(path) != 0) { fr_set_err(err_code, err_msg, errno ? errno : EIO, NULL); return 0; }
    if (out) *out = 1;
    return 1;
}

int fr_fs_try_rename(const char *old_path, const char *new_path, int64_t *out, int64_t *err_code, const char **err_msg) {
    if (!old_path || !new_path) { fr_set_err(err_code, err_msg, EINVAL, "invalid path"); return 0; }
    if (rename(old_path, new_path) != 0) { fr_set_err(err_code, err_msg, errno ? errno : EIO, NULL); return 0; }
    if (out) *out = 1;
    return 1;
}

int fr_fs_try_copy(const char *src, const char *dst, int64_t *out, int64_t *err_code, const char **err_msg) {
    size_t length = 0;
    char *data = read_bytes_err(src, &length, err_code, err_msg);
    if (!data) return 0;
    int ok = write_file_err(dst, data, length, "wb", out, err_code, err_msg);
    free(data);
    return ok;
}

int fr_fs_try_mkdir(const char *path, int64_t *out, int64_t *err_code, const char **err_msg) {
    if (!path || !*path) { fr_set_err(err_code, err_msg, EINVAL, "invalid path"); return 0; }
    if (fr_mkdir(path) != 0) { fr_set_err(err_code, err_msg, errno ? errno : EIO, NULL); return 0; }
    if (out) *out = 1;
    return 1;
}

int fr_fs_try_list_dir(const char *path, const char **out, int64_t *err_code, const char **err_msg) {
    if (!path) { fr_set_err(err_code, err_msg, EINVAL, "invalid path"); return 0; }
#if defined(_WIN32)
    char *raw = fr_fs_list_dir(path);
    if (!raw) {
        DWORD e = GetLastError();
        fr_set_err(err_code, err_msg, e ? (int64_t)e : ENOMEM, NULL);
        return 0;
    }
#else
    DIR *d = opendir(path);
    if (!d) { fr_set_err(err_code, err_msg, errno ? errno : EIO, NULL); return 0; }
    size_t cap = 256, len = 0;
    char *raw = (char *)malloc(cap);
    if (!raw) { closedir(d); fr_set_err(err_code, err_msg, ENOMEM, "out of memory"); return 0; }
    raw[0] = '\0';
    for (;;) {
        errno = 0;
        struct dirent *ent = readdir(d);
        if (!ent) {
            int e = errno;
            closedir(d);
            if (e) { free(raw); fr_set_err(err_code, err_msg, e, NULL); return 0; }
            break;
        }
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        raw = fs_list_grow(raw, &cap, &len, ent->d_name);
        if (!raw) { closedir(d); fr_set_err(err_code, err_msg, ENOMEM, "out of memory"); return 0; }
    }
#endif
    char *arena = text_to_arena(raw);
    if (!arena) { fr_set_err(err_code, err_msg, ENOMEM, "out of memory"); return 0; }
    if (out) *out = arena;
    return 1;
}

#ifdef FR_HAS_CORO_SUSPEND
static char *fs_heap_dup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *copy = (char *)malloc(n);
    if (copy) memcpy(copy, s, n);
    return copy;
}

typedef enum {
    FS_OFFLOAD_READ,
    FS_OFFLOAD_WRITE,
    FS_OFFLOAD_APPEND,
    FS_OFFLOAD_LIST_DIR,
    FS_OFFLOAD_REMOVE,
    FS_OFFLOAD_RENAME,
    FS_OFFLOAD_COPY,
    FS_OFFLOAD_MKDIR
} fs_offload_op_t;

typedef struct {
    fs_offload_op_t op;
    char *a;
    char *b;
    int ok;
    int64_t int_out;
    char *str_out;
    int64_t err_code;
    char *err_msg;
} fs_offload_ctx_t;

static void fs_offload_free(void *arg) {
    fs_offload_ctx_t *ctx = (fs_offload_ctx_t *)arg;
    if (!ctx) return;
    free(ctx->a);
    free(ctx->b);
    free(ctx->str_out);
    free(ctx->err_msg);
    free(ctx);
}

static void fs_offload_run(void *arg) {
    fs_offload_ctx_t *ctx = (fs_offload_ctx_t *)arg;
    const char *s_out = NULL;
    const char *msg = NULL;
    switch (ctx->op) {
    case FS_OFFLOAD_READ:
        ctx->ok = fr_fs_try_read(ctx->a, &s_out, &ctx->err_code, &msg);
        break;
    case FS_OFFLOAD_WRITE:
        ctx->ok = fr_fs_try_write(ctx->a, ctx->b, &ctx->int_out, &ctx->err_code, &msg);
        break;
    case FS_OFFLOAD_APPEND:
        ctx->ok = fr_fs_try_append(ctx->a, ctx->b, &ctx->int_out, &ctx->err_code, &msg);
        break;
    case FS_OFFLOAD_LIST_DIR:
        ctx->ok = fr_fs_try_list_dir(ctx->a, &s_out, &ctx->err_code, &msg);
        break;
    case FS_OFFLOAD_REMOVE:
        ctx->ok = fr_fs_try_remove(ctx->a, &ctx->int_out, &ctx->err_code, &msg);
        break;
    case FS_OFFLOAD_RENAME:
        ctx->ok = fr_fs_try_rename(ctx->a, ctx->b, &ctx->int_out, &ctx->err_code, &msg);
        break;
    case FS_OFFLOAD_COPY:
        ctx->ok = fr_fs_try_copy(ctx->a, ctx->b, &ctx->int_out, &ctx->err_code, &msg);
        break;
    case FS_OFFLOAD_MKDIR:
        ctx->ok = fr_fs_try_mkdir(ctx->a, &ctx->int_out, &ctx->err_code, &msg);
        break;
    }
    if (ctx->ok && (ctx->op == FS_OFFLOAD_READ || ctx->op == FS_OFFLOAD_LIST_DIR)) {
        ctx->str_out = fs_heap_dup(s_out ? s_out : "");
        if (!ctx->str_out) {
            ctx->ok = 0;
            ctx->err_code = ENOMEM;
        }
    } else if (!ctx->ok && msg) {
        ctx->err_msg = fs_heap_dup(msg);
    }
}

static int fs_offload_step(struct fr_coro *coro, fs_offload_op_t op, const char *a, const char *b,
                           int has_b, const char **str_out, int64_t *int_out,
                           int64_t *err_code, const char **err_msg, int *ok) {
    void *done = NULL;
    int pending = 0;
    if (fr_coro_offload_poll(coro, &done, &pending)) {
        fs_offload_ctx_t *ctx = (fs_offload_ctx_t *)done;
        if (ctx->ok) {
            if (str_out) {
                char *copy = text_copy(ctx->str_out ? ctx->str_out : "");
                if (!copy) {
                    fr_set_err(err_code, err_msg, ENOMEM, "out of memory");
                    if (ok) *ok = 0;
                    fs_offload_free(ctx);
                    return 1;
                }
                *str_out = copy;
            } else if (int_out) {
                *int_out = ctx->int_out;
            }
            if (ok) *ok = 1;
        } else {
            const char *m = ctx->err_msg ? text_copy(ctx->err_msg) : NULL;
            fr_set_err(err_code, err_msg, ctx->err_code ? ctx->err_code : ENOMEM,
                       m ? m : (ctx->err_msg ? "out of memory" : "system error"));
            if (ok) *ok = 0;
        }
        fs_offload_free(ctx);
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
    fs_offload_ctx_t *ctx = (fs_offload_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx || (a && !(ctx->a = fs_heap_dup(a))) || (has_b && b && !(ctx->b = fs_heap_dup(b)))) {
        fr_coro_offload_cancel_reserve(coro);
        fs_offload_free(ctx);
        fr_set_err(err_code, err_msg, ENOMEM, "out of memory");
        if (ok) *ok = 0;
        return 1;
    }
    ctx->op = op;
    if (fr_coro_offload_submit(coro, fs_offload_run, ctx, fs_offload_free) != 0) {
        fs_offload_free(ctx);
        fr_set_err(err_code, err_msg, ECANCELED, "scheduler stopping");
        if (ok) *ok = 0;
        return 1;
    }
    return 0;
}

int fr_fs_try_read_coro(struct fr_coro *coro, const char *path, const char **out, int64_t *err_code, const char **err_msg, int *ok) {
    return fs_offload_step(coro, FS_OFFLOAD_READ, path, NULL, 0, out, NULL, err_code, err_msg, ok);
}
int fr_fs_try_write_coro(struct fr_coro *coro, const char *path, const char *content, int64_t *out, int64_t *err_code, const char **err_msg, int *ok) {
    return fs_offload_step(coro, FS_OFFLOAD_WRITE, path, content, 1, NULL, out, err_code, err_msg, ok);
}
int fr_fs_try_append_coro(struct fr_coro *coro, const char *path, const char *content, int64_t *out, int64_t *err_code, const char **err_msg, int *ok) {
    return fs_offload_step(coro, FS_OFFLOAD_APPEND, path, content, 1, NULL, out, err_code, err_msg, ok);
}
int fr_fs_try_list_dir_coro(struct fr_coro *coro, const char *path, const char **out, int64_t *err_code, const char **err_msg, int *ok) {
    return fs_offload_step(coro, FS_OFFLOAD_LIST_DIR, path, NULL, 0, out, NULL, err_code, err_msg, ok);
}
int fr_fs_try_remove_coro(struct fr_coro *coro, const char *path, int64_t *out, int64_t *err_code, const char **err_msg, int *ok) {
    return fs_offload_step(coro, FS_OFFLOAD_REMOVE, path, NULL, 0, NULL, out, err_code, err_msg, ok);
}
int fr_fs_try_rename_coro(struct fr_coro *coro, const char *old_path, const char *new_path, int64_t *out, int64_t *err_code, const char **err_msg, int *ok) {
    return fs_offload_step(coro, FS_OFFLOAD_RENAME, old_path, new_path, 1, NULL, out, err_code, err_msg, ok);
}
int fr_fs_try_copy_coro(struct fr_coro *coro, const char *src, const char *dst, int64_t *out, int64_t *err_code, const char **err_msg, int *ok) {
    return fs_offload_step(coro, FS_OFFLOAD_COPY, src, dst, 1, NULL, out, err_code, err_msg, ok);
}
int fr_fs_try_mkdir_coro(struct fr_coro *coro, const char *path, int64_t *out, int64_t *err_code, const char **err_msg, int *ok) {
    return fs_offload_step(coro, FS_OFFLOAD_MKDIR, path, NULL, 0, NULL, out, err_code, err_msg, ok);
}
#endif
