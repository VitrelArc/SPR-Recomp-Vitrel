// Gameplay cheats for Splatoon Raiders (update 65536): god mode, infinite ink, and no cooldowns.
//
// Each cheat has its own code patch set (recomp/raiders_cheats.py) and is off by default. When off, rt_patch_on[set]
// is 0 and the game's original instructions run directly with zero host calls. When toggled on or off in the F1
// Mods/Cheats menu, cheat_play_poll_cfg() flips only that cheat's patch set via rt_patch_switch().
//
// All PlayerBehavior hooks check [PlayerBehavior + 0xe64] == 1 so only the local human player is affected (enemies,
// bosses, objects, AI followers, and remote players are untouched). None of these cheats write to save data.
#include <stdint.h>
#include <string.h>

#include "cfg.h"
#include "cheat_play.h"
#include "dispatch.h"
#include "host.h"
#include "layout.h"
#include "platform/platform.h"

// Update-65536 offsets in main (verified by recomp/raiders_cheats.py normalized SHA-256 fingerprints).
#define OFF_RET_CALC_NODAMAGE_SYNC 0x243421cull  // PlayerBehavior::calc caller of Player::isNoDamage (state sync)

// PlayerBehavior member offsets (update 65536).
#define PB_INK_LOCAL_OFF           0x0614ull     // XOR-obfuscated local float ink (0.0f..1.0f)
#define PB_IS_LOCAL_PLAYER_OFF     0x0e64ull     // uint8_t: 1 for local human player, 0 for followers/remote
#define PB_STYLE_BUFF_OFF          0x10a8ull     // StyleBuff sub-struct (+0x04 int32 cooldown frames)
#define PB_DANGER_OFF              0x10fcull     // "Danger!" state: +0x00 recovery (float, 1.0f = done), +0x04 frames in it, +0x08 rescues
#define DANGER_RESCUE_FRAMES       15           // the game needs up to 10 frames to take the player out of the water
#define PB_NODAMAGE_ARG_OFF        0x11c5ull     // offset passed as x0 to Player::isNoDamage (0x24280c0)

// GadgetCoolTimeMgr member offsets (local-player-only singleton at [main+0x4c51048]).
#define GADGET_DEBT_FIRST_OFF      0x00a4ull     // float[3]: cooldown debt (seconds) for regular gadget slots 0, 1, 2
#define GADGET_DEBT_LAST_OFF       0x00acull     // slot 2 debt (slot 3 Special lives elsewhere and is untouched)

#define FLOAT_ONE_BITS             0x3f800000u

// Patch page slot bases (+0x800..+0xeff belong to the gameplay cheats; must match recomp/raiders_cheats.py).
#define SLOT_GOD                   0x800ull
#define SLOT_INF_INK               0x840ull
#define SLOT_NO_CD                 0x880ull

static int g_set_god = -1;
static int g_set_inf_ink = -1;
static int g_set_no_cd = -1;
static unsigned g_poll_ver = ~0u;
static uint32_t g_cache_gen = 1;

// Lock-free per-thread page cache for cheap pointer checks on game threads (avoids slow plat_mem_readable calls).
// Cleared automatically whenever a cheat is toggled (g_cache_gen advances).
#define PAGE_CACHE_CAP 256
static _Thread_local uint64_t t_pages[PAGE_CACHE_CAP];
static _Thread_local uint32_t t_gen;

static int page_ok(uint64_t page) {
    uint32_t gen = __atomic_load_n(&g_cache_gen, __ATOMIC_RELAXED);
    if (t_gen != gen) {
        memset(t_pages, 0, sizeof t_pages);
        t_gen = gen;
    }
    uint64_t *slot = &t_pages[page & (PAGE_CACHE_CAP - 1)];
    if (*slot == page) return 1;
    uint8_t b;
    if (!plat_mem_read(page << 12, &b, 1)) return 0;
    *slot = page;
    return 1;
}

static int ptr_ok(uint64_t addr, size_t size) {
    if (addr < 0x10000ull || addr >= RT_ADDRESS_LIMIT) return 0;
    if (size > RT_ADDRESS_LIMIT - addr) return 0;
    uint64_t last = (addr + (size ? size - 1 : 0)) >> 12;
    for (uint64_t p = addr >> 12; p <= last; p++) {
        if (!page_ok(p)) return 0;
    }
    return 1;
}

