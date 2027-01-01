#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "forge/docstore.h"
#include "text_buffer.h"
#include <stdlib.h>
#include <string.h>

#define FR_DOC_CAP 256

typedef struct {
    char *uri;
    char *text;
    size_t capacity;
} fr_doc_entry_t;

static fr_doc_entry_t g_docs[FR_DOC_CAP];
static size_t g_count;

static size_t fr_doc_find(const char *uri, int *found) {
    size_t lo = 0, hi = g_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int cmp = strcmp(uri, g_docs[mid].uri);
        if (cmp == 0) {
            *found = 1;
            return mid;
        }
        if (cmp < 0) hi = mid;
        else lo = mid + 1;
    }
    *found = 0;
    return lo;
}

int64_t fr_doc_set(const char *uri, const char *text) {
    if (!uri) return 0;
    int found;
    size_t idx = fr_doc_find(uri, &found);
    if (!found && g_count == FR_DOC_CAP) return 0;
    const char *value = text ? text : "";
    size_t size = strlen(value) + 1;
    if (found) {
        fr_doc_entry_t *entry = &g_docs[idx];
        if (size <= entry->capacity) {
            if (size <= entry->capacity / 2) {
                char *smaller = malloc(size);
                if (smaller) {
                    memcpy(smaller, value, size);
                    free(entry->text);
                    entry->text = smaller;
                    entry->capacity = size;
                    return 1;
                }
            }
            memmove(entry->text, value, size);
            return 1;
        }
        /* A longer terminated input cannot lie in the current allocation. */
        char *grown = realloc(entry->text, size);
        if (!grown) return 0;
        memcpy(grown, value, size);
        entry->text = grown;
        entry->capacity = size;
        return 1;
    }
    char *new_text = malloc(size);
    if (!new_text) return 0;
    memcpy(new_text, value, size);
    char *new_uri = strdup(uri);
    if (!new_uri) {
        free(new_text);
        return 0;
    }
    memmove(g_docs + idx + 1, g_docs + idx, (g_count - idx) * sizeof(*g_docs));
    g_docs[idx] = (fr_doc_entry_t){new_uri, new_text, size};
    g_count++;
    return 1;
}

const char *fr_doc_get(const char *uri) {
    static _Thread_local size_t recent;
    if (!uri) return "";
    if (recent < g_count && strcmp(uri, g_docs[recent].uri) == 0) return g_docs[recent].text;
    int found;
    size_t idx = fr_doc_find(uri, &found);
    if (!found) return "";
    recent = idx;
    return g_docs[idx].text;
}

char *fr_doc_get_text(const char *uri) {
    return text_copy(fr_doc_get(uri));
}

int64_t fr_doc_remove(const char *uri) {
    if (!uri) return 0;
    int found;
    size_t idx = fr_doc_find(uri, &found);
    if (!found) return 0;
    free(g_docs[idx].uri);
    free(g_docs[idx].text);
    memmove(g_docs + idx, g_docs + idx + 1, (g_count - idx - 1) * sizeof(*g_docs));
    g_docs[--g_count] = (fr_doc_entry_t){0};
    return 1;
}
