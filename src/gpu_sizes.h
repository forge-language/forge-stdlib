#ifndef FORGE_GPU_SIZES_H
#define FORGE_GPU_SIZES_H

#include <stddef.h>
#include <stdint.h>

/* Built-in kernels receive a signed OpenCL int element count. */
static inline int gpu_i32_count_fits(int64_t count, size_t bytes) {
    return count >= 0 && count <= INT32_MAX && (uint64_t)count <= bytes / sizeof(int32_t);
}

static inline int gpu_i32_offset(int64_t index, size_t bytes, size_t *offset) {
    if (index < 0 || (uint64_t)index >= bytes / sizeof(int32_t)) return 0;
    *offset = (size_t)index * sizeof(int32_t);
    return 1;
}

#endif
