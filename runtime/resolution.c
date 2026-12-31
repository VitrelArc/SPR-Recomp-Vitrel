// Game resolution: the size the game composes its frame in (its output: canvas, UI and swapchain) and the size of its
// 3D scene, above the shipped 1920x1080 and 1600x900. The game does the rendering itself, as with the community
// resolution mods (UltraCam, Visual Fixes): the patch sets output and scene (recomp/patches-v121.txt,
// patches-v143.txt; MacNativeGames games/totk/runtime/game_patches.c and game_patches_v143.c, MIT, Copyright (c) 2026
// MacNativeGames contributors) make the game read both sizes from the patch page, and the texture heap that holds the
// output- and scene-sized render targets grows with them.
//
// Settings, read at start: TOTK_OUTPUT_RES = <w>x<h> (default 1920x1080, the game's own), TOTK_RENDER_SCALE = the
// scene's size relative to the output: "game" (default, 5/6, the game's 1600x900 at 1080p) or a percentage; above 100
// the game supersamples its scene, which smooths edges (anti-aliasing) at the cost of GPU time. The game's own final
// pass (FSR 1 EASU) scales the scene to the output; the present scales the output to the window (vk_fsr.c).
//
// Patch page: +16 the scene size {w, h} as floats, +32 the output size and +48 the swapchain size as {w, h} in one
// 64-bit word, +40 the renderer (1.2.1) or display configuration (1.4.3) the patched code stores there.
// +56 the camera's aspect ratio as a float when the output is not 16:9 (set aspect), +60 the field-of-view factor
// (set fov, res_fov_live).
// 1.4.3 scales the scene it reads by output width / 1920 (a 2560x1440 output renders its 1600x900 scene at 2128x1200;
// MacNativeGames measured the same), so its page holds the wanted size divided by that factor and the game's 5/6 needs
// no scene patch. 1.2.1 renders the size it reads (1600x900 on a 2560x1440 output): its page holds the wanted size, and
// the scene set is on whenever the output differs from 1920x1080.
//
// Heap: agl's DynamicTextureAllocator is one fixed heap, "DynamicTextureAllocatorMem" in
// System/HeapSize/Product.Nin_NX_NVN.HeapDef.byml.zs (113664 KiB, carved from "Graphics", 201728 KiB). At 2560x1440
// the shipped size runs out at the title screen. Both heaps grow by the same amount: the shipped size times the output's
// pixel ratio above 1920x1080 plus the scene's above 1600x900 (MacNativeGames' measurement: a 3440x1440 canvas with a
// 4620x1935 scene crashed at +258 MiB and loaded at +400 MiB; this formula gives +750 MiB there). romfs.c serves the
// rewritten table (res_heapdef_build) in place of the original; memory.c adds the amount to the application pool, so
// no other heap shrinks. Without the rewritten table (a RomFS that lacks it, a format this code does not know) the
// patch sets stay off and the game keeps its own sizes.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

#include "cfg.h"
#include "cpu.h"
#include "host.h"
#include "platform/platform.h"
#include "nvn_api.h"
#include "res_upscaler.h"

#define BASE_W 1920
#define BASE_H 1080
#define SCENE_W 1600
#define SCENE_H 900
#define DTA_KIB 113664u      // DynamicTextureAllocatorMem, shipped
#define SCENE_MAX 4096       // per side, as MacNativeGames' TOTK_RENDER_RES

static struct {
    int decided;
    unsigned ow, oh, sw, sh;   // output and scene
    int scene_set;             // the scene differs from the game's 5/6 of the output
    int heapdef_ok;            // romfs.c serves the grown HeapDef
    int on;                    // res_init switched the patch sets on
} R;

static void decide(void) {
    if (R.decided) return;
    R.decided = 1;
    R.ow = BASE_W;
    R.oh = BASE_H;
    const char *o = cfg_value("TOTK_OUTPUT_RES");
    unsigned w = 0, h = 0;
    char tail;
    if (sscanf(o, "%ux%u%c", &w, &h, &tail) == 2 && w >= 1280 && h >= 720 && w <= 7680 && h <= 4320) {
        R.ow = w & ~1u;
        R.oh = h & ~1u;
    } else {
        rt_log("resolution: TOTK_OUTPUT_RES=%s is not <width>x<height> in 1280x720..7680x4320; 1920x1080", o);
    }
    const char *s = cfg_value("TOTK_RENDER_SCALE");
    double k = 5.0 / 6.0;
    if (strcmp(s, "game")) {
        char *end;
        double pct = strtod(s, &end);
        if (end != s && !*end && pct >= 25 && pct <= 400) {
            k = pct / 100.0;
            R.scene_set = 1;
        } else {
            rt_log("resolution: TOTK_RENDER_SCALE=%s is not game or a percentage 25..400; game", s);
        }
    }
    double sw = R.ow * k, sh = R.oh * k;
    double fit = fmin(1.0, fmin(SCENE_MAX / sw, SCENE_MAX / sh));
    if (fit < 1.0) R.scene_set = 1;
    R.sw = (unsigned)(sw * fit + 0.5);
    R.sh = (unsigned)(sh * fit + 0.5);
}

