"""Check when a vertex stream is copied to an aligned layout and when an attribute is read with fewer components.

The production planning (vk_pipeline.c) and shader-input analysis (spirv_rewrite.c) run on made-up shaders and layouts.
No game or GPU needed, only the headers a build uses (Vulkan and vk_mem_alloc.h beside the compiler or in
toolchain/vma).
Run python tests/vertex_narrow_test.py [--cc clang] from the checkout.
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
    out = ROOT / 'build' / 'tests' / 'vertex-narrow'
    out.mkdir(parents=True, exist_ok=True)
    pipeline = (ROOT / 'runtime/vk_pipeline.c').read_text(encoding='utf8')
    rewrite = (ROOT / 'runtime/spirv_rewrite.c').read_text(encoding='utf8')
    body = '\n'.join([function(rewrite, 'uint32_t spirv_input_components(')] + [function(pipeline, start) for start in (
        'static uint32_t vtx_format_bytes(', 'static uint32_t vtx_align(', 'static uint32_t vtx_components(',
        'static uint32_t vtx_narrow_format(', 'uint32_t vk_pipeline_vertex_repack(')])
    source = out / 'fixture.c'
    fixture = (ROOT / 'tests/vertex_narrow.c').read_text(encoding='utf8')
    source.write_text(fixture.replace('/* PRODUCTION */', body), encoding='utf8')
    beside = Path(shutil.which(args.cc) or args.cc).resolve().parents[1] / 'include'
    includes = [ROOT / 'runtime', ROOT / 'toolchain' / 'vma', beside, beside / 'vma']
    for opt in ('O0', 'O2'):
        exe = out / ('test-' + opt + ('.exe' if os.name == 'nt' else ''))
        subprocess.run([args.cc, '-std=gnu11', '-' + opt, '-Wall', '-Wextra', '-Werror', *(f'-I{p}' for p in includes),
                        source, '-o', exe], check=True)
        subprocess.run([exe], check=True)


if __name__ == '__main__':
    main()
