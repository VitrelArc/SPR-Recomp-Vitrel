"""The FSR upscaling with AMD's DLLs (runtime/vk_ffx_upscale.c), FSR 3.1 from its source (runtime/vk_fsr3.cpp) and their mask
(runtime/vk_upscale_mask.c) on this machine's GPU, without game files.

Usage: python tests/ffx_upscale_test.py --cc <clang> --fsr <folder with AMD's two DLLs> [--vma <folder of vk_mem_alloc.h>]
       [-- options of tests/ffx_upscale.c]

Without --fsr the DLLs are left out: the case that they are missing and FSR 3.1 from the source are run. Any options after -- replace the standard run.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
FFX = ROOT / 'runtime/third_party/FidelityFX'
DLLS = ('amd_fidelityfx_loader_vk.dll', 'amd_fidelityfx_upscaler_vk.dll')


def built_in(cc, vma, out):
    """The objects of FSR 3.1 from its source, compiled as tools/build_game.py does."""
    cxx = Path(cc).with_name(Path(cc).name.replace('clang', 'clang++'))
    inc = [a for d in ('sdk/include', 'sdk/src/backends/shared', 'spirv') for a in ('-isystem', FFX / d)]
    common = [cxx, '-O2', '-march=x86-64-v3', '-c', '-I', ROOT / 'runtime', '-I', vma, *inc]
    sdk = ['-I', FFX / 'sdk/src/shared', '-include', FFX / 'ffx_compat.h', '-w']
    srcs = [ROOT / 'runtime/vk_fsr3.cpp', *sorted(FFX.glob('sdk/src/**/*.cpp'))]
    objs = [out / (src.stem + '.o') for src in srcs]
    with ThreadPoolExecutor() as pool:
        list(pool.map(lambda p: subprocess.run([*common, *(sdk if FFX in p[0].parents else ['-Wall', '-Werror']), p[0], '-o', p[1]],
                                               check=True), zip(srcs, objs)))
    return objs


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--cc', required=True)
    ap.add_argument('--fsr', type=Path)
    ap.add_argument('--vma', type=Path)
    ap.add_argument('options', nargs='*')
    args = ap.parse_args()
    vma = args.vma or Path(args.cc).resolve().parents[1] / 'include' / 'vma'
    out = ROOT / 'build' / 'tests' / 'ffx-upscale'
    alone = out / 'alone'
    alone.mkdir(parents=True, exist_ok=True)
    exe = alone / 'ffx_upscale.exe'
    objs = built_in(args.cc, vma, out)
    subprocess.run([args.cc, '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'runtime', '-I', vma,
                    ROOT / 'tests/ffx_upscale.c', *objs, '-o', exe, '-lvulkan-1', '-lstdc++'], check=True)
    code = subprocess.run([exe, '--expect-none']).returncode
    if code == 77:   # no discrete GPU
        return 0
    if code:
        return code
    if not args.fsr:
        print("no --fsr folder: only the case without AMD's DLLs and FSR 3.1 from the source are run")
        return subprocess.run([exe, '--no-dlls', *args.options]).returncode
    (out / 'fsr').mkdir(exist_ok=True)
    for name in DLLS:
        if (out / 'fsr' / name).resolve() != (args.fsr / name).resolve():
            shutil.copy2(args.fsr / name, out / 'fsr' / name)
    exe = shutil.copy2(exe, out / exe.name)
    return subprocess.run([exe, *args.options]).returncode


if __name__ == '__main__':
    raise SystemExit(main())
