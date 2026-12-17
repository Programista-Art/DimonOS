#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include "io.h"
#include "ata.h"
#include "mm.h"
#include "syscall.h"
#include "elf.h"
#include "fpu.h"
#include "acpi.h"
#include "apic.h"
#include "spinlock.h"
#include "percpu.h"
#include "smp.h"
#include "../../dimon64.h"
#include "../../dimonfs.h"
#include "../../kernel_runtime.h"
#include "../../desktop.h"
#include "../../font8x16.h"

/* --- Standard Memory Functions (Freestanding) ---
 * Explicitly prevent GCC's -ftree-loop-distribute-patterns from rewriting
 * these implementations into recursive self-calls (GCC PR56888), and use
 * explicit x86_64 string instructions where available. */
__attribute__((optimize("no-tree-loop-distribute-patterns")))
void *memset(void *s, int c, size_t n) {
#if defined(__x86_64__)
    void *dst = s;
    __asm__ volatile("cld\n\trep stosb"
                     : "+D"(dst), "+c"(n)
                     : "a"((uint8_t)c)
                     : "memory");
    return s;
#else
    volatile uint8_t *p = (volatile uint8_t *)s;
    uint8_t v = (uint8_t)c;
    for (size_t i = 0; i < n; i++) p[i] = v;
    return s;
#endif
}

__attribute__((optimize("no-tree-loop-distribute-patterns")))
void *memcpy(void *dest, const void *src, size_t n) {
#if defined(__x86_64__)
    void *d = dest;
    const void *s = src;
    __asm__ volatile("cld\n\trep movsb"
                     : "+D"(d), "+S"(s), "+c"(n)
                     :
                     : "memory");
    return dest;
#else
    volatile uint8_t *d = (volatile uint8_t *)dest;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dest;
#endif
}

__attribute__((optimize("no-tree-loop-distribute-patterns")))
void *memmove(void *dest, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dest;
    const uint8_t *s = (const uint8_t *)src;
    if (d == s || n == 0) return dest;
    if (d < s || d >= s + n) {
        return memcpy(dest, src, n);
    }
    volatile uint8_t *vd = (volatile uint8_t *)d;
    const volatile uint8_t *vs = (const volatile uint8_t *)s;
    for (size_t i = n; i > 0; i--) vd[i - 1] = vs[i - 1];
    return dest;
}

size_t strlen(const char *s) {
    size_t len = 0;
    while (s[len]) len++;
    return len;
}

#ifndef __x86_64__
/* --- 64-bit Integer Math Helpers for 32-bit GCC Freestanding Target --- */
static uint64_t __udivmoddi4(uint64_t num, uint64_t den, uint64_t *rem_p) {
    if (den == 0) {
        if (rem_p) *rem_p = 0;
        return 0;
    }
    uint64_t quot = 0, rem = 0;
    for (int i = 63; i >= 0; i--) {
        rem = (rem << 1) | ((num >> i) & 1ULL);
        if (rem >= den) {
            rem -= den;
            quot |= (1ULL << i);
        }
    }
    if (rem_p) *rem_p = rem;
    return quot;
}

uint64_t __udivdi3(uint64_t a, uint64_t b) {
    return __udivmoddi4(a, b, NULL);
}

uint64_t __umoddi3(uint64_t a, uint64_t b) {
    uint64_t r;
    __udivmoddi4(a, b, &r);
    return r;
}

int64_t __divdi3(int64_t a, int64_t b) {
    int neg = 0;
    if (a < 0) { a = -a; neg = !neg; }
    if (b < 0) { b = -b; neg = !neg; }
    uint64_t res = __udivmoddi4((uint64_t)a, (uint64_t)b, NULL);
    return neg ? -(int64_t)res : (int64_t)res;
}

int64_t __moddi3(int64_t a, int64_t b) {
    int neg = 0;
    if (a < 0) { a = -a; neg = 1; }
    if (b < 0) { b = -b; }
    uint64_t rem;
    __udivmoddi4((uint64_t)a, (uint64_t)b, &rem);
    return neg ? -(int64_t)rem : (int64_t)rem;
}

/* Combined signed divmod used by gcc for a/b and a%b pairs. */
int64_t __divmoddi4(int64_t a, int64_t b, int64_t *rem_p) {
    int neg_q = 0, neg_r = 0;
    if (a < 0) { a = -a; neg_q = !neg_q; neg_r = 1; }
    if (b < 0) { b = -b; neg_q = !neg_q; }
    uint64_t rem;
    uint64_t quot = __udivmoddi4((uint64_t)a, (uint64_t)b, &rem);
    if (rem_p) *rem_p = neg_r ? -(int64_t)rem : (int64_t)rem;
    return neg_q ? -(int64_t)quot : (int64_t)quot;
}
#endif

/* --- Lightweight Freestanding vsnprintf / snprintf --- */
int vsnprintf(char *str, size_t size, const char *format, va_list ap) {
    if (!str || size == 0) return 0;
    size_t pos = 0;

    for (const char *p = format; *p; p++) {
        if (*p != '%') {
            if (pos + 1 < size) str[pos] = *p;
            pos++;
            continue;
        }
        p++;
        if (*p == '%') {
            if (pos + 1 < size) str[pos] = '%';
            pos++;
            continue;
        }

        int zero_pad = 0;
        int width = 0;
        if (*p == '0') {
            zero_pad = 1;
            p++;
        }
        while (*p >= '0' && *p <= '9') {
            width = width * 10 + (*p - '0');
            p++;
        }

        int is_long_long = 0;
        int is_long = 0;
        if (*p == 'z') {
            is_long_long = (sizeof(size_t) == 8);
            is_long = (sizeof(size_t) == 4);
            p++;
        } else if (*p == 'l') {
            p++;
            if (*p == 'l') {
                is_long_long = 1;
                p++;
            } else {
                is_long = 1;
            }
        }

        if (*p == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            while (*s) {
                if (pos + 1 < size) str[pos] = *s;
                pos++;
                s++;
            }
        } else if (*p == 'd' || *p == 'i') {
            int64_t val = is_long_long ? va_arg(ap, int64_t) : (is_long ? va_arg(ap, long) : va_arg(ap, int));
            uint64_t u;
            if (val < 0) {
                if (pos + 1 < size) str[pos] = '-';
                pos++;
                u = (uint64_t)(-(val + 1)) + 1ULL;
            } else {
                u = (uint64_t)val;
            }
            char buf[24];
            int n = 0;
            if (u == 0) buf[n++] = '0';
            while (u > 0) {
                buf[n++] = (char)('0' + (u % 10));
                u /= 10;
            }
            while (n < width) {
                if (pos + 1 < size) str[pos] = zero_pad ? '0' : ' ';
                pos++;
                width--;
            }
            while (n > 0) {
                if (pos + 1 < size) str[pos] = buf[--n];
                else n--;
                pos++;
            }
        } else if (*p == 'u') {
            uint64_t u = is_long_long ? va_arg(ap, uint64_t) : (is_long ? va_arg(ap, unsigned long) : va_arg(ap, unsigned int));
            char buf[24];
            int n = 0;
            if (u == 0) buf[n++] = '0';
            while (u > 0) {
                buf[n++] = (char)('0' + (u % 10));
                u /= 10;
            }
            while (n < width) {
                if (pos + 1 < size) str[pos] = zero_pad ? '0' : ' ';
                pos++;
                width--;
            }
            while (n > 0) {
                if (pos + 1 < size) str[pos] = buf[--n];
                else n--;
                pos++;
            }
        } else if (*p == 'x' || *p == 'X') {
            uint64_t u = is_long_long ? va_arg(ap, uint64_t) : (is_long ? va_arg(ap, unsigned long) : va_arg(ap, unsigned int));
            char hex_digits[] = "0123456789abcdef";
            if (*p == 'X') for (int i = 10; i < 16; i++) hex_digits[i] = (char)('A' + (i - 10));
            char buf[24];
            int n = 0;
            if (u == 0) buf[n++] = '0';
            while (u > 0) {
                buf[n++] = hex_digits[u & 0x0F];
                u >>= 4;
            }
            while (n < width) {
                if (pos + 1 < size) str[pos] = zero_pad ? '0' : ' ';
                pos++;
                width--;
            }
            while (n > 0) {
                if (pos + 1 < size) str[pos] = buf[--n];
                else n--;
                pos++;
            }
        } else if (*p == 'c') {
            char c = (char)va_arg(ap, int);
            if (pos + 1 < size) str[pos] = c;
            pos++;
        } else if (*p == 'p') {
            uintptr_t ptr = (uintptr_t)va_arg(ap, void *);
            if (pos + 1 < size) str[pos] = '0';
            pos++;
            if (pos + 1 < size) str[pos] = 'x';
            pos++;
            char buf[20];
            int n = 0;
            if (ptr == 0) buf[n++] = '0';
            while (ptr > 0) {
                buf[n++] = "0123456789ABCDEF"[ptr & 0x0F];
                ptr >>= 4;
            }
            while (n > 0) {
                if (pos + 1 < size) str[pos] = buf[--n];
                else n--;
                pos++;
            }
        }
    }

    if (pos < size) str[pos] = '\0';
    else str[size - 1] = '\0';
    return (int)pos;
}

int snprintf(char *str, size_t size, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    int rc = vsnprintf(str, size, format, ap);
    va_end(ap);
    return rc;
}

/* --- Serial Output (COM1 0x3F8) for Debugging & Telemetry ---
 * Minimal spinlock protects only the COM1 UART port so AP error/mismatch logs
 * cannot interleave with BSP output. Never acquired in NMI context; fatal panic
 * paths break the lock so crash diagnostics always print. */
static int g_serial_init = 0;
static SpinLock g_serial_lock = SPINLOCK_INIT_RANK(LOCK_RANK_SERIAL, "serial");
static int g_serial_bypass_lock = 0;

static void serial_init(void) {
    outb(0x3F9, 0x00);
    outb(0x3FB, 0x80);
    outb(0x3F8, 0x03); /* 38400 baud */
    outb(0x3F9, 0x00);
    outb(0x3FB, 0x03);
    outb(0x3FA, 0xC7);
    outb(0x3FC, 0x0B);
    g_serial_init = 1;
}

static void baremetal_putchar_unlocked(char c) {
    if (!g_serial_init) serial_init();
    if (c == '\n') baremetal_putchar_unlocked('\r');
    uint32_t timeout = 50000;
    while ((inb(0x3FD) & 0x20) == 0 && --timeout);
    if (timeout > 0) outb(0x3F8, (uint8_t)c);
}

void baremetal_putchar(char c) {
    if (atomic_load_acquire(&g_serial_bypass_lock)) {
        baremetal_putchar_unlocked(c);
        return;
    }
    uintptr_t flags = spin_lock_irqsave(&g_serial_lock);
    baremetal_putchar_unlocked(c);
    spin_unlock_irqrestore(&g_serial_lock, flags);
}

static void serial_puts(const char *s) {
    if (atomic_load_acquire(&g_serial_bypass_lock)) {
        while (*s) baremetal_putchar_unlocked(*s++);
        return;
    }
    uintptr_t flags = spin_lock_irqsave(&g_serial_lock);
    while (*s) baremetal_putchar_unlocked(*s++);
    spin_unlock_irqrestore(&g_serial_lock, flags);
}

static void serial_force_unlock_for_panic(void) {
    spin_force_unlock_for_panic(&g_serial_lock);
    atomic_store_release(&g_serial_bypass_lock, 1);
}

void serial_printf(const char *fmt, ...) __attribute__((used));
void serial_printf(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    serial_puts(buf);
}

/* --- Multiboot 2 Specification Structures --- */
#define MULTIBOOT2_BOOTLOADER_MAGIC 0x36D76289u

#define MB2_TAG_END              0u
#define MB2_TAG_CMDLINE          1u
#define MB2_TAG_BOOT_LOADER_NAME 2u
#define MB2_TAG_BASIC_MEMINFO    4u
#define MB2_TAG_MMAP             6u
#define MB2_TAG_FRAMEBUFFER      8u
#define MB2_TAG_ACPI_OLD         14u
#define MB2_TAG_ACPI_NEW         15u
#define MB2_TAG_LOAD_BASE_ADDR   21u

struct mb2_info_header {
    uint32_t total_size;
    uint32_t reserved;
} __attribute__((packed));

struct mb2_tag {
    uint32_t type;
    uint32_t size;
} __attribute__((packed));

struct mb2_tag_string {
    uint32_t type;
    uint32_t size;
    char     string[];
} __attribute__((packed));

struct mb2_tag_basic_meminfo {
    uint32_t type;
    uint32_t size;
    uint32_t mem_lower;
    uint32_t mem_upper;
} __attribute__((packed));

struct mb2_mmap_entry {
    uint64_t addr;
    uint64_t len;
    uint32_t type; /* 1 = available RAM */
    uint32_t zero;
} __attribute__((packed));

struct mb2_tag_mmap {
    uint32_t type;
    uint32_t size;
    uint32_t entry_size;
    uint32_t entry_version;
} __attribute__((packed));

struct mb2_tag_framebuffer {
    uint32_t type;
    uint32_t size;
    uint64_t framebuffer_addr;
    uint32_t framebuffer_pitch;
    uint32_t framebuffer_width;
    uint32_t framebuffer_height;
    uint8_t  framebuffer_bpp;
    uint8_t  framebuffer_type;
    uint16_t reserved;
} __attribute__((packed));

struct mb2_tag_load_base_addr {
    uint32_t type;
    uint32_t size;
    uint32_t load_base_addr;
} __attribute__((packed));

/* Linear Framebuffer Global Parameters */
static uint64_t  g_lfb_base        = 0;
static uintptr_t g_lfb_virt        = 0;
static uint64_t  g_lfb_mapped_size = 0;
static uint32_t  g_lfb_pitch  = 0;
static uint32_t  g_lfb_width  = 0;
static uint32_t  g_lfb_height = 0;
static uint8_t   g_lfb_bpp    = 0;
static int       g_fb_flushing   = 0;
static int       g_fb_panic_mode = 0;
static char      g_cmdline[256];

/* Saved Multiboot2 memory map for PMM initialization */
static PhysMemRegion g_mb2_regions[MM_MAX_REGIONS];
static uint32_t      g_mb2_region_count = 0;
static uint64_t      g_mb2_phys         = 0;
static uint32_t      g_mb2_total_size   = 0;
static uint32_t      g_mb2_load_base    = 0;
static uint8_t       g_mb2_acpi1_rsdp[64];
static size_t        g_mb2_acpi1_len    = 0;
static uint8_t       g_mb2_acpi2_rsdp[64];
static size_t        g_mb2_acpi2_len    = 0;

extern uint32_t g_boot_long_mode_ok;
extern uint32_t g_boot_efer_lo;
extern uint32_t g_boot_nx_ok;
extern uint64_t g_kernel_phys_delta;
extern uint64_t g_syscall_iretq_fallbacks;
extern uint8_t  _kernel_phys_start[];

#ifdef DIMON_REQUIRE_SMEP_SMAP
static int g_require_smep_smap = 1;
#else
static int g_require_smep_smap = 0;
#endif

const char *kernel_cmdline(void) {
    return g_cmdline;
}

static int boot_cmdline_has(const char *tok) {
    size_t tlen = strlen(tok);
    if (tlen == 0) return 0;
    const char *p = g_cmdline;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        const char *start = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        size_t len = (size_t)(p - start);
        if (len == tlen && memcmp(start, tok, tlen) == 0) return 1;
    }
    return 0;
}

#ifdef DIMON_SELFTEST
static int cmdline_has_token(const char *tok) {
    size_t tlen = strlen(tok);
    if (tlen == 0) return 0;
    const char *p = g_cmdline;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        const char *start = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        size_t len = (size_t)(p - start);
        if (len == tlen && memcmp(start, tok, tlen) == 0) return 1;
    }
    return 0;
}
#endif

static void parse_multiboot(uint32_t magic, uintptr_t mb_addr) {
    g_cmdline[0] = '\0';
    g_lfb_base   = 0;

    if (g_boot_long_mode_ok) {
        serial_printf("[DimonOS] Long mode trampoline verified: EFER=0x%X (LMA=%u, NXE=%u)\n",
                      g_boot_efer_lo, (g_boot_efer_lo >> 10) & 1u, (g_boot_efer_lo >> 11) & 1u);
    }

    if (magic != MULTIBOOT2_BOOTLOADER_MAGIC || mb_addr == 0 || (mb_addr & 7u) != 0) {
        serial_printf("[WARN] Invalid Multiboot2 magic/addr: magic=0x%X addr=0x%llX (expected 0x%X)\n",
                      magic, (unsigned long long)mb_addr, MULTIBOOT2_BOOTLOADER_MAGIC);
        g_lfb_base   = 0xFD000000ULL;
        g_lfb_pitch  = DIMON64_LFB_WIDTH * 4;
        g_lfb_width  = DIMON64_LFB_WIDTH;
        g_lfb_height = DIMON64_LFB_HEIGHT;
        g_lfb_bpp    = 32;
        return;
    }

    const uint8_t *base = (const uint8_t *)mb_addr;
    const struct mb2_info_header *hdr = (const struct mb2_info_header *)base;
    uint32_t total_size = hdr->total_size;
    if (total_size < sizeof(*hdr) || total_size > 1024u * 1024u) {
        serial_printf("[WARN] Implausible Multiboot2 total_size=%u\n", total_size);
        return;
    }
    g_mb2_phys = (uint64_t)mb_addr;
    g_mb2_total_size = total_size;
    g_mb2_region_count = 0;
    g_mb2_acpi1_len = 0;
    g_mb2_acpi2_len = 0;
    serial_printf("[DimonOS] Multiboot2 info at %p (total_size=%u B)\n", (const void *)base, total_size);

    uint32_t off = sizeof(*hdr);
    while (off + sizeof(struct mb2_tag) <= total_size) {
        const struct mb2_tag *tag = (const struct mb2_tag *)(base + off);
        if (tag->size < sizeof(struct mb2_tag) || tag->size > total_size - off) break;

        if (tag->type == MB2_TAG_END) {
            break;
        } else if (tag->type == MB2_TAG_CMDLINE && tag->size > sizeof(struct mb2_tag)) {
            const struct mb2_tag_string *s = (const struct mb2_tag_string *)tag;
            size_t max_len = tag->size - sizeof(struct mb2_tag);
            size_t i = 0;
            while (i < max_len && s->string[i] && i + 1 < sizeof(g_cmdline)) {
                g_cmdline[i] = s->string[i];
                i++;
            }
            g_cmdline[i] = '\0';
            if (g_cmdline[0]) serial_printf("[DimonOS] Cmdline: %s\n", g_cmdline);
            if (boot_cmdline_has("require_smep_smap=1")) {
                g_require_smep_smap = 1;
                serial_puts("[DimonOS] Boot option: require_smep_smap=1 (refusing user processes without SMEP+SMAP)\n");
            }
        } else if (tag->type == MB2_TAG_BOOT_LOADER_NAME && tag->size > sizeof(struct mb2_tag)) {
            const struct mb2_tag_string *s = (const struct mb2_tag_string *)tag;
            serial_printf("[DimonOS] Bootloader: %s\n", s->string);
        } else if (tag->type == MB2_TAG_BASIC_MEMINFO && tag->size >= sizeof(struct mb2_tag_basic_meminfo)) {
            const struct mb2_tag_basic_meminfo *m = (const struct mb2_tag_basic_meminfo *)tag;
            serial_printf("[DimonOS] Basic memory: lower=%u KB, upper=%u KB (total ~%u MB)\n",
                          m->mem_lower, m->mem_upper, (m->mem_upper + 1024u) / 1024u);
        } else if (tag->type == MB2_TAG_MMAP && tag->size >= sizeof(struct mb2_tag_mmap)) {
            const struct mb2_tag_mmap *mm = (const struct mb2_tag_mmap *)tag;
            if (mm->entry_size >= sizeof(struct mb2_mmap_entry)) {
                uint64_t usable_bytes = 0;
                uint32_t regions = 0;
                for (uint32_t eoff = sizeof(*mm); eoff + mm->entry_size <= tag->size; eoff += mm->entry_size) {
                    const struct mb2_mmap_entry *e = (const struct mb2_mmap_entry *)((const uint8_t *)mm + eoff);
                    if (g_mb2_region_count < MM_MAX_REGIONS) {
                        g_mb2_regions[g_mb2_region_count].addr = e->addr;
                        g_mb2_regions[g_mb2_region_count].len  = e->len;
                        g_mb2_regions[g_mb2_region_count].type = e->type;
                        g_mb2_region_count++;
                    }
                    if (e->type == 1u) {
                        usable_bytes += e->len;
                        regions++;
                    }
                }
                serial_printf("[DimonOS] Multiboot2 mmap: %u usable RAM regions (~%u MB)\n",
                              regions, (unsigned)(usable_bytes / (1024ULL * 1024ULL)));
            }
        } else if (tag->type == MB2_TAG_LOAD_BASE_ADDR && tag->size >= sizeof(struct mb2_tag_load_base_addr)) {
            const struct mb2_tag_load_base_addr *lb = (const struct mb2_tag_load_base_addr *)tag;
            g_mb2_load_base = lb->load_base_addr;
        } else if (tag->type == MB2_TAG_ACPI_OLD && tag->size > sizeof(struct mb2_tag)) {
            size_t plen = (size_t)(tag->size - sizeof(struct mb2_tag));
            if (plen > sizeof(g_mb2_acpi1_rsdp)) plen = sizeof(g_mb2_acpi1_rsdp);
            memcpy(g_mb2_acpi1_rsdp, (const uint8_t *)tag + sizeof(struct mb2_tag), plen);
            g_mb2_acpi1_len = plen;
        } else if (tag->type == MB2_TAG_ACPI_NEW && tag->size > sizeof(struct mb2_tag)) {
            size_t plen = (size_t)(tag->size - sizeof(struct mb2_tag));
            if (plen > sizeof(g_mb2_acpi2_rsdp)) plen = sizeof(g_mb2_acpi2_rsdp);
            memcpy(g_mb2_acpi2_rsdp, (const uint8_t *)tag + sizeof(struct mb2_tag), plen);
            g_mb2_acpi2_len = plen;
        } else if (tag->type == MB2_TAG_FRAMEBUFFER && tag->size >= sizeof(struct mb2_tag_framebuffer)) {
            const struct mb2_tag_framebuffer *fb = (const struct mb2_tag_framebuffer *)tag;
            if (fb->framebuffer_addr != 0) {
                g_lfb_base   = fb->framebuffer_addr;
                g_lfb_pitch  = fb->framebuffer_pitch;
                g_lfb_width  = fb->framebuffer_width;
                g_lfb_height = fb->framebuffer_height;
                g_lfb_bpp    = fb->framebuffer_bpp;
                serial_printf("[DimonOS] Detected LFB via Multiboot2 FB: base=0x%llX pitch=%u res=%ux%u bpp=%u type=%u\n",
                              (unsigned long long)g_lfb_base, g_lfb_pitch, g_lfb_width, g_lfb_height, g_lfb_bpp,
                              fb->framebuffer_type);
            }
        }

        uint32_t step = (tag->size + 7u) & ~7u;
        if (step == 0 || step > total_size - off) break;
        off += step;
    }

    uint64_t link_base   = (uint64_t)(uintptr_t)_kernel_phys_start;
    uint64_t actual_base = link_base + g_kernel_phys_delta;
    serial_printf("[DimonOS] Relocatable load base: phys=0x%llX (link=0x%llX, delta=0x%llX, mb2_tag21=0x%X)\n",
                  (unsigned long long)actual_base,
                  (unsigned long long)link_base,
                  (unsigned long long)g_kernel_phys_delta,
                  g_mb2_load_base);
    if (g_kernel_phys_delta != 0 && g_mb2_load_base == 0) {
        serial_printf("[PANIC] Kernel relocated (delta=0x%llX) but Multiboot2 Tag 21 is missing!\n",
                      (unsigned long long)g_kernel_phys_delta);
        serial_puts("System halted.\n");
        for (;;) { cli(); hlt(); }
    }
    if (g_mb2_load_base != 0 && (uint64_t)g_mb2_load_base != actual_base) {
        serial_printf("[PANIC] Multiboot2 Tag 21 load_base_addr 0x%X != runtime base 0x%llX!\n",
                      g_mb2_load_base, (unsigned long long)actual_base);
        serial_puts("System halted.\n");
        for (;;) { cli(); hlt(); }
    }

    if (g_lfb_base == 0) {
        serial_puts("[WARN] Multiboot2 FB tag missing! Using QEMU stdvga default 0xFD000000\n");
        g_lfb_base   = 0xFD000000ULL;
        g_lfb_pitch  = DIMON64_LFB_WIDTH * 4;
        g_lfb_width  = DIMON64_LFB_WIDTH;
        g_lfb_height = DIMON64_LFB_HEIGHT;
        g_lfb_bpp    = 32;
    }
    /* Identity-mapped LFB (< 4 GiB) until vmm_init() maps it at LFB_VIRT_BASE. */
    g_lfb_virt = (g_lfb_base < 0x100000000ULL) ? (uintptr_t)g_lfb_base : 0;
}

/* --- PIT Timer (Channel 0 at 1000 Hz) --- */
static uint32_t g_ticks_ms = 0;

uint32_t kernel_get_ticks_ms(void) {
    return atomic_load_acquire(&g_ticks_ms);
}

static void pit_init(void) {
    outb(0x43, 0x36);
    uint16_t divisor = 1193; /* 1193182 / 1000 = 1193 (0x04A9) */
    outb(0x40, (uint8_t)(divisor & 0xFF));
    outb(0x40, (uint8_t)((divisor >> 8) & 0xFF));
}

/* --- PC Speaker (PIT channel 2 + port 0x61) --- */
static SpinLock g_speaker_lock   = SPINLOCK_INIT_RANK(LOCK_RANK_SPEAKER, "speaker");
static uint32_t g_speaker_end_ms = 0;
static int      g_speaker_on     = 0;

static void speaker_stop_unlocked(void) {
    outb(0x61, (uint8_t)(inb(0x61) & 0xFC));
    atomic_store_release(&g_speaker_on, 0);
    g_speaker_end_ms = 0;
}

static void speaker_start_unlocked(uint32_t freq_hz) {
    if (freq_hz < 18) freq_hz = 18;
    if (freq_hz > 20000) freq_hz = 20000;
    uint32_t divisor = 1193182u / freq_hz;
    if (divisor == 0) divisor = 1;
    if (divisor > 65535u) divisor = 65535u;
    outb(0x43, 0xB6); /* channel 2, lo/hi, square wave */
    outb(0x42, (uint8_t)(divisor & 0xFF));
    outb(0x42, (uint8_t)((divisor >> 8) & 0xFF));
    uint8_t gate = inb(0x61);
    if ((gate & 0x03) != 0x03) outb(0x61, (uint8_t)(gate | 0x03));
    atomic_store_release(&g_speaker_on, 1);
}

/* Non-blocking tone: starts playback, timer IRQ mutes it when duration elapses. */
static void on_baremetal_psg_play(void *userdata, uint32_t freq, uint32_t duration_ms,
                                  uint8_t wave, uint8_t vol) {
    (void)userdata;
    (void)wave;
    (void)vol; /* PC speaker has no software volume; amplitude is fixed. */
    uintptr_t flags = spin_lock_irqsave(&g_speaker_lock);
    if (freq == 0 || duration_ms == 0) {
        speaker_stop_unlocked();
        spin_unlock_irqrestore(&g_speaker_lock, flags);
        return;
    }
    speaker_start_unlocked(freq);
    g_speaker_end_ms = kernel_get_ticks_ms() + duration_ms;
    atomic_store_release(&g_speaker_on, 1);
    spin_unlock_irqrestore(&g_speaker_lock, flags);
}

/* --- CMOS Real-Time Clock (ports 0x70/0x71) --- */
static uint8_t cmos_read(uint8_t reg) {
    outb(0x70, reg);
    return inb(0x71);
}

static int cmos_update_in_progress(void) {
    outb(0x70, 0x0A);
    return (inb(0x71) & 0x80) != 0;
}

static uint8_t bcd_to_bin(uint8_t v) {
    return (uint8_t)((v & 0x0F) + (v >> 4) * 10);
}

/* Days from civil (y, m, d) to Unix epoch (Howard Hinnant algorithm). */
static int64_t days_from_civil(int y, int m, int d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - (int)era * 400);
    unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

/* Returns Unix UTC seconds from the CMOS RTC, or -1 if unavailable. */
int64_t baremetal_rtc_unix(void) {
    uint8_t sec = 0, min = 0, hour = 0, day = 0, mon = 0, year = 0, cent = 0, regb = 0;
    uint8_t p_sec = 0, p_min = 0, p_hour = 0, p_day = 0, p_mon = 0, p_year = 0, p_cent = 0;

    /* Read twice until stable with UIP clear, under IRQ lock so 0x70/0x71 never split. */
    int stable = 0;
    for (int attempt = 0; attempt < 8; attempt++) {
        uintptr_t flags = irq_save();
        int uip_ready = 0;
        for (int i = 0; i < 100000; i++) {
            if (!cmos_update_in_progress()) { uip_ready = 1; break; }
        }
        if (uip_ready) {
            sec  = cmos_read(0x00);
            min  = cmos_read(0x02);
            hour = cmos_read(0x04);
            day  = cmos_read(0x07);
            mon  = cmos_read(0x08);
            year = cmos_read(0x09);
            cent = cmos_read(0x32);
            regb = cmos_read(0x0B);
        }
        irq_restore(flags);
        if (!uip_ready) return -1;
        if (attempt > 0 && sec == p_sec && min == p_min && hour == p_hour &&
            day == p_day && mon == p_mon && year == p_year && cent == p_cent) {
            stable = 1;
            break;
        }
        p_sec = sec; p_min = min; p_hour = hour;
        p_day = day; p_mon = mon; p_year = year; p_cent = cent;
    }
    if (!stable) return -1;

    int pm = (hour & 0x80) != 0;
    if (!(regb & 0x04)) { /* BCD mode */
        sec  = bcd_to_bin(sec);
        min  = bcd_to_bin(min);
        hour = bcd_to_bin((uint8_t)(hour & 0x7F));
        day  = bcd_to_bin(day);
        mon  = bcd_to_bin(mon);
        year = bcd_to_bin(year);
        cent = bcd_to_bin(cent);
    } else {
        hour &= 0x7F;
    }
    if (!(regb & 0x02) && pm) { /* 12-hour PM conversion */
        hour = (uint8_t)((hour % 12) + 12);
    }

    /* Validate decoded binary values (after BCD conversion). */
    if (sec > 59 || min > 59 || hour > 23 || day < 1 || day > 31 || mon < 1 || mon > 12)
        return -1;

    int full_year;
    if (cent >= 19 && cent <= 21) {
        full_year = (int)cent * 100 + year;
    } else {
        full_year = (year >= 70) ? (1900 + year) : (2000 + year);
    }
    if (full_year < 1970 || full_year > 2200) return -1;

    int64_t days = days_from_civil(full_year, mon, day);
    return days * 86400 + (int64_t)hour * 3600 + (int64_t)min * 60 + (int64_t)sec;
}

/* --- PIC 8259 Remapping (always masked first; legacy fallback unmasks selectively) --- */
static void pic_remap_masked(void) {
    outb(0x20, 0x11); io_wait();
    outb(0xA0, 0x11); io_wait();

    outb(0x21, 0x20); io_wait(); /* Master offset: 0x20 */
    outb(0xA1, 0x28); io_wait(); /* Slave offset:  0x28 */

    outb(0x21, 0x04); io_wait();
    outb(0xA1, 0x02); io_wait();

    outb(0x21, 0x01); io_wait();
    outb(0xA1, 0x01); io_wait();

    /* Mask all 8259 IRQs completely after remapping. */
    outb(0x21, 0xFF); io_wait();
    outb(0xA1, 0xFF); io_wait();
}

static void pic_unmask_legacy(void) {
    /* Fallback only when no MADT/APIC is available: unmask IRQ0, IRQ1, IRQ2, IRQ12. */
    outb(0x21, 0xF8); io_wait();
    outb(0xA1, 0xEF); io_wait();
}

/* --- MSR & Per-CPU Local State (GS Base / Kernel GS Base) --- */
#define MSR_IA32_EFER           0xC0000080u
#define MSR_IA32_STAR           0xC0000081u
#define MSR_IA32_LSTAR          0xC0000082u
#define MSR_IA32_FMASK          0xC0000084u
#define MSR_IA32_GS_BASE        0xC0000101u
#define MSR_IA32_KERNEL_GS_BASE 0xC0000102u

static inline uint64_t rdmsr(uint32_t msr) {
    uint32_t lo = 0, hi = 0;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static inline void wrmsr(uint32_t msr, uint64_t val) {
    uint32_t lo = (uint32_t)(val & 0xFFFFFFFFULL);
    uint32_t hi = (uint32_t)(val >> 32);
    __asm__ volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi) : "memory");
}

CpuLocal g_cpus[SMP_MAX_CPUS] __attribute__((aligned(64)));
uint32_t g_cpu_count = 1u;

CpuLocal *cpu_by_index(uint32_t idx) {
    uint32_t n = __atomic_load_n(&g_cpu_count, __ATOMIC_ACQUIRE);
    if (idx >= n || idx >= SMP_MAX_CPUS) return NULL;
    return &g_cpus[idx];
}

uint32_t cpu_count_total(void) {
    return __atomic_load_n(&g_cpu_count, __ATOMIC_ACQUIRE);
}

uint32_t cpu_count_online(void) {
    uint32_t n = __atomic_load_n(&g_cpu_count, __ATOMIC_ACQUIRE);
    if (n > SMP_MAX_CPUS) n = SMP_MAX_CPUS;
    uint32_t online = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (__atomic_load_n(&g_cpus[i].state, __ATOMIC_ACQUIRE) == CPU_ONLINE) {
            online++;
        }
    }
    return online;
}

struct ex_table_entry {
    uint64_t fault_rip;
    uint64_t fixup_rip;
};

extern const struct ex_table_entry _ex_table_start[];
extern const struct ex_table_entry _ex_table_end[];
extern const uint64_t _smap_patch_start[];
extern const uint64_t _smap_patch_end[];
extern int copy_user_raw_asm(void *dst, const void *src, size_t len);

static int g_cpu_smep   = 0;
static int g_cpu_smap   = 0;
static int g_cpu_rdseed = 0;
static int g_cpu_rdrand = 0;
static uint64_t g_prng_state = 0;
static uint64_t g_proc_max_pages = DIMON_PROC_MAX_PAGES;

static uint64_t read_tsc_u64(void) {
    uint32_t lo = 0, hi = 0;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static SpinLock g_rng_lock = SPINLOCK_INIT_RANK(LOCK_RANK_RNG, "rng");
static int g_hw_rng_fallback_warned = 0;

static int hw_rdseed_try(uint64_t *out) {
    uint64_t val = 0;
    uint8_t ok = 0;
    __asm__ volatile("rdseed %0; setc %1" : "=r"(val), "=qm"(ok) : : "cc");
    *out = val;
    return ok ? 1 : 0;
}

static int hw_rdrand_try(uint64_t *out) {
    uint64_t val = 0;
    uint8_t ok = 0;
    __asm__ volatile("rdrand %0; setc %1" : "=r"(val), "=qm"(ok) : : "cc");
    *out = val;
    return ok ? 1 : 0;
}

static uint64_t arch_random_weak_prng(void) {
    uintptr_t fl = spin_lock_irqsave(&g_rng_lock);
    uint64_t z = (g_prng_state += 0x9E3779B97F4A7C15ULL) ^ read_tsc_u64();
    spin_unlock_irqrestore(&g_rng_lock, fl);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

/* Reject 0 and 0xFFFFFFFFFFFFFFFF from RDSEED/RDRAND (known AMD erratum) and
 * fall back to the logged weak TSC-mixed PRNG if hardware RNG keeps failing. */
static uint64_t arch_random_u64_with_ops(int (*rdseed_fn)(uint64_t *),
                                         int (*rdrand_fn)(uint64_t *),
                                         int *out_used_fallback) {
    if (out_used_fallback) *out_used_fallback = 0;
    if (rdseed_fn) {
        for (int tries = 0; tries < 16; tries++) {
            uint64_t val = 0;
            if (rdseed_fn(&val) && val != 0ULL && val != ~0ULL) {
                return val;
            }
        }
    }
    if (rdrand_fn) {
        for (int tries = 0; tries < 16; tries++) {
            uint64_t val = 0;
            if (rdrand_fn(&val) && val != 0ULL && val != ~0ULL) {
                return val;
            }
        }
    }
    if (rdseed_fn || rdrand_fn) {
        int do_warn = 0;
        uintptr_t fl = spin_lock_irqsave(&g_rng_lock);
        if (!g_hw_rng_fallback_warned) {
            g_hw_rng_fallback_warned = 1;
            do_warn = 1;
        }
        spin_unlock_irqrestore(&g_rng_lock, fl);
        if (do_warn) {
            serial_puts("[WARN] Hardware RNG (RDSEED/RDRAND) failed or returned 0/0xFFFFFFFFFFFFFFFF; falling back to weak TSC-mixed PRNG\n");
        }
    }
    if (out_used_fallback) *out_used_fallback = 1;
    return arch_random_weak_prng();
}

uint64_t arch_random_u64(void) {
    return arch_random_u64_with_ops(g_cpu_rdseed ? hw_rdseed_try : NULL,
                                    g_cpu_rdrand ? hw_rdrand_try : NULL,
                                    NULL);
}

static void cpu_security_init(void) {
    uint32_t max_leaf = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "=a"(max_leaf), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0u));

    int has_smep   = 0;
    int has_smap   = 0;
    int has_rdseed = 0;
    int has_rdrand = 0;
    if (max_leaf >= 1u) {
        uint32_t eax1 = 1u, ebx1 = 0, ecx1 = 0, edx1 = 0;
        __asm__ volatile("cpuid" : "+a"(eax1), "=b"(ebx1), "=c"(ecx1), "=d"(edx1));
        has_rdrand = (ecx1 & (1u << 30)) != 0;
    }
    if (max_leaf >= 7u) {
        uint32_t eax7 = 7u, ebx7 = 0, ecx7 = 0, edx7 = 0;
        __asm__ volatile("cpuid"
                         : "+a"(eax7), "=b"(ebx7), "+c"(ecx7), "=d"(edx7)
                         : );
        has_smep   = (ebx7 & (1u << 7)) != 0;
        has_rdseed = (ebx7 & (1u << 18)) != 0;
        has_smap   = (ebx7 & (1u << 20)) != 0;
    }

    g_cpu_rdseed = has_rdseed;
    g_cpu_rdrand = has_rdrand;
    g_prng_state = read_tsc_u64() ^ 0xD1A05EEDCAFEBABEULL;
    if (g_cpu_rdseed) {
        serial_puts("[DimonOS] ASLR entropy source: RDSEED (hardware, 28-bit PIE/stack/mmap)\n");
    } else if (g_cpu_rdrand) {
        serial_puts("[DimonOS] ASLR entropy source: RDRAND (hardware, 28-bit PIE/stack/mmap)\n");
    } else {
        serial_puts("[WARN] CPU lacks RDSEED/RDRAND; ASLR using weak TSC-mixed PRNG fallback (28-bit PIE/stack/mmap)\n");
    }

    uint64_t cr4 = 0;
    __asm__ volatile("movq %%cr4, %0" : "=r"(cr4));

    if (has_smep) {
        cr4 |= (1ULL << 20); /* CR4.SMEP */
        g_cpu_smep = 1;
    } else {
        serial_puts("[WARN] CPU lacks SMEP (CPUID 7.0 EBX bit 7); supervisor user-exec protection disabled.\n");
    }

    if (has_smap) {
        cr4 |= (1ULL << 21); /* CR4.SMAP */
        g_cpu_smap = 1;
    } else {
        /* Single boot-time patch loop: replace every stac/clac site with 3-byte NOPs
         * before vmm_init() locks kernel .text to R-X. */
        size_t patched = 0;
        for (const uint64_t *p = _smap_patch_start; p < _smap_patch_end; p++) {
            uint8_t *site = (uint8_t *)(uintptr_t)(*p);
            if (site[0] == 0x0F && site[1] == 0x01 && (site[2] == 0xCA || site[2] == 0xCB)) {
                site[0] = 0x90;
                site[1] = 0x90;
                site[2] = 0x90;
                patched++;
            } else {
                serial_printf("[PANIC] Invalid SMAP patch site at %p (%02X %02X %02X)!\n",
                              site, site[0], site[1], site[2]);
                serial_puts("System halted.\n");
                for (;;) { cli(); hlt(); }
            }
        }
        uint32_t sa = 0, sb = 0, sc = 0, sd = 0;
        __asm__ volatile("cpuid" : "+a"(sa), "=b"(sb), "=c"(sc), "=d"(sd) : : "memory");
        serial_printf("[WARN] CPU lacks SMAP (CPUID 7.0 EBX bit 20); patched %llu stac/clac site(s) to NOPs.\n",
                      (unsigned long long)patched);
    }

    __asm__ volatile("movq %0, %%cr4" : : "r"(cr4) : "memory");
    serial_printf("[DimonOS] CPU protections: SMEP=%s SMAP=%s\n",
                  g_cpu_smep ? "ON" : "OFF",
                  g_cpu_smap ? "ON" : "OFF");
}

static int user_range_valid(uintptr_t uaddr, size_t len) {
    if (len == 0) return 1;
    uint64_t a = (uint64_t)uaddr;
    if (a < USER_VA_MIN || a >= USER_VA_MAX) return 0;
    if ((uint64_t)len > USER_VA_MAX - a) return 0;
    return 1;
}

int copy_from_user(void *dst, const void *user_src, size_t len) {
    if (len == 0) return 0;
    if (!dst || !user_range_valid((uintptr_t)user_src, len)) {
        if (dst) memset(dst, 0, len);
        return -DIMON_EFAULT;
    }
    int rc = copy_user_raw_asm(dst, user_src, len);
    if (rc != 0) {
        memset(dst, 0, len);
        return -DIMON_EFAULT;
    }
    return 0;
}

int copy_to_user(void *user_dst, const void *src, size_t len) {
    if (len == 0) return 0;
    if (!src || !user_range_valid((uintptr_t)user_dst, len)) {
        return -DIMON_EFAULT;
    }
    int rc = copy_user_raw_asm(user_dst, src, len);
    return (rc == 0) ? 0 : -DIMON_EFAULT;
}

/* --- Per-CPU 64-bit GDT/TSS + BSP IST Stacks (IST1=#DF, IST2=NMI, IST3=#DB, IST4=#MC) --- */
struct guarded_ist_stack {
    uint8_t guard[4096];
    uint8_t stack[IST_STACK_SIZE];
} __attribute__((aligned(4096)));

static struct guarded_ist_stack g_ist1_df  __attribute__((aligned(4096)));
static struct guarded_ist_stack g_ist2_nmi __attribute__((aligned(4096)));
static struct guarded_ist_stack g_ist3_db  __attribute__((aligned(4096)));
static struct guarded_ist_stack g_ist4_mc  __attribute__((aligned(4096)));

struct gdt_ptr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

extern uint8_t kernel_stack_guard[];
extern uint8_t kernel_stack_top[];

void cpu_init_gdt_tss(CpuLocal *cpu, uint64_t kstack_top, uint64_t kstack_guard,
                      const uint64_t ist_ends[4], const uint64_t ist_guards[4]) {
    cpu->self         = cpu;
    cpu->kernel_rsp   = kstack_top;
    cpu->user_rsp     = 0;
    cpu->kstack_top   = kstack_top;
    cpu->kstack_guard = kstack_guard;
    cpu->tss          = &cpu->tss_storage;

    memset(&cpu->tss_storage, 0, sizeof(cpu->tss_storage));
    cpu->tss_storage.rsp0       = kstack_top;
    cpu->tss_storage.iomap_base = (uint16_t)sizeof(struct tss64);
    for (int k = 0; k < 4; k++) {
        /* Reserve top 16 bytes of each IST stack for expected kernel CpuLocal *
         * (read at 176(%rsp) by isr_paranoid_common_stub). */
        uint64_t ist_top = (ist_ends[k] & ~0xFULL) - 16ULL;
        uint64_t *meta = (uint64_t *)(uintptr_t)ist_top;
        meta[0] = (uint64_t)(uintptr_t)cpu;
        meta[1] = 0ULL;
        cpu->ist_tops[k]        = ist_top;
        cpu->ist_guards[k]      = ist_guards[k];
        cpu->tss_storage.ist[k] = ist_top;
    }

    cpu->gdt[0] = 0ULL;
    cpu->gdt[1] = 0x00AF9A000000FFFFULL; /* 0x08: 64-bit Kernel Code (DPL=0, L=1) */
    cpu->gdt[2] = 0x00CF92000000FFFFULL; /* 0x10: 64-bit Kernel Data (DPL=0) */
    cpu->gdt[3] = 0x00CFF2000000FFFFULL; /* 0x18: User Data (0x1B, STAR+8) */
    cpu->gdt[4] = 0x00AFFA000000FFFFULL; /* 0x20: 64-bit User Code (0x23, STAR+16) */

    uint64_t base  = (uint64_t)(uintptr_t)&cpu->tss_storage;
    uint64_t limit = (uint64_t)(sizeof(struct tss64) - 1u);
    cpu->gdt[5] = (limit & 0xFFFFULL)
                | ((base & 0xFFFFFFULL) << 16)
                | (0x89ULL << 40)        /* P=1, DPL=0, S=0, Type=0x9 (64-bit TSS avail) */
                | (((limit >> 16) & 0xFULL) << 48)
                | (((base >> 24) & 0xFFULL) << 56);
    cpu->gdt[6] = (base >> 32) & 0xFFFFFFFFULL;
}

void cpu_load_gdt_tss_gs(CpuLocal *cpu) {
    struct gdt_ptr gdtr;
    gdtr.limit = (uint16_t)(sizeof(cpu->gdt) - 1u);
    gdtr.base  = (uint64_t)(uintptr_t)cpu->gdt;
    __asm__ volatile(
        "lgdt %0\n\t"
        "pushq $0x08\n\t"
        "leaq 1f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n\t"
        "1:\n\t"
        "movw $0x10, %%ax\n\t"
        "movw %%ax, %%ds\n\t"
        "movw %%ax, %%es\n\t"
        "movw %%ax, %%fs\n\t"
        "movw %%ax, %%gs\n\t"
        "movw %%ax, %%ss\n\t"
        :
        : "m"(gdtr)
        : "rax", "memory"
    );
    uint16_t tr_sel = 0x28u;
    __asm__ volatile("ltr %0" : : "r"(tr_sel) : "memory");
    /* Must write IA32_GS_BASE AFTER reloading %gs, since loading %gs zeroes GS_BASE. */
    wrmsr(MSR_IA32_GS_BASE, (uint64_t)(uintptr_t)cpu);
    wrmsr(MSR_IA32_KERNEL_GS_BASE, 0ULL);
}

static void tss_init(void) {
    CpuLocal *bsp = &g_cpus[0];
    memset(bsp, 0, sizeof(*bsp));
    bsp->cpu_index = 0u;
    bsp->is_bsp    = 1u;
    bsp->state     = CPU_ONLINE;
    g_cpu_count    = 1u;

    uint64_t ist_ends[4] = {
        (uint64_t)(uintptr_t)(g_ist1_df.stack  + sizeof(g_ist1_df.stack)),
        (uint64_t)(uintptr_t)(g_ist2_nmi.stack + sizeof(g_ist2_nmi.stack)),
        (uint64_t)(uintptr_t)(g_ist3_db.stack  + sizeof(g_ist3_db.stack)),
        (uint64_t)(uintptr_t)(g_ist4_mc.stack  + sizeof(g_ist4_mc.stack))
    };
    uint64_t ist_guards[4] = {
        (uint64_t)(uintptr_t)g_ist1_df.guard,
        (uint64_t)(uintptr_t)g_ist2_nmi.guard,
        (uint64_t)(uintptr_t)g_ist3_db.guard,
        (uint64_t)(uintptr_t)g_ist4_mc.guard
    };
    cpu_init_gdt_tss(bsp,
                     (uint64_t)(uintptr_t)kernel_stack_top,
                     (uint64_t)(uintptr_t)kernel_stack_guard,
                     ist_ends, ist_guards);
    cpu_load_gdt_tss_gs(bsp);

    serial_printf("[DimonOS] 64-bit GDT & TSS loaded (TR=0x28, UDATA=0x1B, UCODE=0x23, IST1=#DF@%p, IST2=NMI@%p, IST3=#DB@%p, IST4=#MC@%p)\n",
                  (void *)(uintptr_t)bsp->tss->ist[0], (void *)(uintptr_t)bsp->tss->ist[1],
                  (void *)(uintptr_t)bsp->tss->ist[2], (void *)(uintptr_t)bsp->tss->ist[3]);
}

/* --- IDT (64-bit Interrupt Descriptor Table) --- */
struct idt_entry {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  ist;
    uint8_t  type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t zero;
} __attribute__((packed));

_Static_assert(sizeof(struct idt_entry) == 16, "64-bit IDT gate must be 16 bytes");

struct idt_ptr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

static struct idt_entry g_idt[256] __attribute__((aligned(16)));

extern void irq0_stub(void);
extern void irq1_stub(void);
extern void irq12_stub(void);
extern void irq14_stub(void);
extern void irq15_stub(void);
extern void lapic_timer_stub(void);
extern void lapic_spurious_stub(void);
extern void ipi_ping_stub(void);
extern void ipi_tlb_stub(void);
extern void ipi_resched_stub(void);
extern void default_pic_master_stub(void);
extern void default_pic_slave_stub(void);
extern void default_isr_stub(void);
extern uintptr_t isr_stub_table[32];

struct isr_frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector;
    uint64_t err_code;
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
};

static const char *const g_exc_names[32] = {
    "Divide Error (#DE)",
    "Debug (#DB)",
    "Non-Maskable Interrupt (NMI)",
    "Breakpoint (#BP)",
    "Overflow (#OF)",
    "Bound Range Exceeded (#BR)",
    "Invalid Opcode (#UD)",
    "Device Not Available (#NM)",
    "Double Fault (#DF)",
    "Coprocessor Segment Overrun",
    "Invalid TSS (#TS)",
    "Segment Not Present (#NP)",
    "Stack-Segment Fault (#SS)",
    "General Protection Fault (#GP)",
    "Page Fault (#PF)",
    "Reserved (15)",
    "x87 Floating-Point Error (#MF)",
    "Alignment Check (#AC)",
    "Machine Check (#MC)",
    "SIMD Floating-Point (#XM)",
    "Virtualization Exception (#VE)",
    "Control Protection (#CP)",
    "Reserved (22)", "Reserved (23)", "Reserved (24)", "Reserved (25)",
    "Reserved (26)", "Reserved (27)",
    "Hypervisor Injection (#HV)",
    "VMM Communication (#VC)",
    "Security Exception (#SX)",
    "Reserved (31)"
};

static void panic_fb_putpixel(int x, int y, uint32_t color) {
    if (!g_lfb_virt || x < 0 || y < 0) return;
    int w = g_lfb_width ? (int)g_lfb_width : DIMON64_LFB_WIDTH;
    int h = g_lfb_height ? (int)g_lfb_height : DIMON64_LFB_HEIGHT;
    if (x >= w || y >= h) return;
    uint32_t pitch = g_lfb_pitch ? g_lfb_pitch : (uint32_t)(w * 4);
    size_t px_bytes = (g_lfb_bpp == 24) ? 3u : 4u;
    size_t off = (size_t)y * pitch + (size_t)x * px_bytes;
    if (g_lfb_mapped_size && (uint64_t)off + px_bytes > g_lfb_mapped_size) return;
    uint8_t *dst = (uint8_t *)g_lfb_virt;
    if (g_lfb_bpp == 24) {
        uint8_t *p = dst + off;
        p[0] = (uint8_t)(color & 0xFF);
        p[1] = (uint8_t)((color >> 8) & 0xFF);
        p[2] = (uint8_t)((color >> 16) & 0xFF);
    } else {
        *(uint32_t *)(dst + off) = color;
    }
}

static void panic_fb_clear(uint32_t bg) {
    if (!g_lfb_virt) return;
    int w = g_lfb_width ? (int)g_lfb_width : DIMON64_LFB_WIDTH;
    int h = g_lfb_height ? (int)g_lfb_height : DIMON64_LFB_HEIGHT;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) panic_fb_putpixel(x, y, bg);
    }
}

static void panic_fb_puts(int x, int y, const char *s, uint32_t fg, uint32_t bg) {
    if (!g_lfb_virt || !s) return;
    int cx = x;
    while (*s) {
        uint8_t ch = (uint8_t)*s++;
        const uint8_t *glyph = font8x16[ch];
        for (int r = 0; r < 16; r++) {
            uint8_t bits = glyph[r];
            for (int c = 0; c < 8; c++) {
                panic_fb_putpixel(cx + c, y + r, (bits & (0x80u >> c)) ? fg : bg);
            }
        }
        cx += 8;
    }
}

static void fb_force_unlock_for_panic(void) {
    __atomic_store_n(&g_fb_panic_mode, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fb_flushing, 0, __ATOMIC_RELEASE);
}

static void idt_set_gate(int num, uintptr_t base, uint16_t sel, uint8_t ist, uint8_t flags) {
    g_idt[num].offset_low  = (uint16_t)(base & 0xFFFFu);
    g_idt[num].selector    = sel;
    g_idt[num].ist         = (uint8_t)(ist & 0x07u);
    g_idt[num].type_attr   = flags;
    g_idt[num].offset_mid  = (uint16_t)((base >> 16) & 0xFFFFu);
    g_idt[num].offset_high = (uint32_t)((base >> 32) & 0xFFFFFFFFu);
    g_idt[num].zero        = 0;
}

void idt_load_shared(void) {
    struct idt_ptr ptr;
    ptr.limit = (uint16_t)(sizeof(g_idt) - 1u);
    ptr.base  = (uint64_t)(uintptr_t)&g_idt;
    __asm__ volatile("lidt %0" : : "m"(ptr) : "memory");
}

static void idt_init(void) {
    tss_init();
    lock_mark_percpu_ready();

    for (int i = 0; i < 32; i++) {
        uint8_t ist = 0;
        uint8_t flags = 0x8E;
        if (i == 8) ist = 1;       /* #DF -> IST1 */
        else if (i == 2) ist = 2;  /* NMI -> IST2 */
        else if (i == 1) ist = 3;  /* #DB -> IST3 */
        else if (i == 18) ist = 4; /* #MC -> IST4 */
        /* Allow Ring 3 int3 (#BP) and overflow trap (int $4 / #OF) to deliver
         * their native vectors rather than #GP; all other gates stay DPL=0. */
        if (i == 3 || i == 4) flags = 0xEE;
        idt_set_gate(i, isr_stub_table[i], 0x08, ist, flags);
    }
    for (int i = 32; i < 40; i++) {
        idt_set_gate(i, (uintptr_t)default_pic_master_stub, 0x08, 0, 0x8E);
    }
    for (int i = 40; i < 48; i++) {
        idt_set_gate(i, (uintptr_t)default_pic_slave_stub, 0x08, 0, 0x8E);
    }
    for (int i = 48; i < 256; i++) {
        idt_set_gate(i, (uintptr_t)default_isr_stub, 0x08, 0, 0x8E);
    }

    idt_set_gate(APIC_VEC_IRQ0_PIT,    (uintptr_t)irq0_stub,           0x08, 0, 0x8E); /* IRQ0: PIT (fallback) */
    idt_set_gate(APIC_VEC_IRQ1_KBD,    (uintptr_t)irq1_stub,           0x08, 0, 0x8E); /* IRQ1: Keyboard */
    idt_set_gate(APIC_VEC_IRQ12_MOUSE, (uintptr_t)irq12_stub,          0x08, 0, 0x8E); /* IRQ12: PS/2 Mouse */
    idt_set_gate(APIC_VEC_IRQ14_ATA0,  (uintptr_t)irq14_stub,          0x08, 0, 0x8E); /* IRQ14: Primary ATA */
    idt_set_gate(APIC_VEC_IRQ15_ATA1,  (uintptr_t)irq15_stub,          0x08, 0, 0x8E); /* IRQ15: Secondary ATA */
    idt_set_gate(APIC_VEC_LAPIC_TIMER, (uintptr_t)lapic_timer_stub,    0x08, 0, 0x8E); /* LAPIC Periodic Timer */
    idt_set_gate(APIC_VEC_IPI_PING,    (uintptr_t)ipi_ping_stub,       0x08, 0, 0x8E); /* SMP IPI Ping */
    idt_set_gate(APIC_VEC_IPI_TLB,     (uintptr_t)ipi_tlb_stub,        0x08, 0, 0x8E); /* SMP IPI TLB (reserved) */
    idt_set_gate(APIC_VEC_IPI_RESCHED, (uintptr_t)ipi_resched_stub,    0x08, 0, 0x8E); /* SMP IPI Resched (reserved) */
    idt_set_gate(APIC_VEC_SPURIOUS,    (uintptr_t)lapic_spurious_stub, 0x08, 0, 0x8E); /* LAPIC Spurious (no EOI) */

    idt_load_shared();
    serial_puts("[DimonOS] 64-bit IDT loaded (256 gates, IST1=#DF, IST2=NMI, IST3=#DB, IST4=#MC).\n");
}

static uint64_t g_lapic_timer_ticks  = 0;
static uint64_t g_pit_irq0_ticks     = 0;
static uint64_t g_kbd_irq_count      = 0;
static uint64_t g_mouse_irq_count    = 0;
static uint64_t g_ata_irq_count      = 0;
static uint64_t g_spurious_irq_count = 0;

static inline void irq_eoi(uint8_t isa_irq) {
    if (apic_is_active()) {
        lapic_eoi();
    } else {
        if (isa_irq >= 8u) outb(0xA0, 0x20);
        outb(0x20, 0x20);
    }
}

void default_pic_master_c_handler(void) {
    if (!apic_is_active()) {
        outb(0x20, 0x20);
    }
}

void default_pic_slave_c_handler(void) {
    if (!apic_is_active()) {
        outb(0xA0, 0x20);
        outb(0x20, 0x20);
    }
}

void default_isr_c_handler(void) {
    /* Non-PIC vector: do not issue spurious PIC EOI. */
}

void lapic_spurious_c_handler(void) {
    /* Intel SDM Vol 3A §10.9: never send EOI on a spurious APIC interrupt. */
    atomic_fetch_add_relaxed(&g_spurious_irq_count, 1ULL);
}

void thread_tick(void);   /* defined below */
static const char *thread_current_name(void);
static int thread_current_pid(void);
static uint64_t thread_current_kstack_top(void);
static void user_kill_current_locked(int64_t exit_code) __attribute__((noreturn));
static int thread_current_is_user(void);
extern void user_kill_on_kstack(uint64_t kstack_top, uint64_t vector,
                                uint64_t err_code, uint64_t rip, uint64_t cr2) __attribute__((noreturn));

static uint64_t g_nmi_count = 0;
static uint64_t g_nmi_logged = 0;
static uint64_t g_nmi_last_rip = 0;
static uint64_t g_nmi_last_cs = 0;
static uint32_t g_nmi_nest_logged_pending = 0u;

/* S0.6: SMP-safe panic coordination (first CPU wins atomic flag; all others stop via NMI). */
static int      g_panic_claimed        = 0;
static int      g_panic_stop_requested = 0;
static uint32_t g_panic_owner_cpu      = 0xFFFFFFFFu;

int kernel_panic_is_active(void) {
    return atomic_load_acquire(&g_panic_claimed) != 0;
}

static CpuLocal *panic_safe_this_cpu(void) {
    uint64_t gs = rdmsr(MSR_IA32_GS_BASE);
    if (gs < 0xFFFF800000000000ULL) return NULL;
    CpuLocal *cpu = (CpuLocal *)(uintptr_t)gs;
    return (cpu->self == cpu) ? cpu : NULL;
}

static void panic_claim_and_stop_others(uint32_t *out_cpu_idx, uint32_t *out_apic_id,
                                        uint32_t *out_stopped, uint32_t *out_expected) {
    cli();
    CpuLocal *self = panic_safe_this_cpu();
    uint32_t self_idx = self ? self->cpu_index : 0u;
    uint32_t self_apic = self ? self->apic_id : 0u;

    int expected_flag = 0;
    if (!__atomic_compare_exchange_n(&g_panic_claimed, &expected_flag, 1, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        /* Another CPU already owns the panic report: acknowledge stop and halt forever. */
        if (self) {
            __atomic_store_n(&self->stop_ack, 1u, __ATOMIC_RELEASE);
        }
        for (;;) {
            cli();
            hlt();
        }
    }

    __atomic_store_n(&g_panic_owner_cpu, self_idx, __ATOMIC_RELEASE);
    __atomic_store_n(&g_panic_stop_requested, 1, __ATOMIC_RELEASE);

    uint64_t targets = smp_online_mask();
    if (self_idx < SMP_MAX_CPUS) {
        targets &= ~(1ULL << self_idx);
    }

    uint32_t expected_other = 0u;
    for (uint32_t i = 0; i < SMP_MAX_CPUS; i++) {
        if ((targets & (1ULL << i)) != 0ULL) expected_other++;
    }

    uint32_t stopped = 0u;
    if (targets != 0ULL && apic_is_active()) {
        (void)smp_send_nmi_mask(targets);
        for (uint32_t waited = 0u; waited < 2000u; waited++) {
            stopped = 0u;
            for (uint32_t i = 0; i < SMP_MAX_CPUS; i++) {
                if ((targets & (1ULL << i)) == 0ULL) continue;
                if (__atomic_load_n(&g_cpus[i].stop_ack, __ATOMIC_ACQUIRE) != 0u) {
                    stopped++;
                }
            }
            if (stopped >= expected_other) break;
            apic_delay_us(100u);
        }
    }

    serial_force_unlock_for_panic();
    fb_force_unlock_for_panic();
    speaker_stop_unlocked();

    if (out_cpu_idx)  *out_cpu_idx  = self_idx;
    if (out_apic_id)  *out_apic_id  = self_apic;
    if (out_stopped)  *out_stopped  = stopped;
    if (out_expected) *out_expected = expected_other;
}

void kernel_panic(const char *fmt, ...) {
    uint32_t cpu_idx = 0u, apic_id = 0u, stopped = 0u, expected = 0u;
    panic_claim_and_stop_others(&cpu_idx, &apic_id, &stopped, &expected);

    static char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt ? fmt : "(no reason)", ap);
    va_end(ap);

    int tpid = thread_current_pid();
    const char *tname = thread_current_name();

    serial_puts("\n=======================================================\n");
    serial_puts("  *** KERNEL PANIC ***\n");
    serial_puts("=======================================================\n");
    serial_printf("CPU    : index=%u apic_id=%u (stopped %u/%u other online CPUs)\n",
                  (unsigned)cpu_idx, (unsigned)apic_id,
                  (unsigned)stopped, (unsigned)expected);
    serial_printf("Reason : %s\n", msg);
    serial_printf("Thread : pid=%d name=%s\n", tpid, tname);
    lock_dump_held_for_panic();
    serial_puts("System halted.\n");

    const uint32_t bg = 0xFF7F1D1Du;
    const uint32_t fg = 0xFFFFFFFFu;
    const uint32_t hi = 0xFFFDE047u;
    panic_fb_clear(bg);
    static char line[128];
    int y = 24;
    panic_fb_puts(24, y, "*** KERNEL PANIC (x86_64) ***", hi, bg); y += 28;
    snprintf(line, sizeof(line), "CPU   : index=%u apic_id=%u (stopped %u/%u others)",
             (unsigned)cpu_idx, (unsigned)apic_id, (unsigned)stopped, (unsigned)expected);
    panic_fb_puts(24, y, line, fg, bg); y += 20;
    snprintf(line, sizeof(line), "Reason: %.110s", msg);
    panic_fb_puts(24, y, line, fg, bg); y += 20;
    snprintf(line, sizeof(line), "Thread: pid=%d name=%s", tpid, tname);
    panic_fb_puts(24, y, line, fg, bg); y += 28;
    panic_fb_puts(24, y, "System halted.", hi, bg);

    for (;;) {
        cli();
        hlt();
    }
}

/* Deferred NMI logger — always called outside NMI context (never touches UART in NMI). */
static void nmi_flush_log(void) {
    if (__atomic_exchange_n(&g_nmi_nest_logged_pending, 0u, __ATOMIC_ACQ_REL) != 0u) {
        uint32_t n = cpu_count_total();
        for (uint32_t i = 0; i < n; i++) {
            uint64_t v = __atomic_load_n(&g_cpus[i].nmi_nest_violations, __ATOMIC_ACQUIRE);
            if (v != 0ULL) {
                serial_printf("[ERROR] NMI: nested NMI violation detected on cpu=%u (count=%llu)\n",
                              (unsigned)i, (unsigned long long)v);
            }
        }
    }
    uint64_t count = __atomic_load_n(&g_nmi_count, __ATOMIC_ACQUIRE);
    if (count == g_nmi_logged) return;
    uintptr_t flags = irq_save();
    count = __atomic_load_n(&g_nmi_count, __ATOMIC_ACQUIRE);
    if (count != g_nmi_logged) {
        uint64_t rip = __atomic_load_n(&g_nmi_last_rip, __ATOMIC_RELAXED);
        uint64_t cs  = __atomic_load_n(&g_nmi_last_cs,  __ATOMIC_RELAXED);
        g_nmi_logged = count;
        irq_restore(flags);
        serial_printf("[NMI] Received NMI #%llu (CPL=%u RIP=0x%llX CS=0x%llX); deferred log (resumed).\n",
                      (unsigned long long)count, (unsigned)(cs & 3ULL),
                      (unsigned long long)rip, (unsigned long long)cs);
        return;
    }
    irq_restore(flags);
}

static int is_fixup_vector(uint64_t vec) {
    return (vec == 14ULL /* #PF */ || vec == 13ULL /* #GP */ || vec == 12ULL /* #SS */);
}

static uint64_t ex_table_lookup(uint64_t fault_rip) {
    for (const struct ex_table_entry *e = _ex_table_start; e < _ex_table_end; e++) {
        if (e->fault_rip == fault_rip) return e->fixup_rip;
    }
    return 0;
}

/* Paranoid IST vectors (#DB=1, NMI=2, #DF=8, #MC=18) enter via
 * isr_paranoid_common_stub, which validates IA32_GS_BASE against the per-CPU
 * pointer stored at the top of the IST stack before calling here. */
void exception_c_handler(struct isr_frame *f) {
    /* NMI (vector 2) runs on IST2 and MUST NEVER fault, touch UART/locks, invoke
     * ex_table fixups, or execute iretq early (doing so unblocks NMIs and allows a
     * second NMI to overwrite the active IST2 frame). */
    if (f->vector == 2ULL) {
        CpuLocal *cpu = this_cpu();

        /* S0.6: Directed stop-CPU NMI IPI from kernel_panic() / fatal exception.
         * Check BEFORE nmi_depth so a stopped CPU survives any further NMIs cleanly. */
        if (__atomic_load_n(&g_panic_stop_requested, __ATOMIC_ACQUIRE) != 0) {
            uint32_t owner = __atomic_load_n(&g_panic_owner_cpu, __ATOMIC_ACQUIRE);
            if (!cpu || cpu->self != cpu || cpu->cpu_index != owner) {
                if (cpu && cpu->self == cpu) {
                    __atomic_store_n(&cpu->stop_ack, 1u, __ATOMIC_RELEASE);
                }
                for (;;) {
                    cli();
                    hlt();
                }
            }
            /* External NMI arrived on the panic-owning CPU while printing: ignore. */
            return;
        }

        if (cpu && cpu->self == cpu) {
            /* S0.5: Detect any illegal nested NMI on IST2. */
            int32_t prev_depth = __atomic_fetch_add(&cpu->nmi_depth, 1, __ATOMIC_ACQ_REL);
            if (prev_depth != 0) {
                __atomic_fetch_add(&cpu->nmi_nest_violations, 1ULL, __ATOMIC_ACQ_REL);
                __atomic_fetch_sub(&cpu->nmi_depth, 1, __ATOMIC_ACQ_REL);
#ifdef DIMON_SELFTEST
                kernel_panic("nested NMI on IST2 detected (cpu=%u prev_depth=%d rip=0x%llX)",
                             (unsigned)cpu->cpu_index, (int)prev_depth,
                             (unsigned long long)f->rip);
#else
                __atomic_store_n(&g_nmi_nest_logged_pending, 1u, __ATOMIC_RELEASE);
                return;
#endif
            }
            __atomic_store_n(&cpu->nmi_gs_ok, 1u, __ATOMIC_RELEASE);
            cpu->nmi_last_rip = f->rip;
            cpu->nmi_last_cs  = f->cs;
            __atomic_add_fetch(&cpu->nmi_count, 1ULL, __ATOMIC_RELEASE);
            if (cpu->is_bsp) {
                __atomic_store_n(&g_nmi_last_rip, f->rip, __ATOMIC_RELAXED);
                __atomic_store_n(&g_nmi_last_cs,  f->cs,  __ATOMIC_RELAXED);
            }
            __atomic_fetch_sub(&cpu->nmi_depth, 1, __ATOMIC_ACQ_REL);
        }
        __atomic_add_fetch(&g_nmi_count, 1ULL, __ATOMIC_RELEASE);
        return;
    }

    /* #DF (8) and #MC (18) are strictly fatal kernel events: never fixup or user-kill. */
    if (f->vector != 8ULL && f->vector != 18ULL) {
        /* Recoverable Ring 0 fault only for #PF, #GP, and #SS. */
        if ((f->cs & 3ULL) == 0ULL && is_fixup_vector(f->vector)) {
            uint64_t fixup = ex_table_lookup(f->rip);
            if (fixup != 0) {
                f->rip = fixup;
                f->rflags &= ~(1ULL << 18); /* Always clear EFLAGS.AC on fixup return */
                return;
            }
        }

        /* Ring 3 fault containment: kill the user process on EVERY vector except NMI,
         * #DF, and #MC (including #DB, #BP, #OF, #NM, #MF, and reserved vectors).
         * Always switch off any IST stack (e.g. IST3 on #DB) onto the thread's own
         * private kernel stack before logging and terminating the process. */
        if ((f->cs & 3ULL) == 3ULL && thread_current_is_user()) {
            cli();
            uint64_t cr2 = 0;
            __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
            uint64_t kstack = thread_current_kstack_top();
            if (kstack != 0) {
                user_kill_on_kstack(kstack, f->vector, f->err_code, f->rip, cr2);
            }
        }
    }

    uint32_t panic_cpu_idx = 0u, panic_apic_id = 0u, stopped_others = 0u, expected_others = 0u;
    panic_claim_and_stop_others(&panic_cpu_idx, &panic_apic_id, &stopped_others, &expected_others);

    uint64_t cr2 = 0, cr3 = 0;
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));

    int tpid = thread_current_pid();
    const char *tname = thread_current_name();

    const char *name = (f->vector < 32) ? g_exc_names[f->vector] : "Unknown Exception";
    serial_puts("\n=======================================================\n");
    serial_puts("  *** KERNEL PANIC: CPU EXCEPTION ***\n");
    serial_puts("=======================================================\n");
    serial_printf("CPU    : index=%u apic_id=%u (stopped %u/%u other online CPUs)\n",
                  (unsigned)panic_cpu_idx, (unsigned)panic_apic_id,
                  (unsigned)stopped_others, (unsigned)expected_others);
    serial_printf("Vector : %llu (%s)\n", (unsigned long long)f->vector, name);
    serial_printf("ErrCode: 0x%llX\n", (unsigned long long)f->err_code);
    serial_printf("RIP    : 0x%llX  CS: 0x%llX  RFLAGS: 0x%llX\n",
                  (unsigned long long)f->rip, (unsigned long long)f->cs, (unsigned long long)f->rflags);
    serial_printf("RSP    : 0x%llX  SS: 0x%llX\n",
                  (unsigned long long)f->rsp, (unsigned long long)f->ss);
    serial_printf("RAX    : 0x%llX  RBX: 0x%llX  RCX: 0x%llX  RDX: 0x%llX\n",
                  (unsigned long long)f->rax, (unsigned long long)f->rbx,
                  (unsigned long long)f->rcx, (unsigned long long)f->rdx);
    serial_printf("RSI    : 0x%llX  RDI: 0x%llX  RBP: 0x%llX\n",
                  (unsigned long long)f->rsi, (unsigned long long)f->rdi, (unsigned long long)f->rbp);
    serial_printf("R8     : 0x%llX  R9 : 0x%llX  R10: 0x%llX  R11: 0x%llX\n",
                  (unsigned long long)f->r8, (unsigned long long)f->r9,
                  (unsigned long long)f->r10, (unsigned long long)f->r11);
    serial_printf("R12    : 0x%llX  R13: 0x%llX  R14: 0x%llX  R15: 0x%llX\n",
                  (unsigned long long)f->r12, (unsigned long long)f->r13,
                  (unsigned long long)f->r14, (unsigned long long)f->r15);
    serial_printf("CR2    : 0x%llX  CR3: 0x%llX\n", (unsigned long long)cr2, (unsigned long long)cr3);
    serial_printf("Thread : pid=%d name=%s\n", tpid, tname);
    lock_dump_held_for_panic();
    serial_puts("System halted.\n");

    const uint32_t bg = 0xFF7F1D1Du;
    const uint32_t fg = 0xFFFFFFFFu;
    const uint32_t hi = 0xFFFDE047u;
    panic_fb_clear(bg);
    static char line[128];
    int y = 24;
    panic_fb_puts(24, y, "*** KERNEL PANIC: CPU EXCEPTION (x86_64) ***", hi, bg); y += 28;
    snprintf(line, sizeof(line), "Vector : %llu (%s)", (unsigned long long)f->vector, name);
    panic_fb_puts(24, y, line, fg, bg); y += 20;
    snprintf(line, sizeof(line), "ErrCode: 0x%llX", (unsigned long long)f->err_code);
    panic_fb_puts(24, y, line, fg, bg); y += 20;
    snprintf(line, sizeof(line), "RIP: 0x%llX  CS: 0x%llX  RFLAGS: 0x%llX",
             (unsigned long long)f->rip, (unsigned long long)f->cs, (unsigned long long)f->rflags);
    panic_fb_puts(24, y, line, fg, bg); y += 20;
    snprintf(line, sizeof(line), "RSP: 0x%llX  SS: 0x%llX",
             (unsigned long long)f->rsp, (unsigned long long)f->ss);
    panic_fb_puts(24, y, line, fg, bg); y += 20;
    snprintf(line, sizeof(line), "RAX: 0x%llX  RBX: 0x%llX",
             (unsigned long long)f->rax, (unsigned long long)f->rbx);
    panic_fb_puts(24, y, line, fg, bg); y += 20;
    snprintf(line, sizeof(line), "RCX: 0x%llX  RDX: 0x%llX",
             (unsigned long long)f->rcx, (unsigned long long)f->rdx);
    panic_fb_puts(24, y, line, fg, bg); y += 20;
    snprintf(line, sizeof(line), "RSI: 0x%llX  RDI: 0x%llX  RBP: 0x%llX",
             (unsigned long long)f->rsi, (unsigned long long)f->rdi, (unsigned long long)f->rbp);
    panic_fb_puts(24, y, line, fg, bg); y += 20;
    snprintf(line, sizeof(line), "CR2: 0x%llX  CR3: 0x%llX",
             (unsigned long long)cr2, (unsigned long long)cr3);
    panic_fb_puts(24, y, line, fg, bg); y += 20;
    snprintf(line, sizeof(line), "Thread: pid=%d name=%s", tpid, tname);
    panic_fb_puts(24, y, line, fg, bg); y += 28;
    panic_fb_puts(24, y, "System halted.", hi, bg);

    for (;;) {
        cli();
        hlt();
    }
}

void irq0_c_handler(void) {
    irq_enter();
    atomic_fetch_add_relaxed(&g_pit_irq0_ticks, 1ULL);
    if (apic_is_active()) {
        /* PIT IRQ0 is masked in APIC mode; acknowledge and ignore. */
        lapic_eoi();
        irq_exit();
        return;
    }
    uint32_t now = atomic_add_fetch_acq_rel(&g_ticks_ms, 1u);
    /* Mute the PC speaker once its tone duration has elapsed. */
    if (atomic_load_acquire(&g_speaker_on)) {
        uintptr_t sfl = spin_lock_irqsave(&g_speaker_lock);
        if (g_speaker_on && (int32_t)(now - g_speaker_end_ms) >= 0) {
            speaker_stop_unlocked();
        }
        spin_unlock_irqrestore(&g_speaker_lock, sfl);
    }
    outb(0x20, 0x20);
    irq_exit();
    /* Round-robin preemption after EOI so the next thread can take IRQs. */
    thread_tick();
}

void lapic_timer_c_handler(void) {
    irq_enter();
    CpuLocal *cpu = this_cpu();
    if (cpu && cpu->self == cpu) {
        atomic_fetch_add_relaxed(&cpu->timer_ticks, 1ULL);
    }
    /* E.4: g_ticks_ms and PC speaker timer are advanced strictly by the BSP.
     * Every online AP runs its own individually calibrated 1000 Hz LAPIC timer
     * to drive per-CPU quantum preemption and pull-balancing. */
    if (!cpu || cpu->is_bsp) {
        atomic_fetch_add_relaxed(&g_lapic_timer_ticks, 1ULL);
        uint32_t now = atomic_add_fetch_acq_rel(&g_ticks_ms, 1u);
        if (atomic_load_acquire(&g_speaker_on)) {
            uintptr_t sfl = spin_lock_irqsave(&g_speaker_lock);
            if (g_speaker_on && (int32_t)(now - g_speaker_end_ms) >= 0) {
                speaker_stop_unlocked();
            }
            spin_unlock_irqrestore(&g_speaker_lock, sfl);
        }
    }
    lapic_eoi();
    irq_exit();
    /* Per-CPU preemption and periodic pull-balancing after EOI. */
    thread_tick();
}

void irq14_c_handler(void) {
    irq_enter();
    atomic_fetch_add_relaxed(&g_ata_irq_count, 1ULL);
    /* Reading Primary ATA status (0x1F7) acknowledges the drive INTRQ line. */
    (void)inb(0x1F7);
    irq_eoi(14u);
    irq_exit();
}

void irq15_c_handler(void) {
    irq_enter();
    /* Reading Secondary ATA status (0x177) acknowledges the drive INTRQ line. */
    (void)inb(0x177);
    irq_eoi(15u);
    irq_exit();
}

/* --- Preemptive SMP Scheduler (Per-CPU Runqueues + 1000 Hz LAPIC Timers) --- */
extern void context_switch_smp(uintptr_t **old_rsp, uintptr_t *new_rsp, int32_t *old_on_cpu);
#ifdef DIMON_SELFTEST
extern int  sysv_abi_check_yield(void);
#endif

/* Initial thread context frame matching context_switch_smp push/pop order in boot.S.
 * Stack top is 16-byte aligned; sizeof(struct thread_ctx) == 64 (multiple of 16).
 * After context_switch_smp pops r15..rbx (+48) and retq pops rip (+8), RSP sits on
 * dummy_ret at (stack_top - 8), so RSP % 16 == 8 on entry to thread_trampoline. */
struct thread_ctx {
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t rbp;
    uint64_t rbx;
    uint64_t rip;
    uint64_t dummy_ret;
};

_Static_assert(sizeof(struct thread_ctx) == 64, "thread_ctx must be 64 bytes");

#define MAX_THREADS    32
#define TH_STACK_BYTES (16384u)  /* 16 KB per thread */
#define TH_STACK_WORDS (TH_STACK_BYTES / sizeof(uintptr_t))
#define TH_TICK_SLICE  10        /* 10 ms per quantum at 1 kHz LAPIC timer */
#define SCHED_BALANCE_PERIOD 20u /* Pull-balance every 20 ms with hysteresis >= 2 */

enum {
    TH_FREE     = 0,
    TH_RUNNING  = 1,
    TH_READY    = 2,
    TH_SLEEPING = 3,
    TH_ZOMBIE   = 4,
    TH_SPAWNING = 5,
    TH_REAPING  = 6
};

typedef struct Thread {
    int       pid;
    int       state;
    int       is_user;
    int       is_idle;       /* 1 for dedicated per-CPU idle threads (never on runqueue) */
    int32_t   on_cpu;        /* 1 while executing on a CPU's stack/FPU; cleared by context_switch_smp */
    int32_t   on_rq;         /* 1 while linked on a CpuRunQueue or pending_migrate list */
    uint32_t  rq_cpu;        /* Logical CPU index whose runqueue/pending_migrate holds this thread */
    uint32_t  last_cpu;      /* Last/current logical CPU index */
    uint64_t  affinity_mask; /* Allowed logical CPU bitmask (atomic) */
    uint64_t  migrations;    /* Cross-CPU migration counter */
    uint64_t  gen;           /* monotonic per-process generation (prevents slot-reuse ABA) */
    int       parent_pid;    /* parent slot (-1 if kernel-spawned) */
    uint64_t  parent_gen;    /* parent generation at spawn time */
    uint32_t  live_children; /* count of live children spawned by this process */
    int       kill_pending;
    int64_t   kill_code;
    int       in_syscall;
    int64_t   exit_code;
    char      name[16];
    uintptr_t *stack;        /* base of the kernel stack array (NULL = boot/AP kernel stack) */
    uint64_t  kstack_top;    /* top of kernel stack loaded into TSS.rsp0 & CpuLocal.kernel_rsp */
    uintptr_t *rsp;          /* saved kernel stack pointer */
    uint64_t  ticks;         /* cumulative CPU ticks consumed */
    void    (*entry)(void);
    struct Thread *rq_next;   /* Per-CPU FIFO runqueue link */
    struct Thread *wait_next; /* FIFO wait queue link for sleeping Mutex */
    Mutex         *wait_mutex;/* Mutex whose wait queue currently links this thread (atomic) */
    int32_t        wait_cancel_busy; /* 1 while thread_kill() is inspecting/unlinking wait_mutex */
    uint64_t       wait_rip;  /* Caller RIP captured when blocking on a Mutex */
    VmmAddressSpace *as;     /* active address space (kernel AS for kernel threads, private for user) */
    VmmAddressSpace as_storage;
    uint64_t  user_entry;
    uint64_t  user_rsp;
    uint64_t  mmap_next;
    uint64_t  max_pages;     /* per-process total page limit (image + stack + anon + FPU) */
    uint64_t  budget_pages;  /* pages currently reserved in the global user budget */
    uint64_t  fpu_phys;      /* physical frame of 64-byte-aligned FPU/SSE/AVX save area (user only) */
    void     *fpu_state;     /* HHDM pointer to per-process FPU save area (NULL for kernel threads) */
    uint32_t  held_mutex_depth; /* Tracked in both release and selftest builds (S0.2) */
#ifdef DIMON_SELFTEST
    HeldLockEntry held_mutexes[8];
#endif
} Thread;

static Thread   g_threads[MAX_THREADS];
static Thread   g_idle_threads[SMP_MAX_CPUS];
static SpinLock g_proc_lock = SPINLOCK_INIT_RANK(LOCK_RANK_PROC, "proc_table");
static int      g_smp_sched_enabled = 0;
static uint32_t g_uptime_secs = 0;   /* advanced by the test worker */
static uint64_t g_next_proc_gen = 0;
static uint32_t g_user_proc_count = 0;
static uint64_t g_user_deferred_kills_executed = 0;
static int32_t  g_zombie_count = 0;

static inline Thread *cur_thread(void) {
    CpuLocal *cpu = panic_safe_this_cpu();
    return cpu ? (Thread *)cpu->current_thread : NULL;
}

/* Coarse legacy subsystem sleeping mutex (dimonfs + ATA + desktop FS serialization).
 * Built on a fair ticket SpinLock wait queue with FIFO wakeups, recursion detection,
 * and non-owner unlock checks (Milestone 1E-3 Item B.4). */
static Mutex g_legacy_mutex = MUTEX_INIT_RANK(LOCK_RANK_LEGACY, "legacy_fs");

void dimonfs_lock(void) {
    mutex_lock(&g_legacy_mutex);
}

void dimonfs_unlock(void) {
    mutex_unlock(&g_legacy_mutex);
}

static void schedule_locked(int prev_blocking);
static void sched_enqueue_thread(Thread *t, int send_ipi);
static void reap_zombies_locked(void);

void *sched_current_thread_opaque(void) {
    return (void *)cur_thread();
}

void sched_thread_set_wait_next(void *th, void *next) {
    if (th && th != (void *)(uintptr_t)1) ((Thread *)th)->wait_next = (Thread *)next;
}

void *sched_thread_get_wait_next(void *th) {
    return (th && th != (void *)(uintptr_t)1) ? (void *)((Thread *)th)->wait_next : NULL;
}

void sched_thread_set_wait_mutex(void *th, Mutex *m) {
    if (!th || th == (void *)(uintptr_t)1) return;
    __atomic_store_n(&((Thread *)th)->wait_mutex, m, __ATOMIC_SEQ_CST);
}

Mutex *sched_thread_get_wait_mutex(void *th) {
    if (!th || th == (void *)(uintptr_t)1) return NULL;
    return __atomic_load_n(&((Thread *)th)->wait_mutex, __ATOMIC_SEQ_CST);
}

void sched_thread_set_wait_rip(void *th, uint64_t rip) {
    if (th && th != (void *)(uintptr_t)1) ((Thread *)th)->wait_rip = rip;
}

uint64_t sched_thread_get_wait_rip(void *th) {
    return (th && th != (void *)(uintptr_t)1) ? ((Thread *)th)->wait_rip : 0ULL;
}

void sched_thread_wait_cancel_barrier(void *th) {
    if (!th || th == (void *)(uintptr_t)1) return;
    Thread *t = (Thread *)th;
    while (atomic_load_acquire(&t->wait_cancel_busy) != 0) {
        cpu_relax();
    }
}

int sched_kernel_should_abort_sleep(void) {
    Thread *cur = cur_thread();
    if (!cur || cur->is_user || cur->is_idle || cur->pid <= 0) return 0;
    if (__atomic_load_n(&cur->kill_pending, __ATOMIC_SEQ_CST) == 0) return 0;
    if (atomic_load_acquire(&cur->held_mutex_depth) != 0u) return 0;
    return 1;
}

void sched_kernel_thread_exit(void) {
    cli();
    Thread *cur = cur_thread();
    if (!cur || cur->is_user || cur->is_idle || cur->pid <= 0) {
        kernel_panic("sched_kernel_thread_exit called on invalid thread");
    }
    if (atomic_load_acquire(&cur->wait_mutex) != NULL) {
        kernel_panic("kernel thread pid=%d (%s) exiting while linked in mutex wait queue",
                     cur->pid, cur->name);
    }
    if (atomic_load_acquire(&cur->held_mutex_depth) != 0u) {
        kernel_panic("kernel thread pid=%d (%s) exiting while holding %u mutex(es)",
                     cur->pid, cur->name, (unsigned)atomic_load_acquire(&cur->held_mutex_depth));
    }
    atomic_store_release(&cur->state, TH_ZOMBIE);
    atomic_fetch_add_acq_rel(&g_zombie_count, 1);
    schedule_locked(1);
    for (;;) {
        cli();
        hlt();
    }
}

void sched_sleep_unlock_waitq(SpinLock *waitq_lock, uintptr_t irq_flags) {
    Thread *cur = cur_thread();
    if (cur) {
        atomic_store_release(&cur->state, TH_SLEEPING);
    }
    /* Release waitq_lock while keeping IF=0, then schedule away (prev_blocking=1
     * so we never re-enqueue prev even if a remote waker already made it READY/RUNNING). */
    spin_unlock(waitq_lock);
    schedule_locked(1);
    irq_restore(irq_flags);
}

void sched_wakeup_thread(void *th) {
    if (!th) return;
    Thread *t = (Thread *)th;
    int expected = TH_SLEEPING;
    if (atomic_cmpxchg_acq_rel(&t->state, &expected, TH_READY)) {
        sched_enqueue_thread(t, 1);
    }
}

void sched_thread_mutex_push(void *th, const void *m, uint16_t rank, const char *name, uint64_t rip) {
    if (!th || th == (void *)(uintptr_t)1) return;
    Thread *t = (Thread *)th;
    uint32_t d = atomic_fetch_add_acq_rel(&t->held_mutex_depth, 1u);
#ifdef DIMON_SELFTEST
    if (!kernel_panic_is_active() && d < 8u) {
        t->held_mutexes[d].lock_ptr    = m;
        t->held_mutexes[d].name        = name ? name : "?";
        t->held_mutexes[d].rank        = rank;
        t->held_mutexes[d].sub_rank    = 0u;
        t->held_mutexes[d].pad         = 0u;
        t->held_mutexes[d].acquire_rip = rip;
    }
#else
    (void)d; (void)m; (void)rank; (void)name; (void)rip;
#endif
}

void sched_thread_mutex_pop(void *th, const void *m) {
    if (!th || th == (void *)(uintptr_t)1) return;
    Thread *t = (Thread *)th;
#ifdef DIMON_SELFTEST
    if (!kernel_panic_is_active()) {
        uint32_t d = atomic_load_acquire(&t->held_mutex_depth);
        uint32_t cap = (d < 8u) ? d : 8u;
        for (uint32_t i = cap; i > 0u; i--) {
            if (t->held_mutexes[i - 1u].lock_ptr == m) {
                for (uint32_t j = i; j < cap; j++) {
                    t->held_mutexes[j - 1u] = t->held_mutexes[j];
                }
                break;
            }
        }
    }
#else
    (void)m;
#endif
    if (atomic_load_acquire(&t->held_mutex_depth) > 0u) {
        atomic_fetch_sub_acq_rel(&t->held_mutex_depth, 1u);
    }
}

#ifdef DIMON_SELFTEST
void sched_thread_mutex_check_rank(void *th, uint16_t rank, const char *name, uint64_t rip) {
    if (!th || th == (void *)(uintptr_t)1 || kernel_panic_is_active()) return;
    Thread *t = (Thread *)th;
    uint32_t d = atomic_load_acquire(&t->held_mutex_depth);
    if (d > 0u && d <= 8u) {
        const HeldLockEntry *top = &t->held_mutexes[d - 1u];
        if (rank <= top->rank) {
            extern void lockdep_mutex_rank_violation(const char *held_name, uint16_t held_rank,
                                                     const char *acq_name, uint16_t acq_rank,
                                                     uint64_t acq_rip);
            lockdep_mutex_rank_violation(top->name, top->rank, name, rank, rip);
        }
    }
}

void sched_thread_mutex_dump_for_panic(void *th) {
    if (!th || th == (void *)(uintptr_t)1) return;
    Thread *t = (Thread *)th;
    uint32_t d = atomic_load_acquire(&t->held_mutex_depth);
    if (d > 8u) d = 8u;
    for (uint32_t i = 0; i < d; i++) {
        serial_printf("  mutex[%u]: %s (rank=%u rip=0x%llX)\n",
                      (unsigned)i,
                      t->held_mutexes[i].name ? t->held_mutexes[i].name : "?",
                      (unsigned)t->held_mutexes[i].rank,
                      (unsigned long long)t->held_mutexes[i].acquire_rip);
    }
}
#endif

#ifdef DIMON_SELFTEST
void dimonfs_selftest_yield_hook(void) {
    thread_yield();
}
#endif

static const char *thread_current_name(void) {
    Thread *t = cur_thread();
    return t ? t->name : "(none)";
}

static int thread_current_pid(void) {
    Thread *t = cur_thread();
    return t ? t->pid : -1;
}

static int thread_current_is_user(void) {
    Thread *t = cur_thread();
    return (t && t->is_user) ? 1 : 0;
}

static uint64_t thread_current_kstack_top(void) {
    Thread *t = cur_thread();
    return t ? t->kstack_top : 0ULL;
}

/* Entered on the faulting thread's own private kernel stack via user_kill_on_kstack()
 * so IST stacks (e.g. IST3 on Ring 3 #DB) are vacated before logging or scheduling. */
void user_kill_exception_c_locked(uint64_t vector, uint64_t err_code, uint64_t rip, uint64_t cr2) {
    uintptr_t cur_rsp = 0;
    __asm__ volatile("mov %%rsp, %0" : "=r"(cur_rsp));
    uintptr_t ktop = (uintptr_t)thread_current_kstack_top();
    if (!ktop || cur_rsp > ktop || cur_rsp < ktop - TH_STACK_BYTES) {
        serial_puts("[PANIC] user_kill_exception_c_locked not running on thread kernel stack!\nSystem halted.\n");
        for (;;) { cli(); hlt(); }
    }
    if (vector == 1ULL) {
        uint64_t zero = 0;
        __asm__ volatile("mov %0, %%dr6" : : "r"(zero));
    }
    const char *name = (vector < 32) ? g_exc_names[vector] : "Unknown Exception";
    serial_printf("[USER] Process pid=%d (%s) killed by exception %llu (%s) Err=0x%llX RIP=0x%llX CR2=0x%llX\n",
                  thread_current_pid(), thread_current_name(),
                  (unsigned long long)vector, name,
                  (unsigned long long)err_code,
                  (unsigned long long)rip,
                  (unsigned long long)cr2);
    user_kill_current_locked(-(int64_t)vector);
}

/* SMP-safe zombie reaper: claims TH_ZOMBIE slots ONLY after on_cpu == 0,
 * transitions them to TH_REAPING under g_proc_lock, performs heavy AS/stack/FPU
 * teardown OUTSIDE g_proc_lock (so TLB shootdowns never hold g_proc_lock), and
 * finally releases the slot back to TH_FREE under g_proc_lock. */
static void reap_zombies_locked(void) {
    /* Lock-free fast path so idle CPUs waking at 1 kHz never contend on g_proc_lock
     * when no TH_ZOMBIE thread exists. */
    if (atomic_load_acquire(&g_zombie_count) == 0) return;

    for (;;) {
        int slot = -1;
        VmmAddressSpace *as_to_destroy = NULL;
        uint64_t fpu_phys = 0;
        void *fpu_state = NULL;
        uint64_t budget_pages = 0;
        int has_stack = 0;

        uintptr_t fl = spin_lock_irqsave(&g_proc_lock);
        for (int i = 1; i < MAX_THREADS; i++) {
            Thread *t = &g_threads[i];
            if (__atomic_load_n(&t->state, __ATOMIC_SEQ_CST) == TH_ZOMBIE &&
                __atomic_load_n(&t->on_rq, __ATOMIC_SEQ_CST) == 0 &&
                __atomic_load_n(&t->on_cpu, __ATOMIC_SEQ_CST) == 0 &&
                __atomic_load_n(&t->on_rq, __ATOMIC_SEQ_CST) == 0 &&
                __atomic_load_n(&t->on_cpu, __ATOMIC_SEQ_CST) == 0 &&
                atomic_load_acquire(&t->wait_mutex) == NULL &&
                atomic_load_acquire(&t->held_mutex_depth) == 0u) {
                atomic_store_release(&t->state, TH_REAPING);
                atomic_fetch_sub_acq_rel(&g_zombie_count, 1);
                slot = i;
                if (t->as && !t->as->is_kernel && t->as->pml4_phys != 0) {
                    as_to_destroy = t->as;
                }
                if (t->stack) {
                    has_stack = 1;
                    t->stack = NULL;
                }
                fpu_phys = t->fpu_phys;
                fpu_state = t->fpu_state;
                t->fpu_phys = 0;
                t->fpu_state = NULL;
                budget_pages = t->budget_pages;
                t->budget_pages = 0;
                break;
            }
        }
        spin_unlock_irqrestore(&g_proc_lock, fl);
        if (slot < 0) break;

        if (as_to_destroy) {
            if (vmm_current_cr3() == as_to_destroy->pml4_phys) {
                vmm_as_switch(vmm_kernel_as());
            }
            vmm_as_destroy(as_to_destroy);
        }
        if (has_stack) {
            vmm_free_thread_stack(slot);
        }
        if (fpu_phys != 0) {
            if (fpu_state) memset(fpu_state, 0, PAGE_SIZE);
            pmm_free_frame(fpu_phys);
        }
        if (budget_pages > 0) {
            mm_user_budget_release(budget_pages);
        }

        fl = spin_lock_irqsave(&g_proc_lock);
        Thread *t = &g_threads[slot];
        if (t->is_user) {
            if (t->parent_pid > 0 && t->parent_pid < MAX_THREADS) {
                Thread *par = &g_threads[t->parent_pid];
                if (par->state != TH_FREE && par->gen == t->parent_gen && par->live_children > 0) {
                    par->live_children--;
                }
            }
            if (g_user_proc_count > 0) g_user_proc_count--;
        }
        memset(t, 0, sizeof(*t));
        t->pid = -1;
        atomic_store_release(&t->state, TH_FREE);
        spin_unlock_irqrestore(&g_proc_lock, fl);
    }
}

static inline void rq_push_tail_locked(CpuRunQueue *rq, uint32_t cpu_idx, Thread *t, int already_pinned) {
#ifdef DIMON_SELFTEST
    if (!already_pinned && atomic_load_acquire(&t->on_rq) != 0) {
        kernel_panic("rq double-enqueue pid=%d (%s) on cpu=%u (already on cpu=%u)",
                     t->pid, t->name, (unsigned)cpu_idx, (unsigned)atomic_load_relaxed(&t->rq_cpu));
    }
#else
    (void)already_pinned;
#endif
    t->rq_next = NULL;
    atomic_store_release(&t->rq_cpu, cpu_idx);
    __atomic_store_n(&t->on_rq, 1, __ATOMIC_SEQ_CST);
    if (rq->tail) {
        ((Thread *)rq->tail)->rq_next = t;
        rq->tail = t;
    } else {
        rq->head = t;
        rq->tail = t;
    }
    atomic_store_release(&rq->count, rq->count + 1u);
}

/* Pop head of rq while keeping t->on_rq == 1 so the caller retains ownership
 * against reap_zombies_locked() until the thread is either discarded or its
 * on_cpu = 1 is published. */
static inline Thread *rq_pop_head_pinned_locked(CpuRunQueue *rq) {
    Thread *t = (Thread *)rq->head;
    if (!t) return NULL;
    rq->head = t->rq_next;
    if (!rq->head) rq->tail = NULL;
    t->rq_next = NULL;
    if (rq->count > 0u) atomic_store_release(&rq->count, rq->count - 1u);
    return t;
}

static uint32_t cpu_sched_load(uint32_t idx) {
    CpuLocal *c = &g_cpus[idx];
    uint32_t load = atomic_load_relaxed(&c->rq.count);
    Thread *cur = (Thread *)atomic_load_relaxed(&c->current_thread);
    if (cur && !cur->is_idle) load++;
    return load;
}

/* Choose least-loaded online CPU permitted by affinity_mask. */
static uint32_t sched_pick_cpu(uint64_t affinity_mask, uint32_t prefer_cpu) {
    uint64_t online = smp_online_mask();
    uint64_t allowed = affinity_mask & online;
    if (allowed == 0ULL) allowed = online;
    if (allowed == 0ULL) return 0u;

    uint32_t total = cpu_count_total();
    uint32_t best = 0u;
    uint32_t best_load = 0xFFFFFFFFu;
    int found = 0;

    /* Prefer starting scan at prefer_cpu (locality when loads tie). */
    for (uint32_t off = 0u; off < total; off++) {
        uint32_t i = (prefer_cpu + off) % total;
        if ((allowed & (1ULL << i)) == 0ULL) continue;
        if (i > 0u && !atomic_load_acquire(&g_cpus[i].sched_online)) continue;
        uint32_t ld = cpu_sched_load(i);
        if (!found || ld < best_load) {
            best = i;
            best_load = ld;
            found = 1;
        }
    }
    return found ? best : 0u;
}

static void sched_enqueue_thread_pinned(Thread *t, int send_ipi, int already_pinned) {
    if (!t || t->is_idle) {
        if (t && already_pinned) __atomic_store_n(&t->on_rq, 0, __ATOMIC_SEQ_CST);
        return;
    }
    uint64_t aff = atomic_load_acquire(&t->affinity_mask);
    uint32_t prefer = atomic_load_relaxed(&t->last_cpu);
    uint32_t dst_idx = sched_pick_cpu(aff, prefer);
    CpuLocal *dst = &g_cpus[dst_idx];

    uintptr_t fl = spin_lock_irqsave(&dst->rq.lock);
    if (already_pinned && atomic_load_acquire(&t->state) != TH_READY) {
        __atomic_store_n(&t->on_rq, 0, __ATOMIC_SEQ_CST);
        spin_unlock_irqrestore(&dst->rq.lock, fl);
        return;
    }
    rq_push_tail_locked(&dst->rq, dst_idx, t, already_pinned);
    CpuLocal *self = this_cpu();
    uint32_t self_idx = (self && self->self == self) ? self->cpu_index : dst_idx;
    if (self && self->self == self && dst_idx == self_idx) {
        Thread *cur = (Thread *)self->current_thread;
        if (cur && (cur->is_idle || send_ipi)) {
            atomic_store_release(&self->need_resched, 1);
        }
    }
    spin_unlock_irqrestore(&dst->rq.lock, fl);

    if (send_ipi && dst_idx != self_idx &&
        apic_is_active() && atomic_load_acquire(&dst->state) == CPU_ONLINE) {
        (void)apic_send_ipi(dst->apic_id, APIC_VEC_IPI_RESCHED);
    }
}

static void sched_enqueue_thread(Thread *t, int send_ipi) {
    sched_enqueue_thread_pinned(t, send_ipi, 0);
}

static void sched_post_switch_cleanup(void) {
    CpuLocal *cpu = this_cpu();
    if (cpu && cpu->self == cpu) {
        while (cpu->pending_migrate) {
            Thread *mig = (Thread *)cpu->pending_migrate;
            cpu->pending_migrate = mig->rq_next;
            mig->rq_next = NULL;
            if (atomic_load_acquire(&mig->state) == TH_READY) {
                atomic_fetch_add_relaxed(&mig->migrations, 1ULL);
                sched_enqueue_thread_pinned(mig, 1, 1);
            } else {
                __atomic_store_n(&mig->on_rq, 0, __ATOMIC_SEQ_CST);
            }
        }
    }
    reap_zombies_locked();
}

static void ap_idle_loop(void) __attribute__((noreturn));
static void ap_idle_loop(void) {
    CpuLocal *cpu = this_cpu();
    for (;;) {
        reap_zombies_locked();
        uintptr_t fl = irq_save();
        int has_work = (atomic_load_acquire(&cpu->rq.count) > 0u) ||
                       (atomic_exchange_acq_rel(&cpu->need_resched, 0) != 0);
        if (has_work) {
            schedule_locked(0);
            irq_restore(fl);
            continue;
        }
        __asm__ volatile("sti\n\thlt" : : : "memory");
        atomic_fetch_add_relaxed(&cpu->idle_halts, 1ULL);
    }
}

static void bsp_idle_trampoline(void) {
    sched_post_switch_cleanup();
    sti();
    ap_idle_loop();
}

int smp_sched_is_enabled(void) {
    return atomic_load_acquire(&g_smp_sched_enabled);
}

void smp_ap_sched_enter(void) {
    CpuLocal *cpu = this_cpu();
    uint32_t idx = cpu->cpu_index;
    Thread *idle = &g_idle_threads[idx];
    cpu->current_thread = idle;
    cpu->tss->rsp0      = cpu->kstack_top;
    cpu->kernel_rsp     = cpu->kstack_top;
    cpu->slice          = 0;
    atomic_store_release(&cpu->sched_online, 1);
    sti();
    ap_idle_loop();
}

void thread_init(void) {
    uintptr_t flags = spin_lock_irqsave(&g_proc_lock);
    for (int i = 0; i < MAX_THREADS; i++) {
        memset(&g_threads[i], 0, sizeof(g_threads[i]));
        g_threads[i].pid = -1;
        g_threads[i].state = TH_FREE;
    }
    for (uint32_t c = 0; c < SMP_MAX_CPUS; c++) {
        memset(&g_idle_threads[c], 0, sizeof(g_idle_threads[c]));
        g_idle_threads[c].pid           = -(int)(c + 1u);
        g_idle_threads[c].state         = TH_RUNNING;
        g_idle_threads[c].is_idle       = 1;
        g_idle_threads[c].on_cpu        = 0;
        g_idle_threads[c].last_cpu      = c;
        g_idle_threads[c].affinity_mask = (1ULL << c);
        g_idle_threads[c].as            = vmm_kernel_as();
        g_idle_threads[c].kstack_top    = g_cpus[c].kstack_top;
        snprintf(g_idle_threads[c].name, sizeof(g_idle_threads[c].name), "idle/%u", (unsigned)c);

        spin_lock_init(&g_cpus[c].rq.lock, LOCK_RANK_RUNQ, (uint16_t)c, "runq");
        g_cpus[c].rq.head        = NULL;
        g_cpus[c].rq.tail        = NULL;
        g_cpus[c].rq.count       = 0u;
        g_cpus[c].idle_thread    = &g_idle_threads[c];
        g_cpus[c].pending_migrate = NULL;
        g_cpus[c].slice          = 0;
        g_cpus[c].need_resched   = 0;
        g_cpus[c].sched_online   = (c == 0u) ? 1 : 0;
        g_cpus[c].timer_ticks    = 0ULL;
        g_cpus[c].sched_runs     = 0ULL;
        g_cpus[c].user_runs      = 0ULL;
    }

    /* Slot 0 is the main desktop thread: pinned to BSP (CPU 0) because desktop.c
     * and the legacy subsystem remain BSP-pinned in Milestone 1E-3. */
    g_threads[0].pid           = 0;
    g_threads[0].state         = TH_RUNNING;
    g_threads[0].is_user       = 0;
    g_threads[0].is_idle       = 0;
    g_threads[0].on_cpu        = 1;
    g_threads[0].last_cpu      = 0u;
    g_threads[0].affinity_mask = 1ULL; /* BSP only */
    g_threads[0].kstack_top    = (uint64_t)(uintptr_t)kernel_stack_top;
    g_threads[0].as            = vmm_kernel_as();
    snprintf(g_threads[0].name, sizeof(g_threads[0].name), "desktop");

    CpuLocal *bsp = this_cpu();
    bsp->current_thread     = &g_threads[0];
    bsp->tss->rsp0          = g_threads[0].kstack_top;
    bsp->kernel_rsp         = g_threads[0].kstack_top;
    bsp->lapic_ticks_per_ms = apic_timer_ticks_per_ms();
    bsp->slice              = 0;
    spin_unlock_irqrestore(&g_proc_lock, flags);

    /* Allocate a dedicated guarded stack for CPU 0's idle thread so CPU 0 can
     * cleanly switch to idle if desktop blocks on g_legacy_mutex. */
    uintptr_t idle0_guard = 0;
    void *idle0_stk = vmm_alloc_guarded_stack(TH_STACK_BYTES, &idle0_guard);
    if (idle0_stk) {
        uintptr_t top = ((uintptr_t)idle0_stk + TH_STACK_BYTES) & ~(uintptr_t)15u;
        g_idle_threads[0].stack      = (uintptr_t *)idle0_stk;
        g_idle_threads[0].kstack_top = (uint64_t)top;
        struct thread_ctx *ctx = (struct thread_ctx *)(top - sizeof(struct thread_ctx));
        memset(ctx, 0, sizeof(*ctx));
        ctx->rip = (uint64_t)(uintptr_t)bsp_idle_trampoline;
        g_idle_threads[0].rsp = (uintptr_t *)ctx;
    }

    /* Release all online APs from boot idle into the SMP scheduler + 1000 Hz timers. */
    uint32_t online = cpu_count_online();
    atomic_store_release(&g_smp_sched_enabled, 1);
    if (online > 1u && apic_is_active()) {
        (void)smp_send_ipi_online_others(APIC_VEC_IPI_RESCHED);
        uint32_t total = cpu_count_total();
        for (uint32_t w = 0; w < 10000u; w++) {
            int all_ready = 1;
            for (uint32_t c = 1u; c < total; c++) {
                if (atomic_load_acquire(&g_cpus[c].state) != CPU_ONLINE) continue;
                if (!atomic_load_acquire(&g_cpus[c].sched_online)) {
                    all_ready = 0;
                    break;
                }
            }
            if (all_ready) break;
            apic_delay_us(100u);
        }
    }
}

uint32_t thread_uptime_secs(void) { return atomic_load_relaxed(&g_uptime_secs); }

int thread_count(void) {
    reap_zombies_locked();
    uintptr_t flags = spin_lock_irqsave(&g_proc_lock);
    int n = 0;
    for (int i = 0; i < MAX_THREADS; i++) {
        int st = atomic_load_acquire(&g_threads[i].state);
        if (st != TH_FREE && st != TH_ZOMBIE && st != TH_REAPING) n++;
    }
    spin_unlock_irqrestore(&g_proc_lock, flags);
    return n;
}

/* Snapshot thread i for the task manager / `ps`. Returns 0 on success. */
int thread_info(int idx, int *pid, const char **name, int *state, uint64_t *ticks) {
    if (idx < 0 || idx >= MAX_THREADS) return -1;
    reap_zombies_locked();
    uintptr_t flags = spin_lock_irqsave(&g_proc_lock);
    Thread *t = &g_threads[idx];
    int st = atomic_load_acquire(&t->state);
    if (st == TH_FREE || st == TH_ZOMBIE || st == TH_REAPING) {
        spin_unlock_irqrestore(&g_proc_lock, flags);
        return -1;
    }
    if (pid) *pid = t->pid;
    if (name) *name = t->name;
    if (state) *state = st;
    if (ticks) *ticks = t->ticks;
    spin_unlock_irqrestore(&g_proc_lock, flags);
    return 0;
}

int thread_set_affinity(int pid, uint64_t mask) {
    uint64_t online = smp_online_mask();
    uint64_t eff = mask & online;
    if (pid < 0 || pid >= MAX_THREADS || eff == 0ULL) return -DIMON_EINVAL;

    uint32_t remote_cpu = 0xFFFFFFFFu;
    int need_self_yield = 0;

    uintptr_t flags = spin_lock_irqsave(&g_proc_lock);
    Thread *t = &g_threads[pid];
    int st = atomic_load_acquire(&t->state);
    if (t->pid != pid || st == TH_FREE || st == TH_ZOMBIE || st == TH_REAPING) {
        spin_unlock_irqrestore(&g_proc_lock, flags);
        return -DIMON_EINVAL;
    }
    atomic_store_release(&t->affinity_mask, eff);
    Thread *cur = cur_thread();
    CpuLocal *self = this_cpu();
    if (t == cur) {
        if (self && (eff & (1ULL << self->cpu_index)) == 0ULL) {
            need_self_yield = 1;
        }
    } else if (atomic_load_acquire(&t->on_cpu) != 0 ||
               atomic_load_acquire(&t->on_rq) != 0 ||
               st == TH_READY || st == TH_RUNNING) {
        uint32_t lc = atomic_load_acquire(&t->on_cpu)
                      ? atomic_load_acquire(&t->last_cpu)
                      : atomic_load_acquire(&t->rq_cpu);
        if (lc < cpu_count_total() && (eff & (1ULL << lc)) == 0ULL) {
            if (!self || lc != self->cpu_index) {
                remote_cpu = lc;
            } else {
                atomic_store_release(&self->need_resched, 1);
            }
        }
    }
    spin_unlock_irqrestore(&g_proc_lock, flags);

    if (remote_cpu != 0xFFFFFFFFu && apic_is_active() &&
        atomic_load_acquire(&g_cpus[remote_cpu].state) == CPU_ONLINE) {
        (void)apic_send_ipi(g_cpus[remote_cpu].apic_id, APIC_VEC_IPI_RESCHED);
    }
    if (need_self_yield) {
        thread_yield();
    }
    return 0;
}

uint64_t thread_get_affinity(int pid) {
    if (pid < 0 || pid >= MAX_THREADS) return 0ULL;
    uintptr_t flags = spin_lock_irqsave(&g_proc_lock);
    Thread *t = &g_threads[pid];
    uint64_t mask = (t->pid == pid && t->state != TH_FREE) ? atomic_load_acquire(&t->affinity_mask) : 0ULL;
    spin_unlock_irqrestore(&g_proc_lock, flags);
    return mask & smp_online_mask();
}

/* Terminate a thread/process by pid (never the desktop thread pid 0 or idle threads).
 * - User processes: set kill_pending and terminate at the next Ring 3 return boundary.
 * - Kernel threads (S0.1 + S0.2): never asynchronously force TH_ZOMBIE from another CPU
 *   and never turn a thread into a zombie while it holds any mutex (held_mutex_depth > 0).
 *   Set kill_pending (SEQ_CST), cancel wait-queue sleep only when held_mutex_depth == 0,
 *   and let the kernel thread exit cleanly at safe points (thread_yield / before sleep). */
int thread_kill(int pid) {
    if (pid <= 0) return THREAD_KILL_REFUSED;
    if (pid >= MAX_THREADS) return THREAD_KILL_NO_PID;
    uintptr_t flags = spin_lock_irqsave(&g_proc_lock);
    Thread *t = &g_threads[pid];
    int st = atomic_load_acquire(&t->state);
    if (t->pid == pid && st != TH_FREE && st != TH_ZOMBIE && st != TH_REAPING && st != TH_SPAWNING) {
        if (t->is_idle) {
            spin_unlock_irqrestore(&g_proc_lock, flags);
            return THREAD_KILL_REFUSED;
        }
        if (t->is_user) {
            atomic_store_release(&t->kill_pending, 1);
            t->kill_code = -9;
            int in_sys = atomic_load_acquire(&t->in_syscall);
            int on_c = atomic_load_acquire(&t->on_cpu);
            uint32_t lc = atomic_load_acquire(&t->last_cpu);
            char nm[16];
            memcpy(nm, t->name, sizeof(nm));
            spin_unlock_irqrestore(&g_proc_lock, flags);

            CpuLocal *self = this_cpu();
            if (on_c && lc < cpu_count_total() &&
                (!self || lc != self->cpu_index) &&
                apic_is_active() && atomic_load_acquire(&g_cpus[lc].state) == CPU_ONLINE) {
                (void)apic_send_ipi(g_cpus[lc].apic_id, APIC_VEC_IPI_RESCHED);
            }
            serial_printf("[USER] Deferred kill queued for pid=%d (%s, in_syscall=%d)\n",
                          pid, nm, in_sys);
            return THREAD_KILL_OK;
        }

        __atomic_store_n(&t->kill_pending, 1, __ATOMIC_SEQ_CST);
        if (t == cur_thread()) {
            if (atomic_load_acquire(&t->held_mutex_depth) != 0u) {
                spin_unlock_irqrestore(&g_proc_lock, flags);
                return THREAD_KILL_OK;
            }
            atomic_store_release(&t->state, TH_ZOMBIE);
            atomic_fetch_add_acq_rel(&g_zombie_count, 1);
            spin_unlock(&g_proc_lock);
            schedule_locked(1);
            for (;;) { cli(); hlt(); }
        }

        /* S0.1 / S0.2: Never force TH_ZOMBIE remotely; unlink a sleeping kernel
         * waiter from its mutex ONLY when held_mutex_depth == 0 so an outer held
         * mutex is never orphaned, then wake it to exit at its safe point. */
        __atomic_store_n(&t->wait_cancel_busy, 1, __ATOMIC_SEQ_CST);
        Mutex *wm = __atomic_load_n(&t->wait_mutex, __ATOMIC_SEQ_CST);
        int unlinked = 0;
        if (wm != NULL && atomic_load_acquire(&t->held_mutex_depth) == 0u) {
            unlinked = mutex_remove_waiter(wm, t);
        }
        atomic_store_release(&t->wait_cancel_busy, 0);

        int on_c = atomic_load_acquire(&t->on_cpu);
        int on_q = atomic_load_acquire(&t->on_rq);
        uint32_t lc = on_c ? atomic_load_acquire(&t->last_cpu)
                           : atomic_load_acquire(&t->rq_cpu);
        CpuLocal *self = this_cpu();
        uint32_t self_idx = (self && self->self == self) ? self->cpu_index : 0xFFFFFFFFu;
        spin_unlock_irqrestore(&g_proc_lock, flags);

        if (unlinked) {
            sched_wakeup_thread(t);
        } else if ((on_c || on_q) && lc < cpu_count_total() && lc != self_idx &&
                   apic_is_active() && atomic_load_acquire(&g_cpus[lc].state) == CPU_ONLINE) {
            (void)apic_send_ipi(g_cpus[lc].apic_id, APIC_VEC_IPI_RESCHED);
        }
        return THREAD_KILL_OK;
    }
    spin_unlock_irqrestore(&g_proc_lock, flags);
    return THREAD_KILL_NO_PID;
}

/* First frame of a new thread is built by thread_create_affinity(); reached via
 * context_switch_smp's ret with IF=0. Run post-switch cleanup (deferred migration
 * + zombie reaping), enable IRQs, execute entry, and on return mark TH_ZOMBIE
 * and switch away permanently. */
static void thread_trampoline(void) {
    sched_post_switch_cleanup();
    Thread *cur = cur_thread();
    void (*fn)(void) = cur ? cur->entry : NULL;
    sti();
    if (sched_kernel_should_abort_sleep()) {
        sched_kernel_thread_exit();
    }
    if (fn) fn();
    cli();
    cur = cur_thread();
    if (cur) {
#ifdef DIMON_SELFTEST
        if (atomic_load_acquire(&cur->held_mutex_depth) != 0u) {
            kernel_panic("kernel thread pid=%d (%s) returned while holding %u mutex(es)",
                         cur->pid, cur->name, (unsigned)atomic_load_acquire(&cur->held_mutex_depth));
        }
#endif
        atomic_store_release(&cur->state, TH_ZOMBIE);
        atomic_fetch_add_acq_rel(&g_zombie_count, 1);
    }
    schedule_locked(1);
    for (;;) {
        cli();
        hlt();
    }
}

int thread_create_affinity(const char *name, void (*entry)(void), uint64_t affinity_mask) {
    reap_zombies_locked();
    uint64_t online = smp_online_mask();
    uint64_t eff_aff = affinity_mask & online;
    if (eff_aff == 0ULL) eff_aff = online ? online : 1ULL;

    uintptr_t flags = spin_lock_irqsave(&g_proc_lock);
    int slot = -1;
    for (int i = 1; i < MAX_THREADS; i++) {
        if (atomic_load_acquire(&g_threads[i].state) == TH_FREE) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        spin_unlock_irqrestore(&g_proc_lock, flags);
        return -1;
    }
    Thread *t = &g_threads[slot];
    memset(t, 0, sizeof(*t));
    t->pid = slot;
    atomic_store_release(&t->state, TH_SPAWNING);
    spin_unlock_irqrestore(&g_proc_lock, flags);

    uintptr_t *stk = (uintptr_t *)vmm_alloc_thread_stack(slot, TH_STACK_BYTES);
    if (!stk) {
        flags = spin_lock_irqsave(&g_proc_lock);
        t->pid = -1;
        atomic_store_release(&t->state, TH_FREE);
        spin_unlock_irqrestore(&g_proc_lock, flags);
        return -1;
    }

    uintptr_t stack_top = (uintptr_t)(stk + TH_STACK_WORDS) & ~(uintptr_t)15u;
    struct thread_ctx *ctx = (struct thread_ctx *)(stack_top - sizeof(struct thread_ctx));
    memset(ctx, 0, sizeof(*ctx));
    ctx->rip = (uint64_t)(uintptr_t)thread_trampoline;

    flags = spin_lock_irqsave(&g_proc_lock);
    t->is_user       = 0;
    t->is_idle       = 0;
    t->on_cpu        = 0;
    t->last_cpu      = 0u;
    t->affinity_mask = eff_aff;
    t->migrations    = 0ULL;
    t->exit_code     = 0;
    t->ticks         = 0;
    t->entry         = entry;
    t->as            = vmm_kernel_as();
    t->fpu_phys      = 0;
    t->fpu_state     = NULL;
    snprintf(t->name, sizeof(t->name), "%s", name ? name : "worker");
    t->stack         = stk;
    t->kstack_top    = (uint64_t)stack_top;
    t->rsp           = (uintptr_t *)ctx;
    atomic_store_release(&t->state, TH_READY);
    int pid = t->pid;
    spin_unlock_irqrestore(&g_proc_lock, flags);

    sched_enqueue_thread(t, 1);
    return pid;
}

int thread_create(const char *name, void (*entry)(void)) {
    return thread_create_affinity(name, entry, smp_online_mask());
}

/* Periodic pull balancing (E.1 / E.2): scans online CPUs for the busiest runqueue
 * with hysteresis >= 2 and migrates one off-CPU, affinity-compatible thread using
 * strictly ascending CPU-index double-locking (lo < hi). Called with IF=0. */
static void sched_try_pull_balance(CpuLocal *dst) {
    uint32_t total = cpu_count_total();
    if (total <= 1u || !atomic_load_acquire(&g_smp_sched_enabled)) return;

    uint32_t dst_idx = dst->cpu_index;
    uint32_t dst_load = cpu_sched_load(dst_idx);
    uint32_t best_src = dst_idx;
    uint32_t best_load = dst_load;

    for (uint32_t i = 0; i < total; i++) {
        if (i == dst_idx) continue;
        if (atomic_load_acquire(&g_cpus[i].state) != CPU_ONLINE) continue;
        if (i > 0u && !atomic_load_acquire(&g_cpus[i].sched_online)) continue;
        uint32_t ld = cpu_sched_load(i);
        if (ld > best_load) {
            best_load = ld;
            best_src = i;
        }
    }

    if (best_src == dst_idx || best_load < dst_load + 2u) return;

    uint32_t lo = (best_src < dst_idx) ? best_src : dst_idx;
    uint32_t hi = (best_src < dst_idx) ? dst_idx  : best_src;

    spin_lock(&g_cpus[lo].rq.lock);
    spin_lock(&g_cpus[hi].rq.lock);

    CpuLocal *src = &g_cpus[best_src];
    if (cpu_sched_load(best_src) >= cpu_sched_load(dst_idx) + 2u) {
        Thread *prev_link = NULL;
        Thread *cur = (Thread *)src->rq.head;
        while (cur) {
            if (atomic_load_acquire(&cur->state) == TH_READY &&
                atomic_load_acquire(&cur->on_cpu) == 0 &&
                (atomic_load_acquire(&cur->affinity_mask) & (1ULL << dst_idx)) != 0ULL) {
                /* Unlink cur from src->rq while keeping on_rq == 1 across transfer. */
                if (prev_link) prev_link->rq_next = cur->rq_next;
                else src->rq.head = cur->rq_next;
                if (src->rq.tail == cur) src->rq.tail = prev_link;
                cur->rq_next = NULL;
                if (src->rq.count > 0u) atomic_store_release(&src->rq.count, src->rq.count - 1u);

                /* Enqueue cur onto dst->rq */
                rq_push_tail_locked(&dst->rq, dst_idx, cur, 1);
                atomic_fetch_add_relaxed(&cur->migrations, 1ULL);
                break;
            }
            prev_link = cur;
            cur = cur->rq_next;
        }
    }

    spin_unlock(&g_cpus[hi].rq.lock);
    spin_unlock(&g_cpus[lo].rq.lock);
}

/* Must be called with interrupts disabled (IF=0) and preempt_count == 0.
 * prev_blocking == 1 when called from sleep/zombie paths where prev must NEVER be
 * re-enqueued or retained (even if a remote waker already flipped prev->state). */
static void schedule_locked(int prev_blocking) {
    CpuLocal *cpu = this_cpu();
    if (!cpu || cpu->self != cpu) return;
    Thread *prev = (Thread *)cpu->current_thread;
    if (!prev) return;
    Thread *idle = (Thread *)cpu->idle_thread;

    /* D.4: Save prev's eager FPU/SSE/AVX state BEFORE prev can ever become runnable
     * or visible on any other CPU (while prev->on_cpu == 1). */
    int prev_st = atomic_load_acquire(&prev->state);
    if (prev->is_user && prev->fpu_state && prev_st != TH_ZOMBIE && prev_st != TH_REAPING) {
        fpu_enable();
        fpu_save(prev->fpu_state);
    }

    spin_lock(&cpu->rq.lock);
    Thread *next = NULL;
    for (;;) {
        Thread *cand = rq_pop_head_pinned_locked(&cpu->rq);
        if (!cand) break;
        /* Drop any stale non-READY entry (e.g. killed while queued). */
        if (atomic_load_acquire(&cand->state) != TH_READY) {
            __atomic_store_n(&cand->on_rq, 0, __ATOMIC_SEQ_CST);
            continue;
        }
        /* Respect affinity mask if narrowed while queued (keeps on_rq == 1). */
        if ((atomic_load_acquire(&cand->affinity_mask) & (1ULL << cpu->cpu_index)) == 0ULL) {
            atomic_store_release(&cand->rq_cpu, cpu->cpu_index);
            cand->rq_next = (Thread *)cpu->pending_migrate;
            cpu->pending_migrate = cand;
            continue;
        }
        /* S0.3: Atomically claim cand via CAS(TH_READY -> TH_RUNNING) while
         * cand->on_rq remains 1 so a concurrent transition to TH_ZOMBIE can
         * neither be resurrected nor reaped out from under us. */
        int expected_ready = TH_READY;
        if (!atomic_cmpxchg_acq_rel(&cand->state, &expected_ready, TH_RUNNING)) {
            __atomic_store_n(&cand->on_rq, 0, __ATOMIC_SEQ_CST);
            continue;
        }
        next = cand;
        break;
    }

    /* Fast path: prev was woken and placed right back onto THIS CPU's runqueue
     * between releasing waitq_lock and acquiring cpu->rq.lock. Keep running prev
     * directly without touching on_cpu or switching stacks. */
    if (next == prev) {
        __atomic_store_n(&prev->on_rq, 0, __ATOMIC_SEQ_CST);
        cpu->slice = 0;
        atomic_store_release(&cpu->need_resched, 0);
        spin_unlock(&cpu->rq.lock);
        if (!prev->is_user) fpu_disable_for_kernel();
        if (cpu->pending_migrate) sched_post_switch_cleanup();
        return;
    }

    int prev_allowed_here = prev->is_idle ||
        ((atomic_load_acquire(&prev->affinity_mask) & (1ULL << cpu->cpu_index)) != 0ULL);

    if (!next) {
        if (!prev->is_idle && !prev_blocking &&
            atomic_load_acquire(&prev->state) == TH_RUNNING && prev_allowed_here) {
            cpu->slice = 0;
            atomic_store_release(&cpu->need_resched, 0);
            spin_unlock(&cpu->rq.lock);
            /* Restore kernel CR0.TS guard if non-user (user already has FPU enabled). */
            if (!prev->is_user) fpu_disable_for_kernel();
            if (cpu->pending_migrate) sched_post_switch_cleanup();
            return;
        }
        /* Switch to per-CPU idle thread (never on any runqueue). */
        if (prev == idle || !idle) {
            cpu->slice = 0;
            atomic_store_release(&cpu->need_resched, 0);
            spin_unlock(&cpu->rq.lock);
            if (cpu->pending_migrate) sched_post_switch_cleanup();
            return;
        }
        next = idle;
    }

    /* S0.3: Requeue prev ONLY when CAS(TH_RUNNING -> TH_READY) succeeds so a
     * concurrent TH_ZOMBIE transition can never be overwritten as READY. */
    if (!prev->is_idle && !prev_blocking) {
        int expected_running = TH_RUNNING;
        if (atomic_cmpxchg_acq_rel(&prev->state, &expected_running, TH_READY)) {
            if (prev_allowed_here) {
                rq_push_tail_locked(&cpu->rq, cpu->cpu_index, prev, 0);
            } else {
                /* Affinity narrowed away from this CPU: migrate cleanly after switch completes. */
                atomic_store_release(&prev->rq_cpu, cpu->cpu_index);
                __atomic_store_n(&prev->on_rq, 1, __ATOMIC_SEQ_CST);
                prev->rq_next = (Thread *)cpu->pending_migrate;
                cpu->pending_migrate = prev;
            }
        }
    }

    if (!next->is_idle) {
        /* next->on_rq is already 1 from rq_pop_head_pinned_locked() until on_cpu = 1 below. */
        atomic_store_release(&next->last_cpu, cpu->cpu_index);
        atomic_fetch_add_relaxed(&cpu->sched_runs, 1ULL);
        if (next->is_user) {
            atomic_fetch_add_relaxed(&cpu->user_runs, 1ULL);
        }
    }
    spin_unlock(&cpu->rq.lock);

    /* D.3: Classic SMP switch race fence — wait until next has completely left
     * any previous CPU's kernel stack & finished saving its FPU state before
     * restoring next's FPU, CR3, TSS.rsp0, or switching onto next->rsp. */
    if (!next->is_idle) {
        while (atomic_load_acquire(&next->on_cpu) != 0) {
            vmm_tlb_poll_local();
            cpu_relax();
        }
        __atomic_store_n(&next->on_cpu, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&next->on_rq, 0, __ATOMIC_SEQ_CST);
    }

    cpu->slice = 0;
    atomic_store_release(&cpu->need_resched, 0);
    prev->ticks++;

    VmmAddressSpace *next_as = next->as ? next->as : vmm_kernel_as();
    uint64_t next_kstack = next->kstack_top ? next->kstack_top : cpu->kstack_top;
    atomic_store_release(&cpu->current_thread, next);
    cpu->tss->rsp0  = next_kstack;
    cpu->kernel_rsp = next_kstack;
    if (next_as && next_as->pml4_phys && vmm_current_cr3() != next_as->pml4_phys) {
        vmm_as_switch(next_as);
    }

    /* D.4: Restore next's FPU state (user) or scrub + enforce CR0.TS kernel guard. */
    if (next->is_user) {
        fpu_enable();
        if (next->fpu_state) {
            fpu_restore(next->fpu_state);
        } else {
            fpu_restore_clean();
        }
    } else {
        if (prev->is_user) {
            fpu_enable();
            fpu_restore_clean();
        }
        fpu_disable_for_kernel();
    }

    int32_t *prev_on_cpu_ptr = prev->is_idle ? NULL : &prev->on_cpu;
    context_switch_smp(&prev->rsp, next->rsp, prev_on_cpu_ptr);
    sched_post_switch_cleanup();
}

/* Called from timer IRQ after EOI and irq_exit (interrupts are disabled). */
void thread_tick(void) {
    CpuLocal *cpu = this_cpu();
    if (!cpu || cpu->self != cpu) return;
    Thread *cur = (Thread *)cpu->current_thread;
    if (!cur) return;

    if (!cur->is_idle) {
        cur->ticks++;
        cpu->slice++;
    }

    int tick_need = (cpu->slice >= TH_TICK_SLICE) ||
                    (cur->is_idle && atomic_load_acquire(&cpu->rq.count) > 0u) ||
                    (!cur->is_idle && (atomic_load_acquire(&cur->affinity_mask) & (1ULL << cpu->cpu_index)) == 0ULL);

    if (preempt_count_get() != 0 || irq_depth_get() != 0) {
        if (tick_need) {
            atomic_store_release(&cpu->need_resched, 1);
        }
        return;
    }

    /* Periodic pull balancing every SCHED_BALANCE_PERIOD ms (with hysteresis >= 2). */
    uint64_t tt = atomic_load_relaxed(&cpu->timer_ticks);
    if ((tt % SCHED_BALANCE_PERIOD) == 0ULL) {
        sched_try_pull_balance(cpu);
    }

    int need = tick_need || (atomic_load_acquire(&cpu->need_resched) != 0);
    if (need) {
        schedule_locked(0);
    }
}

/* Called from ipi_resched_c_handler() after EOI and irq_exit (interrupts are disabled). */
void sched_resched_from_irq(void) {
    CpuLocal *cpu = this_cpu();
    if (!cpu || cpu->self != cpu) return;
    if (!atomic_load_acquire(&g_smp_sched_enabled)) return;
    if (!cpu->current_thread) return;
    if (preempt_count_get() != 0 || irq_depth_get() != 0) return;
    schedule_locked(0);
}

static uint64_t g_sched_preempt_unlock_count = 0ULL;

/* S0.6: Called from spin_unlock() / spin_unlock_irqrestore() / preempt_enable()
 * when preempt_count drops to 0 with IF=1, irq_depth == 0, nmi_depth == 0, and
 * need_resched != 0. Invokes schedule_locked(0) directly (not voluntary exit). */
void sched_preempt_schedule(void) {
    if (!atomic_load_acquire(&g_smp_sched_enabled)) return;
    if (kernel_panic_is_active()) return;
    uintptr_t fl = irq_save();
    if ((fl & 0x200ULL) == 0ULL) {
        irq_restore(fl);
        return;
    }
    for (;;) {
        CpuLocal *cpu = this_cpu();
        if (!cpu || cpu->self != cpu || !cpu->current_thread) break;
        if (cpu->preempt_count != 0 || cpu->irq_depth != 0 || cpu->nmi_depth != 0) break;
        if (atomic_load_acquire(&cpu->need_resched) == 0) break;
        atomic_fetch_add_relaxed(&g_sched_preempt_unlock_count, 1ULL);
        schedule_locked(0);
    }
    irq_restore(fl);
}

/* Cooperative yield (used by workers and mutex/wait loops). */
void thread_yield(void) {
    assert_can_sleep("thread_yield");
    /* S0.2: Safe-point kill check for kernel threads (only when no mutex is held). */
    if (sched_kernel_should_abort_sleep()) {
        sched_kernel_thread_exit();
    }
    if (thread_current_pid() == 0) {
        nmi_flush_log();
    }
    uintptr_t flags = irq_save();
    CpuLocal *cpu = this_cpu();
    if (!cpu || cpu->self != cpu || !cpu->current_thread) {
        irq_restore(flags);
        return;
    }
    cpu->slice = TH_TICK_SLICE;
    schedule_locked(0);
    irq_restore(flags);
}

/* --- User-Mode Process Lifecycle & Syscall ABI v2 --- */
static DimonDisk *g_root_disk = NULL;
extern void enter_usermode_trampoline(uint64_t entry_rip, uint64_t user_rsp) __attribute__((noreturn));
extern void syscall_entry(void);

struct syscall_frame {
    uint64_t r15, r14, r13, r12, r10, r9, r8, rbp;
    uint64_t rdi, rsi, rdx, rbx, rax;
    uint64_t rip;      /* saved user RIP (rcx) */
    uint64_t cs;       /* 0x23 */
    uint64_t rflags;   /* saved user RFLAGS (r11) */
    uint64_t user_rsp;
    uint64_t ss;       /* 0x1B */
};

_Static_assert(sizeof(struct syscall_frame) == 144, "syscall_frame must be 144 bytes");
_Static_assert(offsetof(struct syscall_frame, rax) == 96, "syscall_frame.rax offset mismatch");
_Static_assert(offsetof(struct syscall_frame, rip) == 104, "syscall_frame.rip offset mismatch");
_Static_assert(offsetof(struct syscall_frame, rflags) == 120, "syscall_frame.rflags offset mismatch");
_Static_assert(offsetof(struct syscall_frame, user_rsp) == 128, "syscall_frame.user_rsp offset mismatch");

static void syscall_init(void) {
    /* Enable IA32_EFER.SCE (bit 0) for syscall/sysret. */
    uint64_t efer = rdmsr(MSR_IA32_EFER);
    efer |= 1ULL;
    wrmsr(MSR_IA32_EFER, efer);

    /* STAR[47:32] = 0x0008 -> syscall: CS=0x08, SS=0x10.
     * STAR[63:48] = 0x0010 -> sysretq: SS=(0x10+8)|3=0x1B (UDATA), CS=(0x10+16)|3=0x23 (UCODE64). */
    uint64_t star = (0x0010ULL << 48) | (0x0008ULL << 32);
    wrmsr(MSR_IA32_STAR, star);

    wrmsr(MSR_IA32_LSTAR, (uint64_t)(uintptr_t)syscall_entry);

    /* Clear TF(8), IF(9), DF(10), and AC(18) atomically on syscall entry. */
    uint64_t fmask = (1ULL << 8) | (1ULL << 9) | (1ULL << 10) | (1ULL << 18);
    wrmsr(MSR_IA32_FMASK, fmask);

    serial_printf("[DimonOS] Syscall ABI v%u active (EFER.SCE=1, STAR=0x%llX, LSTAR=%p, FMASK=0x%llX)\n",
                  DIMON_SYSCALL_ABI_VERSION,
                  (unsigned long long)star,
                  (void *)(uintptr_t)syscall_entry,
                  (unsigned long long)fmask);
}

/* Must be called with interrupts disabled (cli). */
static void user_kill_current_locked(int64_t exit_code) {
    Thread *cur = cur_thread();
    if (!cur || !cur->is_user) {
        serial_puts("[PANIC] user_kill_current_locked called on non-user thread!\nSystem halted.\n");
        for (;;) { cli(); hlt(); }
    }
    cur->exit_code = exit_code;
    atomic_store_release(&cur->state, TH_ZOMBIE);
    atomic_fetch_add_acq_rel(&g_zombie_count, 1);
    vmm_as_switch(vmm_kernel_as());
    schedule_locked(1);
    for (;;) {
        cli();
        hlt();
    }
}

void user_iretq_fault_c_handler(void) {
    cli();
    serial_printf("[USER] Process pid=%d (%s) killed: non-canonical syscall return RIP (CVE-2012-0217 iretq #GP)\n",
                  thread_current_pid(), thread_current_name());
    user_kill_current_locked(-13);
}

/* Called from boot.S IRQ/exception exit paths right before returning to Ring 3.
 * Kernel %gs is active (swapgs has not returned to user GS yet). */
void user_check_pending_kill_on_iret(void) {
    Thread *cur = cur_thread();
    if (cur && cur->is_user && atomic_load_acquire(&cur->kill_pending)) {
        cli();
        atomic_fetch_add_acq_rel(&g_user_deferred_kills_executed, 1ULL);
        serial_printf("[USER] Process pid=%d (%s) terminated on interrupt return (deferred kill, code=%lld)\n",
                      cur->pid, cur->name, (long long)cur->kill_code);
        user_kill_current_locked(cur->kill_code);
    }
}

static int find_free_user_va_range(VmmAddressSpace *as, uint64_t start_hint,
                                   uint64_t len, uint64_t *out_base) {
    uint64_t start = start_hint;
    if (start < USER_MMAP_BASE || start >= USER_MMAP_END || (start & (PAGE_SIZE - 1ULL)) != 0) {
        start = USER_MMAP_BASE;
    }
    uint64_t pages_needed = len / PAGE_SIZE;
    for (int pass = 0; pass < 2; pass++) {
        uint64_t cur = (pass == 0) ? start : USER_MMAP_BASE;
        uint64_t lim = (pass == 0) ? USER_MMAP_END : start;
        if (lim <= cur || lim - cur < len) continue;
        while (cur <= lim - len) {
            uint64_t conflict = 0;
            for (uint64_t i = 0; i < pages_needed; i++) {
                if (vmm_as_query_pte(as, (uintptr_t)(cur + i * PAGE_SIZE)) != 0) {
                    conflict = cur + (i + 1ULL) * PAGE_SIZE;
                    break;
                }
            }
            if (conflict == 0) {
                *out_base = cur;
                return 0;
            }
            if (conflict <= cur) break;
            cur = conflict;
        }
    }
    return -1;
}

static int64_t sys_debug_write(uint64_t ubuf, uint64_t len) {
    if (len == 0) return 0;
    if (len > DIMON_DEBUG_WRITE_MAX) return -DIMON_EINVAL;

    char kbuf[DIMON_DEBUG_WRITE_MAX + 1];
    if (copy_from_user(kbuf, (const void *)(uintptr_t)ubuf, (size_t)len) != 0) {
        return -DIMON_EFAULT;
    }
    for (size_t i = 0; i < (size_t)len; i++) {
        uint8_t c = (uint8_t)kbuf[i];
        if ((c < 0x20u && c != '\n' && c != '\r' && c != '\t') || c >= 0x7Fu) {
            kbuf[i] = '.';
        }
    }
    kbuf[len] = '\0';
    serial_puts(kbuf);
    return (int64_t)len;
}

static int64_t sys_mem_map_anon(uint64_t hint, uint64_t len, uint64_t prot) {
    Thread *cur = cur_thread();
    if (!cur || !cur->is_user || !cur->as) return -DIMON_EPERM;
    if (len == 0 || (len & (PAGE_SIZE - 1ULL)) != 0 || len > DIMON_MMAP_MAX_BYTES) {
        return -DIMON_EINVAL;
    }
    if ((prot & ~DIMON_PROT_ALL) != 0 || !(prot & DIMON_PROT_READ)) {
        return -DIMON_EINVAL;
    }
    /* Strict W^X: reject writable + executable anonymous mappings. */
    if ((prot & DIMON_PROT_WRITE) && (prot & DIMON_PROT_EXEC)) {
        return -DIMON_EACCES;
    }

    VmmAddressSpace *as = cur->as;
    uint64_t pages = len / PAGE_SIZE;
    uint64_t limit = cur->max_pages ? cur->max_pages : g_proc_max_pages;
    /* Enforce per-process page limit and global user physical page budget. */
    if (pages > limit || cur->budget_pages > limit - pages) {
        return -DIMON_ENOMEM;
    }
    if (mm_user_budget_reserve(pages) != 0) {
        return -DIMON_ENOMEM;
    }
    uint64_t base = 0;

    if (hint != 0) {
        if ((hint & (PAGE_SIZE - 1ULL)) != 0) {
            mm_user_budget_release(pages);
            return -DIMON_EINVAL;
        }
        if (hint < USER_MMAP_BASE || hint >= USER_MMAP_END || len > USER_MMAP_END - hint) {
            mm_user_budget_release(pages);
            return -DIMON_EINVAL;
        }
        for (uint64_t i = 0; i < pages; i++) {
            if (vmm_as_query_pte(as, (uintptr_t)(hint + i * PAGE_SIZE)) != 0) {
                mm_user_budget_release(pages);
                return -DIMON_EEXIST;
            }
        }
        base = hint;
    } else {
        if (find_free_user_va_range(as, cur->mmap_next, len, &base) != 0) {
            mm_user_budget_release(pages);
            return -DIMON_ENOMEM;
        }
    }

    uint64_t pte_flags = PTE_OWNED;
    if (prot & DIMON_PROT_WRITE) pte_flags |= PTE_WRITABLE;
    if (!(prot & DIMON_PROT_EXEC)) pte_flags |= PTE_NX;

    uint64_t mapped = 0;
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t pa = pmm_alloc_frame();
        if (!pa) goto oom;
        void *hh = vmm_phys_to_hhdm(pa);
        if (!hh) {
            pmm_free_frame(pa);
            goto oom;
        }
        memset(hh, 0, PAGE_SIZE);
        if (vmm_as_map_user_page(as, (uintptr_t)(base + i * PAGE_SIZE), pa, pte_flags) != 0) {
            pmm_free_frame(pa);
            goto oom;
        }
        mapped++;
    }

    cur->budget_pages += pages;
    if (hint == 0) {
        uint64_t next = base + len;
        cur->mmap_next = (next >= USER_MMAP_END || next < USER_MMAP_BASE) ? USER_MMAP_BASE : next;
    }
    return (int64_t)base;

oom:
    for (uint64_t i = 0; i < mapped; i++) {
        uint64_t pa = 0;
        if (vmm_as_unmap_user_page(as, (uintptr_t)(base + i * PAGE_SIZE), &pa) == 0 && pa != 0) {
            pmm_free_frame(pa);
        }
    }
    mm_user_budget_release(pages);
    return -DIMON_ENOMEM;
}

static int64_t sys_mem_unmap(uint64_t addr, uint64_t len) {
    Thread *cur = cur_thread();
    if (!cur || !cur->is_user || !cur->as) return -DIMON_EPERM;
    if (len == 0 || (addr & (PAGE_SIZE - 1ULL)) != 0 || (len & (PAGE_SIZE - 1ULL)) != 0 ||
        len > DIMON_MMAP_MAX_BYTES) {
        return -DIMON_EINVAL;
    }
    if (addr < USER_MMAP_BASE || addr >= USER_MMAP_END || len > USER_MMAP_END - addr) {
        return -DIMON_EINVAL;
    }

    VmmAddressSpace *as = cur->as;
    uint64_t pages = len / PAGE_SIZE;

    /* Pre-verify entire range is mapped and owned before modifying any PTE. */
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t pte = vmm_as_query_pte(as, (uintptr_t)(addr + i * PAGE_SIZE));
        if (!(pte & PTE_PRESENT) || !(pte & PTE_USER) || !(pte & PTE_OWNED)) {
            return -DIMON_EINVAL;
        }
    }
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t pa = 0;
        if (vmm_as_unmap_user_page(as, (uintptr_t)(addr + i * PAGE_SIZE), &pa) == 0 && pa != 0) {
            pmm_free_frame(pa);
        }
    }
    if (cur->budget_pages >= pages) cur->budget_pages -= pages;
    else cur->budget_pages = 0;
    mm_user_budget_release(pages);
    return 0;
}

static int copy_string_from_user(char *dst, size_t max_len, uint64_t user_src) {
    if (!dst || max_len == 0) return -DIMON_EINVAL;
    if (user_src < USER_VA_MIN || user_src >= USER_VA_MAX) return -DIMON_EFAULT;

    size_t copied = 0;
    while (copied < max_len) {
        uint64_t cur = user_src + copied;
        if (cur < user_src || cur >= USER_VA_MAX) return -DIMON_EFAULT;
        size_t page_rem = (size_t)(PAGE_SIZE - (cur & (PAGE_SIZE - 1ULL)));
        size_t want = max_len - copied;
        if (want > page_rem) want = page_rem;
        if (want > (size_t)(USER_VA_MAX - cur)) want = (size_t)(USER_VA_MAX - cur);
        if (want == 0) return -DIMON_EFAULT;

        if (copy_from_user(dst + copied, (const void *)(uintptr_t)cur, want) != 0) {
            return -DIMON_EFAULT;
        }
        for (size_t i = 0; i < want; i++) {
            if (dst[copied + i] == '\0') {
                return 0;
            }
        }
        copied += want;
    }
    return -DIMON_ENAMETOOLONG;
}

static int validate_spawn_path(const char *path) {
    if (!path || path[0] != '/' || path[1] == '\0') return -DIMON_EINVAL;
    for (size_t i = 0; path[i] != '\0'; i++) {
        uint8_t c = (uint8_t)path[i];
        if (c < 0x20u || c >= 0x7Fu) return -DIMON_EINVAL;
        if (path[i] == '.' && path[i + 1] == '.') return -DIMON_EINVAL;
    }
    return 0;
}

static const char *path_basename(const char *path) {
    const char *base = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' && p[1] != '\0') base = p + 1;
    }
    return base;
}

/* First step toward capability-based execution: user-mode DIMON_SYS_SPAWN is
 * restricted to an allowlist of executable directories (default: direct files in /BIN/). */
static int is_spawn_dir_allowed(const char *path) {
    if (!path) return -DIMON_EACCES;
    if (path[0] != '/') return -DIMON_EACCES;
    if ((path[1] != 'B' && path[1] != 'b') ||
        (path[2] != 'I' && path[2] != 'i') ||
        (path[3] != 'N' && path[3] != 'n') ||
        path[4] != '/') {
        return -DIMON_EACCES;
    }
    if (path[5] == '\0') return -DIMON_EACCES;
    /* Disallow nested subdirectories or double slashes inside /BIN/. */
    for (size_t i = 5; path[i] != '\0'; i++) {
        if (path[i] == '/') return -DIMON_EACCES;
    }
    return 0;
}

static int resolve_spawn_max_pages(uint64_t req_max_pages, int from_user, uint64_t *out_max) {
    if (req_max_pages > DIMON_PROC_HARD_MAX_PAGES) {
        return -DIMON_EINVAL;
    }
    Thread *cur = cur_thread();
    uint64_t parent_limit = g_proc_max_pages;
    if (from_user && cur && cur->is_user && cur->max_pages > 0) {
        parent_limit = cur->max_pages;
        if (req_max_pages > parent_limit) {
            /* A child process cannot raise a descendant's memory limit above its own. */
            return -DIMON_EPERM;
        }
    }
    if (req_max_pages == 0) {
        uint64_t def = g_proc_max_pages;
        *out_max = (from_user && def > parent_limit) ? parent_limit : def;
    } else {
        *out_max = req_max_pages;
    }
    return 0;
}

static int process_spawn_elf_fs_internal(const char *path, uint64_t max_pages, int enforce_allowlist);

static int64_t sys_spawn(uint64_t user_path, uint64_t req_max_pages) {
    char kpath[DIMON_SPAWN_PATH_MAX];
    int crc = copy_string_from_user(kpath, sizeof(kpath), user_path);
    if (crc != 0) return (int64_t)crc;
    return (int64_t)process_spawn_elf_fs_internal(kpath, req_max_pages, 1);
}

/* E.3: User-mode affinity narrowing syscall — a process may ONLY narrow its own
 * affinity mask to a non-empty subset of both its current mask and online CPUs. */
static int64_t sys_set_affinity(uint64_t new_mask) {
    Thread *cur = cur_thread();
    if (!cur || !cur->is_user) return -DIMON_EPERM;
    if (new_mask == 0ULL) return -DIMON_EINVAL;
    uint64_t old_mask = atomic_load_acquire(&cur->affinity_mask);
    if ((new_mask & ~old_mask) != 0ULL) {
        return -DIMON_EPERM;
    }
    uint64_t online = smp_online_mask();
    if ((new_mask & online) == 0ULL) {
        return -DIMON_EINVAL;
    }
    return (int64_t)thread_set_affinity(cur->pid, new_mask);
}

#ifdef DIMON_SELFTEST
static uint64_t g_selftest_get_aff_or_mask = 0ULL;
#endif

static int64_t sys_get_affinity(uint64_t user_out_mask) {
    Thread *cur = cur_thread();
    if (!cur || !cur->is_user) return -DIMON_EPERM;
    uint64_t mask = thread_get_affinity(cur->pid);
#ifdef DIMON_SELFTEST
    mask |= atomic_load_acquire(&g_selftest_get_aff_or_mask);
#endif
    int rc = copy_to_user((void *)(uintptr_t)user_out_mask, &mask, sizeof(mask));
    return (rc == 0) ? 0 : (int64_t)rc;
}

static int64_t sys_get_cpu(void) {
    CpuLocal *cpu = this_cpu();
    return cpu ? (int64_t)cpu->cpu_index : 0;
}

void syscall_c_dispatch(struct syscall_frame *f) {
    Thread *cur = cur_thread();
    if (!f || !cur || !cur->is_user) {
        if (f) f->rax = (uint64_t)(int64_t)(-DIMON_EPERM);
        return;
    }

    atomic_store_release(&cur->in_syscall, 1);
    int64_t ret = -DIMON_ENOSYS;
    switch (f->rax) {
    case DIMON_SYS_EXIT: {
        int64_t code = (int64_t)f->rdi;
        atomic_store_release(&cur->in_syscall, 0);
        serial_printf("[USER] Process pid=%d (%s) exited (code=%lld)\n",
                      cur->pid, cur->name, (long long)code);
        cli();
        user_kill_current_locked(code);
        break;
    }
    case DIMON_SYS_DEBUG_WRITE:
        ret = sys_debug_write(f->rdi, f->rsi);
        break;
    case DIMON_SYS_YIELD:
        thread_yield();
        ret = 0;
        break;
    case DIMON_SYS_GET_PID:
        ret = (int64_t)cur->pid;
        break;
    case DIMON_SYS_MEM_MAP_ANON:
        ret = sys_mem_map_anon(f->rdi, f->rsi, f->rdx);
        break;
    case DIMON_SYS_MEM_UNMAP:
        ret = sys_mem_unmap(f->rdi, f->rsi);
        break;
    case DIMON_SYS_SPAWN:
        ret = sys_spawn(f->rdi, f->rsi);
        break;
    case DIMON_SYS_SET_AFFINITY:
        ret = sys_set_affinity(f->rdi);
        break;
    case DIMON_SYS_GET_AFFINITY:
        ret = sys_get_affinity(f->rdi);
        break;
    case DIMON_SYS_GET_CPU:
        ret = sys_get_cpu();
        break;
    default:
        ret = -DIMON_ENOSYS;
        break;
    }

    f->rax = (uint64_t)ret;
    cli();
    atomic_store_release(&cur->in_syscall, 0);
    /* Deferred kill boundary (with IF=0 closed against races before sysretq/iretq). */
    if (atomic_load_acquire(&cur->kill_pending)) {
        atomic_fetch_add_acq_rel(&g_user_deferred_kills_executed, 1ULL);
        serial_printf("[USER] Process pid=%d (%s) terminated on syscall exit (deferred kill, code=%lld)\n",
                      cur->pid, cur->name, (long long)cur->kill_code);
        user_kill_current_locked(cur->kill_code);
    }
}

static void user_thread_trampoline(void) {
    sched_post_switch_cleanup();
    Thread *cur = cur_thread();
    uint64_t entry = cur->user_entry;
    uint64_t ursp  = cur->user_rsp;
    enter_usermode_trampoline(entry, ursp);
}

static int process_spawn_elf_buf_internal(const char *name, const char *argv0,
                                          const uint8_t *buf, size_t len, uint64_t req_max_pages,
                                          uintptr_t extra_uva, uint64_t extra_pa, uint64_t extra_flags) {
    if (g_require_smep_smap && (!g_cpu_smep || !g_cpu_smap)) {
        serial_printf("[SEC] Refusing to start user process '%s': require_smep_smap=1 set but SMEP=%s SMAP=%s\n",
                      name ? name : "user",
                      g_cpu_smep ? "ON" : "OFF",
                      g_cpu_smap ? "ON" : "OFF");
        return -DIMON_EPERM;
    }
    if (!buf || len < 64u || len > ELF_MAX_FILE_SIZE) {
        return -DIMON_ENOEXEC;
    }

    Thread *cur_caller = cur_thread();
    int from_user = (cur_caller && cur_caller->is_user) ? 1 : 0;
    uint64_t eff_max_pages = 0;
    int mrc = resolve_spawn_max_pages(req_max_pages, from_user, &eff_max_pages);
    if (mrc != 0) return mrc;

    reap_zombies_locked();

    /* Short critical section #1: enforce per-parent child limit and global user
     * process limit, and reserve a TH_SPAWNING slot before enabling interrupts. */
    uintptr_t flags = spin_lock_irqsave(&g_proc_lock);

    Thread *parent = from_user ? cur_caller : NULL;
    uint64_t child_aff = parent ? atomic_load_acquire(&parent->affinity_mask) : smp_online_mask();
    if (child_aff == 0ULL) child_aff = smp_online_mask();
    if (child_aff == 0ULL) child_aff = 1ULL;
    if (parent && parent->live_children >= DIMON_PROC_MAX_CHILDREN) {
        spin_unlock_irqrestore(&g_proc_lock, flags);
        return -DIMON_EAGAIN;
    }
    if (g_user_proc_count >= DIMON_MAX_USER_PROCS) {
        spin_unlock_irqrestore(&g_proc_lock, flags);
        return -DIMON_EAGAIN;
    }

    int slot = -1;
    for (int i = 1; i < MAX_THREADS; i++) {
        if (g_threads[i].state == TH_FREE) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        spin_unlock_irqrestore(&g_proc_lock, flags);
        return -DIMON_EAGAIN;
    }

    Thread *t = &g_threads[slot];
    memset(t, 0, sizeof(*t));
    t->pid = slot;
    t->state = TH_SPAWNING;
    t->is_user = 1;
    t->gen = ++g_next_proc_gen;
    t->parent_pid = parent ? parent->pid : -1;
    t->parent_gen = parent ? parent->gen : 0;
    t->max_pages = eff_max_pages;
    if (parent) parent->live_children++;
    g_user_proc_count++;
    spin_unlock_irqrestore(&g_proc_lock, flags);

    /* Heavy work runs with interrupts ENABLED: address space creation, ELF parsing,
     * validation, frame allocation, copying, relocations, stack setup, FPU save area,
     * and kernel stack. */
    VmmAddressSpace as_tmp;
    memset(&as_tmp, 0, sizeof(as_tmp));
    uint64_t entry_va = 0;
    uint64_t user_rsp = 0;
    uint64_t mapped_pages = 0;
    uint64_t fpu_phys = 0;
    void    *fpu_state = NULL;
    int      fpu_budget_reserved = 0;
    uintptr_t *stk = NULL;
    int rc = 0;

    /* Reserve 1 page of eff_max_pages for the per-process 64-byte-aligned FPU save buffer. */
    if (eff_max_pages < 2ULL) {
        rc = -DIMON_ENOMEM;
        goto fail;
    }

    if (vmm_as_create(&as_tmp) != 0) {
        rc = -DIMON_ENOMEM;
        goto fail;
    }

    const char *a0 = (argv0 && argv0[0]) ? argv0 : (name ? name : "user");
    rc = elf64_load_image(&as_tmp, buf, len, a0, eff_max_pages - 1ULL, &entry_va, &user_rsp, &mapped_pages);
    if (rc != 0) {
        goto fail;
    }
    if (extra_uva != 0 && extra_pa != 0) {
        if (vmm_as_map_user_page(&as_tmp, extra_uva, extra_pa, extra_flags) != 0) {
            rc = -DIMON_ENOMEM;
            goto fail;
        }
    }

    /* Allocate and initialize per-process FPU/SSE/AVX save buffer (1 frame, counted in budgets). */
    if (mm_user_budget_reserve(1ULL) != 0) {
        rc = -DIMON_ENOMEM;
        goto fail;
    }
    fpu_budget_reserved = 1;
    fpu_phys = pmm_alloc_frame();
    fpu_state = fpu_phys ? vmm_phys_to_hhdm(fpu_phys) : NULL;
    if (!fpu_phys || !fpu_state) {
        rc = -DIMON_ENOMEM;
        goto fail;
    }
    fpu_init_buffer(fpu_state);

    stk = (uintptr_t *)vmm_alloc_thread_stack(slot, TH_STACK_BYTES);
    if (!stk) {
        rc = -DIMON_ENOMEM;
        goto fail;
    }

    /* Short critical section #2: publish fully initialized process as TH_READY. */
    uintptr_t stack_top = (uintptr_t)(stk + TH_STACK_WORDS) & ~(uintptr_t)15u;
    struct thread_ctx *ctx = (struct thread_ctx *)(stack_top - sizeof(struct thread_ctx));
    memset(ctx, 0, sizeof(*ctx));
    ctx->rip = (uint64_t)(uintptr_t)user_thread_trampoline;

    /* Randomize initial mmap base per process (28 bits of page-aligned entropy). */
    const uint64_t mmap_mask = (1ULL << USER_MMAP_ASLR_BITS) - 1ULL;
    uint64_t mmap_init = USER_MMAP_BASE + ((arch_random_u64() & mmap_mask) * PAGE_SIZE);

    flags = spin_lock_irqsave(&g_proc_lock);
    t->as_storage = as_tmp;
    spin_lock_init(&t->as_storage.lock, LOCK_RANK_VMM_AS, 0u, "vmm_as");
    t->as = &t->as_storage;
    t->stack = stk;
    t->kstack_top = (uint64_t)stack_top;
    t->user_entry = entry_va;
    t->user_rsp = user_rsp;
    t->mmap_next = mmap_init;
    t->fpu_phys = fpu_phys;
    t->fpu_state = fpu_state;
    t->budget_pages = mapped_pages + 1ULL;
    t->is_idle = 0;
    t->on_cpu = 0;
    t->last_cpu = 0u;
    t->affinity_mask = child_aff;
    t->migrations = 0ULL;
    t->rsp = (uintptr_t *)ctx;
    snprintf(t->name, sizeof(t->name), "%s", name ? name : "user");
    atomic_store_release(&t->state, TH_READY);
    int pid = t->pid;
    spin_unlock_irqrestore(&g_proc_lock, flags);

    sched_enqueue_thread(t, 1);
    return pid;

fail:
    if (fpu_phys != 0) {
        if (fpu_state) memset(fpu_state, 0, PAGE_SIZE);
        pmm_free_frame(fpu_phys);
    }
    if (fpu_budget_reserved) mm_user_budget_release(1ULL);
    if (mapped_pages > 0) mm_user_budget_release(mapped_pages);
    if (as_tmp.pml4_phys != 0) vmm_as_destroy(&as_tmp);
    if (stk) vmm_free_thread_stack(slot);

    flags = spin_lock_irqsave(&g_proc_lock);
    if (t->parent_pid > 0 && t->parent_pid < MAX_THREADS) {
        Thread *par = &g_threads[t->parent_pid];
        if (par->state != TH_FREE && par->gen == t->parent_gen && par->live_children > 0) {
            par->live_children--;
        }
    }
    if (g_user_proc_count > 0) g_user_proc_count--;
    memset(t, 0, sizeof(*t));
    t->pid = -1;
    t->state = TH_FREE;
    spin_unlock_irqrestore(&g_proc_lock, flags);
    return rc;
}

int process_spawn_elf_buf(const char *name, const char *argv0,
                          const uint8_t *buf, size_t len, uint64_t req_max_pages) {
    return process_spawn_elf_buf_internal(name, argv0, buf, len, req_max_pages, 0, 0, 0);
}

static int process_spawn_elf_fs_ex(const char *path, uint64_t req_max_pages, int enforce_allowlist,
                                   uintptr_t extra_uva, uint64_t extra_pa, uint64_t extra_flags) {
    if (g_require_smep_smap && (!g_cpu_smep || !g_cpu_smap)) {
        serial_printf("[SEC] Refusing to start user process '%s': require_smep_smap=1 set but SMEP=%s SMAP=%s\n",
                      path ? path : "user",
                      g_cpu_smep ? "ON" : "OFF",
                      g_cpu_smap ? "ON" : "OFF");
        return -DIMON_EPERM;
    }
    int vrc = validate_spawn_path(path);
    if (vrc != 0) return vrc;
    if (enforce_allowlist) {
        int arc = is_spawn_dir_allowed(path);
        if (arc != 0) return arc;
    }

    Thread *cur_caller = cur_thread();
    int from_user = (cur_caller && cur_caller->is_user) ? 1 : 0;
    uint64_t eff_max_pages = 0;
    int mrc = resolve_spawn_max_pages(req_max_pages, from_user, &eff_max_pages);
    if (mrc != 0) return mrc;

    /* Read the executable from FAT16 with interrupts ENABLED (serialized inside dimonfs). */
    if (!g_root_disk) {
        return -DIMON_ENOENT;
    }

    Dimon64DirEnt ent;
    memset(&ent, 0, sizeof(ent));
    int drc = dimonfs_stat(g_root_disk, path, &ent);
    if (drc != DFS_OK) {
        if (drc == DFS_ERR_NODISK || drc == DFS_ERR_NOT_FOUND) return -DIMON_ENOENT;
        if (drc == DFS_ERR_IS_DIR) return -DIMON_EACCES;
        return -DIMON_EINVAL;
    }
    if (ent.attributes & 0x10u) {
        return -DIMON_EACCES;
    }
    if (ent.size < 64u || ent.size > ELF_MAX_FILE_SIZE) {
        return -DIMON_ENOEXEC;
    }

    uint8_t *buf = (uint8_t *)kmalloc(ent.size);
    if (!buf) {
        return -DIMON_ENOMEM;
    }

    uint32_t actual_size = 0;
    int rrc = dimonfs_read(g_root_disk, path, 0, buf, ent.size, &actual_size);

    if (rrc < 0 || (uint32_t)rrc != ent.size || actual_size != ent.size) {
        kfree(buf);
        return -DIMON_ENOEXEC;
    }

    int pid_or_err = process_spawn_elf_buf_internal(path_basename(path), path, buf, (size_t)actual_size,
                                                    eff_max_pages, extra_uva, extra_pa, extra_flags);
    kfree(buf);
    return pid_or_err;
}

static int process_spawn_elf_fs_internal(const char *path, uint64_t req_max_pages, int enforce_allowlist) {
    return process_spawn_elf_fs_ex(path, req_max_pages, enforce_allowlist, 0, 0, 0);
}

int process_spawn_elf_fs(const char *path, uint64_t max_pages) {
    return process_spawn_elf_fs_internal(path, max_pages, 1);
}

/* Test background worker: advances a 1 Hz uptime counter to prove preemption. */
static void worker_uptime_fn(void) {
    uint32_t last = 0;
    for (;;) {
        uint32_t now = kernel_get_ticks_ms();
        if (now - last >= 1000u) {
            last = now;
            atomic_fetch_add_relaxed(&g_uptime_secs, 1u);
        }
        /* Sleep until the next 1 kHz timer tick instead of busy-spinning an AP
         * at 100% TCG CPU when this is the sole runnable thread on its CPU. */
        hlt();
        thread_yield();
    }
}

#ifdef DIMON_SELFTEST
static int g_test_oneshot_ran = 0;
static int g_test_abi_ok = 0;
static void test_oneshot_thread_fn(void) {
    serial_puts("[TEST] oneshot thread running, verifying SysV ABI...\n");
    int ok = sysv_abi_check_yield();
    atomic_store_release(&g_test_abi_ok, ok);
    serial_printf("[TEST] SysV ABI check: ok=%d\n", ok);
    atomic_store_release(&g_test_oneshot_ran, 1);
}
#endif

void thread_start_workers(void) {
#ifdef DIMON_SELFTEST
    if (cmdline_has_token("test=thread_exit")) {
        /* Test returning from a thread when ONLY desktop + oneshot exist
         * (drops to 1 runnable thread on exit, exercising bug #4). */
        atomic_store_release(&g_test_oneshot_ran, 0);
        int pid = thread_create("oneshot", test_oneshot_thread_fn);
        serial_printf("[TEST] thread_exit spawned pid=%d (count=%d)\n", pid, thread_count());
        uint32_t start = kernel_get_ticks_ms();
        while (!atomic_load_acquire(&g_test_oneshot_ran) && (kernel_get_ticks_ms() - start) < 2000u) {
            thread_yield();
        }
        /* Yield once more to guarantee zombie reaping completes. */
        thread_yield();
        int cnt_after = thread_count();
        int pid2 = thread_create("oneshot2", test_oneshot_thread_fn);
        atomic_store_release(&g_test_oneshot_ran, 0);
        start = kernel_get_ticks_ms();
        while (!atomic_load_acquire(&g_test_oneshot_ran) && (kernel_get_ticks_ms() - start) < 2000u) {
            thread_yield();
        }
        thread_yield();
        int cnt_final = thread_count();
        serial_printf("[TEST] thread_exit PASS: pid1=%d count_after=%d pid2=%d count_final=%d\n",
                      pid, cnt_after, pid2, cnt_final);
    }
#endif
    thread_create("uptime", worker_uptime_fn);
}

/* --- PS/2 Keyboard & Mouse Input Queues (protected by g_input_lock) --- */
static SpinLock g_input_lock = SPINLOCK_INIT_RANK(LOCK_RANK_INPUT, "input");
#define KBD_QUEUE_SIZE 128
static uint16_t g_kbd_queue[KBD_QUEUE_SIZE];
static uint8_t g_kbd_mod_queue[KBD_QUEUE_SIZE];
static int g_kbd_head = 0;
static int g_kbd_tail = 0;

static int g_shift_down = 0;
static int g_ctrl_down = 0;
static int g_alt_down = 0;

static void kbd_push(uint16_t key) {
    int next = (g_kbd_tail + 1) % KBD_QUEUE_SIZE;
    if (next != g_kbd_head) {
        g_kbd_queue[g_kbd_tail] = key;
        g_kbd_mod_queue[g_kbd_tail] = (g_shift_down ? KEYMOD_SHIFT : 0) |
            (g_ctrl_down ? KEYMOD_CTRL : 0) | (g_alt_down ? KEYMOD_ALT : 0);
        g_kbd_tail = next;
    }
}

static const uint8_t kbd_map_normal[128] = {
    0,   27,  '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', 8,   9,
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', 13,  0,   'a', 's',
    'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`', 0,   '\\','z', 'x', 'c', 'v',
    'b', 'n', 'm', ',', '.', '/', 0,   '*', 0,   ' ', 0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   '7', '8', '9', '-', '4', '5', '6', '+', '1',
    '2', '3', '0', '.', 0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0
};

static const uint8_t kbd_map_shift[128] = {
    0,   27,  '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', 8,   9,
    'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', 13,  0,   'A', 'S',
    'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~', 0,   '|', 'Z', 'X', 'C', 'V',
    'B', 'N', 'M', '<', '>', '?', 0,   '*', 0,   ' ', 0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   '7', '8', '9', '-', '4', '5', '6', '+', '1',
    '2', '3', '0', '.', 0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0
};

static int g_extended_prefix = 0;

void irq1_c_handler(void) {
    irq_enter();
    atomic_fetch_add_relaxed(&g_kbd_irq_count, 1ULL);
    if ((inb(0x64) & 0x01u) == 0u) {
        irq_eoi(1u);
        irq_exit();
        return;
    }
    uint8_t sc = inb(0x60);

    uintptr_t ifl = spin_lock_irqsave(&g_input_lock);
    if (sc == 0xE0) {
        g_extended_prefix = 1;
        spin_unlock_irqrestore(&g_input_lock, ifl);
        irq_eoi(1u);
        irq_exit();
        return;
    }

    if (g_extended_prefix) {
        g_extended_prefix = 0;
        if ((sc & 0x7f) == 0x38) g_alt_down = (sc & 0x80) == 0;
        else if ((sc & 0x7f) == 0x1d) g_ctrl_down = (sc & 0x80) == 0;
        else if ((sc & 0x80) == 0) {
            if (sc == 0x48)      kbd_push(KEY_UP);
            else if (sc == 0x50) kbd_push(KEY_DOWN);
            else if (sc == 0x4B) kbd_push(KEY_LEFT);
            else if (sc == 0x4D) kbd_push(KEY_RIGHT);
            else if (sc == 0x47) kbd_push(KEY_HOME);
            else if (sc == 0x4F) kbd_push(KEY_END);
            else if (sc == 0x53) kbd_push(KEY_DELETE);
            else if (sc == 0x49) kbd_push(KEY_PGUP);
            else if (sc == 0x51) kbd_push(KEY_PGDN);
            else if (sc == 0x1C) kbd_push(13);  /* Keypad Enter */
            else if (sc == 0x35) kbd_push('/'); /* Keypad Slash */
        }
        spin_unlock_irqrestore(&g_input_lock, ifl);
        irq_eoi(1u);
        irq_exit();
        return;
    }

    if (sc == 0x2A || sc == 0x36) {
        g_shift_down = 1;
    } else if (sc == 0xAA || sc == 0xB6) {
        g_shift_down = 0;
    } else if ((sc & 0x7f) == 0x1D) {
        g_ctrl_down = (sc & 0x80) == 0;
    } else if ((sc & 0x7f) == 0x38) {
        g_alt_down = (sc & 0x80) == 0;
    } else if ((sc & 0x80) == 0) {
        /* Key press */
        if (sc >= 0x3B && sc <= 0x44) {
            /* F1..F10 -> KEY_F1 (260) .. KEY_F10 (269) */
            kbd_push((uint16_t)(KEY_F1 + (sc - 0x3B)));
        } else if (sc < 128) {
            uint8_t ch = g_shift_down ? kbd_map_shift[sc] : kbd_map_normal[sc];
            if (ch != 0) kbd_push((uint16_t)ch);
        }
    }
    spin_unlock_irqrestore(&g_input_lock, ifl);

    irq_eoi(1u);
    irq_exit();
}

/* --- PS/2 Mouse Driver (800x600 Scaled with Buttons + Wheel) --- */
#define MOUSE_QUEUE_SIZE 128
struct mouse_event {
    uint8_t  type;   /* EVT_MOUSE_CLICK / EVT_MOUSE_MOVE / EVT_MOUSE_RELEASE */
    uint16_t x;      /* 0..799 */
    uint16_t y;      /* 0..599 */
    uint8_t  button; /* 1=left, 2=right, 3=middle, 0=none */
};

static struct mouse_event g_mouse_queue[MOUSE_QUEUE_SIZE];
static int g_mouse_head = 0;
static int g_mouse_tail = 0;

static int g_mouse_x = DIMON64_LFB_WIDTH / 2;
static int g_mouse_y = DIMON64_LFB_HEIGHT / 2;
static uint8_t g_mouse_last_btn = 0;
static uint8_t g_mouse_cycle = 0;
static uint8_t g_mouse_bytes[4];
static uint8_t g_mouse_has_wheel = 0; /* IntelliMouse 4-byte packets */
static uint8_t g_mouse_packet_len = 3;

static void mouse_push(uint8_t type, uint16_t x, uint16_t y, uint8_t button) {
    int next = (g_mouse_tail + 1) % MOUSE_QUEUE_SIZE;
    if (next != g_mouse_head) {
        g_mouse_queue[g_mouse_tail].type   = type;
        g_mouse_queue[g_mouse_tail].x      = x;
        g_mouse_queue[g_mouse_tail].y      = y;
        g_mouse_queue[g_mouse_tail].button = button;
        g_mouse_tail = next;
    }
}

static int mouse_wait(uint8_t type) {
    uint32_t timeout = 50000;
    if (type == 0) {
        while (timeout--) {
            if ((inb(0x64) & 1) == 1) return 1;
        }
    } else {
        while (timeout--) {
            if ((inb(0x64) & 2) == 0) return 1;
        }
    }
    return 0;
}

static void mouse_write(uint8_t val) {
    if (!mouse_wait(1)) return;
    outb(0x64, 0xD4);
    if (!mouse_wait(1)) return;
    outb(0x60, val);
}

static uint8_t mouse_read(void) {
    if (!mouse_wait(0)) return 0;
    return inb(0x60);
}

static void mouse_init(void) {
    if (!mouse_wait(1)) return;
    outb(0x64, 0xA8); /* Enable auxiliary device (mouse) */

    if (!mouse_wait(1)) return;
    outb(0x64, 0x20); /* Read controller command byte */
    uint8_t status = mouse_read();
    status |= 0x02;   /* Enable IRQ12 */
    status &= ~0x20;  /* Disable mouse clock inhibit */

    if (!mouse_wait(1)) return;
    outb(0x64, 0x60); /* Write controller command byte */
    if (!mouse_wait(1)) return;
    outb(0x60, status);

    mouse_write(0xF6); /* Set defaults */
    mouse_read();      /* Acknowledge */

    /* IntelliMouse enable: magic sample-rate sequence switches the device
     * into 4-byte packets with a Z scroll-wheel nibble and a 3rd button. */
    mouse_write(0xF3); mouse_read(); mouse_write(200); mouse_read();
    mouse_write(0xF3); mouse_read(); mouse_write(100); mouse_read();
    mouse_write(0xF3); mouse_read(); mouse_write(80);  mouse_read();
    mouse_write(0xF2); mouse_read();
    uint8_t id = mouse_read();
    if (id == 0x03 || id == 0x04) {
        g_mouse_has_wheel = 1;
        g_mouse_packet_len = 4;
    }

    mouse_write(0xF4); /* Enable data reporting */
    mouse_read();      /* Acknowledge */
}

void irq12_c_handler(void) {
    irq_enter();
    atomic_fetch_add_relaxed(&g_mouse_irq_count, 1ULL);
    uint8_t status = inb(0x64);
    if ((status & 0x21u) != 0x21u) {
        irq_eoi(12u);
        irq_exit();
        return;
    }

    uint8_t b = inb(0x60);
    uintptr_t ifl = spin_lock_irqsave(&g_input_lock);
    g_mouse_bytes[g_mouse_cycle++] = b;
    if (g_mouse_cycle < g_mouse_packet_len) {
        spin_unlock_irqrestore(&g_input_lock, ifl);
        irq_eoi(12u);
        irq_exit();
        return;
    }
    g_mouse_cycle = 0;

    /* Byte 0 bit 3 is the sync bit; drop unsynchronized packets. */
    if ((g_mouse_bytes[0] & 0x08) == 0 || (g_mouse_bytes[0] & 0xC0) != 0) {
        spin_unlock_irqrestore(&g_input_lock, ifl);
        irq_eoi(12u);
        irq_exit();
        return;
    }

    int rel_x = (int8_t)g_mouse_bytes[1];
    int rel_y = (int8_t)g_mouse_bytes[2];

    int nx = g_mouse_x + rel_x;
    int ny = g_mouse_y - rel_y; /* PS/2 Y is upward, screen Y is downward */

    if (nx < 0) nx = 0;
    if (nx >= DIMON64_LFB_WIDTH) nx = DIMON64_LFB_WIDTH - 1;
    if (ny < 0) ny = 0;
    if (ny >= DIMON64_LFB_HEIGHT) ny = DIMON64_LFB_HEIGHT - 1;

    uint8_t raw_btns = g_mouse_bytes[0];
    uint8_t left_down   = (raw_btns & 0x01) ? 1 : 0;
    uint8_t right_down  = (raw_btns & 0x02) ? 2 : 0;
    uint8_t middle_down = (raw_btns & 0x04) ? 4 : 0;
    uint8_t cur_btn = (uint8_t)(left_down | right_down | middle_down);
    /* Map bit mask to VMEvent button ids: 1=left, 2=right, 3=middle. */
    uint8_t btn_id = 0;
    if (left_down) btn_id = 1;
    else if (right_down) btn_id = 2;
    else if (middle_down) btn_id = 3;

    /* Scroll wheel (IntelliMouse byte 3 low nibble, signed). */
    if (g_mouse_has_wheel && g_mouse_packet_len == 4) {
        int8_t z = (int8_t)(g_mouse_bytes[3] & 0x0F);
        if (g_mouse_bytes[3] & 0x08) z |= 0xF0; /* sign-extend 4-bit */
        if (z != 0) {
            /* Scroll up -> PageUp, scroll down -> PageDown (desktop scrolling). */
            if (z > 0) kbd_push(KEY_PGUP);
            else kbd_push(KEY_PGDN);
        }
    }

    if (nx != g_mouse_x || ny != g_mouse_y) {
        g_mouse_x = nx;
        g_mouse_y = ny;
        mouse_push(EVT_MOUSE_MOVE, (uint16_t)g_mouse_x, (uint16_t)g_mouse_y, btn_id);
    }

    /* Edge-triggered click/release per button. */
    if (left_down && !(g_mouse_last_btn & 0x01))
        mouse_push(EVT_MOUSE_CLICK, (uint16_t)g_mouse_x, (uint16_t)g_mouse_y, 1);
    if (right_down && !(g_mouse_last_btn & 0x02))
        mouse_push(EVT_MOUSE_CLICK, (uint16_t)g_mouse_x, (uint16_t)g_mouse_y, 2);
    if (middle_down && !(g_mouse_last_btn & 0x04))
        mouse_push(EVT_MOUSE_CLICK, (uint16_t)g_mouse_x, (uint16_t)g_mouse_y, 3);
    if (!left_down && (g_mouse_last_btn & 0x01))
        mouse_push(EVT_MOUSE_RELEASE, (uint16_t)g_mouse_x, (uint16_t)g_mouse_y, 1);
    if (!right_down && (g_mouse_last_btn & 0x02))
        mouse_push(EVT_MOUSE_RELEASE, (uint16_t)g_mouse_x, (uint16_t)g_mouse_y, 2);
    if (!middle_down && (g_mouse_last_btn & 0x04))
        mouse_push(EVT_MOUSE_RELEASE, (uint16_t)g_mouse_x, (uint16_t)g_mouse_y, 3);
    g_mouse_last_btn = cur_btn;
    spin_unlock_irqrestore(&g_input_lock, ifl);

    irq_eoi(12u);
    irq_exit();
}

/* --- 12x19 Arrow Cursor Overlay --- */
static const char *cursor_arrow[19] = {
    "X           ",
    "XX          ",
    "X.X         ",
    "X..X        ",
    "X...X       ",
    "X....X      ",
    "X.....X     ",
    "X......X    ",
    "X.......X   ",
    "X........X  ",
    "X.....XXXXX ",
    "X..X..X     ",
    "X.X X..X    ",
    "XX   X..X   ",
    "X     X..X  ",
    "      X..X  ",
    "       XX   ",
    "            ",
    "            "
};

/* --- Linear Framebuffer 32bpp Blitter (double-buffered present) ---
 * vm->mem is the heap-backed 800x600x32 back buffer. Every present composites
 * the cursor into a RAM shadow, then blits once to the mapped LFB MMIO region. */
static uint32_t g_present[DIMON64_LFB_WIDTH * DIMON64_LFB_HEIGHT]
    __attribute__((aligned(16)));

static void on_baremetal_gui_flush(void *userdata) {
    if (__atomic_load_n(&g_fb_panic_mode, __ATOMIC_ACQUIRE) != 0) return;
    VM *vm = (VM *)userdata;
    if (!vm || !vm->mem || !g_lfb_virt) return;
    __atomic_store_n(&g_fb_flushing, 1, __ATOMIC_RELEASE);

    const uint8_t *src = vm->mem;
    int w = DIMON64_LFB_WIDTH;
    if ((int)g_lfb_width > 0 && (int)g_lfb_width < w) w = (int)g_lfb_width;
    int h = DIMON64_LFB_HEIGHT;
    if ((int)g_lfb_height > 0 && (int)g_lfb_height < h) h = (int)g_lfb_height;

    uint32_t pitch = g_lfb_pitch;
    if (pitch < (uint32_t)(w * 4)) pitch = (uint32_t)(w * 4);

    /* 1. Compose into the RAM present buffer (back -> shadow). */
    for (int y = 0; y < h; y++) {
        memcpy(&g_present[y * DIMON64_LFB_WIDTH],
               src + (size_t)y * (DIMON64_LFB_WIDTH * 4),
               (size_t)w * sizeof(uint32_t));
    }

    /* 2. Overlay the hardware mouse cursor into the shadow buffer. */
    uintptr_t ifl = spin_lock_irqsave(&g_input_lock);
    int mx = g_mouse_x;
    int my = g_mouse_y;
    spin_unlock_irqrestore(&g_input_lock, ifl);
    for (int cy = 0; cy < 19; cy++) {
        int py = my + cy;
        if (py < 0 || py >= h) continue;
        for (int cx = 0; cx < 12; cx++) {
            int px = mx + cx;
            if (px < 0 || px >= w) continue;
            char ch = cursor_arrow[cy][cx];
            if (ch == 'X') {
                g_present[py * DIMON64_LFB_WIDTH + px] = 0xFF000000;
            } else if (ch == '.') {
                g_present[py * DIMON64_LFB_WIDTH + px] = 0xFFFFFFFF;
            }
        }
    }

    /* 3. Single blit of the composed frame to the mapped LFB. */
    uint8_t *dst = (uint8_t *)g_lfb_virt;
    if (g_lfb_bpp == 32 || g_lfb_bpp == 0) {
        if (pitch == (uint32_t)(w * 4)) {
            memcpy(dst, g_present, (size_t)h * (size_t)w * 4);
        } else {
            for (int y = 0; y < h; y++) {
                memcpy(dst + (size_t)y * pitch,
                       &g_present[y * DIMON64_LFB_WIDTH],
                       (size_t)w * 4);
            }
        }
    } else if (g_lfb_bpp == 24) {
        for (int y = 0; y < h; y++) {
            const uint32_t *s = &g_present[y * DIMON64_LFB_WIDTH];
            uint8_t *d = dst + (size_t)y * pitch;
            for (int x = 0; x < w; x++) {
                uint32_t px = s[x];
                d[x * 3 + 0] = (uint8_t)(px & 0xFF);
                d[x * 3 + 1] = (uint8_t)((px >> 8) & 0xFF);
                d[x * 3 + 2] = (uint8_t)((px >> 16) & 0xFF);
            }
        }
    }
    __atomic_store_n(&g_fb_flushing, 0, __ATOMIC_RELEASE);
}

static void on_baremetal_gui_init(void *userdata) {
    on_baremetal_gui_flush(userdata);
}

static int s_cursor_prev_x = -1;
static int s_cursor_prev_y = -1;

static void on_baremetal_gui_poll(void *userdata) {
    nmi_flush_log();
    VM *vm = (VM *)userdata;
    if (!vm) return;

    /* Transfer mouse events under g_input_lock */
    for (;;) {
        uintptr_t ifl = spin_lock_irqsave(&g_input_lock);
        if (g_mouse_head == g_mouse_tail) {
            spin_unlock_irqrestore(&g_input_lock, ifl);
            break;
        }
        struct mouse_event ev = g_mouse_queue[g_mouse_head];
        g_mouse_head = (g_mouse_head + 1) % MOUSE_QUEUE_SIZE;
        spin_unlock_irqrestore(&g_input_lock, ifl);
        vm_event_push_ext(vm, ev.type, ev.x, ev.y, ev.button);
    }

    /* Transfer keyboard events under g_input_lock */
    for (;;) {
        uintptr_t ifl = spin_lock_irqsave(&g_input_lock);
        if (g_kbd_head == g_kbd_tail) {
            spin_unlock_irqrestore(&g_input_lock, ifl);
            break;
        }
        uint16_t key = g_kbd_queue[g_kbd_head];
        uint8_t modifiers = g_kbd_mod_queue[g_kbd_head];
        g_kbd_head = (g_kbd_head + 1) % KBD_QUEUE_SIZE;
        spin_unlock_irqrestore(&g_input_lock, ifl);
        vm_event_push_mod(vm, EVT_KEY, key, 0, 0, modifiers);
    }

    /* Host timer tick at 20 Hz (every 50 ms) */
    static uint32_t last_timer = 0;
    uint32_t now_ms = kernel_get_ticks_ms();
    if (now_ms - last_timer >= 50) {
        last_timer = now_ms;
        vm_event_push(vm, EVT_TIMER, 0, 0);
    }

    /* If mouse position moved, refresh cursor immediately */
    uintptr_t mfl = spin_lock_irqsave(&g_input_lock);
    int cur_mx = g_mouse_x;
    int cur_my = g_mouse_y;
    spin_unlock_irqrestore(&g_input_lock, mfl);
    if (s_cursor_prev_x != cur_mx || s_cursor_prev_y != cur_my || vm->gui_dirty) {
        s_cursor_prev_x = cur_mx;
        s_cursor_prev_y = cur_my;
        on_baremetal_gui_flush(vm);
        vm->gui_dirty = 0;
    }

    /* Atomically check queues under g_input_lock + IF=0 before sti; hlt so no IRQ is missed. */
    uintptr_t hfl = spin_lock_irqsave(&g_input_lock);
    int idle = (vm->event_head == vm->event_tail &&
                g_kbd_head == g_kbd_tail &&
                g_mouse_head == g_mouse_tail);
    spin_unlock(&g_input_lock); /* Drop preempt_count to 0 while keeping IF=0 */
    if (idle) {
        __asm__ volatile("sti\n\thlt" : : : "memory");
    } else {
        irq_restore(hfl);
    }
}

/* --- Persistent writable FAT16 data disk (separate IDE raw image) ---
 * The boot ISO stays read-only. Only the explicitly configured legacy IDE
 * primary-master PIO device is ever considered, and only when sector 0
 * carries a valid DimonOS FAT16 BPB/signature plus the recognizable
 * "DIMONOS FAT" volume label / serial. No write is issued until every check
 * passes; otherwise the desktop falls back to the embedded read-only volume.
 * Sector cache: g_data_disk is dynamically allocated from the paged kernel
 * heap when a validated ATA volume is mounted, keeping kernel .bss small
 * enough to fit below UEFI/OVMF low-RAM ACPI_NVS reservations (0x800000). */
static uint8_t *g_data_disk = NULL;
static uint8_t g_probe_sector[DISK_SECTOR_SIZE] __attribute__((aligned(2)));

static uint16_t st_rd16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t st_rd32(const uint8_t *p) { return (uint32_t)st_rd16(p) | ((uint32_t)st_rd16(p + 2) << 16); }

static int storage_bpb_valid(const uint8_t *b, uint32_t device_sectors, uint32_t *out_total) {
    if (!b || !out_total) return -1;
    if (b[510] != 0x55 || b[511] != 0xAA) return -2;
    if (st_rd16(b + 11) != 512) return -3;
    uint8_t spc = b[13];
    if (!spc || (spc & (spc - 1)) != 0) return -4;
    uint16_t reserved = st_rd16(b + 14);
    uint8_t fats = b[16];
    uint16_t root_entries = st_rd16(b + 17);
    uint16_t spf = st_rd16(b + 22);
    if (!reserved || !fats || !root_entries || !spf) return -5;
    uint32_t total = st_rd16(b + 19);
    if (!total) total = st_rd32(b + 32);
    if (!total || total > device_sectors || total > DISK_MAX_SECTORS) return -6;
    /* Recognizable DimonOS identifier: OEM + FAT16 type + volume label/serial.
     * This prevents mounting an unrelated disk that merely responds to ATA. */
    static const char want_oem[8] = { 'D','I','M','O','N','6','4',' ' };
    static const char want_fs[8] = { 'F','A','T','1','6',' ',' ',' ' };
    static const char want_label[11] = { 'D','I','M','O','N','O','S',' ','F','A','T' };
    for (int i = 0; i < 8; i++) if (b[3 + i] != (uint8_t)want_oem[i]) return -7;
    for (int i = 0; i < 8; i++) if (b[54 + i] != (uint8_t)want_fs[i]) return -8;
    int label_ok = 1;
    for (int i = 0; i < 11; i++) if (b[43 + i] != (uint8_t)want_label[i]) { label_ok = 0; break; }
    uint32_t serial = st_rd32(b + 39);
    if (!label_ok && serial != 0x19980808u) return -9;
    uint64_t root_sectors = ((uint64_t)root_entries * 32ULL + 511ULL) / 512ULL;
    uint64_t root_lba = (uint64_t)reserved + (uint64_t)fats * (uint64_t)spf;
    uint64_t data_lba = root_lba + root_sectors;
    if (root_lba >= total || data_lba >= total) return -10;
    uint32_t clusters = (uint32_t)((total - data_lba) / spc);
    if (!clusters || clusters > 0xFFEDu || (uint64_t)spf * 256ULL < (uint64_t)clusters + 2ULL) return -11;
    *out_total = total;
    return 0;
}

/* Try to promote the ATA primary-master raw image to the desktop's primary
 * FAT16 volume. Returns 1 on success (vm now writable), 0 on fallback. */
static int storage_try_mount_writable(DimonSystem *vm, Dimon64BlockDevice *dev) {
    if (!vm || !dev || !dev->read) return 0;
    if (dev->sectors == 0 || dev->sectors > 0x0FFFFFFFu) {
        serial_puts("[STORAGE] ATA device reports unsupported capacity; ignoring.\n");
        return 0;
    }
    int probe_rc = dev->read(dev->context, 0, 1, g_probe_sector);
    if (probe_rc != 0) {
        serial_printf("[STORAGE] ATA sector 0 unreadable (rc=%d); falling back to embedded ISO.\n", probe_rc);
        return 0;
    }
    uint32_t total = 0;
    int valid = storage_bpb_valid(g_probe_sector, dev->sectors, &total);
    if (valid != 0) {
        serial_printf("[STORAGE] ATA data disk rejected (check %d); no writes issued.\n", valid);
        serial_puts("[STORAGE] Expected DimonOS FAT16 BPB + \"DIMONOS FAT\" label.\n");
        return 0;
    }
    /* Allocate the writable ATA sector cache from the paged kernel heap
     * (growing the heap mapping on demand up to KHEAP_MAX_SIZE). */
    size_t cache_bytes = (size_t)DISK_MAX_SECTORS * DISK_SECTOR_SIZE;
    if (!g_data_disk) {
        g_data_disk = (uint8_t *)kmalloc(cache_bytes);
        if (!g_data_disk) {
            serial_printf("[PANIC] Failed to allocate %u KB kernel heap cache for writable ATA disk!\n",
                          (unsigned)(cache_bytes / 1024u));
            serial_puts("System halted.\n");
            for (;;) { cli(); hlt(); }
        }
        memset(g_data_disk, 0, cache_bytes);
    }
    /* Copy the whole validated volume into the RAM cache in bounded chunks.
     * No guest write has occurred yet, so a copy failure simply falls back. */
    uint32_t lba = 0, remaining = total;
    while (remaining > 0) {
        uint32_t chunk = remaining > 32u ? 32u : remaining;
        if (dev->read(dev->context, lba, chunk, g_data_disk + (size_t)lba * DISK_SECTOR_SIZE) != 0) {
            serial_printf("[STORAGE] ATA copy failed at LBA %u; falling back.\n", lba);
            return 0;
        }
        lba += chunk;
        remaining -= chunk;
    }
    dimonfs_lock();
    vm->disk_data = g_data_disk;
    vm->disk_sectors = total;
    vm->disk_writable = 1;
    vm->storage_mode = DIMON_STORAGE_WRITABLE;
    vm_block_bind((DimonDisk *)vm, dev);
    dimonfs_unlock();
    char label[12];
    for (int i = 0; i < 11; i++) label[i] = (char)g_probe_sector[43 + i];
    label[11] = '\0';
    serial_printf("[STORAGE] Mounted writable ATA data disk: %u sectors, label \"%s\".\n",
                  total, label);
    serial_puts("[STORAGE] Desktop primary volume is now WRITABLE (fallback: embedded read-only).\n");
    return 1;
}

/* --- Embedded Assets from boot.S --- */
extern uint8_t _dimon_iso_start[];
extern uint8_t _dimon_iso_end[];

#ifdef DIMON_SELFTEST
static void selftest_fail(const char *suite, const char *reason) {
    serial_printf("[TEST] %s FAIL: %s\n", suite, reason);
    serial_puts("System halted.\n");
    for (;;) { cli(); hlt(); }
}

static void selftest_highmem(void) {
    const uint64_t FOUR_GIB = 0x100000000ULL;
    const uint64_t FIVE_GIB = 5ULL * 1024ULL * 1024ULL * 1024ULL;
    uint64_t max_phys = pmm_max_phys();
    uint64_t hhdm_sz  = vmm_hhdm_size();
    uint64_t ram_bytes = pmm_total_frames() * PAGE_SIZE;

    if (max_phys <= FOUR_GIB) selftest_fail("highmem", "pmm_max_phys <= 4 GiB");
    if (hhdm_sz <= FOUR_GIB)  selftest_fail("highmem", "vmm_hhdm_size <= 4 GiB");
    if (ram_bytes <= FIVE_GIB) selftest_fail("highmem", "detected usable RAM <= 5 GiB");

    /* Negative range checks: above max_phys or inverted bounds must fail cleanly. */
    if (pmm_alloc_frame_range(max_phys, ~0ULL) != 0) {
        selftest_fail("highmem", "alloc at/above pmm_max_phys unexpectedly succeeded");
    }
    if (pmm_alloc_frame_range(0x200000000ULL, FOUR_GIB) != 0) {
        selftest_fail("highmem", "alloc with inverted range unexpectedly succeeded");
    }

    uint64_t free_before = pmm_free_frames();
    uint64_t frames[8];
    for (int i = 0; i < 8; i++) {
        uint64_t pa = pmm_alloc_frame_range(FOUR_GIB, ~0ULL);
        if (!pa || pa < FOUR_GIB || (pa & (PAGE_SIZE - 1ULL)) != 0 || pa >= max_phys) {
            selftest_fail("highmem", "failed to allocate valid frame >= 4 GiB");
        }
        for (int j = 0; j < i; j++) {
            if (frames[j] == pa) selftest_fail("highmem", "duplicate frame allocated >= 4 GiB");
        }
        frames[i] = pa;

        uintptr_t va = (uintptr_t)(HHDM_VIRT_BASE + pa);
        uint64_t pte = vmm_query_pte(va);
        if (!(pte & PTE_PRESENT) || !(pte & PTE_WRITABLE) || !(pte & PTE_NX)) {
            selftest_fail("highmem", "HHDM PTE above 4 GiB is not RW+NX");
        }
        if (vmm_virt_to_phys(va) != pa) {
            selftest_fail("highmem", "vmm_virt_to_phys mismatch on HHDM above 4 GiB");
        }

        volatile uint64_t *p = (volatile uint64_t *)va;
        uint64_t pat = 0x1A1A000000000000ULL | (pa ^ ((uint64_t)(i + 1) * 0x9E3779B97F4A7C15ULL));
        p[0]   = pat;
        p[255] = ~pat;
        p[511] = pat ^ 0x55AA55AA55AA55AAULL;
    }

    for (int i = 0; i < 8; i++) {
        uint64_t pa = frames[i];
        volatile uint64_t *p = (volatile uint64_t *)(uintptr_t)(HHDM_VIRT_BASE + pa);
        uint64_t pat = 0x1A1A000000000000ULL | (pa ^ ((uint64_t)(i + 1) * 0x9E3779B97F4A7C15ULL));
        if (p[0] != pat || p[255] != ~pat || p[511] != (pat ^ 0x55AA55AA55AA55AAULL)) {
            selftest_fail("highmem", "readback pattern mismatch on >4 GiB frame");
        }
    }

    for (int i = 0; i < 8; i++) {
        pmm_free_frame(frames[i]);
    }
    if (pmm_free_frames() != free_before) {
        selftest_fail("highmem", "PMM free frame count not restored after freeing highmem frames");
    }

    serial_printf("[TEST] highmem PASS: frames=8 first_pa=0x%llX last_pa=0x%llX max_phys=0x%llX hhdm_mb=%llu free_restored=%llu\n",
                  (unsigned long long)frames[0],
                  (unsigned long long)frames[7],
                  (unsigned long long)max_phys,
                  (unsigned long long)(hhdm_sz / (1024ULL * 1024ULL)),
                  (unsigned long long)pmm_free_frames());
}

static void selftest_vmm_as(void) {
    VmmAddressSpace *kas = vmm_kernel_as();
    if (!kas || !kas->is_kernel || !kas->pml4_phys || vmm_current_cr3() != kas->pml4_phys) {
        selftest_fail("vmm_as", "invalid master kernel address space state");
    }

    /* Phase 1: positive isolation, permissions, negative validations, and exact 0-frame leak check. */
    uint64_t free_before = pmm_free_frames();
    VmmAddressSpace asA, asB;
    if (vmm_as_create(&asA) != 0 || vmm_as_create(&asB) != 0) {
        selftest_fail("vmm_as", "vmm_as_create failed");
    }
    if (asA.pml4_phys == asB.pml4_phys || asA.pml4_phys == kas->pml4_phys || asA.is_kernel || asB.is_kernel) {
        selftest_fail("vmm_as", "address spaces share PML4 or wrong is_kernel flag");
    }

    uint64_t pa_a   = pmm_alloc_frame();
    uint64_t pa_b   = pmm_alloc_frame();
    uint64_t pa_rx  = pmm_alloc_frame();
    uint64_t pa_hi  = pmm_alloc_frame();
    uint64_t pa_neg = pmm_alloc_frame();
    if (!pa_a || !pa_b || !pa_rx || !pa_hi || !pa_neg) {
        selftest_fail("vmm_as", "PMM frame allocation failed");
    }

    const uintptr_t va_rw = (uintptr_t)0x0000000040000000ULL;
    const uintptr_t va_rx = (uintptr_t)0x0000000040001000ULL;
    const uintptr_t va_hi = (uintptr_t)0x00007FFFFFFFE000ULL;

    if (vmm_as_map_user_page(&asA, va_rw, pa_a, PTE_WRITABLE | PTE_NX | PTE_OWNED) != 0)
        selftest_fail("vmm_as", "map va_rw in asA failed");
    if (vmm_as_map_user_page(&asB, va_rw, pa_b, PTE_WRITABLE | PTE_NX | PTE_OWNED) != 0)
        selftest_fail("vmm_as", "map va_rw in asB failed");
    if (vmm_as_map_user_page(&asA, va_rx, pa_rx, PTE_OWNED) != 0)
        selftest_fail("vmm_as", "map va_rx (R-X) in asA failed");
    if (vmm_as_map_user_page(&asA, va_hi, pa_hi, PTE_NX | PTE_OWNED) != 0)
        selftest_fail("vmm_as", "map va_hi (R--) in asA failed");

    /* Verify hardware PTE bits for RW-, R-X, R--, PTE_OWNED, isolation, and shared kernel half. */
    uint64_t pte_a  = vmm_as_query_pte(&asA, va_rw);
    uint64_t pte_rx = vmm_as_query_pte(&asA, va_rx);
    uint64_t pte_hi = vmm_as_query_pte(&asA, va_hi);
    if ((pte_a & PTE_ADDR_MASK) != pa_a || !(pte_a & PTE_PRESENT) || !(pte_a & PTE_USER) ||
        !(pte_a & PTE_WRITABLE) || !(pte_a & PTE_NX) || !(pte_a & PTE_OWNED)) {
        selftest_fail("vmm_as", "va_rw PTE in asA has wrong flags/phys");
    }
    if ((pte_rx & PTE_ADDR_MASK) != pa_rx || !(pte_rx & PTE_PRESENT) || !(pte_rx & PTE_USER) ||
        (pte_rx & PTE_WRITABLE) || (pte_rx & PTE_NX) || !(pte_rx & PTE_OWNED)) {
        selftest_fail("vmm_as", "va_rx PTE in asA is not R-X owned user");
    }
    if ((pte_hi & PTE_ADDR_MASK) != pa_hi || !(pte_hi & PTE_PRESENT) || !(pte_hi & PTE_USER) ||
        (pte_hi & PTE_WRITABLE) || !(pte_hi & PTE_NX) || !(pte_hi & PTE_OWNED)) {
        selftest_fail("vmm_as", "va_hi PTE in asA is not R-- owned user");
    }
    if (vmm_as_query_pte(&asB, va_rx) != 0 || vmm_as_query_pte(kas, va_rw) != 0) {
        selftest_fail("vmm_as", "user mapping leaked into sibling or kernel AS");
    }
    uint64_t kpte = vmm_as_query_pte(kas, (uintptr_t)selftest_vmm_as);
    if (!(kpte & PTE_PRESENT) || vmm_as_query_pte(&asA, (uintptr_t)selftest_vmm_as) != kpte ||
        vmm_as_query_pte(&asB, (uintptr_t)selftest_vmm_as) != kpte) {
        selftest_fail("vmm_as", "kernel half PTE mismatch in user AS");
    }
    if (vmm_as_query_pte(&asA, (uintptr_t)0x0000800000000000ULL) != 0) {
        selftest_fail("vmm_as", "non-canonical query returned non-zero PTE");
    }

    /* Negative mapping tests (11 cases): all must return error. */
    int neg_ok = 0;
    if (vmm_as_map_user_page(&asA, (uintptr_t)0x0ULL, pa_neg, PTE_WRITABLE | PTE_NX) != 0) neg_ok++;
    if (vmm_as_map_user_page(&asA, (uintptr_t)(KERNEL_VMA_BASE + 0x200000ULL), pa_neg, PTE_WRITABLE | PTE_NX) != 0) neg_ok++;
    if (vmm_as_map_user_page(&asA, (uintptr_t)0x0000800000000000ULL, pa_neg, PTE_WRITABLE | PTE_NX) != 0) neg_ok++;
    if (vmm_as_map_user_page(&asA, (uintptr_t)0x0000000040002001ULL, pa_neg, PTE_WRITABLE | PTE_NX) != 0) neg_ok++;
    if (vmm_as_map_user_page(&asA, (uintptr_t)0x0000000040002000ULL, pa_neg + 1ULL, PTE_WRITABLE | PTE_NX) != 0) neg_ok++;
    if (vmm_as_map_user_page(&asA, (uintptr_t)0x0000000040002000ULL, 0ULL, PTE_WRITABLE | PTE_NX) != 0) neg_ok++;
    if (vmm_as_map_user_page(&asA, (uintptr_t)0x0000000040002000ULL, pa_neg, PTE_WRITABLE) != 0) neg_ok++; /* RWX rejected */
    if (vmm_as_map_user_page(&asA, (uintptr_t)0x0000000040002000ULL, pa_neg, PTE_PS | PTE_NX) != 0) neg_ok++;
    if (vmm_as_map_user_page(&asA, va_rw, pa_neg, PTE_WRITABLE | PTE_NX) != 0) neg_ok++; /* double map rejected */
    if (vmm_as_map_user_page(kas, (uintptr_t)0x0000000040002000ULL, pa_neg, PTE_WRITABLE | PTE_NX) != 0) neg_ok++;
    if (vmm_as_map_user_page(NULL, (uintptr_t)0x0000000040002000ULL, pa_neg, PTE_WRITABLE | PTE_NX) != 0) neg_ok++;
    pmm_free_frame(pa_neg);
    if (neg_ok != 11) {
        selftest_fail("vmm_as", "one or more negative map checks unexpectedly succeeded");
    }

    /* Switch CR3 between asA, asB, and kernel; prove hardware isolation via SMAP-safe user copies. */
    if (vmm_as_switch(&asA) != 0 || vmm_current_cr3() != asA.pml4_phys) {
        selftest_fail("vmm_as", "switch to asA failed");
    }
    uint64_t val_a = 0xAAAAAAAAAAAAAAAAULL, val_b = 0xBBBBBBBBBBBBBBBBULL, rd = 0;
    if (copy_to_user((void *)va_rw, &val_a, sizeof(val_a)) != 0 ||
        copy_from_user(&rd, (const void *)va_rw, sizeof(rd)) != 0 || rd != val_a) {
        selftest_fail("vmm_as", "copy_to_user/copy_from_user in asA failed");
    }
    /* Verify .ex_table recovery: copy_from_user on unmapped user VA must return -EFAULT cleanly. */
    rd = 0x1111222233334444ULL;
    if (copy_from_user(&rd, (const void *)(uintptr_t)0x0000000040099000ULL, sizeof(rd)) != -DIMON_EFAULT || rd != 0) {
        selftest_fail("vmm_as", "copy_from_user fault recovery failed");
    }

    /* Negative destroy check #12: destroying currently active CR3 must fail. */
    if (vmm_as_destroy(&asA) == 0) {
        selftest_fail("vmm_as", "destroying active CR3 unexpectedly succeeded");
    }
    neg_ok++;

    /* Unmap va_rx while asA is active and verify double-unmap fails cleanly. */
    uint64_t unmapped_pa = 0;
    if (vmm_as_unmap_user_page(&asA, va_rx, &unmapped_pa) != 0 || unmapped_pa != pa_rx ||
        vmm_as_query_pte(&asA, va_rx) != 0) {
        selftest_fail("vmm_as", "unmap va_rx failed");
    }
    if (vmm_as_unmap_user_page(&asA, va_rx, NULL) == 0) {
        selftest_fail("vmm_as", "double unmap unexpectedly succeeded");
    }
    pmm_free_frame(unmapped_pa);

    if (vmm_as_switch(&asB) != 0 || vmm_current_cr3() != asB.pml4_phys) {
        selftest_fail("vmm_as", "switch to asB failed");
    }
    if (copy_to_user((void *)va_rw, &val_b, sizeof(val_b)) != 0 ||
        copy_from_user(&rd, (const void *)va_rw, sizeof(rd)) != 0 || rd != val_b) {
        selftest_fail("vmm_as", "copy_to_user/copy_from_user in asB failed");
    }

    if (vmm_as_switch(&asA) != 0 || copy_from_user(&rd, (const void *)va_rw, sizeof(rd)) != 0 || rd != val_a) {
        selftest_fail("vmm_as", "asA user memory corrupted by write in asB");
    }

    if (vmm_as_switch(kas) != 0 || vmm_current_cr3() != kas->pml4_phys) {
        selftest_fail("vmm_as", "switch back to kernel AS failed");
    }

    /* Negative destroy checks #13-#14: NULL and kernel AS must fail. */
    if (vmm_as_destroy(NULL) == 0) selftest_fail("vmm_as", "destroying NULL AS succeeded");
    neg_ok++;
    if (vmm_as_destroy(kas) == 0)  selftest_fail("vmm_as", "destroying kernel AS succeeded");
    neg_ok++;

    if (vmm_as_destroy(&asA) != 0 || asA.pml4_phys != 0) {
        selftest_fail("vmm_as", "destroy asA failed");
    }
    if (vmm_as_destroy(&asA) == 0) {
        selftest_fail("vmm_as", "double destroy asA succeeded");
    }
    neg_ok++;
    if (vmm_as_destroy(&asB) != 0 || asB.pml4_phys != 0) {
        selftest_fail("vmm_as", "destroy asB failed");
    }

    if (pmm_free_frames() != free_before) {
        selftest_fail("vmm_as", "frame leak detected after destroying asA and asB");
    }

    /* Phase 2: prove kernel mappings added AFTER vmm_as_create() are shared automatically. */
    VmmAddressSpace asDyn;
    if (vmm_as_create(&asDyn) != 0) selftest_fail("vmm_as", "create asDyn failed");
    uint64_t pa_dyn = pmm_alloc_frame();
    if (!pa_dyn) selftest_fail("vmm_as", "alloc pa_dyn failed");
    if (vmm_map_page((uintptr_t)NAPP_VIRT_BASE, pa_dyn, PTE_WRITABLE | PTE_NX) != 0) {
        selftest_fail("vmm_as", "map dynamic kernel page at NAPP_VIRT_BASE failed");
    }
    if (vmm_as_query_pte(&asDyn, (uintptr_t)NAPP_VIRT_BASE) != vmm_query_pte((uintptr_t)NAPP_VIRT_BASE)) {
        selftest_fail("vmm_as", "dynamic kernel mapping not visible in pre-existing user AS");
    }
    if (vmm_as_switch(&asDyn) != 0) selftest_fail("vmm_as", "switch to asDyn failed");
    volatile uint64_t *kdyn = (volatile uint64_t *)(uintptr_t)NAPP_VIRT_BASE;
    *kdyn = 0x123456789ABCDEF0ULL;
    if (vmm_as_switch(kas) != 0 || *kdyn != 0x123456789ABCDEF0ULL) {
        selftest_fail("vmm_as", "dynamic shared kernel page write not visible in kernel AS");
    }
    vmm_unmap_page((uintptr_t)NAPP_VIRT_BASE);
    pmm_free_frame(pa_dyn);
    uint64_t free_before_dyn_destroy = pmm_free_frames();
    if (vmm_as_destroy(&asDyn) != 0 || pmm_free_frames() != free_before_dyn_destroy + 1ULL) {
        selftest_fail("vmm_as", "asDyn destroy did not return exact 1 PML4 frame");
    }

    /* Phase 3: Frame ownership (PTE_OWNED) — map one frame into two address spaces and destroy both
     * without double-freeing (both unowned+unowned and owned+unowned cases). */
    uint64_t free_shared0 = pmm_free_frames();
    uint64_t pa_shared = pmm_alloc_frame();
    if (!pa_shared) selftest_fail("vmm_as", "alloc pa_shared failed");
    VmmAddressSpace asS1, asS2;
    if (vmm_as_create(&asS1) != 0 || vmm_as_create(&asS2) != 0) {
        selftest_fail("vmm_as", "create asS1/asS2 failed");
    }
    const uintptr_t va_sh = (uintptr_t)0x0000000040010000ULL;
    if (vmm_as_map_user_page(&asS1, va_sh, pa_shared, PTE_WRITABLE | PTE_NX) != 0 ||
        vmm_as_map_user_page(&asS2, va_sh, pa_shared, PTE_WRITABLE | PTE_NX) != 0) {
        selftest_fail("vmm_as", "map shared unowned frame failed");
    }
    if ((vmm_as_query_pte(&asS1, va_sh) & PTE_OWNED) != 0 ||
        (vmm_as_query_pte(&asS2, va_sh) & PTE_OWNED) != 0) {
        selftest_fail("vmm_as", "shared unowned PTE unexpectedly has PTE_OWNED set");
    }
    if (vmm_as_switch(&asS1) != 0) selftest_fail("vmm_as", "switch to asS1 failed");
    uint64_t sh_val = 0x5A5A12345678A5A5ULL, sh_rd = 0;
    if (copy_to_user((void *)va_sh, &sh_val, sizeof(sh_val)) != 0 ||
        vmm_as_switch(&asS2) != 0 ||
        copy_from_user(&sh_rd, (const void *)va_sh, sizeof(sh_rd)) != 0 || sh_rd != sh_val) {
        selftest_fail("vmm_as", "shared frame data mismatch between asS1 and asS2");
    }
    if (vmm_as_switch(kas) != 0) selftest_fail("vmm_as", "switch to kas failed after shared test");
    if (vmm_as_destroy(&asS1) != 0 || vmm_as_destroy(&asS2) != 0) {
        selftest_fail("vmm_as", "destroy asS1/asS2 failed");
    }
    /* Both user page tables were freed, but pa_shared (unowned) must still remain allocated. */
    if (pmm_free_frames() != free_shared0 - 1ULL) {
        selftest_fail("vmm_as", "unowned shared frame was freed by vmm_as_destroy");
    }
    pmm_free_frame(pa_shared);
    if (pmm_free_frames() != free_shared0) {
        selftest_fail("vmm_as", "freeing shared frame once did not restore free count");
    }

    /* Mixed ownership: owned in asM1, unowned alias in asM2. */
    uint64_t pa_mix = pmm_alloc_frame();
    if (!pa_mix) selftest_fail("vmm_as", "alloc pa_mix failed");
    VmmAddressSpace asM1, asM2;
    if (vmm_as_create(&asM1) != 0 || vmm_as_create(&asM2) != 0) {
        selftest_fail("vmm_as", "create asM1/asM2 failed");
    }
    if (vmm_as_map_user_page(&asM1, va_sh, pa_mix, PTE_WRITABLE | PTE_NX | PTE_OWNED) != 0 ||
        vmm_as_map_user_page(&asM2, va_sh, pa_mix, PTE_WRITABLE | PTE_NX) != 0) {
        selftest_fail("vmm_as", "map mixed-ownership frame failed");
    }
    if (vmm_as_switch(&asM1) != 0) selftest_fail("vmm_as", "switch to asM1 failed");
    uint64_t mix_val = 0xCAFEBABE11223344ULL, mix_rd = 0;
    if (copy_to_user((void *)va_sh, &mix_val, sizeof(mix_val)) != 0) {
        selftest_fail("vmm_as", "copy_to_user mix_val in asM1 failed");
    }
    if (vmm_as_switch(kas) != 0) selftest_fail("vmm_as", "switch to kas failed");
    if (vmm_as_destroy(&asM2) != 0) selftest_fail("vmm_as", "destroy unowned alias asM2 failed");
    if (vmm_as_switch(&asM1) != 0 || copy_from_user(&mix_rd, (const void *)va_sh, sizeof(mix_rd)) != 0 ||
        mix_rd != mix_val) {
        selftest_fail("vmm_as", "owned frame corrupted after destroying unowned alias");
    }
    if (vmm_as_switch(kas) != 0 || vmm_as_destroy(&asM1) != 0) {
        selftest_fail("vmm_as", "destroy owner asM1 failed");
    }
    if (pmm_free_frames() != free_shared0) {
        selftest_fail("vmm_as", "mixed-ownership destroy leaked or double-freed frames");
    }

    serial_printf("[TEST] vmm_as PASS: isolation=OK dyn_share=OK shared_own=OK neg_checks=%d leak=0 free_restored=%llu\n",
                  neg_ok, (unsigned long long)free_before);
}

static void selftest_smep(void) {
    if (!g_cpu_smep) selftest_fail("smep", "SMEP is not enabled on this CPU");
    VmmAddressSpace as;
    if (vmm_as_create(&as) != 0) selftest_fail("smep", "vmm_as_create failed");
    uint64_t pa = pmm_alloc_frame();
    void *hh = pa ? vmm_phys_to_hhdm(pa) : NULL;
    if (!pa || !hh) selftest_fail("smep", "alloc frame failed");
    memset(hh, 0, PAGE_SIZE);
    ((uint8_t *)hh)[0] = 0xC3; /* retq */
    const uintptr_t uva = (uintptr_t)0x0000000040000000ULL;
    if (vmm_as_map_user_page(&as, uva, pa, PTE_OWNED) != 0) selftest_fail("smep", "map user R-X failed");
    if (vmm_as_switch(&as) != 0) selftest_fail("smep", "switch to user AS failed");
    serial_puts("[TEST] Triggering deliberate SMEP violation (Ring 0 exec of user R-X page, ErrCode=0x11)...\n");
    void (*ufn)(void) = (void (*)(void))uva;
    ufn();
    selftest_fail("smep", "SMEP violation did not fault");
}

static void selftest_smap(void) {
    if (!g_cpu_smap) selftest_fail("smap", "SMAP is not enabled on this CPU");
    VmmAddressSpace as;
    if (vmm_as_create(&as) != 0) selftest_fail("smap", "vmm_as_create failed");
    uint64_t pa = pmm_alloc_frame();
    void *hh = pa ? vmm_phys_to_hhdm(pa) : NULL;
    if (!pa || !hh) selftest_fail("smap", "alloc frame failed");
    memset(hh, 0, PAGE_SIZE);
    *(uint64_t *)hh = 0x1122334455667788ULL;
    const uintptr_t uva = (uintptr_t)0x0000000040000000ULL;
    if (vmm_as_map_user_page(&as, uva, pa, PTE_WRITABLE | PTE_NX | PTE_OWNED) != 0) {
        selftest_fail("smap", "map user RW- failed");
    }
    if (vmm_as_switch(&as) != 0) selftest_fail("smap", "switch to user AS failed");
    serial_puts("[TEST] Triggering deliberate SMAP violation (Ring 0 direct read of user page without stac, ErrCode=0x1)...\n");
    volatile uint64_t val = *(const volatile uint64_t *)uva;
    (void)val;
    selftest_fail("smap", "SMAP violation did not fault");
}

static void selftest_snapshot_user_runs(uint64_t out[SMP_MAX_CPUS]) {
    uint32_t total = cpu_count_total();
    for (uint32_t i = 0; i < SMP_MAX_CPUS; i++) {
        out[i] = (i < total) ? atomic_load_acquire(&g_cpus[i].user_runs) : 0ULL;
    }
}

static uint32_t selftest_count_user_cpus(const uint64_t before[SMP_MAX_CPUS]) {
    uint32_t total = cpu_count_total();
    uint32_t used = 0u;
    for (uint32_t i = 0; i < total; i++) {
        if (atomic_load_acquire(&g_cpus[i].state) != CPU_ONLINE) continue;
        if (atomic_load_acquire(&g_cpus[i].user_runs) > before[i]) {
            used++;
        }
    }
    return used;
}

static int selftest_user_count(void) {
    reap_zombies_locked();
    uintptr_t flags = spin_lock_irqsave(&g_proc_lock);
    int n = 0;
    for (int i = 1; i < MAX_THREADS; i++) {
        int st = atomic_load_acquire(&g_threads[i].state);
        if (g_threads[i].is_user && st != TH_FREE) {
            n++;
        }
    }
    spin_unlock_irqrestore(&g_proc_lock, flags);
    return n;
}

static void selftest_pause_yield(void) {
    thread_yield();
    uintptr_t fl = irq_save();
    CpuLocal *c = this_cpu();
    if (c && c->self == c && atomic_load_acquire(&c->rq.count) == 0u &&
        atomic_load_acquire(&c->need_resched) == 0) {
        __asm__ volatile("sti\n\thlt" : : : "memory");
    } else {
        irq_restore(fl);
    }
}

static void selftest_wait_users(const char *phase) {
    uint32_t start = kernel_get_ticks_ms();
    while (selftest_user_count() > 0) {
        if (kernel_get_ticks_ms() - start > 10000u) {
            selftest_fail("usermode", phase);
        }
        selftest_pause_yield();
    }
}

/* Spawn a Ring 3 process whose 2-byte `syscall` sits at 0x00007FFFFFFFFFFE,
 * so the CPU saves non-canonical RIP 0x0000800000000000 into RCX (CVE-2012-0217). */
static int selftest_spawn_noncanon_sysret(void) {
    reap_zombies_locked();
    uintptr_t flags = spin_lock_irqsave(&g_proc_lock);
    int slot = -1;
    for (int i = 1; i < MAX_THREADS; i++) {
        if (atomic_load_acquire(&g_threads[i].state) == TH_FREE) { slot = i; break; }
    }
    if (slot < 0) { spin_unlock_irqrestore(&g_proc_lock, flags); return -1; }

    Thread *t = &g_threads[slot];
    memset(t, 0, sizeof(*t));
    t->pid = slot;
    atomic_store_release(&t->state, TH_SPAWNING);
    t->is_user = 1;
    g_user_proc_count++;
    spin_unlock_irqrestore(&g_proc_lock, flags);

    VmmAddressSpace as_tmp;
    memset(&as_tmp, 0, sizeof(as_tmp));
    uintptr_t *stk = (uintptr_t *)vmm_alloc_thread_stack(slot, TH_STACK_BYTES);
    if (!stk) goto fail;
    if (vmm_as_create(&as_tmp) != 0) goto fail;

    uint64_t code_pa = pmm_alloc_frame();
    uint8_t *hh = code_pa ? (uint8_t *)vmm_phys_to_hhdm(code_pa) : NULL;
    if (!code_pa || !hh) {
        if (code_pa) pmm_free_frame(code_pa);
        goto fail;
    }
    memset(hh, 0x90, PAGE_SIZE);
    /* 0x00007FFFFFFFFFF9: mov $3, %eax (DIMON_SYS_GET_PID); 0x00007FFFFFFFFFFE: syscall */
    hh[0xFF9] = 0xB8; hh[0xFFA] = 0x03; hh[0xFFB] = 0x00; hh[0xFFC] = 0x00; hh[0xFFD] = 0x00;
    hh[0xFFE] = 0x0F; hh[0xFFF] = 0x05;

    if (vmm_as_map_user_page(&as_tmp, (uintptr_t)0x00007FFFFFFFF000ULL, code_pa, PTE_OWNED) != 0) {
        pmm_free_frame(code_pa);
        goto fail;
    }

    uint64_t stk_pa = pmm_alloc_frame();
    void *shh = stk_pa ? vmm_phys_to_hhdm(stk_pa) : NULL;
    if (!stk_pa || !shh) {
        if (stk_pa) pmm_free_frame(stk_pa);
        goto fail;
    }
    memset(shh, 0, PAGE_SIZE);
    if (vmm_as_map_user_page(&as_tmp, (uintptr_t)USER_STACK_BASE, stk_pa,
                             PTE_WRITABLE | PTE_NX | PTE_OWNED) != 0) {
        pmm_free_frame(stk_pa);
        goto fail;
    }

    uintptr_t stack_top = (uintptr_t)(stk + TH_STACK_WORDS) & ~(uintptr_t)15u;
    struct thread_ctx *ctx = (struct thread_ctx *)(stack_top - sizeof(struct thread_ctx));
    memset(ctx, 0, sizeof(*ctx));
    ctx->rip = (uint64_t)(uintptr_t)user_thread_trampoline;

    uint64_t aff = smp_online_mask();
    if (aff == 0ULL) aff = 1ULL;

    flags = spin_lock_irqsave(&g_proc_lock);
    t->as_storage = as_tmp;
    spin_lock_init(&t->as_storage.lock, LOCK_RANK_VMM_AS, 0u, "vmm_as");
    t->as = &t->as_storage;
    t->stack = stk;
    t->kstack_top = (uint64_t)stack_top;
    t->user_entry = 0x00007FFFFFFFFFF9ULL;
    t->user_rsp = USER_STACK_BASE + PAGE_SIZE - 16ULL;
    t->mmap_next = USER_MMAP_BASE;
    t->gen = ++g_next_proc_gen;
    t->parent_pid = -1;
    t->parent_gen = 0;
    t->live_children = 0;
    t->max_pages = g_proc_max_pages;
    t->budget_pages = 0;
    t->fpu_phys = 0;
    t->fpu_state = NULL;
    t->is_idle = 0;
    t->on_cpu = 0;
    t->last_cpu = 0u;
    t->affinity_mask = aff;
    t->migrations = 0ULL;
    snprintf(t->name, sizeof(t->name), "crash_noncanon");
    t->rsp = (uintptr_t *)ctx;
    atomic_store_release(&t->state, TH_READY);
    int pid = t->pid;
    spin_unlock_irqrestore(&g_proc_lock, flags);

    sched_enqueue_thread(t, 1);
    return pid;

fail:
    if (as_tmp.pml4_phys != 0) vmm_as_destroy(&as_tmp);
    if (stk) vmm_free_thread_stack(slot);
    flags = spin_lock_irqsave(&g_proc_lock);
    if (g_user_proc_count > 0) g_user_proc_count--;
    memset(t, 0, sizeof(*t));
    t->pid = -1;
    atomic_store_release(&t->state, TH_FREE);
    spin_unlock_irqrestore(&g_proc_lock, flags);
    return -1;
}

static void selftest_usermode(void) {
    uint64_t free_before = pmm_free_frames();
    static uint64_t uruns_before[SMP_MAX_CPUS];
    selftest_snapshot_user_runs(uruns_before);

    /* Batch 1: two concurrent static PIE ELF64 user processes from FAT16 disk. */
    int pa = process_spawn_elf_fs("/BIN/WORKERA.ELF", 0);
    int pb = process_spawn_elf_fs("/BIN/WORKERB.ELF", 0);
    if (pa <= 0 || pb <= 0) selftest_fail("usermode", "failed to spawn /BIN/WORKERA.ELF or /BIN/WORKERB.ELF");
    selftest_wait_users("timeout waiting for WORKERA.ELF/WORKERB.ELF");

    /* Batch 2: hostile syscall argument negative test suite. */
    int pn = process_spawn_elf_fs("/BIN/SYSNEG.ELF", 0);
    if (pn <= 0) selftest_fail("usermode", "failed to spawn /BIN/SYSNEG.ELF");
    selftest_wait_users("timeout waiting for SYSNEG.ELF");

    /* Batch 3: crash containment (null, code write, kernel read, privileged insn) with healthy survivor. */
    if (process_spawn_elf_fs("/BIN/WORKERA.ELF", 0) <= 0 ||
        process_spawn_elf_fs("/BIN/CNULL.ELF", 0) <= 0 ||
        process_spawn_elf_fs("/BIN/CCODEWR.ELF", 0) <= 0 ||
        process_spawn_elf_fs("/BIN/CKREAD.ELF", 0) <= 0 ||
        process_spawn_elf_fs("/BIN/CPRIV.ELF", 0) <= 0) {
        selftest_fail("usermode", "failed to spawn batch 3 ELF crashers");
    }
    selftest_wait_users("timeout waiting for batch 3 crashers + WORKERA.ELF");

    /* Batch 4: crash containment (#UD, #DE, CVE-2012-0217 non-canonical sysret) with healthy survivor. */
    uint64_t fb_before = g_syscall_iretq_fallbacks;
    if (process_spawn_elf_fs("/BIN/WORKERB.ELF", 0) <= 0 ||
        process_spawn_elf_fs("/BIN/CUD2.ELF", 0) <= 0 ||
        process_spawn_elf_fs("/BIN/CDIV0.ELF", 0) <= 0 ||
        selftest_spawn_noncanon_sysret() <= 0) {
        selftest_fail("usermode", "failed to spawn batch 4 ELF crashers");
    }
    selftest_wait_users("timeout waiting for batch 4 crashers + WORKERB.ELF");
    uint64_t fb_delta = g_syscall_iretq_fallbacks - fb_before;
    if (fb_delta != 1ULL) {
        selftest_fail("usermode", "non-canonical return RIP did not trigger syscall iretq fallback");
    }

    /* Batch 5: Parameterized per-process memory limit (512 pages = 2 MiB on MEMHOG.ELF + sibling). */
    if (process_spawn_elf_fs("/BIN/MEMHOG.ELF", 512ULL) <= 0 ||
        process_spawn_elf_fs("/BIN/WORKERA.ELF", 0) <= 0) {
        selftest_fail("usermode", "failed to spawn batch 5 MEMHOG.ELF + sibling");
    }
    selftest_wait_users("timeout waiting for MEMHOG.ELF + sibling");

    /* Batch 6: Deferred kill while victim is suspended inside SYS_YIELD (in_syscall == 1). */
    uint64_t dk0 = atomic_load_acquire(&g_user_deferred_kills_executed);
    int vpid = process_spawn_elf_fs("/BIN/KILLVIC.ELF", 0);
    if (vpid <= 0) selftest_fail("usermode", "failed to spawn /BIN/KILLVIC.ELF");
    uint32_t tk0 = kernel_get_ticks_ms();
    while (!atomic_load_acquire(&g_threads[vpid].in_syscall)) {
        if (kernel_get_ticks_ms() - tk0 > 5000u) selftest_fail("usermode", "KILLVIC.ELF never entered syscall");
        thread_yield();
    }
    if (thread_kill(vpid) != 0) selftest_fail("usermode", "thread_kill(KILLVIC.ELF) failed");
    selftest_wait_users("timeout waiting for deferred kill of KILLVIC.ELF");
    if (atomic_load_acquire(&g_user_deferred_kills_executed) != dk0 + 1ULL) {
        selftest_fail("usermode", "KILLVIC.ELF did not execute deferred kill path");
    }

    /* Batch 7: Additional Ring 3 exception vectors (#DB TF single-step on IST3,
     * #DB icebp on IST3, #BP int3, #OF overflow trap) with healthy sibling WORKERA.ELF. */
    if (process_spawn_elf_fs("/BIN/WORKERA.ELF", 0) <= 0 ||
        process_spawn_elf_fs("/BIN/CTF.ELF", 0) <= 0 ||
        process_spawn_elf_fs("/BIN/CICEBP.ELF", 0) <= 0 ||
        process_spawn_elf_fs("/BIN/CINT3.ELF", 0) <= 0 ||
        process_spawn_elf_fs("/BIN/COF.ELF", 0) <= 0) {
        selftest_fail("usermode", "failed to spawn batch 7 debug/trap crashers");
    }
    selftest_wait_users("timeout waiting for batch 7 crashers + WORKERA.ELF");

    /* Batch 8: Global user physical page budget enforcement (even when per-process limit is 64 MiB). */
    uint64_t saved_global_cap = mm_user_global_max_pages();
    mm_set_user_global_max_pages(64ULL);
    if (process_spawn_elf_fs("/BIN/MEMHOG.ELF", DIMON_PROC_DEFAULT_PAGES) <= 0) {
        mm_set_user_global_max_pages(saved_global_cap);
        selftest_fail("usermode", "failed to spawn batch 8 MEMHOG.ELF under global budget");
    }
    selftest_wait_users("timeout waiting for batch 8 global budget MEMHOG.ELF");
    mm_set_user_global_max_pages(saved_global_cap);
    if (mm_user_global_pages() != 0) {
        selftest_fail("usermode", "global user page budget leaked after batch 8");
    }
    serial_puts("[TEST] global_mem_budget PASS (global cap enforced, leak=0)\n");

    /* Batch 9: Per-process live child limit (DIMON_PROC_MAX_CHILDREN=4) + global user process cap (12). */
    int scpid = process_spawn_elf_fs("/BIN/SPWNCAP.ELF", 512ULL);
    if (scpid <= 0) selftest_fail("usermode", "failed to spawn /BIN/SPWNCAP.ELF");
    uint32_t ts0 = g_ticks_ms;
    while (g_threads[scpid].state != TH_FREE && g_threads[scpid].state != TH_ZOMBIE) {
        if (g_ticks_ms - ts0 > 5000u) selftest_fail("usermode", "timeout waiting for SPWNCAP.ELF");
        thread_yield();
    }
    /* Clean up the 4 live KILLVIC.ELF children spawned by SPWNCAP.ELF. */
    for (int i = 1; i < MAX_THREADS; i++) {
        if (g_threads[i].is_user && g_threads[i].state != TH_FREE && g_threads[i].state != TH_ZOMBIE) {
            thread_kill(i);
        }
    }
    selftest_wait_users("timeout cleaning up SPWNCAP.ELF children");

    /* Global user process limit: fill all DIMON_MAX_USER_PROCS slots, 13th must return -DIMON_EAGAIN. */
    int gpids[DIMON_MAX_USER_PROCS];
    for (uint32_t i = 0; i < DIMON_MAX_USER_PROCS; i++) {
        gpids[i] = process_spawn_elf_fs("/BIN/KILLVIC.ELF", 0);
        if (gpids[i] <= 0) selftest_fail("usermode", "failed filling global user process table");
    }
    int over_rc = process_spawn_elf_fs("/BIN/KILLVIC.ELF", 0);
    if (over_rc != -DIMON_EAGAIN) {
        serial_printf("[TEST] usermode FAIL: 13th process returned %d, expected -DIMON_EAGAIN (%d)\n",
                      over_rc, -DIMON_EAGAIN);
        selftest_fail("usermode", "global user process limit did not return -DIMON_EAGAIN");
    }
    for (uint32_t i = 0; i < DIMON_MAX_USER_PROCS; i++) {
        thread_kill(gpids[i]);
    }
    selftest_wait_users("timeout cleaning up global limit KILLVIC.ELF processes");
    serial_printf("[TEST] proc_limits PASS (child_cap=%u global_cap=%u eagain=OK)\n",
                  (unsigned)DIMON_PROC_MAX_CHILDREN, (unsigned)DIMON_MAX_USER_PROCS);

    /* Ensure final reap and verify exact 0 physical frame and budget leaks across all user processes. */
    if (selftest_user_count() != 0 || g_user_proc_count != 0 || mm_user_global_pages() != 0) {
        selftest_fail("usermode", "user processes or global budget still active");
    }
    if (pmm_free_frames() != free_before) {
        serial_printf("[TEST] usermode FAIL: frame leak before=%llu after=%llu\n",
                      (unsigned long long)free_before, (unsigned long long)pmm_free_frames());
        serial_puts("System halted.\n");
        for (;;) { cli(); hlt(); }
    }
    uint32_t user_cpus_used = selftest_count_user_cpus(uruns_before);
    serial_printf("[TEST] usermode PASS: leak=0 iretq_fallback=%llu free_restored=%llu user_cpus_used=%u\n",
                  (unsigned long long)fb_delta, (unsigned long long)free_before,
                  (unsigned)user_cpus_used);
}

static void selftest_strict_smep(void) {
    uint64_t free_before = pmm_free_frames();
    int rc = process_spawn_elf_fs("/BIN/WORKERA.ELF", 0);
    if (rc != -DIMON_EPERM) {
        selftest_fail("strict_smep", "expected -DIMON_EPERM when SMEP/SMAP missing with require_smep_smap=1");
    }
    if (selftest_user_count() != 0 || pmm_free_frames() != free_before) {
        selftest_fail("strict_smep", "unexpected active process or frame leak");
    }
    serial_printf("[TEST] strict_smep PASS (refused user process rc=%d leak=0)\n", rc);
}

static uint64_t selftest_xorshift64(uint64_t *state) {
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static void selftest_drain_fuzz_users(uint32_t max_ms) {
    uint32_t t0 = g_ticks_ms;
    while (selftest_user_count() > 0 && (g_ticks_ms - t0) < max_ms) {
        thread_yield();
    }
    if (selftest_user_count() > 0) {
        for (int i = 1; i < MAX_THREADS; i++) {
            if (g_threads[i].is_user && g_threads[i].state != TH_FREE && g_threads[i].state != TH_ZOMBIE) {
                thread_kill(i);
            }
        }
        selftest_wait_users("timeout draining fuzz user process");
    }
}

static void selftest_elf(void) {
    uint64_t free_before = pmm_free_frames();
    uint64_t if_loads_before = g_elf_loads_with_if_enabled;
    static uint64_t uruns_before[SMP_MAX_CPUS];
    selftest_snapshot_user_runs(uruns_before);

    /* Phase 1: Spawn static PIE /BIN/SPAWNER.ELF from FAT16 disk.
     * Exercises R_X86_64_RELATIVE relocation, SysV stack argc/argv/auxv, BSS zeroing,
     * hostile Ring 3 DIMON_SYS_SPAWN checks (/BIN allowlist + max_pages), and concurrent
     * spawning of WORKERA + WORKERB with interrupts ENABLED during spawn. */
    int spid = process_spawn_elf_fs("/BIN/SPAWNER.ELF", 0);
    if (spid <= 0) selftest_fail("elf", "failed to spawn /BIN/SPAWNER.ELF");
    selftest_wait_users("timeout waiting for SPAWNER.ELF and its children");
    if (g_elf_loads_with_if_enabled - if_loads_before < 3ULL) {
        selftest_fail("elf", "ELF spawn did not execute with interrupts enabled (IF=1)");
    }
    if (pmm_free_frames() != free_before || mm_user_global_pages() != 0) {
        selftest_fail("elf", "frame or budget leak after SPAWNER.ELF + concurrent children");
    }

    /* Phase 1b: ASLR randomization (2 runs of ASLRCHK.ELF) + PT_GNU_RELRO enforcement (CRELRO.ELF). */
    if (process_spawn_elf_fs("/BIN/ASLRCHK.ELF", 0) <= 0) selftest_fail("elf", "failed to spawn ASLRCHK #1");
    selftest_wait_users("timeout waiting for ASLRCHK #1");
    if (process_spawn_elf_fs("/BIN/ASLRCHK.ELF", 0) <= 0) selftest_fail("elf", "failed to spawn ASLRCHK #2");
    selftest_wait_users("timeout waiting for ASLRCHK #2");
    if (process_spawn_elf_fs("/BIN/CRELRO.ELF", 0) <= 0) selftest_fail("elf", "failed to spawn CRELRO.ELF");
    selftest_wait_users("timeout waiting for CRELRO.ELF");
    if (pmm_free_frames() != free_before || mm_user_global_pages() != 0) {
        selftest_fail("elf", "frame or budget leak after ASLR/RELRO tests");
    }

    /* Phase 2: Malformed ELF64 corpus (14 hostile files under /BAD). */
    static const struct {
        const char *path;
        int         expect_rc;
    } corpus[] = {
        { "/BAD/TRUNC.ELF",   -DIMON_ENOEXEC },
        { "/BAD/MAGIC.ELF",   -DIMON_ENOEXEC },
        { "/BAD/CLASS32.ELF", -DIMON_ENOEXEC },
        { "/BAD/MACH.ELF",    -DIMON_ENOEXEC },
        { "/BAD/OVERLAP.ELF", -DIMON_ENOEXEC },
        { "/BAD/WXSEG.ELF",   -DIMON_EACCES  },
        { "/BAD/FILESZ.ELF",  -DIMON_ENOEXEC },
        { "/BAD/OFFOVF.ELF",  -DIMON_ENOEXEC },
        { "/BAD/KERNVA.ELF",  -DIMON_EINVAL  },
        { "/BAD/BADREL.ELF",  -DIMON_ENOEXEC },
        { "/BAD/INTERP.ELF",  -DIMON_ENOEXEC },
        { "/BAD/XSTACK.ELF",  -DIMON_EACCES  },
        { "/BAD/RELROWR.ELF", -DIMON_EACCES  },
        { "/BAD/NEEDED.ELF",  -DIMON_ENOEXEC },
    };
    const size_t corpus_n = sizeof(corpus) / sizeof(corpus[0]);
    for (size_t i = 0; i < corpus_n; i++) {
        /* Kernel corpus test bypasses the Ring 3 /BIN/ allowlist to feed /BAD/ files directly to the loader. */
        int rc = process_spawn_elf_fs_internal(corpus[i].path, 0, 0);
        if (rc != corpus[i].expect_rc) {
            serial_printf("[TEST] elf FAIL: %s returned %d, expected %d\n",
                          corpus[i].path, rc, corpus[i].expect_rc);
            selftest_fail("elf", "malformed ELF corpus returned wrong error");
        }
        if (selftest_user_count() != 0 || pmm_free_frames() != free_before) {
            serial_printf("[TEST] elf FAIL: leak or stray proc after %s (before=%llu after=%llu)\n",
                          corpus[i].path, (unsigned long long)free_before,
                          (unsigned long long)pmm_free_frames());
            selftest_fail("elf", "malformed ELF corpus leaked frames");
        }
    }
    serial_printf("[TEST] elf_corpus PASS (%u/%u rejected with expected errno, leak=0)\n",
                  (unsigned)corpus_n, (unsigned)corpus_n);

    /* Phase 3: Deterministic mutation fuzzer (64 mutated variants of valid static PIE). */
    Dimon64DirEnt ent;
    memset(&ent, 0, sizeof(ent));
    int st_rc = g_root_disk ? dimonfs_stat(g_root_disk, "/BIN/SPAWNER.ELF", &ent) : DFS_ERR_NODISK;
    uint8_t *orig = (st_rc == DFS_OK && ent.size >= 64u && ent.size <= ELF_MAX_FILE_SIZE)
                    ? (uint8_t *)kmalloc(ent.size) : NULL;
    uint8_t *mut  = orig ? (uint8_t *)kmalloc(ent.size) : NULL;
    uint32_t actual = 0;
    int rd_rc = (orig && mut) ? dimonfs_read(g_root_disk, "/BIN/SPAWNER.ELF", 0, orig, ent.size, &actual) : -1;
    if (!orig || !mut || rd_rc < 0 || actual != ent.size) {
        selftest_fail("elf", "failed to load /BIN/SPAWNER.ELF for mutation fuzzer");
    }

    uint64_t free_fuzz = pmm_free_frames();
    uint64_t rng = 0xD1A0E1F64C0DE001ULL;
    const uint32_t fuzz_iters = 64u;
    uint32_t rejected = 0u, accepted = 0u;
    static const uint64_t extreme_vals[4] = {
        0ULL,
        0x0000800000000000ULL,
        0xFFFFFFFF80200000ULL,
        0xFFFFFFFFFFFFF000ULL
    };

    for (uint32_t it = 0; it < fuzz_iters; it++) {
        memcpy(mut, orig, actual);
        size_t mlen = actual;
        uint32_t mode = it & 7u;

        if (mode == 0u) {
            /* Flip 1..4 bytes in ELF64 header [0..63]. */
            uint32_t n = 1u + (uint32_t)(selftest_xorshift64(&rng) & 3u);
            for (uint32_t k = 0; k < n; k++) {
                size_t pos = (size_t)(selftest_xorshift64(&rng) % 64u);
                mut[pos] ^= (uint8_t)(1u << (selftest_xorshift64(&rng) & 7u));
            }
        } else if (mode == 1u) {
            /* Flip 1..4 bytes in program header table [64..min(actual, 512)). */
            size_t lim = (actual < 512u) ? actual : 512u;
            uint32_t n = 1u + (uint32_t)(selftest_xorshift64(&rng) & 3u);
            for (uint32_t k = 0; k < n; k++) {
                size_t pos = 64u + (size_t)(selftest_xorshift64(&rng) % (lim - 64u));
                mut[pos] ^= (uint8_t)(0xFFu & (selftest_xorshift64(&rng) | 1u));
            }
        } else if (mode == 2u) {
            /* Overwrite an 8-byte field inside program headers with extreme boundary values. */
            size_t lim = (actual < 448u) ? actual : 448u;
            if (lim > 72u) {
                size_t pos = 64u + ((size_t)(selftest_xorshift64(&rng) % ((lim - 72u) / 8u))) * 8u;
                uint64_t v = extreme_vals[selftest_xorshift64(&rng) & 3u];
                memcpy(mut + pos, &v, sizeof(v));
            }
        } else if (mode == 3u) {
            /* Truncate ELF file to random length [0..actual-1]. */
            mlen = (size_t)(selftest_xorshift64(&rng) % actual);
        } else if (mode == 4u) {
            /* Flip 1..8 bytes anywhere in the image (including PT_DYNAMIC / .rela.dyn). */
            uint32_t n = 1u + (uint32_t)(selftest_xorshift64(&rng) & 7u);
            for (uint32_t k = 0; k < n; k++) {
                size_t pos = (size_t)(selftest_xorshift64(&rng) % actual);
                mut[pos] ^= (uint8_t)(0xFFu & (selftest_xorshift64(&rng) | 1u));
            }
        } else if (mode == 5u) {
            /* Corrupt p_type or p_flags of a random phdr. */
            size_t ph_idx = (size_t)(selftest_xorshift64(&rng) % 6u);
            size_t off = 64u + ph_idx * 56u + ((selftest_xorshift64(&rng) & 1u) ? 4u : 0u);
            if (off + 4u <= actual) {
                uint32_t v = (uint32_t)selftest_xorshift64(&rng);
                memcpy(mut + off, &v, sizeof(v));
            }
        } else if (mode == 6u) {
            /* Corrupt e_entry, e_phoff, e_ehsize, e_phentsize, or e_phnum. */
            size_t hdr_offs[5] = { 24u, 32u, 52u, 54u, 56u };
            size_t off = hdr_offs[selftest_xorshift64(&rng) % 5u];
            if (off == 24u || off == 32u) {
                uint64_t v = extreme_vals[selftest_xorshift64(&rng) & 3u];
                memcpy(mut + off, &v, sizeof(v));
            } else {
                uint16_t v = (uint16_t)selftest_xorshift64(&rng);
                memcpy(mut + off, &v, sizeof(v));
            }
        } else {
            /* Mutate bytes in the upper data/dynamic/reloc region. */
            size_t base = (actual > 512u) ? 512u : 64u;
            uint32_t n = 1u + (uint32_t)(selftest_xorshift64(&rng) & 3u);
            for (uint32_t k = 0; k < n; k++) {
                size_t pos = base + (size_t)(selftest_xorshift64(&rng) % (actual - base));
                mut[pos] ^= (uint8_t)(0xFFu & (selftest_xorshift64(&rng) | 1u));
            }
        }

        int rc = process_spawn_elf_buf("fuzz_elf", "/BIN/FUZZ.ELF", mut, mlen, 0);
        if (rc > 0) {
            accepted++;
            selftest_drain_fuzz_users(300u);
        } else {
            rejected++;
        }

        if (pmm_free_frames() != free_fuzz) {
            serial_printf("[TEST] elf FAIL: fuzz iter=%u leaked frames (before=%llu after=%llu)\n",
                          (unsigned)it, (unsigned long long)free_fuzz, (unsigned long long)pmm_free_frames());
            selftest_fail("elf", "mutation fuzzer leaked frames");
        }
    }

    kfree(mut);
    kfree(orig);

    if (pmm_free_frames() != free_before) {
        selftest_fail("elf", "frame leak after mutation fuzzer cleanup");
    }
    serial_printf("[TEST] elf_fuzz PASS (iters=%u rejected=%u accepted=%u leak=0)\n",
                  (unsigned)fuzz_iters, (unsigned)rejected, (unsigned)accepted);
    uint32_t user_cpus_used = selftest_count_user_cpus(uruns_before);
    serial_printf("[TEST] elf PASS: spawner=OK corpus=%u/%u fuzz=%u leak=0 free_restored=%llu user_cpus_used=%u\n",
                  (unsigned)corpus_n, (unsigned)corpus_n, (unsigned)fuzz_iters,
                  (unsigned long long)free_before, (unsigned)user_cpus_used);
}

static void selftest_nmi(void) {
    uint64_t free_before = pmm_free_frames();

    /* Phase 1: NMI during active copy_to_user / copy_from_user loop (Ring 0). */
    VmmAddressSpace as;
    if (vmm_as_create(&as) != 0) selftest_fail("nmi", "vmm_as_create failed");
    uint64_t pa = pmm_alloc_frame();
    if (!pa) selftest_fail("nmi", "pmm_alloc_frame failed");
    const uintptr_t uva = (uintptr_t)0x0000000040000000ULL;
    if (vmm_as_map_user_page(&as, uva, pa, PTE_WRITABLE | PTE_NX | PTE_OWNED) != 0) {
        selftest_fail("nmi", "map user page failed");
    }
    /* Attach `as` to current thread so timer preemption preserves its CR3 across switches. */
    {
        uintptr_t fl = irq_save();
        Thread *cur = cur_thread();
        cur->as = &as;
        if (vmm_as_switch(&as) != 0) {
            cur->as = vmm_kernel_as();
            irq_restore(fl);
            selftest_fail("nmi", "switch to user AS failed");
        }
        irq_restore(fl);
    }

    uint8_t tx[64], rx[64];
    for (size_t i = 0; i < sizeof(tx); i++) tx[i] = (uint8_t)(0xA0u + i);
    uint64_t nmi0 = g_nmi_count;
    uint32_t t0 = g_ticks_ms;
    uint64_t iters = 0;
    serial_puts("[TEST] nmi_copy_ready\n");
    while (g_nmi_count == nmi0) {
        if (g_ticks_ms - t0 > 15000u) selftest_fail("nmi", "timeout waiting for HMP nmi during copy");
        if (copy_to_user((void *)uva, tx, sizeof(tx)) != 0) {
            selftest_fail("nmi", "copy_to_user spuriously faulted during NMI");
        }
        memset(rx, 0, sizeof(rx));
        if (copy_from_user(rx, (const void *)uva, sizeof(rx)) != 0) {
            selftest_fail("nmi", "copy_from_user spuriously faulted during NMI");
        }
        if (memcmp(tx, rx, sizeof(tx)) != 0) {
            selftest_fail("nmi", "user copy data corrupted across NMI");
        }
        iters++;
    }
    nmi_flush_log();
    {
        uintptr_t fl = irq_save();
        cur_thread()->as = vmm_kernel_as();
        if (vmm_as_switch(vmm_kernel_as()) != 0 || vmm_as_destroy(&as) != 0) {
            irq_restore(fl);
            selftest_fail("nmi", "cleanup after nmi_copy failed");
        }
        irq_restore(fl);
    }
    serial_printf("[TEST] nmi_copy PASS (nmi=%llu iters=%llu)\n",
                  (unsigned long long)(g_nmi_count - nmi0), (unsigned long long)iters);

    /* Phase 2: NMI during an actively running Ring 3 ELF64 user process.
     * Map a read-only flag page at 0x80000000 (above PIE bias range) so NMISPIN.ELF
     * stays in Ring 3 until the HMP NMI arrives (zero timing flake on any TCG host). */
    uint64_t nmi1 = g_nmi_count;
    uint64_t flag_pa = pmm_alloc_frame();
    volatile uint64_t *flag_hh = flag_pa ? (volatile uint64_t *)vmm_phys_to_hhdm(flag_pa) : NULL;
    if (!flag_pa || !flag_hh) selftest_fail("nmi", "alloc flag_pa failed");
    memset((void *)(uintptr_t)flag_hh, 0, PAGE_SIZE);

    int pid = process_spawn_elf_fs_ex("/BIN/NMISPIN.ELF", 0, 1,
                                      (uintptr_t)0x0000000080000000ULL,
                                      flag_pa, PTE_NX | PTE_OWNED);
    if (pid <= 0) {
        pmm_free_frame(flag_pa);
        selftest_fail("nmi", "failed to spawn/map /BIN/NMISPIN.ELF");
    }

    uint32_t t1 = g_ticks_ms;
    while (g_nmi_count == nmi1) {
        if (g_ticks_ms - t1 > 15000u) selftest_fail("nmi", "timeout waiting for HMP nmi during nmi_spin");
        if (selftest_user_count() == 0) selftest_fail("nmi", "nmi_spin exited/died before NMI arrived");
        thread_yield();
    }
    nmi_flush_log();
    *flag_hh = 1ULL;
    selftest_wait_users("timeout waiting for nmi_spin to exit after NMI");
    if (pmm_free_frames() != free_before) {
        selftest_fail("nmi", "frame leak after NMI tests");
    }
    serial_printf("[TEST] nmi PASS: total_nmi=%llu leak=0 free_restored=%llu\n",
                  (unsigned long long)(g_nmi_count - nmi0), (unsigned long long)free_before);
}

static void selftest_fpu(void) {
    uint64_t free_before = pmm_free_frames();
    static uint64_t uruns_before[SMP_MAX_CPUS];
    selftest_snapshot_user_runs(uruns_before);

    /* Verify CR0 (MP=1, EM=0, TS=1, NE=1), CR4 (OSFXSR=1, OSXMMEXCPT=1), and
     * IDT gates 16 (#MF) and 19 (#XM) are properly armed before running user workloads. */
    uint64_t cr0 = 0, cr4 = 0;
    __asm__ volatile("movq %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("movq %%cr4, %0" : "=r"(cr4));
    if ((cr0 & ((1ULL << 1) | (1ULL << 2) | (1ULL << 3) | (1ULL << 5))) !=
        ((1ULL << 1) | (1ULL << 3) | (1ULL << 5))) {
        selftest_fail("fpu", "unexpected CR0 FPU bits (expected MP=1 EM=0 TS=1 NE=1)");
    }
    if ((cr4 & ((1ULL << 9) | (1ULL << 10))) != ((1ULL << 9) | (1ULL << 10))) {
        selftest_fail("fpu", "CR4.OSFXSR or CR4.OSXMMEXCPT not enabled");
    }
    uint64_t idt16_base = (uint64_t)g_idt[16].offset_low
                        | ((uint64_t)g_idt[16].offset_mid << 16)
                        | ((uint64_t)g_idt[16].offset_high << 32);
    uint64_t idt19_base = (uint64_t)g_idt[19].offset_low
                        | ((uint64_t)g_idt[19].offset_mid << 16)
                        | ((uint64_t)g_idt[19].offset_high << 32);
    if (g_idt[16].type_attr != 0x8Eu || g_idt[19].type_attr != 0x8Eu ||
        g_idt[16].selector != 0x08u || g_idt[19].selector != 0x08u ||
        idt16_base != (uint64_t)isr_stub_table[16] ||
        idt19_base != (uint64_t)isr_stub_table[19]) {
        selftest_fail("fpu", "IDT gate 16 (#MF) or 19 (#XM) misconfigured");
    }

    /* Phase 1: Hostile MXCSR & XSAVE header validation unit tests. */
    static uint8_t vbuf[FPU_MAX_SAVE_SIZE] __attribute__((aligned(64)));
    if (fpu_validate_mxcsr(FPU_DEFAULT_MXCSR) != 0 ||
        fpu_validate_mxcsr(0x00003F80u) != 0) {
        selftest_fail("fpu", "fpu_validate_mxcsr rejected valid MXCSR");
    }
    if (fpu_validate_mxcsr(0x00010000u) != -DIMON_EINVAL ||
        fpu_validate_mxcsr(0xFFFF0000u) != -DIMON_EINVAL) {
        selftest_fail("fpu", "fpu_validate_mxcsr accepted reserved MXCSR bits");
    }
    if (fpu_validate_xsave_area(NULL, FPU_MAX_SAVE_SIZE) != -DIMON_EINVAL ||
        fpu_validate_xsave_area(vbuf, (size_t)fpu_save_size() - 1u) != -DIMON_EINVAL) {
        selftest_fail("fpu", "fpu_validate_xsave_area accepted NULL or truncated buffer");
    }

    fpu_init_buffer(vbuf);
    if (fpu_validate_xsave_area(vbuf, (size_t)fpu_save_size()) != 0) {
        selftest_fail("fpu", "fpu_validate_xsave_area rejected clean canonical buffer");
    }

    /* Corrupt embedded MXCSR (offset 24) with reserved bit 16. */
    uint32_t bad_mxcsr = 0x00011F80u;
    memcpy(vbuf + 24, &bad_mxcsr, sizeof(bad_mxcsr));
    if (fpu_validate_xsave_area(vbuf, (size_t)fpu_save_size()) != -DIMON_EINVAL) {
        selftest_fail("fpu", "fpu_validate_xsave_area accepted reserved MXCSR bit");
    }

    if (fpu_use_xsave()) {
        /* Unsupported xstate_bv bits (e.g. AVX-512 bit 5 or bit 62) must be rejected. */
        fpu_init_buffer(vbuf);
        uint64_t bad_bv = fpu_xcr0() | (1ULL << 5);
        memcpy(vbuf + FPU_XSAVE_HDR_OFFSET, &bad_bv, sizeof(bad_bv));
        if (fpu_validate_xsave_area(vbuf, (size_t)fpu_save_size()) != -DIMON_EINVAL) {
            selftest_fail("fpu", "fpu_validate_xsave_area accepted unsupported xstate_bv bit 5");
        }

        fpu_init_buffer(vbuf);
        bad_bv = (1ULL << 62);
        memcpy(vbuf + FPU_XSAVE_HDR_OFFSET, &bad_bv, sizeof(bad_bv));
        if (fpu_validate_xsave_area(vbuf, (size_t)fpu_save_size()) != -DIMON_EINVAL) {
            selftest_fail("fpu", "fpu_validate_xsave_area accepted unsupported xstate_bv bit 62");
        }

        /* Non-zero xcomp_bv (compacted mode bit 63 or reserved bit 0) must be rejected. */
        fpu_init_buffer(vbuf);
        uint64_t bad_comp = (1ULL << 63);
        memcpy(vbuf + FPU_XSAVE_HDR_OFFSET + 8u, &bad_comp, sizeof(bad_comp));
        if (fpu_validate_xsave_area(vbuf, (size_t)fpu_save_size()) != -DIMON_EINVAL) {
            selftest_fail("fpu", "fpu_validate_xsave_area accepted compacted xcomp_bv bit 63");
        }

        fpu_init_buffer(vbuf);
        bad_comp = 1ULL;
        memcpy(vbuf + FPU_XSAVE_HDR_OFFSET + 8u, &bad_comp, sizeof(bad_comp));
        if (fpu_validate_xsave_area(vbuf, (size_t)fpu_save_size()) != -DIMON_EINVAL) {
            selftest_fail("fpu", "fpu_validate_xsave_area accepted non-zero xcomp_bv");
        }

        /* Reserved bytes [16..63] of XSAVE header must be zero. */
        fpu_init_buffer(vbuf);
        vbuf[FPU_XSAVE_HDR_OFFSET + 16u] = 0x01u;
        if (fpu_validate_xsave_area(vbuf, (size_t)fpu_save_size()) != -DIMON_EINVAL) {
            selftest_fail("fpu", "fpu_validate_xsave_area accepted non-zero reserved hdr byte 16");
        }

        fpu_init_buffer(vbuf);
        vbuf[FPU_XSAVE_HDR_OFFSET + 63u] = 0x80u;
        if (fpu_validate_xsave_area(vbuf, (size_t)fpu_save_size()) != -DIMON_EINVAL) {
            selftest_fail("fpu", "fpu_validate_xsave_area accepted non-zero reserved hdr byte 63");
        }
    }
    serial_puts("[TEST] fpu_validate PASS (mxcsr=OK xsave_hdr=OK)\n");

    /* Verify FPU page accounting rejects max_pages=1 cleanly with zero leaks. */
    if (process_spawn_elf_fs("/BIN/FPUCLEAN.ELF", 1ULL) != -DIMON_ENOMEM) {
        selftest_fail("fpu", "spawn with max_pages=1 did not return -DIMON_ENOMEM");
    }
    if (pmm_free_frames() != free_before || mm_user_global_pages() != 0) {
        selftest_fail("fpu", "frame or budget leak after max_pages=1 refusal");
    }

    /* Phase 2: Two concurrent Ring 3 processes fill all x87, SSE, and AVX registers
     * with distinct patterns + distinct MXCSR rounding modes, yield 24x, verify exact
     * preservation, and deliberately poison hardware FPU/SSE/AVX registers on exit. */
    int pa = process_spawn_elf_fs("/BIN/FPUA.ELF", 0);
    int pb = process_spawn_elf_fs("/BIN/FPUB.ELF", 0);
    if (pa <= 0 || pb <= 0) {
        selftest_fail("fpu", "failed to spawn /BIN/FPUA.ELF or /BIN/FPUB.ELF");
    }
    selftest_wait_users("timeout waiting for FPUA.ELF and FPUB.ELF");
    __asm__ volatile("movq %%cr0, %0" : "=r"(cr0));
    if (!(cr0 & (1ULL << 3))) {
        selftest_fail("fpu", "CR0.TS not restored on kernel thread after FPUA/FPUB exit");
    }
    if (pmm_free_frames() != free_before || mm_user_global_pages() != 0) {
        selftest_fail("fpu", "frame or budget leak after concurrent FPUA/FPUB");
    }

    /* Phase 3: Spawn FPUCLEAN.ELF immediately after poisoned workers exit to prove
     * zero register leakage (FCW=0x37F, FTW=0xFFFF, MXCSR=0x1F80, ST/XMM/YMM == 0). */
    int pc = process_spawn_elf_fs("/BIN/FPUCLEAN.ELF", 0);
    if (pc <= 0) {
        selftest_fail("fpu", "failed to spawn /BIN/FPUCLEAN.ELF");
    }
    selftest_wait_users("timeout waiting for FPUCLEAN.ELF");
    if (pmm_free_frames() != free_before || mm_user_global_pages() != 0) {
        selftest_fail("fpu", "frame or budget leak after FPUCLEAN.ELF");
    }

    /* Phase 4: Unmasked SIMD (#XM, Vector 19) and x87 (#MF, Vector 16) crashers run
     * alongside a healthy FPUA.ELF worker; only the crashers die, zero leaks. */
    int p_ok = process_spawn_elf_fs("/BIN/FPUA.ELF", 0);
    int p_xm = process_spawn_elf_fs("/BIN/CXM.ELF", 0);
    int p_mf = process_spawn_elf_fs("/BIN/CMF.ELF", 0);
    if (p_ok <= 0 || p_xm <= 0 || p_mf <= 0) {
        selftest_fail("fpu", "failed to spawn FPUA.ELF, CXM.ELF, or CMF.ELF");
    }
    selftest_wait_users("timeout waiting for FPUA.ELF + CXM.ELF + CMF.ELF");

    __asm__ volatile("movq %%cr0, %0" : "=r"(cr0));
    if (!(cr0 & (1ULL << 3))) {
        selftest_fail("fpu", "CR0.TS not active on kernel thread after #XM/#MF crashers");
    }
    if (selftest_user_count() != 0 || g_user_proc_count != 0 || mm_user_global_pages() != 0) {
        selftest_fail("fpu", "stray user process or non-zero global budget after fpu suite");
    }
    if (pmm_free_frames() != free_before) {
        serial_printf("[TEST] fpu FAIL: frame leak before=%llu after=%llu\n",
                      (unsigned long long)free_before, (unsigned long long)pmm_free_frames());
        selftest_fail("fpu", "frame leak after FPU test suite");
    }
    uint32_t user_cpus_used = selftest_count_user_cpus(uruns_before);
    serial_printf("[TEST] fpu PASS: mode=%s avx=%s save_size=%u validate=OK concurrent=OK clean=OK fp_crash=OK leak=0 free_restored=%llu user_cpus_used=%u\n",
                  fpu_use_xsave() ? "XSAVE" : "FXSAVE",
                  fpu_has_avx() ? "ON" : "OFF",
                  (unsigned)fpu_save_size(),
                  (unsigned long long)free_before,
                  (unsigned)user_cpus_used);
}

static int g_fake_rng_calls_a = 0;
static int g_fake_rng_calls_b = 0;

static int fake_rng_always_zero(uint64_t *out) {
    g_fake_rng_calls_a++;
    *out = 0ULL;
    return 1;
}

static int fake_rng_always_ones(uint64_t *out) {
    g_fake_rng_calls_a++;
    *out = ~0ULL;
    return 1;
}

static int fake_rng_always_zero_b(uint64_t *out) {
    g_fake_rng_calls_b++;
    *out = 0ULL;
    return 1;
}

static int fake_rng_good_b(uint64_t *out) {
    g_fake_rng_calls_b++;
    *out = 0x123456789ABCDEF0ULL;
    return 1;
}

static int fake_rng_retry_then_good(uint64_t *out) {
    g_fake_rng_calls_a++;
    if (g_fake_rng_calls_a == 1 || g_fake_rng_calls_a == 2) {
        *out = ~0ULL;
        return 1;
    }
    if (g_fake_rng_calls_a == 3) {
        *out = 0ULL;
        return 1;
    }
    *out = 0xCAFEBABE11223344ULL;
    return 1;
}

static void selftest_step0(DimonSystem *vm) {
    /* Part 1: Verify arch_random_u64 rejects 0 and ~0ULL (AMD erratum) and falls back cleanly. */
    int saved_warned = g_hw_rng_fallback_warned;
    g_hw_rng_fallback_warned = 0;

    /* 1a. RDSEED returns 0 (all 16 retries rejected) -> falls through to valid RDRAND. */
    g_fake_rng_calls_a = 0;
    g_fake_rng_calls_b = 0;
    int used_fb = 1;
    uint64_t v1 = arch_random_u64_with_ops(fake_rng_always_zero, fake_rng_good_b, &used_fb);
    if (g_fake_rng_calls_a != 16 || g_fake_rng_calls_b != 1 || used_fb != 0 ||
        v1 != 0x123456789ABCDEF0ULL) {
        selftest_fail("step0", "RDSEED=0 rejection or RDRAND fallthrough failed");
    }

    /* 1b. RDSEED returns ~0ULL and RDRAND returns 0 -> both rejected 16x -> weak PRNG fallback. */
    g_fake_rng_calls_a = 0;
    g_fake_rng_calls_b = 0;
    used_fb = 0;
    uint64_t v2 = arch_random_u64_with_ops(fake_rng_always_ones, fake_rng_always_zero_b, &used_fb);
    uint64_t v3 = arch_random_u64_with_ops(fake_rng_always_ones, fake_rng_always_zero_b, &used_fb);
    if (g_fake_rng_calls_a != 32 || g_fake_rng_calls_b != 32 || used_fb != 1 ||
        !g_hw_rng_fallback_warned || v2 == v3) {
        selftest_fail("step0", "RDSEED=~0/RDRAND=0 rejection or weak PRNG fallback failed");
    }

    /* 1c. Transient ~0ULL and 0ULL retries succeed once valid hardware entropy arrives. */
    g_fake_rng_calls_a = 0;
    used_fb = 1;
    uint64_t v4 = arch_random_u64_with_ops(fake_rng_retry_then_good, NULL, &used_fb);
    if (g_fake_rng_calls_a != 4 || used_fb != 0 || v4 != 0xCAFEBABE11223344ULL) {
        selftest_fail("step0", "RDSEED transient bad-value retry failed");
    }

    g_hw_rng_fallback_warned = saved_warned;
    serial_puts("[TEST] rng_erratum PASS (reject_0=OK reject_all1=OK retry=OK fallback=OK)\n");

    /* Part 2: Concurrent desktop dimonfs writes/mkdir/remove/list/stat/ATA-flush while
     * Ring 3 user processes repeatedly spawn /BIN/WORKERA.ELF (0 corruption, 0 leaks). */
    if (!vm || !vm->disk_writable) {
        selftest_fail("step0", "writable ATA disk required for concurrent dimonfs race test");
    }

    uint64_t free_before = pmm_free_frames();
    uint64_t acq_before  = atomic_load_relaxed(&g_legacy_mutex.acquires);
    uint64_t cont_before = atomic_load_relaxed(&g_legacy_mutex.contentions);
    static uint64_t uruns_before[SMP_MAX_CPUS];
    selftest_snapshot_user_runs(uruns_before);
    DimonDisk *dk = (DimonDisk *)vm;

    static uint8_t tx0[700];
    static uint8_t tx1[1100];
    static uint8_t rx[1200];

    int mrc = dimonfs_mkdir(dk, "/RACE");
    if (mrc != DFS_OK && mrc != DFS_ERR_EXISTS) {
        selftest_fail("step0", "dimonfs_mkdir /RACE failed");
    }

    /* S0.8: Hold dimonfs_lock across a thread_yield() inside dimonfs_write_locked()
     * so concurrent Ring 3 ELF spawns deterministically contend on the lock. */
    dimonfs_set_write_yield_hook(1);

    int sp1 = process_spawn_elf_fs("/BIN/FSPAWNR.ELF", 0);
    int sp2 = process_spawn_elf_fs("/BIN/FSPAWNR.ELF", 0);
    if (sp1 <= 0 || sp2 <= 0) {
        dimonfs_set_write_yield_hook(0);
        selftest_fail("step0", "failed to spawn /BIN/FSPAWNR.ELF workers");
    }

    uint32_t writes = 0;
    uint32_t start_ms = g_ticks_ms;
    while (writes < 16u || selftest_user_count() > 0) {
        if (g_ticks_ms - start_ms > 20000u) {
            selftest_fail("step0", "timeout during concurrent desktop writes + ELF spawn");
        }
        uint8_t tag = (uint8_t)(0x21u + (writes & 0x3Fu));
        for (size_t i = 0; i < sizeof(tx0); i++) tx0[i] = (uint8_t)(tag ^ (i * 5u));
        for (size_t i = 0; i < sizeof(tx1); i++) tx1[i] = (uint8_t)((tag + 0x5Au) ^ (i * 3u));

        if (dimonfs_write(dk, "/RACE/F0.TXT", tx0, (uint32_t)sizeof(tx0), 1, 1) != DFS_OK) {
            selftest_fail("step0", "concurrent dimonfs_write /RACE/F0.TXT failed");
        }
        thread_yield();
        if (dimonfs_write(dk, "/RACE/F1.TXT", tx1, (uint32_t)sizeof(tx1), 1, 1) != DFS_OK) {
            selftest_fail("step0", "concurrent dimonfs_write /RACE/F1.TXT failed");
        }
        if (dimonfs_write(dk, "/RACE/TMP.TXT", tx0, 128u, 1, 1) != DFS_OK) {
            selftest_fail("step0", "concurrent dimonfs_write /RACE/TMP.TXT failed");
        }

        Dimon64DirEnt ent;
        if (dimonfs_stat(dk, "/RACE/F0.TXT", &ent) != DFS_OK || ent.size != sizeof(tx0)) {
            selftest_fail("step0", "concurrent dimonfs_stat /RACE/F0.TXT mismatch");
        }
        int listed = 0;
        for (uint32_t idx = 0; idx < 16u; idx++) {
            if (dimonfs_list(dk, "/RACE", idx, &ent) != DFS_OK) break;
            listed++;
        }
        if (listed < 3) {
            selftest_fail("step0", "concurrent dimonfs_list /RACE missing entries");
        }

        uint32_t sz = 0;
        memset(rx, 0, sizeof(rx));
        if (dimonfs_read(dk, "/RACE/F0.TXT", 0, rx, sizeof(tx0), &sz) != (int)sizeof(tx0) ||
            sz != sizeof(tx0) || memcmp(rx, tx0, sizeof(tx0)) != 0) {
            selftest_fail("step0", "data corruption detected in /RACE/F0.TXT");
        }
        memset(rx, 0, sizeof(rx));
        if (dimonfs_read(dk, "/RACE/F1.TXT", 0, rx, sizeof(tx1), &sz) != (int)sizeof(tx1) ||
            sz != sizeof(tx1) || memcmp(rx, tx1, sizeof(tx1)) != 0) {
            selftest_fail("step0", "data corruption detected in /RACE/F1.TXT");
        }
        if (dimonfs_remove(dk, "/RACE/TMP.TXT") != DFS_OK) {
            selftest_fail("step0", "concurrent dimonfs_remove /RACE/TMP.TXT failed");
        }
        if (dimonfs_sync(dk) != DFS_OK) {
            selftest_fail("step0", "concurrent dimonfs_sync failed");
        }
        writes++;
        thread_yield();
    }

    selftest_wait_users("timeout waiting for step0 spawners to finish");
    dimonfs_set_write_yield_hook(0);

    /* Final readback verification after all concurrent user processes exited. */
    uint32_t fsz = 0;
    if (dimonfs_read(dk, "/RACE/F0.TXT", 0, rx, sizeof(tx0), &fsz) != (int)sizeof(tx0) ||
        memcmp(rx, tx0, sizeof(tx0)) != 0) {
        selftest_fail("step0", "final readback mismatch in /RACE/F0.TXT");
    }
    if (dimonfs_read(dk, "/RACE/F1.TXT", 0, rx, sizeof(tx1), &fsz) != (int)sizeof(tx1) ||
        memcmp(rx, tx1, sizeof(tx1)) != 0) {
        selftest_fail("step0", "final readback mismatch in /RACE/F1.TXT");
    }
    if (dimonfs_remove(dk, "/RACE/F0.TXT") != DFS_OK ||
        dimonfs_remove(dk, "/RACE/F1.TXT") != DFS_OK ||
        dimonfs_remove(dk, "/RACE") != DFS_OK) {
        selftest_fail("step0", "cleanup of /RACE directory failed");
    }

    if (selftest_user_count() != 0 || g_user_proc_count != 0 || mm_user_global_pages() != 0) {
        selftest_fail("step0", "stray user process or budget leak after step0");
    }
    if (pmm_free_frames() != free_before) {
        serial_printf("[TEST] step0 FAIL: frame leak before=%llu after=%llu\n",
                      (unsigned long long)free_before, (unsigned long long)pmm_free_frames());
        selftest_fail("step0", "frame leak after step0");
    }
    uint64_t acq_delta  = atomic_load_relaxed(&g_legacy_mutex.acquires) - acq_before;
    uint64_t cont_delta = atomic_load_relaxed(&g_legacy_mutex.contentions) - cont_before;
    if (acq_delta < 100ULL) {
        selftest_fail("step0", "dimonfs_lock acquisition count unexpectedly low");
    }
    if (cont_delta == 0ULL) {
        selftest_fail("step0", "S0.8: dimonfs_lock contentions == 0 (race hook did not trigger contention)");
    }
    uint32_t user_cpus_used = selftest_count_user_cpus(uruns_before);
    serial_printf("[TEST] step0 PASS: rng=OK fs_race=OK writes=%u lock_acquires=%llu contentions=%llu leak=0 free_restored=%llu user_cpus_used=%u\n",
                  (unsigned)writes,
                  (unsigned long long)acq_delta,
                  (unsigned long long)cont_delta,
                  (unsigned long long)free_before,
                  (unsigned)user_cpus_used);
}

static void st_wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void st_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void st_wr64(uint8_t *p, uint64_t v) {
    st_wr32(p, (uint32_t)(v & 0xFFFFFFFFULL));
    st_wr32(p + 4, (uint32_t)(v >> 32));
}

static void st_fix_csum(uint8_t *buf, size_t len, size_t csum_off) {
    buf[csum_off] = 0u;
    uint8_t sum = 0u;
    for (size_t i = 0; i < len; i++) sum = (uint8_t)(sum + buf[i]);
    buf[csum_off] = (uint8_t)(0u - sum);
}

static void selftest_acpi_apic(void) {
    static uint8_t  buf[256];
    static AcpiInfo parsed;
    static uint64_t addrs[16];
    AcpiRsdpInfo    rsdp;
    uint32_t        neg_ok = 0;

    /* 1. MMIO policy, IA32_PAT MSR, RAM-only HHDM, and vmm_map_mmio checks. */
    if (vmm_pat_supported()) {
        if (vmm_pat_msr_value() != MSR_IA32_PAT_VALUE) {
            selftest_fail("acpi_apic", "IA32_PAT MSR value mismatch");
        }
    }
    uint64_t lfb_pte = vmm_query_pte(g_lfb_virt);
    if (!(lfb_pte & PTE_PRESENT) || !(lfb_pte & PTE_WRITABLE) ||
        !(lfb_pte & PTE_NX) || (lfb_pte & PTE_USER)) {
        selftest_fail("acpi_apic", "LFB PTE missing RW+NX or has PTE_USER");
    }
    if (vmm_pat_supported()) {
        if (!(lfb_pte & PTE_PAT) || (lfb_pte & (PTE_PCD | PTE_PWT))) {
            selftest_fail("acpi_apic", "LFB PTE is not PAT[4]=WC");
        }
    }
    if (vmm_phys_to_hhdm(0xFEE00000ULL) != NULL ||
        vmm_phys_to_hhdm(0xFEC00000ULL) != NULL ||
        vmm_phys_to_hhdm(0xFED00000ULL) != NULL ||
        vmm_hhdm_range_mapped(0xFEE00000ULL, PAGE_SIZE) != 0 ||
        vmm_query_pte((uintptr_t)(HHDM_VIRT_BASE + 0xFEE00000ULL)) != 0ULL) {
        selftest_fail("acpi_apic", "MMIO hole unexpectedly mapped in HHDM");
    }
    if (vmm_map_mmio(0xFEE00000ULL, 0u, VMM_CACHE_UC) != NULL)
        selftest_fail("acpi_apic", "vmm_map_mmio accepted size=0");
    neg_ok++;
    if (vmm_map_mmio(0xFEE00000ULL, (size_t)(MMIO_MAX_SINGLE + PAGE_SIZE), VMM_CACHE_UC) != NULL)
        selftest_fail("acpi_apic", "vmm_map_mmio accepted size > MMIO_MAX_SINGLE");
    neg_ok++;
    if (vmm_map_mmio(UINT64_MAX - 0x100ULL, PAGE_SIZE, VMM_CACHE_UC) != NULL)
        selftest_fail("acpi_apic", "vmm_map_mmio accepted phys+size overflow");
    neg_ok++;
    if (vmm_map_mmio(0x0010000000000000ULL, PAGE_SIZE, VMM_CACHE_UC) != NULL)
        selftest_fail("acpi_apic", "vmm_map_mmio accepted physical address > PTE_ADDR_MASK");
    neg_ok++;
    if (vmm_map_mmio(0xFEE00000ULL, PAGE_SIZE, (VmmCacheType)99) != NULL)
        selftest_fail("acpi_apic", "vmm_map_mmio accepted invalid cache_type");
    neg_ok++;

    /* S0.2: Hostile LAPIC/IOAPIC/HPET addresses pointing into usable RAM must be rejected. */
    uint64_t ram_frame = pmm_alloc_frame();
    if (!ram_frame) selftest_fail("acpi_apic", "pmm_alloc_frame failed for S0.2 test");
    if (vmm_map_mmio(ram_frame, PAGE_SIZE, VMM_CACHE_UC) != NULL)
        selftest_fail("acpi_apic", "S0.2: vmm_map_mmio accepted usable RAM");
    neg_ok++;
    if (vmm_map_mmio(ram_frame, PAGE_SIZE, VMM_CACHE_WC) != NULL)
        selftest_fail("acpi_apic", "S0.2: vmm_map_mmio WC accepted usable RAM");
    neg_ok++;
    if (vmm_map_mmio(0x00100000ULL, PAGE_SIZE, VMM_CACHE_UC) != NULL)
        selftest_fail("acpi_apic", "S0.2: vmm_map_mmio accepted low usable RAM 0x100000");
    neg_ok++;

    /* Crafted MADT with LAPIC pointing into usable RAM -> rejected. */
    memset(buf, 0, 96u);
    memcpy(buf, "APIC", 4u);
    st_wr32(buf + 4, 56u);
    st_wr32(buf + 36, (uint32_t)ram_frame);
    buf[44] = 1u; buf[45] = 12u; st_wr32(buf + 48, 0xFEC00000u); st_wr32(buf + 52, 0u);
    st_fix_csum(buf, 56u, 9u);
    if (acpi_parse_madt(buf, 56u, &parsed) != ACPI_ERR_INVALID)
        selftest_fail("acpi_apic", "S0.2: MADT LAPIC pointing into usable RAM not rejected");
    neg_ok++;

    /* Crafted MADT with IOAPIC pointing into usable RAM -> rejected. */
    st_wr32(buf + 36, 0xFEE00000u);
    st_wr32(buf + 48, (uint32_t)ram_frame);
    st_fix_csum(buf, 56u, 9u);
    if (acpi_parse_madt(buf, 56u, &parsed) != ACPI_ERR_INVALID)
        selftest_fail("acpi_apic", "S0.2: MADT IOAPIC pointing into usable RAM not rejected");
    neg_ok++;

    /* Crafted HPET pointing into usable RAM -> rejected. */
    memset(buf, 0, 64u);
    memcpy(buf, "HPET", 4u);
    st_wr32(buf + 4, 56u);
    buf[40] = 0u;
    st_wr64(buf + 44, ram_frame);
    st_fix_csum(buf, 56u, 9u);
    if (acpi_parse_hpet(buf, 56u, &parsed) != ACPI_ERR_INVALID)
        selftest_fail("acpi_apic", "S0.2: HPET pointing into usable RAM not rejected");
    neg_ok++;
    pmm_free_frame(ram_frame);

    /* S0.2: Table straddling a real RAM/Reserved boundary must be rejected by acpi_map_window & vmm_map_mmio. */
    int straddle_tested = 0;
    uint32_t n_spans = vmm_hhdm_span_count();
    for (uint32_t i = 0; i < n_spans; i++) {
        uint64_t sp_s = 0, sp_e = 0;
        if (vmm_hhdm_get_span(i, &sp_s, &sp_e) == 0 && sp_e > sp_s + 64ULL) {
            if (!vmm_hhdm_range_mapped(sp_e, 64u)) {
                uint64_t straddle_pa = sp_e - 16ULL;
                if (acpi_test_map_window(straddle_pa, 64u) == 0)
                    selftest_fail("acpi_apic", "S0.2: acpi_map_window accepted RAM/Reserved straddling range");
                if (vmm_map_mmio(straddle_pa, 64u, VMM_CACHE_UC) != NULL)
                    selftest_fail("acpi_apic", "S0.2: vmm_map_mmio accepted RAM/Reserved straddling range");
                straddle_tested = 1;
                neg_ok += 2u;
                break;
            }
        }
    }
    if (!straddle_tested) selftest_fail("acpi_apic", "S0.2: could not locate RAM/Reserved boundary");

    /* S0.3: vmm_map_mmio + vmm_unmap_mmio unmaps PTE, flushes TLB, and returns VA range for reuse. */
    void *test_mmio = vmm_map_mmio(0xFEE00000ULL, PAGE_SIZE, VMM_CACHE_UC);
    if (!test_mmio) selftest_fail("acpi_apic", "vmm_map_mmio UC test mapping failed");
    uintptr_t test_va = (uintptr_t)test_mmio;
    if (test_va < MMIO_VIRT_BASE || test_va >= MMIO_VIRT_BASE + MMIO_VIRT_SIZE) {
        selftest_fail("acpi_apic", "vmm_map_mmio returned VA outside MMIO window");
    }
    uint64_t mm_pte = vmm_query_pte(test_va);
    if (!(mm_pte & PTE_PRESENT) || !(mm_pte & PTE_WRITABLE) || !(mm_pte & PTE_NX) ||
        (mm_pte & PTE_USER) || !(mm_pte & PTE_PCD) || !(mm_pte & PTE_PWT) || (mm_pte & PTE_PAT)) {
        selftest_fail("acpi_apic", "vmm_map_mmio UC PTE flags incorrect");
    }
    if (vmm_query_pte(test_va + PAGE_SIZE) != 0ULL) {
        selftest_fail("acpi_apic", "vmm_map_mmio trailing guard page is not unmapped");
    }
    if (vmm_unmap_mmio(test_mmio, PAGE_SIZE) != 0) {
        selftest_fail("acpi_apic", "S0.3: vmm_unmap_mmio failed on valid mapping");
    }
    if (vmm_query_pte(test_va) != 0ULL) {
        selftest_fail("acpi_apic", "S0.3: PTE still present after vmm_unmap_mmio");
    }
    if (vmm_unmap_mmio(test_mmio, PAGE_SIZE) == 0) {
        selftest_fail("acpi_apic", "S0.3: double vmm_unmap_mmio unexpectedly succeeded");
    }
    neg_ok++;
    void *reused_mmio = vmm_map_mmio(0xFEE00000ULL, PAGE_SIZE, VMM_CACHE_UC);
    if (reused_mmio != test_mmio) {
        selftest_fail("acpi_apic", "S0.3: unmapped MMIO VA slot was not returned to allocator");
    }
    if (vmm_unmap_mmio(reused_mmio, PAGE_SIZE) != 0) {
        selftest_fail("acpi_apic", "S0.3: second vmm_unmap_mmio failed");
    }

    /* S0.3 (1E-3): vmm_unmap_mmio must ONLY accept the exact (va, size) pair returned by vmm_map_mmio. */
    void *mmio2 = vmm_map_mmio(0xFEE00000ULL, 2u * PAGE_SIZE, VMM_CACHE_UC);
    if (!mmio2) selftest_fail("acpi_apic", "S0.3: 2-page vmm_map_mmio failed");
    uintptr_t mmio2_va = (uintptr_t)mmio2;
    if (vmm_unmap_mmio(mmio2, PAGE_SIZE) == 0 ||
        vmm_unmap_mmio(mmio2, 3u * PAGE_SIZE) == 0 ||
        vmm_unmap_mmio((uint8_t *)mmio2 + 16u, 2u * PAGE_SIZE) == 0 ||
        vmm_unmap_mmio((uint8_t *)mmio2 + PAGE_SIZE, PAGE_SIZE) == 0) {
        selftest_fail("acpi_apic", "S0.3: mismatched vmm_unmap_mmio (smaller/larger/shifted) unexpectedly succeeded");
    }
    neg_ok += 4u;
    /* Both PTEs must remain live after rejected unmaps. */
    if (!(vmm_query_pte(mmio2_va) & PTE_PRESENT) ||
        !(vmm_query_pte(mmio2_va + PAGE_SIZE) & PTE_PRESENT)) {
        selftest_fail("acpi_apic", "S0.3: rejected vmm_unmap_mmio corrupted live PTEs");
    }
    if (vmm_unmap_mmio(mmio2, 2u * PAGE_SIZE) != 0) {
        selftest_fail("acpi_apic", "S0.3: exact 2-page vmm_unmap_mmio failed");
    }
    if (vmm_query_pte(mmio2_va) != 0ULL || vmm_query_pte(mmio2_va + PAGE_SIZE) != 0ULL) {
        selftest_fail("acpi_apic", "S0.3: PTEs still present after exact 2-page unmap");
    }

    /* 2. Hostile crafted RSDP validation tests. */
    memset(buf, 0, 64u);
    memcpy(buf, "RSD PTR ", 8u);
    buf[15] = 0u; /* ACPI 1.0 */
    st_wr32(buf + 16, 0x000F0000u);
    st_fix_csum(buf, 20u, 8u);
    if (acpi_validate_rsdp(buf, 20u, &rsdp) != ACPI_OK || rsdp.use_xsdt != 0 || rsdp.rsdt_phys != 0xF0000ULL)
        selftest_fail("acpi_apic", "valid ACPI 1.0 RSDP rejected");
    if (acpi_validate_rsdp(buf, 19u, &rsdp) != ACPI_ERR_TRUNCATED)
        selftest_fail("acpi_apic", "truncated RSDP not rejected");
    neg_ok++;
    buf[7] = 'X';
    if (acpi_validate_rsdp(buf, 20u, &rsdp) != ACPI_ERR_SIG)
        selftest_fail("acpi_apic", "bad RSDP signature not rejected");
    neg_ok++;
    buf[7] = ' ';
    buf[8] ^= 1u;
    if (acpi_validate_rsdp(buf, 20u, &rsdp) != ACPI_ERR_CHECKSUM)
        selftest_fail("acpi_apic", "bad RSDP v1 checksum not rejected");
    neg_ok++;
    buf[15] = 1u; /* undefined rev 1 */
    st_fix_csum(buf, 20u, 8u);
    if (acpi_validate_rsdp(buf, 36u, &rsdp) != ACPI_ERR_INVALID)
        selftest_fail("acpi_apic", "RSDP rev=1 not rejected");
    neg_ok++;

    /* Valid ACPI 2.0 RSDP + hostile mutations. */
    memset(buf, 0, 64u);
    memcpy(buf, "RSD PTR ", 8u);
    buf[15] = 2u;
    st_wr32(buf + 16, 0x000F0000u);
    st_wr32(buf + 20, 36u);
    st_wr64(buf + 24, 0x000000000F77D000ULL);
    st_fix_csum(buf, 20u, 8u);
    st_fix_csum(buf, 36u, 32u);
    if (acpi_validate_rsdp(buf, 36u, &rsdp) != ACPI_OK || rsdp.use_xsdt != 1 || rsdp.xsdt_phys != 0xF77D000ULL)
        selftest_fail("acpi_apic", "valid ACPI 2.0 RSDP rejected");
    if (acpi_validate_rsdp(buf, 35u, &rsdp) != ACPI_ERR_TRUNCATED)
        selftest_fail("acpi_apic", "truncated ACPI 2.0 RSDP not rejected");
    neg_ok++;
    buf[32] ^= 1u;
    if (acpi_validate_rsdp(buf, 36u, &rsdp) != ACPI_ERR_CHECKSUM)
        selftest_fail("acpi_apic", "bad ACPI 2.0 extended checksum not rejected");
    neg_ok++;
    st_wr32(buf + 20, 64u); /* length > avail_len */
    st_fix_csum(buf, 20u, 8u);
    st_fix_csum(buf, 64u, 32u);
    if (acpi_validate_rsdp(buf, 36u, &rsdp) != ACPI_ERR_LENGTH)
        selftest_fail("acpi_apic", "RSDP length overflow not rejected");
    neg_ok++;
    st_wr32(buf + 20, 20u); /* length < 36 */
    st_fix_csum(buf, 20u, 8u);
    if (acpi_validate_rsdp(buf, 36u, &rsdp) != ACPI_ERR_LENGTH)
        selftest_fail("acpi_apic", "RSDP length < 36 not rejected");
    neg_ok++;
    st_wr32(buf + 20, 36u);
    st_wr32(buf + 16, 0u);
    st_wr64(buf + 24, 0ULL);
    st_fix_csum(buf, 20u, 8u);
    st_fix_csum(buf, 36u, 32u);
    if (acpi_validate_rsdp(buf, 36u, &rsdp) != ACPI_ERR_INVALID)
        selftest_fail("acpi_apic", "RSDP with zero XSDT and RSDT not rejected");
    neg_ok++;

    /* 3. Hostile crafted XSDT / RSDT tests. */
    uint32_t cnt = 0;
    memset(buf, 0, 64u);
    memcpy(buf, "XSDT", 4u);
    st_wr32(buf + 4, 52u); /* 36 + 2 * 8 */
    st_wr64(buf + 36, 0x00100000ULL);
    st_wr64(buf + 44, 0x00200000ULL);
    st_fix_csum(buf, 52u, 9u);
    if (acpi_parse_root_sdt(buf, 52u, 1, addrs, 16u, &cnt) != ACPI_OK || cnt != 2u)
        selftest_fail("acpi_apic", "valid crafted XSDT rejected");
    buf[0] = 'F';
    if (acpi_parse_root_sdt(buf, 52u, 1, addrs, 16u, &cnt) != ACPI_ERR_SIG)
        selftest_fail("acpi_apic", "bad XSDT signature not rejected");
    neg_ok++;
    buf[0] = 'X';
    buf[9] ^= 1u;
    if (acpi_parse_root_sdt(buf, 52u, 1, addrs, 16u, &cnt) != ACPI_ERR_CHECKSUM)
        selftest_fail("acpi_apic", "bad XSDT checksum not rejected");
    neg_ok++;
    st_wr32(buf + 4, 128u); /* length > buf_len */
    if (acpi_parse_root_sdt(buf, 52u, 1, addrs, 16u, &cnt) != ACPI_ERR_LENGTH)
        selftest_fail("acpi_apic", "XSDT length overflow not rejected");
    neg_ok++;
    st_wr32(buf + 4, 41u); /* 36 + 5 trailing partial bytes */
    st_fix_csum(buf, 41u, 9u);
    if (acpi_parse_root_sdt(buf, 52u, 1, addrs, 16u, &cnt) != ACPI_ERR_TRUNCATED)
        selftest_fail("acpi_apic", "XSDT trailing partial entry not rejected");
    neg_ok++;
    st_wr32(buf + 4, 52u);
    st_wr64(buf + 36, 0x00100000ULL);
    st_wr64(buf + 44, 0x00100000ULL); /* S0.7: duplicate child pointer skipped with warning */
    st_fix_csum(buf, 52u, 9u);
    if (acpi_parse_root_sdt(buf, 52u, 1, addrs, 16u, &cnt) != ACPI_OK || cnt != 1u || addrs[0] != 0x00100000ULL)
        selftest_fail("acpi_apic", "S0.7: duplicate XSDT child pointer was not deduplicated cleanly");
    neg_ok++;
    st_wr64(buf + 44, 0ULL); /* null child pointer */
    st_fix_csum(buf, 52u, 9u);
    if (acpi_parse_root_sdt(buf, 52u, 1, addrs, 16u, &cnt) != ACPI_ERR_INVALID)
        selftest_fail("acpi_apic", "XSDT null child pointer not rejected");
    neg_ok++;

    /* 4. Hostile crafted MADT tests + positive x2APIC Type 9/10 + Type 5 test. */
    memset(buf, 0, 256u);
    memcpy(buf, "APIC", 4u);
    st_wr32(buf + 36, 0xFEE00000u);
    st_wr32(buf + 40, 1u);
    uint32_t off = 44u;
    /* Type 0 (LAPIC, 8 B) */
    buf[off + 0] = 0u; buf[off + 1] = 8u; buf[off + 2] = 0u; buf[off + 3] = 0u; st_wr32(buf + off + 4, 1u);
    off += 8u;
    /* Type 1 (IOAPIC, 12 B) */
    buf[off + 0] = 1u; buf[off + 1] = 12u; buf[off + 2] = 0u; st_wr32(buf + off + 4, 0xFEC00000u); st_wr32(buf + off + 8, 0u);
    off += 12u;
    /* Type 2 (ISO IRQ 0 -> GSI 2, 10 B) */
    buf[off + 0] = 2u; buf[off + 1] = 10u; buf[off + 2] = 0u; buf[off + 3] = 0u; st_wr32(buf + off + 4, 2u); st_wr16(buf + off + 8, 0u);
    off += 10u;
    /* Type 4 (LAPIC NMI LINT1, 6 B) */
    buf[off + 0] = 4u; buf[off + 1] = 6u; buf[off + 2] = 0xFFu; st_wr16(buf + off + 3, 5u); buf[off + 5] = 1u;
    off += 6u;
    /* Type 5 (LAPIC 64-bit address override, 12 B) */
    buf[off + 0] = 5u; buf[off + 1] = 12u; st_wr64(buf + off + 4, 0x00000000FEE01000ULL);
    off += 12u;
    /* Type 9 (x2APIC CPU, 16 B) */
    buf[off + 0] = 9u; buf[off + 1] = 16u; st_wr32(buf + off + 4, 0x102u); st_wr32(buf + off + 8, 1u); st_wr32(buf + off + 12, 7u);
    off += 16u;
    /* Type 10 (x2APIC NMI LINT1, 12 B) */
    buf[off + 0] = 10u; buf[off + 1] = 12u; st_wr16(buf + off + 2, 5u); st_wr32(buf + off + 4, 0xFFFFFFFFu); buf[off + 8] = 1u;
    off += 12u;
    /* Unknown future type 0x7F (6 B) -> must be safely skipped */
    buf[off + 0] = 0x7Fu; buf[off + 1] = 6u;
    off += 6u;
    st_wr32(buf + 4, off);
    st_fix_csum(buf, off, 9u);

    memset(&parsed, 0, sizeof(parsed));
    if (acpi_parse_madt(buf, off, &parsed) != ACPI_OK ||
        parsed.lapic_phys != 0xFEE01000ULL || parsed.cpu_count != 2u ||
        parsed.cpus[1].is_x2apic != 1u || parsed.cpus[1].apic_id != 0x102u ||
        parsed.ioapic_count != 1u || parsed.iso_count != 1u || parsed.nmi_count != 2u ||
        parsed.nmis[1].is_x2apic != 1u) {
        selftest_fail("acpi_apic", "valid crafted MADT (with Type 5/9/10) rejected or misparsed");
    }

    /* Hostile MADT mutations: */
    if (acpi_parse_madt(buf, 43u, &parsed) != ACPI_ERR_TRUNCATED)
        selftest_fail("acpi_apic", "truncated MADT header not rejected");
    neg_ok++;
    buf[3] = 'X';
    if (acpi_parse_madt(buf, off, &parsed) != ACPI_ERR_SIG)
        selftest_fail("acpi_apic", "bad MADT signature not rejected");
    neg_ok++;
    buf[3] = 'C';
    buf[9] ^= 1u;
    if (acpi_parse_madt(buf, off, &parsed) != ACPI_ERR_CHECKSUM)
        selftest_fail("acpi_apic", "bad MADT checksum not rejected");
    neg_ok++;
    st_wr32(buf + 4, off + 64u); /* length overflow > buf_len */
    if (acpi_parse_madt(buf, off, &parsed) != ACPI_ERR_LENGTH)
        selftest_fail("acpi_apic", "MADT length overflow not rejected");
    neg_ok++;
    st_wr32(buf + 4, 0xFFFFFFFFu); /* 32-bit length overflow */
    if (acpi_parse_madt(buf, off, &parsed) != ACPI_ERR_LENGTH)
        selftest_fail("acpi_apic", "MADT 0xFFFFFFFF length not rejected");
    neg_ok++;

    /* Zero-length MADT entry (must not infinite-loop!) */
    memset(buf, 0, 96u);
    memcpy(buf, "APIC", 4u);
    st_wr32(buf + 4, 48u);
    st_wr32(buf + 36, 0xFEE00000u);
    buf[44] = 0u; buf[45] = 0u; /* rec_len == 0 */
    st_fix_csum(buf, 48u, 9u);
    if (acpi_parse_madt(buf, 48u, &parsed) != ACPI_ERR_TRUNCATED)
        selftest_fail("acpi_apic", "MADT zero-length entry not rejected");
    neg_ok++;

    /* Truncated MADT entry (rec_len extends beyond tbl_len) */
    buf[44] = 1u; buf[45] = 12u; /* claims 12 bytes, only 4 bytes left */
    st_fix_csum(buf, 48u, 9u);
    if (acpi_parse_madt(buf, 48u, &parsed) != ACPI_ERR_TRUNCATED)
        selftest_fail("acpi_apic", "MADT truncated entry not rejected");
    neg_ok++;

    /* Wrong record length for known type (IOAPIC rec_len=10 != 12) */
    st_wr32(buf + 4, 54u);
    buf[44] = 1u; buf[45] = 10u;
    st_fix_csum(buf, 54u, 9u);
    if (acpi_parse_madt(buf, 54u, &parsed) != ACPI_ERR_LENGTH)
        selftest_fail("acpi_apic", "MADT wrong IOAPIC record length not rejected");
    neg_ok++;

    /* Invalid IOAPIC address (unaligned) */
    st_wr32(buf + 4, 56u);
    buf[44] = 1u; buf[45] = 12u; st_wr32(buf + 48, 0xFEC00001u); st_wr32(buf + 52, 0u);
    st_fix_csum(buf, 56u, 9u);
    if (acpi_parse_madt(buf, 56u, &parsed) != ACPI_ERR_INVALID)
        selftest_fail("acpi_apic", "MADT unaligned IOAPIC address not rejected");
    neg_ok++;

    /* Duplicate IOAPIC MMIO/GSI overlap */
    st_wr32(buf + 4, 68u);
    buf[44] = 1u; buf[45] = 12u; st_wr32(buf + 48, 0xFEC00000u); st_wr32(buf + 52, 0u);
    buf[56] = 1u; buf[57] = 12u; st_wr32(buf + 60, 0xFEC00000u); st_wr32(buf + 64, 24u);
    st_fix_csum(buf, 68u, 9u);
    if (acpi_parse_madt(buf, 68u, &parsed) != ACPI_ERR_OVERLAP)
        selftest_fail("acpi_apic", "MADT duplicate IOAPIC MMIO not rejected");
    neg_ok++;

    /* Invalid ISO reserved flags (polarity=2) */
    st_wr32(buf + 4, 66u);
    buf[44] = 1u; buf[45] = 12u; st_wr32(buf + 48, 0xFEC00000u); st_wr32(buf + 52, 0u);
    buf[56] = 2u; buf[57] = 10u; buf[58] = 0u; buf[59] = 1u; st_wr32(buf + 60, 1u); st_wr16(buf + 64, 2u);
    st_fix_csum(buf, 66u, 9u);
    if (acpi_parse_madt(buf, 66u, &parsed) != ACPI_ERR_INVALID)
        selftest_fail("acpi_apic", "MADT ISO reserved polarity flag not rejected");
    neg_ok++;

    /* Conflicting duplicate ISO */
    st_wr32(buf + 4, 76u);
    buf[56] = 2u; buf[57] = 10u; buf[58] = 0u; buf[59] = 0u; st_wr32(buf + 60, 2u); st_wr16(buf + 64, 0u);
    buf[66] = 2u; buf[67] = 10u; buf[68] = 0u; buf[69] = 0u; st_wr32(buf + 70, 3u); st_wr16(buf + 74, 0u);
    st_fix_csum(buf, 76u, 9u);
    if (acpi_parse_madt(buf, 76u, &parsed) != ACPI_ERR_OVERLAP)
        selftest_fail("acpi_apic", "MADT conflicting duplicate ISO not rejected");
    neg_ok++;

    /* Invalid LINT >= 2 on Type 4 */
    st_wr32(buf + 4, 62u);
    buf[56] = 4u; buf[57] = 6u; buf[58] = 0xFFu; st_wr16(buf + 59, 0u); buf[61] = 2u;
    st_fix_csum(buf, 62u, 9u);
    if (acpi_parse_madt(buf, 62u, &parsed) != ACPI_ERR_INVALID)
        selftest_fail("acpi_apic", "MADT invalid LINT=2 not rejected");
    neg_ok++;

    /* 5. Hostile crafted HPET tests. */
    memset(buf, 0, 64u);
    memcpy(buf, "HPET", 4u);
    st_wr32(buf + 4, 56u);
    buf[40] = 0u; /* System Memory GAS */
    st_wr64(buf + 44, 0xFED00000ULL);
    st_fix_csum(buf, 56u, 9u);
    memset(&parsed, 0, sizeof(parsed));
    if (acpi_parse_hpet(buf, 56u, &parsed) != ACPI_OK || !parsed.has_hpet || parsed.hpet_phys != 0xFED00000ULL)
        selftest_fail("acpi_apic", "valid crafted HPET rejected");
    if (acpi_parse_hpet(buf, 55u, &parsed) != ACPI_ERR_TRUNCATED)
        selftest_fail("acpi_apic", "truncated HPET not rejected");
    neg_ok++;
    buf[9] ^= 1u;
    if (acpi_parse_hpet(buf, 56u, &parsed) != ACPI_ERR_CHECKSUM)
        selftest_fail("acpi_apic", "bad HPET checksum not rejected");
    neg_ok++;
    st_wr32(buf + 4, 128u);
    if (acpi_parse_hpet(buf, 56u, &parsed) != ACPI_ERR_LENGTH)
        selftest_fail("acpi_apic", "HPET length overflow not rejected");
    neg_ok++;
    st_wr32(buf + 4, 56u);
    buf[40] = 1u; /* System I/O GAS -> rejected */
    st_fix_csum(buf, 56u, 9u);
    if (acpi_parse_hpet(buf, 56u, &parsed) != ACPI_ERR_INVALID)
        selftest_fail("acpi_apic", "HPET non-memory GAS not rejected");
    neg_ok++;

    /* 5b. S0.4 & S0.5 hostile IOAPIC/MADT limit and destination width checks. */
    {
        static uint8_t big_madt[1024];
        /* MADT with ACPI_MAX_IOAPICS + 1 IOAPICs must return ACPI_ERR_OVERFLOW (never silently drop). */
        memset(big_madt, 0, sizeof(big_madt));
        memcpy(big_madt, "APIC", 4u);
        st_wr32(big_madt + 36, 0xFEE00000u);
        uint32_t moff = 44u;
        for (uint32_t i = 0; i < ACPI_MAX_IOAPICS + 1u; i++) {
            big_madt[moff + 0] = 1u;
            big_madt[moff + 1] = 12u;
            big_madt[moff + 2] = (uint8_t)i;
            st_wr32(big_madt + moff + 4, 0xFEC00000u + i * 0x1000u);
            st_wr32(big_madt + moff + 8, i * 24u);
            moff += 12u;
        }
        st_wr32(big_madt + 4, moff);
        st_fix_csum(big_madt, moff, 9u);
        if (acpi_parse_madt(big_madt, moff, &parsed) != ACPI_ERR_OVERFLOW)
            selftest_fail("acpi_apic", "S0.4: MADT with >ACPI_MAX_IOAPICS did not return ACPI_ERR_OVERFLOW");
        neg_ok++;

        /* MADT with ACPI_MAX_CPUS + 2 CPUs must cap at ACPI_MAX_CPUS and record cpu_ignored == 2. */
        memset(big_madt, 0, sizeof(big_madt));
        memcpy(big_madt, "APIC", 4u);
        st_wr32(big_madt + 36, 0xFEE00000u);
        moff = 44u;
        big_madt[moff + 0] = 1u; big_madt[moff + 1] = 12u;
        st_wr32(big_madt + moff + 4, 0xFEC00000u); st_wr32(big_madt + moff + 8, 0u);
        moff += 12u;
        for (uint32_t i = 0; i < ACPI_MAX_CPUS + 2u; i++) {
            big_madt[moff + 0] = 0u;
            big_madt[moff + 1] = 8u;
            big_madt[moff + 2] = (uint8_t)i;
            big_madt[moff + 3] = (uint8_t)i;
            st_wr32(big_madt + moff + 4, 1u);
            moff += 8u;
        }
        st_wr32(big_madt + 4, moff);
        st_fix_csum(big_madt, moff, 9u);
        memset(&parsed, 0, sizeof(parsed));
        if (acpi_parse_madt(big_madt, moff, &parsed) != ACPI_OK ||
            parsed.cpu_count != ACPI_MAX_CPUS || parsed.cpu_ignored != 2u)
            selftest_fail("acpi_apic", "S0.4: MADT CPU cap/cpu_ignored count wrong");
        neg_ok++;

        /* S0.4: IOAPIC pins > 240 and overlapping GSI ranges must be rejected. */
        uint32_t b_bad[2] = { 0u, 16u };
        uint32_t p_bad[2] = { 24u, 24u };
        if (apic_validate_ioapic_ranges(b_bad, p_bad, 2u) == 0)
            selftest_fail("acpi_apic", "S0.4: overlapping IOAPIC GSI ranges not rejected");
        neg_ok++;
        uint32_t b_hi[1] = { 0u };
        uint32_t p_hi[1] = { 241u };
        if (apic_validate_ioapic_ranges(b_hi, p_hi, 1u) == 0)
            selftest_fail("acpi_apic", "S0.4: IOAPIC pins > 240 not rejected");
        neg_ok++;
        uint32_t b_ok[2] = { 0u, 24u };
        uint32_t p_ok[2] = { 24u, 24u };
        if (apic_validate_ioapic_ranges(b_ok, p_ok, 2u) != 0)
            selftest_fail("acpi_apic", "S0.4: valid disjoint IOAPIC GSI ranges rejected");

        /* S0.5: IOAPIC destination APIC ID > 255 must be rejected. */
        if (apic_validate_ioapic_dest(256u) == 0 || apic_validate_ioapic_dest(0x102u) == 0)
            selftest_fail("acpi_apic", "S0.5: IOAPIC dest APIC ID > 255 not rejected");
        if (apic_validate_ioapic_dest(0u) != 0 || apic_validate_ioapic_dest(255u) != 0)
            selftest_fail("acpi_apic", "S0.5: valid 8-bit IOAPIC dest rejected");
        neg_ok++;
    }

    /* 6. x2APIC MSR mapping helper + live APIC/PIC/LAPIC-timer/scheduler checks. */
    if (apic_x2apic_msr_for_reg(LAPIC_REG_ID)        != 0x802u ||
        apic_x2apic_msr_for_reg(LAPIC_REG_EOI)       != 0x80Bu ||
        apic_x2apic_msr_for_reg(LAPIC_REG_SVR)       != 0x80Fu ||
        apic_x2apic_msr_for_reg(LAPIC_REG_LVT_TIMER) != 0x832u ||
        apic_x2apic_msr_for_reg(LAPIC_REG_TMR_ICR)   != 0x838u ||
        apic_x2apic_msr_for_reg(LAPIC_REG_TMR_DCR)   != 0x83Eu) {
        selftest_fail("acpi_apic", "x2APIC MSR index calculation mismatch");
    }
    if (!apic_is_active()) {
        selftest_fail("acpi_apic", "APIC is not active");
    }
    uint8_t pic1_mask = inb(0x21);
    uint8_t pic2_mask = inb(0xA1);
    if (pic1_mask != 0xFFu || pic2_mask != 0xFFu) {
        selftest_fail("acpi_apic", "8259 PICs are not completely masked (0xFF/0xFF)");
    }
    if (g_pit_irq0_ticks != 0ULL) {
        selftest_fail("acpi_apic", "PIT IRQ0 unexpectedly fired in APIC mode");
    }

    /* Prove LAPIC timer drives preemptive scheduling without cooperative yield.
     * Sleep with hlt() between ticks so QEMU TCG timer delivery is never starved. */
    uint64_t t0 = g_lapic_timer_ticks;
    uint32_t w0 = g_threads[1].ticks;
    for (uint32_t iter = 0; iter < 500u; iter++) {
        if (g_lapic_timer_ticks >= t0 + 50ULL && g_threads[1].ticks > w0) break;
        hlt();
    }
    uint64_t t_delta = g_lapic_timer_ticks - t0;
    uint32_t w_delta = g_threads[1].ticks - w0;
    if (t_delta < 50ULL) {
        selftest_fail("acpi_apic", "LAPIC timer did not advance 50 ticks");
    }
    if (w_delta == 0u) {
        selftest_fail("acpi_apic", "background worker was not preemptively scheduled by LAPIC timer");
    }
    if (g_pit_irq0_ticks != 0ULL) {
        selftest_fail("acpi_apic", "PIT IRQ0 fired during LAPIC timer test");
    }

    serial_printf("[TEST] acpi_apic PASS: mmio_pat=OK acpi_neg=%u acpi_x2apic_madt=OK x2apic_msr=OK pic_masked=0xFF/0xFF lapic_mode=%s calib=%s ticks_ms=%u timer_delta=%llu pit_irq0=0 sched_worker_delta=%u\n",
                  (unsigned)neg_ok,
                  apic_is_x2apic() ? "x2APIC" : "xAPIC",
                  apic_timer_calib_source(),
                  (unsigned)apic_timer_ticks_per_ms(),
                  (unsigned long long)t_delta,
                  (unsigned)w_delta);
}

static void selftest_smp(void) {
    if (!apic_is_active()) {
        selftest_fail("smp", "APIC is not active");
    }

    CpuLocal *bsp = this_cpu();
    if (!bsp || bsp != &g_cpus[0] || bsp->self != bsp || bsp->cpu_index != 0u) {
        selftest_fail("smp", "BSP this_cpu() / self pointer mismatch");
    }
    if (__atomic_load_n(&bsp->state, __ATOMIC_ACQUIRE) != CPU_ONLINE) {
        selftest_fail("smp", "BSP state is not CPU_ONLINE");
    }
    if (vmm_query_pte(0) != 0ULL) {
        selftest_fail("smp", "kernel PML4[0] unexpectedly mapped after AP bringup");
    }

    uint32_t total  = cpu_count_total();
    uint32_t online = cpu_count_online();
    if (total == 0u || total > SMP_MAX_CPUS || online == 0u || online > total) {
        selftest_fail("smp", "invalid cpu_count_total / cpu_count_online");
    }
    if (smp_failed_count() != 0u) {
        selftest_fail("smp", "one or more APs marked CPU_FAILED");
    }

    /* 1. Verify distinct APIC IDs, self pointers, hardware parity, and disjoint guarded stacks. */
    static uint64_t s_stk_lo[SMP_MAX_CPUS * 5u];
    static uint64_t s_stk_hi[SMP_MAX_CPUS * 5u];
    uint32_t stk_cnt = 0u;
    uint32_t seen_online = 0u;

    for (uint32_t i = 0; i < total; i++) {
        CpuLocal *c = cpu_by_index(i);
        if (!c || c != &g_cpus[i] || c->self != c || c->cpu_index != i) {
            selftest_fail("smp", "cpu_by_index / self pointer mismatch");
        }
        for (uint32_t j = 0; j < i; j++) {
            if (g_cpus[j].apic_id == c->apic_id) {
                selftest_fail("smp", "duplicate APIC ID in live g_cpus table");
            }
        }
        int32_t st = __atomic_load_n(&c->state, __ATOMIC_ACQUIRE);
        if (st != CPU_ONLINE) continue;
        seen_online++;

        /* Verify guard pages unmapped and collect all 5 stacks (kstack + IST1..IST4). */
        if (c->kstack_guard == 0ULL || vmm_query_pte((uintptr_t)c->kstack_guard) != 0ULL) {
            selftest_fail("smp", "CPU kernel stack guard page is mapped or zero");
        }
        s_stk_lo[stk_cnt] = c->kstack_top - AP_KSTACK_SIZE;
        s_stk_hi[stk_cnt] = c->kstack_top;
        stk_cnt++;

        for (int k = 0; k < 4; k++) {
            if (c->ist_guards[k] == 0ULL || vmm_query_pte((uintptr_t)c->ist_guards[k]) != 0ULL) {
                selftest_fail("smp", "CPU IST guard page is mapped or zero");
            }
            uint64_t end = c->ist_tops[k] + 16ULL;
            uint64_t *meta = (uint64_t *)(uintptr_t)c->ist_tops[k];
            if (meta[0] != (uint64_t)(uintptr_t)c) {
                selftest_fail("smp", "CPU IST top CpuLocal * metadata mismatch");
            }
            s_stk_lo[stk_cnt] = end - IST_STACK_SIZE;
            s_stk_hi[stk_cnt] = end;
            stk_cnt++;
        }

        if (i == 0u) continue;
        if (c->current_thread == NULL || c->idle_thread != &g_idle_threads[i] ||
            !atomic_load_acquire(&c->sched_online) || c->lapic_ticks_per_ms == 0u) {
            selftest_fail("smp", "AP per-CPU scheduler state or calibrated LAPIC timer missing");
        }
        if (c->snap_cr0   != bsp->snap_cr0   ||
            c->snap_cr4   != bsp->snap_cr4   ||
            c->snap_efer  != bsp->snap_efer  ||
            c->snap_xcr0  != bsp->snap_xcr0  ||
            c->snap_pat   != bsp->snap_pat   ||
            c->snap_star  != bsp->snap_star  ||
            c->snap_lstar != bsp->snap_lstar ||
            c->snap_fmask != bsp->snap_fmask) {
            serial_printf("[TEST] smp parity mismatch on cpu=%u: CR0=%llX/%llX CR4=%llX/%llX EFER=%llX/%llX XCR0=%llX/%llX PAT=%llX/%llX\n",
                          (unsigned)i,
                          (unsigned long long)c->snap_cr0,  (unsigned long long)bsp->snap_cr0,
                          (unsigned long long)c->snap_cr4,  (unsigned long long)bsp->snap_cr4,
                          (unsigned long long)c->snap_efer, (unsigned long long)bsp->snap_efer,
                          (unsigned long long)c->snap_xcr0, (unsigned long long)bsp->snap_xcr0,
                          (unsigned long long)c->snap_pat,  (unsigned long long)bsp->snap_pat);
            selftest_fail("smp", "AP control-register/MSR parity mismatch vs BSP");
        }
    }
    if (seen_online != online) {
        selftest_fail("smp", "online CPU count mismatch");
    }
    for (uint32_t a = 0; a < stk_cnt; a++) {
        for (uint32_t b = a + 1u; b < stk_cnt; b++) {
            if (s_stk_lo[a] < s_stk_hi[b] && s_stk_lo[b] < s_stk_hi[a]) {
                selftest_fail("smp", "overlapping kernel or IST stack across CPUs");
            }
        }
    }

    /* 2. Paranoid IST entry test in BOTH normal Ring 0 AND simulated syscall_entry swapgs window
     *    (CS == 0x08 while IA32_GS_BASE == 0 and IA32_KERNEL_GS_BASE == &g_cpus[0]). */
    {
        uintptr_t fl = irq_save();
        __atomic_store_n(&bsp->nmi_gs_ok, 0u, __ATOMIC_RELEASE);
        uint64_t n0 = __atomic_load_n(&bsp->nmi_count, __ATOMIC_ACQUIRE);
        __asm__ volatile("int $2" : : : "memory");
        uint64_t n1 = __atomic_load_n(&bsp->nmi_count, __ATOMIC_ACQUIRE);
        uint8_t  ok1 = __atomic_load_n(&bsp->nmi_gs_ok, __ATOMIC_ACQUIRE);
        uint64_t gs1 = rdmsr(MSR_IA32_GS_BASE);
        uint64_t kg1 = rdmsr(MSR_IA32_KERNEL_GS_BASE);

        __atomic_store_n(&bsp->nmi_gs_ok, 0u, __ATOMIC_RELEASE);
        __asm__ volatile("swapgs\n\tint $2\n\tswapgs" : : : "memory");
        uint64_t n2 = __atomic_load_n(&bsp->nmi_count, __ATOMIC_ACQUIRE);
        uint8_t  ok2 = __atomic_load_n(&bsp->nmi_gs_ok, __ATOMIC_ACQUIRE);
        uint64_t gs2 = rdmsr(MSR_IA32_GS_BASE);
        uint64_t kg2 = rdmsr(MSR_IA32_KERNEL_GS_BASE);
        irq_restore(fl);
        nmi_flush_log();

        if (n1 != n0 + 1ULL || ok1 != 1u || gs1 != (uint64_t)(uintptr_t)bsp || kg1 != 0ULL) {
            selftest_fail("smp", "paranoid IST2 entry failed in kernel mode");
        }
        if (n2 != n1 + 1ULL || ok2 != 1u || gs2 != (uint64_t)(uintptr_t)bsp || kg2 != 0ULL) {
            selftest_fail("smp", "paranoid IST2 entry failed in swapgs window (CS=0x08, GS_BASE=0)");
        }
    }

    /* 3. Bidirectional IPI ping-pong between BSP and every online AP, plus all-but-self broadcasts. */
    const uint32_t ipi_rounds = 32u;
    uint32_t total_pongs = 0u;
    smp_set_ipi_pong_enabled(1);
    for (uint32_t i = 1u; i < total; i++) {
        CpuLocal *ap = &g_cpus[i];
        if (__atomic_load_n(&ap->state, __ATOMIC_ACQUIRE) != CPU_ONLINE) continue;
        for (uint32_t r = 0; r < ipi_rounds; r++) {
            uint64_t ap_before  = __atomic_load_n(&ap->ipi_ping_count, __ATOMIC_ACQUIRE);
            uint64_t bsp_before = __atomic_load_n(&bsp->ipi_ping_count, __ATOMIC_ACQUIRE);
            if (apic_send_ipi(ap->apic_id, APIC_VEC_IPI_PING) != 0) {
                smp_set_ipi_pong_enabled(0);
                selftest_fail("smp", "apic_send_ipi failed");
            }
            uint32_t t0 = g_ticks_ms;
            uint32_t fast_polls = 0u;
            while (__atomic_load_n(&ap->ipi_ping_count, __ATOMIC_ACQUIRE) < ap_before + 1ULL ||
                   __atomic_load_n(&bsp->ipi_ping_count, __ATOMIC_ACQUIRE) < bsp_before + 1ULL) {
                if (g_ticks_ms - t0 > 3000u) {
                    smp_set_ipi_pong_enabled(0);
                    selftest_fail("smp", "IPI ping-pong timeout");
                }
                if (fast_polls < 20u) {
                    apic_delay_us(10u);
                    fast_polls++;
                } else {
                    hlt();
                }
            }
            if (__atomic_load_n(&ap->ipi_ping_count, __ATOMIC_ACQUIRE) != ap_before + 1ULL ||
                __atomic_load_n(&bsp->ipi_ping_count, __ATOMIC_ACQUIRE) != bsp_before + 1ULL) {
                smp_set_ipi_pong_enabled(0);
                selftest_fail("smp", "IPI ping-pong count mismatch (duplicate or stray IPI)");
            }
            total_pongs++;
        }
    }
    smp_set_ipi_pong_enabled(0);

    /* All-but-self broadcast on PING, reserved TLB, and reserved RESCHED vectors.
     * Wait for every online AP to observe each round before sending the next IPI of
     * the same vector (LAPIC IRR is a 1-bit-per-vector latch, not a queue). */
    if (online > 1u) {
        static uint64_t b_ping[SMP_MAX_CPUS];
        static uint64_t b_tlb[SMP_MAX_CPUS];
        static uint64_t b_resched[SMP_MAX_CPUS];
        for (uint32_t i = 0; i < total; i++) {
            b_ping[i]    = __atomic_load_n(&g_cpus[i].ipi_ping_count, __ATOMIC_ACQUIRE);
            b_tlb[i]     = __atomic_load_n(&g_cpus[i].ipi_tlb_count, __ATOMIC_ACQUIRE);
            b_resched[i] = __atomic_load_n(&g_cpus[i].ipi_resched_count, __ATOMIC_ACQUIRE);
        }
        for (uint64_t r = 1ULL; r <= 4ULL; r++) {
            if (smp_send_ipi_online_others(APIC_VEC_IPI_PING) != 0) {
                selftest_fail("smp", "cpumask PING IPI failed");
            }
            uint32_t t0 = g_ticks_ms;
            for (;;) {
                int done = 1;
                for (uint32_t i = 1u; i < total; i++) {
                    if (__atomic_load_n(&g_cpus[i].state, __ATOMIC_ACQUIRE) != CPU_ONLINE) continue;
                    if (__atomic_load_n(&g_cpus[i].ipi_ping_count, __ATOMIC_ACQUIRE) < b_ping[i] + r) {
                        done = 0;
                        break;
                    }
                }
                if (done) break;
                if (g_ticks_ms - t0 > 3000u) selftest_fail("smp", "all-but-self PING broadcast timeout");
                hlt();
            }
        }
        for (uint64_t r = 1ULL; r <= 2ULL; r++) {
            if (smp_send_ipi_online_others(APIC_VEC_IPI_TLB) != 0 ||
                smp_send_ipi_online_others(APIC_VEC_IPI_RESCHED) != 0) {
                selftest_fail("smp", "cpumask reserved IPI failed");
            }
            uint32_t t0 = g_ticks_ms;
            for (;;) {
                int done = 1;
                for (uint32_t i = 1u; i < total; i++) {
                    if (__atomic_load_n(&g_cpus[i].state, __ATOMIC_ACQUIRE) != CPU_ONLINE) continue;
                    if (__atomic_load_n(&g_cpus[i].ipi_tlb_count, __ATOMIC_ACQUIRE) < b_tlb[i] + r ||
                        __atomic_load_n(&g_cpus[i].ipi_resched_count, __ATOMIC_ACQUIRE) < b_resched[i] + r) {
                        done = 0;
                        break;
                    }
                }
                if (done) break;
                if (g_ticks_ms - t0 > 3000u) selftest_fail("smp", "all-but-self reserved IPI broadcast timeout");
                hlt();
            }
        }
        if (__atomic_load_n(&bsp->ipi_ping_count, __ATOMIC_ACQUIRE) != b_ping[0]) {
            selftest_fail("smp", "all-but-self PING broadcast unexpectedly delivered to BSP");
        }
        for (uint32_t i = 1u; i < total; i++) {
            if (__atomic_load_n(&g_cpus[i].state, __ATOMIC_ACQUIRE) != CPU_ONLINE) continue;
            if (__atomic_load_n(&g_cpus[i].ipi_ping_count, __ATOMIC_ACQUIRE)    != b_ping[i] + 4ULL ||
                __atomic_load_n(&g_cpus[i].ipi_tlb_count, __ATOMIC_ACQUIRE)     <  b_tlb[i] + 2ULL ||
                __atomic_load_n(&g_cpus[i].ipi_resched_count, __ATOMIC_ACQUIRE) <  b_resched[i] + 2ULL) {
                selftest_fail("smp", "all-but-self broadcast AP count mismatch");
            }
        }
    }

    /* 4. Deliberately unresponsive AP: send INIT-SIPI-SIPI to non-existent APIC ID 0xFE. */
    {
        uint64_t elapsed_us = 0;
        int st = smp_test_unresponsive_ap(0xFEu, &elapsed_us);
        if (st != CPU_FAILED) {
            selftest_fail("smp", "unresponsive AP hook did not return CPU_FAILED");
        }
    }

    /* 5. Hostile MADT enumeration unit tests:
     *    (a) duplicate APIC IDs, (b) BSP missing from MADT, (c) disabled + online-capable entries,
     *    (d) x2APIC Type 9 entries with IDs > 255. */
    {
        static AcpiInfo   h_info;
        static SmpEnumCpu h_out[SMP_MAX_CPUS];
        SmpEnumSummary    h_sum;

        /* (a) Duplicate APIC IDs */
        memset(&h_info, 0, sizeof(h_info));
        h_info.valid = 1; h_info.has_madt = 1; h_info.cpu_count = 6u;
        h_info.cpus[0] = (AcpiCpuEntry){ 0u, 0u, 1u, 0u };
        h_info.cpus[1] = (AcpiCpuEntry){ 1u, 1u, 1u, 0u };
        h_info.cpus[2] = (AcpiCpuEntry){ 2u, 1u, 1u, 0u }; /* dup AP */
        h_info.cpus[3] = (AcpiCpuEntry){ 3u, 2u, 1u, 0u };
        h_info.cpus[4] = (AcpiCpuEntry){ 4u, 0u, 1u, 0u }; /* dup BSP */
        h_info.cpus[5] = (AcpiCpuEntry){ 5u, 2u, 1u, 0u }; /* dup AP */
        smp_enumerate_madt(&h_info, 0u, h_out, SMP_MAX_CPUS, &h_sum, 0);
        if (h_sum.total != 3u || h_sum.enabled_aps != 2u || h_sum.dup_ignored != 3u || !h_sum.bsp_in_madt ||
            h_out[0].apic_id != 0u || h_out[1].apic_id != 1u || h_out[2].apic_id != 2u) {
            selftest_fail("smp", "hostile MADT (duplicate APIC IDs) check failed");
        }

        /* (b) BSP missing from MADT */
        memset(&h_info, 0, sizeof(h_info));
        h_info.valid = 1; h_info.has_madt = 1; h_info.cpu_count = 2u;
        h_info.cpus[0] = (AcpiCpuEntry){ 1u, 1u, 1u, 0u };
        h_info.cpus[1] = (AcpiCpuEntry){ 2u, 2u, 1u, 0u };
        smp_enumerate_madt(&h_info, 5u, h_out, SMP_MAX_CPUS, &h_sum, 0);
        if (h_sum.bsp_in_madt != 0 || h_sum.total != 3u || h_sum.enabled_aps != 2u ||
            h_out[0].apic_id != 5u || !h_out[0].is_bsp ||
            h_out[1].apic_id != 1u || h_out[2].apic_id != 2u) {
            selftest_fail("smp", "hostile MADT (BSP missing) check failed");
        }

        /* (c) Disabled (flags=0) and Online-Capable (flags=2, ACPI 6.3) entries */
        memset(&h_info, 0, sizeof(h_info));
        h_info.valid = 1; h_info.has_madt = 1; h_info.cpu_count = 6u;
        h_info.cpus[0] = (AcpiCpuEntry){ 0u, 0u, 1u, 0u };
        h_info.cpus[1] = (AcpiCpuEntry){ 1u, 1u, 1u, 0u };
        h_info.cpus[2] = (AcpiCpuEntry){ 2u, 2u, 0u, 0u }; /* disabled */
        h_info.cpus[3] = (AcpiCpuEntry){ 3u, 3u, 2u, 0u }; /* online-capable only */
        h_info.cpus[4] = (AcpiCpuEntry){ 4u, 4u, 2u, 0u }; /* online-capable only */
        h_info.cpus[5] = (AcpiCpuEntry){ 5u, 5u, 0u, 0u }; /* disabled */
        smp_enumerate_madt(&h_info, 0u, h_out, SMP_MAX_CPUS, &h_sum, 0);
        if (h_sum.total != 4u || h_sum.enabled_aps != 1u || h_sum.online_capable != 2u ||
            h_sum.disabled_ignored != 2u ||
            h_out[1].initial_state != CPU_OFFLINE ||
            h_out[2].initial_state != CPU_ONLINE_CAPABLE ||
            h_out[3].initial_state != CPU_ONLINE_CAPABLE) {
            selftest_fail("smp", "hostile MADT (disabled/online-capable) check failed");
        }

        /* (d) x2APIC entries with APIC IDs > 255 */
        memset(&h_info, 0, sizeof(h_info));
        h_info.valid = 1; h_info.has_madt = 1; h_info.cpu_count = 4u;
        h_info.cpus[0] = (AcpiCpuEntry){ 0x10u, 0x100u, 1u, 1u }; /* BSP x2APIC > 255 */
        h_info.cpus[1] = (AcpiCpuEntry){ 0x11u, 0x105u, 1u, 1u }; /* AP x2APIC > 255 */
        h_info.cpus[2] = (AcpiCpuEntry){ 0x12u, 0x300u, 2u, 1u }; /* online-capable x2APIC */
        h_info.cpus[3] = (AcpiCpuEntry){ 0x13u, 0x105u, 1u, 1u }; /* dup x2APIC */
        smp_enumerate_madt(&h_info, 0x100u, h_out, SMP_MAX_CPUS, &h_sum, 0);
        if (!h_sum.bsp_in_madt || h_sum.total != 3u || h_sum.enabled_aps != 1u ||
            h_sum.online_capable != 1u || h_sum.dup_ignored != 1u ||
            h_out[0].apic_id != 0x100u || h_out[1].apic_id != 0x105u || !h_out[1].is_x2apic ||
            h_out[2].apic_id != 0x300u || h_out[2].initial_state != CPU_ONLINE_CAPABLE) {
            selftest_fail("smp", "hostile MADT (x2APIC > 255) check failed");
        }
    }

    serial_printf("[TEST] smp PASS: online=%u total=%u mode=%s parity=OK stacks=OK paranoid_gs=OK ipi_pongs=%u bcast=OK timeout_ap=OK hostile_madt=4/4\n",
                  (unsigned)online, (unsigned)total,
                  apic_is_x2apic() ? "x2APIC" : "xAPIC",
                  (unsigned)total_pongs);
}

static void selftest_smp_nmi(void) {
    uint64_t free_before   = pmm_free_frames();
    uint64_t budget_before = mm_user_global_pages();
    uint32_t total         = cpu_count_total();
    uint32_t online        = cpu_count_online();
    if (online < 2u) {
        selftest_fail("smp_nmi", "expected >= 2 online CPUs for SMP NMI test");
    }

    static uint64_t nmi_before[SMP_MAX_CPUS];
    for (uint32_t i = 0; i < total; i++) {
        nmi_before[i] = __atomic_load_n(&g_cpus[i].nmi_count, __ATOMIC_ACQUIRE);
        __atomic_store_n(&g_cpus[i].nmi_gs_ok, 0u, __ATOMIC_RELEASE);
    }

    /* Spawn NMISPIN.ELF (Ring 3 spin) + WORKERA.ELF (heavy Ring 3 <-> syscall_entry path)
     * on the BSP while QEMU HMP delivers NMI to ALL CPUs simultaneously. */
    uint64_t flag_pa = pmm_alloc_frame();
    volatile uint64_t *flag_hh = flag_pa ? (volatile uint64_t *)vmm_phys_to_hhdm(flag_pa) : NULL;
    if (!flag_pa || !flag_hh) selftest_fail("smp_nmi", "alloc flag_pa failed");
    memset((void *)(uintptr_t)flag_hh, 0, PAGE_SIZE);

    int spin_pid = process_spawn_elf_fs_ex("/BIN/NMISPIN.ELF", 0, 1,
                                           (uintptr_t)0x0000000080000000ULL,
                                           flag_pa, PTE_NX | PTE_OWNED);
    if (spin_pid <= 0) {
        pmm_free_frame(flag_pa);
        selftest_fail("smp_nmi", "failed to spawn/map /BIN/NMISPIN.ELF");
    }

    int work_pid = process_spawn_elf_fs("/BIN/WORKERA.ELF", 0);
    if (work_pid <= 0) {
        *flag_hh = 1ULL;
        selftest_wait_users("cleanup after WORKERA spawn failure");
        selftest_fail("smp_nmi", "failed to spawn /BIN/WORKERA.ELF");
    }

    serial_printf("[TEST] smp_nmi_ready online=%u\n", (unsigned)online);

    uint32_t t0 = g_ticks_ms;
    for (;;) {
        int all_hit = 1;
        for (uint32_t i = 0; i < total; i++) {
            if (__atomic_load_n(&g_cpus[i].state, __ATOMIC_ACQUIRE) != CPU_ONLINE) continue;
            if (__atomic_load_n(&g_cpus[i].nmi_count, __ATOMIC_ACQUIRE) <= nmi_before[i] ||
                __atomic_load_n(&g_cpus[i].nmi_gs_ok, __ATOMIC_ACQUIRE) != 1u) {
                all_hit = 0;
                break;
            }
        }
        if (all_hit) break;
        if (g_ticks_ms - t0 > 15000u) {
            *flag_hh = 1ULL;
            selftest_wait_users("cleanup after smp_nmi timeout");
            selftest_fail("smp_nmi", "timeout waiting for NMI on all online CPUs");
        }
        if (selftest_user_count() == 0) {
            selftest_fail("smp_nmi", "user processes exited before NMI arrived");
        }
        selftest_pause_yield();
    }

    nmi_flush_log();
    *flag_hh = 1ULL;
    selftest_wait_users("timeout waiting for user processes to exit after SMP NMI");

    /* Verify every online AP still responds to an IPI ping after handling NMI. */
    uint64_t min_nmi = ~0ULL;
    uint64_t sum_nmi = 0ULL;
    for (uint32_t i = 0; i < total; i++) {
        if (__atomic_load_n(&g_cpus[i].state, __ATOMIC_ACQUIRE) != CPU_ONLINE) continue;
        uint64_t delta = __atomic_load_n(&g_cpus[i].nmi_count, __ATOMIC_ACQUIRE) - nmi_before[i];
        uint8_t  gs_ok = __atomic_load_n(&g_cpus[i].nmi_gs_ok, __ATOMIC_ACQUIRE);
        int32_t  depth = __atomic_load_n(&g_cpus[i].nmi_depth, __ATOMIC_ACQUIRE);
        uint64_t nests = __atomic_load_n(&g_cpus[i].nmi_nest_violations, __ATOMIC_ACQUIRE);
        if (delta == 0ULL || gs_ok != 1u || depth != 0 || nests != 0ULL) {
            selftest_fail("smp_nmi", "CPU missing NMI count, valid GS, or clean nmi_depth after NMI");
        }
        if (delta < min_nmi) min_nmi = delta;
        sum_nmi += delta;
        if (i > 0u) {
            uint64_t p0 = __atomic_load_n(&g_cpus[i].ipi_ping_count, __ATOMIC_ACQUIRE);
            if (apic_send_ipi(g_cpus[i].apic_id, APIC_VEC_IPI_PING) != 0) {
                selftest_fail("smp_nmi", "post-NMI IPI send failed");
            }
            uint32_t tw = g_ticks_ms;
            while (__atomic_load_n(&g_cpus[i].ipi_ping_count, __ATOMIC_ACQUIRE) < p0 + 1ULL) {
                if (g_ticks_ms - tw > 2000u) selftest_fail("smp_nmi", "AP unresponsive to IPI after NMI");
                hlt();
            }
        }
    }

    if (pmm_free_frames() != free_before || mm_user_global_pages() != budget_before) {
        selftest_fail("smp_nmi", "frame or user budget leak after SMP NMI");
    }
    serial_printf("[TEST] smp_nmi PASS: online=%u min_nmi=%llu total_nmi=%llu all_gs_ok=1 post_ipi=OK leak=0 free_restored=%llu\n",
                  (unsigned)online, (unsigned long long)min_nmi, (unsigned long long)sum_nmi,
                  (unsigned long long)free_before);
}

/* S0.6: Trigger kernel_panic() on AP 1 while BSP and all remaining online APs are
 * actively busy-spinning; verifies single panic report and directed NMI stop-CPU. */
static void selftest_panic_smp(void) {
    uint32_t total  = cpu_count_total();
    uint32_t online = cpu_count_online();
    if (online < 2u) {
        selftest_fail("panic_smp", "expected >= 2 online CPUs for SMP panic test");
    }

    uint32_t target_ap = 0u;
    for (uint32_t i = 1u; i < total; i++) {
        if (__atomic_load_n(&g_cpus[i].state, __ATOMIC_ACQUIRE) == CPU_ONLINE) {
            target_ap = i;
            break;
        }
    }
    if (target_ap == 0u) {
        selftest_fail("panic_smp", "no online AP found");
    }

    uint64_t busy_mask = smp_online_mask() & ~(1ULL << 0) & ~(1ULL << target_ap);
    uint32_t expected_busy = 0u;
    for (uint32_t i = 0; i < SMP_MAX_CPUS; i++) {
        if ((busy_mask & (1ULL << i)) != 0ULL) expected_busy++;
    }

    smp_trigger_selftest_panic(target_ap, busy_mask);
    if (busy_mask != 0ULL) {
        if (smp_send_ipi_mask(busy_mask, APIC_VEC_IPI_PING) != 0) {
            selftest_fail("panic_smp", "failed to send busy-spin IPI to other APs");
        }
        uint32_t t0 = g_ticks_ms;
        while (smp_selftest_busy_entered() < expected_busy) {
            if (g_ticks_ms - t0 > 3000u) {
                selftest_fail("panic_smp", "timeout waiting for other APs to enter busy spin");
            }
            __asm__ volatile("pause");
        }
    }

    serial_printf("[TEST] panic_smp armed: triggering panic on AP cpu=%u while BSP + %u other APs spin busy\n",
                  (unsigned)target_ap, (unsigned)expected_busy);
    if (apic_send_ipi(g_cpus[target_ap].apic_id, APIC_VEC_IPI_PING) != 0) {
        selftest_fail("panic_smp", "failed to trigger panic IPI on target AP");
    }

    /* Actively busy-spin on BSP so BSP is NOT halted when AP 1 stops it via NMI IPI. */
    CpuLocal *bsp = this_cpu();
    for (uint64_t k = 0; ; k++) {
        __atomic_store_n(&bsp->idle_halts, k, __ATOMIC_RELAXED);
        __asm__ volatile("pause" : : : "memory");
    }
}

/* 1E-3a selftest: lockdep rank/recursion/sleep/non-owner assertions, ticket spinlock
 * + sleeping mutex contention correctness, and cross-CPU TLB shootdown (MMIO unmap,
 * >16-page CR3 reload, global-page PGE toggle, and downgrade-vs-upgrade semantics). */
static SpinLock g_t1e3a_spin = SPINLOCK_INIT_RANK(LOCK_RANK_TEST_SPIN1, "t1e3a_spin");
static Mutex    g_t1e3a_mtx  = MUTEX_INIT_RANK(LOCK_RANK_TEST_MUTEX, "t1e3a_mtx");
static uint64_t g_t1e3a_spin_cnt = 0;
static uint64_t g_t1e3a_mtx_cnt  = 0;
static int      g_t1e3a_done     = 0;

static void selftest_1e3a_worker(void) {
    for (uint32_t i = 0; i < 200u; i++) {
        spin_lock(&g_t1e3a_spin);
        g_t1e3a_spin_cnt++;
        spin_unlock(&g_t1e3a_spin);

        mutex_lock(&g_t1e3a_mtx);
        g_t1e3a_mtx_cnt++;
        for (int k = 0; k < 256; k++) cpu_relax();
        if ((i & 7u) == 0u) thread_yield();
        mutex_unlock(&g_t1e3a_mtx);
    }
    atomic_fetch_add_acq_rel(&g_t1e3a_done, 1);
}

static void selftest_smp_1e3a(void) {
    uint64_t free_before = pmm_free_frames();
    uint32_t total  = cpu_count_total();
    uint32_t online = cpu_count_online();
    if (online < 2u) {
        selftest_fail("smp_1e3a", "expected >= 2 online CPUs for 1E-3a SMP test");
    }

    /* 1. Lockdep violation detection: rank inversion, recursion, sleep-under-spinlock,
     *    mutex rank inversion, and non-owner mutex unlock. */
    SpinLock sp_lo = SPINLOCK_INIT_RANK(LOCK_RANK_TEST_SPIN1, "test_sp_lo");
    SpinLock sp_hi = SPINLOCK_INIT_RANK(LOCK_RANK_TEST_SPIN2, "test_sp_hi");
    Mutex    mx_lo = MUTEX_INIT_RANK(12u, "test_mx_lo");
    Mutex    mx_hi = MUTEX_INIT_RANK(LOCK_RANK_TEST_MUTEX, "test_mx_hi");

    lockdep_reset_violations();
    lockdep_expect_violation(1);

    /* (a) Spinlock rank inversion: acquire rank 32 while holding rank 34 */
    spin_lock(&sp_hi);
    spin_lock(&sp_lo);
    spin_unlock(&sp_lo);
    spin_unlock(&sp_hi);

    /* (b) Spinlock recursive acquire */
    spin_lock(&sp_lo);
    spin_lock(&sp_lo);
    spin_unlock(&sp_lo);

    /* (c) Illegal sleep under spinlock (preempt_count > 0) */
    spin_lock(&sp_lo);
    assert_can_sleep("selftest_spinlock_sleep");
    spin_unlock(&sp_lo);

    /* (d) Mutex rank inversion: acquire rank 12 while holding rank 15 */
    mutex_lock(&mx_hi);
    mutex_lock(&mx_lo);
    mutex_unlock(&mx_lo);
    mutex_unlock(&mx_hi);

    /* (e) Non-owner mutex unlock */
    mutex_unlock(&mx_lo);

    lockdep_expect_violation(0);
    uint32_t caught = lockdep_violations_caught();
    if (caught != 5u || preempt_count_get() != 0 || irq_depth_get() != 0) {
        serial_printf("[TEST] smp_1e3a FAIL: caught=%u preempt=%d irq=%d\n",
                      (unsigned)caught, preempt_count_get(), irq_depth_get());
        selftest_fail("smp_1e3a", "lockdep violation check mismatch");
    }

    /* 2. Spinlock + sleeping Mutex correctness & contention stats */
    g_t1e3a_spin_cnt = 0;
    g_t1e3a_mtx_cnt  = 0;
    atomic_store_release(&g_t1e3a_done, 0);
    uint64_t mtx_cont0 = atomic_load_relaxed(&g_t1e3a_mtx.contentions);
    int p1 = thread_create("lk_w1", selftest_1e3a_worker);
    int p2 = thread_create("lk_w2", selftest_1e3a_worker);
    if (p1 <= 0 || p2 <= 0) {
        selftest_fail("smp_1e3a", "failed to create lock worker threads");
    }
    uint32_t t0 = kernel_get_ticks_ms();
    while (atomic_load_acquire(&g_t1e3a_done) < 2 ||
           atomic_load_acquire(&g_threads[p1].state) != TH_FREE ||
           atomic_load_acquire(&g_threads[p2].state) != TH_FREE) {
        if (kernel_get_ticks_ms() - t0 > 5000u) selftest_fail("smp_1e3a", "lock workers timed out");
        reap_zombies_locked();
        selftest_pause_yield();
    }
    uint64_t mtx_cont_delta = atomic_load_relaxed(&g_t1e3a_mtx.contentions) - mtx_cont0;
    if (g_t1e3a_spin_cnt != 400ULL || g_t1e3a_mtx_cnt != 400ULL || mtx_cont_delta == 0ULL) {
        selftest_fail("smp_1e3a", "spinlock/mutex counter or contention mismatch");
    }

    /* 3. Cross-CPU TLB shootdown on vmm_unmap_mmio (S0.3 + F.4) */
    static uint64_t tlb_before[SMP_MAX_CPUS];
    for (uint32_t i = 0; i < total; i++) {
        tlb_before[i] = atomic_load_acquire(&g_cpus[i].ipi_tlb_count);
    }
    void *mmio_p = vmm_map_mmio(0xFED40000ULL, PAGE_SIZE, VMM_CACHE_UC);
    if (!mmio_p) selftest_fail("smp_1e3a", "vmm_map_mmio for shootdown test failed");
    if (vmm_unmap_mmio(mmio_p, PAGE_SIZE) != 0) {
        selftest_fail("smp_1e3a", "vmm_unmap_mmio failed");
    }
    for (uint32_t i = 1u; i < total; i++) {
        if (atomic_load_acquire(&g_cpus[i].state) != CPU_ONLINE) continue;
        if (atomic_load_acquire(&g_cpus[i].ipi_tlb_count) < tlb_before[i] + 1ULL) {
            selftest_fail("smp_1e3a", "AP did not receive TLB shootdown IPI from vmm_unmap_mmio");
        }
        tlb_before[i] = atomic_load_acquire(&g_cpus[i].ipi_tlb_count);
    }

    /* 4. Large-range (>16 pages, CR3 reload) & global-page (CR4.PGE toggle) shootdowns */
    vmm_tlb_shootdown(NULL, (uintptr_t)MMIO_VIRT_BASE, 32u, 0);
    vmm_tlb_shootdown(NULL, (uintptr_t)MMIO_VIRT_BASE, 32u, 1);
    for (uint32_t i = 1u; i < total; i++) {
        if (atomic_load_acquire(&g_cpus[i].state) != CPU_ONLINE) continue;
        if (atomic_load_acquire(&g_cpus[i].ipi_tlb_count) < tlb_before[i] + 2ULL) {
            selftest_fail("smp_1e3a", "AP missed large-range or global TLB shootdown IPI");
        }
    }

    /* 5. Permission downgrade (RW->RO triggers shootdown) vs upgrade (RO->RW does NOT) */
    VmmAddressSpace as;
    if (vmm_as_create(&as) != 0) selftest_fail("smp_1e3a", "vmm_as_create failed");
    uint64_t upa = pmm_alloc_frame();
    if (!upa) selftest_fail("smp_1e3a", "pmm_alloc_frame failed");
    const uintptr_t uva = (uintptr_t)0x0000000040000000ULL;
    if (vmm_as_map_user_page(&as, uva, upa, PTE_WRITABLE | PTE_NX | PTE_OWNED) != 0) {
        selftest_fail("smp_1e3a", "vmm_as_map_user_page failed");
    }
    if (vmm_as_switch(&as) != 0 || (atomic_load_acquire(&as.active_cpus) & 1ULL) == 0ULL) {
        vmm_as_switch(vmm_kernel_as());
        selftest_fail("smp_1e3a", "vmm_as_switch did not set active_cpus bit 0");
    }
    uint64_t sd0 = vmm_tlb_shootdown_count();
    if (vmm_as_protect_user_page(&as, uva, PTE_NX | PTE_OWNED) != 0) {
        vmm_as_switch(vmm_kernel_as());
        selftest_fail("smp_1e3a", "RW->RO downgrade failed");
    }
    uint64_t sd1 = vmm_tlb_shootdown_count();
    if (sd1 != sd0 + 1ULL) {
        vmm_as_switch(vmm_kernel_as());
        selftest_fail("smp_1e3a", "RW->RO permission downgrade did not issue TLB shootdown");
    }
    if (vmm_as_protect_user_page(&as, uva, PTE_WRITABLE | PTE_NX | PTE_OWNED) != 0) {
        vmm_as_switch(vmm_kernel_as());
        selftest_fail("smp_1e3a", "RO->RW upgrade failed");
    }
    uint64_t sd2 = vmm_tlb_shootdown_count();
    if (sd2 != sd1) {
        vmm_as_switch(vmm_kernel_as());
        selftest_fail("smp_1e3a", "RO->RW permission upgrade unexpectedly issued TLB shootdown");
    }
    vmm_as_switch(vmm_kernel_as());
    uint64_t unmapped_pa = 0;
    if (vmm_as_unmap_user_page(&as, uva, &unmapped_pa) != 0 || unmapped_pa != upa) {
        selftest_fail("smp_1e3a", "vmm_as_unmap_user_page failed");
    }
    if (vmm_tlb_shootdown_count() != sd2 + 1ULL) {
        selftest_fail("smp_1e3a", "vmm_as_unmap_user_page did not issue TLB shootdown");
    }
    pmm_free_frame(unmapped_pa);
    if (vmm_as_destroy(&as) != 0) selftest_fail("smp_1e3a", "vmm_as_destroy failed");

    for (uint32_t i = 0; i < total; i++) {
        if (atomic_load_acquire(&g_cpus[i].nmi_depth) != 0 ||
            atomic_load_acquire(&g_cpus[i].nmi_nest_violations) != 0ULL) {
            selftest_fail("smp_1e3a", "unexpected NMI depth or nesting violation");
        }
    }
    if (pmm_free_frames() != free_before) {
        selftest_fail("smp_1e3a", "frame leak after smp_1e3a selftest");
    }
    serial_printf("[TEST] smp_1e3a PASS: online=%u lockdep=5/5 mtx_cont=%llu mmio_sd=OK range_global_sd=OK downgrade_vs_upgrade=OK leak=0\n",
                  (unsigned)online, (unsigned long long)mtx_cont_delta);
}

/* ============================================================================
 * Milestone 1E-3b Comprehensive SMP Torture Selftests (Items I.1, I.2, I.4-I.6)
 * Strictly #ifdef DIMON_SELFTEST — zero symbols compiled into release ELF.
 * ============================================================================ */

static void selftest_wait_pids_free(const int *pids, int count, uint32_t timeout_ms, const char *tag) {
    uint32_t t0 = kernel_get_ticks_ms();
    for (;;) {
        reap_zombies_locked();
        int alive = 0;
        for (int i = 0; i < count; i++) {
            int p = pids[i];
            if (p > 0 && p < MAX_THREADS &&
                atomic_load_acquire(&g_threads[p].state) != TH_FREE) {
                alive++;
            }
        }
        if (alive == 0) return;
        if (kernel_get_ticks_ms() - t0 > timeout_ms) {
            selftest_fail(tag, "timeout waiting for worker threads to exit and reap");
        }
        selftest_pause_yield();
    }
}

/* --- I.1: Lock torture across every online CPU (SpinLock, irqsave, Mutex + rank check) --- */
static SpinLock g_lt_spin    = SPINLOCK_INIT_RANK(LOCK_RANK_TEST_SPIN1, "lt_spin");
static SpinLock g_lt_irqspin = SPINLOCK_INIT_RANK(LOCK_RANK_TEST_SPIN2, "lt_irqspin");
static Mutex    g_lt_mtx     = MUTEX_INIT_RANK(LOCK_RANK_TEST_MUTEX, "lt_mtx");
static uint64_t g_lt_spin_cnt    = 0ULL;
static uint64_t g_lt_irqspin_cnt = 0ULL;
static uint64_t g_lt_mtx_cnt     = 0ULL;
static uint32_t g_lt_spin_iters  = 1500u;
static uint32_t g_lt_mtx_iters   = 300u;
static int      g_lt_start_go    = 0;
static int      g_lt_ready_cnt   = 0;
static int      g_lt_done_cnt    = 0;
static uint64_t g_lt_cpus_seen   = 0ULL;

static void selftest_smp_locks_worker(void) {
    atomic_fetch_add_acq_rel(&g_lt_ready_cnt, 1);
    while (!atomic_load_acquire(&g_lt_start_go)) {
        cpu_relax();
    }
    CpuLocal *c = this_cpu();
    if (c && c->self == c) {
        atomic_or_acq_rel(&g_lt_cpus_seen, 1ULL << c->cpu_index);
    }

    for (uint32_t i = 0; i < g_lt_spin_iters; i++) {
        spin_lock(&g_lt_spin);
        g_lt_spin_cnt++;
        for (int k = 0; k < 24; k++) cpu_relax();
        spin_unlock(&g_lt_spin);

        uintptr_t fl = spin_lock_irqsave(&g_lt_irqspin);
        g_lt_irqspin_cnt++;
        for (int k = 0; k < 24; k++) cpu_relax();
        spin_unlock_irqrestore(&g_lt_irqspin, fl);
    }
    for (uint32_t i = 0; i < g_lt_mtx_iters; i++) {
        mutex_lock(&g_lt_mtx);
        g_lt_mtx_cnt++;
        for (int k = 0; k < 64; k++) cpu_relax();
        if ((i & 15u) == 0u) thread_yield();
        mutex_unlock(&g_lt_mtx);
    }
    atomic_fetch_add_acq_rel(&g_lt_done_cnt, 1);
}

static void selftest_smp_locks(void) {
    uint64_t free_before = pmm_free_frames();
    uint32_t total  = cpu_count_total();
    uint32_t online = cpu_count_online();
    if (online < 2u) selftest_fail("smp_locks", "expected >= 2 online CPUs");

    g_lt_spin_cnt    = 0ULL;
    g_lt_irqspin_cnt = 0ULL;
    g_lt_mtx_cnt     = 0ULL;
    atomic_store_release(&g_lt_start_go, 0);
    atomic_store_release(&g_lt_ready_cnt, 0);
    atomic_store_release(&g_lt_done_cnt, 0);
    atomic_store_release(&g_lt_cpus_seen, 0ULL);

    uint64_t sc0 = atomic_load_relaxed(&g_lt_spin.contentions);
    uint64_t ic0 = atomic_load_relaxed(&g_lt_irqspin.contentions);
    uint64_t mc0 = atomic_load_relaxed(&g_lt_mtx.contentions);

    static int wpids[SMP_MAX_CPUS];
    int nworkers = 0;
    for (uint32_t i = 0; i < total && nworkers < (int)SMP_MAX_CPUS; i++) {
        if (atomic_load_acquire(&g_cpus[i].state) != CPU_ONLINE) continue;
        int p = thread_create_affinity("lt_w", selftest_smp_locks_worker, 1ULL << i);
        if (p <= 0) selftest_fail("smp_locks", "failed to create lock torture worker");
        wpids[nworkers++] = p;
    }

    /* Wait until every per-CPU worker is on its CPU and ready at the barrier. */
    uint32_t t0 = kernel_get_ticks_ms();
    while (atomic_load_acquire(&g_lt_ready_cnt) < nworkers) {
        if (kernel_get_ticks_ms() - t0 > 5000u) selftest_fail("smp_locks", "workers failed to reach barrier");
        selftest_pause_yield();
    }
    atomic_store_release(&g_lt_start_go, 1);

    t0 = kernel_get_ticks_ms();
    while (atomic_load_acquire(&g_lt_done_cnt) < nworkers) {
        if (kernel_get_ticks_ms() - t0 > 15000u) selftest_fail("smp_locks", "lock torture timed out");
        selftest_pause_yield();
    }
    selftest_wait_pids_free(wpids, nworkers, 5000u, "smp_locks");

    uint64_t exp_spin = (uint64_t)nworkers * (uint64_t)g_lt_spin_iters;
    uint64_t exp_mtx  = (uint64_t)nworkers * (uint64_t)g_lt_mtx_iters;
    uint64_t sc_d = atomic_load_relaxed(&g_lt_spin.contentions)    - sc0;
    uint64_t ic_d = atomic_load_relaxed(&g_lt_irqspin.contentions) - ic0;
    uint64_t mc_d = atomic_load_relaxed(&g_lt_mtx.contentions)     - mc0;

    if (atomic_load_acquire(&g_lt_cpus_seen) != smp_online_mask()) {
        selftest_fail("smp_locks", "not all online CPUs ran lock torture workers");
    }
    if (g_lt_spin_cnt != exp_spin || g_lt_irqspin_cnt != exp_spin || g_lt_mtx_cnt != exp_mtx) {
        serial_printf("[TEST] smp_locks FAIL: spin=%llu/%llu irqspin=%llu/%llu mtx=%llu/%llu\n",
                      (unsigned long long)g_lt_spin_cnt, (unsigned long long)exp_spin,
                      (unsigned long long)g_lt_irqspin_cnt, (unsigned long long)exp_spin,
                      (unsigned long long)g_lt_mtx_cnt, (unsigned long long)exp_mtx);
        selftest_fail("smp_locks", "shared counter mismatch under SMP lock torture");
    }
    if (mc_d == 0ULL) {
        selftest_fail("smp_locks", "expected mutex contention > 0 across CPUs");
    }

    /* Deliberate lock-rank inversion detection check. */
    lockdep_reset_violations();
    lockdep_expect_violation(1);
    spin_lock(&g_lt_irqspin); /* rank 34 */
    spin_lock(&g_lt_spin);    /* rank 32 -> violation */
    spin_unlock(&g_lt_spin);
    spin_unlock(&g_lt_irqspin);
    lockdep_expect_violation(0);
    if (lockdep_violations_caught() != 1u || preempt_count_get() != 0 || irq_depth_get() != 0) {
        selftest_fail("smp_locks", "lock rank violation was not detected cleanly");
    }

    if (pmm_free_frames() != free_before) {
        selftest_fail("smp_locks", "frame leak after smp_locks");
    }
    serial_printf("[TEST] smp_locks PASS: online=%u spin=%llu(cont=%llu) irqspin=%llu(cont=%llu) mtx=%llu(cont=%llu) rank_check=OK leak=0\n",
                  (unsigned)online,
                  (unsigned long long)g_lt_spin_cnt, (unsigned long long)sc_d,
                  (unsigned long long)g_lt_irqspin_cnt, (unsigned long long)ic_d,
                  (unsigned long long)g_lt_mtx_cnt, (unsigned long long)mc_d);
}

/* --- I.2: SMP Scheduler (spread, forced migration, kernel+user affinity, xcpu wake, xcpu reap) --- */
static uint64_t g_sc_spread_seen = 0ULL;
static int      g_sc_spread_done = 0;

static void selftest_sc_spread_worker(void) {
    for (int i = 0; i < 16; i++) {
        uintptr_t fl = irq_save();
        CpuLocal *c = this_cpu();
        if (c && c->self == c) {
            atomic_or_acq_rel(&g_sc_spread_seen, 1ULL << c->cpu_index);
        }
        irq_restore(fl);
        for (int k = 0; k < 2000; k++) cpu_relax();
        thread_yield();
    }
    atomic_fetch_add_acq_rel(&g_sc_spread_done, 1);
}

static uint32_t g_sc_mig_cur_cpu = 0xFFFFFFFFu;
static int      g_sc_mig_stop    = 0;

static void selftest_sc_mig_worker(void) {
    while (!atomic_load_acquire(&g_sc_mig_stop)) {
        uintptr_t fl = irq_save();
        CpuLocal *c = this_cpu();
        if (c && c->self == c) {
            atomic_store_release(&g_sc_mig_cur_cpu, c->cpu_index);
        }
        irq_restore(fl);
        thread_yield();
    }
}

static uint64_t g_sc_aff_seen = 0ULL;
static int      g_sc_aff_done = 0;

static void selftest_sc_aff_worker(void) {
    for (int i = 0; i < 32; i++) {
        uintptr_t fl = irq_save();
        CpuLocal *c = this_cpu();
        if (c && c->self == c) {
            atomic_or_acq_rel(&g_sc_aff_seen, 1ULL << c->cpu_index);
        }
        irq_restore(fl);
        thread_yield();
    }
    atomic_fetch_add_acq_rel(&g_sc_aff_done, 1);
}

static Mutex g_sc_xcpu_mtx = MUTEX_INIT_RANK(LOCK_RANK_TEST_MUTEX, "sc_xcpu_mtx");
static int   g_sc_xcpu_pid_b   = -1;
static int   g_sc_xcpu_round   = 0;
static int   g_sc_xcpu_b_done  = 0;
static int   g_sc_xcpu_wakes   = 0;
static int   g_sc_xcpu_bad_cpu = 0;

static void selftest_sc_xcpu_waker_fn(void) {
    for (int r = 1; r <= 8; r++) {
        mutex_lock(&g_sc_xcpu_mtx);
        atomic_store_release(&g_sc_xcpu_round, r);
        /* Wait until waiter B on CPU 2 is genuinely blocked (TH_SLEEPING) on g_sc_xcpu_mtx. */
        uint32_t tw = kernel_get_ticks_ms();
        while (g_sc_xcpu_pid_b > 0 &&
               atomic_load_acquire(&g_threads[g_sc_xcpu_pid_b].state) != TH_SLEEPING) {
            if (kernel_get_ticks_ms() - tw > 2000u) break;
            cpu_relax();
        }
        mutex_unlock(&g_sc_xcpu_mtx);

        tw = kernel_get_ticks_ms();
        while (atomic_load_acquire(&g_sc_xcpu_b_done) < r) {
            if (kernel_get_ticks_ms() - tw > 2000u) break;
            thread_yield();
        }
    }
}

static void selftest_sc_xcpu_waiter_fn(void) {
    for (int r = 1; r <= 8; r++) {
        while (atomic_load_acquire(&g_sc_xcpu_round) < r) {
            cpu_relax();
        }
        mutex_lock(&g_sc_xcpu_mtx);
        uintptr_t fl = irq_save();
        CpuLocal *c = this_cpu();
        uint32_t cidx = (c && c->self == c) ? c->cpu_index : 99u;
        irq_restore(fl);
        if (cidx != 2u) atomic_store_release(&g_sc_xcpu_bad_cpu, 1);
        atomic_fetch_add_acq_rel(&g_sc_xcpu_wakes, 1);
        mutex_unlock(&g_sc_xcpu_mtx);
        atomic_store_release(&g_sc_xcpu_b_done, r);
    }
}

static int g_sc_reap_done = 0;
static void selftest_sc_short_worker(void) {
    for (int i = 0; i < 4; i++) thread_yield();
    atomic_fetch_add_acq_rel(&g_sc_reap_done, 1);
}

static void selftest_smp_sched(void) {
    uint64_t free_before   = pmm_free_frames();
    uint64_t budget_before = mm_user_global_pages();
    uint32_t total  = cpu_count_total();
    uint32_t online = cpu_count_online();
    if (online < 4u) selftest_fail("smp_sched", "expected >= 4 online CPUs for smp_sched");

    /* 1. Spread across every online CPU */
    static uint64_t runs_before[SMP_MAX_CPUS];
    for (uint32_t i = 0; i < total; i++) {
        runs_before[i] = atomic_load_acquire(&g_cpus[i].sched_runs);
    }
    atomic_store_release(&g_sc_spread_seen, 0ULL);
    atomic_store_release(&g_sc_spread_done, 0);
    int sp_pids[16];
    int sp_cnt = (int)(online * 2u);
    if (sp_cnt > 16) sp_cnt = 16;
    for (int i = 0; i < sp_cnt; i++) {
        sp_pids[i] = thread_create("sc_sp", selftest_sc_spread_worker);
        if (sp_pids[i] <= 0) selftest_fail("smp_sched", "failed to spawn spread worker");
    }
    uint32_t t0 = kernel_get_ticks_ms();
    while (atomic_load_acquire(&g_sc_spread_done) < sp_cnt) {
        if (kernel_get_ticks_ms() - t0 > 10000u) selftest_fail("smp_sched", "spread workers timed out");
        selftest_pause_yield();
    }
    selftest_wait_pids_free(sp_pids, sp_cnt, 5000u, "smp_sched");
    if (atomic_load_acquire(&g_sc_spread_seen) != smp_online_mask()) {
        selftest_fail("smp_sched", "spread workers did not execute on every online CPU");
    }
    for (uint32_t i = 0; i < total; i++) {
        if (atomic_load_acquire(&g_cpus[i].state) != CPU_ONLINE) continue;
        if (atomic_load_acquire(&g_cpus[i].sched_runs) <= runs_before[i]) {
            selftest_fail("smp_sched", "online CPU showed zero sched_runs during spread test");
        }
    }

    /* 2. Forced cross-CPU migration */
    atomic_store_release(&g_sc_mig_cur_cpu, 0xFFFFFFFFu);
    atomic_store_release(&g_sc_mig_stop, 0);
    int mpid = thread_create_affinity("sc_mig", selftest_sc_mig_worker, 1ULL << 0);
    if (mpid <= 0) selftest_fail("smp_sched", "failed to create migration worker");
    static const uint32_t seq[8] = { 1u, 2u, 3u, 0u, 2u, 1u, 3u, 0u };
    for (int s = 0; s < 8; s++) {
        if (thread_set_affinity(mpid, 1ULL << seq[s]) != 0) {
            selftest_fail("smp_sched", "thread_set_affinity failed during forced migration");
        }
        t0 = kernel_get_ticks_ms();
        while (atomic_load_acquire(&g_sc_mig_cur_cpu) != seq[s]) {
            if (kernel_get_ticks_ms() - t0 > 3000u) {
                selftest_fail("smp_sched", "forced migration target CPU never observed");
            }
            selftest_pause_yield();
        }
    }
    uint64_t mig_cnt = atomic_load_relaxed(&g_threads[mpid].migrations);
    atomic_store_release(&g_sc_mig_stop, 1);
    selftest_wait_pids_free(&mpid, 1, 5000u, "smp_sched");
    if (mig_cnt < 6ULL) {
        selftest_fail("smp_sched", "forced migration counter too low");
    }

    /* 3. Kernel affinity mask enforcement + Ring 3 affinity syscall enforcement */
    const uint64_t sub_mask = (1ULL << 2) | (1ULL << 3);
    atomic_store_release(&g_sc_aff_seen, 0ULL);
    atomic_store_release(&g_sc_aff_done, 0);
    int apid = thread_create_affinity("sc_aff", selftest_sc_aff_worker, sub_mask);
    if (apid <= 0) selftest_fail("smp_sched", "failed to create affinity worker");
    t0 = kernel_get_ticks_ms();
    while (atomic_load_acquire(&g_sc_aff_done) == 0) {
        if (kernel_get_ticks_ms() - t0 > 5000u) selftest_fail("smp_sched", "affinity worker timed out");
        selftest_pause_yield();
    }
    selftest_wait_pids_free(&apid, 1, 5000u, "smp_sched");
    uint64_t aseen = atomic_load_acquire(&g_sc_aff_seen);
    if (aseen == 0ULL || (aseen & ~sub_mask) != 0ULL) {
        selftest_fail("smp_sched", "kernel thread violated its CPU affinity mask");
    }

    int uaff = process_spawn_elf_fs("/BIN/SMPAFF.ELF", 0);
    if (uaff <= 0) selftest_fail("smp_sched", "failed to spawn /BIN/SMPAFF.ELF");
    selftest_wait_users("timeout waiting for /BIN/SMPAFF.ELF");

    /* 4. Cross-CPU sleep & wakeup (CPU 1 unlocks sleeping Mutex -> wakes waiter on CPU 2) */
    uint64_t xcont0 = atomic_load_relaxed(&g_sc_xcpu_mtx.contentions);
    atomic_store_release(&g_sc_xcpu_round, 0);
    atomic_store_release(&g_sc_xcpu_b_done, 0);
    atomic_store_release(&g_sc_xcpu_wakes, 0);
    atomic_store_release(&g_sc_xcpu_bad_cpu, 0);
    int pid_b = thread_create_affinity("sc_wait", selftest_sc_xcpu_waiter_fn, 1ULL << 2);
    if (pid_b <= 0) selftest_fail("smp_sched", "failed to spawn xcpu waiter");
    g_sc_xcpu_pid_b = pid_b;
    int pid_a = thread_create_affinity("sc_wake", selftest_sc_xcpu_waker_fn, 1ULL << 1);
    if (pid_a <= 0) selftest_fail("smp_sched", "failed to spawn xcpu waker");
    int ab_pids[2] = { pid_a, pid_b };
    selftest_wait_pids_free(ab_pids, 2, 10000u, "smp_sched");
    uint64_t xcont_d = atomic_load_relaxed(&g_sc_xcpu_mtx.contentions) - xcont0;
    if (atomic_load_acquire(&g_sc_xcpu_wakes) != 8 || atomic_load_acquire(&g_sc_xcpu_bad_cpu) != 0 || xcont_d < 8ULL) {
        selftest_fail("smp_sched", "cross-CPU mutex sleep/wakeup check failed");
    }

    /* 5. Cross-CPU exit & reap (12 remote kernel threads + 4 remote user processes) */
    atomic_store_release(&g_sc_reap_done, 0);
    int kpids[12];
    for (int i = 0; i < 12; i++) {
        uint32_t target_c = 1u + (uint32_t)(i % (int)(online - 1u));
        kpids[i] = thread_create_affinity("sc_reap", selftest_sc_short_worker, 1ULL << target_c);
        if (kpids[i] <= 0) selftest_fail("smp_sched", "failed to spawn remote short kernel thread");
    }
    selftest_wait_pids_free(kpids, 12, 10000u, "smp_sched");
    if (atomic_load_acquire(&g_sc_reap_done) != 12) {
        selftest_fail("smp_sched", "remote kernel threads did not all complete");
    }
    for (int i = 0; i < 4; i++) {
        int up = process_spawn_elf_fs("/BIN/WORKERA.ELF", 0);
        if (up <= 0) selftest_fail("smp_sched", "failed to spawn remote WORKERA.ELF");
        (void)thread_set_affinity(up, 1ULL << (1u + (uint32_t)(i % (int)(online - 1u))));
    }
    selftest_wait_users("timeout waiting for remote WORKERA.ELF cross-CPU exit/reap");

    if (pmm_free_frames() != free_before || mm_user_global_pages() != budget_before) {
        selftest_fail("smp_sched", "frame or user budget leak after smp_sched");
    }
    serial_printf("[TEST] smp_sched PASS: online=%u all_cpus_ran=1 forced_mig=%llu aff_kern=OK aff_user=OK xcpu_wake=8(cont=%llu) xcpu_reap=OK leak=0\n",
                  (unsigned)online, (unsigned long long)mig_cnt, (unsigned long long)xcont_d);
}

/* --- I.4: FPU / SSE / AVX isolation under forced cross-CPU migration --- */
static void selftest_smp_fpu(void) {
    uint64_t free_before   = pmm_free_frames();
    uint64_t budget_before = mm_user_global_pages();
    uint32_t online        = cpu_count_online();
    if (online < 4u) selftest_fail("smp_fpu", "expected >= 4 online CPUs for smp_fpu");

    static uint64_t uruns_before[SMP_MAX_CPUS];
    selftest_snapshot_user_runs(uruns_before);

    int mig_pid = process_spawn_elf_fs("/BIN/FPUMIG.ELF", 0);
    int b_pid   = process_spawn_elf_fs("/BIN/FPUB.ELF", 0);
    if (mig_pid <= 0 || b_pid <= 0) {
        selftest_fail("smp_fpu", "failed to spawn FPUMIG.ELF + FPUB.ELF");
    }

    uint64_t max_mig = 0ULL;
    uint32_t step = 0u;
    uint32_t t0 = kernel_get_ticks_ms();
    while (atomic_load_acquire(&g_threads[mig_pid].state) != TH_FREE &&
           atomic_load_acquire(&g_threads[mig_pid].state) != TH_ZOMBIE &&
           atomic_load_acquire(&g_threads[mig_pid].state) != TH_REAPING) {
        if (kernel_get_ticks_ms() - t0 > 15000u) {
            selftest_fail("smp_fpu", "timeout waiting for FPUMIG.ELF under forced migrations");
        }
        uint32_t target = (step++) % online;
        (void)thread_set_affinity(mig_pid, 1ULL << target);
        uint32_t tw = kernel_get_ticks_ms();
        while (atomic_load_acquire(&g_threads[mig_pid].state) != TH_FREE &&
               atomic_load_acquire(&g_threads[mig_pid].state) != TH_ZOMBIE &&
               atomic_load_acquire(&g_threads[mig_pid].state) != TH_REAPING &&
               atomic_load_acquire(&g_threads[mig_pid].last_cpu) != target &&
               (kernel_get_ticks_ms() - tw) < 30u) {
            selftest_pause_yield();
        }
        uint64_t cur_m = atomic_load_relaxed(&g_threads[mig_pid].migrations);
        if (cur_m > max_mig) max_mig = cur_m;
    }

    selftest_wait_users("timeout waiting for FPUMIG.ELF + FPUB.ELF reap");
    uint32_t user_cpus_used = selftest_count_user_cpus(uruns_before);
    if (max_mig < 6ULL || user_cpus_used < 2u) {
        serial_printf("[TEST] smp_fpu FAIL: max_mig=%llu user_cpus_used=%u\n",
                      (unsigned long long)max_mig, (unsigned)user_cpus_used);
        selftest_fail("smp_fpu", "insufficient cross-CPU migrations during smp_fpu");
    }
    if (pmm_free_frames() != free_before || mm_user_global_pages() != budget_before) {
        selftest_fail("smp_fpu", "frame or user budget leak after smp_fpu");
    }
    serial_printf("[TEST] smp_fpu PASS: mode=%s avx=%s migrations=%llu user_cpus_used=%u leak=0\n",
                  fpu_use_xsave() ? "XSAVE" : "FXSAVE",
                  fpu_has_avx() ? "ON" : "OFF",
                  (unsigned long long)max_mig,
                  (unsigned)user_cpus_used);
}

/* --- I.5: TLB shootdown torture (live remote unmap, munmap+reuse, RW->RO, concurrent deadlock, MMIO) --- */
static int g_tlb_conc_go   = 0;
static int g_tlb_conc_done = 0;

static void selftest_tlb_conc_worker(void) {
    while (!atomic_load_acquire(&g_tlb_conc_go)) cpu_relax();
    for (uint32_t r = 0; r < 64u; r++) {
        size_t pages = (r & 1u) ? 1u : 32u;
        int is_glob  = ((r & 3u) == 0u) ? 1 : 0;
        if ((r & 2u) != 0u) {
            /* Exercise concurrent shootdown initiated with IF=0 (classic AB-BA deadlock hazard). */
            uintptr_t fl = irq_save();
            vmm_tlb_shootdown(NULL, (uintptr_t)MMIO_VIRT_BASE, pages, is_glob);
            irq_restore(fl);
        } else {
            vmm_tlb_shootdown(NULL, (uintptr_t)MMIO_VIRT_BASE, pages, is_glob);
        }
    }
    atomic_fetch_add_acq_rel(&g_tlb_conc_done, 1);
}

static void selftest_smp_tlb(void) {
    uint64_t free_before   = pmm_free_frames();
    uint64_t budget_before = mm_user_global_pages();
    uint32_t total         = cpu_count_total();
    uint32_t online        = cpu_count_online();
    if (online < 4u) selftest_fail("smp_tlb", "expected >= 4 online CPUs for smp_tlb");

    const uintptr_t test_va = (uintptr_t)0x0000000080000000ULL;

    /* 1. Live remote unmap + immediate frame reuse: user thread on CPU 1 tight-reads page
     *    while CPU 0 unmaps it, shoots down CPU 1, poisons & reuses the frame -> must #PF! */
    {
        uint64_t pa1 = pmm_alloc_frame();
        volatile uint64_t *hh1 = pa1 ? (volatile uint64_t *)vmm_phys_to_hhdm(pa1) : NULL;
        if (!pa1 || !hh1) selftest_fail("smp_tlb", "alloc pa1 failed");
        memset((void *)(uintptr_t)hh1, 0, PAGE_SIZE);

        int vpid = process_spawn_elf_fs_ex("/BIN/TLBRD.ELF", 0, 1, test_va, pa1,
                                           PTE_WRITABLE | PTE_NX | PTE_OWNED);
        if (vpid <= 0) {
            pmm_free_frame(pa1);
            selftest_fail("smp_tlb", "failed to spawn /BIN/TLBRD.ELF");
        }
        (void)thread_set_affinity(vpid, 1ULL << 1);

        uint32_t t0 = kernel_get_ticks_ms();
        while (atomic_load_acquire(hh1) != 0x1122334455667788ULL ||
               atomic_load_acquire(&g_threads[vpid].last_cpu) != 1u) {
            if (kernel_get_ticks_ms() - t0 > 5000u) {
                selftest_fail("smp_tlb", "TLBRD.ELF never became active on CPU 1");
            }
            selftest_pause_yield();
        }
        /* Let CPU 1 execute tight reads for a few ms so test_va is guaranteed hot in CPU 1 TLB. */
        apic_delay_us(5000u);

        uint64_t unmapped_pa = 0ULL;
        if (vmm_as_unmap_user_page(g_threads[vpid].as, test_va, &unmapped_pa) != 0 || unmapped_pa != pa1) {
            selftest_fail("smp_tlb", "vmm_as_unmap_user_page failed on live TLBRD.ELF");
        }
        /* Immediately overwrite & reuse the freed frame after shootdown acks completed. */
        atomic_store_release(hh1, 0xDEADBEEFCAFEBABEULL);
        pmm_free_frame(pa1);

        t0 = kernel_get_ticks_ms();
        while (selftest_user_count() > 0) {
            if (kernel_get_ticks_ms() - t0 > 3000u) {
                selftest_fail("smp_tlb", "TLBRD.ELF on CPU 1 did not fault within 3s after unmap shootdown");
            }
            selftest_pause_yield();
        }
    }

    /* 2. Cross-CPU SYS_MEM_UNMAP + immediate frame reuse: TLBUNMAP.ELF maps on CPU 1,
     *    migrates to CPU 2, calls SYS_MEM_UNMAP (shooting down CPU 1), kernel immediately
     *    allocates & poisons frames, migrates back to CPU 1 -> stale read MUST #PF! */
    {
        uint64_t ctrl_pa = pmm_alloc_frame();
        volatile uint64_t *ctrl = ctrl_pa ? (volatile uint64_t *)vmm_phys_to_hhdm(ctrl_pa) : NULL;
        if (!ctrl_pa || !ctrl) selftest_fail("smp_tlb", "alloc ctrl_pa failed");
        memset((void *)(uintptr_t)ctrl, 0, PAGE_SIZE);

        int upid = process_spawn_elf_fs_ex("/BIN/TLBUNMAP.ELF", 0, 1, test_va, ctrl_pa,
                                           PTE_WRITABLE | PTE_NX | PTE_OWNED);
        if (upid <= 0) {
            pmm_free_frame(ctrl_pa);
            selftest_fail("smp_tlb", "failed to spawn /BIN/TLBUNMAP.ELF");
        }
        (void)thread_set_affinity(upid, 1ULL << 1);

        uint32_t t0 = kernel_get_ticks_ms();
        while (atomic_load_acquire(&ctrl[0]) < 1ULL) {
            if (kernel_get_ticks_ms() - t0 > 5000u) selftest_fail("smp_tlb", "TLBUNMAP.ELF phase 1 timeout");
            selftest_pause_yield();
        }
        (void)thread_set_affinity(upid, 1ULL << 2);
        atomic_store_release(&ctrl[2], 1ULL);

        t0 = kernel_get_ticks_ms();
        while (atomic_load_acquire(&ctrl[0]) < 2ULL) {
            if (kernel_get_ticks_ms() - t0 > 5000u) selftest_fail("smp_tlb", "TLBUNMAP.ELF phase 2 timeout");
            selftest_pause_yield();
        }
        /* Immediately allocate and poison 4 frames to force physical frame reuse. */
        uint64_t reuse_pas[4] = { 0, 0, 0, 0 };
        for (int i = 0; i < 4; i++) {
            reuse_pas[i] = pmm_alloc_frame();
            if (reuse_pas[i]) memset(vmm_phys_to_hhdm(reuse_pas[i]), 0x55, PAGE_SIZE);
        }
        (void)thread_set_affinity(upid, 1ULL << 1);
        atomic_store_release(&ctrl[2], 2ULL);

        t0 = kernel_get_ticks_ms();
        while (selftest_user_count() > 0) {
            if (kernel_get_ticks_ms() - t0 > 3000u) {
                selftest_fail("smp_tlb", "TLBUNMAP.ELF did not fault on CPU 1 after cross-CPU munmap");
            }
            selftest_pause_yield();
        }
        for (int i = 0; i < 4; i++) {
            if (reuse_pas[i]) pmm_free_frame(reuse_pas[i]);
        }
    }

    /* 3. Live remote RW -> RO permission downgrade: TLBWR.ELF on CPU 1 tight-writes test_va
     *    while CPU 0 downgrades PTE to RO -> must fault with #PF Err=0x7 within bounded time! */
    {
        uint64_t pa3 = pmm_alloc_frame();
        volatile uint64_t *hh3 = pa3 ? (volatile uint64_t *)vmm_phys_to_hhdm(pa3) : NULL;
        if (!pa3 || !hh3) selftest_fail("smp_tlb", "alloc pa3 failed");
        memset((void *)(uintptr_t)hh3, 0, PAGE_SIZE);

        int wpid = process_spawn_elf_fs_ex("/BIN/TLBWR.ELF", 0, 1, test_va, pa3,
                                           PTE_WRITABLE | PTE_NX | PTE_OWNED);
        if (wpid <= 0) {
            pmm_free_frame(pa3);
            selftest_fail("smp_tlb", "failed to spawn /BIN/TLBWR.ELF");
        }
        (void)thread_set_affinity(wpid, 1ULL << 1);

        uint32_t t0 = kernel_get_ticks_ms();
        while (atomic_load_acquire(hh3) < 100ULL ||
               atomic_load_acquire(&g_threads[wpid].last_cpu) != 1u) {
            if (kernel_get_ticks_ms() - t0 > 5000u) {
                selftest_fail("smp_tlb", "TLBWR.ELF never became active on CPU 1");
            }
            selftest_pause_yield();
        }
        if (vmm_as_protect_user_page(g_threads[wpid].as, test_va, PTE_NX | PTE_OWNED) != 0) {
            selftest_fail("smp_tlb", "vmm_as_protect_user_page RW->RO failed on live TLBWR.ELF");
        }

        t0 = kernel_get_ticks_ms();
        while (selftest_user_count() > 0) {
            if (kernel_get_ticks_ms() - t0 > 3000u) {
                selftest_fail("smp_tlb", "TLBWR.ELF on CPU 1 did not fault after RW->RO downgrade");
            }
            selftest_pause_yield();
        }
    }

    /* 4. Concurrent cross-CPU shootdowns from CPUs 0, 1, 2 (AB-BA deadlock test) */
    uint64_t sd_before = vmm_tlb_shootdown_count();
    atomic_store_release(&g_tlb_conc_go, 0);
    atomic_store_release(&g_tlb_conc_done, 0);
    int c1 = thread_create_affinity("tlb_c1", selftest_tlb_conc_worker, 1ULL << 1);
    int c2 = thread_create_affinity("tlb_c2", selftest_tlb_conc_worker, 1ULL << 2);
    if (c1 <= 0 || c2 <= 0) selftest_fail("smp_tlb", "failed to spawn concurrent shootdown workers");
    atomic_store_release(&g_tlb_conc_go, 1);
    for (uint32_t r = 0; r < 64u; r++) {
        uintptr_t fl = irq_save();
        vmm_tlb_shootdown(NULL, (uintptr_t)MMIO_VIRT_BASE, (r & 1u) ? 1u : 32u, (r & 3u) == 0u);
        irq_restore(fl);
    }
    int cpids[2] = { c1, c2 };
    uint32_t t0 = kernel_get_ticks_ms();
    while (atomic_load_acquire(&g_tlb_conc_done) < 2) {
        if (kernel_get_ticks_ms() - t0 > 10000u) {
            selftest_fail("smp_tlb", "concurrent TLB shootdown workers timed out");
        }
        selftest_pause_yield();
    }
    selftest_wait_pids_free(cpids, 2, 5000u, "smp_tlb");
    uint64_t sd_conc = vmm_tlb_shootdown_count() - sd_before;

    /* 5. Kernel mapping unmap through vmm_unmap_mmio() */
    static uint64_t tlb_b[SMP_MAX_CPUS];
    for (uint32_t i = 0; i < total; i++) {
        tlb_b[i] = atomic_load_acquire(&g_cpus[i].ipi_tlb_count);
    }
    void *mp = vmm_map_mmio(0xFED40000ULL, PAGE_SIZE, VMM_CACHE_UC);
    if (!mp || vmm_unmap_mmio(mp, PAGE_SIZE) != 0) {
        selftest_fail("smp_tlb", "vmm_map_mmio / vmm_unmap_mmio failed");
    }
    for (uint32_t i = 1u; i < total; i++) {
        if (atomic_load_acquire(&g_cpus[i].state) != CPU_ONLINE) continue;
        if (atomic_load_acquire(&g_cpus[i].ipi_tlb_count) <= tlb_b[i]) {
            selftest_fail("smp_tlb", "AP missed TLB shootdown IPI from vmm_unmap_mmio");
        }
    }

    if (pmm_free_frames() != free_before || mm_user_global_pages() != budget_before) {
        selftest_fail("smp_tlb", "frame or user budget leak after smp_tlb");
    }
    serial_printf("[TEST] smp_tlb PASS: remote_unmap_pf=OK munmap_reuse_pf=OK rw_to_ro_pf=OK concurrent_sd=%llu mmio_sd=OK leak=0\n",
                  (unsigned long long)sd_conc);
}

/* --- I.6: NMI storm during concurrent lock torture + TLB shootdowns (0 nesting violations) --- */
static int      g_storm_stop = 0;
static uint64_t g_storm_expected_spin = 0ULL;
static uint64_t g_storm_expected_mtx  = 0ULL;

static void selftest_smp_storm_worker(void) {
    uint64_t local_spin = 0ULL;
    uint64_t local_mtx  = 0ULL;
    while (!atomic_load_acquire(&g_storm_stop)) {
        spin_lock(&g_lt_spin);
        g_lt_spin_cnt++;
        spin_unlock(&g_lt_spin);
        local_spin++;

        uintptr_t fl = spin_lock_irqsave(&g_lt_irqspin);
        g_lt_irqspin_cnt++;
        spin_unlock_irqrestore(&g_lt_irqspin, fl);

        if ((local_spin & 7u) == 0u) {
            mutex_lock(&g_lt_mtx);
            g_lt_mtx_cnt++;
            mutex_unlock(&g_lt_mtx);
            local_mtx++;
        }
        if ((local_spin & 31u) == 0u) {
            vmm_tlb_shootdown(NULL, (uintptr_t)MMIO_VIRT_BASE, 1u, 0);
        }
        thread_yield();
    }
    atomic_fetch_add_acq_rel(&g_storm_expected_spin, local_spin);
    atomic_fetch_add_acq_rel(&g_storm_expected_mtx,  local_mtx);
}

static void selftest_smp_storm(void) {
    uint64_t free_before = pmm_free_frames();
    uint32_t total       = cpu_count_total();
    uint32_t online      = cpu_count_online();
    if (online < 4u) selftest_fail("smp_storm", "expected >= 4 online CPUs for smp_storm");

    static uint64_t nmi_before[SMP_MAX_CPUS];
    for (uint32_t i = 0; i < total; i++) {
        nmi_before[i] = atomic_load_acquire(&g_cpus[i].nmi_count);
        atomic_store_release(&g_cpus[i].nmi_gs_ok, 0u);
    }

    g_lt_spin_cnt    = 0ULL;
    g_lt_irqspin_cnt = 0ULL;
    g_lt_mtx_cnt     = 0ULL;
    atomic_store_release(&g_storm_expected_spin, 0ULL);
    atomic_store_release(&g_storm_expected_mtx,  0ULL);
    atomic_store_release(&g_storm_stop, 0);
    uint64_t sd0 = vmm_tlb_shootdown_count();

    static int spids[SMP_MAX_CPUS];
    int nw = 0;
    for (uint32_t i = 1u; i < total && nw < (int)SMP_MAX_CPUS; i++) {
        if (atomic_load_acquire(&g_cpus[i].state) != CPU_ONLINE) continue;
        int p = thread_create_affinity("st_w", selftest_smp_storm_worker, 1ULL << i);
        if (p <= 0) selftest_fail("smp_storm", "failed to create storm worker");
        spids[nw++] = p;
    }

    serial_printf("[TEST] smp_storm_ready online=%u\n", (unsigned)online);

    uint64_t bsp_spin = 0ULL, bsp_mtx = 0ULL;
    uint32_t t0 = kernel_get_ticks_ms();
    for (;;) {
        spin_lock(&g_lt_spin);
        g_lt_spin_cnt++;
        spin_unlock(&g_lt_spin);
        bsp_spin++;

        uintptr_t fl = spin_lock_irqsave(&g_lt_irqspin);
        g_lt_irqspin_cnt++;
        spin_unlock_irqrestore(&g_lt_irqspin, fl);

        if ((bsp_spin & 7u) == 0u) {
            mutex_lock(&g_lt_mtx);
            g_lt_mtx_cnt++;
            mutex_unlock(&g_lt_mtx);
            bsp_mtx++;
        }
        if ((bsp_spin & 31u) == 0u) {
            vmm_tlb_shootdown(NULL, (uintptr_t)MMIO_VIRT_BASE, 1u, 0);
        }

        int all_hit = 1;
        for (uint32_t i = 0; i < total; i++) {
            if (atomic_load_acquire(&g_cpus[i].state) != CPU_ONLINE) continue;
            if (atomic_load_acquire(&g_cpus[i].nmi_count) < nmi_before[i] + 3ULL ||
                atomic_load_acquire(&g_cpus[i].nmi_gs_ok) != 1u) {
                all_hit = 0;
                break;
            }
        }
        if (all_hit && bsp_spin >= 200ULL) break;
        if (kernel_get_ticks_ms() - t0 > 15000u) {
            atomic_store_release(&g_storm_stop, 1);
            selftest_wait_pids_free(spids, nw, 5000u, "smp_storm");
            selftest_fail("smp_storm", "timeout waiting for >= 3 NMIs on every online CPU");
        }
        selftest_pause_yield();
    }

    atomic_store_release(&g_storm_stop, 1);
    selftest_wait_pids_free(spids, nw, 5000u, "smp_storm");
    nmi_flush_log();

    uint64_t exp_s = bsp_spin + atomic_load_acquire(&g_storm_expected_spin);
    uint64_t exp_m = bsp_mtx  + atomic_load_acquire(&g_storm_expected_mtx);
    uint64_t sd_d  = vmm_tlb_shootdown_count() - sd0;
    if (g_lt_spin_cnt != exp_s || g_lt_irqspin_cnt != exp_s || g_lt_mtx_cnt != exp_m) {
        selftest_fail("smp_storm", "lock counter corrupted during NMI storm");
    }

    uint64_t min_nmi = ~0ULL, total_nmi = 0ULL;
    for (uint32_t i = 0; i < total; i++) {
        if (atomic_load_acquire(&g_cpus[i].state) != CPU_ONLINE) continue;
        uint64_t d = atomic_load_acquire(&g_cpus[i].nmi_count) - nmi_before[i];
        int32_t  depth = atomic_load_acquire(&g_cpus[i].nmi_depth);
        uint64_t nests = atomic_load_acquire(&g_cpus[i].nmi_nest_violations);
        if (d < 3ULL || atomic_load_acquire(&g_cpus[i].nmi_gs_ok) != 1u || depth != 0 || nests != 0ULL) {
            selftest_fail("smp_storm", "CPU missing NMI, bad GS, or NMI nesting violation during storm");
        }
        if (d < min_nmi) min_nmi = d;
        total_nmi += d;
    }

    if (pmm_free_frames() != free_before) {
        selftest_fail("smp_storm", "frame leak after smp_storm");
    }
    serial_printf("[TEST] smp_storm PASS: online=%u total_nmi=%llu min_nmi=%llu nest_violations=0 locks=OK sd=%llu leak=0\n",
                  (unsigned)online, (unsigned long long)total_nmi, (unsigned long long)min_nmi,
                  (unsigned long long)sd_d);
}

/* ============================================================================
 * Step 0 (1E-3 Review Fixes) SMP Regression Selftests (S0.1..S0.6)
 * Strictly #ifdef DIMON_SELFTEST — zero symbols compiled into release ELF.
 * ============================================================================ */

static Mutex g_s01_bystander_mtx = MUTEX_INIT_RANK(LOCK_RANK_TEST_MUTEX - 1u, "s01_by_mtx");
static Mutex g_s01_victim_mtx    = MUTEX_INIT_RANK(LOCK_RANK_TEST_MUTEX, "s01_vic_mtx");
static int   g_s01_victim_entered    = 0;
static int   g_s01_victim_acquired   = 0;
static int   g_s01_bystander_entered = 0;
static int   g_s01_bystander_acq     = 0;
static int   g_s01_check_done        = 0;

static void selftest_s01_victim_fn(void) {
    atomic_store_release(&g_s01_victim_entered, 1);
    mutex_lock(&g_s01_victim_mtx);
    atomic_store_release(&g_s01_victim_acquired, 1);
    mutex_unlock(&g_s01_victim_mtx);
}

static void selftest_s01_bystander_fn(void) {
    atomic_store_release(&g_s01_bystander_entered, 1);
    mutex_lock(&g_s01_bystander_mtx);
    atomic_store_release(&g_s01_bystander_acq, 1);
    mutex_unlock(&g_s01_bystander_mtx);
}

static void selftest_s01_relock_fn(void) {
    mutex_lock(&g_s01_victim_mtx);
    atomic_store_release(&g_s01_check_done, 1);
    mutex_unlock(&g_s01_victim_mtx);
}

static void selftest_s0_1_mutex_kill(void) {
    atomic_store_release(&g_s01_victim_entered, 0);
    atomic_store_release(&g_s01_victim_acquired, 0);
    atomic_store_release(&g_s01_bystander_entered, 0);
    atomic_store_release(&g_s01_bystander_acq, 0);
    atomic_store_release(&g_s01_check_done, 0);

    /* Hold bystander_mtx (rank 14) then victim_mtx (rank 15). */
    mutex_lock(&g_s01_bystander_mtx);
    mutex_lock(&g_s01_victim_mtx);

    int vpid = thread_create_affinity("s01_vic", selftest_s01_victim_fn, 1ULL << 1);
    if (vpid <= 0) selftest_fail("smp_s0", "S0.1: failed to spawn victim thread");

    uint32_t t0 = kernel_get_ticks_ms();
    while (atomic_load_acquire(&g_s01_victim_entered) == 0 ||
           atomic_load_acquire(&g_threads[vpid].state) != TH_SLEEPING ||
           atomic_load_acquire(&g_threads[vpid].on_cpu) != 0 ||
           atomic_load_acquire(&g_threads[vpid].wait_mutex) != &g_s01_victim_mtx) {
        if (kernel_get_ticks_ms() - t0 > 5000u) {
            selftest_fail("smp_s0", "S0.1: victim did not block on mutex");
        }
        selftest_pause_yield();
    }

    if (thread_kill(vpid) != 0) {
        selftest_fail("smp_s0", "S0.1: thread_kill(victim) failed");
    }
    selftest_wait_pids_free(&vpid, 1, 5000u, "smp_s0");

    if (atomic_load_acquire(&g_s01_victim_acquired) != 0) {
        selftest_fail("smp_s0", "S0.1: killed victim unexpectedly acquired mutex");
    }
    if (g_s01_victim_mtx.wait_head != NULL || g_s01_victim_mtx.wait_tail != NULL) {
        selftest_fail("smp_s0", "S0.1: killed victim still linked in mutex wait queue");
    }

    /* Reuse the exact freed slot with an unrelated thread sleeping on bystander_mtx. */
    int bpid = thread_create_affinity("s01_by", selftest_s01_bystander_fn, 1ULL << 2);
    if (bpid != vpid) {
        serial_printf("[TEST] smp_s0 FAIL: S0.1 slot not reused (vpid=%d bpid=%d)\n", vpid, bpid);
        selftest_fail("smp_s0", "S0.1: expected next thread_create to reuse victim slot");
    }

    t0 = kernel_get_ticks_ms();
    while (atomic_load_acquire(&g_s01_bystander_entered) == 0 ||
           atomic_load_acquire(&g_threads[bpid].state) != TH_SLEEPING ||
           atomic_load_acquire(&g_threads[bpid].on_cpu) != 0) {
        if (kernel_get_ticks_ms() - t0 > 5000u) {
            selftest_fail("smp_s0", "S0.1: bystander did not block on bystander_mtx");
        }
        selftest_pause_yield();
    }
    uint64_t cpu2_runs_before = atomic_load_acquire(&g_cpus[2].sched_runs);

    /* Unlock victim_mtx: owner MUST become NULL and bystander slot MUST NOT be woken. */
    mutex_unlock(&g_s01_victim_mtx);
    if (atomic_load_acquire(&g_s01_victim_mtx.owner) != NULL) {
        selftest_fail("smp_s0", "S0.1: mutex owner non-NULL after unlock");
    }
    if (g_s01_victim_mtx.wait_head != NULL || g_s01_victim_mtx.wait_tail != NULL) {
        selftest_fail("smp_s0", "S0.1: mutex wait queue non-empty after unlock");
    }

    uint32_t wait_t0 = kernel_get_ticks_ms();
    while (kernel_get_ticks_ms() - wait_t0 < 30u) {
        selftest_pause_yield();
    }
    if (atomic_load_acquire(&g_threads[bpid].state) != TH_SLEEPING ||
        atomic_load_acquire(&g_s01_bystander_acq) != 0 ||
        atomic_load_acquire(&g_cpus[2].sched_runs) != cpu2_runs_before) {
        selftest_fail("smp_s0", "S0.1: reused slot was spuriously woken by mutex_unlock");
    }

    /* A later mutex_lock by main thread and by CPU 1 must succeed immediately. */
    mutex_lock(&g_s01_victim_mtx);
    if (atomic_load_acquire(&g_s01_victim_mtx.owner) != cur_thread()) {
        selftest_fail("smp_s0", "S0.1: subsequent mutex_lock did not transfer ownership");
    }
    mutex_unlock(&g_s01_victim_mtx);

    int cpid = thread_create_affinity("s01_chk", selftest_s01_relock_fn, 1ULL << 1);
    if (cpid <= 0) selftest_fail("smp_s0", "S0.1: failed to spawn relock checker");
    selftest_wait_pids_free(&cpid, 1, 5000u, "smp_s0");
    if (atomic_load_acquire(&g_s01_check_done) != 1 ||
        atomic_load_acquire(&g_s01_victim_mtx.owner) != NULL) {
        selftest_fail("smp_s0", "S0.1: remote thread failed to acquire/release victim_mtx");
    }

    /* Release bystander_mtx so bystander finishes and reaps cleanly. */
    mutex_unlock(&g_s01_bystander_mtx);
    selftest_wait_pids_free(&bpid, 1, 5000u, "smp_s0");
    if (atomic_load_acquire(&g_s01_bystander_acq) != 1 ||
        atomic_load_acquire(&g_s01_bystander_mtx.owner) != NULL) {
        selftest_fail("smp_s0", "S0.1: bystander failed to complete after bystander_mtx unlock");
    }
}

/* S0.2: Safe-point kill of running/nested-mutex kernel threads + desktop/idle refusal. */
static Mutex g_s02_outer_mtx = MUTEX_INIT_RANK(LOCK_RANK_TEST_MUTEX - 1u, "s02_outer");
static Mutex g_s02_inner_mtx = MUTEX_INIT_RANK(LOCK_RANK_TEST_MUTEX, "s02_inner");
static int   g_s02_holding     = 0;
static int   g_s02_yields_held = 0;
static int   g_s02_allow_rel   = 0;
static int   g_s02_unlocked    = 0;
static int   g_s02_ran_after   = 0;
static int   g_s02_nested_in   = 0;
static int   g_s02_nested_ok   = 0;

static void selftest_s02_holder_fn(void) {
    mutex_lock(&g_s02_outer_mtx);
    atomic_store_release(&g_s02_holding, 1);
    while (!atomic_load_acquire(&g_s02_allow_rel)) {
        atomic_fetch_add_acq_rel(&g_s02_yields_held, 1);
        thread_yield();
    }
    mutex_unlock(&g_s02_outer_mtx);
    atomic_store_release(&g_s02_unlocked, 1);
    thread_yield();
    /* Must never reach here because kill_pending is set and held_mutex_depth == 0. */
    atomic_store_release(&g_s02_ran_after, 1);
}

static void selftest_s02_nested_fn(void) {
    mutex_lock(&g_s02_outer_mtx);
    atomic_store_release(&g_s02_nested_in, 1);
    mutex_lock(&g_s02_inner_mtx);
    mutex_unlock(&g_s02_inner_mtx);
    mutex_unlock(&g_s02_outer_mtx);
    atomic_store_release(&g_s02_nested_ok, 1);
    thread_yield();
    atomic_store_release(&g_s02_ran_after, 1);
}

static void selftest_s0_2_safe_kill(void) {
    /* Verify desktop (pid 0) and idle threads (pid < 0) are strictly refused. */
    if (thread_kill(0) != THREAD_KILL_REFUSED ||
        thread_kill(-1) != THREAD_KILL_REFUSED ||
        thread_kill(-4) != THREAD_KILL_REFUSED ||
        atomic_load_acquire(&g_threads[0].kill_pending) != 0) {
        selftest_fail("smp_s0", "S0.2: desktop/idle kill refusal failed");
    }

    /* Part A: Killing a running kernel thread while it holds a mutex must NOT
     * zombie it across thread_yield(); once it unlocks, thread_yield() terminates it. */
    atomic_store_release(&g_s02_holding, 0);
    atomic_store_release(&g_s02_yields_held, 0);
    atomic_store_release(&g_s02_allow_rel, 0);
    atomic_store_release(&g_s02_unlocked, 0);
    atomic_store_release(&g_s02_ran_after, 0);

    int hpid = thread_create_affinity("s02_hld", selftest_s02_holder_fn, 1ULL << 1);
    if (hpid <= 0) selftest_fail("smp_s0", "S0.2: failed to spawn holder thread");

    uint32_t t0 = kernel_get_ticks_ms();
    while (atomic_load_acquire(&g_s02_holding) == 0) {
        if (kernel_get_ticks_ms() - t0 > 5000u) selftest_fail("smp_s0", "S0.2: holder did not lock mutex");
        selftest_pause_yield();
    }

    if (thread_kill(hpid) != THREAD_KILL_OK) {
        selftest_fail("smp_s0", "S0.2: thread_kill(holder) failed");
    }
    int y0 = atomic_load_acquire(&g_s02_yields_held);
    t0 = kernel_get_ticks_ms();
    while (atomic_load_acquire(&g_s02_yields_held) < y0 + 20) {
        if (kernel_get_ticks_ms() - t0 > 3000u) {
            selftest_fail("smp_s0", "S0.2: holder died or stalled while holding mutex");
        }
        selftest_pause_yield();
    }
    int hst = atomic_load_acquire(&g_threads[hpid].state);
    if (hst == TH_ZOMBIE || hst == TH_REAPING || hst == TH_FREE ||
        atomic_load_acquire(&g_threads[hpid].held_mutex_depth) != 1u ||
        atomic_load_acquire(&g_s02_outer_mtx.owner) != &g_threads[hpid]) {
        selftest_fail("smp_s0", "S0.2: holder became zombie or lost mutex invariant while holding mutex");
    }

    atomic_store_release(&g_s02_allow_rel, 1);
    selftest_wait_pids_free(&hpid, 1, 5000u, "smp_s0");
    if (atomic_load_acquire(&g_s02_unlocked) != 1 ||
        atomic_load_acquire(&g_s02_ran_after) != 0 ||
        atomic_load_acquire(&g_s02_outer_mtx.owner) != NULL) {
        selftest_fail("smp_s0", "S0.2: holder failed safe-point exit after unlock");
    }

    /* Mutex must remain fully usable by BSP after holder's safe-point exit. */
    mutex_lock(&g_s02_outer_mtx);
    mutex_unlock(&g_s02_outer_mtx);

    /* Part B: Thread holding outer mutex while blocked on inner mutex must NOT
     * abort inner sleep and leak outer mutex when killed. */
    atomic_store_release(&g_s02_nested_in, 0);
    atomic_store_release(&g_s02_nested_ok, 0);
    atomic_store_release(&g_s02_ran_after, 0);

    mutex_lock(&g_s02_inner_mtx);
    int npid = thread_create_affinity("s02_nst", selftest_s02_nested_fn, 1ULL << 2);
    if (npid <= 0) selftest_fail("smp_s0", "S0.2: failed to spawn nested mutex thread");

    t0 = kernel_get_ticks_ms();
    while (atomic_load_acquire(&g_s02_nested_in) == 0 ||
           atomic_load_acquire(&g_threads[npid].state) != TH_SLEEPING ||
           atomic_load_acquire(&g_threads[npid].wait_mutex) != &g_s02_inner_mtx) {
        if (kernel_get_ticks_ms() - t0 > 5000u) selftest_fail("smp_s0", "S0.2: nested thread did not block");
        selftest_pause_yield();
    }
    if (thread_kill(npid) != THREAD_KILL_OK) {
        selftest_fail("smp_s0", "S0.2: thread_kill(nested) failed");
    }
    /* Wait briefly and assert nested thread was NOT aborted while holding outer_mtx. */
    uint32_t w0 = kernel_get_ticks_ms();
    while (kernel_get_ticks_ms() - w0 < 25u) selftest_pause_yield();
    if (atomic_load_acquire(&g_threads[npid].state) != TH_SLEEPING ||
        atomic_load_acquire(&g_s02_outer_mtx.owner) != &g_threads[npid]) {
        selftest_fail("smp_s0", "S0.2: nested waiter aborted while holding outer mutex");
    }

    /* Unlock inner_mtx: nested thread must finish critical section, release BOTH
     * mutexes, and exit at thread_yield(). */
    mutex_unlock(&g_s02_inner_mtx);
    selftest_wait_pids_free(&npid, 1, 5000u, "smp_s0");
    if (atomic_load_acquire(&g_s02_nested_ok) != 1 ||
        atomic_load_acquire(&g_s02_ran_after) != 0 ||
        atomic_load_acquire(&g_s02_outer_mtx.owner) != NULL ||
        atomic_load_acquire(&g_s02_inner_mtx.owner) != NULL) {
        selftest_fail("smp_s0", "S0.2: nested mutex thread failed clean safe-point exit");
    }
}

/* S0.3: Tight-loop kill of busy kernel threads on remote CPUs + direct
 * schedule_locked() CAS(TH_RUNNING -> TH_READY) race verification. */
#define S03_ROUNDS 32
static uint64_t g_s03_yield_runs[S03_ROUNDS];
static uint64_t g_s03_yield_snap[S03_ROUNDS];
static int      g_s03_yield_idx = 0;
static uint64_t g_s03_cas_runs[S03_ROUNDS];
static uint64_t g_s03_cas_snap[S03_ROUNDS];
static int      g_s03_cas_idx = 0;
static int      g_s03_peer_stop = 0;

static void selftest_s03_busy_yield_fn(void) {
    int idx = atomic_load_acquire(&g_s03_yield_idx);
    uint64_t local = 0ULL;
    for (;;) {
        atomic_store_release(&g_s03_yield_runs[idx], ++local);
        for (int k = 0; k < 256; k++) cpu_relax();
        thread_yield();
    }
}

static void selftest_s03_busy_spin_fn(void) {
    int idx = atomic_load_acquire(&g_s03_cas_idx);
    uint64_t local = 0ULL;
    for (;;) {
        atomic_store_release(&g_s03_cas_runs[idx], ++local);
        for (int k = 0; k < 64; k++) cpu_relax();
    }
}

static void selftest_s03_peer_fn(void) {
    while (!atomic_load_acquire(&g_s03_peer_stop)) {
        for (int k = 0; k < 512; k++) cpu_relax();
        thread_yield();
    }
}

/* Selftest-only helper that directly forces TH_RUNNING/TH_READY -> TH_ZOMBIE via
 * CAS on a lock-free spinner to hammer schedule_locked()'s CAS requeue path. */
static void selftest_s03_force_zombie(int pid) {
    uint32_t t0 = kernel_get_ticks_ms();
    for (;;) {
        uintptr_t fl = spin_lock_irqsave(&g_proc_lock);
        Thread *t = &g_threads[pid];
        int st = atomic_load_acquire(&t->state);
        if (st == TH_RUNNING || st == TH_READY) {
            int exp = st;
            if (atomic_cmpxchg_acq_rel(&t->state, &exp, TH_ZOMBIE)) {
                atomic_fetch_add_acq_rel(&g_zombie_count, 1);
                uint32_t lc = atomic_load_acquire(&t->on_cpu)
                              ? atomic_load_acquire(&t->last_cpu)
                              : atomic_load_acquire(&t->rq_cpu);
                spin_unlock_irqrestore(&g_proc_lock, fl);
                if (lc < cpu_count_total() && lc != 0u && apic_is_active() &&
                    atomic_load_acquire(&g_cpus[lc].state) == CPU_ONLINE) {
                    (void)apic_send_ipi(g_cpus[lc].apic_id, APIC_VEC_IPI_RESCHED);
                }
                return;
            }
        }
        spin_unlock_irqrestore(&g_proc_lock, fl);
        if (kernel_get_ticks_ms() - t0 > 3000u) {
            selftest_fail("smp_s0", "S0.3: timeout forcing CAS zombie state");
        }
        selftest_pause_yield();
    }
}

static void selftest_s0_3_sched_kill_race(void) {
    uint32_t online = cpu_count_online();
    memset(g_s03_yield_runs, 0, sizeof(g_s03_yield_runs));
    memset(g_s03_yield_snap, 0, sizeof(g_s03_yield_snap));
    memset(g_s03_cas_runs,   0, sizeof(g_s03_cas_runs));
    memset(g_s03_cas_snap,   0, sizeof(g_s03_cas_snap));

    /* Part A: Tight-loop thread_kill() of busy yielding kernel threads across remote CPUs. */
    for (int r = 0; r < S03_ROUNDS; r++) {
        uint32_t cpu_idx = 1u + (uint32_t)(r % (int)(online - 1u));
        atomic_store_release(&g_s03_yield_idx, r);
        int pid = thread_create_affinity("s03_yld", selftest_s03_busy_yield_fn, 1ULL << cpu_idx);
        if (pid <= 0) selftest_fail("smp_s0", "S0.3: failed to spawn busy yield worker");
        uint32_t t0 = kernel_get_ticks_ms();
        while (atomic_load_acquire(&g_s03_yield_runs[r]) == 0ULL) {
            if (kernel_get_ticks_ms() - t0 > 3000u) selftest_fail("smp_s0", "S0.3: yield worker never ran");
            selftest_pause_yield();
        }
        if (thread_kill(pid) != THREAD_KILL_OK) {
            selftest_fail("smp_s0", "S0.3: thread_kill(busy_yield) failed");
        }
        selftest_wait_pids_free(&pid, 1, 5000u, "smp_s0");
        g_s03_yield_snap[r] = atomic_load_acquire(&g_s03_yield_runs[r]);
        if (atomic_load_acquire(&g_zombie_count) != 0) {
            selftest_fail("smp_s0", "S0.3: g_zombie_count non-zero after yield worker reap");
        }
    }

    /* Part B: Tight-loop direct TH_RUNNING/TH_READY -> TH_ZOMBIE race against
     * schedule_locked() on CPU 1 while a peer thread forces constant context switches. */
    atomic_store_release(&g_s03_peer_stop, 0);
    int peer = thread_create_affinity("s03_pr", selftest_s03_peer_fn, 1ULL << 1);
    if (peer <= 0) selftest_fail("smp_s0", "S0.3: failed to spawn peer thread");

    for (int r = 0; r < S03_ROUNDS; r++) {
        atomic_store_release(&g_s03_cas_idx, r);
        int pid = thread_create_affinity("s03_cas", selftest_s03_busy_spin_fn, 1ULL << 1);
        if (pid <= 0) selftest_fail("smp_s0", "S0.3: failed to spawn busy spin worker");
        uint32_t t0 = kernel_get_ticks_ms();
        while (atomic_load_acquire(&g_s03_cas_runs[r]) == 0ULL) {
            if (kernel_get_ticks_ms() - t0 > 3000u) selftest_fail("smp_s0", "S0.3: spin worker never ran");
            selftest_pause_yield();
        }
        selftest_s03_force_zombie(pid);
        selftest_wait_pids_free(&pid, 1, 5000u, "smp_s0");
        g_s03_cas_snap[r] = atomic_load_acquire(&g_s03_cas_runs[r]);
        if (atomic_load_acquire(&g_zombie_count) != 0) {
            selftest_fail("smp_s0", "S0.3: g_zombie_count stuck > 0 (zombie resurrected)");
        }
    }

    /* Give remote CPUs several ticks and verify no killed thread ever ran again. */
    uint32_t w0 = kernel_get_ticks_ms();
    while (kernel_get_ticks_ms() - w0 < 25u) selftest_pause_yield();

    atomic_store_release(&g_s03_peer_stop, 1);
    selftest_wait_pids_free(&peer, 1, 5000u, "smp_s0");

    for (int r = 0; r < S03_ROUNDS; r++) {
        if (atomic_load_acquire(&g_s03_yield_runs[r]) != g_s03_yield_snap[r] ||
            atomic_load_acquire(&g_s03_cas_runs[r]) != g_s03_cas_snap[r]) {
            selftest_fail("smp_s0", "S0.3: killed thread ran again after reap");
        }
    }
    if (atomic_load_acquire(&g_zombie_count) != 0) {
        selftest_fail("smp_s0", "S0.3: g_zombie_count non-zero at end of test");
    }
}

/* S0.4: Verify TLB shootdown ack-timeout IPI retry + g_tlb_lock timeout retry
 * and permanent PMM frame quarantine (never freed or reallocated). */
static void selftest_s0_4_tlb_quarantine(void) {
    VmmAddressSpace *kas = vmm_kernel_as();
    VmmAddressSpace as;
    memset(&as, 0, sizeof(as));
    if (vmm_as_create(&as) != 0) {
        selftest_fail("smp_s0", "S0.4: vmm_as_create failed");
    }

    uint64_t pa1 = pmm_alloc_frame();
    uint64_t pa2 = pmm_alloc_frame();
    if (!pa1 || !pa2) {
        selftest_fail("smp_s0", "S0.4: pmm_alloc_frame failed");
    }
    uintptr_t va1 = (uintptr_t)USER_MMAP_BASE;
    uintptr_t va2 = (uintptr_t)(USER_MMAP_BASE + PAGE_SIZE);
    if (vmm_as_map_user_page(&as, va1, pa1, PTE_WRITABLE | PTE_NX | PTE_OWNED) != 0 ||
        vmm_as_map_user_page(&as, va2, pa2, PTE_WRITABLE | PTE_NX | PTE_OWNED) != 0) {
        selftest_fail("smp_s0", "S0.4: vmm_as_map_user_page failed");
    }
    /* Load AS briefly so active_cpus != 0, then return to kernel AS. */
    if (vmm_as_switch(&as) != 0 || vmm_as_switch(kas) != 0) {
        selftest_fail("smp_s0", "S0.4: vmm_as_switch failed");
    }

    uint64_t free0   = pmm_free_frames();
    uint64_t q0      = pmm_quarantined_frames();
    uint64_t ack_to0 = vmm_tlb_ack_timeout_count();
    uint64_t retry0  = vmm_tlb_ipi_retry_count();

    /* Part A: Ack timeout -> IPI retries -> quarantine on unmap and AS destroy. */
    vmm_tlb_selftest_set_inject(1);

    uint64_t out_pa = 0xDEADBEEFULL;
    if (vmm_as_unmap_user_page(&as, va1, &out_pa) != 0 || out_pa != 0ULL) {
        vmm_tlb_selftest_set_inject(0);
        selftest_fail("smp_s0", "S0.4: failed unmap did not suppress out_phys");
    }
    if (pmm_free_frames() != free0 ||
        pmm_quarantined_frames() != q0 + 1ULL ||
        !pmm_is_frame_quarantined(pa1) ||
        vmm_tlb_ipi_retry_count() != retry0 + 3ULL ||
        vmm_tlb_ack_timeout_count() != ack_to0 + 1ULL) {
        vmm_tlb_selftest_set_inject(0);
        selftest_fail("smp_s0", "S0.4: ack timeout did not retry IPIs and quarantine unmapped frame");
    }

    /* Defensive check: attempting pmm_free_frame on a quarantined frame must be a no-op. */
    pmm_free_frame(pa1);
    if (pmm_free_frames() != free0) {
        vmm_tlb_selftest_set_inject(0);
        selftest_fail("smp_s0", "S0.4: quarantined frame was freed by pmm_free_frame");
    }

    /* Destroying the AS under ack timeout must quarantine pa2 + PT + PD + PDPT + PML4 (5 frames). */
    if (vmm_as_destroy(&as) != 0) {
        vmm_tlb_selftest_set_inject(0);
        selftest_fail("smp_s0", "S0.4: vmm_as_destroy failed under ack timeout");
    }
    if (pmm_free_frames() != free0 ||
        pmm_quarantined_frames() != q0 + 6ULL ||
        !pmm_is_frame_quarantined(pa2) ||
        vmm_tlb_ipi_retry_count() != retry0 + 6ULL ||
        vmm_tlb_ack_timeout_count() != ack_to0 + 2ULL) {
        vmm_tlb_selftest_set_inject(0);
        selftest_fail("smp_s0", "S0.4: vmm_as_destroy failed to quarantine leaf and page-table frames");
    }

    /* Part B: g_tlb_lock acquire timeout -> retries -> quarantine on thread stack free.
     * Reuse slot 2 (whose KSTACK page tables are already allocated from S0.1..S0.3). */
    vmm_tlb_selftest_set_inject(0);
    void *stk = vmm_alloc_thread_stack(2, TH_STACK_BYTES);
    if (!stk) selftest_fail("smp_s0", "S0.4: vmm_alloc_thread_stack(2) failed");

    uint64_t free_stk = pmm_free_frames();
    uint64_t q1       = pmm_quarantined_frames();
    uint64_t lk_to0   = vmm_tlb_lock_timeout_count();

    vmm_tlb_selftest_set_inject(2);
    vmm_free_thread_stack(2);
    vmm_tlb_selftest_set_inject(0);

    size_t stk_pages = (TH_STACK_BYTES + PAGE_SIZE - 1ULL) / PAGE_SIZE;
    if (vmm_tlb_lock_timeout_count() != lk_to0 + 1ULL ||
        pmm_free_frames() != free_stk ||
        pmm_quarantined_frames() != q1 + (uint64_t)stk_pages) {
        selftest_fail("smp_s0", "S0.4: g_tlb_lock timeout did not quarantine thread stack frames");
    }

    /* Part C: Allocate and free 64 fresh frames and confirm none are quarantined. */
    static uint64_t probe[64];
    for (int i = 0; i < 64; i++) {
        probe[i] = pmm_alloc_frame();
        if (!probe[i] || probe[i] == pa1 || probe[i] == pa2 ||
            pmm_is_frame_quarantined(probe[i])) {
            selftest_fail("smp_s0", "S0.4: quarantined frame was reused by pmm_alloc_frame");
        }
    }
    for (int i = 0; i < 64; i++) {
        pmm_free_frame(probe[i]);
    }
}

/* S0.5: Verify DIMON_SYS_GET_AFFINITY returns 0 and writes full 64-bit mask
 * (including bit 63) through copy_to_user() while rejecting hostile pointers. */
static void selftest_s0_5_get_affinity(void) {
    atomic_store_release(&g_selftest_get_aff_or_mask, 1ULL << 63);
    int pid = process_spawn_elf_fs("/BIN/SMPAFF.ELF", 0);
    if (pid <= 0) {
        atomic_store_release(&g_selftest_get_aff_or_mask, 0ULL);
        selftest_fail("smp_s0", "S0.5: failed to spawn /BIN/SMPAFF.ELF");
    }
    selftest_wait_pids_free(&pid, 1, 5000u, "smp_s0");
    atomic_store_release(&g_selftest_get_aff_or_mask, 0ULL);
}

/* S0.6: Verify immediate preemption when preempt_count drops to 0 with IF=1
 * and need_resched set in spin_unlock(), preempt_enable(), and
 * spin_unlock_irqrestore(), while staying strictly out of IRQ and IF=0 context. */
static SpinLock g_s06_spin = SPINLOCK_INIT_RANK(LOCK_RANK_TEST_SPIN1, "s06_spin");
static int      g_s06_stage = 0;
static int      g_s06_waiter1_ran = 0;
static int      g_s06_waiter2_ran = 0;
static int      g_s06_waiter3_ran = 0;
static int      g_s06_fail_code = 0;

static void selftest_s06_waiter1_fn(void) { atomic_store_release(&g_s06_waiter1_ran, 1); }
static void selftest_s06_waiter2_fn(void) { atomic_store_release(&g_s06_waiter2_ran, 1); }
static void selftest_s06_waiter3_fn(void) { atomic_store_release(&g_s06_waiter3_ran, 1); }

static void selftest_s06_holder_fn(void) {
    CpuLocal *cpu = this_cpu();
    /* 1. spin_unlock() immediate preemption on remote reschedule IPI. */
    spin_lock(&g_s06_spin);
    atomic_store_release(&g_s06_stage, 1);
    while (atomic_load_acquire(&cpu->need_resched) == 0) {
        cpu_relax();
    }
    if (atomic_load_acquire(&g_s06_waiter1_ran) != 0) {
        spin_unlock(&g_s06_spin);
        atomic_store_release(&g_s06_fail_code, 1);
        return;
    }
    spin_unlock(&g_s06_spin);
    if (atomic_load_acquire(&g_s06_waiter1_ran) != 1) {
        atomic_store_release(&g_s06_fail_code, 2);
        return;
    }

    /* 2. Nested preempt_disable() depth 2 -> inner preempt_enable() must NOT
     *    preempt; outer preempt_enable() (1 -> 0) MUST preempt immediately. */
    preempt_disable();
    preempt_disable();
    atomic_store_release(&g_s06_stage, 2);
    while (atomic_load_acquire(&cpu->need_resched) == 0) {
        cpu_relax();
    }
    if (atomic_load_acquire(&g_s06_waiter2_ran) != 0) {
        preempt_enable();
        preempt_enable();
        atomic_store_release(&g_s06_fail_code, 3);
        return;
    }
    preempt_enable(); /* depth 2 -> 1 */
    if (atomic_load_acquire(&g_s06_waiter2_ran) != 0) {
        preempt_enable();
        atomic_store_release(&g_s06_fail_code, 4);
        return;
    }
    preempt_enable(); /* depth 1 -> 0 -> immediate preempt */
    if (atomic_load_acquire(&g_s06_waiter2_ran) != 1) {
        atomic_store_release(&g_s06_fail_code, 5);
        return;
    }

    /* 3. IRQ context (irq_depth > 0) and IF=0 MUST NOT preempt on unlock/enable;
     *    subsequent spin_unlock_irqrestore() restoring IF=1 MUST preempt immediately. */
    irq_enter();
    spin_lock(&g_s06_spin);
    atomic_store_release(&g_s06_stage, 3);
    while (atomic_load_acquire(&cpu->need_resched) == 0) {
        cpu_relax();
    }
    spin_unlock(&g_s06_spin); /* preempt_count 1->0, IF=1, irq_depth=1 -> NO preempt */
    if (atomic_load_acquire(&g_s06_waiter3_ran) != 0 ||
        atomic_load_acquire(&cpu->need_resched) == 0) {
        irq_exit();
        atomic_store_release(&g_s06_fail_code, 6);
        return;
    }

    uintptr_t fl = irq_save(); /* fl has IF=1; now IF=0 */
    irq_exit();                /* irq_depth 1->0 while IF=0 */
    preempt_disable();
    preempt_enable();          /* preempt_count 1->0, irq_depth=0, IF=0 -> NO preempt */
    if (atomic_load_acquire(&g_s06_waiter3_ran) != 0 ||
        atomic_load_acquire(&cpu->need_resched) == 0) {
        irq_restore(fl);
        atomic_store_release(&g_s06_fail_code, 7);
        return;
    }

    spin_lock(&g_s06_spin);
    spin_unlock_irqrestore(&g_s06_spin, fl); /* preempt_count 1->0 + IF=1 -> immediate preempt */
    if (atomic_load_acquire(&g_s06_waiter3_ran) != 1) {
        atomic_store_release(&g_s06_fail_code, 8);
        return;
    }
    atomic_store_release(&g_s06_stage, 4);
}

static void selftest_s0_6_preempt_latency(void) {
    uint64_t unlock_resched0 = atomic_load_acquire(&g_sched_preempt_unlock_count);

    for (int iter = 0; iter < 2; iter++) {
        atomic_store_release(&g_s06_stage, 0);
        atomic_store_release(&g_s06_waiter1_ran, 0);
        atomic_store_release(&g_s06_waiter2_ran, 0);
        atomic_store_release(&g_s06_waiter3_ran, 0);
        atomic_store_release(&g_s06_fail_code, 0);

        int hpid = thread_create_affinity("s06_hld", selftest_s06_holder_fn, 1ULL << 1);
        if (hpid <= 0) selftest_fail("smp_s0", "S0.6: failed to spawn holder");

        uint32_t t0 = kernel_get_ticks_ms();
        while (atomic_load_acquire(&g_s06_stage) < 1) {
            if (kernel_get_ticks_ms() - t0 > 3000u) selftest_fail("smp_s0", "S0.6: stage 1 timeout");
            selftest_pause_yield();
        }
        int w1 = thread_create_affinity("s06_w1", selftest_s06_waiter1_fn, 1ULL << 1);
        if (w1 <= 0) selftest_fail("smp_s0", "S0.6: failed to spawn waiter1");

        t0 = kernel_get_ticks_ms();
        while (atomic_load_acquire(&g_s06_stage) < 2 && atomic_load_acquire(&g_s06_fail_code) == 0) {
            if (kernel_get_ticks_ms() - t0 > 3000u) selftest_fail("smp_s0", "S0.6: stage 2 timeout");
            selftest_pause_yield();
        }
        if (atomic_load_acquire(&g_s06_fail_code) != 0) {
            selftest_fail("smp_s0", "S0.6: spin_unlock immediate preemption check failed");
        }
        int w2 = thread_create_affinity("s06_w2", selftest_s06_waiter2_fn, 1ULL << 1);
        if (w2 <= 0) selftest_fail("smp_s0", "S0.6: failed to spawn waiter2");

        t0 = kernel_get_ticks_ms();
        while (atomic_load_acquire(&g_s06_stage) < 3 && atomic_load_acquire(&g_s06_fail_code) == 0) {
            if (kernel_get_ticks_ms() - t0 > 3000u) selftest_fail("smp_s0", "S0.6: stage 3 timeout");
            selftest_pause_yield();
        }
        if (atomic_load_acquire(&g_s06_fail_code) != 0) {
            selftest_fail("smp_s0", "S0.6: preempt_enable immediate preemption check failed");
        }
        int w3 = thread_create_affinity("s06_w3", selftest_s06_waiter3_fn, 1ULL << 1);
        if (w3 <= 0) selftest_fail("smp_s0", "S0.6: failed to spawn waiter3");

        int pids[4] = { hpid, w1, w2, w3 };
        selftest_wait_pids_free(pids, 4, 5000u, "smp_s0");

        int fc = atomic_load_acquire(&g_s06_fail_code);
        if (fc != 0 || atomic_load_acquire(&g_s06_stage) != 4) {
            serial_printf("[TEST] smp_s0 S0.6 FAIL: fail_code=%d stage=%d\n",
                          fc, atomic_load_acquire(&g_s06_stage));
            selftest_fail("smp_s0", "S0.6: unlock/IRQ/IF preemption check failed");
        }
    }

    uint64_t unlock_delta = atomic_load_acquire(&g_sched_preempt_unlock_count) - unlock_resched0;
    if (unlock_delta < 4ULL) {
        serial_printf("[TEST] smp_s0 S0.6 FAIL: unlock_resched_delta=%llu (< 4)\n",
                      (unsigned long long)unlock_delta);
        selftest_fail("smp_s0", "S0.6: expected >= 4 synchronous unlock/preempt_enable reschedules");
    }
}

static void selftest_smp_s0(void) {
    uint64_t free_before = pmm_free_frames();
    uint64_t q_before    = pmm_quarantined_frames();
    uint32_t online      = cpu_count_online();
    if (online < 4u) selftest_fail("smp_s0", "expected >= 4 online CPUs for smp_s0");

    selftest_s0_1_mutex_kill();
    selftest_s0_2_safe_kill();
    selftest_s0_3_sched_kill_race();
    selftest_s0_4_tlb_quarantine();
    selftest_s0_5_get_affinity();
    selftest_s0_6_preempt_latency();

    if (atomic_load_acquire(&g_zombie_count) != 0) {
        selftest_fail("smp_s0", "non-zero g_zombie_count after smp_s0");
    }
    uint64_t q_delta = pmm_quarantined_frames() - q_before;
    if (pmm_free_frames() + q_delta != free_before) {
        selftest_fail("smp_s0", "frame leak after smp_s0");
    }
    serial_printf("[TEST] smp_s0 PASS: online=%u s0_1_mutex_kill=OK s0_2_safe_kill=OK s0_3_kill_race=OK s0_4_tlb_quarantine=%llu s0_5_get_aff=OK s0_6_preempt=OK zombies=0 leak=0\n",
                  (unsigned)online, (unsigned long long)q_delta);
}
#endif

/* --- Kernel Main --- */
void kernel_main(uint32_t magic, uintptr_t mb_info) {
    serial_init();
    serial_puts("\n=======================================================\n");
    serial_puts("  DimonOS-64 Native Bare-Metal Kernel (x86_64 Higher-Half)\n");
    serial_puts("=======================================================\n");
    serial_puts("Starting DimonOS-64 native desktop...\n");
    serial_printf("[DimonOS] kernel_main VMA=%p\n", (void *)(uintptr_t)kernel_main);

    /* Load higher-half GDT, 64-bit TSS (IST1=#DF, IST2=NMI), and 64-bit IDT
     * before Multiboot2/PMM/VMM initialization so any early CPU exception
     * prints a COM1 panic dump instead of causing a silent triple fault.
     * Hardware IRQs remain masked (cli) until PIC/PIT/PS2 setup finishes. */
    idt_init();
    cpu_security_init();
    fpu_init();

    if (!g_boot_nx_ok || !(g_boot_efer_lo & (1u << 11))) {
        serial_puts("[PANIC] CPU lacks NX/XD support (CPUID 0x80000001 EDX bit 20 missing); W^X cannot be enforced.\n");
        serial_puts("System halted.\n");
        for (;;) { cli(); hlt(); }
    }

    /* Parse Multiboot2 information, memory map & detect LFB */
    parse_multiboot(magic, mb_info);

    /* Initialize PMM and 4-level paging with guard pages below kernel/IST stacks */
    pmm_init(g_mb2_regions, g_mb2_region_count, g_mb2_phys, g_mb2_total_size);
    uint64_t lfb_bytes = (uint64_t)(g_lfb_pitch ? g_lfb_pitch : (DIMON64_LFB_WIDTH * 4u))
                       * (uint64_t)(g_lfb_height ? g_lfb_height : DIMON64_LFB_HEIGHT);
    if (lfb_bytes < DIMON64_VRAM_SIZE) lfb_bytes = DIMON64_VRAM_SIZE;
    g_lfb_mapped_size = lfb_bytes;
    uintptr_t guard_pages[5] = {
        (uintptr_t)kernel_stack_guard,
        (uintptr_t)g_ist1_df.guard,
        (uintptr_t)g_ist2_nmi.guard,
        (uintptr_t)g_ist3_db.guard,
        (uintptr_t)g_ist4_mc.guard
    };
    vmm_init(g_lfb_base, lfb_bytes, guard_pages, 5, &g_lfb_virt);
    vmm_tlb_init();
    acpi_init(g_mb2_acpi2_len ? g_mb2_acpi2_rsdp : NULL, g_mb2_acpi2_len,
              g_mb2_acpi1_len ? g_mb2_acpi1_rsdp : NULL, g_mb2_acpi1_len);
    syscall_init();

    /* Initialize Hardware IRQs (IDT/TSS already loaded above).
     * Always remap and mask both 8259 PICs first, configure PS/2 mouse while
     * all external IRQs are masked, then bring up BSP LAPIC + IOAPIC + calibrated
     * 1000 Hz LAPIC timer when MADT is present (8259 PIC + PIT is fallback only). */
    pic_remap_masked();
    mouse_init();
#ifdef DIMON_SELFTEST
    const char *apic_fault_name = NULL;
    if (cmdline_has_token("apic_fail=ioapic_map")) {
        apic_set_fault_inject(APIC_FAULT_IOAPIC_MAP);
        apic_fault_name = "ioapic_map";
    } else if (cmdline_has_token("apic_fail=route")) {
        apic_set_fault_inject(APIC_FAULT_ROUTE);
        apic_fault_name = "route";
    } else if (cmdline_has_token("apic_fail=calib")) {
        apic_set_fault_inject(APIC_FAULT_CALIB);
        apic_fault_name = "calib";
    }
#endif
    if (apic_init(acpi_get_info()) == 0) {
        sti();
        serial_printf("[DimonOS] Hardware initialized (%s + IOAPIC, IDT, LAPIC Timer 1000Hz [%s], PS/2 Kbd, PS/2 Mouse 800x600).\n",
                      apic_is_x2apic() ? "x2APIC" : "xAPIC",
                      apic_timer_calib_source());
#ifdef DIMON_SELFTEST
        if (cmdline_has_token("smp_fail_ap=1")) {
            smp_set_selftest_fail_ap(1);
        }
#endif
        smp_init(acpi_get_info());
    } else {
        pic_unmask_legacy();
        pit_init();
        sti();
        serial_puts("[DimonOS] Hardware initialized (PIC fallback, IDT, PIT 1000Hz, PS/2 Kbd, PS/2 Mouse 800x600).\n");
        smp_init(NULL);
    }

#ifdef DIMON_SELFTEST
    /* Deliberate exception self-tests (only built when DIMON_SELFTEST is set). */
    if (cmdline_has_token("test=div0")) {
        serial_puts("[TEST] Triggering deliberate division by zero (#DE)...\n");
        volatile uint32_t zero = 0;
        volatile uint32_t one = 1;
        volatile uint32_t res = one / zero;
        (void)res;
    }
    if (cmdline_has_token("test=pf")) {
        serial_puts("[TEST] Triggering deliberate page fault (#PF) at 0x0000123456789000...\n");
        volatile uint64_t *unmapped = (volatile uint64_t *)0x0000123456789000ULL;
        volatile uint64_t val = *unmapped;
        (void)val;
    }
    if (cmdline_has_token("test=wx_write")) {
        serial_puts("[TEST] Triggering deliberate W^X write to .text (#PF expected, ErrCode=0x3)...\n");
        volatile uint8_t *code_ptr = (volatile uint8_t *)(uintptr_t)kernel_main;
        *code_ptr = 0x90;
    }
    if (cmdline_has_token("test=wx_exec")) {
        serial_puts("[TEST] Triggering deliberate W^X exec on NX heap (#PF expected, ErrCode=0x11)...\n");
        uint8_t *buf = (uint8_t *)kmalloc(64);
        if (!buf) {
            serial_puts("[TEST] FAIL: kmalloc returned NULL\n");
            for (;;) { cli(); hlt(); }
        }
        buf[0] = 0xC3; /* retq */
        void (*heap_fn)(void) = (void (*)(void))(uintptr_t)buf;
        heap_fn();
    }
    if (cmdline_has_token("test=highmem")) {
        selftest_highmem();
    }
    if (cmdline_has_token("test=vmm_as")) {
        selftest_vmm_as();
    }
    if (cmdline_has_token("test=smep")) {
        selftest_smep();
    }
    if (cmdline_has_token("test=smap")) {
        selftest_smap();
    }
#endif

    /* Preemptive threads + background worker */
    thread_init();
    thread_start_workers();
    serial_puts("[DimonOS] Thread scheduler online (round-robin, 10ms quantum).\n");

    /* Initialize DimonSystem state and allocate paged VRAM back-buffer via kmalloc */
    static DimonSystem vm;
    vm_init(&vm);

    vm.mem = (uint8_t *)kmalloc(DIMON64_VRAM_SIZE);
    if (!vm.mem) {
        serial_puts("[DimonOS] FATAL: failed to allocate VRAM back-buffer from kmalloc!\n");
        for (;;) { cli(); hlt(); }
    }
    vm.memsize = DIMON64_VRAM_SIZE;
    memset(vm.mem, 0, DIMON64_VRAM_SIZE);
    serial_printf("[DimonOS] Paged VRAM back-buffer allocated via kmalloc at %p (%u KB).\n",
                  vm.mem, (unsigned)(DIMON64_VRAM_SIZE / 1024u));

    /* Configure GUI Callbacks */
    vm.gui_userdata = &vm;
    vm.gui_init_cb  = on_baremetal_gui_init;
    vm.gui_flush_cb = on_baremetal_gui_flush;
    vm.gui_poll_cb  = on_baremetal_gui_poll;

    /* PC Speaker as the PSG backend (non-blocking, muted by irq0). */
    vm.psg_userdata = &vm;
    vm.psg_play_cb  = on_baremetal_psg_play;

    /* Attach embedded ISO virtual disk first (read-only fallback). */
    size_t iso_size = (size_t)(_dimon_iso_end - _dimon_iso_start);
    if (iso_size >= 512) {
        vm.disk_data = _dimon_iso_start;
        vm.disk_sectors = (uint32_t)(iso_size / 512);
        vm.disk_writable = 0;
        vm.storage_mode = DIMON_STORAGE_READONLY;
        vm_block_unbind((DimonDisk *)&vm);
        serial_printf("[DimonOS] Attached embedded ISO disk: %u sectors (%u KB, read-only).\n",
                      vm.disk_sectors, (unsigned)(iso_size / 1024));
    } else {
        vm.storage_mode = DIMON_STORAGE_NODISK;
        serial_puts("[STORAGE] No embedded ISO disk present.\n");
    }

    /* Probe legacy ATA PRIMARY MASTER (the only supported writable device)
     * and promote it to the primary FAT16 volume when it passes all safety
     * checks. The CD-ROM / secondary / slave devices are never probed. */
    static Dimon64BlockDevice ata_device;
    int ata_rc = ata_detect(&ata_device);
    if (ata_rc == 0) {
        if (apic_is_active()) {
            ata_enable_irq();
        }
        if (!storage_try_mount_writable(&vm, &ata_device)) {
            serial_puts("[STORAGE] Active volume: READ-ONLY embedded disk.\n");
            if (vm.storage_mode != DIMON_STORAGE_READONLY && vm.storage_mode != DIMON_STORAGE_NODISK)
                vm.storage_mode = DIMON_STORAGE_ERROR;
            else if (vm.disk_data)
                vm.storage_mode = DIMON_STORAGE_READONLY;
        }
    } else {
        serial_puts("[STORAGE] No ATA data disk; desktop uses embedded read-only volume.\n");
        if (vm.disk_data) vm.storage_mode = DIMON_STORAGE_READONLY;
        else vm.storage_mode = DIMON_STORAGE_NODISK;
    }
    if (vm.storage_mode == DIMON_STORAGE_WRITABLE)
        serial_puts("[STORAGE] Mode=WRITABLE disk | Save persists across reboot.\n");
    else if (vm.storage_mode == DIMON_STORAGE_READONLY)
        serial_puts("[STORAGE] Mode=READ-ONLY embedded | Save reports no writable disk.\n");
    else
        serial_puts("[STORAGE] Mode=DISK UNAVAILABLE/ERROR | Open may fail.\n");

    g_root_disk = (DimonDisk *)&vm;

    /* Launch the native C desktop (Window Manager + 7 apps).
     * No os.bin / vm_step: all guest logic lives in desktop.c. */
#ifdef DIMON_SELFTEST
    if (cmdline_has_token("test=usermode")) {
        selftest_usermode();
    }
    if (cmdline_has_token("test=nmi")) {
        selftest_nmi();
    }
    if (cmdline_has_token("test=strict_smep")) {
        selftest_strict_smep();
    }
    if (cmdline_has_token("test=elf")) {
        selftest_elf();
    }
    if (cmdline_has_token("test=fpu")) {
        selftest_fpu();
    }
    if (cmdline_has_token("test=step0")) {
        selftest_step0(&vm);
    }
    if (cmdline_has_token("test=acpi_apic")) {
        selftest_acpi_apic();
    }
    if (cmdline_has_token("test=smp")) {
        selftest_smp();
    }
    if (cmdline_has_token("test=smp_nmi")) {
        selftest_smp_nmi();
    }
    if (cmdline_has_token("test=panic_smp")) {
        selftest_panic_smp();
    }
    if (cmdline_has_token("test=smp_1e3a")) {
        selftest_smp_1e3a();
    }
    if (cmdline_has_token("test=smp_locks")) {
        selftest_smp_locks();
    }
    if (cmdline_has_token("test=smp_sched")) {
        selftest_smp_sched();
    }
    if (cmdline_has_token("test=smp_fpu")) {
        selftest_smp_fpu();
    }
    if (cmdline_has_token("test=smp_tlb")) {
        selftest_smp_tlb();
    }
    if (cmdline_has_token("test=smp_storm")) {
        selftest_smp_storm();
    }
    if (cmdline_has_token("test=smp_s0")) {
        selftest_smp_s0();
    }
    if (apic_fault_name != NULL) {
        if (apic_is_active()) {
            selftest_fail("apic_fallback", "APIC remained active despite fault injection");
        }
        uint64_t p0 = g_pit_irq0_ticks;
        for (uint32_t iter = 0; iter < 5000u; iter++) {
            if (g_pit_irq0_ticks >= p0 + 1000ULL) break;
            hlt();
        }
        uint64_t p_delta = g_pit_irq0_ticks - p0;
        if (p_delta < 1000ULL || g_lapic_timer_ticks != 0ULL) {
            selftest_fail("apic_fallback", "PIT fallback did not advance >= 1000 ticks");
        }
        serial_printf("[TEST] apic_fallback PASS: fault=%s pit_ticks=%llu lapic_timer=0\n",
                      apic_fault_name, (unsigned long long)g_pit_irq0_ticks);
    }
    if (cmdline_has_token("test=napp")) {
        int nrc = desktop_selftest_napp(&vm, "/SNAKE.APP");
        serial_printf("[TEST] NAPP64 /SNAKE.APP 64-bit PIC selftest rc=%d\n", nrc);
        int brc = desktop_selftest_napp(&vm, "/BIGCODE.APP");
        serial_printf("[TEST] NAPP64 /BIGCODE.APP >4KB code selftest rc=%d\n", brc);
        if (nrc == 0 && brc == 0) serial_puts("[TEST] NAPP64 PASS\n");
    }
#endif
    serial_puts("[DimonOS] Starting native C desktop (no vm_step)...\n");
    desktop_run(&vm);

    /* desktop_run returns after a clean Exit OS request. */
    on_baremetal_gui_flush(&vm);
    serial_printf("[APIC] IRQ summary: active=%d mode=%s lapic_timer=%llu pit_irq0=%llu kbd=%llu mouse=%llu ata=%llu spurious=%llu\n",
                  apic_is_active(),
                  apic_is_active() ? (apic_is_x2apic() ? "x2APIC" : "xAPIC") : "PIC",
                  (unsigned long long)g_lapic_timer_ticks,
                  (unsigned long long)g_pit_irq0_ticks,
                  (unsigned long long)g_kbd_irq_count,
                  (unsigned long long)g_mouse_irq_count,
                  (unsigned long long)g_ata_irq_count,
                  (unsigned long long)g_spurious_irq_count);
    serial_puts("[DimonOS] Shutdown requested; final frame flushed.\n");
    serial_puts("[DimonOS] Requesting QEMU ACPI power-off.\n");
    outw(0x604, 0x2000);  /* QEMU PIIX4/ICH9 ACPI S5 (SeaBIOS) */
    outw(0xB004, 0x2000); /* QEMU PIIX4 ACPI S5 (OVMF / Bochs) */
    serial_puts("[DimonOS] System halted. You may close QEMU.\n");
    for (;;) {
        cli();
        hlt();
    }
}
