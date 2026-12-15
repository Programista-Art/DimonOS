#include "libdimon.h"

static void append_str(char *dst, size_t *pos, const char *s) {
    while (*s) dst[(*pos)++] = *s++;
}

static void append_hex(char *dst, size_t *pos, uint64_t v) {
    static const char hex[] = "0123456789ABCDEF";
    dst[(*pos)++] = '0';
    dst[(*pos)++] = 'x';
    int started = 0;
    for (int shift = 60; shift >= 0; shift -= 4) {
        uint8_t nib = (uint8_t)((v >> shift) & 0xFULL);
        if (nib != 0 || started || shift == 0) {
            dst[(*pos)++] = hex[nib];
            started = 1;
        }
    }
}

int main(int argc, char **argv, const uint64_t *auxv) {
    (void)argc;
    (void)argv;
    uint64_t entry = 0;
    if (!dimon_auxv_get(auxv, AT_ENTRY, &entry)) return 1;
    if (entry < USER_PIE_BIAS_MIN || entry >= USER_PIE_BIAS_MAX) return 2;

    volatile uint64_t stack_local = 0x55AAULL;
    uint64_t stack_va = (uint64_t)(uintptr_t)&stack_local;
    uint64_t stack_min = USER_STACK_REGION_TOP - (1ULL << (USER_STACK_ASLR_BITS + 12)) - USER_STACK_SIZE;
    if (stack_va < stack_min || stack_va >= USER_STACK_REGION_TOP) return 3;

    int64_t mapped = dimon_mem_map_anon(0, 4096, DIMON_PROT_READ | DIMON_PROT_WRITE);
    if (mapped < (int64_t)USER_MMAP_BASE || (uint64_t)mapped >= USER_MMAP_END) return 4;
    if (dimon_mem_unmap((uint64_t)mapped, 4096) != 0) return 5;

    char line[128];
    size_t pos = 0;
    append_str(line, &pos, "[ASLR] entry=");
    append_hex(line, &pos, entry);
    append_str(line, &pos, " stack=");
    append_hex(line, &pos, stack_va);
    append_str(line, &pos, " mmap=");
    append_hex(line, &pos, (uint64_t)mapped);
    line[pos++] = '\n';
    line[pos] = '\0';
    dimon_debug_write(line, pos);
    return 0;
}
