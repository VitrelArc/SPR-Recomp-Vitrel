"""The network of LAN Play (runtime/platform/lan.c), its game functions (runtime/ov_lan.c), the local Steam mock
(runtime/platform/lan_router.c), and the programs' side of the bridges for Steam, Epic and direct connections
(runtime/platform/bridge_client.c), without game files. Stays inside this machine and its home network.

    python tests/lan_test.py --cc <clang>
    python tests/lan_test.py --cc <clang> --steam-loopback --steam-bridge --eos-bridge --direct-bridge
    python tests/lan_test.py --cc <clang> --direct-real   # the direct connection with the real helper, runtime/direct
    python tests/lan_test.py --cc <clang> --direct-bridge --base <commit>   # also builds that commit's bridge client

--opt and --out let several parts run at the same time, each in a folder of its own.
"""
import argparse
import hashlib
import io
import os
import secrets
import shlex
import shutil
import socket
import subprocess
import sys
import tarfile
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RT = ROOT / 'runtime'
WIN = sys.platform == 'win32'


def loopback_pair():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as a, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as b:
        a.bind(('127.0.0.1', 0))
        b.bind(('127.0.0.1', 0))
        return f'{a.getsockname()[1]},{b.getsockname()[1]}'


def loopback(exe):
    ports = loopback_pair()
    lobby = 'local-test'
    host = subprocess.Popen([str(exe), 'host', lobby, ports])
    try:
        subprocess.run([str(exe), 'join', lobby, ports], check=True, timeout=25)
        rc = host.wait(timeout=25)
        if rc:
            raise subprocess.CalledProcessError(rc, host.args)
    finally:
        if host.poll() is None:
            host.terminate()
            host.wait(timeout=5)


def bridge_pair(exe, helper, policy='friends', access='friend', fault='none', denied=False):
    ports = loopback_pair()
    token = secrets.token_hex(16)
    base = {
        **os.environ,
        'SPR_TEST_PORTS': ports,
        'SPR_TEST_ROOM': token,
        'SPR_TEST_POLICY': policy,
        'SPR_TEST_ACCESS': access,
    }
    host_env = {**base, 'SPR_TEST_ROLE': 'host', 'SPR_TEST_FAULT': 'none'}
    join_env = {**base, 'SPR_TEST_ROLE': 'join', 'SPR_TEST_FAULT': fault}

    if fault.startswith('search_'):
        subprocess.run([str(exe), str(helper), 'search'], env=join_env, check=True, timeout=15)
        return
    remove = fault == 'remove'   # the host removes the friend
    if remove:
        join_env['SPR_TEST_FAULT'] = 'none'
    normal = (fault == 'none' and not denied) or remove
    host_mode = 'remove' if remove else 'pair' if normal else 'hold'
    join_mode = 'remove' if remove else 'denied' if denied else 'shutdown' if fault == 'hang' else 'fault' if fault != 'none' else 'pair'

    host = subprocess.Popen([str(exe), str(helper), host_mode], env=host_env)
    try:
        if policy == 'auto':   # the first player looks for a friend's room before opening one (12 s, less with SB_TIME_DIV)
            time.sleep(2)
        subprocess.run([str(exe), str(helper), join_mode], env=join_env, check=True, timeout=25)
        if normal:
            rc = host.wait(timeout=20)
            if rc:
                raise subprocess.CalledProcessError(rc, host.args)
        else:
            # Verify the host stayed healthy and did not crash while handling the denied/faulty peer.
            if host.poll() is not None:
                raise AssertionError(f'host exited early with code {host.returncode} during fault={fault} denied={denied}')
    finally:
        if host.poll() is None:
            host.terminate()
            host.wait(timeout=5)


def eos_pair(exe, helper, fault='none', code='K7M9P4X2QRTB', denied=False, host_fault='none', cwd=None):
    ports = loopback_pair()
    token = secrets.token_hex(16)
    base = {
        **os.environ,
        'SPR_TEST_PORTS': ports,
        'SPR_TEST_ROOM': token,
        'SPR_TEST_CODE': code,
    }
    host_env = {**base, 'SPR_TEST_ROLE': 'host', 'SPR_TEST_FAULT': host_fault}
    join_env = {**base, 'SPR_TEST_ROLE': 'join', 'SPR_TEST_FAULT': fault}

    # Host-side startup protocol faults run a single host process and expect denied.
    if host_fault in ('bad_config', 'no_eos', 'no_relay', 'code_before_hello',
                      'state_before_code', 'bad_code_char', 'bad_code_len', 'dup_code'):
        subprocess.run([str(exe), str(helper), 'denied'], env=host_env, cwd=cwd, check=True, timeout=25)
        return

    normal = fault == 'none' and not denied
    host_mode = 'pair' if normal else 'hold'
    join_mode = 'denied' if denied else 'shutdown' if fault == 'hang' else 'fault' if fault != 'none' else 'pair'

    host = subprocess.Popen([str(exe), str(helper), host_mode], env=host_env, cwd=cwd)
    try:
        subprocess.run([str(exe), str(helper), join_mode], env=join_env, cwd=cwd, check=True, timeout=25)
        if normal:
            rc = host.wait(timeout=20)
            if rc:
                raise subprocess.CalledProcessError(rc, host.args)
        else:
            if host.poll() is not None:
                raise AssertionError(
                    f'EOS host exited early with code {host.returncode} during fault={fault} denied={denied}'
                )
    finally:
        if host.poll() is None:
            host.terminate()
            host.wait(timeout=5)