static int ptr_aligned_ok(uint64_t addr, size_t size) {
    return (addr & 7ull) == 0 && ptr_ok(addr, size);
}

static int is_local_player(uint64_t pb) {
    if (!ptr_ok(pb + PB_IS_LOCAL_PLAYER_OFF, 1)) return 0;
    return *(const uint8_t *)(uintptr_t)(pb + PB_IS_LOCAL_PLAYER_OFF) == 1;
}

// ---- God mode (no damage taken): patch set `raidersgod`

// Replaces `main+0x24280e4: eor w8, w9, w8` inside Player::isNoDamage (0x24280c0).
// Context: x29/x30 are saved on the stack (caller LR at [x29+8]), x0 = PlayerBehavior + 0x11c5,
// next instructions are `cmp w8, #0; b.gt #0x2428134` (returns 1 = no damage). Flags are dead at this site.
// For the local human player (excluding the state-sync caller at 0x243421c), sets w8 = 1 so Player::isNoDamage
// returns 1, blocking enemy hits, hazards, enemy ink floor damage, and armor breaks while leaving separate
// water/abyss respawn checks untouched. Otherwise computes the original `w8 = w9 ^ w8`.
static void on_god_is_no_damage(Cpu *c) {
    uint32_t orig = (uint32_t)(c->x[9] ^ c->x[8]);
    uint64_t arg0 = c->x[0];
    if (arg0 > PB_NODAMAGE_ARG_OFF) {
        uint64_t pb = arg0 - PB_NODAMAGE_ARG_OFF;
        if (is_local_player(pb)) {
            uint64_t fp = c->x[29];
            if (ptr_aligned_ok(fp, 16)) {
                uint64_t caller_lr = *(const uint64_t *)(uintptr_t)(fp + 8);
                if (caller_lr != MOD_MAIN_BASE + OFF_RET_CALC_NODAMAGE_SYNC) {
                    c->x[8] = 1;
                    return;
                }
            }
        }
    }
    c->x[8] = orig;
}

// Replaces `main+0x2428edc: ldr w25, [x21, #8]` inside the water/abyss rescue (0x2428e80).
// Context: x21 = PlayerBehavior + 0x10fc, w25 = rescues so far. Its only use is `cmp w25, w8; b.ge` against the limit,
// past which a fall costs a life. Flags are dead here (followed by `ldrb; tbnz` and `cmp`). For the local human player
// w25 = -1 stays below any limit, so every fall ends in a rescue.
static void on_god_rescue_count(Cpu *c) {
    uint64_t dg = c->x[21];
    if (dg > PB_DANGER_OFF && is_local_player(dg - PB_DANGER_OFF)) {
        c->x[25] = 0xffffffffu;
        return;
    }
    c->x[25] = ptr_ok(dg + 8, 4) ? *(const uint32_t *)(uintptr_t)(dg + 8) : 0;
}

// Replaces `main+0x2438400: ldr s0, [x19]` inside PlayerBehavior::calc (0x2436100), reached only in the "Danger!" state
// (most of the health blocked), which a rescue from water puts the player in without any damage event.
// Context: x19 = PlayerBehavior + 0x10fc, s0 = recovery so far. Next is `fmov s1, #1.0; fcmp s0, s1`, so flags are dead,
// and at 1.0 the game runs its own recovery (0x2405a10), which gives the blocked health back.
// The state also marks a rescue in progress: ending it in its first 10 frames (`cmp w8, #0xa` at 0x2428ec4) leaves the
// player in the water and starts the next rescue, so the recovery waits for DANGER_RESCUE_FRAMES.
static void on_god_danger_recovery(Cpu *c) {
    uint64_t dg = c->x[19];
    uint32_t bits = ptr_ok(dg, 4) ? *(const uint32_t *)(uintptr_t)dg : 0;
    if (dg > PB_DANGER_OFF && is_local_player(dg - PB_DANGER_OFF) &&
        *(const int32_t *)(uintptr_t)(dg + 4) >= DANGER_RESCUE_FRAMES) bits = FLOAT_ONE_BITS;
    c->v[0] = bits;
}

