// Player ink color override cheat for Splatoon Raiders (update 65536).
//
// Overrides Team 0 (Alpha, the player team) inside TeamColorMgr::sInstance (main+0x4d6be78) by calling the game's
// own TeamColorEntry::set (main+0x132af40) on the Day (+0x6d0) and Night (+0xb80) Alpha entries, broadcasting
// TeamColorChangeEvent (main+0x131fd20 -> GPU uniform updater 0x133a520 / 0x1336b70), and pulsing PageMgr::calc's
// team-color refresh flag (main+0x3116f78) so active HUD layouts update live.
//
// Enemy ink (Team 1 / Bravo), Charlie (Team 2), and Neutral (Team 3) are never modified, and the save is never
// touched. When TOTK_INK_OVERRIDE is 0 (the default), the raidersink patch set stays switched off for zero cost.
#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "cheat_ink.h"
#include "dispatch.h"
#include "host.h"
#include "layout.h"
#include "platform/platform.h"

// Update-65536 offsets in main (verified by recomp/raiders_ink.py normalized SHA-256 fingerprints).
#define OFF_TEAM_COLOR_MGR_PTR   0x4d6be78ull   // TeamColorMgr::sInstance pointer
#define OFF_GSYS_SYS_PTR         0x4e25f10ull   // gsys::System::sInstance pointer (+0x50 count, +0x58 array of 0x60-byte
                                                // entries, each starting with a ModelScene*)
#define OFF_TEAM_COLOR_SET_VTBL  0x4a38d88ull   // vtable stored at TeamColorMgr+0x6c8
#define OFF_EVENT_CHANGE_VTBL    0x4a38da8ull   // TeamColorChangeEvent vtable
#define OFF_CB_TEAM_COLOR_VTBL   0x4a327a0ull   // ApplyTeamColorToMaterial callback vtable
#define OFF_CB_ALPHA_BRAVO_VTBL  0x4a329d0ull   // ApplyAlphaBravoToMaterial callback vtable
#define OFF_FN_PROC_PRE_CALC     0x31bf800ull   // original callee at procFrame+0x15c
#define OFF_FN_ENTRY_SET         0x132af40ull   // TeamColorEntry::set(dst, srgb4f, hueParams)
#define OFF_FN_APPLY_ENV         0x132d310ull   // TeamColorSet::applyEnvCorrection(set, params)
#define OFF_FN_EVENT_BROADCAST   0x131fd20ull   // EventMgr::broadcast(event)
#define OFF_FN_CB_TEAM_COLOR     0x12ab4a0ull   // ApplyTeamColorToMaterial(cb, unit, mat, matIdx)
#define OFF_FN_CB_ALPHA_BRAVO    0x12ac580ull   // ApplyAlphaBravoToMaterial(cb, unit, mat, matIdx)
#define OFF_FN_APPLY_MAT_PARAMS  0x12a9d20ull   // applyTeamColorMaterialParams(unit, matIdx, entry, getter)

#define MGR_SET_OFF      0x6c8ull   // TeamColorSet inside TeamColorMgr
#define MGR_SET_SIZE     0x978ull   // TeamColorSet byte size (+0x000..+0x974)
#define SET_DAY_ALPHA    0x008ull   // Day TeamColorEntry[0] inside TeamColorSet (mgr+0x6d0)
#define SET_NIGHT_ALPHA  0x4b8ull   // Night TeamColorEntry[0] inside TeamColorSet (mgr+0xb80)
#define SET_IS_NIGHT     0x968ull   // uint8_t isNightColorSet inside TeamColorSet (mgr+0x1030)
#define ENTRY_SIZE       0x12cull   // size of one TeamColorEntry
#define ENTRY_BRIGHT_OFF 0x020ull   // float[4] linear Bright color inside TeamColorEntry (index 2)
#define ENTRY_MODEL_OFF  0x080ull   // float[4] linear Model color inside TeamColorEntry (index 8)
#define ENTRY_INK_OFF    0x090ull   // float[4] linear Ink color (index 9), the ink on the ground
#define ENTRY_INKB_OFF   0x0a0ull   // float[4] linear InkBright color (index 10)
#define ENTRY_MINI_OFF   0x0e0ull   // float[4] linear MiniMapInk color (index 14)
#define ENTRY_SRGB_OFF   0x110ull   // float[4] raw sRGB color inside TeamColorEntry
#define ENTRY_RIM_OFF    0x120ull   // float InkRimIntensity inside TeamColorEntry
#define ENTRY_B_OFF      0x124ull   // float MapInkBrightnessOffset inside TeamColorEntry
#define ENTRY_GRAD_OFF   0x128ull   // float MapInkGradationRate inside TeamColorEntry

#define SLOT_BASE        0x3a0ull   // patch page slots +0x3a0..+0x3ef (recomp/raiders_ink.py)

static int g_set = -1;                      // rt_patch_set("raidersink"), -1 if unavailable
static PlatMutex g_lock = PLAT_MUTEX_INIT;

static int g_have_orig;                     // 1 once original Day/Night Alpha entries have been snapshotted
static uint8_t g_orig_day[ENTRY_SIZE];
static uint8_t g_orig_night[ENTRY_SIZE];

static int g_applied;                       // 1 while Alpha currently holds our override color
static float g_applied_rgb[3];              // sRGB color currently applied
static unsigned g_poll_ver = ~0u;           // last cfg_version seen by cheat_ink_poll_cfg
static int g_pending;                       // game thread should sync override state on next procFrame
static int g_disable_countdown;             // frames to keep hooks on after restore so UI refreshes