HELPER = "the direct connection's helper program "
NONSENSE = HELPER + 'sent invalid data'
NO_ANSWER = ('no answer: the room is not open, the port is not forwarded, the address is wrong or the invitation is old')
DIRECT_ERRORS = {   # direct_proto.h SPRD_ERR_* and some of steam_bridge_proto.h: what the player reads
    1: HELPER + 'is of another version than this game',
    10: HELPER + 'did not understand this game',
    11: HELPER + 'reported a problem',
    32: 'another program uses this port, or the game already hosts a room on this computer',
    33: "the network could not be used, a firewall may block the game's helper program",
    34: 'the invitation is damaged or names an address that is not allowed',
    35: NO_ANSWER,
    36: 'the host said no or did not answer in time',
    37: 'the room is full',
    38: 'the host removed you from the room',
    39: 'the connection to the host broke',
    40: 'the helper program could not lock itself down and did not go online, security software may be the reason',
    99: HELPER + 'reported a problem',
}
DIRECT_HOST_FAULTS = {
    'none': 'up', 'knock_end': 'up', 'full_unasked': 'up', 'old': 'up', 'invite_unasked': 'up', 'invite_full': 'up',
    'invite_never': 'up', 'invite_other': 'up', 'invite_refused': 'up', 'refused_unasked': 'up',
    **dict.fromkeys(('knock_pair', 'knock_many', 'knock_self', 'knock_code', 'knock_zero', 'status_role', 'status_unknown',
                     'wrong_way', 'short', 'no_such_type', 'room_code', 'hello_twice', 'malformed', 'oversize', 'epoch_back',
                     'epoch_zero', 'friends_mode', 'owner_moved', 'uninvited',
                     'moved', 'version', 'invite_damaged', 'gone', 'die', 'late:33', 'late:39'), 'broken'),
    **dict.fromkeys(('knock_early', 'status_first', 'search', 'host_mode', 'host_place'), NONSENSE),
    'silent': 'the room could not be opened in time',
    'silent_hello': HELPER + 'does not answer', 'hang': 'up',
}
DIRECT_FRIEND_FAULTS = {
    'none': NO_ANSWER, 'silent': 'the host did not let you in in time',
    **dict.fromkeys(('knock_to_friend', 'end_to_friend', 'old_to_friend', 'refused_to_friend', 'code_too_big', 'invite_to_friend',
                     'status_first', 'search', 'friend_mode', 'friend_place'), NONSENSE),
}


def free_port():
    while True:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.bind(('127.0.0.1', 0))
            port = s.getsockname()[1]
        if port not in (35000, 49152):
            return port


def direct_env(**more):
    env = {k: v for k, v in os.environ.items() if not k.startswith(('SPR_TEST_', 'TOTK_', 'DKB_'))}
    return {**env, 'SPR_TEST_GIVE_UP_MS': '1500', **{k: str(v) for k, v in more.items()}}


def run_direct(cmd, env):
    done = subprocess.run([str(c) for c in cmd], env=env, capture_output=True, text=True, timeout=120)
    if done.returncode:
        raise AssertionError(f'{cmd[1:]} exited with {done.returncode}\n{done.stdout}{done.stderr}')


def side_by_side(jobs, workers):
    """Runs them all, then reports every failure."""
    with ThreadPoolExecutor(workers) as pool:
        errors = [e for e in (job.exception() for job in [pool.submit(j) for j in jobs]) if e]
    if errors:
        raise AssertionError('\n'.join(map(str, errors)))


def direct_scene(exe, helper, scene, friends=1, **more):
    """A host and its friends, each with its own helper. The invitations and the code go through files."""
    with tempfile.TemporaryDirectory(prefix=f'direct-{scene}-', dir=exe.parent) as tmp:
        env = direct_env(SPR_TEST_PORT=free_port(), SPR_TEST_INVITE=Path(tmp) / 'invite', **more)
        if scene == 'block':
            env['SPR_TEST_BLOCK'] = str(Path(tmp) / 'block')
        copies = []   # each player has a folder of its own, with its own net/direct/local.txt
        for i in range(friends + 1):
            (Path(tmp) / str(i)).mkdir()
            copies.append(shutil.copy2(exe, Path(tmp) / str(i)))
        cmds = [[copies[0], 'host', helper, scene]] + [[copies[i + 1], 'join', helper, scene, i] for i in range(friends)]
        side_by_side([lambda c=c: run_direct(c, env) for c in cmds], len(cmds))