static int bigger(void) {
    // These sizes and HeapDef belong to TotK. Bananza uses dkb_wide_init.
    if (!rt_game_version) return 0;
    decide();
    return R.ow != BASE_W || R.oh != BASE_H || R.scene_set;
}

// SPR with its 3D at the output's size (raiders_3d = full): the same agl heap, "DynamicTextureAllocatorMem" in
// System/HeapSize/Product.Nin_Ounce_NVN2.HeapDef.byml.zs (307200 KiB, carved from "Graphics", whose size -1 takes what
// is left), holds the render targets. Sized for the 3D at two thirds of the output, it ran out early in the fourth
// mission (map 4) (the target lookup in main+0x32a5f00 then read its null result at main+0x32a7ca8). The full-size 3D
// targets take about 2.25 times the memory, so the heap grows by 1.5 times its shipped size, to 2.5 times; the
// application pool grows by the same amount (memory.c), so Graphics and no other heap shrinks.
#define RAIDERS_DTA_EXTRA_KIB (307200ull * 3 / 2)

uint64_t res_heap_extra_kib(void) {
    if (raiders_scene_full()) return RAIDERS_DTA_EXTRA_KIB;
    if (!bigger()) return 0;
    double grow = fmax(0.0, (double)R.ow * R.oh / (BASE_W * BASE_H) - 1.0) +
                  fmax(0.0, (double)R.sw * R.sh / (SCENE_W * SCENE_H) - 1.0);
    if (grow <= 0) return 0;
    return (uint64_t)ceil(DTA_KIB * (1.0 + grow) / 1024.0) * 1024 - DTA_KIB;
}

uint64_t res_heap_extra_bytes(void) { return ((res_heap_extra_kib() << 10) + 0x1fffff) & ~0x1fffffull; }

// ---- the HeapDef table. BYML version 2..7, little endian ("YB"): a hash node is {u8 0xC1, u24 count} and count
// entries {u24 key index, u8 type, u32 value}; an int (type 0xD1) is stored in the entry, so a size changes in place.
typedef struct { uint8_t *p; size_t n; uint32_t keys; } Byml;

static int u32_at(const Byml *b, size_t off, uint32_t *v) {
    if (off + 4 > b->n) return 0;
    memcpy(v, b->p + off, 4);
    return 1;
}

static const char *key_name(const Byml *b, uint32_t k) {
    uint32_t head, at;
    if (!u32_at(b, b->keys, &head) || (head & 0xff) != 0xc2 || k >= head >> 8 || !u32_at(b, b->keys + 4 + 4 * k, &at) ||
        b->keys + at >= b->n || !memchr(b->p + b->keys + at, 0, b->n - b->keys - at))
        return NULL;
    return (const char *)b->p + b->keys + at;
}

// The offset of the value of hash node `node`'s entry `name`, which must have type `type`; 0 when there is none.
static size_t field(const Byml *b, uint32_t node, const char *name, uint8_t type) {
    uint32_t head;
    if (!u32_at(b, node, &head) || (head & 0xff) != 0xc1) return 0;
    for (uint32_t i = 0; i < head >> 8; i++) {
        uint32_t e;
        if (!u32_at(b, node + 4 + 8 * (size_t)i, &e)) return 0;
        const char *k = key_name(b, e & 0xffffff);
        if (k && !strcmp(k, name)) return e >> 24 == type ? node + 8 + 8 * (size_t)i : 0;
    }
    return 0;
}

static size_t heap_size_field(const Byml *b, uint32_t heaps, const char *heap) {
    size_t at = field(b, heaps, heap, 0xc1);
    uint32_t node;
    return at && u32_at(b, at, &node) ? field(b, node, "Size", 0xd1) : 0;
}

