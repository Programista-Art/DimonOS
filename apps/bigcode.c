/* Multi-page NAPP64 test application (> 4 KiB of executable .text + .rodata).
 * Exercises dynamic header.code_size mapping across multiple R-X code pages
 * and verifies execution past the 4 KiB and 8 KiB offsets without #PF. */
#include <stdint.h>
#include <stddef.h>
#include "../napp.h"

static uint32_t g_big_hits = 1u;
static uint32_t g_big_acc  = 0u;

static const char g_big_label[] = "BIGCODE OK";

/* Place an executable sled > 8 KiB in .text so bigcode_high_step() is forced
 * well past the 4 KiB (0x1000) and 8 KiB (0x2000) page boundaries. */
__attribute__((noinline, section(".text.mid")))
static uint32_t bigcode_sled(uint32_t seed) {
    __asm__ volatile(".rept 8400\n\tnop\n\t.endr" : : : "memory");
    return seed + 0x1337u;
}

__attribute__((noinline, section(".text.zz_high")))
static uint32_t bigcode_high_step(uint32_t x) {
    /* Runs strictly past 8 KiB (page 2 of R-X code window). */
    uint32_t v = x ^ 0x5A5Au;
    v = (v << 3) ^ (v >> 2);
    g_big_hits++;
    g_big_acc ^= v;
    return g_big_acc;
}

__attribute__((section(".text.entry")))
void app_main(AppAPI *api) {
    g_big_hits = 1u;
    g_big_acc = bigcode_high_step(bigcode_sled(42u));
    if (api && api->draw_text) {
        api->draw_text(api->sys, 8, 8, g_big_label, 0xFFE2E8F0u);
    }
}

__attribute__((section(".text.zz_high")))
void snake_key(AppAPI *api, int key) {
    g_big_acc ^= bigcode_high_step((uint32_t)key);
    (void)api;
}

__attribute__((section(".text.zz_high")))
void snake_timer(AppAPI *api) {
    g_big_acc ^= bigcode_high_step(g_big_hits);
    (void)api;
}

__attribute__((section(".text.zz_high")))
void snake_draw(AppAPI *api) {
    if (!api) return;
    if (api->fill_rect) {
        api->fill_rect(api->sys, 0, 0, 120, 40, 0xFF0F172Au);
    }
    if (api->draw_text) {
        api->draw_text(api->sys, 8, 12, g_big_label, 0xFF38BDF8u);
    }
}
