"""Check that memory mapped with MapSharedMemory stays mapped while thread stacks come and go around it.

The production address space bookkeeping (memory.c) runs on a made-up layout with stubbed pages. No game needed.
Run python tests/shared_map_test.py [--cc clang] from the checkout.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cc', default=os.environ.get('CC') or shutil.which('clang') or shutil.which('gcc'))
    args = parser.parse_args()
    if not args.cc:
        parser.error('pass --cc with a C compiler')
    out = ROOT / 'build' / 'tests' / 'shared-map'
    out.mkdir(parents=True, exist_ok=True)
    # A build writes layout.h; memory.c needs only these two from it.
    (out / 'layout.h').write_text('enum { MOD_COUNT = 4 };\n#define MOD_MAIN_BASE 0x7000000000ull\n', encoding='utf8')
    for opt in ('O0', 'O2'):
        exe = out / ('test-' + opt + ('.exe' if os.name == 'nt' else ''))
        subprocess.run([args.cc, '-std=gnu11', '-' + opt, '-Wall', '-Wextra', '-Werror', f'-I{out}',
                        f'-I{ROOT / "runtime"}', ROOT / 'tests/shared_map.c', '-o', exe], check=True)
        subprocess.run([exe], check=True)


if __name__ == '__main__':
    main()