int res_heapdef_build(const void *in, size_t n, void **out, size_t *out_n) {
    uint64_t extra = res_heap_extra_kib();
    *out = NULL;
    if (!extra) return 0;
    if (ZSTD_getDictID_fromFrame(in, n)) {
        rt_log("resolution: the HeapDef table needs a zstd dictionary; the game keeps its own resolution");
        return 0;
    }
    unsigned long long raw = ZSTD_getFrameContentSize(in, n);
    if (raw == ZSTD_CONTENTSIZE_UNKNOWN || raw == ZSTD_CONTENTSIZE_ERROR || raw > (64u << 20)) {
        rt_log("resolution: the HeapDef table is not a zstd frame with a size; the game keeps its own resolution");
        return 0;
    }
    Byml b = {malloc((size_t)raw), (size_t)raw, 0};
    if (!b.p) return 0;
    size_t got = ZSTD_decompress(b.p, b.n, in, n);
    uint32_t root, heaps = 0;
    uint16_t ver = 0;
    if (!ZSTD_isError(got) && got == b.n && b.n >= 16) memcpy(&ver, b.p + 2, 2);
    size_t heaps_at = 0, dta_at = 0, gfx_at = 0;
    if (ver >= 2 && ver <= 7 && !memcmp(b.p, "YB", 2) && u32_at(&b, 4, &b.keys) && u32_at(&b, 12, &root) &&
        (heaps_at = field(&b, root, "Heaps", 0xc1)) && u32_at(&b, heaps_at, &heaps)) {
        dta_at = heap_size_field(&b, heaps, "DynamicTextureAllocatorMem");
        gfx_at = heap_size_field(&b, heaps, "Graphics");
    }
    if (!dta_at || !gfx_at) {
        rt_log("resolution: the HeapDef table has no DynamicTextureAllocatorMem / Graphics sizes; the game keeps its own "
               "resolution");
        free(b.p);
        return 0;
    }
    int32_t dta, gfx;
    memcpy(&dta, b.p + dta_at, 4);
    memcpy(&gfx, b.p + gfx_at, 4);
    int32_t dta2 = dta + (int32_t)extra, gfx2 = gfx < 0 ? gfx : gfx + (int32_t)extra;   // -1 (SPR): the rest, grown with the pool
    memcpy(b.p + dta_at, &dta2, 4);
    memcpy(b.p + gfx_at, &gfx2, 4);
    size_t cap = ZSTD_compressBound(b.n);
    void *z = malloc(cap);
    size_t zn = z ? ZSTD_compress(z, cap, b.p, b.n, 9) : 0;
    free(b.p);
    if (!z || ZSTD_isError(zn)) {
        free(z);
        return 0;
    }
    *out = z;
    *out_n = zn;
    rt_log("resolution: HeapDef DynamicTextureAllocatorMem %d -> %d KiB, Graphics %d -> %d KiB", dta, dta2, gfx, gfx2);
    return 1;
}

void res_heapdef_served(void) { R.heapdef_ok = 1; }

// ---- start: the patch page and the sets
static uint64_t pack(unsigned w, unsigned h) { return (uint64_t)h << 32 | w; }

void res_init(void) {
    if (!rt_game_version) {
        dkb_wide_init();
        return;
    }
    if (!bigger()) {
        rt_log("resolution: the game's own (output 1920x1080, scene 1600x900)");
        return;
    }
    int output = rt_patch_set("output"), scene = rt_patch_set("scene");
    if (output < 0 || scene < 0) {
        rt_log("resolution: the generated C has no output and scene patch sets; the game keeps its own resolution");
        return;
    }
    fs_init();   // romfs.c serves the grown HeapDef from here on (res_heapdef_served)
    if (res_heap_extra_kib() && !R.heapdef_ok) {   // sizes at or below the shipped ones fit the shipped heaps
        rt_log("resolution: no grown HeapDef table; the game keeps its own resolution");
        return;
    }
    uint8_t *page = rt_patch_page();
    double k = RT_V143 ? (double)R.ow / BASE_W : 1.0;   // 1.4.3's own scaling of the scene with the output width
    int scene_on = R.scene_set || (!RT_V143 && (R.ow != BASE_W || R.oh != BASE_H));
    float sc[2] = {(float)(R.sw / k), (float)(R.sh / k)};
    uint64_t out = pack(R.ow, R.oh), none = 0;
    memcpy(page + 16, sc, sizeof sc);
    memcpy(page + 32, &out, 8);
    memcpy(page + 40, &none, 8);
    memcpy(page + 48, &out, 8);
    rt_patch_switch(output, R.ow != BASE_W || R.oh != BASE_H);
    rt_patch_switch(scene, scene_on);
    R.on = 1;
    // Another shape than 16:9 (more than 1% off): the camera takes the output's ratio (recomp/patches-v121.txt and
    // patches-v143.txt, set aspect), so a 21:9 output shows more of the world at the sides instead of a stretched 16:9 view. The HUD's layouts
    // for that shape come from romfs-patches-<w>x<h> (romfs.c overlay_init, tools/make_romfs_patches.py --aspect).
    double ratio = (double)R.ow / R.oh, game = (double)BASE_W / BASE_H;
    int aspect = rt_patch_set("aspect");
    if (!res_is_16x9(R.ow, R.oh)) {
        if (aspect < 0) {
            rt_log("resolution: output %ux%u is not 16:9 and this game version has no camera aspect patch; the view "
                   "is stretched", R.ow, R.oh);
        } else {
            float r = (float)ratio;
            memcpy(page + 56, &r, sizeof r);
            rt_patch_switch(aspect, 1);
            rt_log("resolution: camera aspect ratio %.4f (16:9 is %.4f)", ratio, game);
        }
    } else {
        rt_patch_switch(aspect, 0);   // the page holds no ratio
    }
    rt_log("resolution: output %ux%u, scene %ux%u%s; texture heap +%llu KiB", R.ow, R.oh, R.sw, R.sh,
           scene_on ? "" : " (the game's own 5/6 of the output)", (unsigned long long)res_heap_extra_kib());
}

