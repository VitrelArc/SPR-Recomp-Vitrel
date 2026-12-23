"""Run the deferred uniform copy path with a CPU buffer provider. No game or Vulkan SDK needed.

Run python tests/vk_ub_batch_test.py [--cc clang] from the checkout.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess

from nvn2_compute_c0_test import function

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cc', default=os.environ.get('CC') or shutil.which('clang') or shutil.which('gcc'))
    args = parser.parse_args()
    if not args.cc:
        parser.error('pass --cc with a C compiler')
    out = ROOT / 'build' / 'tests' / 'vk-ub-batch'
    out.mkdir(parents=True, exist_ok=True)
    draw = (ROOT / 'runtime/vk_exec_draw.c').read_text(encoding='utf8')
    body = function(draw, 'static unsigned ub_copy_batch(') + '\n' + function(draw, 'void vk_exec_ub_flush(')
    limit = next(line for line in draw.splitlines() if line.startswith('#define UPD_N '))
    fixture = (ROOT / 'tests/vk_ub_batch.c').read_text(encoding='utf8')
    source = out / 'fixture.c'
    source.write_text(fixture.replace('/* LIMIT */', limit).replace('/* COPY */', body), encoding='utf8')
    for opt in ('O0', 'O2'):
        exe = out / ('test-' + opt + ('.exe' if os.name == 'nt' else ''))
        subprocess.run([args.cc, '-std=gnu11', '-' + opt, '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'runtime',
                        source, '-o', exe], check=True)
        subprocess.run([exe], check=True)


if __name__ == '__main__':
    main()
