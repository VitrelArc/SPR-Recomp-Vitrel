"""Resolve the Raiders ink color cheat hooks in the ExeFS selected for recompilation.

Splatoon Raiders keeps the live team ink palettes in TeamColorMgr::sInstance (main+0x4d6be78 on update 65536), with
Day entries at +0x6d0 and Night entries at +0xb80 (four 0x12c-byte TeamColorEntry structs each: Alpha, Bravo, Charlie,
Neutral). TeamColorEntry::set (0x132af40) computes all 17 derived linear shades from one sRGB Color4f, EventMgr::broadcast
(0x131fd20) pushes the updated TeamColorSet into the GPU shader uniform buffers (0x133a520 -> 0x1336b70), and
PageMgr::calc (0x3116f60) recolors active HUD layouts whenever its dirty flag [x0+0x70] is 1.

The set `raidersink` hooks five sites on update 65536 (verified by normalized SHA-256 function fingerprints):
  - procFrame+0x15c (0x31b8dbc): once per frame on the game thread before calc, to apply live menu color changes.
  - TeamColorMgr::setColorSet+0x194 (0x132ff14): capture original Alpha color and re-apply override on stage/dataset load.
  - TeamColorMgr::onEnvChange+0x42c (0x132fa0c): keep original Alpha env-corrected and re-apply override on env change.
  - PageMgr::calc+0x18 (0x3116f78): pulse the UI team-color refresh flag after a live color change.
  - ApplyTeamColorToMaterial+0x70 (0x12ab510): track Alpha vs non-Alpha ModelUnit materials for live model recoloring.

Default is off (TOTK_INK_OVERRIDE=0); runtime/cheat_ink.c enables the set live via rt_patch_switch when toggled on and
disables it again once the original color is restored.
"""

import hashlib

from module import Module
from patches import PatchError, Table, bl_word, patch_page
from raiders_mouse import routine_bounds, routine_words


SLOT = 0x3A0   # patch page +0x3a0..+0x3ef (runtime/cheat_ink.c)
SET = ('raidersink', 'TOTK_INK_OVERRIDE', 0)

# Exact update-65536 function bounds and normalized SHA-256 digests.
FUNCTIONS = (
    (0x31B8C60, 0x250, 'bd2632fe83552c6d3e7723bd59132874e8765db304d9edebf4a4b2e11c9f94f3'),  # procFrame
    (0x132FD80, 0x1B0, '1667e1947225c11140541da033ce789e1b8242efbc118025094943741b20f00c'),  # TeamColorMgr::setColorSet
    (0x132F5E0, 0x4C0, '9ad587f1b88012c53e8e57f451972388776ca07a9008050a76f0902f57823f91'),  # TeamColorMgr::onEnvChange
    (0x132AF40, 0x1E0, 'b81289050a9c7847f6a33e3bf9ef281916c01f9b1403b498535d3b0c1877a4b6'),  # TeamColorEntry::set
    (0x131FD20, 0x110, '1df5441436f2253817853f8cc22aee82034c12bdefa4be295c2699d97483aace'),  # EventMgr::broadcast
    (0x3116F60, 0x540, '4b7a5324e095b4e776e15d08b18ab2b6ebf5741e7052745f4d8c8c41ec46e5c9'),  # PageMgr::calc
    (0x12AB4A0, 0x360, '7066a53d4a81bcd9ccfe62038f81756effa555220c9b7fc152c1fdc1b3f375a8'),  # ApplyTeamColorToMaterial
    (0x12AC580, 0xD00, '28a1ad4f1b277e5a0992999c31624e90278d3b6d67b0d9999225036fc4c1bf45'),  # ApplyAlphaBravoToMaterial
    (0x12A9D20, 0xDF0, '9fb15466b67a80679c4869f6d6c1e16a3ddc1972157a862c22dfaa197055b528'),  # applyTeamColorMaterialParams
)

# Patched instruction sites and their exact original words on update 65536.
HOOKS = (
    (0x31B8DBC, 0x94001A91, SLOT + 0x00),  # procFrame: bl 0x31bf800
    (0x132FF14, 0xB9096E68, SLOT + 0x10),  # TeamColorMgr::setColorSet: str w8, [x19, #0x96c]
    (0x132FA0C, 0x97FFF641, SLOT + 0x20),  # TeamColorMgr::onEnvChange: bl 0x132d310
    (0x3116F78, 0x3941C008, SLOT + 0x30),  # PageMgr::calc: ldrb w8, [x0, #0x70]
    (0x12AB510, 0x97FFFA04, SLOT + 0x40),  # ApplyTeamColorToMaterial: bl 0x12a9d20
)


def resolve(target_main, mods):
    """Verify the update-65536 team-color functions and build the raidersink patch table."""
    target = Module('main', target_main, 0)
    bounds = routine_bounds(target)
    for addr, size, digest in FUNCTIONS:
        if (bounds.get(addr) != addr + size
                or hashlib.sha256(routine_words(target, addr, addr + size)).hexdigest() != digest):
            raise PatchError(f'{addr:#x}: unexpected Raiders team-color routine')
    page = patch_page(mods)
    base = next(b for name, b, _ in mods if name == 'main')
    sites = {'main': {}}
    for addr, orig, slot in HOOKS:
        if target.word(addr) != orig:
            raise PatchError(f'{addr:#x}: unexpected Raiders ink hook instruction {target.word(addr):#010x}')
        sites['main'][addr] = (0, [bl_word(base + addr, page + slot)], orig)
    return Table([SET], sites, page)
