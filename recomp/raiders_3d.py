"""Resolve the Raiders 3D size hook in the ExeFS selected for recompilation.

Before it draws a 3D view, the game asks its upscaler for the size to draw it at: 0x320bc80 (upscaler, output size
packed as h << 32 | w, step, scale in s0) returns the packed size, two thirds of the output on each side. Its only
caller is the view's size function 0x3419660, once per view and frame. The set `raiders3d` sends that one call to
runtime/raiders_3d.c, which runs the game's function and then puts the size of the chosen quality mode in its place.
The set is on by default and changes nothing while the setting is the game's own size (TOTK_RAIDERS_3D=game).
"""

import hashlib

from module import Module
from patches import PatchError, Table, bl_word, patch_page
from raiders_mouse import routine_bounds, routine_words


SLOT = 0x400   # patch page +0x400..+0x40f (runtime/raiders_3d.c)
SET = ('raiders3d', 'DKB_RAIDERS_3D_HOOK', 1)
SITE = 0x34197EC
INPUT_SIZE = 0x320BC80
FUNCTIONS = (
    (0x3419660, 0x1E0, '7ed25c8d52c9811b64d6f43ca8afb1b1f6961468c72b335f67530f1d40039d7b'),
    (INPUT_SIZE, 0x180, '80765a303bbef9e900b966db40c532887ce59938b24af000205cc1a6374766f8'),
)


def resolve(target_main, mods):
    target = Module('main', target_main, 0)
    bounds = routine_bounds(target)
    for addr, size, digest in FUNCTIONS:
        if (bounds.get(addr) != addr + size
                or hashlib.sha256(routine_words(target, addr, addr + size)).hexdigest() != digest):
            raise PatchError(f'{addr:#x}: unexpected Raiders 3D size routine')
    page = patch_page(mods)
    base = next(b for name, b, _ in mods if name == 'main')
    original = bl_word(SITE, INPUT_SIZE)
    if target.word(SITE) != original:
        raise PatchError(f'{SITE:#x}: the call of the 3D size function is not where it was')
    return Table([SET], {'main': {SITE: (0, [bl_word(base + SITE, page + SLOT)], original)}}, page)
