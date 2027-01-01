#ifndef FORGE_MATH_H
#define FORGE_MATH_H

#include <stdint.h>

/* Wrapping int64 absolute value returns INT64_MIN for INT64_MIN. */
int64_t fr_abs_i(int64_t n);
double fr_abs_f(double n);
int64_t fr_min_i(int64_t a, int64_t b);
int64_t fr_max_i(int64_t a, int64_t b);
int64_t fr_clamp_i(int64_t v, int64_t lo, int64_t hi);
/* Integer powers wrap modulo 2^64. Negative exponents return zero. */
int64_t fr_pow_i(int64_t base, int64_t exp);

double fr_sqrt(double x);
double fr_pow(double base, double exp);
double fr_floor(double x);
double fr_ceil(double x);
/* Halves round away from zero. */
double fr_round(double x);
double fr_sin(double x);
double fr_cos(double x);
double fr_tan(double x);
double fr_exp(double x);
/* Natural logarithm. */
double fr_log(double x);
/* NaN if either argument is NaN; -0 orders below 0. */
double fr_min_f(double a, double b);
double fr_max_f(double a, double b);
/* Truncates toward zero. NaN and values outside int64 return 0 and leave *out. */
int fr_float_to_int(double x, int64_t *out);

#endif
