#undef NDEBUG
#include <assert.h>
#include <stdatomic.h>
#include "forge/handle.h"
#include "forge/string.h"
#include "forge/threading.h"
#include "forge/thread.h"
#include "forge/os.h"
#ifndef _WIN32
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#endif

static fr_arena_t *shared;
static atomic_int done, paused, resume, start;
static int64_t published, views[10000];
static fr_arena_t *provider(void) { return shared; }
static void pause_view(void) {
    paused = 1;
    while (!resume) fr_thread_yield();
}
extern void (*fr_test_view_hook)(void);
static void *construct(void *arg) {
    (void)arg;
    published = fr_str_view("paused");
    return NULL;
}
static void *race(void *arg) {
    (void)arg;
    views[0] = fr_str_view("race");
    start = 1;
    for (int i = 1; i < 10000; i++) views[i] = fr_str_view("race");
    return NULL;
}
static void *reset(void *arg) {
    fr_arena_reset(arg);
    done = 1;
    return NULL;
}
static void wait_closing(void) {
    while (fr_arena_enter_construct(shared)) {
        fr_arena_leave_construct(shared);
        assert(!done);
        fr_thread_yield();
    }
    assert(!done && !fr_str_builder());
}
static void fuzz(void) {
    uint64_t x = 7;
    for (int i = 0; i < 1000000; i++) {
        x = x * UINT64_C(6364136223846793005) + 1;
        int64_t h = (int64_t)x;
        assert(!fr_str_view_len(h) && fr_str_view_at(h, 0) == -1);
        assert(!fr_str_view_matches(h, 0, "") && !fr_str_view_sub(h, 0, 1));
        assert(!fr_str_view_append_byte(h, 65) && !fr_str_builder_char(h, 65));
        assert(!fr_str_builder_append(h, "x") && !fr_str_builder_append_view(h, h, 0, 1));
        assert(!fr_str_builder_finish(h) && !fr_str_builder_finish_take(h));
        assert(!fr_detail_str_builder_current(h) && fr_detail_str_view_at_unchecked(h, 0) == -1);
        assert(!fr_os_command_arg(h, "x") && fr_os_command_run(h) == 126);
        fr_os_command_free(h);
        fr_threading_mutex_lock(h);
        fr_threading_mutex_destroy(h);
        fr_threading_mutex_unlock(h);
        assert(fr_threading_join(h) == -1);
    }
}
int main(void) {
    shared = fr_arena_create(0);
    fr_arena_set_coro_provider(provider);
    int64_t m = fr_threading_mutex_create();
    assert(m > 0 && !fr_str_view_len(m));
    fr_threading_mutex_lock(m);
    fr_threading_mutex_destroy(m);
    fr_threading_mutex_unlock(m);
    fr_threading_mutex_lock(m);
    assert(!fr_handle_pin(m, FR_HANDLE_MUTEX));
    fr_arena_t *source = fr_arena_create(0);
    int64_t borrowed = fr_str_view(fr_arena_strdup(source, "external arena"));
    fr_arena_destroy(source);
    assert(!fr_str_view_len(borrowed));
    int64_t h = fr_str_view(fr_arena_strdup(shared, "bytes"));
    int64_t other = fr_str_view("other");
    fr_detail_str_view *p = fr_handle_pin(h, FR_HANDLE_VIEW);
    assert(p && fr_arena_try_reset(shared) == FR_HANDLE_SELF_PIN);
    assert(fr_str_view_len(other) == 5 && fr_str_view_len(h) == 5);
#ifndef _WIN32
    int fd[2], status;
    assert(!pipe(fd));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(fd[0]);
        assert(dup2(fd[1], 2) == 2);
        fr_arena_reset(shared);
        _exit(1);
    }
    close(fd[1]);
    char error[256] = {0};
    assert(read(fd[0], error, sizeof(error)-1) > 0);
    close(fd[0]);
    assert(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    assert(strstr(error, "forge: fatal: arena reset while this thread holds a pinned view"));
#endif
    fr_thread_t *a, *b;
    assert(!fr_thread_start(&a, race, NULL));
    while (!start) fr_thread_yield();
    assert(!fr_thread_start(&b, reset, shared));
    wait_closing();
    assert(!fr_thread_join(a) && views[0]);
    assert(!strcmp(p->data, "bytes") && !done);
    char *copy = fr_str_view_sub(h, 1, 3);
    assert(copy && !strcmp(copy, "yte"));
    fr_handle_unpin(h);
    assert(!fr_thread_join(b) && done && !fr_handle_pin(h, FR_HANDLE_VIEW));
    assert(fr_arena_strdup(shared, "overwrite") && !strcmp(copy, "yte"));
    for (int i = 0; i < 10000; i++) assert(!fr_handle_pin(views[i], FR_HANDLE_VIEW));
    done = 0;
    fr_test_view_hook = pause_view;
    assert(!fr_thread_start(&a, construct, NULL));
    while (!paused) fr_thread_yield();
    assert(!fr_thread_start(&b, reset, shared));
    wait_closing();
    resume = 1;
    assert(!fr_thread_join(a) && !published);
    assert(!fr_thread_join(b) && done);
    fr_test_view_hook = NULL;
    fr_arena_set_coro_provider(NULL);
    fr_arena_destroy(shared);
    fuzz();
}
