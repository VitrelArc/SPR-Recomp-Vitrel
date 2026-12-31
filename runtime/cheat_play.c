// Gameplay cheats for Splatoon Raiders (update 65536): god mode, infinite ink, no cooldowns, Showstopper always ready,
// endless tank ability and enemy damage multiplier.
//
// Each cheat has its own code patch set (recomp/raiders_cheats.py) and is off by default. When off, rt_patch_on[set]
// is 0 and the game's original instructions run directly with zero host calls. When toggled on or off in the F1
// Mods/Cheats menu, cheat_play_poll_cfg() flips only that cheat's patch set via rt_patch_switch().
//
// All PlayerBehavior hooks check [PlayerBehavior + 0xe64] == 1 so only the local human player is affected (enemies,
// bosses, objects, AI followers, and remote players are untouched). Enemy damage multiplier checks the DamageHelper's
// owner actor team ([actor + 0x6f0] == 1) so only enemies, bosses, and enemy constructs are affected (never the
// player, allies, or friendly/neutral objects). None of these cheats write to save data.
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
#define OFF_ACTOR_ACCESSOR_VTABLE  0x4a20b80ull  // game::Actor + 0x548 wrapper vtable ([wrapper + 8] = spl::Actor*)

// PlayerBehavior member offsets (update 65536).
#define PB_INK_LOCAL_OFF           0x0614ull     // XOR-obfuscated local float ink (0.0f..1.0f)
#define PB_IS_LOCAL_PLAYER_OFF     0x0e64ull     // uint8_t: 1 for local human player, 0 for followers/remote
#define PB_STYLE_BUFF_OFF          0x10a8ull     // StyleBuff sub-struct (+0x04 cd, +0x38/+0x3c active frames)
#define PB_DANGER_OFF              0x10fcull     // "Danger!" state: +0x00 recovery (float, 1.0f = done), +0x04 frames in it, +0x08 rescues
#define DANGER_RESCUE_FRAMES       15           // the game needs up to 10 frames to take the player out of the water
#define PB_NODAMAGE_ARG_OFF        0x11c5ull     // offset passed as x0 to Player::isNoDamage (0x24280c0)

// StyleBuff member offsets: generation ids of the handles to the two started objects, -1 for none.
#define STYLE_OBJECT_A_ID_OFF      0x0018ull     // handle at +0x10
#define STYLE_OBJECT_B_ID_OFF      0x0030ull     // handle at +0x28

// GadgetCoolTimeMgr / Special gauge member offsets (local-player-only singletons).
#define GADGET_DEBT_FIRST_OFF      0x00a4ull     // float[3]: cooldown debt (seconds) for regular gadget slots 0, 1, 2
#define GADGET_DEBT_LAST_OFF       0x00acull     // slot 2 debt (slot 3 Special lives elsewhere and is untouched)
#define SPECIAL_GAUGE_OFF          0x018cull     // float: current Special gauge on *[main+0x4dc4e48]

// spl:DamageHelper / Life / spl::Actor member offsets (update 65536).
#define DH_ACTOR_ACCESSOR_OFF      0x0588ull     // ActorAccessor* (vtable main+0x4a20b80, +0x08 = spl::Actor*)
#define ACTOR_TEAM_OFF             0x06f0ull     // int32_t: 0 = player/ally/friendly, 1 = enemy/boss, 3 = neutral
#define HIT_PART_DH_OFF            0x0048ull     // spl:DamageHelper* of the part that was hit (damage number, 0x1ffbae0)
#define RANGE_DUMMY_DH_OFF         0x03b0ull     // spl:DamageHelper* of spl::SighterTarget, the test range dummy
#define LIFE_FRAME_DMG_OFF         0x0060ull     // int32_t: accumulated damage applied by Life::calc (0x1e37120)

#define FLOAT_ONE_BITS             0x3f800000u
#define ENEMY_DMG_MULT_MIN         1.5f
#define ENEMY_DMG_MULT_MAX         10.0f
#define ENEMY_DMG_MULT_DEF         2.0f
#define ENEMY_DMG_CLAMP_MAX        10000000

// Patch page slot bases (+0x800..+0xeff belong to the gameplay cheats; must match recomp/raiders_cheats.py).
#define SLOT_GOD                   0x800ull
#define SLOT_INF_INK               0x840ull
#define SLOT_NO_CD                 0x880ull
#define SLOT_SPECIAL               0x8c0ull
#define SLOT_STYLE_BUFF            0x900ull
#define SLOT_ENEMY_DMG             0x940ull

