#include "forge/threading.h"
#include "forge/platform.h"
#include "forge/thread.h"
#include "forge_runtime.h"
#include <stdlib.h>
#include <limits.h>

#if !defined(_WIN32)
#include <pthread.h>
#endif

#define THREAD_MAX_HANDLES 256
#include "forge/handle.h"

typedef struct {
    fr_threading_fn1_t fn;
    int64_t arg;
    int64_t result;
} thread_arg1_t;

static struct {
    fr_thread_t *thread;
    thread_arg1_t *state;
    int64_t token;
} g_threads[THREAD_MAX_HANDLES];
#if !defined(_WIN32) && !defined(FORGE_OS_LINUX)
static int64_t g_next_thread_id;
#endif
static _Thread_local int64_t tls_worker_id = -1;

#if defined(_WIN32)
static SRWLOCK g_registry_lock = SRWLOCK_INIT;

static void registry_lock(void) { AcquireSRWLockExclusive(&g_registry_lock); }
static void registry_unlock(void) { ReleaseSRWLockExclusive(&g_registry_lock); }
#else
static pthread_mutex_t g_registry_lock = PTHREAD_MUTEX_INITIALIZER;

static void registry_lock(void) { pthread_mutex_lock(&g_registry_lock); }
static void registry_unlock(void) { pthread_mutex_unlock(&g_registry_lock); }
#endif

static void destroy_mutex(void *ptr) { fr_mutex_destroy(ptr); }

int64_t fr_threading_cpu_count(void) {
    return (int64_t)fr_platform_cpu_count();
}

void fr_threading_yield(void) {
    fr_thread_yield();
}

void fr_threading_pin(int64_t cpu) {
    if (cpu >= 0 && cpu <= INT_MAX) fr_thread_pin_cpu((int)cpu);
}

int64_t fr_threading_self(void) {
#if defined(_WIN32)
    return (int64_t)(uintptr_t)GetCurrentThreadId();
#elif defined(FORGE_OS_LINUX)
    return (int64_t)(uintptr_t)pthread_self();
#else
    static _Thread_local int64_t cached;
    if (cached == 0) {
        registry_lock();
        cached = ++g_next_thread_id;
        registry_unlock();
    }
    return cached;
#endif
}

int64_t fr_threading_worker_id(void) {
    return tls_worker_id;
}

int64_t fr_threading_mutex_create(void) {
    fr_mutex_t *m = fr_mutex_create();
    if (!m) return -1;
    int64_t h = fr_handle_new(FR_HANDLE_MUTEX, m, destroy_mutex);
    if (!h) fr_mutex_destroy(m);
    return h ? h : -1;
}

void fr_threading_mutex_lock(int64_t handle) {
    fr_mutex_t *m = fr_handle_pin(handle, FR_HANDLE_MUTEX);
    if (m) fr_mutex_lock(m);
}

void fr_threading_mutex_unlock(int64_t handle) {
    fr_mutex_t *m = fr_handle_held(handle, FR_HANDLE_MUTEX);
    if (!m) return;
    fr_mutex_unlock(m);
    fr_handle_unpin(handle);
}

void fr_threading_mutex_destroy(int64_t handle) {
    if (!fr_handle_pin(handle, FR_HANDLE_MUTEX)) return;
    fr_handle_retire_deferred(handle);
    fr_handle_unpin(handle);
}

typedef struct {
    fr_threading_fn2_t fn;
    int64_t id;
    int64_t total;
} thread_arg2_t;

static void *spawn_trampoline(void *p) {
    thread_arg1_t *a = (thread_arg1_t *)p;
    a->result = a->fn(a->arg);
    return NULL;
}

static void *detached_trampoline(void *p) {
    thread_arg1_t *a = (thread_arg1_t *)p;
    fr_threading_fn1_t fn = a->fn;
    int64_t arg = a->arg;
    free(a);
    (void)fn(arg);
    return NULL;
}

static void *indexed_trampoline(void *p) {
    thread_arg2_t *a = (thread_arg2_t *)p;
    fr_threading_fn2_t fn = a->fn;
    int64_t id = a->id;
    int64_t total = a->total;
    free(a);
    tls_worker_id = id;
    fn(id, total);
    tls_worker_id = -1;
    return NULL;
}

static int64_t start_tracked_thread(thread_arg1_t *ctx) {
    registry_lock();
    int64_t handle = -1;
    for (int i = 0; i < THREAD_MAX_HANDLES; i++) {
        if (g_threads[i].token) continue;
        int64_t h = fr_handle_new(FR_HANDLE_THREAD, &g_threads[i], NULL);
        if (!h) break;
        if (fr_thread_start(&g_threads[i].thread, spawn_trampoline, ctx) == 0) {
            g_threads[i].state = ctx;
            handle = g_threads[i].token = h;
        } else {
            fr_handle_retire_deferred(h);
        }
        break;
    }
    registry_unlock();
    return handle;
}

