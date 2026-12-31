"""The amiibo reader (runtime/ov_nfp.c) on a made-up tag, without game files.

Usage: python tests/ov_nfp_test.py --cc <clang>
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--cc', required=True)
    ap.add_argument('--out', type=Path, default=ROOT / 'build/tests/ov-nfp')
    args = ap.parse_args()
    out = args.out.resolve()
    (out / 'amiibo').mkdir(parents=True, exist_ok=True)
    for opt in ('-O0', '-O2'):
        exe = out / f'ov-nfp-{opt[1:]}.exe'
        subprocess.run([args.cc, '-std=gnu11', opt, '-Wall', '-Wextra', '-Werror', '-I', str(ROOT / 'runtime'),
                        str(ROOT / 'tests/ov_nfp_test.c'), str(ROOT / 'runtime/platform/plain.c'), '-o', str(exe)], check=True)
        with tempfile.TemporaryDirectory(dir=out) as tmp:
            link = Path(tmp) / 'amiibo'
            if os.name == 'nt':
                import _winapi
                _winapi.CreateJunction(str(out / 'amiibo'), str(link))
            else:
                link.symlink_to(out / 'amiibo', target_is_directory=True)
            subprocess.run([str(exe), out.as_posix(), Path(tmp).as_posix()], check=True, timeout=10)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
