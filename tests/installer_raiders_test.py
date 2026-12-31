"""installer/raiders.py path_overlap: each pair of overlapping folders gets its own message (SPR issue #27).

    python tests/installer_raiders_test.py
"""
import json
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
from installer import raiders as R  # noqa: E402


class PathOverlap(unittest.TestCase):
    base = Path('/games').resolve()

    def check(self, dest, temp, inputs, expected):
        error = R.path_overlap(self.base / dest, self.base / temp, [self.base / p for p in inputs])
        self.assertEqual(error.id if error else None, expected)

    def test_separate_folders_pass(self):
        self.check('SPR', '.spr-setup/spr-SPR-1', ['raiders.nup'], None)
        self.check('SPR', 'setup/temp/spr-SPR-1', ['dump/exefs', 'dump/romfs'], None)

    def test_install_folder_around_the_setup(self):
        # The Windows release's work folder is <release>/temp: an install folder that is the release folder holds it.
        self.check('setup', 'setup/temp/spr-setup-1', ['raiders.nup'], 'spr.dest_holds_setup')
        self.check('', 'setup/temp/spr-x-1', [], 'spr.dest_holds_setup')

    def test_install_folder_around_the_dump(self):
        self.check('', '.spr-setup/x', ['raiders.nup'], 'spr.dest_holds_setup')
        self.check('SPR', 'tmp/x', ['SPR/raiders.nup'], 'spr.dest_holds_source')
        self.check('dump/SPR', 'tmp/x', ['dump'], 'spr.dest_holds_source')

    def test_dump_in_the_work_folder(self):
        self.check('SPR', 'setup/temp/x', ['setup/temp/x/raiders.nup'], 'spr.setup_holds_source')

    def test_catalog_has_the_messages(self):
        catalog = json.loads((ROOT / 'installer' / 'text' / 'en.json').read_text(encoding='utf-8'))
        for key in ('spr.dest_holds_setup', 'spr.dest_holds_source', 'spr.setup_holds_source'):
            self.assertIn('{path}', catalog[key])
            self.assertIn('{other}', catalog[key])


class OwnRomfs(unittest.TestCase):
    """A RomFS folder lands in the install folder, which then runs without the dump (SPR issue #32)."""

    def test_tree_linked_or_copied(self):
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = Path(tmp) / 'dump' / 'romfs', Path(tmp) / 'SPR' / '.setup-nup' / 'romfs'
            (src / 'Shader').mkdir(parents=True)
            (src / 'Shader' / 'a.bin').write_bytes(b'shader')
            (src / 'Pack.zs').write_bytes(b'pack')
            R.link_or_copy_tree(src, dst)
            self.assertEqual(R.romfs_listing(dst), R.romfs_listing(src))
            self.assertTrue(R.romfs_ok(dst))
            self.assertTrue(R.same_device(src, Path(tmp) / 'SPR' / 'not-yet'))
            for p in src.rglob('*'):   # the install keeps its RomFS when the dump goes
                if p.is_file():
                    p.unlink()
            self.assertEqual((dst / 'Shader' / 'a.bin').read_bytes(), b'shader')

    def test_romfs_in_use_stays_whole(self):
        import os
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            romfs, part = Path(tmp) / 'SPR' / 'romfs', Path(tmp) / 'SPR' / R.NUP_PART
            for root, content in ((romfs, b'old'), (part / 'romfs', b'new')):
                (root / 'Pack').mkdir(parents=True)
                for name in 'abc':
                    (root / 'Pack' / name).write_bytes(content)
            if os.name == 'nt':   # elsewhere a folder with open files moves
                with (romfs / 'Pack' / 'b').open('rb'), self.assertRaises(R.InstallError) as refused:   # the game runs
                    R.replace_romfs(romfs, part)
                self.assertEqual(refused.exception.id, 'compile.exe_in_use')
                self.assertEqual([p.read_bytes() for p in sorted((romfs / 'Pack').iterdir())], [b'old'] * 3)
            R.replace_romfs(romfs, part)
            self.assertEqual([p.read_bytes() for p in sorted((romfs / 'Pack').iterdir())], [b'new'] * 3)

    def test_failed_romfs_replacement(self):
        import tempfile
        from unittest.mock import patch

        replace = R.os.replace
        for fail_restore in (False, True):
            with self.subTest(fail_restore=fail_restore), tempfile.TemporaryDirectory() as tmp:
                romfs, part = Path(tmp) / 'romfs', Path(tmp) / R.NUP_PART
                romfs.mkdir()
                (romfs / 'old').write_bytes(b'old')
                (part / 'romfs').mkdir(parents=True)

                def move(src, dst):
                    if src == part / 'romfs':
                        raise PermissionError('install failed')
                    if fail_restore and src == part / 'replaced':
                        raise OSError('restore failed')
                    replace(src, dst)

                with patch.object(R.os, 'replace', move), self.assertRaisesRegex(PermissionError, 'install failed') as error:
                    R.replace_romfs(romfs, part)
                if fail_restore:
                    self.assertIn('restore failed', str(error.exception.__cause__))
                old = part / 'replaced' if fail_restore else romfs
                self.assertEqual((old / 'old').read_bytes(), b'old')

    def test_update_uses_own_romfs_when_dump_is_gone(self):
        import tempfile
        from types import SimpleNamespace
        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp) / 'SPR'
            (dest / 'exefs').mkdir(parents=True)
            (dest / 'exefs' / 'main').write_bytes(b'')
            (dest / 'romfs' / 'Shader').mkdir(parents=True)
            dump = Path(tmp) / 'dump'
            old = {'sources': {'exefs': str(dump / 'exefs'), 'romfs': str(dump / 'romfs')}}
            none = SimpleNamespace(exefs=None, romfs=None, nup=None)
            self.assertTrue(R.own_data(dest, old, none))
            (dump / 'exefs').mkdir(parents=True)
            (dump / 'romfs').mkdir(parents=True)
            self.assertFalse(R.own_data(dest, old, none))   # the dump is still there: rebuild from it


