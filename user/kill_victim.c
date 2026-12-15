#include "user_syscall.h"

__attribute__((section(".text.entry"), noreturn))
void _start(void) {
    /* Repeatedly enter SYS_YIELD so the kernel can deterministically invoke thread_kill()
     * while this process is suspended inside a syscall (in_syscall == 1). */
    for (;;) {
        u_yield();
    }
}