static uint32_t g_ui_gen;                   // bumped after each live apply/restore so PageMgr refreshes HUD

// Per-PageMgr refresh tracker (accessed on game thread inside on_page_calc).
#define MAX_PAGE_MGRS 32
static struct { uint64_t ptr; uint32_t gen; } g_pages[MAX_PAGE_MGRS];
static unsigned g_pages_next;

// Tracked (ModelUnit*, matIdx) membership tables (protected by g_lock).
// Never dereferenced directly — only queried against live ModelUnits walked from gsys::ModelScene.
#define MAT_SET_CAP 2048
typedef struct {
    uint64_t keys[MAT_SET_CAP]; // packed (unit & ~0xffull) | (matIdx & 0xff)
    unsigned count;
} MatSet;
static MatSet g_alpha_mats;
static MatSet g_other_mats;

static uint64_t mat_key(uint64_t unit, int mat_idx) {
    // ModelUnit pointers are 8-byte aligned; fold index into high bits where virtual addresses are 0 (< 2^39).
    return (unit & 0x0000ffffffffffffull) | ((uint64_t)((unsigned)mat_idx & 0xffffu) << 48);
}

static int mat_set_has(const MatSet *s, uint64_t key) {
    for (unsigned i = 0; i < s->count; i++) {
        if (s->keys[i] == key) return 1;
    }
    return 0;
}

static void mat_set_add(MatSet *s, uint64_t key) {
    if (mat_set_has(s, key)) return;
    if (s->count < MAT_SET_CAP) s->keys[s->count++] = key;
}

static void mat_set_remove(MatSet *s, uint64_t key) {
    for (unsigned i = 0; i < s->count; i++) {
        if (s->keys[i] == key) {
            s->keys[i] = s->keys[--s->count];
            return;
        }
    }
}

static void mat_sets_clear(void) {
    plat_mutex_lock(&g_lock);
    g_alpha_mats.count = 0;
    g_other_mats.count = 0;
    plat_mutex_unlock(&g_lock);
}

// Pages found readable during the current walk over the scene's models (refresh_scene_models). The walk follows some
// hundred thousand pointers that share few pages. 0 outside a walk: then every check reads.
#define SEEN_PAGES 8192
static _Thread_local uint64_t *t_seen;

// One byte of the page is read with a copy that cannot fault. plat_mem_readable is not used here: on Windows it asks for
// the whole region around the address, and in the game's memory of some GB one such call takes tens of microseconds.
static int page_ok(uint64_t page) {
    uint64_t *slot = t_seen ? &t_seen[page % SEEN_PAGES] : NULL;
    if (slot && *slot == page) return 1;
    uint8_t b;
    if (!plat_mem_read(page << 12, &b, 1)) return 0;
    if (slot) *slot = page;
    return 1;
}

static int ptr_ok(uint64_t addr, size_t size) {
    if (addr < 0x10000ull || addr >= RT_ADDRESS_LIMIT) return 0;
    if (size > RT_ADDRESS_LIMIT - addr) return 0;
    for (uint64_t p = addr >> 12, last = (addr + (size ? size - 1 : 0)) >> 12; p <= last; p++)
        if (!page_ok(p)) return 0;
    return 1;
}

static int ptr_aligned_ok(uint64_t addr, size_t size) {
    return (addr & 7ull) == 0 && ptr_ok(addr, size);
}

// Validate and return TeamColorSet* (mgr + 0x6c8), or 0 if TeamColorMgr is not ready or invalid.
static uint64_t get_color_set_addr(void) {
    uint64_t pp = MOD_MAIN_BASE + OFF_TEAM_COLOR_MGR_PTR;
    if (!ptr_aligned_ok(pp, 8)) return 0;
    uint64_t mgr = *(const volatile uint64_t *)(uintptr_t)pp;
    if (!ptr_aligned_ok(mgr, MGR_SET_OFF + MGR_SET_SIZE)) return 0;
    uint64_t set = mgr + MGR_SET_OFF;
    uint64_t vtbl = *(const volatile uint64_t *)(uintptr_t)set;
    if (vtbl != MOD_MAIN_BASE + OFF_TEAM_COLOR_SET_VTBL) return 0;
    return set;
}

static int valid_set_ptr(uint64_t set) {
    if (!ptr_aligned_ok(set, MGR_SET_SIZE)) return 0;
    return *(const volatile uint64_t *)(uintptr_t)set == MOD_MAIN_BASE + OFF_TEAM_COLOR_SET_VTBL;
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int cheat_ink_parse_hex(const char *s, float rgb[3]) {
    if (!s || !rgb) return 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '#') s++;
    int d[6];
    for (int i = 0; i < 6; i++) {
        d[i] = hex_nibble(s[i]);
        if (d[i] < 0) return 0;
    }
    const char *tail = s + 6;
    while (*tail == ' ' || *tail == '\t') tail++;
    if (*tail != '\0') return 0;
    rgb[0] = (float)((d[0] << 4) | d[1]) / 255.0f;
    rgb[1] = (float)((d[2] << 4) | d[3]) / 255.0f;
    rgb[2] = (float)((d[4] << 4) | d[5]) / 255.0f;
    return 1;
}

void cheat_ink_format_hex(const float rgb[3], char out[7]) {
    unsigned c[3];
    for (int i = 0; i < 3; i++) {
        float v = rgb[i];
        if (!(v >= 0.0f)) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        c[i] = (unsigned)lroundf(v * 255.0f);
        if (c[i] > 255u) c[i] = 255u;
    }
    snprintf(out, 7, "%02X%02X%02X", c[0], c[1], c[2]);
}