// 16:9 within 1% (1366x768 counts): the shape the game's own layouts and camera are made for.
int res_is_16x9(unsigned w, unsigned h) {
    double rel = ((double)w / h) / ((double)BASE_W / BASE_H);
    return rel >= 0.99 && rel <= 1.01;
}

// The game resolution asks for a romfs-patches-<w>x<h> overlay: it is not 16:9 and the game version has the camera
// aspect patch (set aspect); the UI layouts of another shape only fit a camera that follows the same shape.
int res_wants_wide_overlay(const unsigned out[2]) {
    if (!rt_game_version) return dkb_wide_output(NULL);
    return !res_is_16x9(out[0], out[1]) && rt_patch_set("aspect") >= 0;
}

// Field of view (TOTK_FOV, percent of the game's own, 70..140, live): the camera's vertical view angle times the
// factor on page +60 (recomp/patches-v143.txt, set fov). The horizontal angle follows through the aspect ratio. 100
// switches the set off, so the camera code is the game's own. Runs on a settings change (vk_present.c
// window_settings_live), the first time at the first present.
#define FOV_MIN 70
#define FOV_MAX 140
void res_fov_live(void) {
    static int set = -2, shown = 100;
    if (set == -2) set = rt_patch_set("fov");
    int pct = cfg_int("TOTK_FOV");
    pct = pct < FOV_MIN ? FOV_MIN : pct > FOV_MAX ? FOV_MAX : pct;
    if (pct == shown) return;
    shown = pct;
    if (set < 0) {
        rt_log("resolution: this game version has no field-of-view patch; TOTK_FOV=%d does nothing", pct);
        return;
    }
    float k = pct / 100.0f;
    memcpy((uint8_t *)rt_patch_page() + 60, &k, sizeof k);   // before the switch: a site that sees it on reads k
    rt_patch_switch(set, pct != 100);
    rt_log("resolution: field of view %d%% of the game's", pct);
}

void res_wanted(unsigned out[2]) {
    if (!rt_game_version) {
        dkb_wide_output(out);
        return;
    }
    decide();
    out[0] = R.ow, out[1] = R.oh;
}

// Bananza: the sizes of the game's own compute upscaler, noted at its dispatch (vk_exec_draw.c op_dispatch) on the
// replaying thread and read by the menu thread. The sizes and the frame stamp are two atomics; a read between the two
// stores sees an old stamp with new sizes at worst, which only delays the staleness by a frame.
static uint64_t up_sizes, up_frame;

void res_note_upscaler(unsigned in_w, unsigned in_h, unsigned out_w, unsigned out_h) {
    uint64_t p = res_up_pack(in_w, in_h, out_w, out_h);
    uint64_t old = __atomic_exchange_n(&up_sizes, p, __ATOMIC_RELAXED);
    __atomic_store_n(&up_frame, __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
    if ((old >> 32) != (p >> 32)) rt_log("upscaler: %ux%u -> %ux%u", in_w, in_h, out_w, out_h);
}

int res_sizes(unsigned out[2], unsigned scene[2]) {
    if (!rt_game_version) {
        // Bananza has no scene size of its own to report: the upscaler's input and output stand in for them.
        uint64_t p = __atomic_load_n(&up_sizes, __ATOMIC_RELAXED);
        int fresh = res_up_fresh(p, __atomic_load_n(&up_frame, __ATOMIC_RELAXED),
                                 __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));
        res_up_unpack(fresh ? p : 0, scene, out);
        return fresh;
    }
    decide();
    out[0] = R.on ? R.ow : BASE_W, out[1] = R.on ? R.oh : BASE_H;
    scene[0] = R.on ? R.sw : SCENE_W, scene[1] = R.on ? R.sh : SCENE_H;
    return 1;
}

