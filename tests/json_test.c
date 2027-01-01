#include "forge/json.h"
#include "forge/arena.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef FORGE_TEST_ARENA_FAILURE
static int fail_allocation;
void *__real_fr_arena_alloc(fr_arena_t *, size_t, size_t);
void *__wrap_fr_arena_alloc(fr_arena_t *a, size_t n, size_t align) {
    return fail_allocation ? NULL : __real_fr_arena_alloc(a, n, align);
}
#endif

static void string_case(const char *raw, const char *expected) {
    char json[1024];
    snprintf(json,sizeof(json),"{\"value\":%s}",raw);
    errno = ERANGE;
    const char *path = fr_json_get_path_string(json,"value");
    assert(strcmp(path,expected)==0 && errno==0);
    errno = ERANGE;
    const char *shallow = fr_json_get_string(json,"value");
    assert(strcmp(shallow,expected)==0 && errno==0);
    /* Independent arena results survive subsequent accessor calls. */
    assert(strcmp(path,expected)==0);
    assert(strcmp(fr_json_get_path_raw(json,"value"),raw)==0);
    fr_arena_reset(fr_arena_tls());
}
static void invalid_case(const char *raw) {
    char json[1024];
    snprintf(json,sizeof(json),"{\"value\":%s}",raw);
    errno = 0;
    assert(strcmp(fr_json_get_path_string(json,"value"),"")==0 && errno==EINVAL);
    errno = 0;
    assert(strcmp(fr_json_get_string(json,"value"),"")==0 && errno==EINVAL);
    fr_arena_reset(fr_arena_tls());
}
static char message[128];
static int64_t code;
/* Exact-size copies let AddressSanitizer see a read past the terminator. */
static char *exact(const char *text, size_t length) {
    char *copy = malloc(length + 1);
    assert(copy);
    memcpy(copy, text, length);
    copy[length] = '\0';
    return copy;
}
static int64_t parse(const char *text, size_t length) {
    const char **items = NULL, *error = NULL;
    char *json = exact(text, length);
    code = 0;
    int64_t count = fr_json_tokens(json, &items, &code, &error);
    assert((count < 0) == (code != 0) && !error == !code);
    if (error) snprintf(message, sizeof(message), "%s", error);
    free(json);
    fr_arena_reset(fr_arena_tls());
    return code;
}
static int64_t try_int(const char *json, const char *key, int64_t *n) {
    const char *error = "";
    code = 0;
    assert(fr_json_try_get_int(json, key, n, &code, &error) == !code);
    return code;
}
static void checked_access(void) {
    static const char *const valid[] = {
        "null", "-0", "0.5", "-1.5e+10", "1E2", "[]", "{}", " [ ] ", "\"\"", "{\"\":{\"a\":[1,2,{}]}}\r\n",
        "\"\\\"\\\\\\/\\b\\f\\n\\r\\t\\u00e9\\uD83D\\uDE00\"", "[true,false,null,\"한글😀\\u0041\",{\"k\" : -12.25e-3 , \"l\":[[]]}]",
        "{\"a\":1,\"a\":2}", "\"\x7f\"", "9223372036854775808", "1e999"};
    for (size_t i = 0; i < sizeof(valid) / sizeof(*valid); i++) {
        size_t length = strlen(valid[i]);
        assert(parse(valid[i], length) == 0);
        /* Every prefix of a bracketed or quoted document is incomplete. */
        if (!strchr("{[\"", *valid[i])) continue;
        while (length && strchr(" \r\n", valid[i][length - 1])) length--;
        while (length--) assert(parse(valid[i], length) == FR_JSON_MALFORMED);
    }
    static const char *const malformed[] = {
        "", " ", "nul", "nulll", "True", "NaN", "Infinity", "-Infinity", "-", "+1", "01", "-01", "1.", ".5", "1e", "1e+",
        "0x1", "1 2", "[1,]", "[,1]", "[1 2]", "[1]]", "[}", "{]", "{\"a\"}", "{\"a\":}", "{\"a\":1,}", "{\"a\" 1}",
        "{\"a\"::1}", "{a:1}", "{1:1}", "{,}", "{\"a\":1 \"b\":2}", "[\"a\":1]", ",", ":", "\"", "\"\\\"", "\"\\x\"",
        "\"\\u12g4\"", "\"\\u123\"", "\"a\nb\"", "\"\x01\"", "\"\x1f\"", "'a'", "[1]//", "\xef\xbb\xbf[]", "\f1",
        "\"\x80\"", "\"\xc0\xaf\"", "\"\xed\xa0\x80\"", "\"\xf4\x90\x80\x80\"", "\"\xe2\x82\"", "\"\xf0\x9f"};
    for (size_t i = 0; i < sizeof(malformed) / sizeof(*malformed); i++)
        assert(parse(malformed[i], strlen(malformed[i])) == FR_JSON_MALFORMED);
    assert(parse("[\"한\" 1]", 9) == FR_JSON_MALFORMED && strcmp(message, "malformed JSON at byte 7") == 0);
    static const char *const unfit[] = {"\"\\ud800\"", "\"\\udc00\\ud800\"", "\"\\ud800\\u0041\"", "[\"\\u0000\"]", "{\"\\uDFFF\":1}"};
    for (size_t i = 0; i < sizeof(unfit) / sizeof(*unfit); i++)
        assert(parse(unfit[i], strlen(unfit[i])) == FR_JSON_OUT_OF_RANGE);

    char deep[2 * FR_JSON_MAX_DEPTH + 3];
    for (int depth = FR_JSON_MAX_DEPTH; depth <= FR_JSON_MAX_DEPTH + 1; depth++) {
        memset(deep, '[', (size_t)depth);
        memset(deep + depth, ']', (size_t)depth);
        assert(parse(deep, 2 * (size_t)depth) == (depth == FR_JSON_MAX_DEPTH ? 0 : FR_JSON_OUT_OF_RANGE));
        assert(parse(deep, (size_t)depth) == (depth == FR_JSON_MAX_DEPTH ? FR_JSON_MALFORMED : FR_JSON_OUT_OF_RANGE));
    }

    const char *text, *error;
    int64_t n = 7;
    double x = 7;
    int flag = 7;
    assert(!try_int("{\"a\":-9223372036854775808}", "a", &n) && n == INT64_MIN);
    assert(!try_int("{\"a\":9223372036854775807}", "a", &n) && n == INT64_MAX);
    assert(!try_int("{\"\\u0061\":1,\"a\":2}", "a", &n) && n == 1);
    n = 7;
    assert(try_int("{\"a\":9223372036854775808}", "a", &n) == FR_JSON_OUT_OF_RANGE);
    assert(try_int("{\"a\":99999999999999999999}", "a", &n) == FR_JSON_OUT_OF_RANGE);
    assert(try_int("{\"a\":1.9}", "a", &n) == FR_JSON_WRONG_TYPE && try_int("{\"a\":1e3}", "a", &n) == FR_JSON_WRONG_TYPE);
    assert(try_int("{\"a\":\"1\"}", "a", &n) == FR_JSON_WRONG_TYPE && try_int("{\"a\":[]}", "a", &n) == FR_JSON_WRONG_TYPE);
    assert(try_int("[1]", "a", &n) == FR_JSON_WRONG_TYPE && try_int("{}", "a", &n) == FR_JSON_MISSING);
    assert(try_int("{\"b\":{\"a\":1},\"c\":\"a\"}", "a", &n) == FR_JSON_MISSING);
    /* A readable member does not excuse a malformed document. */
    assert(try_int("{\"a\":1", "a", &n) == FR_JSON_MALFORMED && try_int("{\"a\":1}x", "a", &n) == FR_JSON_MALFORMED);
    assert(try_int(NULL, NULL, &n) == FR_JSON_MALFORMED && n == 7);
    assert(fr_json_try_get_float("{\"a\":3}", "a", &x, &code, &error) && x == 3);
    assert(!fr_json_try_get_float("{\"a\":1e400}", "a", &x, &code, &error) && code == FR_JSON_OUT_OF_RANGE && x == 3);
    assert(fr_json_try_get_bool("{\"a\":true}", "a", &flag, &code, &error) && flag == 1);
    assert(fr_json_try_get_bool("{\"a\":false}", "a", &flag, &code, &error) && flag == 0);
    assert(!fr_json_try_get_bool("{\"a\":1}", "a", &flag, &code, &error) && code == FR_JSON_WRONG_TYPE);
    assert(fr_json_try_get_string("{\"a\":\"\\uD83D\\uDE00\\n\"}", "a", &text, &code, &error) && strcmp(text, "😀\n") == 0);
    assert(!fr_json_try_get_string("{\"a\":\"\\ud83d\"}", "a", &text, &code, &error) && code == FR_JSON_OUT_OF_RANGE);
    assert(!fr_json_try_get_string("{\"a\":null}", "a", &text, &code, &error) && code == FR_JSON_WRONG_TYPE);

    const char **items;
    static const char *const tokens[] = {"{", "\"", "a", "[", "i", "-1", "d", "2.50", "t", "f", "n", "]", "\"", "]", "\"", "", "}"};
    int64_t count = fr_json_tokens("{\"a\":[-1,2.50,true,false,null],\"]\":\"\"}", &items, &code, &error);
    assert(count == sizeof(tokens) / sizeof(*tokens));
    for (int64_t i = 0; i < count; i++) assert(strcmp(items[i], tokens[i]) == 0);

    assert(fr_json_quote("한\"\\\n\x01", &text, &code, &error) && strcmp(text, "\"한\\\"\\\\\\n\\u0001\"") == 0);
    assert(fr_json_quote(NULL, &text, &code, &error) && strcmp(text, "\"\"") == 0);
    assert(!fr_json_quote("a\xed\xa0\x80", &text, &code, &error) && code == FR_JSON_OUT_OF_RANGE);
#ifdef FORGE_TEST_ARENA_FAILURE
    /* Failures inside fr_arena_strdup are not wrapped, so messages still work. */
    fail_allocation = 1;
    assert(fr_json_tokens("[1]", &items, &code, &error) == -1 && code == FR_JSON_NO_MEMORY);
    assert(try_int("{\"a\":1}", "a", &n) == FR_JSON_NO_MEMORY && try_int("{\"\\u0061\":1}", "a", &n) == FR_JSON_NO_MEMORY);
    assert(!fr_json_try_get_float("{\"a\":1}", "a", &x, &code, &error) && code == FR_JSON_NO_MEMORY);
    assert(!fr_json_try_get_string("{\"a\":\"\"}", "a", &text, &code, &error) && code == FR_JSON_NO_MEMORY);
    assert(!fr_json_quote("a", &text, &code, &error) && code == FR_JSON_NO_MEMORY);
    fail_allocation = 0;
#endif
    fr_arena_reset(fr_arena_tls());
}
int main(void) {
    checked_access();
#ifdef FORGE_TEST_ARENA_FAILURE
    fail_allocation = 1;
    errno = 0;
    assert(strcmp(fr_json_array_item("[42]", 0), "") == 0 && errno == ENOMEM);
    errno = 0;
    assert(strcmp(fr_json_get_path_string("{\"port\":42}", "port"), "") == 0 && errno == ENOMEM);
    errno = 0;
    assert(strcmp(fr_json_get_path_string("{\"v\":\"unfinished}", "v"), "") == 0 && errno == ENOMEM);
    errno = 0;
    assert(fr_json_get_path_int("{\"n\":42}", "n") == 0 && errno == ENOMEM);
    fail_allocation = 0;
    assert(strcmp(fr_json_array_item("[42]", 0), "42") == 0);
#endif
    char document[] = "{\"p\":{\"v\":\"a\\n\",\"array\":[1,2]}}";
    const char *quoted = fr_json_get_path_raw(document, "p.v");
    const char *decoded = fr_json_get_path_string(document, "p.v.");
    const char *items = fr_json_get_path_string(document, "p.array");
    assert(strcmp(fr_json_get_path_string(document, "p.array.0"), "") == 0 && errno == 0);
    assert(strcmp(fr_json_get_path_raw(document, ""), document) == 0);
    memset(document, 0, sizeof(document));
    assert(strcmp(quoted, "\"a\\n\"") == 0 && strcmp(decoded, "a\n") == 0);
    assert(strcmp(items, "[1,2]") == 0);
    for (size_t n = 0; n <= 8; n++) {
        char name[12], value[12], array_text[128];
        memset(name, '\\', n);
        name[n] = '"';
        name[n + 1] = '\0';
        memset(value, '\\', n);
        value[n] = '\0';
        char *field = fr_json_stringify_str(name, value);
        assert(field);
        snprintf(array_text, sizeof(array_text), "[%s,\"tail\"]", field);
        assert(fr_json_array_len(array_text) == 2);
        const char *item = fr_json_array_item(array_text, 0);
        assert(strcmp(item, field) == 0);
        errno = ERANGE;
        assert(strcmp(fr_json_get_path_string(item, name), value) == 0 && errno == 0);
        assert(strcmp(fr_json_array_item(array_text, 1), "\"tail\"") == 0);
        free(field);
    }
    char key[513];
    memset(key, 'k', sizeof(key) - 2);
    key[511] = '"';
    key[512] = '\0';
    char *encoded = fr_json_stringify_int(key, INT64_MIN);
    assert(encoded && strncmp(encoded + 2, key, 511) == 0);
    assert(fr_json_get_path_int(encoded, key) == INT64_MIN);
    assert(strcmp(encoded + 513, "\\\"" "\":-9223372036854775808}") == 0);
    free(encoded);
    key[511] = 'x';
    encoded = fr_json_stringify_str(key, "value");
    assert(encoded && strcmp(fr_json_get_string(encoded, key), "value") == 0);
    assert(strcmp(fr_json_get_path_string(encoded, key), "value") == 0);
    key[511] = 'y';
    assert(strcmp(fr_json_get_path_string(encoded, key), "") == 0);
    free(encoded);
    string_case("\"\"","");
    string_case("\"ASCII\"","ASCII");
    string_case("\"한글😀\"","한글😀");
    string_case("\"\\uD55C\\uAE00\\uD83D\\uDE00\"","한글😀");
    string_case("\"\\ud55c\\uae00\\ud83d\\ude00\"","한글😀");
    string_case("\"\\u0041\\u00e9\\u20AC\"","Aé€");
    string_case("\"\\u007f\\u0080\\u07ff\\u0800\"","\x7f\xc2\x80\xdf\xbf\xe0\xa0\x80");
    string_case("\"\\uD7FF\\uE000\\uDBFF\\uDFFF\\uD800\\uDC00\"",
                "\xed\x9f\xbf\xee\x80\x80\xf4\x8f\xbf\xbf\xf0\x90\x80\x80");
    string_case("\"quote\\\" slash\\/ back\\\\ end\"","quote\" slash/ back\\ end");
    string_case("\"\\b\\f\\n\\r\\t\\u0001\"","\b\f\n\r\t\x01");
    string_case("\"file:\\/\\/\\/tmp/\\uD55C\\uAE00\\uD83D\\uDE00.fg\"","file:///tmp/한글😀.fg");
    string_case("\"native main {println(\\\"\\uD55C\\uD83D\\uDE00\\\");}\\n\"",
                "native main {println(\"한😀\");}\n");
    const char *invalid[] = {
        "\"prefix\\uD800\"", "\"prefix\\uDC00\"", "\"\\uD800\\u0041\"",
        "\"\\uDC00\\uD800\"", "\"\\uD800x\"", "\"\\uD800\\uD800\"",
        "\"\\uD800\\uDC0\"", "\"\\uD800\\uDC0X\"", "\"\\u12xz\"",
        "\"prefix\\u\"", "\"prefix\\u1\"", "\"prefix\\u12\"", "\"prefix\\u123\"",
        "\"prefix\\q\"", "\"prefix\\\"", "\"prefix\\u0000suffix\"",
        "\"raw\ncontrol\"", "\"unterminated"
    };
    for(size_t i=0;i<sizeof(invalid)/sizeof(invalid[0]);i++) invalid_case(invalid[i]);
    const char *nested="{\"params\":{\"textDocument\":{\"\\u0074ext\":\"\\uD55C\\uD83D\\uDE00\",\"uri\":\"file:///tmp/\\uD55C.fg\"}}}";
    assert(strcmp(fr_json_get_path_string(nested,"params.textDocument.text"),"한😀")==0);
    assert(strcmp(fr_json_get_path_string(nested,"params.textDocument.uri"),"file:///tmp/한.fg")==0);
    assert(strcmp(fr_json_get_path_string("{\"\\uD55C\":\"decoded key\"}","한"),"decoded key")==0);
    assert(strcmp(fr_json_get_path_string("{\"key\\\\path\":\"ok\"}","key\\path"),"ok")==0);
    errno=0;
    assert(strcmp(fr_json_get_path_string("{\"bad\\uDC00\":1}","missing"),"")==0 && errno==EINVAL);
    char *roundtrip=fr_json_stringify_str("value","한😀 \"slash\\\n\b\f");
    assert(roundtrip && strcmp(fr_json_get_string(roundtrip,"value"),"한😀 \"slash\\\n\b\f")==0);
    free(roundtrip);
    roundtrip=fr_json_stringify_str("", "\x01\b\t\n\f\r\x1f\"\\x");
    assert(roundtrip && strcmp(roundtrip,
        "{\"\":\"\\u0001\\b\\t\\n\\f\\r\\u001f\\\"\\\\x\"}")==0);
    free(roundtrip);
    assert(strcmp(fr_json_get_path_string("{\"number\":42}","number"),"42")==0);
    assert(strcmp(fr_json_get_path_string("{}","missing"),"")==0);
    assert(fr_json_get_int("{\"n\":7}","n")==7);
    /* Only top-level keys match; nested objects and string contents are skipped. */
    assert(fr_json_get_int("{\"a\":{\"id\":1},\"id\":2}","id")==2);
    assert(fr_json_get_int("{\"note\":\"\\\"id\\\": 9\",\"id\":3}","id")==3);
    assert(strcmp(fr_json_get_string("{\"a\":{\"k\":\"in\"},\"k\":\"out\"}","k"),"out")==0);
    assert(strcmp(fr_json_get_string("{\"s\":\"\\\"k\\\":\\\"x\\\"\",\"k\":\"y\"}","k"),"y")==0);
    errno = ERANGE;
    assert(strcmp(fr_json_get_string("{\"a\":{\"k\":\"in\"}}","k"),"")==0 && errno==0);
    assert(fr_json_get_int("[{\"id\":5}]","id")==0);
    errno = 0;
    assert(fr_json_get_int("{\"id\":\"abc\"}","id")==0 && errno==EINVAL);
    errno = 0;
    assert(fr_json_get_int("{\"id\":true}","id")==0 && errno==EINVAL);
    errno = 0;
    assert(fr_json_get_int("{\"id\":{\"n\":1}}","id")==0 && errno==EINVAL);
    errno = 0;
    assert(fr_json_get_path_int("{\"p\":{\"id\":\"x\"}}","p.id")==0 && errno==EINVAL);
    errno = ERANGE;
    assert(fr_json_get_int("{\"id\":-12}","id")==-12 && errno==0);
    assert(fr_json_get_int("{\"id\":\"42\"}","id")==42);
    assert(fr_json_get_path_int("{\"n\":7}","n")==7);
    const char *array="[\"\\uD55C\",\"\\uD83D\\uDE00\"]";
    assert(fr_json_array_len(array)==2);
    assert(strcmp(fr_json_array_item(array,1),"\"\\uD83D\\uDE00\"")==0);
    fr_arena_reset(fr_arena_tls());
    puts("JSON Unicode regression tests passed");
    return 0;
}