class KeptRomfs(unittest.TestCase):
    """A run that keeps the RomFS of the install folder needs no space for it, and it notices a lost file."""

    def test_space_counts_the_romfs_only_when_it_is_written(self):
        import tempfile
        from collections import namedtuple
        from types import SimpleNamespace
        from unittest.mock import Mock, patch
        usage = namedtuple('usage', 'total used free')
        with tempfile.TemporaryDirectory() as tmp:
            for writes in (True, False):
                with self.subTest(writes=writes):
                    ctx = SimpleNamespace(dest=Path(tmp) / 'SPR', temp=Path(tmp) / 'work', reporter=Mock(),
                                          info={'romfs_size': 20 << 30}, will_run=lambda step: writes,
                                          verify_kept=Mock())
                    free = R.DEST_NEED + R.TEMP_NEED + (1 << 30)
                    with patch.object(R.shutil, 'disk_usage', return_value=usage(0, 0, free)), \
                            patch.object(R.Check, 'host'):
                        if writes:
                            with self.assertRaises(R.InstallError) as caught:
                                R.Check().run(ctx)
                            self.assertEqual(caught.exception.id, 'dkb.space')
                        else:
                            R.Check().run(ctx)

    def test_lost_or_cut_file_is_extracted_again(self):
        import tempfile
        from types import SimpleNamespace
        with tempfile.TemporaryDirectory() as tmp:
            romfs = Path(tmp) / 'romfs'
            (romfs / 'Shader').mkdir(parents=True)
            (romfs / 'Shader' / 'a.bin').write_bytes(b'shader')
            (romfs / 'Pack.zs').write_bytes(b'pack')
            listing = R.romfs_listing(romfs)
            ctx = SimpleNamespace(dest=Path(tmp), info={'hashes': {}, 'romfs_dir': str(romfs), 'romfs_files': 2,
                                                        'romfs_listing': listing})
            current = lambda: R.Data().current(ctx, {'romfs_files': 2})
            self.assertTrue(current())
            (romfs / 'extra.txt').write_bytes(b'')   # a file the player added is no reason to replace the folder
            self.assertTrue(current())
            (romfs / 'Pack.zs').write_bytes(b'pa')
            self.assertFalse(current())
            (romfs / 'Pack.zs').unlink()
            self.assertFalse(current())


