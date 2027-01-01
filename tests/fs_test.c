#include "forge/fs.h"
#include "forge/os.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define TEST_PATH_SEPARATOR '\\'
#define remove_dir _rmdir
#else
#include <sys/stat.h>
#include <unistd.h>
#define TEST_PATH_SEPARATOR '/'
#define remove_dir rmdir
#endif

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static void check_dir_listing(const char *dir) {
    size_t child_size = strlen(dir) + sizeof("/entry");
    char *child = (char *)malloc(child_size);
    CHECK(child);
    int n = snprintf(child, child_size, "%s%centry", dir, TEST_PATH_SEPARATOR);
    CHECK(n > 0 && (size_t)n < child_size);

    char *list = fr_fs_list_dir(dir);
    CHECK(list && list[0] == '\0');
    free(list);
    CHECK(fr_fs_mkdir(child));
    list = fr_fs_list_dir(dir);
    CHECK(list && strcmp(list, "entry") == 0);
    free(list);
    CHECK(remove_dir(child) == 0);
    free(child);
}

static void check_dir_listing_contract(void) {
    const char *temp = fr_os_temp_file();
    CHECK(temp && fr_fs_remove(temp));
    CHECK(!fr_fs_list_dir(temp));
    CHECK(fr_fs_mkdir(temp));
    check_dir_listing(temp);

#ifdef _WIN32
    static const size_t boundary_lengths[] = { 1021, 1022, 1023, 1024, 1030 };
    size_t len = strlen(temp);
    char *path = (char *)malloc(boundary_lengths[4] + 1);
    char *child = (char *)malloc(len + sizeof("\\entry"));
    CHECK(path && child);
    memcpy(path, temp, len);
    int n = snprintf(child, len + sizeof("\\entry"), "%s\\entry", temp);
    CHECK(n > 0 && (size_t)n < len + sizeof("\\entry") && fr_fs_mkdir(child));
    for (size_t i = 0; i < sizeof(boundary_lengths) / sizeof(boundary_lengths[0]); i++) {
        size_t target = boundary_lengths[i];
        memset(path + len, TEST_PATH_SEPARATOR, target - len);
        path[target] = '\0';
        char *pattern = (char *)malloc(target + sizeof("\\*"));
        CHECK(pattern);
        memcpy(pattern, path, target);
        memcpy(pattern + target, "\\*", sizeof("\\*"));
        WIN32_FIND_DATAA fd;
        HANDLE native = FindFirstFileA(pattern, &fd);
        free(pattern);
        char *list = fr_fs_list_dir(path);
        if (native != INVALID_HANDLE_VALUE) {
            FindClose(native);
            CHECK(list && strcmp(list, "entry") == 0);
        }
        else CHECK(!list);
        free(list);
    }
    CHECK(remove_dir(child) == 0);
    free(child);
    free(path);
#endif
    CHECK(remove_dir(temp) == 0);
}

int main(void) {
    const char *path = fr_os_temp_file();
    CHECK(path && fr_fs_exists(path));
    CHECK(fr_fs_write(path, "first"));
    CHECK(fr_fs_append(path, " second"));
    CHECK(fr_fs_size(path) == 12);
    CHECK(fr_fs_is_file(path));
    CHECK(!fr_fs_is_dir(path));
    char *data = fr_fs_read(path);
    CHECK(data && strcmp(data, "first second") == 0);
    free(data);
    CHECK(fr_fs_write(path, ""));
    CHECK(fr_fs_size(path) == 0);
    data = fr_fs_read(path);
    CHECK(data && data[0] == '\0');
    free(data);
    const char *copy = fr_os_temp_file();
    CHECK(copy && fr_fs_copy(path, copy) && fr_fs_size(copy) == 0);
    const unsigned char bytes[] = { 0, 0x61, 0xff, 0 };
    FILE *binary = fopen(path, "wb");
    CHECK(binary && fwrite(bytes, 1, sizeof(bytes), binary) == sizeof(bytes));
    CHECK(fclose(binary) == 0);
    CHECK(fr_fs_copy(path, copy) && fr_fs_copy(copy, copy));
    CHECK(fr_fs_size(copy) == (int64_t)sizeof(bytes));
    data = fr_fs_read(copy);
    CHECK(data && memcmp(data, bytes, sizeof(bytes)) == 0);
    free(data);
    CHECK(fr_fs_remove(copy));
    CHECK(fr_fs_remove(path));
    CHECK(!fr_fs_read(path));
    CHECK(!fr_fs_write(NULL, "data"));
#ifdef __linux__
    CHECK(!fr_fs_write("/dev/full", "buffered"));
    CHECK(!fr_fs_append("/dev/full", "buffered"));
#endif
    CHECK(!fr_fs_list_dir(NULL));
    check_dir_listing_contract();

    const char *text = NULL;
    const char *msg = NULL;
    int64_t code = 0, out = 0;
    CHECK(!fr_fs_try_read(path, &text, &code, &msg) && code == ENOENT && msg && *msg);
    CHECK(fr_fs_try_write(path, "", &out, &code, &msg) && out == 0);
    CHECK(fr_fs_try_read(path, &text, &code, &msg) && text && text[0] == '\0');
    CHECK(fr_fs_try_append(path, "abc", &out, &code, &msg) && out == 3);
    CHECK(fr_fs_try_read(path, &text, &code, &msg) && text && strcmp(text, "abc") == 0);
    CHECK(fr_fs_try_copy(path, copy, &out, &code, &msg) && out == 3);
    CHECK(fr_fs_try_remove(copy, &out, &code, &msg) && out == 1);
    CHECK(fr_fs_try_rename(path, copy, &out, &code, &msg) && out == 1);
#if !defined(_WIN32)
    if (geteuid() != 0) {
        CHECK(chmod(copy, 0) == 0);
        CHECK(!fr_fs_try_read(copy, &text, &code, &msg) && code == EACCES && msg && *msg);
        CHECK(chmod(copy, 0600) == 0);
    }
#endif
    CHECK(fr_fs_try_remove(copy, &out, &code, &msg) && out == 1);
    CHECK(!fr_fs_try_remove(copy, &out, &code, &msg) && code == ENOENT);
    CHECK(fr_fs_try_mkdir(path, &out, &code, &msg) && out == 1);
    CHECK(fr_fs_try_list_dir(path, &text, &code, &msg) && text && text[0] == '\0');
    CHECK(remove_dir(path) == 0);
#ifdef __linux__
    CHECK(!fr_fs_try_write("/dev/full", "buffered", &out, &code, &msg) && code == ENOSPC);
    CHECK(!fr_fs_try_append("/dev/full", "buffered", &out, &code, &msg) && code == ENOSPC);
#endif
    puts("filesystem tests passed");
    return 0;
}
