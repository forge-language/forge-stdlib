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
int main(void) {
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
