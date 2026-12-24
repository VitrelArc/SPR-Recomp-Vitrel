"""The FSR frame generation (runtime/vk_ffx.c) with AMD's DLLs on this machine's GPU, without game files.

Usage: python tests/ffx_framegen_test.py --cc <clang> --fsr <folder with AMD's two DLLs> [--vma <folder of vk_mem_alloc.h>]
       [-- options of tests/ffx_framegen.c]

Without --fsr only the case of missing DLLs is run. Any options after -- replace the standard run.
"""
import argparse
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
DLLS = ('amd_fidelityfx_loader_vk.dll', 'amd_fidelityfx_framegeneration_vk.dll')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--cc', required=True)
    ap.add_argument('--fsr', type=Path)
    ap.add_argument('--vma', type=Path)
    ap.add_argument('options', nargs='*')
    args = ap.parse_args()
    vma = args.vma or Path(args.cc).resolve().parents[1] / 'include' / 'vma'
    out = ROOT / 'build' / 'tests' / 'ffx-framegen'
    alone = out / 'alone'
    alone.mkdir(parents=True, exist_ok=True)
    exe = alone / 'ffx_framegen.exe'
    subprocess.run([args.cc, '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'runtime', '-I', vma,
                    ROOT / 'tests/ffx_framegen.c', '-o', exe, '-lvulkan-1'], check=True)
    code = subprocess.run([exe, '--expect-none']).returncode
    if code == 77:   # no discrete GPU
        return 0
    if code:
        return code
    if not args.fsr:
        print("SKIP: no --fsr folder: only the case without AMD's DLLs was run")
        return 0
    (out / 'fsr').mkdir(exist_ok=True)
    for name in DLLS:
        if (out / 'fsr' / name).resolve() != (args.fsr / name).resolve():
            shutil.copy2(args.fsr / name, out / 'fsr' / name)
    exe = shutil.copy2(exe, out / exe.name)
    return subprocess.run([exe, *args.options]).returncode


if __name__ == '__main__':
    raise SystemExit(main())
