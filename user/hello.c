// BrainixKernel — user/hello.c
//
// Minimal BKOS SDK example (Roadmap 2.0 item 5). It includes the single SDK
// umbrella header for the frozen ABI and the service protocols, then uses the
// ordinary userland libc calls. Build it with `make`, then run `hello` in the
// BKOS shell.
#include <bkos.h>
#include "user.h"
#include "libc.h"

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    printf("hello from BKOS (ABI v%d.%d, syscalls 0..%d)\n",
           BRAINIX_ABI_VERSION_MAJOR, BRAINIX_ABI_VERSION_MINOR,
           BRAINIX_ABI_SYS_MAX);
    return 0;
}