// ---- Infinite ink: patch set `raidersinfink`

// Replaces `main+0x23f29d8: fmov s1, w11` inside PlayerInk::consumeInk (0x23f2980).
// Context: x29/x30 are saved, x8 = PlayerBehavior*, x0 = PlayerBehavior + 0x614 (local ink slot),
// w10 = XOR obfuscation key (*[main+0x4d24140]), w11 = decrypted current ink float bits, s0 (c->v[0]) = ink cost.
// Next instruction is `fcmp s1, s0`, so flags are dead here.
// For the local human player, zeroes the cost (s0 = 0.0f) and tops up current ink to 1.0f if below 1.0f,
// so all 10 weapon classes and dodges cost zero ink and even an empty tank becomes full immediately.
// Otherwise performs the original `c->v[1] = (uint32_t)w11`.
static void on_inf_ink_consume(Cpu *c) {
    uint32_t cur_bits = (uint32_t)c->x[11];
    c->v[1] = cur_bits;
    uint64_t pb = c->x[8];
    uint64_t ink_ptr = c->x[0];
    if (ink_ptr == pb + PB_INK_LOCAL_OFF && is_local_player(pb) && ptr_ok(ink_ptr, 4)) {
        c->v[0] = 0;   // s0 = 0.0f (zero ink cost)
        float cur_f = 0.0f;
        memcpy(&cur_f, &cur_bits, sizeof cur_f);
        if (!(cur_f >= 1.0f)) {
            uint32_t key = (uint32_t)c->x[10];
            *(uint32_t *)(uintptr_t)ink_ptr = FLOAT_ONE_BITS ^ key;
            c->v[1] = FLOAT_ONE_BITS;   // s1 = 1.0f
        }
    }
}

// ---- No cooldowns (gadgets slots 0..2 + Style Buff; Special gauge untouched): patch set `raidersnocd`

// Shared helper for GadgetCoolTimeMgr debt writes: verifies dst is one of the 3 regular gadget debt slots
// ([mgr + 0xa4], [mgr + 0xa8], [mgr + 0xac]) before zeroing it; otherwise writes the original s0 bits.
static void gadget_debt_zero_or_orig(Cpu *c, uint64_t mgr, uint64_t dst) {
    if (!ptr_ok(dst, 4)) return;
    if (mgr >= 0x10000ull && dst >= mgr + GADGET_DEBT_FIRST_OFF && dst <= mgr + GADGET_DEBT_LAST_OFF &&
        ((dst - (mgr + GADGET_DEBT_FIRST_OFF)) & 3ull) == 0) {
        *(uint32_t *)(uintptr_t)dst = 0u;
        c->v[0] = 0;
        return;
    }
    *(uint32_t *)(uintptr_t)dst = (uint32_t)c->v[0];
}

// Replaces `main+0x2b5f69c: str s0, [x8]` inside GadgetCoolTimeMgr::onUseGadget (0x2b5f580).
// Context: x19 = GadgetCoolTimeMgr* (local-player-only singleton), w20 = gadget slot 0..2 (slot 3 Special takes
// a separate branch at 0x2b5f59c and never reaches this instruction), x8 = &mgr->debt[slot]. Flags are dead.
static void on_nocd_gadget_use(Cpu *c) {
    gadget_debt_zero_or_orig(c, c->x[19], c->x[8]);
}

// Replaces `main+0x2b5ce00: str s0, [x8]` inside GadgetCoolTimeMgr::calc (0x2b5cd60).
// Context: x27 = GadgetCoolTimeMgr*, loop iterates regular gadget slots 0..2 only (skips 0 and 4 in 1-based w19),
// x8 = &mgr->debt[slot]. Flags are dead (next instruction is `mov w8, #5; cmp w19, #5`).
// Clears any cooldown already running on slots 0..2 immediately when No Cooldowns is toggled on live.
static void on_nocd_gadget_calc(Cpu *c) {
    gadget_debt_zero_or_orig(c, c->x[27], c->x[8]);
}

