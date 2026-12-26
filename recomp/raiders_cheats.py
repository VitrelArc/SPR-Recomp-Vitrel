"""Resolve the Raiders gameplay cheat hooks in the ExeFS selected for recompilation.

Six independent patch sets on update 65536 (all off by default; runtime/cheat_play.c switches each set live via
rt_patch_switch when toggled in the F1 Mods/Cheats tab):

  1. `raidersgod` (TOTK_CHEAT_GOD, patch page +0x800):
     - Player::isNoDamage+0x24 (0x24280e4): `eor w8, w9, w8` -> return 1 (no damage) for the local human player
       ([PlayerBehavior + 0xe64] == 1), excluding the state-sync caller at 0x243421c. Blocks enemy hits, hazards,
       enemy ink floor damage, and armor breaks while leaving water/abyss respawn working normally.
     - Water/abyss rescue+0x5c (0x2428edc): `ldr w25, [x21, #8]` -> the number of rescues so far never reaches the
       limit for the local human player, so a fall always ends in a rescue and never costs a life.
     - PlayerBehavior::calc+0x2300 (0x2438400): `ldr s0, [x19]` -> a rescue leaves the player in the "Danger!" state
       (most of the health blocked) until this recovery value reaches 1.0. Reads as 1.0 for the local human player once
       the rescue is over (15 frames), so the game's own recovery (0x2405a10) gives the health back.

  2. `raidersinfink` (TOTK_CHEAT_INF_INK, patch page +0x840):
     - PlayerInk::consumeInk+0x58 (0x23f29d8): `fmov s1, w11` -> zero ink cost (s0 = 0.0f) and top up local ink
       ([PlayerBehavior + 0x614]) to 1.0f for the local human player ([PlayerBehavior + 0xe64] == 1). Covers all
       10 weapon classes and dodges.

  3. `raidersnocd` (TOTK_CHEAT_NO_CD, patch page +0x880..+0x8bf):
     - GadgetCoolTimeMgr::onUseGadget+0x11c (0x2b5f69c): `str s0, [x8]` -> store 0.0f instead of adding CoolTimeSec
       for regular gadget slots 0..2 (Special slot 3 takes a separate branch and is untouched).
     - GadgetCoolTimeMgr::calc+0xa0 (0x2b5ce00): `str s0, [x8]` -> clear any existing cooldown debt on slots 0..2
       immediately when toggled on live.
     - PlayerStyleBuff::start+0x1a0 (0x2403160): `str w19, [x23, #4]` -> store 0 Style Buff cooldown frames for
       the local human player ([PlayerBehavior + 0xe64] == 1).
     - PlayerBehavior::calc+0xb54c (0x244164c): `ldr w8, [x22, #4]` -> return 0 for the local human player so any
       in-progress Style Buff cooldown clears immediately when toggled on live.

  4. `raidersspecial` (TOTK_CHEAT_FULL_SPECIAL, patch page +0x8c0):
     - GadgetCoolTimeMgr::calc+0xef0 (0x2b5dc50): `ldr s1, [x8, #0x18c]` -> when the local player's Special is not
       currently active, top up the Special gauge ([*[main+0x4dc4e48] + 0x18c]) to the equipped Special's required
       points (s0) and return s1 = s0 so it stays full and ready while letting active Specials finish cleanly.

  5. `raidersstylebuff` (TOTK_CHEAT_INF_STYLE, patch page +0x900):
     - PlayerBehavior::calc+0xb598 (0x2441698): `stp w9, w11, [x22, #0x38]` -> for the local human player while alive
       and active (w19 & 1 != 0), keep the tank ability going: Tank Surge by holding its timers ([x22 + 0x38] and
       [x22 + 0x3c]), Tank Torrent and Tank Vortex by starting them again on the timer's last frame.

  6. `raidersenemydmg` (TOTK_CHEAT_ENEMY_DMG, patch page +0x940):
     - spl:DamageHelper::calc+0x50 (0x1ff40d0): `ldr x0, [x8, #0x50]` -> right before Life::calc (0x1e37120) applies
       accumulated frame damage ([life + 0x60]), verify the DamageHelper belongs to an enemy actor
       ([DamageHelper + 0x588] vtable main+0x4a20b80 -> actor = [accessor + 8] -> [actor + 0x6f0] == 1) and scale
       positive [life + 0x60] by the configured multiplier (TOTK_CHEAT_ENEMY_DMG_MULT, 1.5x..10.0x, not one-hit kill).
     - Damage number+0x614 (0x1ffc0f4): `ldr w8, [x20]` -> the number that pops up on a hit, and the color picked by its
       size, use the same scaled damage. Display only.
     - spl::SighterTarget (test range dummy) hit+0x60 (0x2269d20): `ldr w8, [x22]` -> the running total above the dummy
       adds the same scaled damage. Display only.
"""

import hashlib

from module import Module
from patches import PatchError, Table, bl_word, patch_page
from raiders_mouse import routine_bounds, routine_words


# Patch page slots (+0x800..+0xeff belong to the gameplay cheats).
SLOT_GOD = 0x800
SLOT_INF_INK = 0x840
SLOT_NO_CD = 0x880
SLOT_SPECIAL = 0x8C0
SLOT_STYLE_BUFF = 0x900
SLOT_ENEMY_DMG = 0x940

