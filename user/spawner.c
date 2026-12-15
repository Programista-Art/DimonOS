#include "libdimon.h"

/* Static pointer tables emit genuine R_X86_64_RELATIVE relocations in static PIE. */
static const char s_path_a[] = "/BIN/WORKERA.ELF";
static const char s_path_b[] = "/BIN/WORKERB.ELF";
static const char s_reloc_tag[] = "[USER] spawner reloc OK\n";

static const char *const g_child_paths[2] = { s_path_a, s_path_b };
static const char *const g_reloc_table[2] = { s_reloc_tag, s_path_a };

/* 8 KiB BSS tail to verify ELF loader zeroes p_memsz beyond p_filesz. */
static uint64_t g_bss_check[1024];

static void fail(int code) {
    dimon_puts("[USER] spawner FAIL\n");
    dimon_exit(code);
}

int main(int argc, char **argv, const uint64_t *auxv) {
    /* 1. Verify argc/argv and SysV auxiliary vector. */
    if (argc != 1 || !argv || !argv[0] || argv[1] != NULL) fail(1);
    if (dimon_strcmp(argv[0], "/BIN/SPAWNER.ELF") != 0) fail(2);

    uint64_t at_phdr = 0, at_phnum = 0, at_pagesz = 0, at_entry = 0;
    if (!dimon_auxv_get(auxv, AT_PHDR, &at_phdr) || at_phdr == 0) fail(3);
    if (!dimon_auxv_get(auxv, AT_PHNUM, &at_phnum) || at_phnum < 2 || at_phnum > 32) fail(4);
    if (!dimon_auxv_get(auxv, AT_PAGESZ, &at_pagesz) || at_pagesz != 4096ULL) fail(5);
    if (!dimon_auxv_get(auxv, AT_ENTRY, &at_entry) ||
        at_entry < USER_PIE_BIAS_MIN || at_entry >= USER_PIE_BIAS_MAX) fail(6);

    /* Confirm AT_PHDR points to mapped readable program headers (PT_PHDR/PT_LOAD type != 0). */
    const volatile uint32_t *ph0 = (const volatile uint32_t *)(uintptr_t)at_phdr;
    if (*ph0 == 0u) fail(7);

    /* 2. Verify R_X86_64_RELATIVE relocation via volatile-indexed static pointer tables. */
    volatile int idx0 = 0;
    volatile int idx1 = 1;
    const char *reloc_msg = g_reloc_table[idx0];
    if (dimon_strcmp(reloc_msg, "[USER] spawner reloc OK\n") != 0) fail(8);
    dimon_puts(reloc_msg);
    if (dimon_strcmp(g_child_paths[idx0], "/BIN/WORKERA.ELF") != 0) fail(9);
    if (dimon_strcmp(g_child_paths[idx1], "/BIN/WORKERB.ELF") != 0) fail(10);

    /* 3. Verify zero-filled BSS tail. */
    for (size_t i = 0; i < 1024; i++) {
        if (g_bss_check[i] != 0ULL) fail(11);
        g_bss_check[i] = 0x5A5A0000ULL + (uint64_t)i;
    }
    if (g_bss_check[0] != 0x5A5A0000ULL || g_bss_check[1023] != 0x5A5A03FFULL) fail(12);

    /* 4. Hostile DIMON_SYS_SPAWN path validation from Ring 3. */
    if (dimon_syscall2(DIMON_SYS_SPAWN, 0ULL, 0ULL) != -DIMON_EFAULT) fail(20);
    if (dimon_syscall2(DIMON_SYS_SPAWN, 0xFFFFFFFF80200000ULL, 0ULL) != -DIMON_EFAULT) fail(21);
    if (dimon_syscall2(DIMON_SYS_SPAWN, 0x0000000090000000ULL, 0ULL) != -DIMON_EFAULT) fail(22);
    if (dimon_syscall2(DIMON_SYS_SPAWN, 0x0000800000000000ULL, 0ULL) != -DIMON_EFAULT) fail(23);
    if (dimon_spawn("") != -DIMON_EINVAL) fail(24);
    if (dimon_spawn("BIN/WORKERA.ELF") != -DIMON_EINVAL) fail(25);
    if (dimon_spawn("/BIN/../WORKERA.ELF") != -DIMON_EINVAL) fail(26);
    if (dimon_spawn("/BIN") != -DIMON_EACCES) fail(27);
    if (dimon_spawn("/BIN/NOPE.ELF") != -DIMON_ENOENT) fail(28);

    /* Overlong path (>= DIMON_SPAWN_PATH_MAX without NUL) must return -DIMON_ENAMETOOLONG. */
    char long_path[160];
    long_path[0] = '/';
    for (size_t i = 1; i < sizeof(long_path); i++) long_path[i] = 'A';
    if (dimon_spawn(long_path) != -DIMON_ENAMETOOLONG) fail(29);

    /* Page-boundary string test: NUL-terminated path ending on the very last byte of a
     * mapped page right before an unmapped page must NOT spuriously -DIMON_EFAULT. */
    int64_t pg = dimon_mem_map_anon(0, 4096, DIMON_PROT_READ | DIMON_PROT_WRITE);
    if (pg < (int64_t)USER_MMAP_BASE) fail(30);
    const char *missing = "/BIN/NOPE.ELF";
    size_t mlen = dimon_strlen(missing) + 1u;
    char *edge = (char *)(uintptr_t)((uint64_t)pg + 4096ULL - (uint64_t)mlen);
    for (size_t i = 0; i < mlen; i++) edge[i] = missing[i];
    if (dimon_spawn(edge) != -DIMON_ENOENT) fail(31);
    if (dimon_mem_unmap((uint64_t)pg, 4096) != 0) fail(32);

    /* Directory allowlist enforcement: Ring 3 spawn is restricted to /BIN/ only. */
    if (dimon_spawn("/BAD/WXSEG.ELF") != -DIMON_EACCES) fail(33);
    if (dimon_spawn("/BAD/MAGIC.ELF") != -DIMON_EACCES) fail(34);
    if (dimon_spawn("/SNAKE.APP") != -DIMON_EACCES) fail(36);
    if (dimon_spawn("/DOCS/NOTES.TXT") != -DIMON_EACCES) fail(37);
    if (dimon_spawn("/BIN/SUB/X.ELF") != -DIMON_EACCES) fail(38);

    /* Parameterized per-process page limit checks. */
    if (dimon_spawn_limit("/BIN/WORKERA.ELF", DIMON_PROC_HARD_MAX_PAGES + 1ULL) != -DIMON_EINVAL) fail(39);
    if (dimon_spawn_limit("/BIN/WORKERA.ELF", 1ULL) != -DIMON_ENOMEM) fail(40);

    /* 5. Spawn two ELF64 programs from disk concurrently via DIMON_SYS_SPAWN. */
    int64_t pid_a = dimon_spawn(g_child_paths[idx0]);
    int64_t pid_b = dimon_spawn(g_child_paths[idx1]);
    if (pid_a <= 0 || pid_b <= 0 || pid_a == pid_b) fail(35);

    dimon_puts("[USER] spawner PASS (pie_reloc=OK auxv=OK hostile_spawn=OK children=2)\n");
    return 0;
}