static fr_thread_t *take_thread_slot(int64_t handle, thread_arg1_t **state_out) {
    if (!fr_handle_pin(handle, FR_HANDLE_THREAD)) return NULL;
    fr_thread_t *thread = NULL;
    thread_arg1_t *state = NULL;
    registry_lock();
    for (int i = 0; i < THREAD_MAX_HANDLES; i++) {
        if (g_threads[i].token != handle) continue;
        thread = g_threads[i].thread;
        state = g_threads[i].state;
        g_threads[i].token = 0;
        g_threads[i].thread = NULL;
        g_threads[i].state = NULL;
        fr_handle_retire_deferred(handle);
        break;
    }
    registry_unlock();
    fr_handle_unpin(handle);
    if (state_out) *state_out = state;
    return thread;
}

int fr_threading_use_scheduler_pool(void) {
    return fr_sched_pool_available();
}

int64_t fr_threading_spawn(fr_threading_fn1_t fn, int64_t arg) {
    if (!fn) return -1;
    if (fr_sched_pool_available()) {
#ifdef FR_HAS_CORO_SUSPEND
        return fr_sched_pool_spawn_handle((fr_sched_native_fn1_t)fn, arg);
#else
        return fr_sched_pool_spawn((fr_sched_native_fn1_t)fn, arg);
#endif
    }
    thread_arg1_t *ctx = (thread_arg1_t *)calloc(1, sizeof(thread_arg1_t));
    if (!ctx) return -1;
    ctx->fn = fn;
    ctx->arg = arg;
    int64_t handle = start_tracked_thread(ctx);
    if (handle < 0) free(ctx);
    return handle;
}

int64_t fr_threading_spawn_detached(fr_threading_fn1_t fn, int64_t arg) {
    if (!fn) return -1;
    if (fr_sched_pool_available()) return fr_sched_pool_spawn((fr_sched_native_fn1_t)fn, arg);
    thread_arg1_t *ctx = (thread_arg1_t *)calloc(1, sizeof(thread_arg1_t));
    if (!ctx) return -1;
    ctx->fn = fn;
    ctx->arg = arg;
    fr_thread_t *t = NULL;
    if (fr_thread_start(&t, detached_trampoline, ctx) != 0) {
        free(ctx);
        return -1;
    }
    fr_thread_detach(t);
    return 0;
}

void fr_threading_spawn_indexed(fr_threading_fn2_t fn, int64_t count) {
    if (!fn || count <= 0) return;
    if (fr_sched_pool_available()) {
        fr_sched_pool_spawn_indexed((fr_sched_native_fn2_t)fn, count);
        return;
    }
    if (count > THREAD_MAX_HANDLES) count = THREAD_MAX_HANDLES;

    fr_thread_t **threads = (fr_thread_t **)calloc((size_t)count, sizeof(fr_thread_t *));
    if (!threads) return;

    int started = 0;
    for (int64_t i = 0; i < count; i++) {
        thread_arg2_t *ctx = (thread_arg2_t *)malloc(sizeof(thread_arg2_t));
        if (!ctx) break;
        ctx->fn = fn;
        ctx->id = i;
        ctx->total = count;
        if (fr_thread_start(&threads[started], indexed_trampoline, ctx) != 0) {
            free(ctx);
            break;
        }
        started++;
    }

    for (int i = 0; i < started; i++) {
        if (threads[i]) fr_thread_join(threads[i]);
    }
    free(threads);
}

int fr_thread_join_result(int64_t handle, int64_t *out) {
#ifdef FR_HAS_CORO_SUSPEND
    int64_t pool_res = 0;
    if (fr_sched_pool_join(handle, &pool_res)) {
        if (out) *out = pool_res;
        return 1;
    }
#endif
    thread_arg1_t *state = NULL;
    fr_thread_t *t = take_thread_slot(handle, &state);
    if (!t) return 0;
    int rc = fr_thread_join(t);
    int64_t res = state ? state->result : 0;
    free(state);
    if (rc != 0) return 0;
    if (out) *out = res;
    return 1;
}

int64_t fr_threading_join(int64_t handle) {
    return fr_thread_join_result(handle, NULL) ? 0 : -1;
}

void fr_threading_join_all(void) {
    for (int i = 0; i < THREAD_MAX_HANDLES; i++) {
        registry_lock();
        int64_t h = g_threads[i].token;
        registry_unlock();
        if (h) fr_threading_join(h);
    }
#ifdef FR_HAS_CORO_SUSPEND
    fr_sched_pool_join_all();
#endif
}