// ---- Splatoon Raiders' 3D at the output's size (TOTK_RAIDERS_3D=full; the other sizes are raiders_3d.c's)
// The game draws its 3D at two thirds of the output (1280x720 for 1920x1080, 2560x1440 for 3840x2160) and its upscaler
// network brings it to the output. Its graphics settings file, Gyml/Default.game__gfx__parameter__ModuleParam.bgyml,
// has a ResolutionSetting whose EnableNdsr turns the upscaler off, and the game then draws its 3D at the output's size
// with its own SMAA. The shipped file leaves the key out (it is on by default), so the key is added: the BYML's sorted
// key table is written again at the end of the file with it, every hash entry's key index past it moves up by one, and
// ResolutionSetting is written again with the new entry.
// The answer of the start: the setting can change while playing, the heap and the game's upscaler cannot.
int raiders_scene_full(void) {
    static int full = -1;
    if (full < 0) full = !strcmp(rt_game_target, "raiders") && !strcmp(cfg_value("TOTK_RAIDERS_3D"), "full");
    return full;
}

enum { RSB_NODES = 256 };
typedef struct { uint32_t at[RSB_NODES]; int n; } ByNodes;

// Adds 1 to every key index >= first in the hash nodes under `node`, each once (a node can be shared). 0 on a node out of bounds.
static int byml_shift_keys(Byml *b, uint32_t node, uint32_t first, ByNodes *seen) {
    uint32_t head;
    for (int i = 0; i < seen->n; i++)
        if (seen->at[i] == node) return 1;
    if (seen->n == RSB_NODES || !u32_at(b, node, &head)) return 0;
    seen->at[seen->n++] = node;
    uint32_t count = head >> 8, hash = (head & 0xff) == 0xc1;
    if (!hash && (head & 0xff) != 0xc0) return 0;
    size_t vals = (size_t)node + 4 + (hash ? 0 : ((size_t)count + 3) & ~(size_t)3);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t e, v;
        uint8_t type;
        if (!u32_at(b, hash ? vals + 8 * (size_t)i + 4 : vals + 4 * (size_t)i, &v)) return 0;
        if (hash) {
            u32_at(b, vals + 8 * (size_t)i, &e);
            type = (uint8_t)(e >> 24);
            if ((e & 0xffffff) >= first) e++;
            memcpy(b->p + vals + 8 * (size_t)i, &e, 4);
        } else {
            type = b->p[(size_t)node + 4 + i];
        }
        if ((type == 0xc0 || type == 0xc1) && !byml_shift_keys(b, v, first, seen)) return 0;
    }
    return 1;
}

