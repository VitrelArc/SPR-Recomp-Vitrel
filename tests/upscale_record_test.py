"""What runtime/vk_upscale.c does around the upscalers of the 3D, on this machine's GPU and without game files: which one runs,
the sizes and colours it is given, and the way back when its files are missing. DLSS is a stand-in (tests/ngx_stand_in.c).

Usage: python tests/upscale_record_test.py --cc <clang> [--fsr <folder with AMD's two DLLs>] [--vma <folder of vk_mem_alloc.h>]

Without --fsr the cases with AMD's DLLs are left out.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import shutil
import subprocess

from ffx_upscale_test import DLLS, ROOT, built_in

FILES = ('vk_upscale', 'vk_upscale_mask', 'vk_ffx_upscale', 'vk_ffx_api', 'vk_dlss')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--cc', required=True)
    ap.add_argument('--fsr', type=Path)
    ap.add_argument('--vma', type=Path)
    args = ap.parse_args()
    vma = args.vma or Path(args.cc).resolve().parents[1] / 'include' / 'vma'
    out = ROOT / 'build' / 'tests' / 'upscale-record'
    out.mkdir(parents=True, exist_ok=True)
    base = [args.cc, '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-D_WIN32_WINNT=0x0A00', '-I', ROOT / 'runtime', '-I', vma]
    exe, ngx = out / 'upscale_record.exe', out / 'ngx_stand_in.dll'
    objs = [out / f'{n}.o' for n in FILES]
    cxx = Path(args.cc).with_name(Path(args.cc).name.replace('clang', 'clang++'))
    jobs = [[*base, '-DVK_REC_IMPL', '-c', ROOT / f'runtime/{n}.c', '-o', o] for n, o in zip(FILES, objs)]
    jobs += [[cxx, '-O1', '-w', '-I', vma, '-c', ROOT / 'runtime/vk_vma.cpp', '-o', out / 'vk_vma.o'],
             [args.cc, '-shared', '-O2', '-o', ngx, ROOT / 'tests/ngx_stand_in.c', '-lvulkan-1']]
    with ThreadPoolExecutor() as pool:
        ffx = pool.submit(built_in, args.cc, vma, out)
        list(pool.map(lambda j: subprocess.run(j, check=True), jobs))
        objs += [out / 'vk_vma.o', *ffx.result()]
    subprocess.run([*base, '-Wno-unused-function', ROOT / 'tests/upscale_record.c', *objs, '-o', exe, '-lvulkan-1', '-lstdc++', '-ladvapi32'], check=True)

    def case(mode):
        """A folder of its own for each case: what lies next to the program is what is tested."""
        here = out / mode
        shutil.rmtree(here, ignore_errors=True)
        here.mkdir()
        shutil.copy2(exe, here / exe.name)
        env = {k: v for k, v in os.environ.items() if not k.startswith(('TOTK_', 'DKB_', 'SPR_'))}
        if mode.startswith('dlss'):
            (here / 'nvngx_dlss.dll').write_bytes(b'')
        if mode == 'dlss':
            env.update(DKB_NGX_CORE=str(ngx), NGX_STAND_IN=ngx.name)
        if mode == 'dlls':
            (here / 'fsr').mkdir()
            for name in DLLS:
                shutil.copy2(args.fsr / name, here / 'fsr' / name)
        r = subprocess.run([here / exe.name, mode, *([args.fsr.resolve()] if args.fsr else [])], env=env, cwd=here, text=True,
                           encoding='utf-8', errors='replace', stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=300)
        return mode, r.returncode, r.stdout

    bad = 0
    with ThreadPoolExecutor(3) as pool:
        for mode, code, text in pool.map(case, ['dlss', 'dlss-none', 'built-in', *(['dlls', 'late'] if args.fsr else [])]):
            print(f'==== {mode}\n{text}', end='')
            bad += code not in (0, 77)
    if not args.fsr:
        print("no --fsr folder: the cases with AMD's DLLs were left out")
    return bad != 0


if __name__ == '__main__':
    raise SystemExit(main())