static void read_target_rgb(float rgb[3]) {
    if (!cheat_ink_parse_hex(cfg_value("TOTK_INK_COLOR"), rgb)) {
        // Fall back to default pink if the ini holds malformed text.
        rgb[0] = 0.902f;
        rgb[1] = 0.180f;
        rgb[2] = 0.541f;
    }
}

static float clamp01(float v) { return !(v >= 0.0f) ? 0.0f : v > 1.0f ? 1.0f : v; }

// Save original Day and Night Alpha entries from a live TeamColorSet.
static void snapshot_original(uint64_t set) {
    uint8_t day[ENTRY_SIZE], night[ENTRY_SIZE];
    memcpy(day, (const void *)(uintptr_t)(set + SET_DAY_ALPHA), ENTRY_SIZE);
    memcpy(night, (const void *)(uintptr_t)(set + SET_NIGHT_ALPHA), ENTRY_SIZE);
    plat_mutex_lock(&g_lock);
    memcpy(g_orig_day, day, ENTRY_SIZE);
    memcpy(g_orig_night, night, ENTRY_SIZE);
    g_have_orig = 1;
    plat_mutex_unlock(&g_lock);
}

// Recompute one 0x12c-byte TeamColorEntry via the game's own TeamColorEntry::set (main+0x132af40),
// allocating temporary parameter structs on the current thread's guest stack (below 2^39).
static int call_entry_set(Cpu *c, uint64_t entry_addr, const float rgb[3],
                          float rim_intensity, float map_bright_off, float map_grad_rate) {
    if (!c || !ptr_ok(entry_addr, ENTRY_SIZE)) return 0;
    uint64_t old_sp = c->sp;
    if (old_sp < 0x20000ull || old_sp >= RT_ADDRESS_LIMIT || (old_sp & 0xfull) != 0) return 0;
    uint64_t frame = (old_sp - 0x40ull) & ~0xfull;
    if (!ptr_ok(frame, 0x40)) return 0;

    // Guest stack layout:
    //   frame + 0x00: float srgb[4]
    //   frame + 0x10: HueOffsetParams (0x20 bytes: detail_enable, hue offsets=0, rim_intensity, lightprobe=0)
    // The game turns the hue of its HueBright and HueDark shades (glows, the bow's dots over an enemy) by a tenth of
    // the circle either way: its blue ink has purple dots, a red one gets purple and yellow. detail_enable takes the
    // entry's own turns instead: none, so these accents have the chosen hue. The player's choice, off by default.
    float srgb[4] = {clamp01(rgb[0]), clamp01(rgb[1]), clamp01(rgb[2]), 1.0f};
    uint8_t hue[0x20];
    memset(hue, 0, sizeof hue);
    hue[0] = cfg_bool("TOTK_INK_ACCENTS_MATCH") ? 1 : 0;
    if (!(rim_intensity > 0.0f && rim_intensity <= 4.0f)) rim_intensity = 1.0f;
    memcpy(hue + 0x10, &rim_intensity, sizeof rim_intensity);

    memcpy((void *)(uintptr_t)(frame + 0x00), srgb, sizeof srgb);
    memcpy((void *)(uintptr_t)(frame + 0x10), hue, sizeof hue);

    c->sp = frame;
    rt_call(c, MOD_MAIN_BASE + OFF_FN_ENTRY_SET, 3, entry_addr, frame + 0x00, frame + 0x10);
    c->sp = old_sp;

    // Preserve the stage's map brightness offset and gradation rate fields (+0x124, +0x128).
    memcpy((void *)(uintptr_t)(entry_addr + ENTRY_B_OFF), &map_bright_off, sizeof map_bright_off);
    memcpy((void *)(uintptr_t)(entry_addr + ENTRY_GRAD_OFF), &map_grad_rate, sizeof map_grad_rate);
    return 1;
}

// Broadcast TeamColorChangeEvent through EventMgr::broadcast (main+0x131fd20) so GPU shader UBOs update immediately.
static void call_broadcast(Cpu *c, uint64_t set_addr) {
    if (!c || !valid_set_ptr(set_addr)) return;
    uint64_t old_sp = c->sp;
    if (old_sp < 0x20000ull || old_sp >= RT_ADDRESS_LIMIT || (old_sp & 0xfull) != 0) return;
    uint64_t frame = (old_sp - 0x30ull) & ~0xfull;
    if (!ptr_ok(frame, 0x30)) return;

    // Event struct (matches 0x132fd34 / 0x132fa10):
    //   +0x00: vtable = MOD_MAIN_BASE + 0x4a38da8
    //   +0x08: TeamColorSet *set_addr
    //   +0x10: uint8_t flag = 0
    uint64_t ev[3] = {MOD_MAIN_BASE + OFF_EVENT_CHANGE_VTBL, set_addr, 0};
    memcpy((void *)(uintptr_t)frame, ev, sizeof ev);

    c->sp = frame;
    rt_call(c, MOD_MAIN_BASE + OFF_FN_EVENT_BROADCAST, 1, frame);
    c->sp = old_sp;
}

