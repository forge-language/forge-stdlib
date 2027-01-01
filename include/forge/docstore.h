#ifndef FORGE_DOCSTORE_H
#define FORGE_DOCSTORE_H

#include <stdint.h>

/* Mutations require external synchronization with readers and other writers.
   Set copies both inputs and returns zero on failure, preserving existing entries. */
int64_t fr_doc_set(const char *uri, const char *text);
/* The returned text is borrowed until this key is replaced or removed.
   Missing keys return an empty string. */
const char *fr_doc_get(const char *uri);
/* Current-arena copy of fr_doc_get; NULL on allocation failure. */
char *fr_doc_get_text(const char *uri);
int64_t fr_doc_remove(const char *uri);

#endif
