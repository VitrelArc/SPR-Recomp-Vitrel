"""Resolve the Raiders fixed-tick hook in the ExeFS selected for recompilation.

The game's frame (sead procFrame, base routine PROC_FRAME) runs its logic as one virtual call, vt[0xf0] (calc), then
waits and draws. The set `raiderstick` replaces the load of that vtable slot with the address of a patch-page slot, so
the `blr` that follows calls the host function runtime/raiders_tick.c registers there. That function runs the game's
own vt[0xf0] one or more times per frame (TOTK_RAIDERS_TICK). Two flag loads let the runtime bracket those
calcs with one render setup and one batch of render jobs, a third lets a frame without a calc skip the post-draw
game callback, and a fourth keeps a calc whose commands are dropped from taking GPU counter queries that would never
be reported. The wait hook lets a catch-up frame consume the original present event before its second step.

procFrame uses the normalised SHA-256 search from recomp/raiders_mouse.py. The render delegates are compared
by address at runtime, so require the 65536 locations and fingerprints or disable the whole set.
"""

import hashlib

from module import Module
from patches import PatchError, Table, bl_word, patch_page
from raiders_mouse import routine_bounds, routine_words


PROC_FRAME = 0x31B8C60
FINGERPRINT = (0x250, 'bd2632fe83552c6d3e7723bd59132874e8765db304d9edebf4a4b2e11c9f94f3')
LOAD_CALC = 0x168          # ldr x8, [x8, #0xf0]: vt[0xf0], the calc
LOAD_WORD = 0xF9407908
BLR_WORD = 0xD63F0100      # blr x8, the next word
SLOT = 0x340               # patch page +0x340..+0x39f (runtime/raiders_tick.c)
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
    """Hook procFrame, MethodTree node flags and render job flags as one set."""
    target = Module('main', target_main, 0)
    start = locate(target)
    site = start + LOAD_CALC
    sites = {'main': {site: (0, [('page', 8), ADD_X8_SLOT], LOAD_WORD)}}
    page = patch_page(mods)
    base = next(b for name, b, _ in mods if name == 'main')
    bounds = routine_bounds(target)
    for addr, size, digest in (
        (0x31B8EB0, 0x270, '3a39a7322bea7b351dad486b971811d54a957ebbfbe98331af4571f2e3a3abef'),
        (0x3E059A0, 0xA30, 'e97a5d0702401b2ba33aa3d0ad4780cc7d2aaba869c8d550c07de9be88ab1bb5'),
        (0x31BC0A0, 0x60, 'bfadb9df6b134cf2eb602e1d0735394402c2d32e642e60f5ae82b769e462ca78'),
        (0x34DD9E0, 0x880, 'c05f7373fa1559a00a4e2cdb7bfaa2619269154dd01f7bd3574d120bd2009c4e'),
        (0x34DE260, 0x100, '8f0d89f1e2fadee18b3bda164a006cef97db0c26e1de8dc0ed87768a466031aa'),
        (0x34E95E0, 0x990, 'f6f7a453042cdd3cf2bf914e6690f64a702aaecbc02897cd9bf6c8ebdf9f982a'),
        (0x34E8F60, 0x120, '45da961dea37c4e123364f691e854f9b4235e8f18e15c71df10f44f206de4278'),
        (0x11CB530, 0x170, '6caee01681092f41a548b1d5785f083500aaf14a185fb25ada8af7eacfcd8bf0'),
    ):
        if (bounds.get(addr) != addr + size
                or hashlib.sha256(routine_words(target, addr, addr + size)).hexdigest() != digest):
            raise PatchError(f'{addr:#x}: unexpected Raiders render callback')
    # Every routine saves LR before the load. The host supplies the destination register only. 0x34E9004 is the
    # ldr x0, [x0, #0x18] of the post-draw job's game callback; a zero takes its own cbz past the call. 0x11CB544 is the
    # ldr w8, [x0, #0x40] of the query ring's free count; a zero takes its own b.lt to the null return.
    for addr, slot in ((0x31BC0B0, SLOT + 0x10), (0x34E9600, SLOT + 0x20), (0x34E9004, SLOT + 0x30),
                       (0x11CB544, SLOT + 0x50)):
        sites['main'][addr] = (0, [bl_word(base + addr, page + slot)], target.word(addr))
    # Guard the original WaitEvent target as well as the normalised function fingerprint.
    wait = 0x31B8EC8
    original = bl_word(base + wait, base + 0x3F4F1A0)
    if target.word(wait) != original:
        raise PatchError('unexpected Raiders present wait')
    sites['main'][wait] = (0, [bl_word(base + wait, page + SLOT + 0x40)], original)
    return Table([SET], sites, page), start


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
