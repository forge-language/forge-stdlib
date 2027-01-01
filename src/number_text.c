/* Conversions between numbers and decimal text, independent of the C locale. */
#define FORGE_STRING_NO_INLINE
#include "forge/string.h"
#include "text_buffer.h"
#include <float.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>

static int digit(char c) { return c >= '0' && c <= '9'; }

int fr_str_to_int(const char *s, int64_t *out) {
    if (!s) return 0;
    int negative = *s == '-';
    if (*s == '-' || *s == '+') ++s;
    if (!*s) return 0;
    uint64_t limit = (uint64_t)INT64_MAX + (uint64_t)negative, value = 0;
    for (; *s; ++s) {
        if (!digit(*s)) return 0;
        unsigned next = (unsigned)(*s - '0');
        if (value > (limit - next) / 10) return 0;
        value = value * 10 + next;
    }
    /* Subtracting before the sign change keeps INT64_MIN in range. */
    *out = negative && value ? -(int64_t)(value - 1) - 1 : (int64_t)value;
    return 1;
}

int fr_str_to_float(const char *s, double *out) {
    if (!s) return 0;
    char local[128], *number = local;
    size_t size;
    if (!text_size(strlen(s), sizeof("e-9223372036854775808"), &size)) return 0;
    if (size > sizeof(local) && !(number = malloc(size))) return 0;
    char *end = number;
    int64_t fraction = 0, exponent = 0;
    int digits = 0, point = 0, ok = 0;
    if (*s == '-' || *s == '+') *end++ = *s++;
    for (; digit(*s) || (*s == '.' && !point); ++s) {
        if (*s == '.') point = 1;
        else {
            *end++ = *s;
            digits = 1;
            fraction += point;
        }
    }
    if (!digits) goto done;
    if (*s == 'e' || *s == 'E') {
        ++s;
        int negative = *s == '-';
        if (*s == '-' || *s == '+') ++s;
        if (!digit(*s)) goto done;
        /* Text long enough to offset an exponent of 10^17 cannot exist. */
        for (; digit(*s); ++s)
            if (exponent < INT64_C(100000000000000000)) exponent = exponent * 10 + (*s - '0');
        if (negative) exponent = -exponent;
    }
    if (*s) goto done;
    /* Moving the point into the exponent hides strtod's locale. */
    snprintf(end, size - (size_t)(end - number), "e%" PRId64, exponent - fraction);
    double value = strtod(number, NULL);
    if (isfinite(value)) {
        *out = value;
        ok = 1;
    }
done:
    if (number != local) free(number);
    return ok;
}

enum { MAX_DIGITS = 17 };

/* The decimal with `count` digits nearest to a positive value. */
static int nearest(double value, int count, char *digits) {
    char buffer[40];
    snprintf(buffer, sizeof(buffer), "%.*e", count - 1, value);
    const char *p = buffer;
    for (int i = 0; i < count; ++p)
        if (digit(*p)) digits[i++] = *p;
    digits[count] = '\0';
    return atoi(strchr(p, 'e') + 1);
}

static int reads_back(const char *digits, int count, int exponent, double value) {
    char buffer[40];
    snprintf(buffer, sizeof(buffer), "%se%d", digits, exponent - count + 1);
    return strtod(buffer, NULL) == value;
}

/* The fewest digits that read back as value, and among those the nearest. */
static int shortest(double value, char *digits, int *exponent) {
    /* A normal value has at most one spelling of up to DBL_DIG digits, and it
     * is the nearest one padded with zeros. Subnormals carry fewer digits. */
    for (int count = value < DBL_MIN ? 1 : DBL_DIG;; ++count) {
        *exponent = nearest(value, count, digits);
        if (count < MAX_DIGITS && !reads_back(digits, count, *exponent, value)) {
            /* Below a power of two the neighbours are twice as close, so the next
             * decimal above can read back although the nearest one does not. */
            int i = count - 1;
            while (i >= 0 && digits[i] == '9') digits[i--] = '0';
            if (i >= 0) ++digits[i];
            else {
                digits[0] = '1';
                ++*exponent;
            }
            if (!reads_back(digits, count, *exponent, value)) continue;
        }
        while (count > 1 && digits[count - 1] == '0') digits[--count] = '\0';
        return count;
    }
}

char *fr_str_from_float(double value) {
    if (isnan(value)) return text_copy("NaN");
    if (isinf(value)) return text_copy(value < 0 ? "-Infinity" : "Infinity");
    char out[48], digits[MAX_DIGITS + 1], *end = out;
    if (signbit(value)) *end++ = '-';
    if (value == 0) {
        strcpy(end, "0");
        return text_copy(out);
    }
    int exponent, count = shortest(fabs(value), digits, &exponent), point = exponent + 1;
    size_t room = sizeof(out) - (size_t)(end - out);
    if (point > 21 || point <= -6)
        snprintf(end, room, "%c%s%se%+d", digits[0], count > 1 ? "." : "", digits + 1, exponent);
    else if (point <= 0) snprintf(end, room, "0.%.*s%s", -point, "00000", digits);
    else if (point < count) snprintf(end, room, "%.*s.%s", point, digits, digits + point);
    else snprintf(end, room, "%s%.*s", digits, point - count, "00000000000000000000");
    return text_copy(out);
}