class DirectMouseLift(unittest.TestCase):
    def test_setup_requests_detection_and_warns_when_unavailable(self):
        import tempfile
        from types import SimpleNamespace
        from unittest.mock import Mock, patch

        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp) / 'SPR'
            ctx = SimpleNamespace(dest=dest, temp=Path(tmp) / 'work', reporter=Mock(),
                                  layout=SimpleNamespace(python=sys.executable, recomp=ROOT / 'recomp'),
                                  options=SimpleNamespace(jobs=2))
            header = ctx.temp / 'gen' / 'patches.h'
            mouse, tick = '#define RT_RAIDERS_PITCH_MAP 0x7002466510ull\n', 'X(1, raiderstick, "TOTK_RAIDERS_TICK", 0)\n'
            for response, warnings in ((mouse + tick, []), (tick, ['warn.spr_direct_mouse_unavailable']),
                                       (mouse, ['warn.spr_frame_limit_unavailable']),
                                       ('', ['warn.spr_direct_mouse_unavailable', 'warn.spr_frame_limit_unavailable'])):
                with self.subTest(warnings=warnings):
                    ctx.reporter.reset_mock()
                    with patch.object(R, 'plain_outputs'), patch.object(
                            R, 'run_tool', side_effect=lambda *args: header.write_text(response)) as run_tool:
                        R.Lift().run(ctx)
                    self.assertIn('--raiders-mouse', run_tool.call_args.args[2])
                    self.assertEqual([c.args[0] for c in ctx.reporter.warning.call_args_list], warnings)