// The game takes an amount of lightness off the ground ink that depends on the scene's light, and stops at almost black.
// That fits its own palettes, all at 80 to 100 % brightness. In the camp's sun a color below 80 % falls away from the
// chosen one on the ground and is black at about 66 %, and a brighter one glares. So take the game's own result for this
// hue at 80 % in this scene and scale it as the color itself scales. The player's choice, off by default.
static void match_floor_ink(Cpu *c, uint64_t entry_addr, const float rgb[3], float rim) {
    const float ref_v = 0.8f;
    float v = fmaxf(rgb[0], fmaxf(rgb[1], rgb[2]));
    if (!(v > 0.0f)) return;
    float ref[3] = {rgb[0] * ref_v / v, rgb[1] * ref_v / v, rgb[2] * ref_v / v};

    uint64_t old_sp = c->sp;
    uint64_t scratch = (old_sp - ENTRY_SIZE - 0x10ull) & ~0xfull;   // a throwaway entry on the guest stack
    if (old_sp < 0x20000ull || !ptr_ok(scratch, ENTRY_SIZE)) return;
    c->sp = scratch;
    int ok = call_entry_set(c, scratch, ref, rim, 0.0f, 1.0f);
    c->sp = old_sp;
    if (!ok) return;

    static const uint64_t kShades[] = {ENTRY_INK_OFF, ENTRY_INKB_OFF, ENTRY_MINI_OFF};
    float k = powf(v / ref_v, 2.2f);
    for (unsigned i = 0; i < sizeof kShades / sizeof kShades[0]; i++) {
        float f[3];
        memcpy(f, (const void *)(uintptr_t)(scratch + kShades[i]), sizeof f);
        for (int j = 0; j < 3; j++) f[j] *= k;
        memcpy((void *)(uintptr_t)(entry_addr + kShades[i]), f, sizeof f);
    }
}

static void apply_override_to_set(Cpu *c, uint64_t set, const float rgb[3]) {
    float day_rim = 1.0f, day_boff = 0.0f, day_grad = 1.0f;
    float night_rim = 1.0f, night_boff = 0.0f, night_grad = 1.0f;
    plat_mutex_lock(&g_lock);
    if (g_have_orig) {
        memcpy(&day_rim, g_orig_day + ENTRY_RIM_OFF, 4);
        memcpy(&day_boff, g_orig_day + ENTRY_B_OFF, 4);
        memcpy(&day_grad, g_orig_day + ENTRY_GRAD_OFF, 4);
        memcpy(&night_rim, g_orig_night + ENTRY_RIM_OFF, 4);
        memcpy(&night_boff, g_orig_night + ENTRY_B_OFF, 4);
        memcpy(&night_grad, g_orig_night + ENTRY_GRAD_OFF, 4);
    }
    plat_mutex_unlock(&g_lock);

    int ok_day = call_entry_set(c, set + SET_DAY_ALPHA, rgb, day_rim, day_boff, day_grad);
    int ok_night = call_entry_set(c, set + SET_NIGHT_ALPHA, rgb, night_rim, night_boff, night_grad);
    if (cfg_bool("TOTK_INK_FLOOR_MATCH")) {
        if (ok_day) match_floor_ink(c, set + SET_DAY_ALPHA, rgb, day_rim);
        if (ok_night) match_floor_ink(c, set + SET_NIGHT_ALPHA, rgb, night_rim);
    }
    if (ok_day && ok_night) {
        plat_mutex_lock(&g_lock);
        g_applied = 1;
        memcpy(g_applied_rgb, rgb, sizeof g_applied_rgb);
        plat_mutex_unlock(&g_lock);
    }
}

static void restore_original_to_set(uint64_t set) {
    uint8_t day[ENTRY_SIZE], night[ENTRY_SIZE];
    int have = 0;
    plat_mutex_lock(&g_lock);
    have = g_have_orig;
    if (have) {
        memcpy(day, g_orig_day, ENTRY_SIZE);
        memcpy(night, g_orig_night, ENTRY_SIZE);
    }
    g_applied = 0;
    plat_mutex_unlock(&g_lock);
    if (!have) return;
    if (ptr_ok(set + SET_DAY_ALPHA, ENTRY_SIZE))
        memcpy((void *)(uintptr_t)(set + SET_DAY_ALPHA), day, ENTRY_SIZE);
    if (ptr_ok(set + SET_NIGHT_ALPHA, ENTRY_SIZE))
        memcpy((void *)(uintptr_t)(set + SET_NIGHT_ALPHA), night, ENTRY_SIZE);
}

// Look up a shader parameter index in an nn::util::ResDic Patricia trie (matches main+0x108f690).
static int res_dic_find(uint64_t dic, const char *key, size_t len) {
    if (!ptr_aligned_ok(dic, 0x18)) return -1;
    uint64_t nodes = dic + 8;
    int32_t prev_ref = *(const int32_t *)(uintptr_t)nodes;
    uint16_t idx = *(const uint16_t *)(uintptr_t)(nodes + 4);
    for (int step = 0; step < 256; step++) {
        uint64_t node = nodes + (uint64_t)idx * 16;
        if (!ptr_aligned_ok(node, 16)) return -1;
        int32_t ref = *(const int32_t *)(uintptr_t)node;
        if (prev_ref >= ref) break;
        prev_ref = ref;
        int64_t byte_off = (int64_t)(ref >> 3);
        unsigned bit = 0;
        if (byte_off >= 0 && (size_t)byte_off < len) {
            uint8_t ch = (uint8_t)key[len - 1 - (size_t)byte_off];
            bit = (ch >> (ref & 7)) & 1u;
        }
        idx = *(const uint16_t *)(uintptr_t)(node + 4 + (uint64_t)bit * 2);
    }
    if (idx == 0) return -1;
    uint64_t node = nodes + (uint64_t)idx * 16;
    if (!ptr_aligned_ok(node, 16)) return -1;
    uint64_t name_ptr = *(const uint64_t *)(uintptr_t)(node + 8);
    if (!ptr_ok(name_ptr, 2 + len)) return -1;
    uint16_t nlen = *(const uint16_t *)(uintptr_t)name_ptr;
    if (nlen != len) return -1;
    if (memcmp((const void *)(uintptr_t)(name_ptr + 2), key, len) != 0) return -1;
    return (int)idx - 1;
}

