#include "forge/threading.h"
#include <assert.h>

#ifdef FORGE_TEST_MUTEX_WRAPPERS
#include "forge/thread.h"
static int fail_create = 1;
static _Thread_local int releasing_rejected_lock;
fr_mutex_t *__real_fr_mutex_create(void);
fr_mutex_t *__wrap_fr_mutex_create(void) {
    if (fail_create) {
        fail_create = 0;
        return NULL;
    }
    return __real_fr_mutex_create();
}
void __real_fr_mutex_unlock(fr_mutex_t *mutex);
void __wrap_fr_mutex_unlock(fr_mutex_t *mutex) {
    assert(!releasing_rejected_lock);
    __real_fr_mutex_unlock(mutex);
}
#endif

static int64_t destroy_held(int64_t handle) {
    fr_threading_mutex_destroy(handle);
#ifdef FORGE_TEST_MUTEX_WRAPPERS
    fr_threading_mutex_lock(handle);
    releasing_rejected_lock = 1;
    fr_threading_mutex_unlock(handle);
    releasing_rejected_lock = 0;
#endif
    return 0;
}

int main(void) {
#ifdef FORGE_TEST_MUTEX_WRAPPERS
    assert(fr_threading_mutex_create() == -1);
#endif
    int64_t held = fr_threading_mutex_create();
    assert(held > 0);
    fr_threading_mutex_lock(held);
    int64_t thread = fr_threading_spawn(destroy_held, held);
    assert(thread >= 0 && fr_threading_join(thread) == 0);
    int64_t other = fr_threading_mutex_create();
    assert(other > 0 && other != held);
    fr_threading_mutex_unlock(held);
    int64_t reused = fr_threading_mutex_create();
    assert(reused > 0 && reused != held);
    fr_threading_mutex_destroy(reused);
    fr_threading_mutex_destroy(other);
    return 0;
}