SETS = [
    ('raidersgod', 'TOTK_CHEAT_GOD', 0),
    ('raidersinfink', 'TOTK_CHEAT_INF_INK', 0),
    ('raidersnocd', 'TOTK_CHEAT_NO_CD', 0),
    ('raidersspecial', 'TOTK_CHEAT_FULL_SPECIAL', 0),
    ('raidersstylebuff', 'TOTK_CHEAT_INF_STYLE', 0),
    ('raidersenemydmg', 'TOTK_CHEAT_ENEMY_DMG', 0),
]

# Exact update-65536 function bounds and normalized SHA-256 digests.
FUNCTIONS = (
    (0x24280C0, 0x00180, 'a69f6b3a9d8cf56a79fe3057206299fc1b148d3b4caf108633b7016ba0227866'),  # Player::isNoDamage
    (0x2428E80, 0x00650, '6f942adcc542c6306afff98c0c7c945485d9b3e33f9e740484c2f3a8e2cb2cfb'),  # water/abyss rescue
    (0x23F2980, 0x00190, 'e407f915134ae6eb62e87b053a91294836194a8126344f8b3646bc5dbda92f58'),  # PlayerInk::consumeInk
    (0x2B5F580, 0x00130, '45750c5c3af33b7cb2ae9c1fda792882725c3c19255ee1b3de711d81d06e4818'),  # GadgetCoolTimeMgr::onUseGadget
    (0x2B5CD60, 0x01E10, 'b3630ea60eaba4e1e9ee33e2b4d63aac835de967a83c93f89d5c017202181312'),  # GadgetCoolTimeMgr::calc
    (0x2402FC0, 0x018C0, 'd6876124c584931b7a00d4466584b5650fbfbf5deacb96c36341e8dcc1b92e95'),  # PlayerStyleBuff::start
    (0x2436100, 0x108E0, 'b59f4b6b8f06fa2bc02af0910189b5c6a6217bb6639c0be61d0f5182a8d938ba'),  # PlayerBehavior::calc
    (0x1FF4080, 0x009B0, '07313e3c78b50d68a2386e15242e007358d0a75ff867990c84f9a6665d63820d'),  # spl:DamageHelper::calc
    (0x1FFBAE0, 0x009C0, 'dbedca1a823c8ddec11c0a3e521c0498900d245fb76230f309dcb25e5e76e7c6'),  # damage number of a hit on an enemy
    (0x2269CC0, 0x00660, 'd3746e95b45f27243fa6bc66c37bd28e7a25969c2fd4c22d9a8aa4561bb16074'),  # spl::SighterTarget (range dummy) hit
)

# (set_index, guest_offset, original_word, patch_page_slot)
HOOKS = (
    (0, 0x24280E4, 0x4A080128, SLOT_GOD + 0x00),         # Player::isNoDamage: eor w8, w9, w8
    (0, 0x2428EDC, 0xB9400AB9, SLOT_GOD + 0x10),         # water/abyss rescue: ldr w25, [x21, #8]
    (0, 0x2438400, 0xBD400260, SLOT_GOD + 0x20),         # PlayerBehavior::calc: ldr s0, [x19]
    (1, 0x23F29D8, 0x1E270161, SLOT_INF_INK + 0x00),     # PlayerInk::consumeInk: fmov s1, w11
    (2, 0x2B5F69C, 0xBD000100, SLOT_NO_CD + 0x00),       # GadgetCoolTimeMgr::onUseGadget: str s0, [x8]
    (2, 0x2B5CE00, 0xBD000100, SLOT_NO_CD + 0x10),       # GadgetCoolTimeMgr::calc: str s0, [x8]
    (2, 0x2403160, 0xB90006F3, SLOT_NO_CD + 0x20),       # PlayerStyleBuff::start: str w19, [x23, #4]
    (2, 0x244164C, 0xB94006C8, SLOT_NO_CD + 0x30),       # PlayerBehavior::calc: ldr w8, [x22, #4]
    (3, 0x2B5DC50, 0xBD418D01, SLOT_SPECIAL + 0x00),     # GadgetCoolTimeMgr::calc: ldr s1, [x8, #0x18c]
    (4, 0x2441698, 0x29072EC9, SLOT_STYLE_BUFF + 0x00),  # PlayerBehavior::calc: stp w9, w11, [x22, #0x38]
    (5, 0x1FF40D0, 0xF9402900, SLOT_ENEMY_DMG + 0x00),   # spl:DamageHelper::calc: ldr x0, [x8, #0x50]
    (5, 0x1FFC0F4, 0xB9400288, SLOT_ENEMY_DMG + 0x10),   # damage number: ldr w8, [x20]
    (5, 0x2269D20, 0xB94002C8, SLOT_ENEMY_DMG + 0x20),   # range dummy's total: ldr w8, [x22]
)


def resolve(target_main, mods):
    """Verify the update-65536 gameplay routines and build the gameplay cheat patch sets."""
    target = Module('main', target_main, 0)
    bounds = routine_bounds(target)
    for addr, size, digest in FUNCTIONS:
        if (bounds.get(addr) != addr + size
                or hashlib.sha256(routine_words(target, addr, addr + size)).hexdigest() != digest):
            raise PatchError(f'{addr:#x}: unexpected Raiders gameplay cheat routine')
    page = patch_page(mods)
    base = next(b for name, b, _ in mods if name == 'main')
    sites = {'main': {}}
    for set_idx, addr, orig, slot in HOOKS:
        if target.word(addr) != orig:
            raise PatchError(f'{addr:#x}: unexpected Raiders gameplay cheat instruction {target.word(addr):#010x}')
        sites['main'][addr] = (set_idx, [bl_word(base + addr, page + slot)], orig)
    return Table(SETS, sites, page)
