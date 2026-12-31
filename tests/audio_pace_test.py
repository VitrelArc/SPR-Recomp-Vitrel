"""The render thread's pace against audio devices with small and large periods, and the count of late frames; no SDL, no
game files.

    python tests/audio_pace_test.py --cc <clang> [--source audio_mixer.c]
"""
import argparse
import subprocess
from pathlib import Path

from audio_splitter_order_test import function

ROOT = Path(__file__).resolve().parents[1]
HEADERS = '''#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "audio_effects.h"
#include "audio_reverb.h"
#include "audren.h"
#include "host.h"
#include "ipc.h"
typedef struct SDL_AudioStream SDL_AudioStream;
'''


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--cc', required=True)
    ap.add_argument('--source', type=Path, default=ROOT / 'runtime/audio_mixer.c')
    args = ap.parse_args()
    out = ROOT / 'build/tests/audio-pace'
    out.mkdir(parents=True, exist_ok=True)
    source = args.source.read_text(encoding='utf-8')
    types = source[source.index('#define MAX_FRAME'):source.index('// TOTK_VOLUME:')]
    parts = [function(source, 'static void ring_pull('), function(source, 'int64_t audio_mixer_pace_ns('),
             function(source, 'static float *mixbuf('), function(source, 'static void mix_aux(')]
    (out / 'extracted.h').write_text(HEADERS + types + '\n\n'.join(parts) + '\n', encoding='utf-8')
    exe = out / 'audio_pace_test.exe'
    subprocess.run([args.cc, '-std=gnu11', '-O2', '-march=x86-64-v3', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                    '-Wno-unused-variable', '-I', str(ROOT / 'runtime'), '-I', str(out), str(ROOT / 'tests/audio_pace_test.c'),
                    '-o', str(exe)], check=True)
    return subprocess.run([str(exe)]).returncode


if __name__ == '__main__':
    raise SystemExit(main())