// Replaces `main+0x2403160: str w19, [x23, #4]` inside PlayerStyleBuff::start (0x2402fc0).
// Context: x23 = PlayerBehavior + 0x10a8 (StyleBuff sub-struct), w19 = StyleBuffCoolTimeSec * 60 frames.
// Flags are dead (followed by adrp/ldr/cbz). Stores 0 for the local human player; original w19 otherwise.
static void on_nocd_style_start(Cpu *c) {
    uint64_t st = c->x[23];
    uint32_t val = (uint32_t)c->x[19];
    if (st > PB_STYLE_BUFF_OFF && is_local_player(st - PB_STYLE_BUFF_OFF)) val = 0;
    if (ptr_ok(st + 4, 4)) *(uint32_t *)(uintptr_t)(st + 4) = val;
}

// Replaces `main+0x244164c: ldr w8, [x22, #4]` inside PlayerBehavior::calc (0x2436100, StyleBuff tick).
// Context: immediately after `bl 0x2402aa0` (flags are dead), x22 = PlayerBehavior + 0x10a8.
// Returning w8 = 0 for the local human player causes the game's own tick (0x2441654..0x2441684) to store 0
// straight back into [x22 + 4], clearing any in-progress Style Buff cooldown immediately on live toggle.
static void on_nocd_style_tick(Cpu *c) {
    uint64_t st = c->x[22];
    if (st > PB_STYLE_BUFF_OFF && is_local_player(st - PB_STYLE_BUFF_OFF)) {
        c->x[8] = 0;
        return;
    }
    c->x[8] = ptr_ok(st + 4, 4) ? *(const uint32_t *)(uintptr_t)(st + 4) : 0;
}

// ---- public API

int cheat_god_available(void) { return g_set_god >= 0; }
int cheat_inf_ink_available(void) { return g_set_inf_ink >= 0; }
int cheat_no_cd_available(void) { return g_set_no_cd >= 0; }

static void apply_switches(void) {
    if (g_set_god >= 0) rt_patch_switch(g_set_god, cfg_bool("TOTK_CHEAT_GOD"));
    if (g_set_inf_ink >= 0) rt_patch_switch(g_set_inf_ink, cfg_bool("TOTK_CHEAT_INF_INK"));
    if (g_set_no_cd >= 0) rt_patch_switch(g_set_no_cd, cfg_bool("TOTK_CHEAT_NO_CD"));
    __atomic_add_fetch(&g_cache_gen, 1, __ATOMIC_RELAXED);
}

void cheat_play_poll_cfg(void) {
    if (g_set_god < 0 && g_set_inf_ink < 0 && g_set_no_cd < 0) return;
    unsigned v = cfg_version();
    if (v == g_poll_ver) return;
    g_poll_ver = v;
    apply_switches();
}

void cheat_play_init(void) {
    uint64_t page = (uint64_t)(uintptr_t)rt_patch_page();
    if (!page) return;

    g_set_god = rt_patch_set("raidersgod");
    if (g_set_god >= 0) {
        rt_register_host(page + SLOT_GOD + 0x00, on_god_is_no_damage);
        rt_register_host(page + SLOT_GOD + 0x10, on_god_rescue_count);
        rt_register_host(page + SLOT_GOD + 0x20, on_god_danger_recovery);
    }

    g_set_inf_ink = rt_patch_set("raidersinfink");
    if (g_set_inf_ink >= 0) {
        rt_register_host(page + SLOT_INF_INK + 0x00, on_inf_ink_consume);
    }

    g_set_no_cd = rt_patch_set("raidersnocd");
    if (g_set_no_cd >= 0) {
        rt_register_host(page + SLOT_NO_CD + 0x00, on_nocd_gadget_use);
        rt_register_host(page + SLOT_NO_CD + 0x10, on_nocd_gadget_calc);
        rt_register_host(page + SLOT_NO_CD + 0x20, on_nocd_style_start);
        rt_register_host(page + SLOT_NO_CD + 0x30, on_nocd_style_tick);
    }

    g_poll_ver = cfg_version();
    apply_switches();
}