int raiders_scene_build(const void *in, size_t n, void **out, size_t *out_n) {
    static const char key[] = "EnableNdsr";
    uint32_t root, set = 0, head, shead;
    size_t set_at;
    *out = NULL;
    if (n < 16 || n > (1u << 20) || memcmp(in, "YB", 2)) goto unknown;
    Byml b = {malloc(2 * n + 4096), n, 0};   // room for the key table and the node again
    if (!b.p) return 0;
    memcpy(b.p, in, n);
    if (!u32_at(&b, 4, &b.keys) || !u32_at(&b, 12, &root) || !u32_at(&b, b.keys, &head) || (head & 0xff) != 0xc2 ||
        !(set_at = field(&b, root, "ResolutionSetting", 0xc1)) || !u32_at(&b, set_at, &set) || !u32_at(&b, set, &shead))
        goto bad;
    size_t own = field(&b, set, key, 0xd0);
    if (own) {   // a mod's file has the key already
        memset(b.p + own, 0, 4);
        *out = b.p, *out_n = n;
        return 1;
    }
    uint32_t count = head >> 8, first = 0, entries = shead >> 8;
    for (uint32_t k = 0; k < count; k++) {
        const char *s = key_name(&b, k);
        if (!s || !strcmp(s, key)) goto bad;
        if (strcmp(s, key) < 0) first = k + 1;
    }
    ByNodes seen = {.n = 0};
    if (!byml_shift_keys(&b, root, first, &seen)) goto bad;
    size_t at = (n + 3) & ~(size_t)3;
    memset(b.p + n, 0, at - n);
    // The key table: head, count + 2 offsets from its start (the last is its end), the strings
    size_t tab = at, str = 4 + 4 * ((size_t)count + 2);
    uint32_t w = 0xc2 | (count + 1) << 8;
    memcpy(b.p + tab, &w, 4);
    for (uint32_t k = 0; k <= count; k++) {
        const char *s = k == first ? key : key_name(&b, k < first ? k : k - 1);
        size_t len = strlen(s) + 1;
        if (tab + str + len + 64 + 8 * (size_t)entries > 2 * n + 4096) goto bad;
        memcpy(b.p + tab + str, s, len);
        w = (uint32_t)str;
        memcpy(b.p + tab + 4 + 4 * (size_t)k, &w, 4);
        str += len;
    }
    w = (uint32_t)str;
    memcpy(b.p + tab + 4 + 4 * ((size_t)count + 1), &w, 4);
    at = (tab + str + 3) & ~(size_t)3;
    memset(b.p + tab + str, 0, at - tab - str);
    // ResolutionSetting with its entries in key order
    size_t node = at;
    w = 0xc1 | (entries + 1) << 8;
    memcpy(b.p + at, &w, 4);
    at += 4;
    int put = 0;
    for (uint32_t i = 0; i <= entries; i++) {
        uint32_t e[2] = {0, 0};
        if (i < entries) memcpy(e, b.p + set + 4 + 8 * (size_t)i, 8);
        if (!put && (i == entries || (e[0] & 0xffffff) > first)) {
            uint32_t add[2] = {first | 0xd0u << 24, 0};
            memcpy(b.p + at, add, 8);
            at += 8;
            put = 1;
        }
        if (i < entries) {
            memcpy(b.p + at, e, 8);
            at += 8;
        }
    }
    w = (uint32_t)tab;
    memcpy(b.p + 4, &w, 4);
    w = (uint32_t)node;
    memcpy(b.p + set_at, &w, 4);
    *out = b.p, *out_n = at;
    rt_log("raiders 3d: drawn at the output's size, the game's upscaler is off");
    return 1;
bad:
    free(b.p);
unknown:
    rt_log("raiders 3d: the graphics settings file is not the one this code knows; the game keeps its upscaler");
    return 0;
}

// ---- Splatoon Raiders ultrawide (TOTK_RAIDERS_WIDE: off, 21:9 = 2560x1080, 32:9 = 3072x864, or 3440x1440,
// 3840x1600, 3840x1620 (the shape of a 5120x2160 screen), 3840x1080)
// The graphics module's resolution update (main+34eb2c0) takes the size the display mode asks for (3840x2160 docked,
// times a float of the display class: 0.8 at class 1, 3072x1728) and caps each side by the class's entry of the table
// at main+4162c24 (640x480 ... 3840x2160), then sizes its render targets, its 3D scene (two thirds of the output) and
// the window crop from the result. It recomputes only when the class changes, so class 0 (2160p, the resolution
// object's initial state) never reads the table. raiders_wide_init writes the wide size over the class 1 entry
// (2560x1440) and ov_system.c ov_graphics_scale then reports class 1: the game composes its frame at that size, as the
// window crop and the upscaler show (1707x720 -> 2560x1080). 3072 is the widest class 1 asks for.
// Wider sizes (issue #13): the class's factor is a pair of floats in the resolution object (x then y, at
// object + 0x208 * mode + 0xf0 + class * 8 + 0x1e4, mode the int8 the update reads at +0x546 or +0x548).
// raiders_wide_scale runs at the update's entry and sets class 1's 0.8 to 1.0 in both modes, so the game asks for
// 3840x2160 and the table entry caps it to the wide size. 3840 is the most: the game's window textures are 3840x2160
// whatever the class. A factor that is not 0.8 is left alone and logged (another game version).
// The cameras keep 16:9 by themselves: sead's PerspectiveProjection (constructor main+3d76360: tan of half the fovy at
// +0xac, aspect at +0xb0) holds 16/9, and its matrix (main+31f1940, a vtable entry that six functions also call
// directly) would stretch the picture. raiders_wide_projection runs at that function's entry for every caller (cpu.h
// FN_ENTER, with the projection in x0) and replaces an aspect of 16:9 by the output's before the matrix is built;
// other aspects (the 4:3 and 1:1 projections of shadows and probes) stay. The field keeps the wide value, so the
// projection's own screen-to-camera conversions agree with the matrix.
// Narrow projections stay 16:9 too: the menus' character preview (equipment, style) is a 5-degree telephoto camera
// whose picture the menu shows in a 16:9 area, so widening it squeezed the character (issue #15). The game's own
// cameras measured 40 to 90 degrees (fovy at +0xa0, radians); RAIDERS_NARROW_FOVY is 10 degrees.
// The cost: FN_ENTER calls the host at every guest function entry while the hook is on.
// The HUD's scissor panes (scr1 in 23 layouts: the coin counters' digits, lists that scroll) are cut in the framebuffer,
// not by the projection. main+36a9ddc and the restore at main+36a9eac scale the pane from the layout's 1920 units to the
// framebuffer's whole width, where the HUD's own projection keeps 16:9 in the middle: the rectangle landed beside the
// digits and none were seen. raiders_wide_scissor moves it onto them.
#define RAIDERS_RES_TABLE 0x7004162c24ull   // {w, h} uint32 pairs, class 1 at index 5
#define RAIDERS_PROJ_MATRIX 0x70031f1940ull
#define RAIDERS_NARROW_FOVY 0.1745f         // 10 degrees in radians
#define RAIDERS_RES_UPDATE 0x70034eb2c0ull   // the resolution update; x0 the resolution object
#define RAIDERS_SCISSOR_PANE 0x70036a9ddcull   // SetScissor returns here; x19 the sead::FrameBuffer drawn into
#define RAIDERS_SCISSOR_BACK 0x70036a9eacull   // the pane is done, back to the scissor before it; x20 the FrameBuffer
#define RAIDERS_CLASS_W 3072u               // widest output class 1 asks for at its own factor (0.8 * 3840)

