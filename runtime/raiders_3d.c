// Splatoon Raiders' 3D size (TOTK_RAIDERS_3D), live: the quality modes of the 3D upscaler.
//
// The game draws its 3D at two thirds of the output on each side and has its upscaler enlarge it. recomp/raiders_3d.py
// sends the one call that asks for that size (main+0x34197ec, a call of main+0x320bc80) here. The game's function runs
// as always, then the size of the chosen mode takes its result's place. Every view asks again in every frame, so a
// change applies at once.
//
// A view that the game does not enlarge gets the output's own size as the answer, and no upscale follows it (the
// workshop's menu, the end of a mission). Its size stays: made smaller, it filled only the top left of the screen.
//
// `full` is made at the start instead (resolution.c raiders_scene_build): the game's upscaler is off, so this call never
// happens, and its render targets need the larger heap reserved there.
#include <string.h>

#include "cfg.h"
#include "dispatch.h"
#include "host.h"
#include "layout.h"

#define SLOT 0x400ull                  // recomp/raiders_3d.py
#define INPUT_SIZE_OFF 0x320bc80ull

// Render size over output size, as num / den. `game` is not in it: the game's own two thirds.
static const struct { const char *name; unsigned num, den; } modes[] = {
    {"balanced", 10, 17}, {"performance", 1, 2}, {"ultra", 1, 3},
};

static int mode_now(void) {
    const char *v = cfg_value("TOTK_RAIDERS_3D");
    for (int i = 0; i < (int)(sizeof modes / sizeof *modes); i++)
        if (!strcmp(v, modes[i].name)) return i;
    return -1;
}

static unsigned scaled(unsigned out, int m) { return (out * modes[m].num + modes[m].den - 1) / modes[m].den; }

// x0 the upscaler, x1 the output's size (h << 32 | w), w2 the step the size is rounded to, s0 the view's own scale.
static void on_input_size(Cpu *c) {
    const uint64_t out = c->x[1];
    uint64_t size = rt_call(c, MOD_MAIN_BASE + INPUT_SIZE_OFF, 3, c->x[0], out, c->x[2]);
    int m = mode_now();
    unsigned ow = (unsigned)out, oh = (unsigned)(out >> 32), w = (unsigned)size, h = (unsigned)(size >> 32);
    const int enlarged = w < ow && h < oh;
    if (m >= 0 && enlarged && ow <= 8192 && oh <= 8192) {
        unsigned nw = scaled(ow, m), nh = scaled(oh, m);
        if (nw < w && nh < h) size = (uint64_t)nh << 32 | nw;   // never above what the game asked for (it asks for less while loading)
    }
    static int said = -1;   // the views are set up on several threads: at worst a line twice
    if (__atomic_load_n(&said, __ATOMIC_RELAXED) != m && size && enlarged) {
        __atomic_store_n(&said, m, __ATOMIC_RELAXED);
        rt_log("raiders 3d: %s, %ux%u for an output of %ux%u", m < 0 ? "the game's own size" : modes[m].name, (unsigned)size,
               (unsigned)(size >> 32), ow, oh);
    }
    c->x[0] = size;
}

void raiders_3d_init(void) {
    if (rt_patch_set("raiders3d") < 0) return;
    rt_register_host((uint64_t)(uintptr_t)rt_patch_page() + SLOT, on_input_size);
}

int raiders_3d_live(void) { return rt_patch_enabled(rt_patch_set("raiders3d")); }
