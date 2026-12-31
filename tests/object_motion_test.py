"""The motion of single objects (runtime/vk_object_motion.c) on this machine's GPU, without game files.

Usage: python tests/object_motion_test.py --cc <clang> [--vma <folder of vk_mem_alloc.h>] [--no-validation]
"""
import argparse
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--cc', required=True)
    ap.add_argument('--vma', type=Path)
    ap.add_argument('--no-validation', action='store_true')
    args = ap.parse_args()
    vma = args.vma or Path(args.cc).resolve().parents[1] / 'include' / 'vma'
    out = ROOT / 'build' / 'tests' / 'object-motion'
    out.mkdir(parents=True, exist_ok=True)
    exe = out / 'object_motion.exe'
    subprocess.run([args.cc, '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'runtime', '-I', vma,
                    ROOT / 'tests/object_motion.c', '-o', exe, '-lvulkan-1'], check=True)
    for jitter in ([], ['--jitter']):   # as drawn without and with an upscaler
        code = subprocess.run([exe, *jitter, *(['--no-validation'] if args.no_validation else [])], timeout=60).returncode
        if code:
            break
    return 0 if code == 77 else code   # 77: no discrete GPU


if __name__ == '__main__':
    raise SystemExit(main())