def first_start(*programs):   # a virus scanner can hold a new program for seconds then, which no time limit should meet
    for program in programs:
        subprocess.run([str(program)], stdin=subprocess.DEVNULL, capture_output=True, timeout=120)


def local_files(exe):
    """What the game takes from net/direct/local.txt: all of a file it wrote, or nothing."""
    good = b'address = 1.2.3.4\nwarning = accepted\n'
    cases = {'good': (good, 1, 1), 'crlf': (good.replace(b'\n', b'\r\n'), 1, 1), 'zero': (good + b'\0', 0, 0), 'empty': (b'', 0, 0),
             'most': (good + b'.' * (4096 - len(good)), 1, 1), 'long': (good + b'.' * (4097 - len(good)), 0, 0),
             'home': (b'address = 192.168.1.2\n', 0, 2), 'wrong': (b'address = 127.0.0.1\nwarning = no\n', 0, 0),
             'net': (good, 0, 0), 'direct': (good, 0, 0)}   # the last two: this folder is a link to another place
    for name, (data, warned, kind) in cases.items():
        with tempfile.TemporaryDirectory(prefix=f'direct-local-{name}-', dir=exe.parent) as tmp:
            game, real = Path(tmp) / 'game', Path(tmp) / 'real'
            for folder in (game, real):
                folder.mkdir()
            if name in ('net', 'direct'):
                target = real if name == 'net' else real / 'inner'
                (target / 'direct' if name == 'net' else target).mkdir()
                link = game / 'net' if name == 'net' else game / 'net/direct'
                link.parent.mkdir(exist_ok=True)
                if WIN:
                    import _winapi
                    _winapi.CreateJunction(str(target), str(link))
                else:
                    link.symlink_to(target, target_is_directory=True)
            else:
                (game / 'net/direct').mkdir(parents=True)
            (game / 'net/direct/local.txt').write_bytes(data)
            try:
                run_direct([shutil.copy2(exe, game), 'local', warned, kind], direct_env())
            finally:
                if name in ('net', 'direct'):
                    os.rmdir(link) if WIN else link.unlink()
    print(f'direct connection: {len(cases)} files with a player\'s address passed')


def direct_real(cc, opt, out, plat_objs, plat_libs):
    """The game's side with the real helper (runtime/direct) on 127.0.0.1, which only a DIRECT_TEST build accepts, and
    with the time limits of the game."""
    out = out / f'real{opt}'
    out.mkdir(exist_ok=True)
    suffix = '.exe' if WIN else ''
    helper, exe = out / ('spr-direct-bridge' + suffix), out / ('direct_bridge_test' + suffix)
    sources = [p for p in sorted((RT / 'direct').glob('*.c')) if not p.stem.endswith('_linux' if WIN else '_win')]
    system = ['-D_WIN32_WINNT=0x0A00', '-static'] if WIN else ['-pthread']
    subprocess.run([
        cc, '-std=c11', opt, '-Wall', '-Wextra', '-DDIRECT_TEST', *system, '-I', str(RT / 'direct'), '-I', str(RT / 'platform'),
        '-I', str(RT / 'third_party/monocypher'), *map(str, sources), str(RT / 'third_party/monocypher/monocypher.c'),
        *(['-lws2_32', '-lbcrypt', '-ladvapi32'] if WIN else []), '-o', str(helper),
    ], check=True)
    subprocess.run([
        cc, '-std=gnu11', opt, '-march=x86-64-v3', '-Wall', '-Wextra', '-Werror', '-DDIRECT_TEST', '-I', str(RT),
        str(ROOT / 'tests/direct_bridge_test.c'), *(str(RT / f'{n}.c') for n in (
            'platform/lan', 'platform/lan_router', 'platform/bridge_client', 'platform/lan_direct_bridge', 'net_install', 'sha256')),
        *plat_objs, *plat_libs, '-o', str(exe),
    ], check=True)
    first_start(exe, helper)

    def port_used():
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.bind(('127.0.0.1', 0))   # where the test build of the helper opens its port
            run_direct([exe, 'alone', helper, 'none', DIRECT_ERRORS[32]], direct_env(SPR_TEST_PORT=s.getsockname()[1]))

    scenes = ['answer', 'open', 'live', 'refuse', 'friend_cancels', 'removed', 'old', 'four']
    jobs = [lambda s=s: direct_scene(exe, helper, s, 4 if s == 'four' else 1) for s in scenes]
    jobs += [port_used, lambda: run_direct([exe, 'alone', helper, 'none', 'up'], direct_env(SPR_TEST_PORT=free_port()))]
    side_by_side(jobs, 2)
    print(f'direct connection with the real helper: {", ".join(scenes)}, port used, alone passed')


