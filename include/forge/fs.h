#ifndef FORGE_FS_H
#define FORGE_FS_H

#include <stdint.h>

char *fr_fs_read(const char *path);
int fr_fs_write(const char *path, const char *content);
int fr_fs_append(const char *path, const char *content);
int fr_fs_exists(const char *path);
int fr_fs_remove(const char *path);
int64_t fr_fs_size(const char *path);
int fr_fs_is_file(const char *path);
int fr_fs_is_dir(const char *path);
int fr_fs_mkdir(const char *path);
int fr_fs_rename(const char *old_path, const char *new_path);
int fr_fs_copy(const char *src, const char *dst);
char *fr_fs_list_dir(const char *path);
char *fr_fs_temp_path(const char *prefix, const char *suffix);

/* fr_fs_read and fr_fs_list_dir results are malloc'd; the caller frees them.
 * *_text results belong to the current arena (do not free) and end at the first
 * NUL byte, as does fr_fs_temp_path's arena-backed result. NULL means failure. */
char *fr_fs_read_text(const char *path);
char *fr_fs_list_dir_text(const char *path);

int fr_fs_try_read(const char *path, const char **out, int64_t *err_code, const char **err_msg);
int fr_fs_try_write(const char *path, const char *content, int64_t *out, int64_t *err_code, const char **err_msg);
int fr_fs_try_append(const char *path, const char *content, int64_t *out, int64_t *err_code, const char **err_msg);
int fr_fs_try_list_dir(const char *path, const char **out, int64_t *err_code, const char **err_msg);
int fr_fs_try_remove(const char *path, int64_t *out, int64_t *err_code, const char **err_msg);
int fr_fs_try_rename(const char *old_path, const char *new_path, int64_t *out, int64_t *err_code, const char **err_msg);
int fr_fs_try_copy(const char *src, const char *dst, int64_t *out, int64_t *err_code, const char **err_msg);
int fr_fs_try_mkdir(const char *path, int64_t *out, int64_t *err_code, const char **err_msg);

struct fr_coro;
int fr_fs_try_read_coro(struct fr_coro *coro, const char *path, const char **out, int64_t *err_code, const char **err_msg, int *ok);
int fr_fs_try_write_coro(struct fr_coro *coro, const char *path, const char *content, int64_t *out, int64_t *err_code, const char **err_msg, int *ok);
int fr_fs_try_append_coro(struct fr_coro *coro, const char *path, const char *content, int64_t *out, int64_t *err_code, const char **err_msg, int *ok);
int fr_fs_try_list_dir_coro(struct fr_coro *coro, const char *path, const char **out, int64_t *err_code, const char **err_msg, int *ok);
int fr_fs_try_remove_coro(struct fr_coro *coro, const char *path, int64_t *out, int64_t *err_code, const char **err_msg, int *ok);
int fr_fs_try_rename_coro(struct fr_coro *coro, const char *old_path, const char *new_path, int64_t *out, int64_t *err_code, const char **err_msg, int *ok);
int fr_fs_try_copy_coro(struct fr_coro *coro, const char *src, const char *dst, int64_t *out, int64_t *err_code, const char **err_msg, int *ok);
int fr_fs_try_mkdir_coro(struct fr_coro *coro, const char *path, int64_t *out, int64_t *err_code, const char **err_msg, int *ok);

#endif
