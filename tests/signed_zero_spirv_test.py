"""Small modules through the real spirv_signed_zero (runtime/spirv_float_controls.c), checked with spirv-val. No Vulkan,
GPU or game runs.

It checks that every entry point gets the SignedZeroInfNanPreserve mode for 32-bit floats, that the capability and the
extension are declared once and in the place SPIR-V wants them, that nothing else changes, and that a module which asks
for it already, has no entry point or is cut short is refused. It also runs the real gfx_spirv_final with stand-in
settings and device capabilities: which stages get the mode for each TOTK_SIGNED_ZERO, driver and capability. It does
not execute the shaders: whether a driver obeys the mode has to be seen in the game.
"""
import argparse
from pathlib import Path
import struct
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
OP_EXTENSION, OP_ENTRY_POINT, OP_EXECUTION_MODE, OP_CAPABILITY = 10, 15, 16, 17
SIGNED_ZERO_CAPABILITY, SIGNED_ZERO_MODE = 4466, 4461


def instr(op, *words):
    return [(len(words) + 1) << 16 | op, *words]


def text(s):
    b = s.encode() + b'\0'
    b += b'\0' * (-len(b) % 4)
    return list(struct.unpack(f'<{len(b) // 4}I', b))


def module(stages=(4,), extension=False, declared=False):
    """One empty function per stage (0 vertex, 4 fragment, 5 compute), each with its own entry point."""
    void, fn = 1, 2
    mains = [3 + 2 * i for i in range(len(stages))]
    w = [0x07230203, 0x00010300, 0, 3 + 2 * len(stages), 0]
    w += instr(OP_CAPABILITY, 1)                                # Shader
    if declared:
        w += instr(OP_CAPABILITY, SIGNED_ZERO_CAPABILITY)
        w += instr(OP_EXTENSION, *text('SPV_KHR_float_controls'))
    if extension:
        w += instr(OP_EXTENSION, *text('SPV_KHR_storage_buffer_storage_class'))
    w += instr(14, 0, 1)                                        # OpMemoryModel Logical GLSL450
    for i, (stage, main) in enumerate(zip(stages, mains)):
        w += instr(OP_ENTRY_POINT, stage, main, *text(f'main{i}'))
    for stage, main in zip(stages, mains):
        if stage == 4:
            w += instr(OP_EXECUTION_MODE, main, 7)              # OriginUpperLeft
        if stage == 5:
            w += instr(OP_EXECUTION_MODE, main, 17, 1, 1, 1)    # LocalSize
    w += instr(19, void) + instr(33, fn, void)
    for main in mains:
        w += instr(54, void, main, 0, fn) + instr(248, main + 1) + instr(253) + instr(56)
    return w


def ops(words):
    i, out = 5, []
    while i < len(words):
        n = words[i] >> 16
        out.append((words[i] & 0xffff, words[i + 1:i + n]))
        i += n
    return out


CHAIN = r'''#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cfg.h"
#include "gfx.h"
#include "gfx_spirv.h"
#include "host.h"
#include "platform/platform.h"
#include "vk.h"
VkCaps vk_caps;
static int stage;
static const char *setting;
const char *cfg_get(const char *n) { return !strcmp(n, "TOTK_SIGNED_ZERO") && *setting ? setting : NULL; }
int cfg_bool(const char *n) { (void)n; return 1; }
int rt_knob(const char *n, const char *def) { (void)n; return atoi(def); }
void rt_log(const char *f, ...) { va_list a; va_start(a, f); vprintf(f, a); va_end(a); putchar(10); }
const char *rt_log_path(void) { return NULL; }
int hdr_native_on(void) { return 0; }
int gfx_shader_stage(const GfxShader *s) { (void)s; return stage; }
uint64_t gfx_shader_origin(const GfxShader *s) { (void)s; return 0; }
uint64_t gfx_shader_spirv_fnv(const GfxShader *s) { (void)s; return 1; }
int plat_file_exists(const char *p) { (void)p; return 0; }
void plat_file_mkdir_p(const char *p) { (void)p; }
int plat_file_write_atomic(const char *p, const void *d, size_t n) { (void)p; (void)d; (void)n; return 0; }
// <setting or ""> <AMD's own driver> <capability> <vs> <fs> <cs>: prints "modes <vs><fs><cs>" for the three modules
int main(int argc, char **argv) {
    static const int stages[] = {GFX_STAGE_VS, GFX_STAGE_FS, GFX_STAGE_CS};
    if (argc != 7) return 2;
    setting = argv[1];
    vk_caps.amd = vk_caps.amd_prop = atoi(argv[2]);
    vk_caps.signed_zero = atoi(argv[3]);
    char found[4] = "000";
    for (int i = 0; i < 3; i++) {
        static uint32_t w[4096];
        FILE *f = fopen(argv[4 + i], "rb");
        size_t n = fread(w, 4, 4096, f);
        fclose(f);
        stage = stages[i];
        uint64_t out_n = 0;
        uint32_t *o = gfx_spirv_final((const GfxShader *)w, w, n, 0, 8, &out_n);
        const uint32_t *r = o ? o : w;
        for (uint64_t k = 5; k < out_n; k += r[k] >> 16)
            if ((r[k] & 0xffff) == 16 && r[k + 2] == 4461) found[i] = '1';
        free(o);
    }
    printf("modes %s\n", found);
    return 0;
}
'''


