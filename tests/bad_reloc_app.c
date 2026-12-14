/* Negative test app for tools/mknapp.py: contains a static pointer table
 * which emits R_X86_64_64 absolute relocations and must be rejected. */
#include <stdint.h>
#include "../napp.h"

static const char *const bad_names[] = { "alpha", "beta" };

void app_main(AppAPI *api) {
    if (api && api->draw_text) {
        api->draw_text(api->sys, 0, 0, bad_names[0], 0xFFFFFFFFu);
    }
}

void snake_key(AppAPI *api, int key) {
    if (api && api->draw_text) {
        api->draw_text(api->sys, 0, 0, bad_names[key & 1], 0xFFFFFFFFu);
    }
}

void snake_timer(AppAPI *api) { (void)api; }
void snake_draw(AppAPI *api)  { (void)api; }