def direct_bridge(exe, helper, link_test):
    out = exe.parent
    first_start(exe, helper, link_test)

    def alone(fault, expected, helper=helper, exe=exe, **more):
        env = direct_env(**{'SPR_TEST_PORT': free_port(), 'SPR_TEST_FAULT': fault, **more})
        with tempfile.TemporaryDirectory(prefix='direct-alone-', dir=out) as tmp:
            run_direct([exe if helper == '-' else shutil.copy2(exe, tmp), 'alone', helper, fault, expected], env)

    def own_folder(mode):   # what it keeps in net/direct/ is its own
        with tempfile.TemporaryDirectory(prefix=f'direct-{mode}-', dir=exe.parent) as tmp:
            copy = Path(tmp) / exe.name
            shutil.copy2(exe, copy)
            if mode == 'link':
                run_direct([shutil.copy2(link_test, tmp), helper], direct_env(SPR_TEST_PORT=free_port(), SPR_TEST_FAULT='wait'))
            elif mode == 'installed':
                (Path(tmp) / 'net/direct').mkdir(parents=True)
                shutil.copy2(helper, Path(tmp) / 'net/direct' / ('spr-direct-bridge' + exe.suffix))
                alone('none', 'up', helper='-', exe=copy)
            else:
                run_direct([copy, mode, helper], direct_env(SPR_TEST_PORT=free_port()))
                if mode == 'warning':
                    run_direct([copy, 'restart', helper], direct_env(SPR_TEST_PORT=free_port()))

    def port_used():
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.bind(('127.0.0.1', 0))
            alone('none', DIRECT_ERRORS[32], SPR_TEST_PORT=s.getsockname()[1])

    jobs = [lambda m=m: own_folder(m) for m in ('guards', 'warning', 'installed', 'link')] + [port_used]
    jobs += [lambda f=f, e=e: alone(f, e) for f, e in DIRECT_HOST_FAULTS.items()]
    jobs += [lambda f=f, e=e: alone(f, e, SPR_TEST_JOIN=1) for f, e in DIRECT_FRIEND_FAULTS.items()]
    jobs += [lambda c=c, e=e: alone(f'error:{c}', e) for c, e in DIRECT_ERRORS.items()]
    jobs += [lambda c=c, e=e: alone(f'error:{c}', e, SPR_TEST_JOIN=1) for c, e in DIRECT_ERRORS.items()]
    side_by_side(jobs, 4)
    local_files(exe)
    print(f'direct connection: {len(jobs)} cases with one player passed')
    scenes = ['answer', 'open', 'live', 'refuse', 'timeout', 'friend_cancels', 'removed', 'old', 'block', 'four']
    side_by_side([lambda s=s: direct_scene(exe, helper, s, 4 if s == 'four' else 1,
                                           SPR_TEST_KNOCK_MS=1500 if s == 'timeout' else 60000) for s in scenes], 2)
    print(f'direct connection: {", ".join(scenes)} passed')


def cxx_for(cc):
    p = Path(cc)
    stem = p.stem
    if stem.endswith('++'):
        return cc
    if 'clang' in stem:
        return str(p.with_name(stem.replace('clang', 'clang++', 1) + p.suffix))
    if 'gcc' in stem:
        return str(p.with_name(stem.replace('gcc', 'g++', 1) + p.suffix))
    return 'clang++'


def menu_page(cc, opt, out, helper, plat_objs, plat_libs):
    """The Network tab without a window (net_page_test.cpp), its pictures in <out>/menu-*/."""
    cxx = cxx_for(cc)
    build = out / f'menu{opt}'
    build.mkdir(exist_ok=True)
    flags = [opt, '-march=x86-64-v3', '-Wall', '-I', str(RT), '-I', str(RT / 'third_party/imgui')]
    renamed = ['-Dmenu_text=test_menu_text', '-Dplat_clipboard_set_private=test_clip_set', '-Dplat_clipboard_get=test_clip_get']
    sources = [(RT / f'third_party/imgui/{n}.cpp', ['-w']) for n in ('imgui', 'imgui_draw', 'imgui_tables', 'imgui_widgets')]
    sources += [(RT / f'{n}.c', []) for n in (
        'platform/lan', 'platform/lan_router', 'platform/bridge_client', 'platform/lan_direct_bridge', 'platform/lan_eos_bridge',
        'platform/lan_steam_bridge', 'net_install', 'sha256', 'cfg', 'ui_text')]
    page = ['-DNET_PAGE_TEST', '-Ddirect_bridge_view=test_view', '-Ddirect_bridge_let_in=test_let_in', '-Dplat_now_ns=test_now_ns',
            '-Dsteam_bridge_asking=test_steam_asking', '-Dsteam_bridge_answer=test_steam_answer',
            '-Deos_bridge_asking=test_eos_asking', '-Deos_bridge_answer=test_eos_answer', '-Deos_bridge_active_code=test_code',
            '-Dsteam_bridge_players=test_steam_players', '-Dsteam_bridge_remove=test_steam_remove',
            '-Dbridge_was_removed=test_was_removed']
    sources += [(RT / 'ui/net_page.cpp', renamed + page), (RT / 'ui/option_rows.cpp', renamed)]
    sources += [(ROOT / 'tests/net_page_test.cpp', ['-Wextra', '-Werror'])]

    def compile_one(job):
        src, more = job
        obj = build / (src.name + '.o')
        lang = [cxx, '-std=c++20'] if src.suffix == '.cpp' else [cc, '-std=gnu11']
        subprocess.run([*lang, *flags, *more, '-c', str(src), '-o', str(obj)], check=True)
        return str(obj)

    with ThreadPoolExecutor(5) as pool:
        objs = list(pool.map(compile_one, sources))
    exe = build / ('net_page_test' + ('.exe' if WIN else ''))
    subprocess.run([cxx, *objs, *plat_objs, *plat_libs, '-o', str(exe)], check=True)

    def one(part):
        folder = out / f'menu-{part}'
        shutil.rmtree(folder, ignore_errors=True)
        folder.mkdir()
        shutil.copy2(exe, folder)   # it keeps its settings beside itself
        (folder / 'dkb.ini').write_text('direct_bridge = C:/somewhere/else.exe\n', encoding='utf-8')
        env = direct_env(SPR_TEST_FAULT=part, SPR_TEST_PORT=free_port(), TOTK_DIRECT_BRIDGE=helper)
        run_direct([folder / exe.name, helper, folder, RT / 'ui/fonts/Roboto-Medium.ttf'], env)

    side_by_side([lambda p=p: one(p) for p in ('visitor', 'wait', 'invite_refused', 'invite_slow', 'gone')], 5)
    print(f'direct connection in the menu passed, pictures in {out / "menu-*"}')


