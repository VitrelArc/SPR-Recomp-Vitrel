"""The download of AMD's and NVIDIA's files (runtime/vendor_files.c) outside the game. Windows only, needs the internet.

    python tests/vendor_files_test.py --cc <clang> [--offline]

Builds small programs from the source, each in an empty folder below build/tests, some with a changed table: a file with
another hash, a size that does not fit, a missing version, an unknown server. A bad file must not be left behind, and one
that is there must stay as it is. --offline leaves out what downloads (about 450 MB in all).
"""
import argparse
import concurrent.futures
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / 'runtime' / 'vendor_files.c'
UPSCALER, FRAMEGEN, LOADER, DLSS = ('fsr/amd_fidelityfx_upscaler_vk.dll', 'fsr/amd_fidelityfx_framegeneration_vk.dll',
                                    'fsr/amd_fidelityfx_loader_vk.dll', 'nvngx_dlss.dll')
# name: ([(old, new)] in the source, arguments, needs the internet, the state after, files after, text in the output)
CASES = {
    'amd': ([], ['0'], True, 1, {LOADER, UPSCALER, FRAMEGEN}, 'in place'),
    'nvidia': ([], ['1'], True, 1, {DLSS}, 'in place'),
    'cancel': ([], ['1', 'cancel'], True, 0, set(), 'cancelled'),
    'hash': ([('0x4a, 0x7e, 0x89', '0x4b, 0x7e, 0x89')], ['0'], True, 3, {LOADER}, 'SHA-256'),
    'short': ([('36135696, {', '36135697, {')], ['0'], True, 3, {LOADER}, 'cut off'),
    'long': ([('39184, {', '39183, {')], ['0'], True, 3, set(), 'larger'),
    'missing': ([('/v2.4.0/Kits', '/v9.9.9/Kits')], ['0'], True, 3, set(), '404'),
    'server': ([('L"raw.githubusercontent.com"', 'L"raw.githubusercontent.invalid"')], ['0'], False, 3, set(), 'no connection'),
    'keep': ([], ['0'], True, 1, {LOADER, UPSCALER, FRAMEGEN}, 'in place'),
}


def run(cc, name):
    edits, args, _, state, files, text = CASES[name]
    here = ROOT / 'build' / 'tests' / f'vendor-files-{name}'
    shutil.rmtree(here, ignore_errors=True)
    here.mkdir(parents=True)
    source = SRC.read_text(encoding='utf-8')
    for old, new in edits:
        if source.count(old) != 1:
            return name, f'{old!r} is not in the source once'
        source = source.replace(old, new)
    (here / 'src').mkdir()
    (here / 'src' / 'vendor_files.c').write_text(source, encoding='utf-8')
    subprocess.run([cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O1', f'-I{ROOT / "runtime"}', '-o', here / 't.exe',
                    here / 'src' / 'vendor_files.c', ROOT / 'tests' / 'vendor_files_test.c', '-lbcrypt', '-lshell32'], check=True)
    if name == 'keep':
        (here / 'fsr').mkdir()
        (here / UPSCALER).write_bytes(b'mine')
    r = subprocess.run([here / 't.exe', *args], capture_output=True, text=True, cwd=ROOT, timeout=300)
    left = {p.relative_to(here).as_posix() for p in here.rglob('*') if p.is_file() and p.parent.name != 'src' and p.name != 't.exe'}
    wrong = []
    if r.returncode or f'after {state} ' not in r.stdout or text not in r.stdout:
        wrong.append(f'exit {r.returncode}: {r.stdout}{r.stderr}')
    if left != files:
        wrong.append(f'files {sorted(left)}')
    if name == 'keep' and (here / UPSCALER).read_bytes() != b'mine':
        wrong.append('a file that was there was replaced')
    shutil.rmtree(here, ignore_errors=True)
    return name, '; '.join(wrong)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--cc', default='clang')
    ap.add_argument('--offline', action='store_true')
    args = ap.parse_args()
    if sys.platform != 'win32':
        print('vendor_files_test: Windows only')
        return 0
    names = [n for n, c in CASES.items() if not (args.offline and c[2])]
    bad = 0
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        for name, wrong in pool.map(lambda n: run(args.cc, n), names):
            print(f'{name}: {wrong or "ok"}')
            bad += bool(wrong)
    print(f'{len(names) - bad} of {len(names)} passed')
    return bad != 0


if __name__ == '__main__':
    sys.exit(main())
