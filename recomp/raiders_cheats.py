"""Resolve the Raiders gameplay cheat hooks in the ExeFS selected for recompilation.

Three independent patch sets on update 65536 (all off by default; runtime/cheat_play.c switches each set live via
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
"""

import hashlib

from module import Module
from patches import PatchError, Table, bl_word, patch_page
from raiders_mouse import routine_bounds, routine_words


# Patch page slots (+0x800..+0xeff belong to the gameplay cheats).
SLOT_GOD = 0x800
SLOT_INF_INK = 0x840
SLOT_NO_CD = 0x880

SETS = [
    ('raidersgod', 'TOTK_CHEAT_GOD', 0),
    ('raidersinfink', 'TOTK_CHEAT_INF_INK', 0),
    ('raidersnocd', 'TOTK_CHEAT_NO_CD', 0),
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
)

# (set_index, guest_offset, original_word, patch_page_slot)
HOOKS = (
    (0, 0x24280E4, 0x4A080128, SLOT_GOD + 0x00),      # Player::isNoDamage: eor w8, w9, w8
    (0, 0x2428EDC, 0xB9400AB9, SLOT_GOD + 0x10),      # water/abyss rescue: ldr w25, [x21, #8]
    (0, 0x2438400, 0xBD400260, SLOT_GOD + 0x20),      # PlayerBehavior::calc: ldr s0, [x19]
    (1, 0x23F29D8, 0x1E270161, SLOT_INF_INK + 0x00),  # PlayerInk::consumeInk: fmov s1, w11
    (2, 0x2B5F69C, 0xBD000100, SLOT_NO_CD + 0x00),    # GadgetCoolTimeMgr::onUseGadget: str s0, [x8]
    (2, 0x2B5CE00, 0xBD000100, SLOT_NO_CD + 0x10),    # GadgetCoolTimeMgr::calc: str s0, [x8]
    (2, 0x2403160, 0xB90006F3, SLOT_NO_CD + 0x20),    # PlayerStyleBuff::start: str w19, [x23, #4]
    (2, 0x244164C, 0xB94006C8, SLOT_NO_CD + 0x30),    # PlayerBehavior::calc: ldr w8, [x22, #4]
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
