#include "forge/thread.h"
#include "forge/threading.h"
#include <assert.h>
#include <stdlib.h>
#include <pthread.h>

/* Keep accepted callbacks until join so registry capacity can be exercised
 * without creating hundreds of OS threads. */
typedef struct { fr_thread_fn run; void *arg; } pending_t;
static int starts, completed, fail_start;
int __wrap_fr_thread_start(fr_thread_t **out, fr_thread_fn run, void *arg) {
    starts++;
    if (fail_start) return -1;
    pending_t *pending = malloc(sizeof(*pending));
    assert(pending);
    *pending = (pending_t){run, arg};
    *out = (fr_thread_t *)pending;
    return 0;
}
int __wrap_fr_thread_join(fr_thread_t *thread) {
    pending_t *pending = (pending_t *)thread;
    pending->run(pending->arg);
    free(pending);
    return 0;
}
void __wrap_fr_thread_detach(fr_thread_t *thread) {
    (void)__wrap_fr_thread_join(thread);
}
static int64_t count(int64_t value) {
    assert(value == 41);
    completed++;
    return 0;
}
static int64_t replacement;
static void *reuse_during_join(void *arg) {
    (void)arg;
    replacement = fr_threading_spawn(count, 41);
    assert(replacement > 0);
    return NULL;
}
static int64_t join_while_spawning(int64_t value) {
    pthread_t spawner;
    assert(value == 0);
    assert(pthread_create(&spawner, NULL, reuse_during_join, NULL) == 0);
    assert(pthread_join(spawner, NULL) == 0);
    return 0;
}
static int next_join;
static int64_t record_join_order(int64_t handle) {
    assert(handle == next_join++);
    return 0;
}
int main(void) {
    fail_start = 1;
    assert(fr_threading_spawn(count, 42) == -1);
    fail_start = 0;
    enum { slots = 256 };
    int64_t handles[slots];
    for (int i = 0; i < slots; i++) {
        handles[i] = fr_threading_spawn(count, 41);
        assert(handles[i] > 0);
    }
    assert(fr_threading_spawn(count, 42) == -1);
    assert(starts == slots + 1);
    assert(fr_threading_join(handles[212]) == 0);
    assert(fr_threading_join(handles[7]) == 0);
    assert(fr_threading_join(handles[101]) == 0);
    fail_start = 1;
    assert(fr_threading_spawn(count, 42) == -1);
    fail_start = 0;
    for (int i = 0; i < 3; i++) assert(fr_threading_spawn(count, 41) > 0);
    assert(fr_threading_join(handles[7]) == -1);
    assert(fr_threading_join(handles[0]) == 0 && completed == 4);
    assert(fr_threading_spawn(join_while_spawning, 0) > 0);
    fr_threading_join_all();
    assert(completed == slots + 3);
    assert(fr_threading_join(replacement) == 0 && completed == slots + 4);
    assert(fr_threading_join(replacement) == -1);
    for (int i = 0; i < slots; i++) assert(fr_threading_spawn(record_join_order, i) > 0);
    assert(fr_threading_spawn(count, 42) == -1);
    fr_threading_join_all();
    assert(next_join == slots);
    return 0;
}
