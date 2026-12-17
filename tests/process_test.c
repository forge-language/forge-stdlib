#define _POSIX_C_SOURCE 200809L
#include "forge/os.h"
#include "forge/process.h"
#include "forge/thread.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

/* Each thread runs its command, then waits until the other thread has run too
 * before checking its own output, so a shared buffer is always overwritten. */
static fr_mutex_t *lock;
static fr_cond_t *ready;
static int finished;

static void wait_for_both(void) {
    fr_mutex_lock(lock);
    finished++;
    fr_cond_broadcast(ready);
    while (finished < 2) fr_cond_wait(ready, lock);
    fr_mutex_unlock(lock);
}

static void *shell_worker(void *arg) {
    (void)arg;
    CHECK(fr_proc_run("printf worker") == 0);
    wait_for_both();
    CHECK(strcmp(fr_proc_output(), "worker") == 0);
    return NULL;
}

static void *command_worker(void *arg) {
    (void)arg;
    int64_t command = fr_os_command("printf");
    CHECK(command && fr_os_command_arg(command, "worker"));
    CHECK(fr_proc_run_cmd(command) == 0);
    fr_os_command_free(command);
    wait_for_both();
    CHECK(strcmp(fr_proc_output(), "worker") == 0);
    return NULL;
}

static void independent_outputs(fr_thread_fn worker, int shell) {
    finished = 0;
    fr_thread_t *thread;
    CHECK(fr_thread_start(&thread, worker, NULL) == 0);
    if (shell) {
        CHECK(fr_proc_run("printf main") == 0);
    } else {
        int64_t command = fr_os_command("printf");
        CHECK(command && fr_os_command_arg(command, "main"));
        CHECK(fr_proc_run_cmd(command) == 0);
        fr_os_command_free(command);
    }
    wait_for_both();
    CHECK(strcmp(fr_proc_output(), "main") == 0);
    CHECK(fr_thread_join(thread) == 0);
}

static size_t count_warnings(const char *path) {
    FILE *file = fopen(path, "r");
    CHECK(file);
    char text[4096];
    size_t n = fread(text, 1, sizeof(text) - 1, file);
    fclose(file);
    text[n] = '\0';
    size_t count = 0;
    const char *needle = "forge: warning: proc_run uses the shell; use os_command\n";
    for (const char *p = text; (p = strstr(p, needle)); p += strlen(needle)) count++;
    return count;
}

int main(void) {
    /* The deprecation warning is printed once per process, on first use. */
    char *log = fr_os_temp_file();
    CHECK(log);
    fflush(stderr);
    int saved = dup(STDERR_FILENO);
    CHECK(saved >= 0 && freopen(log, "w", stderr));
    CHECK(fr_proc_run("exit 3") == 3);
    CHECK(fr_proc_run("printf 'a b'") == 0);
    fflush(stderr);
    CHECK(dup2(saved, STDERR_FILENO) == STDERR_FILENO);
    close(saved);
    CHECK(count_warnings(log) == 1);
    CHECK(strcmp(fr_proc_output(), "a b") == 0);
    unlink(log);

    lock = fr_mutex_create();
    ready = fr_cond_create();
    CHECK(lock && ready);
    independent_outputs(shell_worker, 1);
    independent_outputs(command_worker, 0);

    /* proc_run_cmd borrows the command: it can run again and is freed by the caller. */
    int64_t command = fr_os_command("printf");
    CHECK(command && fr_os_command_arg(command, "%s|") && fr_os_command_arg(command, "two words"));
    CHECK(fr_os_command_arg(command, "$(echo no)"));
    CHECK(fr_proc_run_cmd(command) == 0);
    CHECK(strcmp(fr_proc_output(), "two words|$(echo no)|") == 0);
    CHECK(fr_proc_run_cmd(command) == 0);
    CHECK(strcmp(fr_proc_output(), "two words|$(echo no)|") == 0);
    fr_os_command_free(command);
    CHECK(fr_proc_run_cmd(command) == 126 && strcmp(fr_proc_output(), "") == 0);
    CHECK(fr_proc_run_cmd(0) == 126);

    command = fr_os_command("sh");
    CHECK(command && fr_os_command_arg(command, "-c") && fr_os_command_arg(command, "printf x; exit 9"));
    CHECK(fr_proc_run_cmd(command) == 9 && strcmp(fr_proc_output(), "x") == 0);
    fr_os_command_free(command);

    /* Output beyond the 1 MiB buffer is drained and dropped, never blocking the child. */
    command = fr_os_command("head");
    CHECK(command && fr_os_command_arg(command, "-c") && fr_os_command_arg(command, "3000000"));
    CHECK(fr_os_command_arg(command, "/dev/zero"));
    CHECK(fr_proc_run_cmd(command) == 0);
    fr_os_command_free(command);

    /* Shell syntax is a program name, never interpreted. */
    char marker[128];
    snprintf(marker, sizeof(marker), "/tmp/forge-proc-shell-%ld", (long)getpid());
    unlink(marker);
    char program[192];
    snprintf(program, sizeof(program), "echo hi; touch %s", marker);
    command = fr_os_command(program);
    CHECK(command);
    CHECK(fr_proc_run_cmd(command) == 127);
    CHECK(fr_os_command_run(command) == 127);
    fr_os_command_free(command);
    CHECK(access(marker, F_OK) != 0);

    fr_cond_destroy(ready);
    fr_mutex_destroy(lock);
    puts("process regression tests passed");
    return 0;
}
