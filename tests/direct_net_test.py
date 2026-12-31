"""End-to-end network, pipe, proxy, idle-CPU, and sandbox tests for spr-direct-bridge on 127.0.0.1 only.

Drives real spr-direct-bridge helper processes through their stdin/stdout pipes with Python.
Works on Windows and Linux with either the real core (runtime/direct/direct_core.c + Monocypher)
or the test-only stub (--stub, tests/direct_stub_core.c).

    python tests/direct_net_test.py --cc <clang>
    python tests/direct_net_test.py --cc <clang> --stub
"""
import argparse
import ctypes
import ctypes.wintypes as wt
import os
import queue
import random
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RT = ROOT / 'runtime'
DIRECT_DIR = RT / 'direct'
MONO_C = RT / 'third_party' / 'monocypher' / 'monocypher.c'
WIN = sys.platform == 'win32'
SUFFIX = '.exe' if WIN else ''

# Frame constants (steam_bridge_proto.h + direct_proto.h)
SPRB_MAGIC = 0x42525053
SPRB_VERSION = 3
SPRB_SLOTS = 4
SPRB_DATA_MAX = 4108

SPRB_HELLO = 0x01
SPRB_LEAVE_LOBBY = 0x05
SPRB_SET_ALLOWED_PEERS = 0x06
SPRB_SEND_UNRELIABLE = 0x07
SPRB_SHUTDOWN = 0x08

SPRB_HELLO_ACK = 0x81
SPRB_LOBBY_STATE = 0x82
SPRB_RECV_MSG = 0x83
SPRB_LOBBY_GONE = 0x84
SPRB_PEER_LOST = 0x86
SPRB_ERROR = 0x87

SPRD_HOST = 0x20
SPRD_JOIN = 0x21
SPRD_NEW_INVITE = 0x22
SPRD_ANSWER = 0x23
SPRD_REMOVE = 0x24
SPRD_SET_CONFIRM = 0x25

SPRD_INVITE = 0xA0
SPRD_STATUS = 0xA1
SPRD_KNOCK = 0xA2
SPRD_KNOCK_END = 0xA3

SPRD_HOST_CONFIRM = 1
SPRD_KIND_INTERNET = 1
SPRD_KIND_HOME = 2

SPRD_ST_CONNECTING = 1
SPRD_ST_WAITING = 2
SPRD_ST_OLD_INVITE = 3
SPRD_ST_INVITES_FULL = 4

SPRD_ERR_PORT_USED = 32
SPRD_ERR_SOCKET = 33
SPRD_ERR_BAD_INVITE = 34
SPRD_ERR_NO_ANSWER = 35
SPRD_ERR_REFUSED = 36
SPRD_ERR_FULL = 37
SPRD_ERR_REMOVED = 38
SPRD_ERR_LOST = 39
SPRD_ERR_SANDBOX = 40

# DIRECT_TEST sandbox probe frames (direct_sandbox.h)
SPRD_TEST_SANDBOX_REQ = 0x2F
SPRD_TEST_SANDBOX_REP = 0xAF
DIRECT_SB_OP_QUERY = 0
DIRECT_SB_OP_WRITE_FILE = 1
DIRECT_SB_OP_OPEN_FILE = 2
DIRECT_SB_OP_SPAWN_PROC = 3
DIRECT_SB_OP_EXTRA = 4
DIRECT_SB_OP_WIN_VERIFY = 10
DIRECT_SB_OP_WIN_BAD_HANDLE = 11
DIRECT_SB_OP_WIN_LOAD_DLL = 12
DIRECT_SB_OP_WIN_JOB_LOCK = 13
DIRECT_SB_OP_LIN_VERIFY = 20
DIRECT_SB_OP_LIN_FORK = 21
DIRECT_SB_OP_LIN_CLONE3 = 22
DIRECT_SB_OP_LIN_EXECVEAT = 23
DIRECT_SB_OP_LIN_OPENAT2 = 24
DIRECT_SB_OP_LIN_MEMFD = 25
DIRECT_SB_OP_LIN_MEMFD_SEC = 26
DIRECT_SB_OP_LIN_UNLINK = 27
DIRECT_SB_OP_LIN_CHMOD_PATH = 28
DIRECT_SB_OP_LIN_CHMOD_FD = 29
DIRECT_SB_OP_LIN_CHOWN_FD = 30
DIRECT_SB_OP_LIN_TRUNCATE = 31
DIRECT_SB_OP_LIN_UTIME = 32
DIRECT_SB_OP_LIN_XATTR = 33
DIRECT_SB_OP_LIN_PTRACE = 34
DIRECT_SB_OP_LIN_VM_WRITE = 35
DIRECT_SB_OP_LIN_KILL = 36
DIRECT_SB_OP_LIN_TKILL = 37
DIRECT_SB_OP_LIN_TGKILL_OTH = 38
DIRECT_SB_OP_LIN_SIGQ = 39
DIRECT_SB_OP_LIN_PIDFD = 40
DIRECT_SB_OP_LIN_SETRLIMIT = 41
DIRECT_SB_OP_LIN_PRLIMIT_OTH = 42
DIRECT_SB_OP_LIN_MMAP_EXEC = 43
DIRECT_SB_OP_LIN_MPROT_EXEC = 44
DIRECT_SB_OP_LIN_PKEY_EXEC = 45
DIRECT_SB_OP_LIN_CONNECT = 46
DIRECT_SB_OP_LIN_BPF = 47
DIRECT_SB_OP_LIN_IO_URING = 48
DIRECT_SB_OP_LIN_MOUNT = 49
DIRECT_SB_OP_LIN_KEYCTL = 50
DIRECT_SB_OP_LIN_HIGH_ENOSYS = 51
DIRECT_SB_OP_LIN_ARCH_IA32 = 52
DIRECT_SB_OP_LIN_ARCH_X32 = 53
DIRECT_SB_OP_LIN_PRLIMIT_SET = 54
DIRECT_SB_OP_LIN_INOTIFY = 55
DIRECT_SB_OP_LIN_FANOTIFY = 56
DIRECT_SB_OP_LIN_PRCTL = 57

WIN_SB_NAMES = [
    (1 << 0, 'JOB'),
    (1 << 1, 'JOB_UI'),
    (1 << 2, 'NO_DYN_CODE'),
    (1 << 3, 'NO_EXT_PTS'),
    (1 << 4, 'NO_CHILD'),
    (1 << 5, 'STRICT_HANDLES'),
    (1 << 6, 'MS_SIGNED'),
    (1 << 7, 'IMAGE_LOAD'),
    (1 << 8, 'LOW_IL'),
]

LIN_SB_NAMES = [
    (1 << 0, 'NO_NEW_PRIVS'),
    (1 << 1, 'NO_DUMP'),
    (1 << 2, 'CORE_ZERO'),
    (1 << 3, 'SECCOMP'),
    (1 << 4, 'SECCOMP_TSYNC'),
    (1 << 5, 'SECCOMP_KILL_PROC'),
]

LOOPBACK_IP = 0x7F000001
B64URL = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_'


def free_udp_port():
    """Find an unused loopback UDP port allowed by sprd_port_ok (1024..65535, not 35000 or 49152)."""
    for _ in range(32):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.bind(('127.0.0.1', 0))
            port = s.getsockname()[1]
        if port >= 1024 and port not in (35000, 49152):
            return port
    raise RuntimeError('could not pick a free UDP port')


def pack_frame(ftype, body=b''):
    return struct.pack('<IHHI', SPRB_MAGIC, SPRB_VERSION, ftype, len(body)) + body


def parse_lobby(body):
    assert len(body) == 56, f'bad LOBBY_STATE len {len(body)}'
    epoch, mode, owner, slot_count, zero = struct.unpack_from('<IIQII', body, 0)
    slots = list(struct.unpack_from('<4Q', body, 24))
    assert slot_count == SPRB_SLOTS and zero == 0, f'bad LOBBY_STATE header {slot_count} {zero}'
    return {'epoch': epoch, 'mode': mode, 'owner': owner, 'slots': slots}


def make_lan_frame(epoch, payload, src_port=49152, dst_port=49152, broadcast=False):
    """Build a valid v2 LAN frame matching runtime/platform/lan_router.c decode_frame."""
    ver = 0x20 | (1 if broadcast else 0)
    if broadcast:
        dst_port = 35000
    assert len(payload) <= 4096
    return struct.pack('>BBHHHI', 0x53, ver, src_port, dst_port, len(payload), epoch) + payload


def encode_invite_raw(inv_id, kind, ip_u32, port, host_key=None, secret=None):
    """Build a valid-CRC SPRD1- invitation string (used to test production refusal of 127.0.0.1)."""
    host_key = host_key or bytes(range(1, 33))
    secret = secret or bytes(range(33, 65))
    raw = bytearray(78)
    raw[0] = 1
    raw[1] = inv_id
    raw[2] = kind
    raw[3] = 0
    struct.pack_into('>IH', raw, 4, ip_u32, port)
    raw[10:42] = host_key
    raw[42:74] = secret
    crc = zlib.crc32(raw[:74]) & 0xFFFFFFFF
    struct.pack_into('<I', raw, 74, crc)
    out = ['SPRD1-']
    for i in range(0, 78, 3):
        w = (raw[i] << 16) | (raw[i + 1] << 8) | raw[i + 2]
        for shift in (18, 12, 6, 0):
            out.append(B64URL[(w >> shift) & 63])
    return ''.join(out).encode('ascii')