static int rgb_close(const float a[3], const float b[3], float eps) {
    return fabsf(a[0] - b[0]) <= eps && fabsf(a[1] - b[1]) <= eps && fabsf(a[2] - b[2]) <= eps;
}

static int read_mat_param_rgb(uint64_t param_tbl, uint64_t mat, int pidx, float out[3]) {
    if (pidx < 0 || pidx > 4096) return 0;
    if (!ptr_aligned_ok(param_tbl + 0x28, 8)) return 0;
    uint64_t params = *(const uint64_t *)(uintptr_t)(param_tbl + 0x20);
    uint64_t desc = params + (uint64_t)pidx * 0x18ull;
    if (!ptr_aligned_ok(desc, 0x18)) return 0;
    uint16_t ubo_off = *(const uint16_t *)(uintptr_t)(desc + 0x10);
    uint64_t cpu_buf = *(const uint64_t *)(uintptr_t)(mat + 0x48);
    if (!ptr_ok(cpu_buf + ubo_off, 16)) return 0;
    memcpy(out, (const void *)(uintptr_t)(cpu_buf + ubo_off), 12);
    return 1;
}

static void call_cb_team_color(Cpu *c, uint64_t unit, uint64_t mat, int mat_idx, int team) {
    uint64_t old_sp = c->sp;
    if (old_sp < 0x20000ull || old_sp >= RT_ADDRESS_LIMIT || (old_sp & 0xfull) != 0) return;
    uint64_t frame = (old_sp - 0x30ull) & ~0xfull;
    if (!ptr_ok(frame, 0x30)) return;
    int32_t t = team;
    uint64_t cb[2] = {MOD_MAIN_BASE + OFF_CB_TEAM_COLOR_VTBL, frame + 0x10};
    memcpy((void *)(uintptr_t)(frame + 0x00), cb, sizeof cb);
    memcpy((void *)(uintptr_t)(frame + 0x10), &t, sizeof t);
    c->sp = frame;
    rt_call(c, MOD_MAIN_BASE + OFF_FN_CB_TEAM_COLOR, 4, frame, unit, mat, (uint64_t)(uint32_t)mat_idx);
    c->sp = old_sp;
}

static void call_cb_alpha_bravo(Cpu *c, uint64_t set_addr, uint64_t unit, uint64_t mat, int mat_idx) {
    uint64_t old_sp = c->sp;
    if (old_sp < 0x20000ull || old_sp >= RT_ADDRESS_LIMIT || (old_sp & 0xfull) != 0) return;
    uint64_t frame = (old_sp - 0x20ull) & ~0xfull;
    if (!ptr_ok(frame, 0x20)) return;
    uint64_t cb[2] = {MOD_MAIN_BASE + OFF_CB_ALPHA_BRAVO_VTBL, set_addr};
    memcpy((void *)(uintptr_t)frame, cb, sizeof cb);
    c->sp = frame;
    rt_call(c, MOD_MAIN_BASE + OFF_FN_CB_ALPHA_BRAVO, 4, frame, unit, mat, (uint64_t)(uint32_t)mat_idx);
    c->sp = old_sp;
}

