#include "forge/docstore.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef FORGE_TEST_DOC_ALLOCATION
static int fail_after;
static int fail_next(void) {
    return fail_after && --fail_after == 0;
}
void *__real_malloc(size_t n);
void *__real_realloc(void *p, size_t n);
char *__real_strdup(const char *s);
void *__wrap_malloc(size_t n) {
    return fail_next() ? NULL : __real_malloc(n);
}
void *__wrap_realloc(void *p, size_t n) {
    return fail_next() ? NULL : __real_realloc(p, n);
}
char *__wrap_strdup(const char *s) {
    if (fail_next()) return NULL;
    return __real_strdup(s);
}
#endif

int main(void) {
    assert(fr_doc_set(NULL, "text") == 0);
    char uri[] = "keep", value[] = "long-held text";
    assert(fr_doc_set(uri, value) == 1);
    uri[0] = value[0] = 'x';
    const char *kept = fr_doc_get("keep");
    assert(strcmp(kept, "long-held text") == 0);
    assert(strcmp(fr_doc_get(NULL), "") == 0);
    assert(fr_doc_remove(NULL) == 0);
    assert(fr_doc_set("doc", "ABC") == 1);
    assert(fr_doc_set("doc", fr_doc_get("doc") + 1) == 1);
    assert(strcmp(fr_doc_get("doc"), "BC") == 0);
    assert(fr_doc_set(fr_doc_get("doc"), kept) == 1);
    assert(strcmp(fr_doc_get("BC"), kept) == 0);
    assert(fr_doc_set("keep", fr_doc_get("keep")) == 1);
    kept = fr_doc_get("keep");
#ifdef FORGE_TEST_DOC_ALLOCATION
    fail_after = 1;
    assert(fr_doc_set("keep", "replacement which requires more space") == 0);
    assert(fr_doc_get("keep") == kept);
    for (int n = 1; n <= 2; n++) {
        fail_after = n;
        assert(fr_doc_set("missing", "new") == 0);
        assert(fr_doc_remove("missing") == 0);
    }
#endif
    assert(fr_doc_set("resize", "long existing text to shrink") == 1);
    assert(fr_doc_set("resize", fr_doc_get("resize") + 5) == 1);
    assert(strcmp(fr_doc_get("resize"), "existing text to shrink") == 0);
#ifdef FORGE_TEST_DOC_ALLOCATION
    fail_after = 1;
#endif
    assert(fr_doc_set("resize", fr_doc_get("resize") + 17) == 1);
    assert(strcmp(fr_doc_get("resize"), "shrink") == 0);
    assert(fr_doc_remove("resize") == 1);
    assert(fr_doc_set("", NULL) == 1);
    assert(strcmp(fr_doc_get(""), "") == 0);
    assert(fr_doc_remove("") == 1);
    char key[16];
    for (int i = 0; i < 253; i++) {
        snprintf(key, sizeof key, "%03d", (i * 149) % 253);
        assert(fr_doc_set(key, key) == 1);
    }
    assert(fr_doc_set("overflow", "full") == 0);
    assert(fr_doc_set("001", "at capacity") == 1);
    assert(strcmp(fr_doc_get("001"), "at capacity") == 0);
    assert(fr_doc_remove("BC") == 1);
    assert(fr_doc_set("reused", "slot") == 1);
    assert(fr_doc_get("keep") == kept);
    assert(strcmp(kept, "long-held text") == 0);
    for (int i = 0; i < 253; i++) {
        snprintf(key, sizeof key, "%03d", (i * 101) % 253);
        assert(strcmp(fr_doc_get(key), strcmp(key, "001") == 0 ? "at capacity" : key) == 0);
        assert(fr_doc_remove(key) == 1 && fr_doc_remove(key) == 0);
    }
    assert(fr_doc_remove("doc") && fr_doc_remove("reused") && fr_doc_remove("keep"));
    return 0;
}
