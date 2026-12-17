#include "forge/threading.h"
#include <assert.h>
#include <stdatomic.h>

static atomic_int arrived, checked;

static int64_t check_id(int64_t index, int64_t count) {
    atomic_fetch_add(&arrived, 1);
    while (atomic_load(&arrived) < count) fr_threading_yield();
    assert(fr_threading_worker_id() == index);
    atomic_fetch_add(&checked, 1);
    while (atomic_load(&checked) < count) fr_threading_yield();
    return 0;
}

int main(void) {
    assert(fr_threading_worker_id() == -1);
    fr_threading_spawn_indexed(check_id, 2);
    assert(atomic_load(&checked) == 2);
    assert(fr_threading_worker_id() == -1);
    return 0;
}
