// BrainixKernel musl smoke program.
//
// Linked against a stock musl 1.2.5 built for aarch64-linux-musl with the
// Brainix syscall table. It exercises the libc startup (TLS, auxv), stdio,
// malloc, the errno-returning descriptor calls and the flat-root path layer.
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    (void)argc;
    char *heap = malloc(64);
    if (!heap) {
        puts("BRAINIX_MUSL_FAIL malloc");
        return 1;
    }
    strcpy(heap, "heap");

    char data[14] = {0};
    int fd = open("/hello.txt", O_RDONLY);
    ssize_t n = fd >= 0 ? read(fd, data, sizeof(data) - 1) : -1;
    if (fd >= 0) close(fd);

    printf("BRAINIX_MUSL_OK argv0=%s pid=%d heap=%s file=%s n=%d\n",
           argv[0], (int)getpid(), heap, data, (int)n);
    free(heap);
    return (n == 13 && strcmp(data, "Hello, world!") == 0) ? 0 : 2;
}