// Re-apply Team 0 (Alpha) material shader parameters (hair, tentacles, ink tank, weapon, etc.)
// across every live gsys::Model in one gsys::ModelScene so color changes apply live without respawn.
static void walk_scene_models(Cpu *c, uint64_t scene, uint64_t set_addr, const float prev_model_rgb[3],
                              const float prev_bright_rgb[3], int was_applied) {
    if (!ptr_aligned_ok(scene, 0x3000)) return;

    uint32_t mcnt = *(const volatile uint32_t *)(uintptr_t)(scene + 0x2ff0);
    uint64_t marr = *(const volatile uint64_t *)(uintptr_t)(scene + 0x2ff8);
    if (!mcnt || mcnt > 8192 || !ptr_aligned_ok(marr, (size_t)mcnt * 8)) return;

    // Read Bravo/Charlie/Neutral Model & Bright colors so fallback color matching never touches enemy/neutral models.
    float other_model[3][3], other_bright[3][3];
    for (int t = 1; t <= 3; t++) {
        uint64_t e = set_addr + SET_DAY_ALPHA + (uint64_t)t * ENTRY_SIZE;
        memcpy(other_model[t - 1], (const void *)(uintptr_t)(e + ENTRY_MODEL_OFF), 12);
        memcpy(other_bright[t - 1], (const void *)(uintptr_t)(e + ENTRY_BRIGHT_OFF), 12);
    }

    for (uint32_t i = 0; i < mcnt; i++) {
        uint64_t model = *(const uint64_t *)(uintptr_t)(marr + (uint64_t)i * 8);
        if (!ptr_aligned_ok(model, 0x288)) continue;
        if (*(const uint64_t *)(uintptr_t)(model + 0x78) != scene) continue;

        uint32_t c1 = *(const uint32_t *)(uintptr_t)(model + 0x28);
        uint16_t c2 = *(const uint16_t *)(uintptr_t)(model + 0x280);
        uint32_t ucnt = c1 < c2 ? c1 : c2;
        if (!ucnt || ucnt > 256) continue;
        uint64_t uarr = *(const uint64_t *)(uintptr_t)(model + 0x30);
        if (!ptr_aligned_ok(uarr, (size_t)ucnt * 0x38)) continue;

        for (uint32_t u = 0; u < ucnt; u++) {
            uint64_t unit = *(const uint64_t *)(uintptr_t)(uarr + (uint64_t)u * 0x38);
            if (!ptr_aligned_ok(unit, 0x120)) continue;
            uint64_t uvtbl = *(const uint64_t *)(uintptr_t)unit;
            if (!ptr_aligned_ok(uvtbl + 0xc8, 8)) continue;
            uint64_t fn_mat_cnt = *(const uint64_t *)(uintptr_t)(uvtbl + 0xc8);
            if (fn_mat_cnt < MOD_MAIN_BASE || fn_mat_cnt >= MOD_MAIN_BASE + 0x4a00000ull) continue;

            int mat_cnt = (int)(int32_t)rt_call(c, fn_mat_cnt, 1, unit);
            if (mat_cnt <= 0 || mat_cnt > 256) continue;

            uint64_t p110 = *(const uint64_t *)(uintptr_t)(unit + 0x110);
            uint64_t p108 = *(const uint64_t *)(uintptr_t)(unit + 0x108);

            for (int m = 0; m < mat_cnt; m++) {
                uint64_t mat = 0;
                if (p110) {
                    if (!ptr_aligned_ok(p110 + (uint64_t)m * 8, 8)) continue;
                    mat = *(const uint64_t *)(uintptr_t)(p110 + (uint64_t)m * 8);
                } else if (p108) {
                    mat = p108 + (uint64_t)m * 0x80ull;
                }
                if (!ptr_aligned_ok(mat, 0x50)) continue;

                uint64_t mat_res = *(const uint64_t *)(uintptr_t)mat;
                if (!ptr_aligned_ok(mat_res + 0x18, 8)) continue;
                uint64_t sh_assign = *(const uint64_t *)(uintptr_t)(mat_res + 0x10);
                if (!ptr_aligned_ok(sh_assign, 8)) continue;
                uint64_t param_tbl = *(const uint64_t *)(uintptr_t)sh_assign;
                if (!ptr_aligned_ok(param_tbl + 0x30, 8)) continue;
                uint64_t dic = *(const uint64_t *)(uintptr_t)(param_tbl + 0x28);
                if (!ptr_aligned_ok(dic, 0x18)) continue;

                // Update any material referencing explicit Alpha/Bravo team color parameters.
                if (res_dic_find(dic, "my_alpha_team_color", 19) >= 0 ||
                    res_dic_find(dic, "my_alpha_team_color_bright", 26) >= 0) {
                    call_cb_alpha_bravo(c, set_addr, unit, mat, m);
                }

                // Check per-team material parameters (`my_team_color` / `my_team_color_bright`).
                int pidx = res_dic_find(dic, "my_team_color", 13);
                int use_bright = 0;
                if (pidx < 0) {
                    pidx = res_dic_find(dic, "my_team_color_bright", 20);
                    use_bright = 1;
                }
                if (pidx < 0) continue;

                uint64_t key = mat_key(unit, m);
                plat_mutex_lock(&g_lock);
                int is_alpha = mat_set_has(&g_alpha_mats, key);
                int is_other = mat_set_has(&g_other_mats, key);
                plat_mutex_unlock(&g_lock);

                if (!is_alpha && !is_other) {
                    float cur[3];
                    if (read_mat_param_rgb(param_tbl, mat, pidx, cur)) {
                        const float *prev = use_bright ? prev_bright_rgb : prev_model_rgb;
                        if (rgb_close(cur, prev, 2e-3f)) {
                            int collides = 0;
                            if (was_applied) {
                                for (int t = 0; t < 3; t++) {
                                    const float *ot = use_bright ? other_bright[t] : other_model[t];
                                    if (rgb_close(cur, ot, 2e-3f)) {
                                        collides = 1;
                                        break;
                                    }
                                }
                            }
                            if (!collides) {
                                is_alpha = 1;
                                plat_mutex_lock(&g_lock);
                                mat_set_add(&g_alpha_mats, key);
                                plat_mutex_unlock(&g_lock);
                            }
                        }
                    }
                }

                if (is_alpha) call_cb_team_color(c, unit, mat, m, 0);
            }
        }
    }
}

// All scenes of gsys::System: the world is the first, menus that show models (the gear screen) have their own.
static void refresh_scene_models(Cpu *c, uint64_t set_addr, const float prev_model_rgb[3],
                                 const float prev_bright_rgb[3], int was_applied) {
    static uint64_t seen[SEEN_PAGES];   // only procFrame's hook gets here, on the game thread
    if (!c || !valid_set_ptr(set_addr)) return;
    uint64_t pp = MOD_MAIN_BASE + OFF_GSYS_SYS_PTR;
    if (!ptr_aligned_ok(pp, 8)) return;
    uint64_t sys = *(const volatile uint64_t *)(uintptr_t)pp;
    if (!ptr_aligned_ok(sys + 0x50, 16)) return;
    uint32_t n = *(const volatile uint32_t *)(uintptr_t)(sys + 0x50);
    uint64_t scenes = *(const volatile uint64_t *)(uintptr_t)(sys + 0x58);
    if (!n || n > 64 || !ptr_aligned_ok(scenes, (size_t)n * 0x60)) return;
    memset(seen, 0, sizeof seen);
    t_seen = seen;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t scene = *(const volatile uint64_t *)(uintptr_t)(scenes + (uint64_t)i * 0x60);
        if (scene) walk_scene_models(c, scene, set_addr, prev_model_rgb, prev_bright_rgb, was_applied);
    }
    t_seen = NULL;
}

// ---- patch hooks (update 65536)