static struct { unsigned w, h; float aspect; int on; } RW;

int raiders_wide_scales(void) { return RW.on && RW.w > RAIDERS_CLASS_W; }

static void raiders_wide_decide(void) {
    static int done;
    if (done) return;
    done = 1;
    if (strcmp(rt_game_target, "raiders")) return;
    const char *v = cfg_value("TOTK_RAIDERS_WIDE");
    if (!strcmp(v, "21:9")) RW.w = 2560, RW.h = 1080;
    else if (!strcmp(v, "32:9")) RW.w = 3072, RW.h = 864;
    else if (!strcmp(v, "3440x1440")) RW.w = 3440, RW.h = 1440;
    else if (!strcmp(v, "3840x1600")) RW.w = 3840, RW.h = 1600;
    else if (!strcmp(v, "3840x1620")) RW.w = 3840, RW.h = 1620;
    else if (!strcmp(v, "3840x1080")) RW.w = 3840, RW.h = 1080;
    else return;
    // Handheld, the update caps by the 1920x1080 entry whatever the class: the output would stay 16:9 under widened
    // cameras.
    if (!strcmp(cfg_value("TOTK_OPERATION_MODE"), "handheld")) {
        rt_log("raiders wide: off in handheld mode (TOTK_OPERATION_MODE=handheld)");
        return;
    }
    RW.aspect = (float)RW.w / (float)RW.h;
    RW.on = 1;
}

int raiders_wide_class(void) {
    raiders_wide_decide();
    return RW.on ? 1 : -1;
}

void raiders_wide_init(void) {
    raiders_wide_decide();
    if (!RW.on) return;
    uint32_t *e = (uint32_t *)(uintptr_t)RAIDERS_RES_TABLE;
    if (e[10] != 2560 || e[11] != 1440 || e[12] != 3840 || e[13] != 2160) {
        rt_log("raiders wide: the resolution table at main+%#llx is not the one of update 65536 (%ux%u, %ux%u); "
               "ultrawide stays off", (unsigned long long)(RAIDERS_RES_TABLE - 0x7000000000ull), e[10], e[11], e[12],
               e[13]);
        RW.on = 0;
        return;
    }
    uint64_t page = RAIDERS_RES_TABLE & ~0xfffull;
    if (!plat_mem_protect(page, 0x2000, PLAT_PROT_RW)) rt_fatal("raiders wide: cannot unseal the resolution table");
    e[10] = RW.w, e[11] = RW.h;
    if (!plat_mem_protect(page, 0x2000, PLAT_PROT_READ)) rt_fatal("raiders wide: cannot seal the resolution table");
    g_fnprof = 1;
    rt_log("raiders wide: output %ux%u (class 1), camera aspect %.4f for projections at 16:9", RW.w, RW.h, RW.aspect);
}

