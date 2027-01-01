#include "forge/string.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static void list(int64_t count, const char **items, const char *expected) {
    assert(count >= 0);
    assert(strcmp(fr_str_join(items, count, "|"), expected) == 0);
}

static void split(const char *s, const char *separator, const char *expected) {
    const char **parts;
    int64_t count = fr_str_split(s, separator, &parts);
    list(count, parts, expected);
}

static void characters(const char *input, int64_t count, const char *expected) {
    /* An exact heap copy lets AddressSanitizer see any read past the end. */
    size_t size = strlen(input) + 1;
    char *s = malloc(size);
    assert(s);
    memcpy(s, input, size);
    const char **items, *one;
    assert(fr_char_count(s) == count);
    int64_t listed = fr_chars(s, &items);
    assert(listed == count);
    list(listed, items, expected);
    for (int64_t i = 0; i < count; ++i) {
        int invalid = strcmp(items[i], "\xef\xbf\xbd") == 0;
        assert(fr_char_at(s, i, &one) == !invalid);
        assert(invalid || strcmp(one, items[i]) == 0);
    }
    assert(!fr_char_at(s, count, &one) && !fr_char_at(s, -1, &one) && !fr_char_at(s, INT64_MAX, &one));
    free(s);
}

int main(void) {
    characters("", 0, "");
    characters("한글", 2, "한|글");
    characters("a\xf0\x9f\x98\x80z", 3, "a|\xf0\x9f\x98\x80|z");
#define BAD "\xef\xbf\xbd"
    characters("\xed\x95", 1, BAD);          /* truncated */
    characters("\xf0\x9f\x98", 1, BAD);
    characters("\xf0", 1, BAD);
    characters("\xc0\xaf", 2, BAD "|" BAD);  /* overlong */
    characters("\xe0\x80\x80", 3, BAD "|" BAD "|" BAD);
    characters("\xed\xa0\x80", 3, BAD "|" BAD "|" BAD); /* surrogate */
    characters("\xf4\x90\x80\x80", 4, BAD "|" BAD "|" BAD "|" BAD);
    characters("\xe2\x82x\xff", 3, BAD "|x|" BAD);

    split("a,b,,c", ",", "a|b||c");
    split(",", ",", "|");
    split("", ",", "");
    split("abc", "", "abc");
    split("aaaaa", "aa", "||a");
    split(NULL, NULL, "");
    assert(strcmp(fr_str_join(NULL, 0, ","), "") == 0);
    assert(strcmp(fr_str_join((const char *[]){"a", NULL, "b"}, 3, "--"), "a----b") == 0);

    assert(strcmp(fr_str_replace("aaaa", "aa", "b"), "bb") == 0);
    assert(strcmp(fr_str_replace("a.b.c", ".", " and "), "a and b and c") == 0);
    assert(strcmp(fr_str_replace("a.b.", ".", ""), "ab") == 0);
    assert(strcmp(fr_str_replace("abc", "", "x"), "abc") == 0);
    assert(fr_str_find("한글", "글") == 3 && fr_str_find("abc", "x") == -1 && fr_str_find("abc", "") == 0);
    assert(fr_str_starts_with("abc", "ab") && !fr_str_starts_with("a", "ab") && fr_str_starts_with("", ""));
    assert(fr_str_ends_with("abc", "bc") && !fr_str_ends_with("c", "bc") && fr_str_ends_with("a", ""));
    assert(strcmp(fr_str_upper("az{`é9"), "AZ{`é9") == 0);
    assert(strcmp(fr_str_lower("AZ[@É9"), "az[@É9") == 0);
    return 0;
}
