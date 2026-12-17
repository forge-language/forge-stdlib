#include "forge/math.h"
#include <assert.h>

int main(void) {
    assert(fr_abs_i(INT64_MIN) == INT64_MIN);
    assert(fr_abs_i(INT64_MIN + 1) == INT64_MAX);
    assert(fr_abs_i(-1) == 1 && fr_abs_i(0) == 0);
    assert(fr_pow_i(0, 0) == 1 && fr_pow_i(-2, -1) == 0);
    assert(fr_pow_i(-2, 3) == -8 && fr_pow_i(-2, 4) == 16);
    assert(fr_pow_i(2, 63) == INT64_MIN && fr_pow_i(2, 64) == 0);
    assert(fr_pow_i(INT64_MIN, 1) == INT64_MIN && fr_pow_i(INT64_MIN, 2) == 0);
    assert(fr_pow_i(3037000500LL, 2) == -INT64_C(9223372036709301616));
    assert(fr_pow_i(-1, INT64_MAX) == -1);
    assert(fr_pow_i(3, INT64_MAX) == -INT64_C(6148914691236517205));
    return 0;
}