class CompileDirectBridge(unittest.TestCase):
    """Compile delivers net/direct/spr-direct-bridge(.exe), checks its hash, and preserves other files in net/."""

    def _make_ctx(self, base):
        from types import SimpleNamespace
        from unittest.mock import Mock

        dest = base / 'SPR'
        temp = base / 'work'
        rt = base / 'runtime'
        dll_src = base / 'bin' / 'SDL3.dll'
        dest.mkdir(parents=True, exist_ok=True)
        temp.mkdir(parents=True, exist_ok=True)
        (rt / 'direct').mkdir(parents=True, exist_ok=True)
        (rt / 'direct' / 'player_guide.txt').write_text('direct guide\n', encoding='utf-8')
        dll_src.parent.mkdir(parents=True, exist_ok=True)
        dll_src.write_bytes(b'sdl3')
        return SimpleNamespace(
            dest=dest,
            temp=temp,
            reporter=Mock(),
            info={'version': {'display_version': '1.0.0'}, 'romfs_dir': str(dest / 'romfs')},
            options=SimpleNamespace(jobs=2),
            host={'x86_64_v3': True},
            layout=SimpleNamespace(
                python=Path(sys.executable),
                tools=ROOT / 'tools',
                runtime=rt,
                llvm=base / 'llvm',
                deps=None,
                sysroot=None,
                ninja=base / 'ninja',
                dlls=(dll_src,),
            ),
        )

    def _fake_build(self, ctx, bridge_bytes=b'direct-bridge-v1', guide_text='direct guide\n'):
        def _side_effect(_ctx, _step, _cmd):
            out = ctx.temp / 'build'
            out.mkdir(parents=True, exist_ok=True)
            (out / R.EXE_NAME).write_bytes(b'game-exe')
            (out / 'romfs-index.bin').write_bytes(b'romfs-idx')
            bridge = out / R.DIRECT_BRIDGE_REL
            bridge.parent.mkdir(parents=True, exist_ok=True)
            bridge.write_bytes(bridge_bytes)
            if guide_text is not None:
                (out / R.DIRECT_GUIDE_REL).write_text(guide_text, encoding='utf-8')
        return _side_effect

    def test_fresh_install_delivers_bridge_and_checks_hash(self):
        import tempfile
        from unittest.mock import patch

        with tempfile.TemporaryDirectory() as tmp:
            ctx = self._make_ctx(Path(tmp))
            step = R.Compile()
            with patch.object(R, 'run_tool', side_effect=self._fake_build(ctx)):
                rec = step.run(ctx)
            bridge = ctx.dest / R.DIRECT_BRIDGE_REL
            guide = ctx.dest / R.DIRECT_GUIDE_REL
            self.assertTrue(bridge.is_file())
            self.assertTrue(guide.is_file())
            self.assertEqual(rec['direct_bridge_sha256'], R.B.sha256(bridge))
            self.assertEqual(rec['direct_guide_sha256'], R.B.sha256(guide))
            self.assertTrue(step.current(ctx, rec))

            # Tampering or deleting invalidates current().
            bridge.write_bytes(b'corrupted')
            self.assertFalse(step.current(ctx, rec))
            bridge.unlink()
            self.assertFalse(step.current(ctx, rec))

    def test_update_existing_install_preserves_other_net_files(self):
        import tempfile
        from unittest.mock import patch

        with tempfile.TemporaryDirectory() as tmp:
            ctx = self._make_ctx(Path(tmp))
            # Simulate an older installation with existing Steam, EOS, and direct/local.txt files.
            steam_dll = ctx.dest / 'net' / 'steam' / 'steam_api64.dll'
            eos_cfg = ctx.dest / 'net' / 'eos' / 'eos_config.ini'
            local_txt = ctx.dest / 'net' / 'direct' / 'local.txt'
            for p, content in ((steam_dll, b'valve'), (eos_cfg, b'epic'), (local_txt, b'1.2.3.4\n')):
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(content)

            # Older spr-install.json record has no direct_bridge_sha256 -> current() must be False.
            (ctx.dest / R.EXE_NAME).write_bytes(b'game-exe')
            (ctx.dest / 'romfs-index.bin').write_bytes(b'romfs-idx')
            (ctx.dest / 'SDL3.dll').write_bytes(b'sdl3')
            old_rec = {
                'sha256': R.B.sha256(ctx.dest / R.EXE_NAME),
                'index_sha256': R.B.sha256(ctx.dest / 'romfs-index.bin'),
            }
            step = R.Compile()
            self.assertFalse(step.current(ctx, old_rec))

            with patch.object(R, 'run_tool', side_effect=self._fake_build(ctx, b'direct-bridge-v2')):
                rec = step.run(ctx)
            self.assertTrue(step.current(ctx, rec))
            self.assertEqual((ctx.dest / R.DIRECT_BRIDGE_REL).read_bytes(), b'direct-bridge-v2')
            # Untouched sibling files under net/ and net/direct/.
            self.assertEqual(steam_dll.read_bytes(), b'valve')
            self.assertEqual(eos_cfg.read_bytes(), b'epic')
            self.assertEqual(local_txt.read_bytes(), b'1.2.3.4\n')

    def test_update_older_install_without_net_folder(self):
        import tempfile
        from unittest.mock import patch

        with tempfile.TemporaryDirectory() as tmp:
            ctx = self._make_ctx(Path(tmp))
            self.assertFalse((ctx.dest / 'net').exists())
            step = R.Compile()
            with patch.object(R, 'run_tool', side_effect=self._fake_build(ctx)):
                rec = step.run(ctx)
            self.assertTrue((ctx.dest / R.DIRECT_BRIDGE_REL).is_file())
            self.assertTrue(step.current(ctx, rec))

    def test_safe_folder_rejects_non_dir_and_links(self):
        import tempfile
        from installer.runner import InstallError

        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp) / 'SPR'
            dest.mkdir()
            # A plain file at net/ or net/direct/ must be refused.
            (dest / 'net').write_bytes(b'not a dir')
            with self.assertRaises(InstallError) as cm:
                R.ensure_direct_dir(dest)
            self.assertEqual(cm.exception.id, 'spr.dest_unrelated')
            (dest / 'net').unlink()

            (dest / 'net').mkdir()
            (dest / 'net' / 'direct').write_bytes(b'not a dir')
            with self.assertRaises(InstallError) as cm:
                R.ensure_direct_dir(dest)
            self.assertEqual(cm.exception.id, 'spr.dest_unrelated')
            (dest / 'net' / 'direct').unlink()

            # A directory junction (Windows, no elevated privilege required) or symlink under net/ must be refused.
            outside = Path(tmp) / 'outside'
            outside.mkdir()
            link = dest / 'net' / 'direct'
            created = False
            if hasattr(R.os, 'name') and R.os.name == 'nt':
                import _winapi
                try:
                    _winapi.CreateJunction(str(outside), str(link))
                    created = True
                except OSError:
                    pass
            if not created:
                try:
                    link.symlink_to(outside, target_is_directory=True)
                    created = True
                except OSError:
                    pass
            self.assertTrue(created, 'could not create a junction or symlink to test path_link guard')
            with self.assertRaises(InstallError) as cm:
                R.ensure_direct_dir(dest)
            self.assertEqual(cm.exception.id, 'dkb.path_link')


