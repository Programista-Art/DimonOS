#include "libdimon.h"

int main(void) {
    /* Spawned with max_pages=512: attempting to grant a child >512 pages must fail with -DIMON_EPERM. */
    if (dimon_spawn_limit("/BIN/WORKERA.ELF", 1024ULL) != -DIMON_EPERM) {
        dimon_puts("[USER] spawncap FAIL (escalation allowed)\n");
        return 1;
    }

    /* Spawn DIMON_PROC_MAX_CHILDREN (4) live children, then verify the 5th returns -DIMON_EAGAIN. */
    for (unsigned i = 0; i < DIMON_PROC_MAX_CHILDREN; i++) {
        int64_t pid = dimon_spawn_limit("/BIN/KILLVIC.ELF", 256ULL);
        if (pid <= 0) {
            dimon_puts("[USER] spawncap FAIL (could not spawn child)\n");
            return 2;
        }
    }

    int64_t over = dimon_spawn_limit("/BIN/KILLVIC.ELF", 256ULL);
    if (over != -DIMON_EAGAIN) {
        dimon_puts("[USER] spawncap FAIL (expected -DIMON_EAGAIN)\n");
        return 3;
    }

    dimon_puts("[USER] spawncap PASS (child_limit=4 eagain=OK escal=EPERM)\n");
    return 0;
}