// Hook 0: procFrame+0x15c (0x31b8dbc), replacing `bl 0x31bf800`.
// Runs once per frame on the game thread before calc, ONLY while the raidersink patch set is active.
static void on_proc_frame(Cpu *c) {
    rt_call(c, MOD_MAIN_BASE + OFF_FN_PROC_PRE_CALC, 1, c->x[0]);

    int want = cfg_bool("TOTK_INK_OVERRIDE");
    float rgb[3];
    read_target_rgb(rgb);

    int need_work = __atomic_load_n(&g_pending, __ATOMIC_ACQUIRE);
    plat_mutex_lock(&g_lock);
    int applied = g_applied;
    int same_rgb = applied && g_applied_rgb[0] == rgb[0] && g_applied_rgb[1] == rgb[1] && g_applied_rgb[2] == rgb[2];
    plat_mutex_unlock(&g_lock);

    if (want && (!applied || !same_rgb || need_work)) {
        uint64_t set = get_color_set_addr();
        if (set) {
            float prev_model[3], prev_bright[3];
            memcpy(prev_model, (const void *)(uintptr_t)(set + SET_DAY_ALPHA + ENTRY_MODEL_OFF), 12);
            memcpy(prev_bright, (const void *)(uintptr_t)(set + SET_DAY_ALPHA + ENTRY_BRIGHT_OFF), 12);
            if (!applied) snapshot_original(set);
            apply_override_to_set(c, set, rgb);
            call_broadcast(c, set);
            refresh_scene_models(c, set, prev_model, prev_bright, applied);
            __atomic_add_fetch(&g_ui_gen, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&g_pending, 0, __ATOMIC_RELEASE);
            g_disable_countdown = 0;
        }
    } else if (!want) {
        if (applied) {
            uint64_t set = get_color_set_addr();
            if (set) {
                float prev_model[3], prev_bright[3];
                memcpy(prev_model, (const void *)(uintptr_t)(set + SET_DAY_ALPHA + ENTRY_MODEL_OFF), 12);
                memcpy(prev_bright, (const void *)(uintptr_t)(set + SET_DAY_ALPHA + ENTRY_BRIGHT_OFF), 12);
                restore_original_to_set(set);
                call_broadcast(c, set);
                refresh_scene_models(c, set, prev_model, prev_bright, 1);
                __atomic_add_fetch(&g_ui_gen, 1, __ATOMIC_RELEASE);
            } else {
                plat_mutex_lock(&g_lock);
                g_applied = 0;
                plat_mutex_unlock(&g_lock);
            }
            mat_sets_clear();
            g_disable_countdown = 4;
        }
        __atomic_store_n(&g_pending, 0, __ATOMIC_RELEASE);
        if (g_disable_countdown > 0) {
            if (--g_disable_countdown == 0 && g_set >= 0) rt_patch_switch(g_set, 0);
        } else if (g_set >= 0) {
            rt_patch_switch(g_set, 0);
        }
    } else {
        __atomic_store_n(&g_pending, 0, __ATOMIC_RELEASE);
    }
}

// Hook 1: TeamColorMgr::setColorSet+0x194 (0x132ff14), replacing `str w8, [x19, #0x96c]`.
// x19 is TeamColorSet*, and every volatile register is dead before the epilogue immediately following.
static void on_color_set(Cpu *c) {
    uint64_t set = c->x[19];
    if (ptr_ok(set + 0x96c, 4)) *(uint32_t *)(uintptr_t)(set + 0x96c) = (uint32_t)c->x[8];
    if (!valid_set_ptr(set)) return;

    mat_sets_clear();
    snapshot_original(set);
    if (cfg_bool("TOTK_INK_OVERRIDE")) {
        float rgb[3];
        read_target_rgb(rgb);
        apply_override_to_set(c, set, rgb);
        __atomic_add_fetch(&g_ui_gen, 1, __ATOMIC_RELEASE);
    } else {
        plat_mutex_lock(&g_lock);
        g_applied = 0;
        plat_mutex_unlock(&g_lock);
    }
}

// Hook 2: TeamColorMgr::onEnvChange+0x42c (0x132fa0c), replacing `bl 0x132d310`.
// x0 is TeamColorSet*, x1 is envParams*. Runs when the scene applies latitude/environment ink correction.
static void on_env_change(Cpu *c) {
    uint64_t set = c->x[0], params = c->x[1];
    if (!valid_set_ptr(set)) {
        rt_call(c, MOD_MAIN_BASE + OFF_FN_APPLY_ENV, 2, set, params);
        return;
    }

    int want = cfg_bool("TOTK_INK_OVERRIDE");
    plat_mutex_lock(&g_lock);
    int applied = g_applied;
    int have = g_have_orig;
    plat_mutex_unlock(&g_lock);

    if (want && applied && have) {
        // Let the game compute the environment-corrected original Alpha entry so turning the cheat off
        // later restores the exact scene-corrected original, then re-apply our chosen color verbatim.
        restore_original_to_set(set);
        rt_call(c, MOD_MAIN_BASE + OFF_FN_APPLY_ENV, 2, set, params);
        snapshot_original(set);
        float rgb[3];
        read_target_rgb(rgb);
        apply_override_to_set(c, set, rgb);
        __atomic_add_fetch(&g_ui_gen, 1, __ATOMIC_RELEASE);
    } else {
        rt_call(c, MOD_MAIN_BASE + OFF_FN_APPLY_ENV, 2, set, params);
        snapshot_original(set);
        if (want) {
            float rgb[3];
            read_target_rgb(rgb);
            apply_override_to_set(c, set, rgb);
            __atomic_add_fetch(&g_ui_gen, 1, __ATOMIC_RELEASE);
        }
    }
}

