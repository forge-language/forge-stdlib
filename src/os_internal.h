#ifndef FORGE_OS_INTERNAL_H
#define FORGE_OS_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

/* Runs an os_command handle without a shell, like fr_os_command_run, and
 * captures its stdout into out (cap > 0 bytes, always NUL-terminated; excess
 * output is discarded). The handle is borrowed; the caller still frees it. */
int64_t fr_os_command_capture(int64_t handle, char *out, size_t cap);

#endif
