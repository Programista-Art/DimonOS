#include "libdimon.h"

/* Repeatedly spawns /BIN/WORKERA.ELF in waves while yielding between calls,
 * stressing concurrent dimonfs reads against desktop-thread writes and ATA flushes. */
int main(void) {
    int spawned = 0;
    for (int wave = 0; wave < 8; wave++) {
        int retries = 0;
        for (;;) {
            int64_t rc = dimon_spawn("/BIN/WORKERA.ELF");
            if (rc > 0) {
                spawned++;
                break;
            }
            if (rc == -DIMON_EAGAIN && retries < 200) {
                retries++;
                dimon_yield();
                continue;
            }
            dimon_puts("[FS-SPAWNR] FAIL: unexpected spawn error\n");
            return 1;
        }
        dimon_yield();
        dimon_yield();
    }
    dimon_puts("[FS-SPAWNR] PASS (waves=8)\n");
    return (spawned == 8) ? 0 : 2;
}