class CompileDirectBridge(unittest.TestCase):
    """Compile delivers net/direct/spr-direct-bridge(.exe), checks its hash, and preserves other files in net/."""

    def _make_ctx(self, base):
        from types import SimpleNamespace
        from unittest.mock import Mock

        dest = base / 'SPR'
        temp = base / 'work'
        rt = base / 'runtime'
        dll_src = base / 'bin' / 'SDL3.dll'
        dest.mkdir(parents=True, exist_ok=True)
        temp.mkdir(parents=True, exist_ok=True)
        (rt / 'direct').mkdir(parents=True, exist_ok=True)
        (rt / 'direct' / 'player_guide.txt').write_text('direct guide\n', encoding='utf-8')
        dll_src.parent.mkdir(parents=True, exist_ok=True)
        dll_src.write_bytes(b'sdl3')
        return SimpleNamespace(
            dest=dest,
            temp=temp,
            reporter=Mock(),
            info={'version': {'display_version': '1.0.0'}, 'romfs_dir': str(dest / 'romfs')},
            options=SimpleNamespace(jobs=2),
            host={'x86_64_v3': True},
            layout=SimpleNamespace(
                python=Path(sys.executable),
                tools=ROOT / 'tools',
                runtime=rt,
                llvm=base / 'llvm',
                deps=None,
                sysroot=None,
                ninja=base / 'ninja',
                dlls=(dll_src,),
            ),
        )

    def _fake_build(self, ctx, bridge_bytes=b'direct-bridge-v1', guide_text='direct guide\n'):
        def _side_effect(_ctx, _step, _cmd):
            out = ctx.temp / 'build'
            out.mkdir(parents=True, exist_ok=True)
            (out / R.EXE_NAME).write_bytes(b'game-exe')
            (out / 'romfs-index.bin').write_bytes(b'romfs-idx')
            bridge = out / R.DIRECT_BRIDGE_REL
            bridge.parent.mkdir(parents=True, exist_ok=True)
            bridge.write_bytes(bridge_bytes)
            if guide_text is not None:
                (out / R.DIRECT_GUIDE_REL).write_text(guide_text, encoding='utf-8')
        return _side_effect

    def test_fresh_install_delivers_bridge_and_checks_hash(self):
        import tempfile
        from unittest.mock import patch

        with tempfile.TemporaryDirectory() as tmp:
            ctx = self._make_ctx(Path(tmp))
            step = R.Compile()
            with patch.object(R, 'run_tool', side_effect=self._fake_build(ctx)):
                rec = step.run(ctx)
            bridge = ctx.dest / R.DIRECT_BRIDGE_REL
            guide = ctx.dest / R.DIRECT_GUIDE_REL
            self.assertTrue(bridge.is_file())
            self.assertTrue(guide.is_file())
            self.assertEqual(rec['direct_bridge_sha256'], R.B.sha256(bridge))
            self.assertEqual(rec['direct_guide_sha256'], R.B.sha256(guide))
            self.assertTrue(step.current(ctx, rec))

            # Tampering or deleting invalidates current().
            bridge.write_bytes(b'corrupted')
            self.assertFalse(step.current(ctx, rec))
            bridge.unlink()
            self.assertFalse(step.current(ctx, rec))

    def test_update_existing_install_preserves_other_net_files(self):
        import tempfile
        from unittest.mock import patch

        with tempfile.TemporaryDirectory() as tmp:
            ctx = self._make_ctx(Path(tmp))
            # Simulate an older installation with existing Steam, EOS, and direct/local.txt files.
            steam_dll = ctx.dest / 'net' / 'steam' / 'steam_api64.dll'
            eos_cfg = ctx.dest / 'net' / 'eos' / 'eos_config.ini'
            local_txt = ctx.dest / 'net' / 'direct' / 'local.txt'
            for p, content in ((steam_dll, b'valve'), (eos_cfg, b'epic'), (local_txt, b'1.2.3.4\n')):
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(content)

            # Older spr-install.json record has no direct_bridge_sha256 -> current() must be False.
            (ctx.dest / R.EXE_NAME).write_bytes(b'game-exe')
            (ctx.dest / 'romfs-index.bin').write_bytes(b'romfs-idx')
            (ctx.dest / 'SDL3.dll').write_bytes(b'sdl3')
            old_rec = {
                'sha256': R.B.sha256(ctx.dest / R.EXE_NAME),
                'index_sha256': R.B.sha256(ctx.dest / 'romfs-index.bin'),
            }
            step = R.Compile()
            self.assertFalse(step.current(ctx, old_rec))

            with patch.object(R, 'run_tool', side_effect=self._fake_build(ctx, b'direct-bridge-v2')):
                rec = step.run(ctx)
            self.assertTrue(step.current(ctx, rec))
            self.assertEqual((ctx.dest / R.DIRECT_BRIDGE_REL).read_bytes(), b'direct-bridge-v2')
            # Untouched sibling files under net/ and net/direct/.
            self.assertEqual(steam_dll.read_bytes(), b'valve')
            self.assertEqual(eos_cfg.read_bytes(), b'epic')
            self.assertEqual(local_txt.read_bytes(), b'1.2.3.4\n')

    def test_update_older_install_without_net_folder(self):
        import tempfile
        from unittest.mock import patch

        with tempfile.TemporaryDirectory() as tmp:
            ctx = self._make_ctx(Path(tmp))
            self.assertFalse((ctx.dest / 'net').exists())
            step = R.Compile()
            with patch.object(R, 'run_tool', side_effect=self._fake_build(ctx)):
                rec = step.run(ctx)
            self.assertTrue((ctx.dest / R.DIRECT_BRIDGE_REL).is_file())
            self.assertTrue(step.current(ctx, rec))

    def test_safe_folder_rejects_non_dir_and_links(self):
        import tempfile
        from installer.runner import InstallError

        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp) / 'SPR'
            dest.mkdir()
            # A plain file at net/ or net/direct/ must be refused.
            (dest / 'net').write_bytes(b'not a dir')
            with self.assertRaises(InstallError) as cm:
                R.ensure_direct_dir(dest)
            self.assertEqual(cm.exception.id, 'spr.dest_unrelated')
            (dest / 'net').unlink()

            (dest / 'net').mkdir()
            (dest / 'net' / 'direct').write_bytes(b'not a dir')
            with self.assertRaises(InstallError) as cm:
                R.ensure_direct_dir(dest)
            self.assertEqual(cm.exception.id, 'spr.dest_unrelated')
            (dest / 'net' / 'direct').unlink()

            # A directory junction (Windows, no elevated privilege required) or symlink under net/ must be refused.
            outside = Path(tmp) / 'outside'
            outside.mkdir()
            link = dest / 'net' / 'direct'
            created = False
            if hasattr(R.os, 'name') and R.os.name == 'nt':
                import _winapi
                try:
                    _winapi.CreateJunction(str(outside), str(link))
                    created = True
                except OSError:
                    pass
            if not created:
                try:
                    link.symlink_to(outside, target_is_directory=True)
                    created = True
                except OSError:
                    pass
            self.assertTrue(created, 'could not create a junction or symlink to test path_link guard')
            with self.assertRaises(InstallError) as cm:
                R.ensure_direct_dir(dest)
            self.assertEqual(cm.exception.id, 'dkb.path_link')


if __name__ == '__main__':
    unittest.main()
