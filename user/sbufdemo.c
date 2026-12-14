// user/sbufdemo.c
//
// Minimal end-to-end zero-copy shared-buffer demo (Stage 6). Creates a shared
// buffer, maps a window into this task's own address space, writes and reads
// directly at the mapped virtual address (no kernel copy on the data path),
// then unmaps and destroys it. Demonstrates the capability-gated sbuf API:
//   sbuf_create -> sbuf_map -> user writes/reads at the mapped VA -> sbuf_unmap
//   -> sbuf_destroy.
//
// Not part of the smoke/security path; run explicitly from the shell.

#include "libc.h"
#include "user.h"
#include "vfs.h"

#define SBUF_LEN   8192u
#define SBUF_VA    ((void *)0x0000000041000000ULL)

int main(void) {
    unsigned int cap = 0;
    if (sbuf_create(SBUF_LEN, FD_RIGHT_READ | FD_RIGHT_WRITE, &cap) != 0) {
        puts("[sbufdemo] create failed");
        return 1;
    }

    // Map the whole buffer at a fixed VA (page-aligned).
    if (sbuf_map(cap, SBUF_VA, 0, SBUF_LEN,
                 FD_RIGHT_READ | FD_RIGHT_WRITE) != 0) {
        puts("[sbufdemo] map failed");
        sbuf_destroy(cap);
        return 1;
    }

    // Zero-copy: write and read directly at the mapped VA.
    volatile unsigned char *buf = (volatile unsigned char *)SBUF_VA;
    for (unsigned int i = 0; i < SBUF_LEN; i++)
        buf[i] = (unsigned char)('A' + i % 26);

    int ok = 1;
    for (unsigned int i = 0; i < SBUF_LEN; i++) {
        if (buf[i] != (unsigned char)('A' + i % 26)) {
            ok = 0;
            break;
        }
    }

    if (sbuf_unmap(SBUF_VA) != 0) {
        puts("[sbufdemo] unmap failed");
        ok = 0;
    }
    if (sbuf_destroy(cap) != 0) {
        puts("[sbufdemo] destroy failed");
        ok = 0;
    }

    if (ok) {
        puts("[sbufdemo] zero-copy buffer round-trip passed");
        return 0;
    }
    puts("[sbufdemo] zero-copy buffer round-trip FAILED");
    return 1;
}