static int g_set_god = -1;
static int g_set_inf_ink = -1;
static int g_set_no_cd = -1;
static int g_set_special = -1;
static int g_set_style_buff = -1;
static int g_set_enemy_dmg = -1;
static uint32_t g_enemy_dmg_mult_bits = 0x40000000u;   // 2.0f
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

// ---- Showstopper always ready: patch set `raidersspecial`

// Replaces `main+0x2b5dc50: ldr s1, [x8, #0x18c]` inside GadgetCoolTimeMgr::calc (0x2b5cd60, slot 3 Special branch).
// Context: reached every frame only when a Special is equipped (s0 = requiredSpecialPoints > 0.0f) and is NOT
// currently running (active-duration branch at 0x2b5dc00..0x2b5dc4c fell through). x8 = *[main+0x4dc4e48]
// (local-player-only singleton). Next instruction is `fdiv s1, s1, s0`, so flags are dead here.
// Tops up [x8 + 0x18c] to s0 and returns s1 = s0 so the Special stays full and ready while active Specials still
// drain and end cleanly before refilling immediately.
static void on_special_calc(Cpu *c) {
    uint64_t mgr = c->x[8];
    if (!ptr_ok(mgr + SPECIAL_GAUGE_OFF, 4)) {
        c->v[1] = 0;
        return;
    }
    uint32_t cur_bits = *(const uint32_t *)(uintptr_t)(mgr + SPECIAL_GAUGE_OFF);
    uint32_t req_bits = (uint32_t)c->v[0];
    float cur_f = 0.0f, req_f = 0.0f;
    memcpy(&cur_f, &cur_bits, sizeof cur_f);
    memcpy(&req_f, &req_bits, sizeof req_f);
    if (req_f > 0.0f && req_f < 1e9f && !(cur_f >= req_f)) {
        *(uint32_t *)(uintptr_t)(mgr + SPECIAL_GAUGE_OFF) = req_bits;
        c->v[1] = req_bits;
        return;
    }
    c->v[1] = cur_bits;
}

// ---- Endless tank ability (the game calls it StyleBuff): patch set `raidersstylebuff`

// Replaces `main+0x2441698: stp w9, w11, [x22, #0x38]` inside PlayerBehavior::calc (0x2436100, StyleBuff tick).
// Context: x22 = PlayerBehavior + 0x10a8, x21 = x22 - 0x10a8 = PlayerBehavior*, w19 & 1 is 1 while the player is
// alive/active (0 on death/stage reset, which already zeroed w9 and w10). Next instruction is `cmp w10, #1` (the
// ability ends when equal), so flags are dead here. Shortly after it the game reads the start request [x22 + 0x40].
// [x22 + 0x38] is the time left of Tank Surge (more damage), [x22 + 0x3c] of the ability as a whole.
// Tank Surge is only a timer, so for the local human player both timers simply stay where they are. Tank Torrent and
// Tank Vortex are objects with a lifetime of their own, as long as the timer: while one was started, the timer runs and
// its last frame requests the next start instead of the end, which replaces the objects through the game's own start
// (0x2402fc0). Toggling off or dying lets the ability end cleanly.
static void on_style_buff_tick(Cpu *c) {
    uint64_t st = c->x[22];
    uint32_t out_w9 = (uint32_t)c->x[9];
    uint32_t out_w11 = (uint32_t)c->x[11];
    if (!ptr_ok(st + 0x38, 9)) return;
    if (st > PB_STYLE_BUFF_OFF && c->x[21] == st - PB_STYLE_BUFF_OFF &&
        (c->x[19] & 1ull) != 0 && is_local_player(c->x[21])) {
        int32_t old_w9 = *(const int32_t *)(uintptr_t)(st + 0x38);
        int32_t old_w10 = *(const int32_t *)(uintptr_t)(st + 0x3c);
        int objects = *(const int32_t *)(uintptr_t)(st + STYLE_OBJECT_A_ID_OFF) != -1 ||
                      *(const int32_t *)(uintptr_t)(st + STYLE_OBJECT_B_ID_OFF) != -1;
        if (old_w9 > 0) out_w9 = (uint32_t)old_w9;
        if (old_w10 > 0 && (!objects || old_w10 == 1)) {
            if (objects) *(uint8_t *)(uintptr_t)(st + 0x40) = 1;
            out_w11 = (old_w10 == 1 && !objects) ? 2u : (uint32_t)old_w10;
            if ((uint32_t)c->x[10] == 1u) c->x[10] = 2u;
        }
    }
    *(uint32_t *)(uintptr_t)(st + 0x38) = out_w9;
    *(uint32_t *)(uintptr_t)(st + 0x3c) = out_w11;
}