# What the game wrote to the helpers for Steam and Epic before bridge_client.c learned the frames of the direct connection,
# in the scenes of bridge_record_test.c, with today's SPRB_VERSION. A change here changes what the released helpers get.
RECORDED = {
    ('steam', 'invite'): 'a834185ed0929ab05099d3944febdc35a6b8a60f70665921d7ae0750747b67be',
    ('steam', 'friends'): '845293928253793535be466ae2c4a8a2d4e9440bdb03d745817e828b28f58764',
    ('steam', 'join'): '0a9de7237a986c2fd22efb87cbd8edf6635dbee05323ed805deed5b9c6e089e4',
    ('eos', 'host'): '1bfbde10fe85ee0bb77d0da66c9f8e29c7c945eb88a9831bc304827b6f6db738',
    ('eos', 'join'): 'bc6e9d63e4fb13f39a8f740c6fc87906654dfd494d7ccffb52aaa95183eb85f0',
}


def record(exe):
    def one(transport, lobby):
        path = exe.with_name(f'{exe.stem}-{transport}-{lobby}.bin')
        env = direct_env(SPR_TEST_RECORD=path)
        if lobby == 'host':
            env['SPR_TEST_CODE'] = '1'
        run_direct([exe, exe, transport, lobby], env)
        return path.read_bytes()

    with ThreadPoolExecutor(5) as pool:
        return dict(zip(RECORDED, pool.map(lambda k: one(*k), RECORDED)))


def build_recorder(cc, opt, runtime, out, plat_libs):
    names = ['platform/win32' if WIN else 'platform/linux', 'platform/common', 'platform/lan', 'platform/lan_router',
             'platform/bridge_client', 'platform/lan_steam_bridge', 'platform/lan_eos_bridge', 'platform/lan_direct_bridge',
             'net_install', 'sha256']
    sources = [runtime / f'{n}.c' for n in names if (runtime / f'{n}.c').is_file()]
    subprocess.run([
        cc, '-std=gnu11', opt, '-march=x86-64-v3', '-Wall', '-DNET_INSTALL_UNPINNED', '-I', str(runtime),
        str(ROOT / 'tests/bridge_record_test.c'), *map(str, sources), *plat_libs, '-o', str(out),
    ], check=True)


def bridge_frames(cc, opt, out, plat_libs, base):
    """The frames for Steam and Epic are those they always were."""
    suffix = '.exe' if WIN else ''
    new = out / ('bridge_record' + suffix)
    build_recorder(cc, opt, RT, new, plat_libs)
    got = record(new)
    for key, data in got.items():
        if hashlib.sha256(data).hexdigest() != RECORDED[key]:
            raise AssertionError(f'{key}: the game writes other frames than before, {len(data)} bytes')
    if base:
        tree = out / 'base'
        shutil.rmtree(tree, ignore_errors=True)
        tree.mkdir()
        tar = subprocess.run(['git', 'archive', '--format=tar', base, 'runtime'], cwd=ROOT, check=True, capture_output=True).stdout
        with tarfile.open(fileobj=io.BytesIO(tar)) as t:
            t.extractall(tree, filter='data')
        old = out / ('bridge_record_base' + suffix)
        build_recorder(cc, opt, tree / 'runtime', old, plat_libs)
        if record(old) != got:
            raise AssertionError(f'the game writes other frames than at {base}')
    print(f'frames for Steam and Epic: {sum(map(len, got.values()))} bytes in {len(got)} scenes, as before'
          + (f' and as {base} writes them' if base else ''))