// ---- Splatoon Raiders docked below 1080p (TOTK_RAIDERS_RES=900p or 720p), for weak GPUs
// ov_system.c ov_graphics_scale reports class 2 for them, as for 1080p, and class 2's docked entry of the table at
// main+4162c24 (index 4, 1920x1080) gets the smaller size, one the game's own table has too. The whole picture shrinks,
// HUD included; raiders_3d.c shrinks the 3D alone. Ultrawide uses class 1 and replaces this setting. Handheld at class 2
// has its own entry (1280x720).
void raiders_low_res_init(void) {
    if (strcmp(rt_game_target, "raiders") || raiders_wide_class() >= 0) return;
    const char *v = cfg_value("TOTK_RAIDERS_RES");
    unsigned w, h;
    if (!strcmp(v, "900p")) w = 1600, h = 900;
    else if (!strcmp(v, "720p")) w = 1280, h = 720;
    else return;
    if (!strcmp(cfg_value("TOTK_OPERATION_MODE"), "handheld")) return;
    uint32_t *e = (uint32_t *)(uintptr_t)RAIDERS_RES_TABLE;
    if (e[8] != 1920 || e[9] != 1080 || e[10] != 2560 || e[11] != 1440) {
        rt_log("raiders res: the resolution table at main+%#llx is not the one of update 65536 (%ux%u, %ux%u); the output "
               "stays 1920x1080", (unsigned long long)(RAIDERS_RES_TABLE - 0x7000000000ull), e[8], e[9], e[10], e[11]);
        return;
    }
    uint64_t page = RAIDERS_RES_TABLE & ~0xfffull;
    if (!plat_mem_protect(page, 0x2000, PLAT_PROT_RW)) rt_fatal("raiders res: cannot unseal the resolution table");
    e[8] = w, e[9] = h;
    if (!plat_mem_protect(page, 0x2000, PLAT_PROT_READ)) rt_fatal("raiders res: cannot seal the resolution table");
    rt_log("raiders res: docked output %ux%u (class 2)", w, h);
}

void raiders_wide_scale(uint64_t obj) {
    static int done;
    if (done) return;
    done = 1;
    const uint32_t one = 0x3f800000u, f08 = 0x3f4ccccdu;   // 1.0f, 0.8f
    for (int mode = 0; mode < 2; mode++) {
        uint64_t at = obj + 0x208ull * mode + 0xf0 + 1 * 8 + 0x1e4;
        uint32_t x = LD32(at), y = LD32(at + 4);
        if (x == f08 && y == f08) {
            ST32(at, one);
            ST32(at + 4, one);
            rt_log("raiders wide: mode %d class 1 factor 0.8 -> 1.0 (asks for 3840x2160, capped to %ux%u)", mode, RW.w,
                   RW.h);
        } else {
            rt_log("raiders wide: mode %d class 1 factor is %08x %08x, not 0.8; left alone (the output stays at most "
                   "%ux%u)", mode, x, y, RAIDERS_CLASS_W, RW.h);
        }
    }
}

void raiders_wide_scissor(uint64_t lr, uint64_t x19, uint64_t x20, int *x, int *w) {
    if (!RW.on || (lr != RAIDERS_SCISSOR_PANE && lr != RAIDERS_SCISSOR_BACK)) return;
    // sead::FrameBuffer: the virtual size at +8 (w, h), the physical area at +0x10 (left, top, right, bottom)
    float v[6];
    memcpy(v, (const void *)(uintptr_t)((lr == RAIDERS_SCISSOR_PANE ? x19 : x20) + 8), sizeof v);
    float pw = v[4] - v[2], ph = v[5] - v[3];
    if (!(v[0] > 0 && v[1] > 0 && pw > 0 && ph > 0)) return;
    float k = (v[0] / v[1]) / (pw / ph);   // the HUD's share of the width; 1 for a layout drawn into a 16:9 texture
    if (k > 0.99f) return;
    // The whole width is no pane but the scissor around everything: the HUD's fades and backdrops reach past 16:9.
    if (*x <= (int)v[2] && *x + *w >= (int)v[4]) return;
    float mid = (v[2] + v[4]) / 2, x0 = floorf(mid + ((float)*x - mid) * k), x1 = ceilf(mid + ((float)(*x + *w) - mid) * k);
    *x = (int)x0, *w = (int)(x1 - x0);
}

void raiders_wide_projection(uint64_t proj) {
    uint32_t bits = LD32(proj + 0xb0), fovy_bits = LD32(proj + 0xa0);
    float a, fovy;
    memcpy(&a, &bits, 4);
    memcpy(&fovy, &fovy_bits, 4);
    if (fovy < RAIDERS_NARROW_FOVY) return;   // a menu preview camera
    if (a > 1.7689f && a < 1.7867f) {   // 16:9 within half a percent
        memcpy(&bits, &RW.aspect, 4);
        ST32(proj + 0xb0, bits);
    }
}
