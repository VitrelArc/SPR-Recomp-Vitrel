"""Run the samples-passed counts of runtime/vk_exec_xfer.c on a stand-in Vulkan. No game or Vulkan SDK needed.

Run python tests/occlusion_count_test.py [--cc clang] from the checkout.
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
    parser.add_argument('--source', type=Path, default=ROOT / 'runtime/vk_exec_xfer.c', help='the file to test')
    # A completion reads its slots in one call per run: the ring's end cuts one run in two.
    parser.add_argument('--reads', type=int, default=2, help='driver reads allowed per completion (0: any)')
    args = parser.parse_args()
    if not args.cc:
        parser.error('pass --cc with a C compiler')
    out = ROOT / 'build' / 'tests' / 'occlusion-count'
    out.mkdir(parents=True, exist_ok=True)
    text = args.source.read_text(encoding='utf8')
    counts = text[text.index('#define OQ_N '):text.index('static void signal_event(')]
    ready = counts.index('static int oq_ready(void) {')   # the device setup is not part of this test
    counts = counts[:ready] + 'static int oq_ready(void) { return oq_state > 0; }\n' + counts[counts.index('static void oq_close('):]
    fixture = (ROOT / 'tests/occlusion_count.c').read_text(encoding='utf8')
    source = out / 'fixture.c'
    source.write_text(fixture.replace('/* COUNTS */', counts), encoding='utf8')
    for opt in ('O0', 'O2'):
        exe = out / ('test-' + opt + ('.exe' if os.name == 'nt' else ''))
        subprocess.run([args.cc, '-std=gnu11', '-' + opt, '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                        f'-DLIMIT_READS={args.reads}', source, '-o', exe], check=True)
        subprocess.run([exe], check=True)


if __name__ == '__main__':
    main()