// Hook 3: PageMgr::calc+0x18 (0x3116f78), replacing `ldrb w8, [x0, #0x70]`.
// Pulses w8 = 1 once per active PageMgr whenever g_ui_gen advances, causing the game's own layout loop
// (0x3121f00 -> 0x3121520) to recolor all HUD panes live.
static void on_page_calc(Cpu *c) {
    uint64_t page = c->x[0];
    uint8_t flag = *(const uint8_t *)(uintptr_t)(page + 0x70);   // what the replaced instruction reads
    uint32_t gen = __atomic_load_n(&g_ui_gen, __ATOMIC_ACQUIRE);
    if (gen && !flag) {
        int slot = -1;
        for (int i = 0; i < MAX_PAGE_MGRS; i++) {
            if (g_pages[i].ptr == page) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            slot = (int)(g_pages_next++ % MAX_PAGE_MGRS);
            g_pages[slot].ptr = page;
            g_pages[slot].gen = 0;
        }
        if (g_pages[slot].gen != gen) {
            g_pages[slot].gen = gen;
            flag = 1;
        }
    }
    c->x[8] = flag;
}

// Hook 4: ApplyTeamColorToMaterial+0x70 (0x12ab510), replacing `bl 0x12a9d20`.
// Records which (ModelUnit*, matIdx) belong to Team 0 (Alpha) vs other teams so live color changes
// always update newly spawned Alpha models and never touch enemy/neutral models.
static void on_apply_mat_params(Cpu *c) {
    uint64_t unit = c->x[0];
    int mat_idx = (int)(int32_t)c->x[1];
    uint64_t getter = c->x[3];
    if (unit && mat_idx >= 0 && mat_idx < 65536 && ptr_ok(getter + 8, 4)) {
        int team = *(const int32_t *)(uintptr_t)(getter + 8);
        uint64_t key = mat_key(unit, mat_idx);
        plat_mutex_lock(&g_lock);
        if (team == 0) {
            mat_set_remove(&g_other_mats, key);
            mat_set_add(&g_alpha_mats, key);
        } else if (team >= 1 && team <= 3) {
            mat_set_remove(&g_alpha_mats, key);
            mat_set_add(&g_other_mats, key);
        }
        plat_mutex_unlock(&g_lock);
    }
    rt_call(c, MOD_MAIN_BASE + OFF_FN_APPLY_MAT_PARAMS, 4, c->x[0], c->x[1], c->x[2], c->x[3]);
}

// ---- public API

int cheat_ink_available(void) { return g_set >= 0; }

void cheat_ink_poll_cfg(void) {
    if (g_set < 0) return;
    unsigned v = cfg_version();
    if (v == g_poll_ver) return;
    g_poll_ver = v;
    int want = cfg_bool("TOTK_INK_OVERRIDE");
    plat_mutex_lock(&g_lock);
    int applied = g_applied;
    plat_mutex_unlock(&g_lock);
    if (want || applied) {
        __atomic_store_n(&g_pending, 1, __ATOMIC_RELEASE);
        rt_patch_switch(g_set, 1);
    }
}

int cheat_ink_original_rgb(float rgb[3]) {
    if (!rgb || g_set < 0) return 0;
    plat_mutex_lock(&g_lock);
    if (g_have_orig) {
        uint64_t set = get_color_set_addr();
        int night = set ? (*(const volatile uint8_t *)(uintptr_t)(set + SET_IS_NIGHT) != 0) : 0;
        const uint8_t *src = night ? g_orig_night : g_orig_day;
        float c[3];
        memcpy(c, src + ENTRY_SRGB_OFF, sizeof c);
        plat_mutex_unlock(&g_lock);
        rgb[0] = clamp01(c[0]);
        rgb[1] = clamp01(c[1]);
        rgb[2] = clamp01(c[2]);
        return 1;
    }
    plat_mutex_unlock(&g_lock);

    uint64_t set = get_color_set_addr();
    if (!set) return 0;
    int night = *(const volatile uint8_t *)(uintptr_t)(set + SET_IS_NIGHT) != 0;
    uint64_t entry = set + (night ? SET_NIGHT_ALPHA : SET_DAY_ALPHA);
    if (!ptr_ok(entry + ENTRY_SRGB_OFF, 12)) return 0;
    float c[3];
    memcpy(c, (const void *)(uintptr_t)(entry + ENTRY_SRGB_OFF), sizeof c);
    rgb[0] = clamp01(c[0]);
    rgb[1] = clamp01(c[1]);
    rgb[2] = clamp01(c[2]);
    return 1;
}

void cheat_ink_init(void) {
    g_set = rt_patch_set("raidersink");
    if (g_set < 0) return;
    uint64_t page = (uint64_t)(uintptr_t)rt_patch_page();
    if (!page) {
        g_set = -1;
        return;
    }
    rt_register_host(page + SLOT_BASE + 0x00, on_proc_frame);
    rt_register_host(page + SLOT_BASE + 0x10, on_color_set);
    rt_register_host(page + SLOT_BASE + 0x20, on_env_change);
    rt_register_host(page + SLOT_BASE + 0x30, on_page_calc);
    rt_register_host(page + SLOT_BASE + 0x40, on_apply_mat_params);
    g_poll_ver = cfg_version();
    if (cfg_bool("TOTK_INK_OVERRIDE")) {
        __atomic_store_n(&g_pending, 1, __ATOMIC_RELEASE);
        rt_patch_switch(g_set, 1);
        rt_log("cheat_ink: player ink color override active (color #%s)", cfg_value("TOTK_INK_COLOR"));
    }
}