def platform_sources():
    common = [str(RT / 'platform/common.c')]
    if WIN:
        return (
            [str(RT / 'platform/win32.c'), *common],
            ['-lbcrypt', '-lpdh', '-lpsapi', '-lrstrtmgr', '-lshell32', '-lwinmm', '-luser32', '-lgdi32'],
        )
    sdl = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'sdl3'], text=True)
    return ([str(RT / 'platform/linux.c'), *common], [*shlex.split(sdl), '-ldl', '-pthread'])


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--cc', required=True)
    ap.add_argument('--steam-loopback', action='store_true')
    ap.add_argument('--steam-bridge', action='store_true')
    ap.add_argument('--eos-bridge', action='store_true')
    ap.add_argument('--direct-bridge', action='store_true')
    ap.add_argument('--direct-real', action='store_true', help='the scenes of --direct-bridge with the real helper')
    ap.add_argument('--base', help='with --direct-bridge: a commit whose bridge_client.c must write the same frames')
    ap.add_argument('--opt', choices=('O0', 'O2'), help='only this optimization level (default: both)')
    ap.add_argument('--out', type=Path, default=ROOT / 'build/tests/lan', help='where the test programs go')
    args = ap.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    if WIN:
        cc_dir = str(Path(args.cc).resolve().parent)
        if cc_dir not in os.environ.get('PATH', '').split(os.pathsep):
            os.environ['PATH'] = cc_dir + os.pathsep + os.environ.get('PATH', '')
    plat_srcs, plat_libs = platform_sources()
    suffix = '.exe' if WIN else ''
    for opt in ('-O0', '-O2') if not args.opt else (f'-{args.opt}',):
        # Compile upstream platform/*.c with -Wall (matching build_game.py), while keeping -Wextra -Werror on LAN code.
        plat_objs = []
        for src in plat_srcs:
            obj = out / f'{Path(src).stem}_{opt.lstrip("-")}.o'
            subprocess.run([
                args.cc, '-std=gnu11', opt, '-march=x86-64-v3', '-Wall',
                '-I', str(RT), '-c', src, '-o', str(obj),
            ], check=True)
            plat_objs.append(str(obj))

        # Link the real router translation unit in both default and opt-in builds.
        for enabled in (False, True):
            name = 'registry_mock' if enabled else 'registry_default'
            exe = out / (name + suffix)
            defines = ['-DOV_LAN_REGISTRY_TEST=1']
            if enabled:
                defines.append('-DSPR_STEAM_MOCK=1')
            subprocess.run([
                args.cc, '-std=gnu11', opt, '-march=x86-64-v3', '-Wall', '-Wextra', '-Werror',
                *defines, '-I', str(RT),
                str(ROOT / 'tests/ov_lan_test.c'),
                str(RT / 'platform/lan.c'),
                str(RT / 'platform/lan_router.c'),
                *plat_objs, *plat_libs, '-o', str(exe),
            ], check=True)
            subprocess.run([str(exe)], check=True, timeout=15)

        exe = out / ('raiders_net_test' + suffix)
        stub = out / 'generated'   # the real layout.h comes from the code generator; the test sets the address itself
        stub.mkdir(exist_ok=True)
        (stub / 'layout.h').write_text('', encoding='utf-8')
        subprocess.run([
            args.cc, '-std=gnu11', opt, '-march=x86-64-v3', '-Wall', '-Wextra', '-Werror',
            '-I', str(RT), '-I', str(stub), str(ROOT / 'tests/raiders_net_test.c'), '-o', str(exe),
        ], check=True)
        subprocess.run([str(exe)], check=True, timeout=15)

        exe = out / ('log_clean_test' + suffix)   # what goes out of a log before it is shared
        subprocess.run([
            args.cc, '-std=gnu11', opt, '-Wall', '-Wextra', '-Werror', '-I', str(RT),
            str(ROOT / 'tests/log_clean_test.c'), str(RT / 'log_clean.c'), '-o', str(exe),
        ], check=True)
        subprocess.run([str(exe)], check=True, timeout=15)

        for test in ('ov_lan_test', 'lan_test', 'steam_mock_test'):
            exe = out / (test + suffix)
            cmd = [
                args.cc, '-std=gnu11', opt, '-march=x86-64-v3', '-Wall', '-Wextra', '-Werror',
                '-I', str(RT), str(ROOT / f'tests/{test}.c'), str(RT / 'platform/lan.c'),
            ]
            if test == 'steam_mock_test':
                cmd.extend([*plat_objs, *plat_libs])
            cmd.extend(['-o', str(exe)])
            subprocess.run(cmd, check=True)
            subprocess.run([str(exe)], check=True, timeout=45)
            if test == 'steam_mock_test':
                subprocess.run([str(exe), 'wedged'], check=True, timeout=15)
                if args.steam_loopback:
                    loopback(exe)
        if args.steam_bridge:
            helper = (out / ('mock_steam_bridge' + suffix)).resolve()
            bridge = out / ('steam_bridge_test' + suffix)
            strict = [args.cc, '-std=gnu11', opt, '-march=x86-64-v3', '-Wall', '-Wextra', '-Werror', '-I', str(RT)]
            subprocess.run([
                *strict, str(ROOT / 'tests/mock_steam_bridge.c'),
                *(['-lws2_32'] if WIN else ['-pthread']), '-o', str(helper),
            ], check=True)
            subprocess.run([
                *strict, '-DSB_TIME_DIV=20',
                str(ROOT / 'tests/steam_bridge_test.c'),
                str(RT / 'platform/lan.c'),
                str(RT / 'platform/lan_router.c'),
                str(RT / 'platform/bridge_client.c'),
                str(RT / 'platform/lan_steam_bridge.c'),
                str(RT / 'net_install.c'),
                str(RT / 'sha256.c'),
                *plat_objs, *plat_libs, '-o', str(bridge),
            ], check=True)
            # The real helper's search for a friend's room, against a stand-in for Valve's SDK.
            headers = out / 'fake_sdk/steam'
            headers.mkdir(parents=True, exist_ok=True)
            for name in ('steam_api.h', 'isteamnetworkingmessages.h', 'isteamnetworkingutils.h'):
                (headers / name).write_text(f'#include "{(ROOT / "tests/fake_steam.h").as_posix()}"\n', encoding='utf-8')
            search = out / ('steam_search_test' + suffix)
            subprocess.run([
                args.cc, '-x', 'c++', '-std=c++17', opt, '-Wall', '-Wextra', '-Werror', '-I', str(headers.parent),
                '-I', str(RT / 'platform'), str(ROOT / 'tests/steam_search_test.cpp'),
                *(['-lwinmm'] if WIN else ['-pthread']), '-lc++' if sys.platform == 'darwin' else '-lstdc++', '-o', str(search),
            ], check=True)
            subprocess.run([str(search)], check=True, timeout=30)
            shutil.rmtree(out / 'net', ignore_errors=True)
            subprocess.run([str(bridge), 'guards'], check=True, timeout=15)
            bridge_pair(bridge, helper, 'friends', 'friend')
            bridge_pair(bridge, helper, 'auto', 'friend')
            bridge_pair(bridge, helper, 'ask', 'friend')
            bridge_pair(bridge, helper, fault='remove')
            for fault in ('search_none', 'search_playing', 'search_room'):
                bridge_pair(bridge, helper, fault=fault)
            pause = out / 'block.txt'   # mock_block.h: the friend's first second has no line
            pause.write_text('1\n')
            os.environ['SPR_TEST_BLOCK'] = str(pause)
            try:
                bridge_pair(bridge, helper, 'friends', 'friend')
            finally:
                del os.environ['SPR_TEST_BLOCK']
            if pause.exists():
                raise AssertionError('the switch that breaks the line was not seen')
            fixed = out / 'net/steam'
            fixed.mkdir(parents=True)
            shutil.copy2(helper, fixed / ('spr-steam-bridge' + suffix))
            lib = 'steam_api64.dll' if WIN else 'libsteam_api.dylib' if sys.platform == 'darwin' else 'libsteam_api.so'
            (fixed / lib).write_bytes(b'x')
            (fixed / 'steam_appid.txt').write_text('480')
            try:
                bridge_pair(bridge, '-', 'friends', 'friend')
            finally:
                shutil.rmtree(out / 'net', ignore_errors=True)
            bridge_pair(bridge, helper, 'invite', 'invited')
            bridge_pair(bridge, helper, 'friends', 'stranger', denied=True)
            bridge_pair(bridge, helper, 'invite', 'friend', denied=True)
            bridge_pair(bridge, helper, 'friends', 'friend', fault='early_state', denied=True)
            for fault in ('stale', 'port', 'broadcast', 'oversize', 'flood', 'remap', 'backepoch',
                          'double_hello', 'partial', 'malformed', 'badver', 'hang'):
                bridge_pair(bridge, helper, fault=fault)
        if args.eos_bridge:
            eos_helper = (out / ('mock_eos_bridge' + suffix)).resolve()
            eos_bridge = out / ('eos_bridge_test' + suffix)
            strict = [args.cc, '-std=gnu11', opt, '-march=x86-64-v3', '-Wall', '-Wextra', '-Werror', '-I', str(RT)]
            subprocess.run([
                *strict, str(ROOT / 'tests/mock_eos_bridge.c'),
                *(['-lws2_32'] if WIN else ['-pthread']), '-o', str(eos_helper),
            ], check=True)
            subprocess.run([
                *strict, '-DSB_TIME_DIV=20', '-DNET_INSTALL_UNPINNED',
                str(ROOT / 'tests/eos_bridge_test.c'),
                str(RT / 'platform/lan.c'),
                str(RT / 'platform/lan_router.c'),
                str(RT / 'platform/bridge_client.c'),
                str(RT / 'platform/lan_steam_bridge.c'),
                str(RT / 'platform/lan_eos_bridge.c'),
                str(RT / 'net_install.c'),
                str(RT / 'sha256.c'),
                *plat_objs, *plat_libs, '-o', str(eos_bridge),
            ], check=True)
            subprocess.run([str(eos_bridge), 'guards'], check=True, timeout=15)
            eos_unit = out / ('eos_helper_test' + suffix)
            subprocess.run([
                cxx_for(args.cc), '-std=c++17', opt, '-Wall', '-Wextra', '-Werror',
                '-Wno-unused-function', '-Wno-unused-const-variable',
                '-I', str(RT / 'platform'), str(ROOT / 'tests/eos_helper_test.cpp'),
                *(['-lbcrypt'] if WIN else ['-pthread']), '-o', str(eos_unit),
            ], check=True)
            subprocess.run([str(eos_unit), str(out / 'eos_unit_cfg')], check=True, timeout=30)
            eos_pair(eos_bridge, eos_helper)
            os.environ['SPR_TEST_ASK'] = '1'   # eos_lobby = ask, answered as the menu does
            try:
                eos_pair(eos_bridge, eos_helper)
            finally:
                del os.environ['SPR_TEST_ASK']
            # Isolated executable-relative net/eos/ auto-discovery from an unrelated cwd.
            with tempfile.TemporaryDirectory(prefix='eos-auto-', dir=out) as tmp:
                base = Path(tmp)
                game_dir = base / 'game'
                cwd_dir = base / 'cwd'
                fixed = game_dir / 'net/eos'
                fixed.mkdir(parents=True)
                cwd_dir.mkdir()
                exe_copy = game_dir / ('eos_bridge_test' + suffix)
                shutil.copy2(eos_bridge, exe_copy)
                shutil.copy2(eos_helper, fixed / ('spr-eos-bridge' + suffix))
                eos_lib = ('EOSSDK-Win64-Shipping.dll' if WIN else
                           'libEOSSDK-Mac-Shipping.dylib' if sys.platform == 'darwin' else
                           'libEOSSDK-Linux-Shipping.so')
                (fixed / eos_lib).write_bytes(b'x')
                (fixed / 'eos_config.ini').write_text('product_id = test\n', encoding='utf-8')
                eos_pair(exe_copy, '-', cwd=cwd_dir)
            # Denials and room-code protocol faults.
            eos_pair(eos_bridge, eos_helper, code='222233334444', denied=True)
            eos_pair(eos_bridge, eos_helper, host_fault='full', denied=True)
            eos_pair(eos_bridge, eos_helper, fault='code_to_joiner', denied=True)
            for hf in ('bad_config', 'no_eos', 'no_relay', 'code_before_hello',
                       'state_before_code', 'bad_code_char', 'bad_code_len', 'dup_code'):
                eos_pair(eos_bridge, eos_helper, host_fault=hf, denied=True)
            for fault in ('stale', 'port', 'broadcast', 'oversize', 'flood', 'remap', 'backepoch',
                          'evict', 'malformed', 'badver', 'hang'):
                eos_pair(eos_bridge, eos_helper, fault=fault)
        if args.direct_bridge:
            helper = (out / ('mock_direct_bridge' + suffix)).resolve()
            exe = (out / ('direct_bridge_test' + suffix)).resolve()
            strict = [args.cc, '-std=gnu11', opt, '-march=x86-64-v3', '-Wall', '-Wextra', '-Werror', '-I', str(RT)]
            subprocess.run([
                *strict, str(ROOT / 'tests/mock_direct_bridge.c'),
                *(['-lws2_32'] if WIN else ['-pthread']), '-o', str(helper),
            ], check=True)
            subprocess.run([
                *strict, '-DSB_TIME_DIV=10',
                str(ROOT / 'tests/direct_bridge_test.c'),
                str(RT / 'platform/lan.c'),
                str(RT / 'platform/lan_router.c'),
                str(RT / 'platform/bridge_client.c'),
                str(RT / 'platform/lan_direct_bridge.c'),
                str(RT / 'net_install.c'),
                str(RT / 'sha256.c'),
                *plat_objs, *plat_libs, '-o', str(exe),
            ], check=True)
            link_test = out / ('direct_link_test' + suffix)
            subprocess.run([   # it includes bridge_client.c and lan_direct_bridge.c
                *strict, str(ROOT / 'tests/direct_link_test.c'), *(str(RT / f'{n}.c') for n in (
                    'platform/lan', 'platform/lan_router', 'net_install', 'sha256')), *plat_objs, *plat_libs, '-o', str(link_test),
            ], check=True)
            direct_bridge(exe, helper, link_test)
            menu_page(args.cc, opt, out, helper, plat_objs, plat_libs)
            bridge_frames(args.cc, opt, out, plat_libs, args.base)
        if args.direct_real:
            direct_real(args.cc, opt, out, plat_objs, plat_libs)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
