#include "forge/math.h"
#include "forge/string.h"
#include <assert.h>
#include <locale.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static void integers(void) {
    int64_t n = 7;
    const char *bad[] = {NULL, "", "+", "-", " 1", "1 ", "1x", "1_0", "0x1", "1.0", "--1",
                         "9223372036854775808", "-9223372036854775809", "18446744073709551617",
                         "99999999999999999999999999"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) assert(!fr_str_to_int(bad[i], &n) && n == 7);
    assert(fr_str_to_int("9223372036854775807", &n) && n == INT64_MAX);
    assert(fr_str_to_int("-9223372036854775808", &n) && n == INT64_MIN);
    assert(fr_str_to_int("-0", &n) && n == 0);
    assert(fr_str_to_int("+00000000000000000000000042", &n) && n == 42);
}

static void spelled(double value, const char *expected) {
    double back;
    char *text = fr_str_from_float(value);
    assert(strcmp(text, expected) == 0);
    assert(fr_str_to_float(text, &back) && back == value && !signbit(back) == !signbit(value));
}

static void floats(void) {
    spelled(0.1, "0.1");
    spelled(-0.0, "-0");
    spelled(5e-324, "5e-324");
    spelled(1.7976931348623157e308, "1.7976931348623157e+308");
    spelled(2.2250738585072014e-308, "2.2250738585072014e-308");
    spelled(1e21, "1e+21");
    spelled(123456789012345680000.0, "123456789012345680000");
    spelled(0.000001, "0.000001");
    spelled(-1.5e-7, "-1.5e-7");
    /* The nearest 16 digits end in 1 and read back as another value. */
    spelled(0x1p-44, "5.684341886080802e-14");
    /* A tie between two shortest spellings takes the even digit. */
    spelled(0x1p50 + 0.25, "1125899906842624.2");
    spelled(0x1p50 + 0.75, "1125899906842624.8");
    spelled(9.5, "9.5");
    assert(strcmp(fr_str_from_float(NAN), "NaN") == 0);
    assert(strcmp(fr_str_from_float(-INFINITY), "-Infinity") == 0);

    double x = 7;
    const char *bad[] = {NULL, "", ".", "-", "e5", "1e", "1e+", " 1", "1 ", "1.2.3", "1,5", "0x1p3",
                         "nan", "NaN", "Infinity", "inf", "1e309", "-1e309", "1e99999999999999999999", "1f"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) assert(!fr_str_to_float(bad[i], &x) && x == 7);
    assert(fr_str_to_float(".5", &x) && x == 0.5);
    assert(fr_str_to_float("+5.", &x) && x == 5);
    assert(fr_str_to_float("0e99999999999999999999", &x) && x == 0);
    assert(fr_str_to_float("1e-99999999999999999999", &x) && x == 0);

    /* 0.000...01e1001 needs the heap buffer and an offsetting exponent. */
    char longer[1024] = "0.";
    memset(longer + 2, '0', 1000);
    strcpy(longer + 1002, "1e1001");
    assert(fr_str_to_float(longer, &x) && x == 1);
}

static void conversions(void) {
    int64_t n = 7;
    const double bad[] = {NAN, INFINITY, -INFINITY, 0x1p63, -0x1.0000000000001p63, 1e300};
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) assert(!fr_float_to_int(bad[i], &n) && n == 7);
    assert(fr_float_to_int(-0x1p63, &n) && n == INT64_MIN);
    assert(fr_float_to_int(0x1.fffffffffffffp62, &n) && n == INT64_C(9223372036854774784));
    assert(fr_float_to_int(-1.9, &n) && n == -1);
    assert(fr_round(2.5) == 3 && fr_round(-2.5) == -3 && fr_round(0.49999999999999994) == 0);
    assert(isnan(fr_min_f(NAN, 1)) && isnan(fr_max_f(1, NAN)));
    assert(signbit(fr_min_f(0.0, -0.0)) && !signbit(fr_max_f(-0.0, 0.0)));
}

int main(void) {
    integers();
    floats();
    conversions();
    /* A host program may select a decimal comma. Skipped where none is installed. */
    if (setlocale(LC_NUMERIC, "de_DE.UTF-8")) floats();
    return 0;
}
