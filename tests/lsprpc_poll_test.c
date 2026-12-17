#define _POSIX_C_SOURCE 200809L
#include "forge/lsprpc.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#if !defined(_WIN32)
#include <unistd.h>
#include <sys/wait.h>
#include <time.h>
static void test_batched_and_partial_body(void) {
    FILE *input = tmpfile();
    assert(input);
    fputs("Content-Length: 2\r\n\r\n{}Content-Length: 81920\r\n\r\n", input);
    char chunk[1024];
    memset(chunk, 'a', sizeof(chunk));
    for (int i = 0; i < 80; ++i)
        assert(fwrite(chunk, 1, sizeof(chunk), input) == sizeof(chunk));
    fputs("Content-Length: 2\r\n\r\nokContent-Length: 3\r\n\r\nx", input);
    rewind(input);
    assert(dup2(fileno(input), STDIN_FILENO) == STDIN_FILENO);
    fclose(input);

    assert(fr_lsp_poll(0) == 1);
    const char *message = fr_lsp_message();
    assert(strcmp(message, "{}") == 0);
    assert(fr_lsp_poll(0) == 0);
    assert(strcmp(message, "{}") == 0);
    assert(fr_lsp_poll(0) == 1);
    assert(strlen(message) == 81920 && message[0] == 'a' && message[81919] == 'a');
    assert(fr_lsp_poll(0) == 1 && strcmp(message, "ok") == 0);
    assert(fr_lsp_poll(0) == -2 && strcmp(message, "ok") == 0);
    assert(fr_lsp_poll(0) == -2);
}

static void test_fragmented_header_scan(void) {
    int input[2];
    assert(pipe(input) == 0);
    assert(dup2(input[0], STDIN_FILENO) == STDIN_FILENO);
    close(input[0]);

    char header[8192];
    static const char prefix[] = "Content-Length: 1\r\nX: ";
    memcpy(header, prefix, sizeof(prefix) - 1);
    memset(header + sizeof(prefix) - 1, 'x',
           sizeof(header) - (sizeof(prefix) - 1) - 4);
    memcpy(header + sizeof(header) - 4, "\r\n\r\n", 4);

    static const char first[] = "Content-Length: 1\r\n\r\nz";
    assert(write(input[1], first, sizeof(first) - 1) == (ssize_t)(sizeof(first) - 1));
    assert(write(input[1], header, 257) == 257);
    assert(fr_lsp_poll(0) == 1 && strcmp(fr_lsp_message(), "z") == 0);
    assert(fr_lsp_poll(0) == 0);
    for (size_t i = 257; i < sizeof(header); ++i) {
        assert(write(input[1], header + i, 1) == 1);
        assert(fr_lsp_poll(0) == 0);
    }
    assert(write(input[1], "q", 1) == 1);
    assert(fr_lsp_poll(0) == 1 && strcmp(fr_lsp_message(), "q") == 0);
    close(input[1]);
    assert(fr_lsp_poll(0) == -1);
}

int main(void) {
    int pipefd[2];assert(pipe(pipefd)==0);
    pid_t pid=fork();assert(pid>=0);
    if(!pid){
        close(pipefd[1]);assert(dup2(pipefd[0],0)==0);close(pipefd[0]);
        assert(fr_lsp_poll(20)==0);
        while(fr_lsp_poll(50)==0){}
        assert(!strcmp(fr_lsp_message(),"hello"));
        while(fr_lsp_poll(50)==0){}
        assert(!strcmp(fr_lsp_message(),"world"));
        assert(fr_lsp_poll(50)==-1);_exit(0);
    }
    close(pipefd[0]);
    /* partial header, then coalesced body and next frame */
    assert(write(pipefd[1],"Content-Len",11)==11);
    struct timespec delay={0,50000000}; nanosleep(&delay,NULL);
    const char *rest="gth: 5\r\n\r\nhelloContent-Length: 5\r\n\r\nworld";
    assert(write(pipefd[1],rest,strlen(rest))==(ssize_t)strlen(rest));close(pipefd[1]);
    int status;assert(waitpid(pid,&status,0)==pid);assert(WIFEXITED(status)&&WEXITSTATUS(status)==0);
    #define BAD_FRAME(text) {text, sizeof(text)-1}
    const struct { const char *data; size_t size; } bad[] = {
        BAD_FRAME("Content-Length: -1\r\n\r\n"),
        BAD_FRAME("Content-Length: 1048577\r\n\r\n"),
        BAD_FRAME("Content-Length: 2x\r\n\r\n"),
        BAD_FRAME("Content-Length: 5\r\n\r\nab"),
        BAD_FRAME("Content-Length: 2\r\nContent-Length: 2\r\n\r\n{}"),
        BAD_FRAME("Content-Length: 2\r\n\0ignored\r\n\r\n{}"),
        BAD_FRAME("Content-Length: 2\r\n\r\na\0"),
        BAD_FRAME("Content-Length: 0\r\n\r\n"),
    };
    #undef BAD_FRAME
    for(size_t i=0;i<sizeof(bad)/sizeof(bad[0]);i++){
        assert(pipe(pipefd)==0);pid=fork();assert(pid>=0);
        if(!pid){close(pipefd[1]);dup2(pipefd[0],0);close(pipefd[0]);int r=0;while(!r)r=(int)fr_lsp_poll(50);assert(r==-2);_exit(0);}
        close(pipefd[0]);assert(write(pipefd[1],bad[i].data,bad[i].size)==(ssize_t)bad[i].size);close(pipefd[1]);
        assert(waitpid(pid,&status,0)==pid);assert(WIFEXITED(status)&&WEXITSTATUS(status)==0);
    }
    pid=fork();assert(pid>=0);
    if(!pid){test_batched_and_partial_body();_exit(0);}
    assert(waitpid(pid,&status,0)==pid);assert(WIFEXITED(status)&&WEXITSTATUS(status)==0);
    pid=fork();assert(pid>=0);
    if(!pid){test_fragmented_header_scan();_exit(0);}
    assert(waitpid(pid,&status,0)==pid);assert(WIFEXITED(status)&&WEXITSTATUS(status)==0);
    puts("fragmented/coalesced framing, strict bounds and truncated EOF passed");return 0;
}
#else
int main(void){assert(fr_lsp_poll(0)==-3);return 0;}
#endif
