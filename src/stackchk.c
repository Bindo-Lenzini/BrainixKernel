#include "stackchk.h"
#include "random.h"

extern void panic(const char *msg);

uint64_t __stack_chk_guard;

void stack_chk_init(void) {
    uint64_t g = random_u64();
    if (g == 0) g = 0xB4A1D00DC0DEULL;
    __stack_chk_guard = g;
}

void __stack_chk_fail(void) {
    panic("stack smashing detected");
}