class SignedZero(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        args.out.mkdir(parents=True, exist_ok=True)
        harness = args.out / 'harness.c'
        harness.write_text(r'''#include <stdio.h>
#include <stdlib.h>
#include "spirv_float_controls.h"
int main(int argc, char **argv) {
    if (argc != 3) return 2;
    static uint32_t w[1 << 20];
    FILE *f = fopen(argv[1], "rb");
    size_t n = fread(w, 4, 1 << 20, f);
    fclose(f);
    uint64_t out_n = 0;
    uint32_t *o = spirv_signed_zero(w, n, &out_n);
    if (!o) return 3;
    f = fopen(argv[2], "wb");
    fwrite(o, 4, out_n, f);
    fclose(f);
    free(o);
    return 0;
}
''', encoding='utf-8')
        cls.exe = args.out / 'harness.exe'
        subprocess.run([str(args.cc), '-O1', '-Wall', '-Wextra', '-Werror', '-I', str(ROOT / 'runtime'), str(harness),
                        str(ROOT / 'runtime/spirv_float_controls.c'), '-o', str(cls.exe)], check=True, capture_output=True,
                       text=True, timeout=120)

    def rewrite(self, name, words):
        src = args.out / (name + '.in.spv')
        dst = args.out / (name + '.out.spv')
        src.write_bytes(struct.pack(f'<{len(words)}I', *words))
        run = subprocess.run([str(self.exe), str(src), str(dst)], capture_output=True, text=True, timeout=30)
        if run.returncode == 3:
            return None
        self.assertEqual(run.returncode, 0, run.stderr)
        for path in (src, dst):   # the input too: a broken fixture would prove nothing
            check = subprocess.run([str(args.spirv_val), '--target-env', 'vulkan1.1', str(path)], capture_output=True,
                                   text=True, timeout=30)
            self.assertEqual(check.returncode, 0, f'{path.name}: {check.stdout}{check.stderr}')
        data = dst.read_bytes()
        return ops(list(struct.unpack(f'<{len(data) // 4}I', data)))

    def check(self, name, words, mains):
        found = self.rewrite(name, words)
        added = [(OP_CAPABILITY, [SIGNED_ZERO_CAPABILITY]), (OP_EXTENSION, text('SPV_KHR_float_controls'))]
        added += [(OP_EXECUTION_MODE, [m, SIGNED_ZERO_MODE, 32]) for m in mains]
        for one in added:
            self.assertEqual(found.count(one), 1, one)
        self.assertEqual([x for x in found if x not in added], ops(words))   # the rest is as it was, in order

    def test_each_stage_gets_the_mode(self):
        for name, stage in (('vertex', 0), ('fragment', 4), ('compute', 5)):
            with self.subTest(name):
                self.check(name, module((stage,)), [3])

    def test_every_entry_point_gets_the_mode(self):
        self.check('two_entries', module((0, 4)), [3, 5])

    def test_other_extensions_stay(self):
        self.check('extension', module(extension=True), [3])

    def test_other_modules_are_refused(self):
        self.assertIsNone(self.rewrite('declared', module(declared=True)))
        self.assertIsNone(self.rewrite('no_entry', module(())))
        self.assertIsNone(self.rewrite('cut_short', module()[:-2] + [9 << 16 | 253]))
        self.assertIsNone(self.rewrite('empty', []))

    def test_the_setting_and_the_driver_choose_the_stages(self):
        (args.out / 'chain.c').write_text(CHAIN, encoding='utf-8')
        exe = args.out / 'chain.exe'
        sources = ['gfx_spirv.c'] + sorted(p.name for p in (ROOT / 'runtime').glob('spirv_*.c'))
        toolchain = args.cc.resolve().parents[1] / 'include'
        subprocess.run([str(args.cc), '-O1', '-DWIN32_LEAN_AND_MEAN', '-I', str(ROOT / 'runtime'), '-I', str(toolchain),
                        '-I', str(toolchain / 'vma'), str(args.out / 'chain.c'),
                        *(str(ROOT / 'runtime' / s) for s in sources), '-o', str(exe)],
                       check=True, capture_output=True, text=True, timeout=120)
        paths = []
        for name, stage in (('vs', 0), ('fs', 4), ('cs', 5)):
            words = module((stage,))
            paths.append(args.out / f'chain-{name}.spv')
            paths[-1].write_bytes(struct.pack(f'<{len(words)}I', *words))
        # setting, AMD's own driver, capability -> vertex, fragment, compute
        for setting, amd, cap, want in (('', 1, 1, '010'), ('auto', 1, 1, '010'), ('', 0, 1, '000'), ('', 1, 0, '000'),
                                        ('fragment', 0, 1, '010'), ('1', 0, 1, '111'), ('1', 1, 0, '000'),
                                        ('0', 1, 1, '000'), ('off', 0, 1, '000'), ('off', 1, 1, '010')):
            with self.subTest(setting=setting, amd=amd, cap=cap):
                run = subprocess.run([str(exe), setting, str(amd), str(cap), *map(str, paths)], capture_output=True,
                                     text=True, timeout=30)
                self.assertEqual(run.returncode, 0, run.stderr)
                self.assertIn(f'modes {want}', run.stdout)
                self.assertEqual('ignored, using auto' in run.stdout, setting == 'off')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cc', type=Path, required=True)
    parser.add_argument('--spirv-val', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    args, rest = parser.parse_known_args()
    raise SystemExit(not unittest.main(argv=[__file__] + rest, exit=False).result.wasSuccessful())
