// BrainixKernel musl smoke program.
//
// Linked against a stock musl 1.2.5 built for aarch64-linux-musl with the
// Brainix syscall table. It exercises the libc startup (TLS, auxv), stdio,
// malloc, the errno-returning descriptor calls, the flat-root path layer,
// directory enumeration (opendir/readdir/getdents64), unlink and poll.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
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

    // Directory enumeration: musl's readdir() drives getdents64 through a
    // directory descriptor obtained from openat("/", O_DIRECTORY).
    int entries = 0, saw_hello = 0;
    DIR *dir = opendir("/");
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            entries++;
            if (strcmp(entry->d_name, "hello.txt") == 0) saw_hello = 1;
        }
        closedir(dir);
    }

    // unlinkat() through musl's unlink().
    int unlinked = 0, gone = 0;
    int tmp = open("/musl-unlink.tmp", O_CREAT | O_RDWR | O_TRUNC, 0600);
    if (tmp >= 0) {
        write(tmp, "x", 1);
        close(tmp);
        unlinked = unlink("/musl-unlink.tmp") == 0;
        gone = open("/musl-unlink.tmp", O_RDONLY) < 0;
    }

    // poll() (musl routes it through ppoll) over a pipe.
    int poll_ok = 0;
    int p[2];
    if (pipe(p) == 0) {
        struct pollfd pf;
        pf.fd = p[0];
        pf.events = POLLIN;
        pf.revents = 0;
        int before = poll(&pf, 1, 0);
        if (write(p[1], "z", 1) == 1) {
            pf.revents = 0;
            int after = poll(&pf, 1, 0);
            char c = 0;
            read(p[0], &c, 1);
            poll_ok = before == 0 && after == 1 && (pf.revents & POLLIN) &&
                      c == 'z';
        }
        close(p[0]);
        close(p[1]);
    }

    // wait4()/waitid() through musl: with no children the call must fail with
    // ECHILD (fork() itself still needs clone()).
    int wait_ok = 0;
    int status = 0;
    errno = 0;
    if (wait4(-1, &status, WNOHANG, 0) == -1 && errno == ECHILD) {
        siginfo_t si;
        memset(&si, 0, sizeof(si));
        errno = 0;
        wait_ok = waitid(P_ALL, 0, &si, WEXITED | WNOHANG) == -1 &&
                  errno == ECHILD;
    }

    printf("BRAINIX_MUSL_OK argv0=%s pid=%d heap=%s file=%s n=%d "
           "dir=%d/%d unlink=%d/%d poll=%d wait=%d\n",
           argv[0], (int)getpid(), heap, data, (int)n,
           entries, saw_hello, unlinked, gone, poll_ok, wait_ok);
    free(heap);
    return (n == 13 && strcmp(data, "Hello, world!") == 0 &&
            entries >= 3 && saw_hello && unlinked && gone && poll_ok &&
            wait_ok)
        ? 0 : 2;
}