// ---- Enemy damage multiplier (not one-hit kill): patch set `raidersenemydmg`

static int is_enemy_damage_helper(uint64_t dh) {
    if (!ptr_aligned_ok(dh + DH_ACTOR_ACCESSOR_OFF, 8)) return 0;
    uint64_t accessor = *(const uint64_t *)(uintptr_t)(dh + DH_ACTOR_ACCESSOR_OFF);
    if (!ptr_aligned_ok(accessor, 16)) return 0;
    if (*(const uint64_t *)(uintptr_t)accessor != MOD_MAIN_BASE + OFF_ACTOR_ACCESSOR_VTABLE) return 0;
    uint64_t actor = *(const uint64_t *)(uintptr_t)(accessor + 8);
    if (!ptr_ok(actor + ACTOR_TEAM_OFF, 4)) return 0;
    return *(const int32_t *)(uintptr_t)(actor + ACTOR_TEAM_OFF) == 1;
}

static int32_t scale_enemy_damage(int32_t dmg) {
    uint32_t mult_bits = __atomic_load_n(&g_enemy_dmg_mult_bits, __ATOMIC_RELAXED);
    float mult = ENEMY_DMG_MULT_DEF;
    memcpy(&mult, &mult_bits, sizeof mult);
    if (!(mult >= ENEMY_DMG_MULT_MIN && mult <= ENEMY_DMG_MULT_MAX)) mult = ENEMY_DMG_MULT_DEF;
    int64_t scaled = (int64_t)((double)dmg * (double)mult + 0.5);
    if (scaled < dmg) scaled = dmg;
    if (scaled > ENEMY_DMG_CLAMP_MAX) scaled = ENEMY_DMG_CLAMP_MAX;
    return (int32_t)scaled;
}

// Replaces `main+0x1ff40d0: ldr x0, [x8, #0x50]` inside spl:DamageHelper::calc (0x1ff4080), right before
// `bl 0x1e37120` (Life::calc).
// Context: x19 = spl:DamageHelper*, x8 = Life entry, x0 receives Life*, s0 = dt. Flags are dead (followed by `bl`).
// Never runs for PlayerDamage (0x24376a4) or PlayerArmor (0x23eb13c). For enemy-team DamageHelpers
// ([actor + 0x6f0] == 1: CoopEnemyBase, CoopEnemySake* bosses, and enemy constructs), multiplies positive
// accumulated frame damage [life + 0x60] once by the live multiplier (1.5x..10.0x) before Life::calc subtracts
// and clears it, so piercing/multi-target hits can never double-multiply and caller DamageInfo is never mutated.
static void on_enemy_dmg_calc(Cpu *c) {
    uint64_t entry = c->x[8];
    if (!ptr_aligned_ok(entry + 0x50, 8)) {
        c->x[0] = 0;
        return;
    }
    uint64_t life = *(const uint64_t *)(uintptr_t)(entry + 0x50);
    c->x[0] = life;
    if (!ptr_ok(life + LIFE_FRAME_DMG_OFF, 4)) return;
    int32_t dmg = *(const int32_t *)(uintptr_t)(life + LIFE_FRAME_DMG_OFF);
    if (dmg <= 0 || !is_enemy_damage_helper(c->x[19])) return;
    *(int32_t *)(uintptr_t)(life + LIFE_FRAME_DMG_OFF) = scale_enemy_damage(dmg);
}

// The damage in w8 of a hit on the owner of the DamageHelper at [holder + dh_off], scaled like its health loss above.
// For the two displays below: the game's DamageInfo keeps the unscaled damage.
static void show_enemy_dmg(Cpu *c, uint64_t info, uint64_t holder, uint64_t dh_off) {
    int32_t dmg = *(const int32_t *)(uintptr_t)info;
    if (dmg > 0 && ptr_aligned_ok(holder + dh_off, 8) &&
        is_enemy_damage_helper(*(const uint64_t *)(uintptr_t)(holder + dh_off))) dmg = scale_enemy_damage(dmg);
    c->x[8] = (uint32_t)dmg;
}

