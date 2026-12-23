"""The Raiders fixed tick (runtime/raiders_tick.c) on a synthetic clock, without game files or a GPU.

Usage: python tests/raiders_tick_test.py --cc <clang> [--source-root <checkout>]
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--cc', default=os.environ.get('CC') or shutil.which('clang'))
    ap.add_argument('--source-root', type=Path, default=ROOT, help='test this checkout\'s runtime')
    args = ap.parse_args()
    if not args.cc:
        ap.error('pass --cc with the project Clang executable')
    runtime = args.source_root.resolve() / 'runtime'
    out = ROOT / 'build/tests/raiders-tick'
    out.mkdir(parents=True, exist_ok=True)
    # The generated layout.h needs a game; the tick only compares addresses against the module base.
    (out / 'layout.h').write_text('#pragma once\n#define MOD_MAIN_BASE 0x7000000000ull\n')
    failed = 0
    for opt in ('-O0', '-O2'):
        exe = out / f'raiders-tick-{opt[1:]}.exe'
        subprocess.run([args.cc, '-std=gnu11', opt, '-Wall', '-Wextra', '-fno-strict-aliasing', '-I', str(out),
                        '-I', str(runtime), str(ROOT / 'tests/raiders_tick_test.c'), '-o', str(exe)], check=True)
        failed |= subprocess.run([str(exe)], timeout=60).returncode
    return failed


if __name__ == '__main__':
    raise SystemExit(main())
