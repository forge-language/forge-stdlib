#include "forge/fs.h"
#include "forge/arena.h"
#include "forge/platform.h"
#include "text_buffer.h"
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

char *fr_fs_temp_path(const char *prefix, const char *suffix) {
    char path[4096];
    if (fr_make_temp_path(path, sizeof(path), prefix, suffix) != 0) return NULL;
    return fr_arena_strdup(fr_arena_tls(), path);
}