def read_exact(stream, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = stream.read(n - len(buf))
        if not chunk:
            return bytes(buf)
        buf.extend(chunk)
    return bytes(buf)


class BridgeProc:
    """Drives one spr-direct-bridge subprocess over its binary stdin/stdout pipes."""

    def __init__(self, exe, name='bridge', env=None, close_fds=True):
        self.name = name
        self.exe = Path(exe)
        self.proc = subprocess.Popen(
            [str(self.exe), '--spr-ipc'],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            bufsize=0,
            env=env,
            close_fds=close_fds,
        )
        self.frames = queue.Queue()
        self.eof = threading.Event()
        self.pause_ev = threading.Event()
        self.pause_ev.set()   # set = running, cleared = paused
        self.proto_error = None
        self.self_id = 0
        self.epoch = 0
        self.slots = [0] * SPRB_SLOTS
        self._reader = threading.Thread(target=self._read_loop, daemon=True)
        self._reader.start()

    def _read_loop(self):
        try:
            while True:
                self.pause_ev.wait()
                hdr = read_exact(self.proc.stdout, 12)
                if len(hdr) == 0:
                    break
                if len(hdr) < 12:
                    self.proto_error = f'{self.name}: truncated header ({len(hdr)} bytes)'
                    break
                magic, ver, ftype, flen = struct.unpack('<IHHI', hdr)
                if magic != SPRB_MAGIC or ver != SPRB_VERSION or flen > 4200:
                    self.proto_error = f'{self.name}: bad header {magic:#x} v={ver} t={ftype:#x} len={flen}'
                    break
                body = read_exact(self.proc.stdout, flen) if flen else b''
                if len(body) != flen:
                    self.proto_error = f'{self.name}: truncated body ({len(body)}/{flen})'
                    break
                self.frames.put((ftype, body))
        except Exception as exc:
            self.proto_error = f'{self.name}: reader exception {exc}'
        finally:
            self.eof.set()

    def send_raw(self, data):
        self.proc.stdin.write(data)
        self.proc.stdin.flush()

    def send(self, ftype, body=b''):
        self.send_raw(pack_frame(ftype, body))

    def wait_frame(self, predicate, timeout=5.0, stash=None):
        """Pull frames until predicate(ftype, body) matches. Non-matching frames are dropped or appended to stash."""
        end = time.monotonic() + timeout
        while True:
            if self.proto_error:
                raise AssertionError(self.proto_error)
            rem = end - time.monotonic()
            if rem <= 0:
                raise TimeoutError(f'{self.name}: timed out waiting for frame')
            try:
                item = self.frames.get(timeout=min(rem, 0.1))
            except queue.Empty:
                if self.eof.is_set() and self.frames.empty():
                    raise EOFError(f'{self.name}: pipe reached EOF (rc={self.proc.poll()})')
                continue
            if predicate(item[0], item[1]):
                return item
            if stash is not None:
                stash.append(item)

    def hello(self):
        self.send(SPRB_HELLO)
        _, body = self.wait_frame(lambda t, _: t == SPRB_HELLO_ACK, timeout=3.0)
        self.self_id = struct.unpack('<Q', body)[0]
        assert self.self_id != 0, f'{self.name}: HELLO_ACK id is 0'
        return self.self_id

    def host(self, port, confirm=False):
        flags = SPRD_HOST_CONFIRM if confirm else 0
        self.send(SPRD_HOST, struct.pack('<II', port, flags))
        t, body = self.wait_frame(lambda t, _: t in (SPRB_LOBBY_STATE, SPRB_ERROR), timeout=3.0)
        if t == SPRB_ERROR:
            return ('error', struct.unpack('<I', body)[0])
        st = parse_lobby(body)
        self.epoch, self.slots = st['epoch'], st['slots']
        return ('lobby', st)

    def new_invite(self, port, kind=SPRD_KIND_HOME, ip=LOOPBACK_IP, uses=1):
        self.send(SPRD_NEW_INVITE, struct.pack('<IIII', kind, ip, port, uses))
        t, body = self.wait_frame(lambda t, _: t in (SPRD_INVITE, SPRD_STATUS, SPRB_ERROR), timeout=3.0)
        if t == SPRD_INVITE:
            return ('invite', body)
        if t == SPRD_STATUS:
            return ('status', struct.unpack('<II', body))
        return ('error', struct.unpack('<I', body)[0])

    def join(self, invite_bytes):
        assert len(invite_bytes) == 110
        self.send(SPRD_JOIN, invite_bytes)

    def wait_lobby(self, min_epoch=1, expect_member=None, absent_member=None, timeout=8.0):
        def ok(t, body):
            if t == SPRB_ERROR:
                code = struct.unpack('<I', body)[0]
                raise AssertionError(f'{self.name}: unexpected SPRB_ERROR({code}) while waiting for lobby')
            if t != SPRB_LOBBY_STATE:
                return False
            st = parse_lobby(body)
            if st['epoch'] < min_epoch:
                return False
            if expect_member is not None and expect_member not in st['slots']:
                return False
            if absent_member is not None and absent_member in st['slots']:
                return False
            return True

        _, body = self.wait_frame(ok, timeout=timeout)
        st = parse_lobby(body)
        self.epoch, self.slots = st['epoch'], st['slots']
        return st

    def set_allowed(self, peers=None):
        if peers is None:
            peers = [p for p in self.slots if p and p != self.self_id]
        peers = list(peers)[:3]
        padded = peers + [0] * (3 - len(peers))
        body = struct.pack('<II3Q', self.epoch, len(peers), *padded)
        self.send(SPRB_SET_ALLOWED_PEERS, body)

    def send_msg(self, to_id, payload, epoch=None, broadcast=False):
        lan = make_lan_frame(epoch if epoch is not None else self.epoch, payload, broadcast=broadcast)
        self.send(SPRB_SEND_UNRELIABLE, struct.pack('<Q', to_id) + lan)

    def expect_msg(self, from_id, expected_payload, timeout=5.0):
        def ok(t, body):
            if t != SPRB_RECV_MSG:
                return False
            src = struct.unpack_from('<Q', body, 0)[0]
            lan = body[8:]
            if len(lan) < 12:
                return False
            return src == from_id and lan[12:] == expected_payload

        self.wait_frame(ok, timeout=timeout)

    def sandbox_probe(self, op, path='', timeout=3.0):
        pb = path.encode('utf-8')
        self.send(SPRD_TEST_SANDBOX_REQ, struct.pack('<II', op, len(pb)) + pb)
        _, body = self.wait_frame(lambda t, _: t == SPRD_TEST_SANDBOX_REP, timeout=timeout)
        return struct.unpack('<IIIIII', body)

    def shutdown(self, timeout=2.0):
        if self.proc.poll() is None:
            try:
                self.send(SPRB_SHUTDOWN)
            except OSError:
                pass
            return self.proc.wait(timeout=timeout)
        return self.proc.returncode

    def close(self, check_silent=True):
        self.pause_ev.set()
        if self.proc.poll() is None:
            try:
                self.send(SPRB_SHUTDOWN)
                self.proc.wait(timeout=1.5)
            except Exception:
                self.proc.kill()
                self.proc.wait(timeout=2.0)
        try:
            self.proc.stdin.close()
        except OSError:
            pass
        self._reader.join(timeout=1.0)
        err = b''
        try:
            err = self.proc.stderr.read()
        except OSError:
            pass
        for stream in (self.proc.stdout, self.proc.stderr):
            try:
                stream.close()
            except OSError:
                pass
        if check_silent and err:
            raise AssertionError(f'{self.name}: wrote unexpected stderr: {err!r}')
        if self.proto_error:
            raise AssertionError(self.proto_error)


def process_cpu_seconds(pid, handle=None):
    """Total CPU time (user + kernel seconds) of a live child process."""
    if WIN:
        k32 = ctypes.windll.kernel32
        cr, ex, kt, ut = wt.FILETIME(), wt.FILETIME(), wt.FILETIME(), wt.FILETIME()
        if not k32.GetProcessTimes(int(handle), ctypes.byref(cr), ctypes.byref(ex), ctypes.byref(kt), ctypes.byref(ut)):
            raise OSError('GetProcessTimes failed')
        k = (kt.dwHighDateTime << 32) | kt.dwLowDateTime
        u = (ut.dwHighDateTime << 32) | ut.dwLowDateTime
        return (k + u) * 1e-7
    stat = Path(f'/proc/{pid}/stat').read_text(encoding='utf-8')
    after = stat.rsplit(')', 1)[1].split()
    utime, stime = int(after[11]), int(after[12])
    hz = os.sysconf('SC_CLK_TCK')
    return (utime + stime) / hz


class UdpProxy:
    """Loopback UDP proxy with deterministic seeded faults (loss, delay, reordering, duplicates, port change, bit flips)."""

    def __init__(self, host_port, seed, *, loss=0.0, drop_first_s2c=0, drop_second_s2c=0,
                 delay_ms=(0.0, 0.0), dup_prob=0.0, max_size=1200, flip_prob=0.0,
                 spoof_port_after=0):
        self.host_addr = ('127.0.0.1', host_port)
        self.rng = random.Random(seed)
        self.loss = loss
        self.drop_first_s2c = drop_first_s2c
        self.drop_second_s2c = drop_second_s2c
        self.delay_ms = delay_ms
        self.dup_prob = dup_prob
        self.max_size = max_size
        self.flip_prob = flip_prob
        self.spoof_port_after = spoof_port_after

        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(('127.0.0.1', 0))
        self.port = self.sock.getsockname()[1]
        self.sock.settimeout(0.05)

        self.spoof_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.spoof_sock.bind(('127.0.0.1', 0))

        self.client_addr = None
        self.stop_ev = threading.Event()
        self.oversize_seen = []
        self.c2s_count = 0
        self.s2c_count = 0
        self.spoof_sent = 0
        self.flips_sent = 0
        self.pending = []   # (send_at, sock, data, dst)
        self.lock = threading.Lock()
        self.th = threading.Thread(target=self._run, daemon=True)
        self.th.start()

    def _schedule(self, sock, data, dst, extra_ms=0.0):
        lo, hi = self.delay_ms
        delay = (self.rng.uniform(lo, hi) if hi > lo else lo) + extra_ms
        at = time.monotonic() + delay / 1000.0
        with self.lock:
            self.pending.append((at, sock, data, dst))

    def _flush_due(self):
        now = time.monotonic()
        due = []
        with self.lock:
            keep = []
            for item in self.pending:
                if item[0] <= now:
                    due.append(item)
                else:
                    keep.append(item)
            self.pending = keep
        for _, sock, data, dst in due:
            try:
                sock.sendto(data, dst)
            except OSError:
                pass

    def _run(self):
        while not self.stop_ev.is_set():
            self._flush_due()
            try:
                data, src = self.sock.recvfrom(4096)
            except socket.timeout:
                continue
            except OSError:
                break

            if len(data) > self.max_size:
                self.oversize_seen.append(len(data))
                continue

            if src == self.host_addr:
                if self.client_addr is None:
                    continue
                self.s2c_count += 1
                if self.s2c_count == 1 and self.drop_first_s2c:
                    self.drop_first_s2c -= 1
                    continue
                if self.s2c_count == 2 and self.drop_second_s2c:
                    self.drop_second_s2c -= 1
                    continue
                dst = self.client_addr
            else:
                if self.client_addr is None:
                    self.client_addr = src
                if src != self.client_addr:
                    continue
                self.c2s_count += 1
                dst = self.host_addr
                if self.spoof_port_after and self.c2s_count == self.spoof_port_after:
                    # Also send a copy from a completely different source port (must be ignored by host).
                    try:
                        self.spoof_sock.sendto(data, self.host_addr)
                        self.spoof_sent += 1
                    except OSError:
                        pass

            if self.flip_prob > 0 and self.rng.random() < self.flip_prob:
                bad = bytearray(data)
                idx = self.rng.randrange(len(bad))
                bad[idx] ^= 1 << self.rng.randrange(8)
                self._schedule(self.sock, bytes(bad), dst)
                self.flips_sent += 1
                # Also still deliver the original on a slight delay so the session stays testable.
                self._schedule(self.sock, data, dst, extra_ms=2.0)
                continue

            if self.loss > 0 and self.rng.random() < self.loss:
                continue

            self._schedule(self.sock, data, dst)
            if self.dup_prob > 0 and self.rng.random() < self.dup_prob:
                self._schedule(self.sock, data, dst, extra_ms=self.rng.uniform(1.0, 15.0))

    def close(self):
        self.stop_ev.set()
        try:
            self.sock.close()
        except OSError:
            pass
        try:
            self.spoof_sock.close()
        except OSError:
            pass
        self.th.join(timeout=1.0)


# ---- compilation helpers

def compile_bridge(cc, out_dir, *, stub=False, test_mode=True):
    """Compile spr-direct-bridge into out_dir with hardened flags."""
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    name = f'spr-direct-bridge-{"stub" if stub else ("test" if test_mode else "prod")}{SUFFIX}'
    exe = out_dir / name
    is_gcc = 'gcc' in Path(cc).name.lower() and 'clang' not in Path(cc).name.lower()

    common = ['-std=c11', '-O2', '-Wall', '-fstack-protector-strong', '-D_FORTIFY_SOURCE=2',
              '-I', str(DIRECT_DIR), '-I', str(RT / 'platform'), '-I', str(MONO_C.parent)]
    if test_mode:
        common.append('-DDIRECT_TEST')
    if WIN:
        os_cf = ['-D_WIN32_WINNT=0x0A00']
        ldflags = ['-fuse-ld=lld', '-static', '-fstack-protector-strong',
                   '-Wl,--subsystem,console', '-Wl,--dynamicbase', '-Wl,--high-entropy-va', '-Wl,--nxcompat']
        libs = ['-lws2_32', '-lbcrypt', '-ladvapi32']
    else:
        os_cf = ['-fPIE']
        ldflags = ['-pie', '-fstack-protector-strong', '-Wl,-z,relro,-z,now', '-Wl,-z,noexecstack']
        if not is_gcc:
            ldflags = ['-fuse-ld=lld', *ldflags]
        libs = []

    bounds = ['-fsanitize=bounds', '-fsanitize-undefined-trap-on-error' if is_gcc else '-fsanitize-trap=bounds']
    our_cf = [*os_cf, *common, '-Wextra', '-Werror', *bounds]
    tp_cf = [*os_cf, *common]

    sb_src = DIRECT_DIR / ('direct_sandbox_win.c' if WIN else 'direct_sandbox_linux.c')
    our_srcs = [DIRECT_DIR / 'direct_main.c', sb_src]
    tp_srcs = []
    if stub:
        our_srcs.append(ROOT / 'tests' / 'direct_stub_core.c')
    else:
        our_srcs.extend([DIRECT_DIR / 'direct_core.c', DIRECT_DIR / 'direct_noise.c'])
        tp_srcs.append(MONO_C)

    objs = []
    tag = 'stub' if stub else ('test' if test_mode else 'prod')
    for src in our_srcs:
        obj = out_dir / f'{src.stem}_{tag}.o'
        subprocess.run([cc, *our_cf, '-c', str(src), '-o', str(obj)], check=True)
        objs.append(str(obj))
    for src in tp_srcs:
        obj = out_dir / f'{src.stem}_{tag}.o'
        subprocess.run([cc, *tp_cf, '-c', str(src), '-o', str(obj)], check=True)
        objs.append(str(obj))

    subprocess.run([cc, *ldflags, *objs, *libs, '-o', str(exe)], check=True)
    return exe


# ---- test suite

def connect_friend(host, host_port, exe, name, *, confirm=False, allow=True, proxy_port=None, inv=None):
    if inv is None:
        kind, inv = host.new_invite(proxy_port or host_port)
        assert kind == 'invite', f'new_invite failed: {kind}'
    friend = BridgeProc(exe, name)
    friend.hello()
    friend.join(inv)
    if confirm:
        _, kb = host.wait_frame(lambda t, _: t == SPRD_KNOCK, timeout=6.0)
        k_player, k_code = struct.unpack('<QI', kb)
        assert k_player == friend.self_id
        _, sb = friend.wait_frame(lambda t, b: t == SPRD_STATUS and struct.unpack('<II', b)[0] == SPRD_ST_WAITING,
                                  timeout=6.0)
        _, f_code = struct.unpack('<II', sb)
        assert f_code == k_code and 0 <= f_code < 1000000, f'code mismatch host={k_code} friend={f_code}'
        host.send(SPRD_ANSWER, struct.pack('<QI', k_player, 1 if allow else 0))
        if not allow:
            _, eb = friend.wait_frame(lambda t, _: t == SPRB_ERROR, timeout=5.0)
            assert struct.unpack('<I', eb)[0] == SPRD_ERR_REFUSED
            friend.proc.wait(timeout=3.0)
            friend.close()
            return None
    st_h = host.wait_lobby(min_epoch=host.epoch + 1, expect_member=friend.self_id, timeout=8.0)
    st_f = friend.wait_lobby(min_epoch=st_h['epoch'], expect_member=friend.self_id, timeout=8.0)
    assert st_h['slots'] == st_f['slots'] and st_f['slots'][0] == host.self_id
    return friend


def sync_allowed(players):
    for p in players:
        p.set_allowed()


def test_cli_guard_and_silent(ctx):
    for argv in ([str(ctx.exe)], [str(ctx.exe), '--wrong']):
        r = subprocess.run(argv, capture_output=True, timeout=5)
        assert r.returncode == 2, f'expected rc=2 for {argv}, got {r.returncode}'
        assert r.stdout == b'' and r.stderr == b'', f'helper printed output: {r.stdout!r} {r.stderr!r}'


def test_host_and_1_2_3_friends_all_directions(ctx):
    port = free_udp_port()
    host = BridgeProc(ctx.exe, 'host')
    friends = []
    try:
        host.hello()
        kind, st = host.host(port, confirm=False)
        assert kind == 'lobby' and st['epoch'] == 1 and st['slots'][0] == host.self_id

        # A shared invitation always asks, even on a host that admits single invitations without a question.
        squad = None
        if not ctx.stub:
            kind, squad = host.new_invite(port, uses=3)
            assert kind == 'invite'
        for idx in range(1, 4):
            f = connect_friend(host, port, ctx.exe, f'f{idx}', confirm=squad is not None, inv=squad)
            friends.append(f)
            # Wait for earlier friends to see the new epoch too.
            for prev in friends[:-1]:
                prev.wait_lobby(min_epoch=host.epoch, expect_member=f.self_id, timeout=6.0)
            players = [host, *friends]
            sync_allowed(players)

            # Verify every ordered pair (host <-> friend AND friend <-> friend), small and multi-piece.
            for a in players:
                for b in players:
                    if a is b:
                        continue
                    small = f'small:{a.name}->{b.name}:n={idx}'.encode()
                    a.send_msg(b.self_id, small)
                    b.expect_msg(a.self_id, small, timeout=4.0)

            # Large multi-piece messages (3500 B and maximum 4096 B payload = 4108 B v2 LAN frame).
            big1 = bytes((i * 37 + idx) & 0xFF for i in range(3500))
            big2 = bytes((i * 53 + idx + 7) & 0xFF for i in range(4096))
            host.send_msg(f.self_id, big1)
            f.expect_msg(host.self_id, big1, timeout=4.0)
            f.send_msg(host.self_id, big2)
            host.expect_msg(f.self_id, big2, timeout=4.0)
            if len(friends) >= 2:
                friends[0].send_msg(friends[-1].self_id, big2)
                friends[-1].expect_msg(friends[0].self_id, big2, timeout=4.0)
                friends[-1].send_msg(friends[0].self_id, big1)
                friends[0].expect_msg(friends[-1].self_id, big1, timeout=4.0)
    finally:
        for p in [*friends, host]:
            p.close()


def test_invitations_and_reuse(ctx):
    port = free_udp_port()
    host = BridgeProc(ctx.exe, 'host')
    f1 = f_reuse = f_bad = None
    try:
        host.hello()
        assert host.host(port, confirm=False)[0] == 'lobby'

        # Create and use one invite, then try reusing it.
        kind, used_inv = host.new_invite(port)
        assert kind == 'invite'
        f1 = BridgeProc(ctx.exe, 'f1')
        f1.hello()
        f1.join(used_inv)
        host.wait_lobby(min_epoch=2, expect_member=f1.self_id, timeout=6.0)
        f1.wait_lobby(min_epoch=2, expect_member=f1.self_id, timeout=6.0)

        f_reuse = BridgeProc(ctx.exe, 'f_reuse')
        f_reuse.hello()
        f_reuse.join(used_inv)
        # Host must report SPRD_ST_OLD_INVITE and must NOT admit f_reuse.
        _, sb = host.wait_frame(lambda t, b: t == SPRD_STATUS and struct.unpack('<II', b)[0] == SPRD_ST_OLD_INVITE,
                                timeout=4.0)
        assert struct.unpack('<II', sb)[1] >= 1
        assert f_reuse.self_id not in host.slots

        # Bad invitation string -> SPRD_ERR_BAD_INVITE.
        f_bad = BridgeProc(ctx.exe, 'f_bad')
        f_bad.hello()
        bad_inv = bytearray(used_inv)
        bad_inv[10] = ord('A' if bad_inv[10] != ord('A') else 'B')
        f_bad.join(bytes(bad_inv))
        _, eb = f_bad.wait_frame(lambda t, _: t == SPRB_ERROR, timeout=3.0)
        assert struct.unpack('<I', eb)[0] == SPRD_ERR_BAD_INVITE

        # 8 open invites succeed; 9th gets SPRD_ST_INVITES_FULL.
        for _ in range(8):
            k, _ = host.new_invite(port)
            assert k == 'invite'
        k, v = host.new_invite(port)
        assert k == 'status' and v[0] == SPRD_ST_INVITES_FULL, f'expected INVITES_FULL, got {k} {v}'
    finally:
        for p in (f_bad, f_reuse, f1, host):
            if p:
                p.close()


def test_knock_and_answer(ctx):
    port = free_udp_port()
    host = BridgeProc(ctx.exe, 'host')
    f2 = f3 = None
    try:
        host.hello()
        assert host.host(port, confirm=True)[0] == 'lobby'

        # Friend 1 knocked and refused.
        refused = connect_friend(host, port, ctx.exe, 'f_refused', confirm=True, allow=False)
        assert refused is None

        # Friend 2 knocked and allowed.
        f2 = connect_friend(host, port, ctx.exe, 'f2', confirm=True, allow=True)
        sync_allowed([host, f2])
        f2.send_msg(host.self_id, b'after-knock-allow')
        host.expect_msg(f2.self_id, b'after-knock-allow', timeout=4.0)

        # Turn confirmation off -> Friend 3 admitted directly without knock.
        host.send(SPRD_SET_CONFIRM, struct.pack('<I', 0))
        f3 = connect_friend(host, port, ctx.exe, 'f3', confirm=False)
        f2.wait_lobby(min_epoch=host.epoch, expect_member=f3.self_id, timeout=5.0)
        sync_allowed([host, f2, f3])
        f3.send_msg(f2.self_id, b'no-confirm-relay')
        f2.expect_msg(f3.self_id, b'no-confirm-relay', timeout=4.0)
    finally:
        for p in (f3, f2, host):
            if p:
                p.close()


def test_remove_and_host_exits(ctx):
    port = free_udp_port()
    host = BridgeProc(ctx.exe, 'host')
    f1 = f2 = None
    try:
        host.hello()
        assert host.host(port, confirm=False)[0] == 'lobby'
        f1 = connect_friend(host, port, ctx.exe, 'f1')
        f2 = connect_friend(host, port, ctx.exe, 'f2')
        f1.wait_lobby(min_epoch=host.epoch, expect_member=f2.self_id, timeout=5.0)
        sync_allowed([host, f1, f2])

        # Remove f1.
        host.send(SPRD_REMOVE, struct.pack('<Q', f1.self_id))
        _, eb = f1.wait_frame(lambda t, _: t == SPRB_ERROR, timeout=5.0)
        assert struct.unpack('<I', eb)[0] == SPRD_ERR_REMOVED
        f1.proc.wait(timeout=3.0)

        host.wait_lobby(min_epoch=host.epoch + 1, absent_member=f1.self_id, timeout=5.0)
        f2.wait_lobby(min_epoch=host.epoch, absent_member=f1.self_id, timeout=5.0)
        sync_allowed([host, f2])
        # Nothing says when f2's helper has read its new list, and until then it drops this. So again, as the game does.
        for left in range(19, -1, -1):
            host.send_msg(f2.self_id, b'still-here')
            try:
                f2.expect_msg(host.self_id, b'still-here', timeout=0.2)
                break
            except TimeoutError:
                if not left:
                    raise

        # Host shuts down -> f2 receives LOBBY_GONE and exits cleanly.
        t0 = time.monotonic()
        host.shutdown(timeout=2.0)
        assert time.monotonic() - t0 < 1.0
        f2.wait_frame(lambda t, _: t == SPRB_LOBBY_GONE, timeout=4.0)
        f2.proc.wait(timeout=3.0)
    finally:
        for p in (f1, f2, host):
            if p:
                p.close()


def test_helper_killed(ctx):
    """Run friend-killed and host-killed timeout checks concurrently (~9 s total)."""
    port_a, port_b = free_udp_port(), free_udp_port()
    host_a = BridgeProc(ctx.exe, 'host_a')
    host_b = BridgeProc(ctx.exe, 'host_b')
    f_a = f_b = None
    try:
        host_a.hello()
        assert host_a.host(port_a)[0] == 'lobby'
        f_a = connect_friend(host_a, port_a, ctx.exe, 'f_a')

        host_b.hello()
        assert host_b.host(port_b)[0] == 'lobby'
        f_b = connect_friend(host_b, port_b, ctx.exe, 'f_b')

        # Hard-kill f_a (host_a must emit PEER_LOST + updated LOBBY_STATE after 8 s)
        # and hard-kill host_b (f_b must emit SPRD_ERR_LOST after 8 s).
        f_a.proc.kill()
        f_a.proc.wait(timeout=2.0)
        host_b.proc.kill()
        host_b.proc.wait(timeout=2.0)

        host_a.wait_frame(lambda t, b: t == SPRB_PEER_LOST and struct.unpack('<Q', b)[0] == f_a.self_id, timeout=12.0)
        host_a.wait_lobby(min_epoch=host_a.epoch + 1, absent_member=f_a.self_id, timeout=4.0)

        _, eb = f_b.wait_frame(lambda t, _: t == SPRB_ERROR, timeout=12.0)
        assert struct.unpack('<I', eb)[0] == SPRD_ERR_LOST
        f_b.proc.wait(timeout=3.0)
    finally:
        for p in (f_a, f_b, host_a, host_b):
            if p:
                p.close(check_silent=False)


def test_exit_signals_leave_the_goodbye_to_the_game(ctx):
    """Steam's "Exit game" signals the helper together with the game, which still has to say goodbye through it."""
    if WIN:
        return
    port = free_udp_port()
    host = BridgeProc(ctx.exe, 'host')
    f1 = None
    try:
        host.hello()
        assert host.host(port)[0] == 'lobby'
        f1 = connect_friend(host, port, ctx.exe, 'f1')
        for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
            f1.proc.send_signal(sig)
        time.sleep(0.5)
        assert f1.proc.poll() is None, 'the helper ended before the game did'
        f1.proc.stdin.close()
        assert f1.proc.wait(timeout=1.0) == 0
        host.wait_lobby(min_epoch=host.epoch + 1, absent_member=f1.self_id, timeout=2.0)   # by its goodbye, not after 8 s
    finally:
        for p in (f1, host):
            if p:
                p.close()


def test_game_pipe_closed_frees_port_within_1s(ctx):
    port = free_udp_port()
    host = BridgeProc(ctx.exe, 'host')
    f1 = None
    try:
        host.hello()
        assert host.host(port)[0] == 'lobby'
        f1 = connect_friend(host, port, ctx.exe, 'f1')

        t0 = time.monotonic()
        host.proc.stdin.close()
        rc = host.proc.wait(timeout=1.0)
        dt = time.monotonic() - t0
        assert rc == 0 and dt < 1.0, f'host exited slowly or non-zero: rc={rc} dt={dt:.3f}s'

        # Port must be bindable immediately after exit (within 1 s of closing stdin).
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            if WIN and hasattr(socket, 'SO_EXCLUSIVEADDRUSE'):
                probe.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
            probe.bind(('127.0.0.1', port))
        assert time.monotonic() - t0 < 1.0

        # Friend should have received LOBBY_GONE from direct_quit's goodbye.
        f1.wait_frame(lambda t, _: t == SPRB_LOBBY_GONE, timeout=3.0)
        f1.proc.wait(timeout=3.0)
    finally:
        for p in (f1, host):
            if p:
                p.close()


def test_port_in_use(ctx):
    port = free_udp_port()
    h1 = BridgeProc(ctx.exe, 'h1')
    h2 = BridgeProc(ctx.exe, 'h2')
    try:
        h1.hello()
        assert h1.host(port)[0] == 'lobby'

        h2.hello()
        kind, val = h2.host(port)
        assert kind == 'error' and val == SPRD_ERR_PORT_USED, f'expected PORT_USED, got {kind} {val}'
        h2.proc.wait(timeout=2.0)
    finally:
        h2.close()
        h1.close()


def test_garbage_on_pipe(ctx):
    port = free_udp_port()
    host = BridgeProc(ctx.exe, 'host')
    f1 = None
    try:
        host.hello()
        assert host.host(port)[0] == 'lobby'
        f1 = connect_friend(host, port, ctx.exe, 'f1')

        t0 = time.monotonic()
        host.send_raw(b'GARBAGE_NOT_A_FRAME_1234567890')
        host.proc.wait(timeout=1.0)
        assert time.monotonic() - t0 < 1.0

        f1.wait_frame(lambda t, _: t == SPRB_LOBBY_GONE, timeout=3.0)
        f1.proc.wait(timeout=3.0)
    finally:
        for p in (f1, host):
            if p:
                p.close()


def test_slow_reader_and_blocked_pipe(ctx):
    port = free_udp_port()
    host = BridgeProc(ctx.exe, 'host')
    f1 = f2 = None
    try:
        host.hello()
        assert host.host(port)[0] == 'lobby'
        f1 = connect_friend(host, port, ctx.exe, 'f1')
        f2 = connect_friend(host, port, ctx.exe, 'f2')
        f1.wait_lobby(min_epoch=host.epoch, expect_member=f2.self_id, timeout=5.0)
        sync_allowed([host, f1, f2])

        # Part A: slow reader on f1 while host floods RECV_MSG + changes lobby state (removes f2).
        # Flood enough messages BEFORE removing f2 so f1's OS pipe and RECV_MSG queue actually fill while allowed.
        f1.pause_ev.clear()
        payload = bytes(range(256)) * 12   # 3072 bytes per message
        for i in range(210):
            host.send_msg(f1.self_id, payload)
            if i == 60:
                # Verify host <-> f2 network is NOT stalled while f1's pipe is full.
                host.send_msg(f2.self_id, b'unblocked-f2')
                f2.expect_msg(host.self_id, b'unblocked-f2', timeout=3.0)
            if i == 150:
                host.send(SPRD_REMOVE, struct.pack('<Q', f2.self_id))
                host.wait_lobby(min_epoch=host.epoch + 1, absent_member=f2.self_id, timeout=4.0)
                # Re-authorize f1 on the new epoch so messages 151..209 keep flooding onto the wire.
                host.set_allowed([f1.self_id])
        time.sleep(0.35)
        f1.pause_ev.set()
        # State frame MUST NOT have been dropped for RECV_MSG.
        f1.wait_lobby(min_epoch=host.epoch, absent_member=f2.self_id, timeout=5.0)

        sync_allowed([host, f1])
        time.sleep(0.15)
        # Part B: pipe blocked completely for 5 s -> f1 helper exits on its own.
        f1.pause_ev.clear()
        stop_feed = threading.Event()

        def feeder():
            while not stop_feed.is_set() and f1.proc.poll() is None:
                try:
                    host.send_msg(f1.self_id, payload)
                except OSError:
                    break
                time.sleep(0.02)

        t0 = time.monotonic()
        th = threading.Thread(target=feeder, daemon=True)
        th.start()
        try:
            f1.proc.wait(timeout=9.0)
        finally:
            stop_feed.set()
            th.join(timeout=2.0)
        dt = time.monotonic() - t0
        assert 4.5 <= dt <= 9.0, f'blocked pipe exit time out of range: {dt:.2f}s'
    finally:
        for p in (f1, f2, host):
            if p:
                p.close(check_silent=False)


def test_garbage_udp_flood_while_playing(ctx):
    port = free_udp_port()
    host = BridgeProc(ctx.exe, 'host')
    f1 = None
    try:
        host.hello()
        assert host.host(port)[0] == 'lobby'
        f1 = connect_friend(host, port, ctx.exe, 'f1')
        sync_allowed([host, f1])

        stop_flood = threading.Event()
        flood_ready = threading.Event()
        flood_sent = [0]
        rng = random.Random(9001)
        garbage_pool = [rng.randbytes(sz) for sz in (1, 8, 56, 128, 1200, 1350) for _ in range(8)]

        def flooder():
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
                s.bind(('127.0.0.1', 0))
                i = 0
                while not stop_flood.is_set() and flood_sent[0] < 5000:
                    s.sendto(garbage_pool[i % len(garbage_pool)], ('127.0.0.1', port))
                    i += 1
                    flood_sent[0] += 1
                    if flood_sent[0] == 500:
                        flood_ready.set()
                flood_ready.set()

        th = threading.Thread(target=flooder, daemon=True)
        th.start()
        assert flood_ready.wait(timeout=3.0), 'flooder did not reach 500 packets'
        got = 0
        for i in range(40):
            msg = f'under-flood-{i:03d}'.encode() + (b'x' * (1200 if i % 5 == 0 else 20))
            host.send_msg(f1.self_id, msg)
            f1.expect_msg(host.self_id, msg, timeout=4.0)
            f1.send_msg(host.self_id, msg)
            host.expect_msg(f1.self_id, msg, timeout=4.0)
            got += 1
        stop_flood.set()
        th.join(timeout=3.0)
        assert got == 40 and flood_sent[0] >= 500, f'got={got} flood={flood_sent[0]}'
    finally:
        for p in (f1, host):
            if p:
                p.close()


def test_udp_proxy_faults_seeded(ctx):
    scenarios = [
        ('loss_and_dropped_handshake', dict(seed=101, loss=0.10, drop_first_s2c=1, drop_second_s2c=1)),
        ('delay_and_reorder', dict(seed=202, delay_ms=(5.0, 35.0))),
        ('duplicates', dict(seed=303, dup_prob=0.5, delay_ms=(1.0, 10.0))),
        ('changed_source_port', dict(seed=404, spoof_port_after=3)),
    ]
    if not ctx.stub:
        scenarios.append(('bit_flips', dict(seed=505, flip_prob=0.25, delay_ms=(2.0, 12.0))))
    else:
        print('  [skip] proxy bit_flips: stub core has no cryptographic authentication (real core only)')

    for label, kw in scenarios:
        port = free_udp_port()
        proxy = UdpProxy(port, max_size=1200, **kw)
        host = BridgeProc(ctx.exe, f'host_{label}')
        f1 = None
        try:
            host.hello()
            assert host.host(port)[0] == 'lobby'
            f1 = connect_friend(host, port, ctx.exe, f'f1_{label}', proxy_port=proxy.port)
            sync_allowed([host, f1])

            # Send 15 messages host -> friend and 6 messages friend -> host (exercising spoofed source port too).
            delivered_h2f = 0
            for i in range(15):
                msg = f'{label}:h2f:{i}'.encode() + (b'P' * (2400 if i % 4 == 0 else 40))
                host.send_msg(f1.self_id, msg)
                try:
                    f1.expect_msg(host.self_id, msg, timeout=1.2)
                    delivered_h2f += 1
                except TimeoutError:
                    if kw.get('loss', 0) == 0:
                        raise
            assert delivered_h2f >= (15 if kw.get('loss', 0) == 0 else 6), (
                f'{label}: only {delivered_h2f}/15 host->friend delivered'
            )

            delivered_f2h = 0
            for i in range(6):
                reply = f'{label}:f2h:{i}'.encode() + (b'Q' * (1500 if i == 2 else 32))
                f1.send_msg(host.self_id, reply)
                try:
                    host.expect_msg(f1.self_id, reply, timeout=1.2)
                    delivered_f2h += 1
                except TimeoutError:
                    if kw.get('loss', 0) == 0:
                        raise
            assert delivered_f2h >= (6 if kw.get('loss', 0) == 0 else 2), (
                f'{label}: only {delivered_f2h}/6 friend->host delivered'
            )

            assert not proxy.oversize_seen, f'{label}: datagrams > 1200 bytes seen: {proxy.oversize_seen}'
            if kw.get('spoof_port_after'):
                assert proxy.spoof_sent >= 1, f'{label}: spoofed-port packet did not fire (c2s={proxy.c2s_count})'
            if kw.get('flip_prob'):
                assert proxy.flips_sent >= 1, f'{label}: bit flip did not fire'
        finally:
            for p in (f1, host):
                if p:
                    p.close()
            proxy.close()


def test_real_core_silence_without_secret(ctx):
    if ctx.stub:
        print('  [skip] silence_without_secret: real core only (stub has no crypto gate)')
        return
    port = free_udp_port()
    host = BridgeProc(ctx.exe, 'host_silent')
    try:
        host.hello()
        assert host.host(port)[0] == 'lobby'
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.bind(('127.0.0.1', 0))
            s.settimeout(0.5)
            rng = random.Random(77)
            for sz in (128, 56, 1200, 64, 1200):
                s.sendto(rng.randbytes(sz), ('127.0.0.1', port))
            try:
                data, _ = s.recvfrom(2048)
                raise AssertionError(f'host replied {len(data)} bytes to unauthenticated packets')
            except socket.timeout:
                pass
    finally:
        host.close()


def test_idle_cpu(ctx):
    secs = ctx.idle_seconds
    port = free_udp_port()
    host = BridgeProc(ctx.exe, 'host_idle')
    f1 = None
    try:
        host.hello()
        assert host.host(port)[0] == 'lobby'
        f1 = connect_friend(host, port, ctx.exe, 'f1_idle')
        sync_allowed([host, f1])
        host.send_msg(f1.self_id, b'before-idle')
        f1.expect_msg(host.self_id, b'before-idle', timeout=3.0)

        h_start = process_cpu_seconds(host.proc.pid, getattr(host.proc, '_handle', None))
        f_start = process_cpu_seconds(f1.proc.pid, getattr(f1.proc, '_handle', None))
        t0 = time.monotonic()
        # Drain periodic LOBBY_STATE heartbeats while sleeping so neither pipe fills.
        while time.monotonic() - t0 < secs:
            for p in (host, f1):
                while not p.frames.empty():
                    p.frames.get_nowait()
            time.sleep(0.5)
        wall = time.monotonic() - t0
        h_cpu = process_cpu_seconds(host.proc.pid, getattr(host.proc, '_handle', None)) - h_start
        f_cpu = process_cpu_seconds(f1.proc.pid, getattr(f1.proc, '_handle', None)) - f_start
        h_pct = 100.0 * h_cpu / wall
        f_pct = 100.0 * f_cpu / wall
        print(f'  idle {wall:.1f}s: host CPU {h_cpu:.3f}s ({h_pct:.3f}%), friend CPU {f_cpu:.3f}s ({f_pct:.3f}%)')

        # Still alive and responsive after the idle period.
        host.send_msg(f1.self_id, b'after-idle')
        f1.expect_msg(host.self_id, b'after-idle', timeout=3.0)
        assert h_pct < 1.0 and f_pct < 1.0, f'idle CPU too high: host={h_pct:.2f}% friend={f_pct:.2f}%'
    finally:
        for p in (f1, host):
            if p:
                p.close()


def test_route_table_unit(ctx):
    """Unit-test the bounded 16-entry host IP_PKTINFO route table (direct_route.h)."""
    src = ctx.out_dir / 'route_table_test.c'
    exe = ctx.out_dir / f'route_table_test{SUFFIX}'
    src.write_text(r'''
#include <assert.h>
#include <stdio.h>
#include "direct_route.h"

int main(void) {
    DirectRouteTable t;
    direct_route_init(&t);

    DirectAddr r1 = {0x0a000001u, 40001}, r2 = {0x0a000002u, 40002}, r3 = {0x0a000003u, 40003};
    DirectLocal l1 = {0xc0a8010au, 3, 1}, l2 = {0x0a080005u, 7, 1}, l3 = {0xc0a8010bu, 4, 1}, got;

    // Missing entry -> lookup returns 0 (caller falls back to plain sendto).
    assert(!direct_route_lookup(&t, &r1, &got));

    // Insert and retrieve.
    direct_route_remember(&t, &r1, &l1);
    direct_route_remember(&t, &r2, &l2);
    assert(direct_route_lookup(&t, &r1, &got) && got.local_addr == l1.local_addr && got.ifindex == l1.ifindex);
    assert(direct_route_lookup(&t, &r2, &got) && got.local_addr == l2.local_addr && got.ifindex == l2.ifindex);

    // Update existing peer with a new local address/interface.
    direct_route_remember(&t, &r2, &l3);
    assert(direct_route_lookup(&t, &r2, &got) && got.local_addr == l3.local_addr && got.ifindex == l3.ifindex);

    // Fill remaining 14 slots and 20 more entries while periodically renewing r1 and r2:
    // LRU eviction must drop idle entries and NEVER evict actively renewed peers.
    for (uint32_t i = 0; i < 34; i++) {
        DirectAddr tmp = {0xac100001u + i, (uint16_t)(50000 + i)};
        DirectLocal loc = {0xc0a80101u, 2, 1};
        direct_route_remember(&t, &tmp, &loc);
        if (i % 4 == 0) {
            assert(direct_route_lookup(&t, &r1, &got));
            assert(direct_route_lookup(&t, &r2, &got));
        }
    }
    assert(direct_route_lookup(&t, &r1, &got) && got.local_addr == l1.local_addr && got.ifindex == l1.ifindex);
    assert(direct_route_lookup(&t, &r2, &got) && got.local_addr == l3.local_addr && got.ifindex == l3.ifindex);
    // Earliest idle entry was evicted.
    DirectAddr evicted = {0xac100001u, 50000};
    assert(!direct_route_lookup(&t, &evicted, &got));
    // Invalid local info is ignored.
    DirectLocal invalid = {0, 0, 0};
    direct_route_remember(&t, &r3, &invalid);
    assert(!direct_route_lookup(&t, &r3, &got));
    return 0;
}
''', encoding='utf-8')
    subprocess.run([ctx.cc, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                    '-I', str(DIRECT_DIR), '-I', str(RT / 'platform'), str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=5)


def test_inherited_fds_closed(ctx):
    """Linux: extra inherited descriptors (both low and >= 5) must be closed before socket/frame I/O."""
    if WIN:
        print('  [skip] inherited_fds_closed: Linux only (Windows uses PROC_THREAD_ATTRIBUTE_HANDLE_LIST)')
        return
    leak_path = ctx.out_dir / 'leaked_fd_probe.txt'
    fd = os.open(str(leak_path), os.O_CREAT | os.O_RDWR | os.O_TRUNC, 0o600)
    # Also dup onto a high fd (>= 5) so close_inherited_from(5) itself is exercised, not just dup2 onto 3/4.
    fd_hi = 17
    while True:
        try:
            os.fstat(fd_hi)
            fd_hi += 1
        except OSError:
            break
    os.dup2(fd, fd_hi)
    os.set_inheritable(fd, True)
    os.set_inheritable(fd_hi, True)
    host = None
    try:
        host = BridgeProc(ctx.exe, 'host_fdleak', close_fds=False)
        host.hello()
        assert host.host(free_udp_port())[0] == 'lobby'
        fd_dir = Path(f'/proc/{host.proc.pid}/fd')
        try:
            fd_paths = sorted(fd_dir.iterdir(), key=lambda x: int(x.name))
        except PermissionError:
            print('  [skip] inherited_fds_closed: /proc/<pid>/fd is unreadable because the sandbox sets PR_SET_DUMPABLE=0 (requires root)')
            return
        entries = {}
        denied = 0
        for p in fd_paths:
            try:
                entries[int(p.name)] = os.readlink(p)
            except PermissionError:
                denied += 1
            except OSError:
                pass
        if not entries and denied:
            print('  [skip] inherited_fds_closed: /proc/<pid>/fd is unreadable because the sandbox sets PR_SET_DUMPABLE=0 (requires root)')
            return
        for num, target in entries.items():
            assert 'leaked_fd_probe.txt' not in target, f'helper kept inherited fd {num} -> {target}'
        # Only 0/1/2 (/dev/null), 3/4 (private pipes), and 5 (UDP socket) should remain open.
        assert set(entries.keys()) <= {0, 1, 2, 3, 4, 5}, f'unexpected open fds: {entries}'
        for i in (0, 1, 2):
            assert entries.get(i) == '/dev/null', f'fd {i} not /dev/null: {entries.get(i)}'
    finally:
        if host:
            host.close()
        os.close(fd_hi)
        os.close(fd)
        if leak_path.exists():
            leak_path.unlink()


def compile_unsigned_probe_dll(cc, out_dir):
    """Build a tiny unsigned Windows DLL in out_dir to test ProcessSignaturePolicy (MicrosoftSignedOnly)."""
    src = out_dir / 'unsigned_probe.c'
    dll = out_dir / 'unsigned_probe.dll'
    if dll.is_file():
        return dll
    src.write_text('int probe_sym(void) { return 42; }\n', encoding='utf-8')
    subprocess.run([cc, '-shared', '-O2', str(src), '-o', str(dll)], check=True)
    return dll


def test_sandbox_inside(ctx):
    probe_write = ctx.out_dir / 'sandbox_must_not_create.tmp'
    if probe_write.exists():
        probe_write.unlink()

    if WIN:
        unsigned_dll = compile_unsigned_probe_dll(ctx.cc, ctx.out_dir)

        # 1. Normal sandboxed helper: assert all wanted steps applied + verified in kernel + behavioral probes.
        port = free_udp_port()
        host = BridgeProc(ctx.exe, 'host_sb')
        try:
            host.hello()
            assert host.host(port)[0] == 'lobby'
            plat, wanted, applied, _, _, _ = host.sandbox_probe(DIRECT_SB_OP_QUERY)
            assert plat == 1
            active = [n for bit, n in WIN_SB_NAMES if applied & bit]
            missing = [n for bit, n in WIN_SB_NAMES if (wanted & bit) and not (applied & bit)]
            print(f'  windows sandbox applied ({applied:#x}/{wanted:#x}): {", ".join(active)}' +
                  (f' | unavailable: {", ".join(missing)}' if missing else ''))
            assert applied == wanted, f'not all wanted Windows sandbox steps applied: {applied:#x} != {wanted:#x} (missing {missing})'

            # Verify actual Windows kernel state directly (catches a lying applied bitmask).
            _, _, _, _, _, k_mask = host.sandbox_probe(DIRECT_SB_OP_WIN_VERIFY)
            k_missing = [n for bit, n in WIN_SB_NAMES if (wanted & bit) and not (k_mask & bit)]
            assert k_mask == wanted, f'Windows kernel mitigation mismatch: {k_mask:#x} != {wanted:#x} (missing {k_missing})'

            _, _, _, _, w_blk, w_err = host.sandbox_probe(DIRECT_SB_OP_WRITE_FILE, str(probe_write))
            _, _, _, _, r_blk, r_err = host.sandbox_probe(DIRECT_SB_OP_OPEN_FILE, str(ctx.exe))
            _, _, _, _, p_blk, p_err = host.sandbox_probe(DIRECT_SB_OP_SPAWN_PROC, 'cmd.exe /c exit 0')
            _, _, _, _, x_blk, x_err = host.sandbox_probe(DIRECT_SB_OP_EXTRA, '')
            _, _, _, _, d_blk, d_err = host.sandbox_probe(DIRECT_SB_OP_WIN_LOAD_DLL, str(unsigned_dll))
            _, _, _, _, j_blk, j_err = host.sandbox_probe(DIRECT_SB_OP_WIN_JOB_LOCK, '')
            print(f'  windows probes: write={w_blk}(err={w_err}), read={r_blk}(err={r_err}), '
                  f'spawn={p_blk}(err={p_err}), rwx={x_blk}(err={x_err}), unsigned_dll={d_blk}(err={d_err}), '
                  f'job_lock={j_blk}(err={j_err})')
            assert w_blk == 1 and w_err == 5 and not probe_write.exists(), (
                f'sandbox allowed file creation/write (blk={w_blk} err={w_err})'
            )
            assert p_blk == 1 and p_err == 367, (
                f'ProcessChildProcessPolicy did not block CreateProcessW (blk={p_blk} err={p_err})'
            )
            assert x_blk == 1 and x_err == 1655, (
                f'ProcessDynamicCodePolicy did not block RWX VirtualAlloc (blk={x_blk} err={x_err})'
            )
            assert d_blk == 1 and d_err == 577, (
                f'ProcessSignaturePolicy did not block unsigned DLL load (blk={d_blk} err={d_err})'
            )
            assert j_blk == 1 and j_err == 5, (
                f'Job Object handle allowed modification or lost flags (blk={j_blk} err={j_err})'
            )
        finally:
            host.close()

        # 2. Job Object ActiveProcessLimit=1 by itself (with ProcessChildProcessPolicy skipped).
        env_no_child = dict(os.environ, SPRD_TEST_SKIP_CHILD_POLICY='1')
        host_job = BridgeProc(ctx.exe, 'host_sb_job', env=env_no_child)
        try:
            host_job.hello()
            assert host_job.host(free_udp_port())[0] == 'lobby'
            _, _, _, _, _, k_mask = host_job.sandbox_probe(DIRECT_SB_OP_WIN_VERIFY)
            assert not (k_mask & (1 << 4)), 'expected NO_CHILD skipped for standalone job probe'
            _, _, _, _, jp_blk, jp_err = host_job.sandbox_probe(DIRECT_SB_OP_SPAWN_PROC, 'cmd.exe /c exit 0')
            print(f'  windows job-only spawn probe (no child policy): blocked={jp_blk}(err={jp_err})')
            assert jp_blk == 1 and jp_err == 1816, (
                f'Job Object ActiveProcessLimit=1 failed to block child process by itself (blk={jp_blk} err={jp_err})'
            )
        finally:
            host_job.close()

        # A process that keeps its normal integrity level does not serve the network.
        env_level = dict(os.environ, SPRD_TEST_SKIP_LOW_INTEGRITY='1')
        host_low = BridgeProc(ctx.exe, 'host_sb_low', env=env_level)
        try:
            host_low.hello()
            assert host_low.host(free_udp_port()) == ('error', SPRD_ERR_SANDBOX), 'served without low integrity'
        finally:
            host_low.close()

        # 3. Strict handle check behavioral probe (invalid handle to SetEvent must terminate silently).
        host_hdl = BridgeProc(ctx.exe, 'host_sb_hdl')
        try:
            host_hdl.hello()
            assert host_hdl.host(free_udp_port())[0] == 'lobby'
            host_hdl.send(SPRD_TEST_SANDBOX_REQ, struct.pack('<II', DIRECT_SB_OP_WIN_BAD_HANDLE, 0))
            rc = host_hdl.proc.wait(timeout=3.0)
            print(f'  windows strict-handle probe: rc={rc} (terminated silently)')
            assert rc != 0, 'ProcessStrictHandleCheckPolicy did not terminate on invalid handle reference'
        finally:
            host_hdl.close(check_silent=False)
    else:
        def start_linux_host(tag):
            p = BridgeProc(ctx.exe, tag)
            p.hello()
            assert p.host(free_udp_port())[0] == 'lobby'
            return p

        host = start_linux_host('host_sb_q')
        try:
            plat, wanted, applied, _, _, _ = host.sandbox_probe(DIRECT_SB_OP_QUERY)
            assert plat == 2
            active = [n for bit, n in LIN_SB_NAMES if applied & bit]
            missing = [n for bit, n in LIN_SB_NAMES if (wanted & bit) and not (applied & bit)]
            print(f'  linux sandbox applied ({applied:#x}/{wanted:#x}): {", ".join(active)}' +
                  (f' | unavailable: {", ".join(missing)}' if missing else ''))
            assert applied == wanted, f'not all wanted Linux sandbox steps applied: {applied:#x} != {wanted:#x} (missing {missing})'

            status = Path(f'/proc/{host.proc.pid}/status').read_text(encoding='utf-8')
            assert 'NoNewPrivs:\t1' in status, 'NoNewPrivs not 1 in /proc/pid/status'
            assert 'Seccomp:\t2' in status, 'Seccomp not 2 in /proc/pid/status'

            # Verify RLIMIT_CORE==0 and that benign self-calls still succeed (prctl is denied by seccomp).
            _, _, _, _, _, vmask = host.sandbox_probe(DIRECT_SB_OP_LIN_VERIFY)
            want_v = (1 << 2) | (1 << 16) | (1 << 17) | (1 << 18)
            assert (vmask & want_v) == want_v, f'linux kernel state verify failed: {vmask:#x} (want {want_v:#x})'

            # Verify unknown syscalls >= 424 return ENOSYS without killing the process.
            _, _, _, _, hi_blk, hi_err = host.sandbox_probe(DIRECT_SB_OP_LIN_HIGH_ENOSYS)
            assert hi_blk == 1, f'syscalls >= 424 did not return ENOSYS (err={hi_err})'
        finally:
            host.close()

        # Probe EVERY denied syscall group (plus architecture checks) in its own child helper process.
        other_pid = str(os.getpid())
        probes = [
            ('write_file', DIRECT_SB_OP_WRITE_FILE, str(probe_write)),
            ('open_file', DIRECT_SB_OP_OPEN_FILE, '/etc/passwd'),
            ('openat2', DIRECT_SB_OP_LIN_OPENAT2, ''),
            ('memfd_create', DIRECT_SB_OP_LIN_MEMFD, ''),
            ('memfd_secret', DIRECT_SB_OP_LIN_MEMFD_SEC, ''),
            ('execve', DIRECT_SB_OP_SPAWN_PROC, '/bin/true'),
            ('execveat', DIRECT_SB_OP_LIN_EXECVEAT, ''),
            ('fork', DIRECT_SB_OP_LIN_FORK, ''),
            ('clone3', DIRECT_SB_OP_LIN_CLONE3, ''),
            ('unlinkat', DIRECT_SB_OP_LIN_UNLINK, str(probe_write)),
            ('fchmodat2', DIRECT_SB_OP_LIN_CHMOD_PATH, str(probe_write)),
            ('fchmod', DIRECT_SB_OP_LIN_CHMOD_FD, ''),
            ('fchown', DIRECT_SB_OP_LIN_CHOWN_FD, ''),
            ('ftruncate', DIRECT_SB_OP_LIN_TRUNCATE, ''),
            ('utimensat', DIRECT_SB_OP_LIN_UTIME, str(probe_write)),
            ('setxattr', DIRECT_SB_OP_LIN_XATTR, str(probe_write)),
            ('ptrace', DIRECT_SB_OP_LIN_PTRACE, ''),
            ('process_vm_writev', DIRECT_SB_OP_LIN_VM_WRITE, other_pid),
            ('kill', DIRECT_SB_OP_LIN_KILL, other_pid),
            ('tkill', DIRECT_SB_OP_LIN_TKILL, other_pid),
            ('tgkill_other', DIRECT_SB_OP_LIN_TGKILL_OTH, other_pid),
            ('rt_sigqueueinfo', DIRECT_SB_OP_LIN_SIGQ, other_pid),
            ('pidfd_open', DIRECT_SB_OP_LIN_PIDFD, ''),
            ('setrlimit', DIRECT_SB_OP_LIN_SETRLIMIT, ''),
            ('prlimit64_set', DIRECT_SB_OP_LIN_PRLIMIT_SET, ''),
            ('prlimit64_other', DIRECT_SB_OP_LIN_PRLIMIT_OTH, other_pid),
            ('mmap_exec', DIRECT_SB_OP_LIN_MMAP_EXEC, ''),
            ('mprotect_exec', DIRECT_SB_OP_LIN_MPROT_EXEC, ''),
            ('pkey_mprotect_exec', DIRECT_SB_OP_LIN_PKEY_EXEC, ''),
            ('socket', DIRECT_SB_OP_EXTRA, ''),
            ('connect', DIRECT_SB_OP_LIN_CONNECT, ''),
            ('bpf', DIRECT_SB_OP_LIN_BPF, ''),
            ('io_uring_setup', DIRECT_SB_OP_LIN_IO_URING, ''),
            ('mount_setattr', DIRECT_SB_OP_LIN_MOUNT, ''),
            ('keyctl', DIRECT_SB_OP_LIN_KEYCTL, ''),
            ('inotify_init1', DIRECT_SB_OP_LIN_INOTIFY, ''),
            ('fanotify_init', DIRECT_SB_OP_LIN_FANOTIFY, ''),
            ('prctl', DIRECT_SB_OP_LIN_PRCTL, ''),
        ]
        if os.uname().machine == 'x86_64':
            probes.extend([
                ('arch_ia32', DIRECT_SB_OP_LIN_ARCH_IA32, ''),
                ('arch_x32', DIRECT_SB_OP_LIN_ARCH_X32, ''),
            ])
        for label, op, arg in probes:
            p = start_linux_host(f'host_sb_{label}')
            try:
                ab = arg.encode('utf-8')
                p.send(SPRD_TEST_SANDBOX_REQ, struct.pack('<II', op, len(ab)) + ab)
                rc = p.proc.wait(timeout=3.0)
                assert rc == -signal.SIGSYS, f'linux probe {label}: expected SIGSYS ({-signal.SIGSYS}), got rc={rc}'
            finally:
                p.close(check_silent=False)
        print(f'  linux seccomp probes: all {len(probes)} denied groups + arch checks killed by SIGSYS (-{signal.SIGSYS})')
        assert not probe_write.exists(), 'sandbox allowed file creation on Linux'


def test_production_refuses_loopback_and_test_frame(ctx):
    if ctx.prod_exe is None:
        print('  [skip] production loopback refusal: real direct_core.c / monocypher.c not present')
        return

    # Test BOTH SPRD_KIND_HOME and SPRD_KIND_INTERNET invitations targeting 127.0.0.1.
    # Refused before io.open() is ever called, so no socket opens and no firewall prompt appears.
    for kind_name, kind in (('home', SPRD_KIND_HOME), ('internet', SPRD_KIND_INTERNET)):
        inv = encode_invite_raw(1, kind, LOOPBACK_IP, 28472)
        p = BridgeProc(ctx.prod_exe, f'prod_loop_{kind_name}')
        try:
            p.hello()
            p.join(inv)
            _, eb = p.wait_frame(lambda t, _: t == SPRB_ERROR, timeout=3.0)
            code = struct.unpack('<I', eb)[0]
            assert code == SPRD_ERR_BAD_INVITE, f'prod {kind_name}: expected BAD_INVITE, got {code}'
            p.proc.wait(timeout=2.0)
        finally:
            p.close()

    # Production build must reject the hidden DIRECT_TEST sandbox frame as malformed.
    p = BridgeProc(ctx.prod_exe, 'prod_test_frame')
    try:
        p.hello()
        p.send(SPRD_TEST_SANDBOX_REQ, struct.pack('<II', DIRECT_SB_OP_QUERY, 0))
        p.proc.wait(timeout=2.0)
    finally:
        p.close()


ALL_TESTS = [
    test_cli_guard_and_silent,
    test_route_table_unit,
    test_inherited_fds_closed,
    test_host_and_1_2_3_friends_all_directions,
    test_invitations_and_reuse,
    test_knock_and_answer,
    test_remove_and_host_exits,
    test_helper_killed,
    test_exit_signals_leave_the_goodbye_to_the_game,
    test_game_pipe_closed_frees_port_within_1s,
    test_port_in_use,
    test_garbage_on_pipe,
    test_slow_reader_and_blocked_pipe,
    test_garbage_udp_flood_while_playing,
    test_udp_proxy_faults_seeded,
    test_real_core_silence_without_secret,
    test_idle_cpu,
    test_sandbox_inside,
    test_production_refuses_loopback_and_test_frame,
]


class Ctx:
    def __init__(self, cc, exe, prod_exe, out_dir, stub, idle_seconds):
        self.cc = cc
        self.exe = exe
        self.prod_exe = prod_exe
        self.out_dir = out_dir
        self.stub = stub
        self.idle_seconds = idle_seconds


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--cc', required=True, help='C compiler path (e.g. clang or gcc)')
    ap.add_argument('--stub', action='store_true', help='link tests/direct_stub_core.c instead of real direct_core.c')
    ap.add_argument('--out', type=Path, default=None,
                    help='output directory for compiled test binaries (default: temporary folder)')
    ap.add_argument('--idle-seconds', type=int, default=5, help='duration of the idle CPU test (default 5)')
    ap.add_argument('--filter', default='', help='run only tests whose name contains this substring')
    args = ap.parse_args()

    real_available = (DIRECT_DIR / 'direct_core.c').is_file() and MONO_C.is_file()
    if not args.stub and not real_available:
        sys.exit('direct_core.c or monocypher.c not found; pass --stub to test with tests/direct_stub_core.c')

    mode = 'stub' if args.stub else 'real core'
    tmp_ctx = None if args.out else tempfile.TemporaryDirectory(prefix='spr-direct-net-')
    out_dir = args.out.resolve() if args.out else Path(tmp_ctx.name)
    try:
        print(f'direct_net_test: compiling ({mode}) with {args.cc} -> {out_dir}', flush=True)
        exe = compile_bridge(args.cc, out_dir, stub=args.stub, test_mode=True)
        prod_exe = compile_bridge(args.cc, out_dir, stub=False, test_mode=False) if real_available else None

        ctx = Ctx(args.cc, exe, prod_exe, out_dir, args.stub, args.idle_seconds)
        passed = 0
        failed = []
        for fn in ALL_TESTS:
            if args.filter and args.filter not in fn.__name__:
                continue
            t0 = time.monotonic()
            print(f'[RUN ] {fn.__name__}', flush=True)
            try:
                fn(ctx)
                dt = time.monotonic() - t0
                print(f'[PASS] {fn.__name__} ({dt:.2f}s)', flush=True)
                passed += 1
            except Exception as exc:
                dt = time.monotonic() - t0
                print(f'[FAIL] {fn.__name__} ({dt:.2f}s): {exc!r}', flush=True)
                failed.append((fn.__name__, exc))

        print(f'\ndirect_net_test ({mode}): {passed} passed, {len(failed)} failed')
        return 1 if failed else 0
    finally:
        if tmp_ctx is not None:
            tmp_ctx.cleanup()


if __name__ == '__main__':
    raise SystemExit(main())
