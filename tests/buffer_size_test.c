#include "../src/text_buffer.h"
#include "../src/gpu_sizes.h"
#include <assert.h>
#include <string.h>

int main(void) {
    size_t size = 0;
    assert(text_size(0, 0, &size) && size == 1);
    assert(text_size(SIZE_MAX - 2, 1, &size) && size == SIZE_MAX);
    assert(!text_size(SIZE_MAX - 2, 2, &size));
    assert(!text_size(SIZE_MAX, 0, &size));
    assert(text_capacity(16, 16) == 16);
    assert(text_capacity(16, 17) == 32);
    assert(text_capacity(SIZE_MAX / 2 + 1, SIZE_MAX) == SIZE_MAX);

    size_t capacity = 4;
    char *buffer = malloc(capacity);
    assert(buffer);
    memcpy(buffer, "abc", 4);
    assert(text_reserve(&buffer, &capacity, 3, 12));
    assert(capacity == 16 && strcmp(buffer, "abc") == 0);
    char *previous = buffer;
    assert(!text_reserve(&buffer, &capacity, 3, SIZE_MAX));
    assert(buffer == previous && capacity == 16 && strcmp(buffer, "abc") == 0);
    free(buffer);

    assert(gpu_i32_count_fits(0, 0));
    assert(gpu_i32_count_fits(2, 9));
    assert(!gpu_i32_count_fits(3, 11));
    assert(!gpu_i32_count_fits(-1, 64));
    assert(!gpu_i32_count_fits((int64_t)INT32_MAX + 1, SIZE_MAX));
    assert(!gpu_i32_count_fits(INT64_MAX, SIZE_MAX));
    size_t offset;
    assert(gpu_i32_offset(1, 8, &offset) && offset == 4);
    assert(!gpu_i32_offset(-1, 8, &offset));
    assert(!gpu_i32_offset(1, 7, &offset));
    assert(!gpu_i32_offset(INT64_MAX, SIZE_MAX, &offset));
    assert(!gpu_i32_offset(INT64_C(4294967296), 8, &offset));
    return 0;
}
