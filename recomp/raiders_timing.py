"""Resolve the Raiders fixed-tick hook in the ExeFS selected for recompilation.

The game's frame (sead procFrame, base routine PROC_FRAME) runs its logic as one virtual call, vt[0xf0] (calc), then
waits and draws. The set `raiderstick` replaces the load of that vtable slot with the address of a patch-page slot, so
the `blr` that follows calls the host function runtime/raiders_tick.c registers there. That function runs the game's
own vt[0xf0] one or more times per frame (TOTK_RAIDERS_TICK). With the set off, the original load runs.

The routine is found by the same normalised SHA-256 as recomp/raiders_mouse.py, so a game update that moves it still
matches and one that changes it fails closed (no hook, a line in the gen log).
"""

import hashlib

from module import Module
from patches import PatchError, Table, patch_page
from raiders_mouse import routine_bounds, routine_words


PROC_FRAME = 0x31B8C60
FINGERPRINT = (0x250, 'bd2632fe83552c6d3e7723bd59132874e8765db304d9edebf4a4b2e11c9f94f3')
LOAD_CALC = 0x168          # ldr x8, [x8, #0xf0]: vt[0xf0], the calc
LOAD_WORD = 0xF9407908
BLR_WORD = 0xD63F0100      # blr x8, the next word
SLOT = 0x10                # patch page +0x10..+0x1f (runtime/raiders_tick.c)
ADD_X8_SLOT = 0x91000108 | SLOT << 10   # add x8, x8, #SLOT
SET = ('raiderstick', 'TOTK_RAIDERS_TICK', 0)


def locate(target):
    size, digest = FINGERPRINT
    found = []
    for start, end in routine_bounds(target).items():
        if (end - start == size and target.lo <= start and end <= target.hi
                and hashlib.sha256(routine_words(target, start, end)).hexdigest() == digest):
            found.append(start)
    if len(found) != 1:
        raise PatchError(f'expected one sead procFrame, found {len(found)}')
    start = found[0]
    if target.word(start + LOAD_CALC) != LOAD_WORD or target.word(start + LOAD_CALC + 4) != BLR_WORD:
        raise PatchError(f'{start:#x}: the calc call is not ldr x8, [x8, #0xf0]; blr x8')
    return start


def resolve(target_main, mods):
    """Table with the one site, at main + procFrame + LOAD_CALC."""
    target = Module('main', target_main, 0)
    start = locate(target)
    site = start + LOAD_CALC
    sites = {'main': {site: (0, [('page', 8), ADD_X8_SLOT], LOAD_WORD)}}
    return Table([SET], sites, patch_page(mods)), start


def merge(table, extra, mods):
    """table plus extra's sets and sites; extra's set indices move past table's. Both use the one patch page."""
    base = len(table.sets)
    sites = {m: dict(s) for m, s in table.sites.items()}
    for module, entries in extra.sites.items():
        mine = sites.setdefault(module, {})
        for off, (k, repl, orig) in entries.items():
            if off in mine:
                raise PatchError(f'{module}+{off:#x} patched by two sets')
            mine[off] = (base + k, repl, orig)
    return Table(table.sets + extra.sets, sites, table.page or patch_page(mods), table.spins, table.guards)