// Replaces `main+0x1ffc0f4: ldr w8, [x20]` in the function that shows the number of a hit (0x1ffbae0).
// Context: x20 = DamageInfo*, x27 = the part that was hit. w8 becomes the number and picks its color. Flags are dead.
static void on_enemy_dmg_number(Cpu *c) { show_enemy_dmg(c, c->x[20], c->x[27], HIT_PART_DH_OFF); }

// Replaces `main+0x2269d20: ldr w8, [x22]` in the hit handler of the test range dummy (0x2269cc0).
// Context: x19 = spl::SighterTarget*, x22 = DamageInfo*. w8 is added to the total shown above the dummy
// ([x19 + 0x138], capped by the game) and to nothing else. Flags are dead (followed by `cmp`).
static void on_range_dummy_total(Cpu *c) { show_enemy_dmg(c, c->x[22], c->x[19], RANGE_DUMMY_DH_OFF); }

// ---- public API

int cheat_god_available(void) { return g_set_god >= 0; }
int cheat_inf_ink_available(void) { return g_set_inf_ink >= 0; }
int cheat_no_cd_available(void) { return g_set_no_cd >= 0; }
int cheat_special_available(void) { return g_set_special >= 0; }
int cheat_style_buff_available(void) { return g_set_style_buff >= 0; }
int cheat_enemy_dmg_available(void) { return g_set_enemy_dmg >= 0; }

float cheat_enemy_dmg_mult(void) {
    double v = cfg_double("TOTK_CHEAT_ENEMY_DMG_MULT");
    if (!(v >= (double)ENEMY_DMG_MULT_MIN)) return ENEMY_DMG_MULT_MIN;
    if (v > (double)ENEMY_DMG_MULT_MAX) return ENEMY_DMG_MULT_MAX;
    return (float)v;
}

static void apply_switches(void) {
    float mult = cheat_enemy_dmg_mult();
    uint32_t mult_bits = 0;
    memcpy(&mult_bits, &mult, sizeof mult_bits);
    __atomic_store_n(&g_enemy_dmg_mult_bits, mult_bits, __ATOMIC_RELAXED);

    if (g_set_god >= 0) rt_patch_switch(g_set_god, cfg_bool("TOTK_CHEAT_GOD"));
    if (g_set_inf_ink >= 0) rt_patch_switch(g_set_inf_ink, cfg_bool("TOTK_CHEAT_INF_INK"));
    if (g_set_no_cd >= 0) rt_patch_switch(g_set_no_cd, cfg_bool("TOTK_CHEAT_NO_CD"));
    if (g_set_special >= 0) rt_patch_switch(g_set_special, cfg_bool("TOTK_CHEAT_FULL_SPECIAL"));
    if (g_set_style_buff >= 0) rt_patch_switch(g_set_style_buff, cfg_bool("TOTK_CHEAT_INF_STYLE"));
    if (g_set_enemy_dmg >= 0) rt_patch_switch(g_set_enemy_dmg, cfg_bool("TOTK_CHEAT_ENEMY_DMG"));
    __atomic_add_fetch(&g_cache_gen, 1, __ATOMIC_RELAXED);
}

void cheat_play_poll_cfg(void) {
    if (g_set_god < 0 && g_set_inf_ink < 0 && g_set_no_cd < 0 &&
        g_set_special < 0 && g_set_style_buff < 0 && g_set_enemy_dmg < 0) return;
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

    g_set_special = rt_patch_set("raidersspecial");
    if (g_set_special >= 0) {
        rt_register_host(page + SLOT_SPECIAL + 0x00, on_special_calc);
    }

    g_set_style_buff = rt_patch_set("raidersstylebuff");
    if (g_set_style_buff >= 0) {
        rt_register_host(page + SLOT_STYLE_BUFF + 0x00, on_style_buff_tick);
    }

    g_set_enemy_dmg = rt_patch_set("raidersenemydmg");
    if (g_set_enemy_dmg >= 0) {
        rt_register_host(page + SLOT_ENEMY_DMG + 0x00, on_enemy_dmg_calc);
        rt_register_host(page + SLOT_ENEMY_DMG + 0x10, on_enemy_dmg_number);
        rt_register_host(page + SLOT_ENEMY_DMG + 0x20, on_range_dummy_total);
    }

    g_poll_ver = cfg_version();
    apply_switches();
}
