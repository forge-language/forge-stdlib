#include "forge/math.h"
#include <math.h>
#include <string.h>

int64_t fr_abs_i(int64_t n) {
    if (n == INT64_MIN) return INT64_MIN;
    return n < 0 ? -n : n;
}

double fr_abs_f(double n) {
    return fabs(n);
}

int64_t fr_min_i(int64_t a, int64_t b) {
    return a < b ? a : b;
}

int64_t fr_max_i(int64_t a, int64_t b) {
    return a > b ? a : b;
}

int64_t fr_clamp_i(int64_t v, int64_t lo, int64_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

int64_t fr_pow_i(int64_t base, int64_t exp) {
    if (exp < 0) return 0;
    uint64_t result = 1;
    uint64_t factor = (uint64_t)base;
    while (exp > 0) {
        if (exp & 1) result *= factor;
        factor *= factor;
        exp >>= 1;
    }
    int64_t value;
    memcpy(&value, &result, sizeof(value));
    return value;
}

double fr_sqrt(double x) { return sqrt(x); }
double fr_pow(double base, double exp) { return pow(base, exp); }
double fr_floor(double x) { return floor(x); }
double fr_ceil(double x) { return ceil(x); }
double fr_round(double x) { return round(x); }
double fr_sin(double x) { return sin(x); }
double fr_cos(double x) { return cos(x); }
double fr_tan(double x) { return tan(x); }
double fr_exp(double x) { return exp(x); }
double fr_log(double x) { return log(x); }

double fr_min_f(double a, double b) {
    if (isnan(a) || isnan(b)) return a + b;
    return a < b || (a == b && signbit(a)) ? a : b;
}

double fr_max_f(double a, double b) {
    if (isnan(a) || isnan(b)) return a + b;
    return a > b || (a == b && !signbit(a)) ? a : b;
}

int fr_float_to_int(double x, int64_t *out) {
    /* Both bounds are exact doubles; INT64_MAX is not. */
    if (!(x >= -0x1p63 && x < 0x1p63)) return 0;
    *out = (int64_t)x;
    return 1;
}
