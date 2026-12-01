#!/usr/bin/env python3
"""Real-kernel FUSE integration tests for StratumFS.

Every test mounts the stratumfs binary on a fresh image in its own temporary
directory and exercises it only through ordinary system calls on the mount.
Fault and crash injection reach the daemon through the STRAND_* environment
variables of the device (docs/device.md).

  python3 tests/integration_test.py --binary build/stratumfs [--sanitized]
      [--only NAME ...]
  python3 tests/integration_test.py --binary build/stratumfs --campaign
      --seeds 1 2 3 --rounds 100

Exit status: 0 all passed, 1 a test failed, 2 FUSE unavailable (BLOCKED:
nothing was run, and nothing is reported as passed).

Hangs: a FUSE request blocked inside the daemon cannot be interrupted from
the client side, so a watchdog kills the daemon at each test's deadline. The
kernel then fails the blocked call with ENOTCONN and the test is reported as
TIMEOUT.
"""
import argparse
import ctypes
import errno
import os
import random
import shlex
import shutil
import signal
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time
import traceback
import zlib

MOUNT_DEADLINE = 15.0
UNMOUNT_DEADLINE = 15.0
TEST_DEADLINE = 120.0
PAYLOAD = 65536 - 40          # bytes of file data per DATA block
WRITE_ATTEMPTS = 32           # retry budget (WRITE_ATTEMPTS in src/store.h)
DEAD = (errno.ENOTCONN, errno.ECONNABORTED)
SANITIZER_EXIT = (86, 87)     # ASAN_OPTIONS / UBSAN_OPTIONS exitcode (Makefile)
EXTRA_ARGS = []               # --daemon-args: prepended to every daemon's options


class TestFailure(Exception):
    pass


class Blocked(Exception):
    pass


class ShortWrite(Exception):
    """pwrite returned fewer bytes than requested. The kernel splits a large
    write into several FUSE requests (separate StratumFS transactions); a
    short count means a later request failed, here because the daemon died."""
    def __init__(self, done):
        super().__init__(done)
        self.done = done


def expect(cond, msg):
    if not cond:
        raise TestFailure(msg)


def expect_errno(code, fn, *args):
    try:
        fn(*args)
    except OSError as e:
        if e.errno != code:
            raise TestFailure(f'{fn.__name__}{args}: expected {errno.errorcode[code]}, '
                              f'got {errno.errorcode.get(e.errno, e.errno)}') from None
        return
    raise TestFailure(f'{fn.__name__}{args}: expected {errno.errorcode[code]}, but it succeeded')


class Daemon:
    """One stratumfs process serving one mount point."""
    registry = set()

    def __init__(self, ctx, env=None, args=()):
        self.ctx = ctx
        self.env = dict(os.environ)
        for k in list(self.env):
            if k.startswith('STRAND_'):
                del self.env[k]
        self.env.update(ctx.sanitizer_env)
        self.env.update(env or {})
        self.args = EXTRA_ARGS + list(args)
        self.proc = None

    def start(self, expect_mount=True):
        log = open(self.ctx.log_path, 'ab')
        log.write(f'--- start {self.args} {sorted((k, v) for k, v in self.env.items() if k.startswith("STRAND_"))}\n'.encode())
        log.flush()
        self.proc = subprocess.Popen([self.ctx.binary, *self.args, self.ctx.image, self.ctx.mnt, '-f'],
                                     env=self.env, stdout=log, stderr=subprocess.STDOUT)
        log.close()
        Daemon.registry.add(self)
        if not expect_mount:
            return self
        deadline = time.monotonic() + MOUNT_DEADLINE
        while time.monotonic() < deadline:
            if os.path.ismount(self.ctx.mnt):
                return self
            if self.proc.poll() is not None:
                raise TestFailure(f'daemon exited with {self.proc.returncode} before mounting')
            time.sleep(0.005)
        self.kill()
        raise TestFailure('mount deadline exceeded')

    def wait_exit(self, timeout=MOUNT_DEADLINE):
        """For daemons expected to fail at startup: their exit status."""
        try:
            return self.proc.wait(timeout=timeout)
        finally:
            Daemon.registry.discard(self)

    def stop(self):
        """Unmount cleanly; returns the daemon's exit status."""
        deadline = time.monotonic() + UNMOUNT_DEADLINE
        while is_mounted(self.ctx.mnt) and time.monotonic() < deadline:
            r = subprocess.run(['fusermount3', '-u', self.ctx.mnt], capture_output=True, timeout=UNMOUNT_DEADLINE)
            if r.returncode != 0:
                time.sleep(0.05)
        try:
            code = self.proc.wait(timeout=max(0.1, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            self.kill()
            raise TestFailure('unmount deadline exceeded') from None
        Daemon.registry.discard(self)
        self.ctx.check_sanitizer(code)
        return code

    def kill(self):
        if self.proc and self.proc.poll() is None:
            self.proc.kill()
        if self.proc:
            try:
                self.proc.wait(timeout=UNMOUNT_DEADLINE)
            except subprocess.TimeoutExpired:
                pass
        lazy_unmount(self.ctx.mnt)
        Daemon.registry.discard(self)

    def reap_after_crash(self):
        """The daemon killed itself (crash injection): expect SIGKILL."""
        try:
            code = self.proc.wait(timeout=UNMOUNT_DEADLINE)
        except subprocess.TimeoutExpired:
            self.kill()
            raise TestFailure('daemon did not die after the injected crash') from None
        lazy_unmount(self.ctx.mnt)
        Daemon.registry.discard(self)
        return code


def is_mounted(mnt):
    """True while mnt is in the mount table. Unlike os.path.ismount this also
    sees a dead FUSE mount, whose stat() fails with ENOTCONN."""
    target = os.path.realpath(mnt).replace(' ', '\\040')
    with open('/proc/self/mounts') as f:
        return any(line.split()[1] == target for line in f)


def lazy_unmount(mnt):
    for _ in range(100):
        if not is_mounted(mnt):
            return
        subprocess.run(['fusermount3', '-u', '-z', mnt], capture_output=True, timeout=UNMOUNT_DEADLINE)
        time.sleep(0.01)


class Context:
    def __init__(self, binary, sanitized, name):
        self.binary = binary
        self.sanitized = sanitized
        self.dir = tempfile.mkdtemp(prefix=f'stratumfs-it-{name}-')
        self.mnt = os.path.join(self.dir, 'mnt')
        os.mkdir(self.mnt)
        self.image = os.path.join(self.dir, 'disk.img')
        self.log_path = os.path.join(self.dir, 'daemon.log')
        self.san_dir = os.path.join(self.dir, 'san')
        os.mkdir(self.san_dir)
        self.sanitizer_env = {}
        if sanitized:
            base = os.path.join(self.san_dir, 'report')
            self.sanitizer_env = {
                'ASAN_OPTIONS': f'detect_leaks=1:halt_on_error=1:exitcode=86:log_path={base}',
                'UBSAN_OPTIONS': f'print_stacktrace=1:halt_on_error=1:exitcode=87:log_path={base}',
            }

    def mount(self, env=None, args=()):
        return Daemon(self, env, args).start()

    def path(self, *parts):
        return os.path.join(self.mnt, *parts)

    def check_sanitizer(self, code):
        reports = [f for f in os.listdir(self.san_dir)] if self.sanitized else []
        if code in SANITIZER_EXIT or reports:
            text = ''.join(open(os.path.join(self.san_dir, f)).read() for f in reports)
            raise TestFailure(f'sanitizer finding (daemon exit {code}):\n{text[:4000]}')

    def log_tail(self, n=30):
        try:
            lines = open(self.log_path, errors='replace').read().splitlines()
        except OSError:
            return '(no daemon output)'
        return '\n'.join('    | ' + l for l in lines[-n:])

    def cleanup(self):
        for d in list(Daemon.registry):
            d.kill()
        lazy_unmount(self.mnt)
        if is_mounted(self.mnt):
            print(f'    warning: {self.mnt} still mounted; leaving {self.dir}', file=sys.stderr)
            return
        shutil.rmtree(self.dir, ignore_errors=True)


def tree(root):
    """{relative path: None for a directory, bytes for a file}."""
    out = {}
    for dirpath, dirnames, filenames in os.walk(root):
        rel = os.path.relpath(dirpath, root)
        for d in dirnames:
            out[os.path.normpath(os.path.join(rel, d))] = None
        for f in filenames:
            with open(os.path.join(dirpath, f), 'rb') as fh:
                out[os.path.normpath(os.path.join(rel, f))] = fh.read()
    return out


def write_file(path, data, mode='wb'):
    with open(path, mode, buffering=0) as f:
        f.write(data)


def read_file(path):
    with open(path, 'rb') as f:
        return f.read()


def initialized(ctx, populate=None):
    """Mount a fresh image, optionally populate it, unmount cleanly."""
    d = ctx.mount()
    if populate:
        populate()
    expect(d.stop() == 0, 'clean unmount exit status')


# --------------------------------------------------------------- namespace

def t_namespace_basic(ctx):
    d = ctx.mount()
    os.makedirs(ctx.path('a', 'b', 'c'))
    write_file(ctx.path('a', 'f1'), b'one')
    write_file(ctx.path('a', 'b', 'f2'), b'two')
    expect(sorted(os.listdir(ctx.path('a'))) == ['b', 'f1'], 'listdir /a')
    expect(sorted(os.listdir(ctx.mnt)) == ['a'], 'listdir /')
    expect(stat.S_ISDIR(os.stat(ctx.path('a', 'b')).st_mode), 'directory type')
    expect(stat.S_ISREG(os.stat(ctx.path('a', 'f1')).st_mode), 'file type')
    expect(os.stat(ctx.path('a')).st_nlink == 3, 'directory link count (., .., b)')
    os.unlink(ctx.path('a', 'f1'))
    os.rmdir(ctx.path('a', 'b', 'c'))
    expect(sorted(os.listdir(ctx.path('a'))) == ['b'], 'after unlink')
    expect(not os.path.exists(ctx.path('a', 'b', 'c')), 'rmdir')
    many = [f'entry-{i:03d}' for i in range(150)]
    for name in many:
        write_file(ctx.path(name), name.encode())
    expect(sorted(os.listdir(ctx.mnt)) == sorted(many + ['a']), 'large directory listing')
    expect(d.stop() == 0, 'unmount')


def t_namespace_errors(ctx):
    d = ctx.mount()
    os.mkdir(ctx.path('dir'))
    os.mkdir(ctx.path('full'))
    write_file(ctx.path('full', 'x'), b'x')
    write_file(ctx.path('file'), b'data')
    expect_errno(errno.EEXIST, os.mkdir, ctx.path('dir'))
    expect_errno(errno.ENOTEMPTY, os.rmdir, ctx.path('full'))
    expect_errno(errno.ENOTDIR, os.rmdir, ctx.path('file'))
    expect_errno(errno.EISDIR, os.unlink, ctx.path('dir'))
    expect_errno(errno.ENOENT, os.open, ctx.path('missing'), os.O_RDONLY)
    expect_errno(errno.ENOENT, os.unlink, ctx.path('missing'))
    expect_errno(errno.ENOTDIR, os.open, ctx.path('file', 'child'), os.O_RDONLY)
    expect_errno(errno.ENOTDIR, os.mkdir, ctx.path('file', 'child'))
    expect_errno(errno.EINVAL, os.rename, ctx.path('dir'), ctx.path('dir', 'inside'))
    expect_errno(errno.EISDIR, os.rename, ctx.path('file'), ctx.path('dir'))
    expect_errno(errno.ENOTDIR, os.rename, ctx.path('dir'), ctx.path('file'))
    expect_errno(errno.ENOTEMPTY, os.rename, ctx.path('dir'), ctx.path('full'))
    expect_errno(errno.ENAMETOOLONG, os.mkdir, ctx.path('n' * 256))
    os.mkdir(ctx.path('n' * 255))
    expect_errno(errno.EISDIR, os.open, ctx.path('dir'), os.O_WRONLY)
    # RENAME_NOREPLACE through renameat2(2).
    libc = ctypes.CDLL(None, use_errno=True)
    AT_FDCWD, RENAME_NOREPLACE = -100, 1
    r = libc.renameat2(AT_FDCWD, ctx.path('file').encode(), AT_FDCWD, ctx.path('full', 'x').encode(),
                       RENAME_NOREPLACE)
    expect(r == -1 and ctypes.get_errno() == errno.EEXIST, 'RENAME_NOREPLACE onto an existing file')
    expect(read_file(ctx.path('full', 'x')) == b'x', 'NOREPLACE left the target alone')
    expect(d.stop() == 0, 'unmount')


def t_rename_recursive(ctx):
    d = ctx.mount()
    os.makedirs(ctx.path('a', 'b', 'c'))
    write_file(ctx.path('a', 'top'), b'top')
    write_file(ctx.path('a', 'b', 'mid'), b'mid' * 1000)
    write_file(ctx.path('a', 'b', 'c', 'deep'), os.urandom(200000))
    before = tree(ctx.path('a'))
    os.rename(ctx.path('a'), ctx.path('z'))
    expect(not os.path.exists(ctx.path('a')), 'old name gone')
    expect(tree(ctx.path('z')) == before, 'subtree moved intact')
    os.mkdir(ctx.path('other'))
    os.rename(ctx.path('z', 'b'), ctx.path('other', 'b2'))
    expect(read_file(ctx.path('other', 'b2', 'mid')) == b'mid' * 1000, 'cross-directory move')
    expect(d.stop() == 0, 'unmount')
    d = ctx.mount()
    expect(read_file(ctx.path('other', 'b2', 'c', 'deep')) == before['b/c/deep'], 'after remount')
    expect(sorted(os.listdir(ctx.path('z'))) == ['top'], 'source after remount')
    expect(d.stop() == 0, 'unmount')


def t_rename_replace(ctx):
    d = ctx.mount()
    write_file(ctx.path('src'), b'source')
    write_file(ctx.path('dst'), b'destination')
    os.rename(ctx.path('src'), ctx.path('dst'))
    expect(read_file(ctx.path('dst')) == b'source' and not os.path.exists(ctx.path('src')), 'replace file')
    os.mkdir(ctx.path('d1'))
    write_file(ctx.path('d1', 'inner'), b'in')
    os.mkdir(ctx.path('d2'))
    os.rename(ctx.path('d1'), ctx.path('d2'))  # onto an empty directory
    expect(read_file(ctx.path('d2', 'inner')) == b'in', 'replace empty directory')
    os.rename(ctx.path('dst'), ctx.path('dst'))  # same name: no-op
    expect(read_file(ctx.path('dst')) == b'source', 'rename to itself')
    expect(d.stop() == 0, 'unmount')


# --------------------------------------------------------------- file data

def t_data_basic(ctx):
    d = ctx.mount()
    write_file(ctx.path('empty'), b'')
    expect(os.stat(ctx.path('empty')).st_size == 0 and read_file(ctx.path('empty')) == b'', 'empty file')
    small = b'hello world'
    write_file(ctx.path('small'), small)
    big = os.urandom(3 * PAYLOAD + 12345)
    with open(ctx.path('big'), 'wb', buffering=0) as f:
        for i in range(0, len(big), 50000):          # sequential, many callbacks
            f.write(big[i:i + 50000])
    expect(read_file(ctx.path('big')) == big, 'sequential multi-chunk write')
    fd = os.open(ctx.path('big'), os.O_RDONLY)
    for off, n in [(PAYLOAD - 100, 200), (2 * PAYLOAD - 1, 2), (0, 3 * PAYLOAD + 12345)]:
        expect(os.pread(fd, n, off) == big[off:off + n], f'read crossing chunk boundary at {off}')
    expect(os.pread(fd, 10, len(big)) == b'', 'read at EOF')
    expect(os.pread(fd, 10, len(big) + 5000) == b'', 'read beyond EOF')
    expect(os.pread(fd, 100, len(big) - 7) == big[-7:], 'short read at end')
    os.close(fd)
    expect(d.stop() == 0, 'unmount')
    d = ctx.mount()
    expect(read_file(ctx.path('big')) == big and read_file(ctx.path('small')) == small, 'after remount')
    expect(d.stop() == 0, 'unmount')


def t_partial_overwrite(ctx):
    d = ctx.mount()
    data = bytearray(os.urandom(3 * PAYLOAD))
    write_file(ctx.path('f'), bytes(data))
    fd = os.open(ctx.path('f'), os.O_RDWR)
    for off, n in [(PAYLOAD - 10, 20), (5, 3), (2 * PAYLOAD - 1, 1), (PAYLOAD, PAYLOAD)]:
        patch = os.urandom(n)
        expect(os.pwrite(fd, patch, off) == n, 'pwrite length')
        data[off:off + n] = patch
    os.close(fd)
    expect(read_file(ctx.path('f')) == bytes(data), 'partial overwrites')
    expect(os.stat(ctx.path('f')).st_size == len(data), 'size unchanged by overwrites')
    expect(d.stop() == 0, 'unmount')
    d = ctx.mount()
    expect(read_file(ctx.path('f')) == bytes(data), 'after remount')
    expect(d.stop() == 0, 'unmount')


def t_sparse_and_truncate(ctx):
    d = ctx.mount()
    fd = os.open(ctx.path('sparse'), os.O_CREAT | os.O_RDWR, 0o644)
    os.pwrite(fd, b'tail', 5 * PAYLOAD + 3)              # far beyond EOF
    expect(os.fstat(fd).st_size == 5 * PAYLOAD + 7, 'size after sparse write')
    expect(os.pread(fd, 2 * PAYLOAD, PAYLOAD) == bytes(2 * PAYLOAD), 'hole reads as zeros')
    expect(os.pread(fd, 8, 5 * PAYLOAD) == b'\0\0\0tail', 'data after hole')
    os.close(fd)
    write_file(ctx.path('t'), b'A' * (PAYLOAD + 100))
    os.truncate(ctx.path('t'), 10)                        # shrink mid-chunk
    expect(read_file(ctx.path('t')) == b'A' * 10, 'shrink')
    os.truncate(ctx.path('t'), PAYLOAD + 50)              # regrow: no stale bytes
    expect(read_file(ctx.path('t')) == b'A' * 10 + bytes(PAYLOAD + 40), 'regrow reads zeros')
    os.truncate(ctx.path('t'), 0)
    expect(read_file(ctx.path('t')) == b'', 'truncate to zero')
    with open(ctx.path('t'), 'r+b', buffering=0) as f:
        f.seek(100)
        f.write(b'X')                                     # write beyond EOF
    expect(read_file(ctx.path('t')) == bytes(100) + b'X', 'gap before write beyond EOF')
    expect(d.stop() == 0, 'unmount')
    d = ctx.mount()
    expect(read_file(ctx.path('t')) == bytes(100) + b'X', 'after remount')
    expect(os.stat(ctx.path('sparse')).st_size == 5 * PAYLOAD + 7, 'sparse size after remount')
    expect(d.stop() == 0, 'unmount')


# ------------------------------------------------------------ file handles

def t_open_after_unlink(ctx):
    d = ctx.mount()
    write_file(ctx.path('f'), b'old contents')
    fd = os.open(ctx.path('f'), os.O_RDWR)
    os.unlink(ctx.path('f'))
    expect(not os.path.exists(ctx.path('f')), 'name removed')
    expect(os.pread(fd, 100, 0) == b'old contents', 'read through open fd after unlink')
    os.pwrite(fd, b'OLD', 0)
    expect(os.pread(fd, 100, 0) == b'OLD contents', 'write through open fd after unlink')
    write_file(ctx.path('f'), b'new file')                # same pathname, new file
    expect(read_file(ctx.path('f')) == b'new file', 'new file at the old name')
    expect(os.pread(fd, 100, 0) == b'OLD contents', 'old handle still names the old file')
    expect(os.fstat(fd).st_ino != os.stat(ctx.path('f')).st_ino, 'distinct inodes')
    os.close(fd)
    expect(d.stop() == 0, 'unmount')
    d = ctx.mount()
    expect(read_file(ctx.path('f')) == b'new file' and os.listdir(ctx.mnt) == ['f'], 'after remount')
    expect(d.stop() == 0, 'unmount')


def t_rename_open_file(ctx):
    d = ctx.mount()
    write_file(ctx.path('a'), b'12345')
    fd = os.open(ctx.path('a'), os.O_RDWR)
    os.mkdir(ctx.path('dir'))
    os.rename(ctx.path('a'), ctx.path('dir', 'b'))
    os.pwrite(fd, b'X', 0)
    expect(os.pread(fd, 10, 0) == b'X2345', 'open handle follows the rename')
    expect(read_file(ctx.path('dir', 'b')) == b'X2345', 'visible at the new name')
    os.close(fd)
    expect(d.stop() == 0, 'unmount')


# -------------------------------------------------------------- persistence

def t_remount_cycles(ctx):
    model = {}
    for cycle in range(6):
        d = ctx.mount()
        expect(tree(ctx.mnt) == model, f'state at start of cycle {cycle}')
        name = f'c{cycle}'
        os.mkdir(ctx.path(name))
        data = os.urandom(1000 * (cycle + 1))
        write_file(ctx.path(name, 'data'), data)
        model[name] = None
        model[f'{name}/data'] = data
        if cycle and cycle % 2 == 0:
            os.unlink(ctx.path(f'c{cycle - 2}', 'data'))
            del model[f'c{cycle - 2}/data']
        os.utime(ctx.path(name, 'data'), (1_000_000_000, 1_234_567_890))
        expect(d.stop() == 0, 'unmount')
    d = ctx.mount()
    expect(tree(ctx.mnt) == model, 'final state')
    st = os.stat(ctx.path('c5', 'data'))
    expect(st.st_mtime_ns == 1_234_567_890 * 10**9, 'mtime persisted')
    expect(stat.S_IMODE(st.st_mode) == 0o666 & ~current_umask(), 'mode bits persisted')
    expect(d.stop() == 0, 'unmount')


def current_umask():
    m = os.umask(0)
    os.umask(m)
    return m


def t_heavy_faults(ctx):
    env = {'STRAND_FAULT_RATE': '0.4', 'STRAND_SEED': '7'}
    d = ctx.mount(env)
    blob = os.urandom(2 * PAYLOAD + 999)
    for i in range(20):
        write_file(ctx.path(f'f{i}'), blob[i:])
    os.rename(ctx.path('f0'), ctx.path('renamed'))
    expect(d.stop() == 0, 'unmount')
    d = ctx.mount(env)
    expect(read_file(ctx.path('renamed')) == blob, 'contents under 40% write faults')
    expect(len(os.listdir(ctx.mnt)) == 20, 'entries under 40% write faults')
    expect(d.stop() == 0, 'unmount')


def t_kill_mid_operations(ctx):
    """The daemon dies at a deterministic append; completed calls survive and
    the interrupted call is all-or-nothing."""
    initialized(ctx, None)
    d = Daemon(ctx, {'STRAND_CRASH_AT': '23', 'STRAND_FAULT_RATE': '0.2', 'STRAND_SEED': '3'}).start()
    done, inflight = [], None
    for i in range(1000):
        name, data = f'file{i}', bytes([i % 256]) * (300 + i)
        try:
            write_file(ctx.path(name), data)
            done.append((name, data))
        except OSError as e:
            expect(e.errno in DEAD, f'unexpected error {e}')
            inflight = (name, data)
            break
    expect(inflight is not None, 'crash point reached')
    expect(d.reap_after_crash() == -signal.SIGKILL, 'daemon died by SIGKILL')
    d = ctx.mount()
    got = tree(ctx.mnt)
    for name, data in done:
        expect(got.get(name) == data, f'completed {name} survived')
    if inflight[0] in got:  # create committed; its write may or may not have
        expect(got[inflight[0]] in (b'', inflight[1]), 'in-flight file is empty or complete')
    expect(len(got) - len(done) in (0, 1), 'no unexpected files')
    expect(d.stop() == 0, 'unmount')


# ------------------------------------------------------- failure injection

def t_persistent_eio(ctx):
    initialized(ctx, lambda: write_file(ctx.path('keep'), b'kept'))
    d = ctx.mount({'STRAND_FAIL_AT': '1', 'STRAND_FAIL_COUNT': '0', 'STRAND_FAIL_MODE': 'eio'})
    t0 = time.monotonic()
    expect_errno(errno.EIO, os.mkdir, ctx.path('new'))
    expect_errno(errno.EIO, write_file, ctx.path('keep'), b'overwrite', 'r+b')
    expect_errno(errno.EIO, os.unlink, ctx.path('keep'))
    expect(time.monotonic() - t0 < 30, 'bounded failure latency')
    expect(read_file(ctx.path('keep')) == b'kept' and os.listdir(ctx.mnt) == ['keep'], 'reads still work')
    expect(d.stop() == 0, 'unmount')
    d = ctx.mount()
    expect(tree(ctx.mnt) == {'keep': b'kept'}, 'previous committed state after remount')
    os.mkdir(ctx.path('new'))
    expect(d.stop() == 0, 'unmount')


def t_transient_eio(ctx):
    initialized(ctx)
    # The first operation's first append fails WRITE_ATTEMPTS times (budget
    # exhausted); the next operation succeeds without remounting.
    d = ctx.mount({'STRAND_FAIL_AT': '1', 'STRAND_FAIL_COUNT': str(WRITE_ATTEMPTS)})
    expect_errno(errno.EIO, os.mkdir, ctx.path('first'))
    os.mkdir(ctx.path('second'))
    expect(d.stop() == 0, 'unmount')
    d = ctx.mount()
    expect(tree(ctx.mnt) == {'second': None}, 'only the successful operation persisted')
    expect(d.stop() == 0, 'unmount')


def t_enospc(ctx):
    initialized(ctx)
    d = ctx.mount({'STRAND_FAIL_AT': '1', 'STRAND_FAIL_COUNT': '1', 'STRAND_FAIL_MODE': 'enospc'})
    expect_errno(errno.ENOSPC, os.mkdir, ctx.path('a'))
    os.mkdir(ctx.path('b'))
    expect(d.stop() == 0, 'unmount')


def t_unverifiable_append(ctx):
    initialized(ctx, lambda: write_file(ctx.path('keep'), b'kept'))
    d = ctx.mount({'STRAND_FAIL_AT': '1', 'STRAND_FAIL_COUNT': '1', 'STRAND_FAIL_MODE': 'unverifiable'})
    expect_errno(errno.EIO, os.mkdir, ctx.path('x'))
    expect_errno(errno.EROFS, os.mkdir, ctx.path('y'))         # degraded
    expect_errno(errno.EROFS, write_file, ctx.path('keep'), b'z', 'r+b')
    expect(read_file(ctx.path('keep')) == b'kept', 'reads continue in degraded mode')
    code = d.stop()
    expect(code == 1, f'poisoned device reported at exit (status {code})')
    d = ctx.mount()
    # The ambiguous append was mkdir's only META page; its COMMIT was never
    # attempted, so the media holds the previous committed state.
    expect(tree(ctx.mnt) == {'keep': b'kept'}, 'state after remount')
    os.mkdir(ctx.path('y'))
    expect(d.stop() == 0, 'unmount')


def t_sync_failures(ctx):
    initialized(ctx, lambda: write_file(ctx.path('keep'), b'kept'))
    # Case A: the barrier before COMMIT fails: nothing published, degraded.
    d = ctx.mount({'STRAND_SYNC_FAIL_AT': '1', 'STRAND_SYNC_FAIL_COUNT': '1'}, ['--sync'])
    expect_errno(errno.EIO, os.mkdir, ctx.path('a'))
    expect(not os.path.exists(ctx.path('a')), 'case A: not visible')
    expect_errno(errno.EROFS, os.mkdir, ctx.path('b'))
    expect(d.stop() == 0, 'unmount')
    d = ctx.mount(args=['--sync'])
    expect(tree(ctx.mnt) == {'keep': b'kept'}, 'case A: absent after remount')
    expect(d.stop() == 0, 'unmount')
    # Case C: COMMIT appended, durability sync fails: published, EIO, degraded.
    d = ctx.mount({'STRAND_SYNC_FAIL_AT': '2', 'STRAND_SYNC_FAIL_COUNT': '1'}, ['--sync'])
    expect_errno(errno.EIO, os.mkdir, ctx.path('c'))
    expect(os.path.isdir(ctx.path('c')), 'case C: visible (published, not rolled back)')
    expect_errno(errno.EROFS, os.mkdir, ctx.path('d'))
    expect(d.stop() == 0, 'unmount')
    d = ctx.mount(args=['--sync'])
    expect(tree(ctx.mnt) == {'keep': b'kept', 'c': None}, 'case C: present after remount')
    os.mkdir(ctx.path('d'))                                    # case B
    expect(d.stop() == 0, 'unmount')


def newest_frame(image):
    data = open(image, 'rb').read()
    size, magic = struct.unpack_from('<II', data, len(data) - 8)
    expect(magic == 0x444E4553, 'image ends with a complete frame')
    return len(data) - size, size


def t_corrupt_tail_refused(ctx):
    def populate():
        write_file(ctx.path('a'), b'first')
        write_file(ctx.path('b'), b'second')
    initialized(ctx, populate)
    off, size = newest_frame(ctx.image)
    with open(ctx.image, 'r+b') as f:                  # damage the newest COMMIT
        f.seek(off + 32 + 3)
        b = f.read(1)
        f.seek(off + 32 + 3)
        f.write(bytes([b[0] ^ 0x01]))
    d = Daemon(ctx).start(expect_mount=False)
    code = d.wait_exit()
    expect(code == 1 and not os.path.ismount(ctx.mnt), f'strict mount refused (exit {code})')
    expect('fails its checksum' in open(ctx.log_path).read(), 'diagnostic printed')
    d = ctx.mount(args=['--discard-corrupt-tail'])
    expect('discarded corrupt block' in open(ctx.log_path).read(), 'override warns')
    got = tree(ctx.mnt)
    expect(got.get('a') == b'first' and 'b' in got and got['b'] != b'second',
           'older state (write of b lost) with the override')
    write_file(ctx.path('c'), b'third')
    expect(d.stop() == 0, 'unmount')
    d = ctx.mount()                                    # damage no longer at the tail
    expect(read_file(ctx.path('c')) == b'third', 'strict mount after new commits')
    expect(d.stop() == 0, 'unmount')


def frames(image):
    """Walk the frames of an image written without faults (contiguous):
    [(offset, payload)]. Payloads start with the 40-byte StratumFS header
    (magic, type, root, next, used)."""
    data = open(image, 'rb').read()
    out, off = [], 64
    while off + 8 <= len(data):
        magic, length = struct.unpack_from('<II', data, off)
        if magic != 0x4B4C4253:
            break
        size = ((32 + length + 7) & ~7) + 8
        out.append((off, data[off + 32:off + 32 + length]))
        off += size
    return out


def flip(image, at, mask=0x20):
    with open(image, 'r+b') as f:
        f.seek(at)
        b = f.read(1)
        f.seek(at)
        f.write(bytes([b[0] ^ mask]))


def t_create_sync_failure(ctx):
    """--sync Case C for create: the name is published, the open fails with
    EIO, nothing leaks, existing handles still close, remount keeps it."""
    initialized(ctx, lambda: write_file(ctx.path('keep'), b'kept'))
    d = ctx.mount({'STRAND_SYNC_FAIL_AT': '2', 'STRAND_SYNC_FAIL_COUNT': '1'}, ['--sync'])
    held = os.open(ctx.path('keep'), os.O_RDONLY)
    expect_errno(errno.EIO, os.open, ctx.path('new'), os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o644)
    expect(os.path.isfile(ctx.path('new')), 'published file is visible')
    expect_errno(errno.EROFS, os.mkdir, ctx.path('x'))
    expect(os.pread(held, 10, 0) == b'kept', 'existing handle readable')
    os.close(held)                                     # release works in degraded mode
    expect(read_file(ctx.path('new')) == b'', 'new file readable (opened read-only)')
    expect(d.stop() == 0, 'unmount')
    d = ctx.mount(args=['--sync'])
    expect(tree(ctx.mnt) == {'keep': b'kept', 'new': b''}, 'recovered namespace')
    expect(d.stop() == 0, 'unmount')


def t_app_fsync(ctx):
    initialized(ctx)
    d = ctx.mount()
    fd = os.open(ctx.path('f'), os.O_CREAT | os.O_RDWR, 0o644)
    os.write(fd, b'durable?')
    os.fsync(fd)
    os.fdatasync(fd)
    dfd = os.open(ctx.mnt, os.O_RDONLY)
    os.fsync(dfd)
    os.close(dfd)
    os.close(fd)
    expect(d.stop() == 0, 'unmount')
    # fsync failure without --sync: EIO, degraded, data still published.
    d = ctx.mount({'STRAND_SYNC_FAIL_AT': '1', 'STRAND_SYNC_FAIL_COUNT': '1'})
    fd = os.open(ctx.path('f'), os.O_RDWR)
    os.pwrite(fd, b'DURABLE?', 0)
    expect_errno(errno.EIO, os.fsync, fd)
    expect_errno(errno.EIO, os.fsync, fd)              # no false success on retry
    os.close(fd)
    expect_errno(errno.EROFS, os.mkdir, ctx.path('x'))
    expect(d.stop() == 0, 'unmount')
    d = ctx.mount()
    expect(read_file(ctx.path('f')) == b'DURABLE?', 'published write survives (process model)')
    expect(d.stop() == 0, 'unmount')


def t_discard_override(ctx):
    """The override changes nothing on a healthy image; on a corrupt tail it
    mounts an older state; without new commits the damage stays at the tail
    (strict mounts keep refusing); after a new commit it no longer does."""
    def populate():
        write_file(ctx.path('a'), b'first')
        write_file(ctx.path('b'), b'second')
    initialized(ctx, populate)
    d = ctx.mount(args=['--discard-corrupt-tail'])
    expect(tree(ctx.mnt) == {'a': b'first', 'b': b'second'}, 'healthy image unaffected')
    expect(d.stop() == 0, 'unmount')
    expect('discarded' not in open(ctx.log_path).read(), 'no warning on a healthy image')
    off, size = newest_frame(ctx.image)
    flip(ctx.image, off + 32 + 3, 0x01)
    backup = ctx.image + '.orig'
    shutil.copyfile(ctx.image, backup)
    for attempt in range(2):                           # repeated recovery attempts
        dd = Daemon(ctx).start(expect_mount=False)
        expect(dd.wait_exit() == 1, f'strict mount refused (attempt {attempt})')
        d = ctx.mount(args=['--discard-corrupt-tail'])
        expect(tree(ctx.mnt)['b'] != b'second', 'override exposes the older state')
        expect(d.stop() == 0, 'unmount without writing')
    with open(backup, 'rb') as f1, open(ctx.image, 'rb') as f2:
        expect(f1.read() == f2.read(), 'mounting with the override but not writing leaves the image unchanged')
    d = ctx.mount(args=['--discard-corrupt-tail'])
    write_file(ctx.path('c'), b'third')                # mutations are permitted
    expect(d.stop() == 0, 'unmount')
    d = ctx.mount()                                    # damage is no longer at the tail
    got = tree(ctx.mnt)
    expect(got['c'] == b'third' and got['b'] != b'second', 'strict mount after a new commit')
    expect(d.stop() == 0, 'unmount')
    os.unlink(backup)


def t_reachable_corruption(ctx):
    """Damage to blocks a valid COMMIT reaches: META fails the mount (with or
    without the override); DATA fails exactly the reads that need it."""
    def populate():
        fd = os.open(ctx.path('s'), os.O_CREAT | os.O_WRONLY, 0o644)
        os.pwrite(fd, b'Q' * PAYLOAD + b'R' * PAYLOAD, PAYLOAD)   # chunk 0 is a hole
        os.close(fd)
    initialized(ctx, populate)
    fr = frames(ctx.image)
    qs = [off for off, pl in fr if pl[40:1040] == b'Q' * 1000]
    expect(len(qs) == 1, 'located the DATA block of chunk 1')
    flip(ctx.image, qs[0] + 32 + 40 + 500)
    d = ctx.mount()
    fd = os.open(ctx.path('s'), os.O_RDONLY)
    # The kernel reads whole pages (and reads ahead); a FUSE read request that
    # touches any damaged chunk fails as a whole. Disable read-ahead and read
    # pages that do not share a page with the damaged chunk.
    os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_RANDOM)
    page_in_chunk2 = (2 * PAYLOAD + 4095) // 4096 * 4096
    expect(os.pread(fd, 100, 0) == bytes(100), 'hole next to damage still reads zeros')
    expect(os.pread(fd, 100, page_in_chunk2) == b'R' * 100, 'intact chunk readable')
    expect_errno(errno.EIO, os.pread, fd, 100, PAYLOAD + 10)
    expect_errno(errno.EIO, os.pread, fd, 200, PAYLOAD - 100)
    os.close(fd)
    expect_errno(errno.EIO, read_file, ctx.path('s'))
    fd = os.open(ctx.path('s'), os.O_WRONLY)
    expect_errno(errno.EIO, os.pwrite, fd, b'z', PAYLOAD + 7)          # partial overwrite
    # Chunk boundaries are not page-aligned, so the kernel delivers even a
    # whole-chunk pwrite as partial-chunk requests, which must read the
    # damaged chunk. Truncating to a chunk boundary below the damage needs
    # no read; then the region can be rewritten.
    expect_errno(errno.EIO, os.pwrite, fd, b'H' * PAYLOAD, PAYLOAD)
    os.close(fd)
    os.truncate(ctx.path('s'), PAYLOAD)
    fd = os.open(ctx.path('s'), os.O_WRONLY)
    os.pwrite(fd, b'H' * 100, PAYLOAD)
    os.close(fd)
    expect(read_file(ctx.path('s')) == bytes(PAYLOAD) + b'H' * 100, 'damaged region dropped and rewritten')
    expect(d.stop() == 0, 'unmount')
    # Now damage a META page of the committed snapshot (newest block is fine).
    fr = frames(ctx.image)
    commit_off, commit = [(o, p) for o, p in fr if struct.unpack_from('<Q', p, 8)[0] == 3][-1]
    meta = struct.unpack_from('<Q', commit, 24)[0]
    flip(ctx.image, meta + 32 + 40 + 20)
    for args in ([], ['--discard-corrupt-tail']):
        dd = Daemon(ctx, args=args).start(expect_mount=False)
        expect(dd.wait_exit() == 1, f'damaged reachable META refused {args}')
    expect('cannot recover file system state' in open(ctx.log_path).read(), 'diagnostic')


def append_frame(image, payload):
    """Append a valid strand frame (docs/device.md) holding payload after the
    newest frame, as the device itself would."""
    data = open(image, 'rb').read()
    salt = data[24:32]
    last, _ = newest_frame(image)
    seq = struct.unpack_from('<Q', data, last + 8)[0]
    off = len(data)
    hdr = struct.pack('<IIQQI', 0x4B4C4253, len(payload), seq + 1, last,
                      zlib.crc32(payload, zlib.crc32(salt)))
    hdr += struct.pack('<I', zlib.crc32(hdr, zlib.crc32(salt + struct.pack('<Q', off))))
    body = hdr + payload
    body += bytes(-len(body) % 8)
    body += struct.pack('<II', len(body) + 8, 0x444E4553)
    with open(image, 'ab') as f:
        f.write(body)


def t_unsupported_format(ctx):
    """A newest COMMIT of another StratumFS format version is refused with a
    diagnostic, also with the override, and the image is left unchanged. A
    version-1 copy of the same COMMIT (the control) mounts."""
    initialized(ctx, lambda: write_file(ctx.path('kept'), b'kept'))
    off, size = newest_frame(ctx.image)
    commit = open(ctx.image, 'rb').read()[off + 32:off + 32 + 40]
    expect(commit[:8] == b'STRATFS1' and struct.unpack_from('<Q', commit, 8)[0] == 3, 'newest block is a COMMIT')
    pristine = open(ctx.image, 'rb').read()
    for version in (b'2', b'0', b'\xff'):
        with open(ctx.image, 'wb') as f:
            f.write(pristine)
        append_frame(ctx.image, commit[:7] + version + commit[8:])
        before = open(ctx.image, 'rb').read()
        for args in ([], ['--discard-corrupt-tail']):
            d = Daemon(ctx, args=args).start(expect_mount=False)
            expect(d.wait_exit() == 1 and not os.path.ismount(ctx.mnt), f'version {version} refused {args}')
            expect(open(ctx.image, 'rb').read() == before, 'image unchanged by the refused mount')
        expect('format version that this build does not support' in open(ctx.log_path).read(), 'diagnostic')
    with open(ctx.image, 'wb') as f:
        f.write(pristine)
    append_frame(ctx.image, commit)                   # control: version 1
    d = ctx.mount()
    expect(read_file(ctx.path('kept')) == b'kept', 'control frame mounts')
    expect(d.stop() == 0, 'unmount')


def t_pre_epoch_utime(ctx):
    """Times before 1970 cannot be stored: utime fails with EINVAL, nothing
    changes, and the image still mounts (commit 05708c3 published such a time
    and could then no longer mount the image)."""
    d = ctx.mount()
    write_file(ctx.path('f'), b'x')
    os.utime(ctx.path('f'), ns=(5 * 10**9, 5 * 10**9))
    expect_errno(errno.EINVAL, lambda: os.utime(ctx.path('f'), ns=(-10**9, -10**9)))
    expect(os.stat(ctx.path('f')).st_mtime_ns == 5 * 10**9, 'mtime unchanged')
    expect(d.stop() == 0, 'unmount')
    d = ctx.mount()
    expect(os.stat(ctx.path('f')).st_mtime_ns == 5 * 10**9, 'remount after a refused utime')
    expect(d.stop() == 0, 'unmount')


def t_cache_option(ctx):
    """--cache-mib: invalid values are rejected before anything is opened;
    valid ones (both spellings) mount and serve correct data."""
    for bad in ('-1', '16M', '1.5', '', '65537', '99999999999999999999', '0x10'):
        for spelling in (['--cache-mib', bad], ['--cache-mib=' + bad]):
            p = subprocess.run([ctx.binary, *spelling, ctx.image, ctx.mnt, '-f'], capture_output=True,
                               timeout=MOUNT_DEADLINE, env={**os.environ, **ctx.sanitizer_env})
            expect(p.returncode == 2 and b'invalid --cache-mib' in p.stderr, f'{spelling} rejected')
    p = subprocess.run([ctx.binary, ctx.image, ctx.mnt, '-f', '--cache-mib'], capture_output=True,
                       timeout=MOUNT_DEADLINE, env={**os.environ, **ctx.sanitizer_env})
    expect(p.returncode != 0, 'an option after the mount point is not taken as --cache-mib')
    data = bytes(range(256)) * 1024
    for args in (['--cache-mib', '0'], ['--cache-mib=1'], ['--cache-mib', '64'], ['--cache-mib', '65536']):
        d = ctx.mount(args=args)
        write_file(ctx.path('f'), data)
        for _ in range(3):
            expect(read_file(ctx.path('f')) == data, f'reads with {args}')
        expect(d.stop() == 0, 'unmount')


def t_startup_errors(ctx):
    initialized(ctx)
    first = ctx.mount()
    other = os.path.join(ctx.dir, 'mnt2')
    os.mkdir(other)
    p = subprocess.run([ctx.binary, ctx.image, other, '-f'], capture_output=True, timeout=MOUNT_DEADLINE,
                       env={**os.environ, **ctx.sanitizer_env})
    expect(p.returncode == 1 and b'busy' in p.stderr, 'second mount of an image refused (EBUSY)')
    expect(first.stop() == 0, 'unmount')
    p = subprocess.run([ctx.binary, ctx.image, ctx.mnt, '-f'], capture_output=True, timeout=MOUNT_DEADLINE,
                       env={**os.environ, 'STRAND_FAULT_RATE': '2', **ctx.sanitizer_env})
    expect(p.returncode == 2, 'malformed STRAND_FAULT_RATE rejected')
    junk = os.path.join(ctx.dir, 'junk.img')
    with open(junk, 'wb') as f:
        f.write(b'not a strand image' * 10)
    p = subprocess.run([ctx.binary, junk, ctx.mnt, '-f'], capture_output=True, timeout=MOUNT_DEADLINE,
                       env={**os.environ, **ctx.sanitizer_env})
    expect(p.returncode == 1 and not os.path.ismount(ctx.mnt), 'invalid image rejected')


TESTS = [t_namespace_basic, t_namespace_errors, t_rename_recursive, t_rename_replace,
         t_data_basic, t_partial_overwrite, t_sparse_and_truncate, t_open_after_unlink,
         t_rename_open_file, t_remount_cycles, t_heavy_faults, t_kill_mid_operations,
         t_persistent_eio, t_transient_eio, t_enospc, t_unverifiable_append, t_sync_failures,
         t_corrupt_tail_refused, t_startup_errors, t_create_sync_failure, t_app_fsync,
         t_discard_override, t_reachable_corruption, t_unsupported_format, t_pre_epoch_utime,
         t_cache_option]


# ------------------------------------------------------- crash campaign

def campaign_round(ctx, seed, rnd):
    """Random operations; the daemon kills itself at a random append (after
    or torn). Recovery must show every completed operation and the
    interrupted one either entirely or not at all."""
    rng = random.Random(seed * 1_000_003 + rnd)
    crash_at = rng.randint(1, 160)  # 1-2 land inside the initial format; large values may not be reached
    env = {'STRAND_CRASH_AT': str(crash_at), 'STRAND_CRASH_MODE': rng.choice(['after', 'torn']),
           'STRAND_FAULT_RATE': '0.3', 'STRAND_SEED': str(rng.randrange(1 << 30))}
    model = {}
    short_writes = [0]
    d = Daemon(ctx, env).start(expect_mount=False)
    deadline = time.monotonic() + MOUNT_DEADLINE
    while not os.path.ismount(ctx.mnt) and d.proc.poll() is None and time.monotonic() < deadline:
        time.sleep(0.005)
    if not os.path.ismount(ctx.mnt):
        # Killed while formatting the empty image: recovery must yield an
        # empty, writable file system.
        expect(d.reap_after_crash() == -signal.SIGKILL, 'daemon died before mounting, not by SIGKILL')
        d = ctx.mount()
        expect(tree(ctx.mnt) == {}, 'empty file system after a crash during format')
        os.mkdir(ctx.path('post'))
        expect(d.stop() == 0, 'unmount')
        return True
    inflight = None
    for _ in range(50):
        op = random_op(rng, model)
        if op is None:
            continue
        try:
            apply_op(ctx, op)
        except ShortWrite as sw:
            # The completed prefix is committed; the remainder is in flight.
            apply_model(model, ('write', op[1], op[2], op[3][:sw.done]))
            inflight = ('write-split', op[1], op[2] + sw.done, op[3][sw.done:])
            short_writes[0] += 1
            break
        except OSError as e:
            if e.errno not in DEAD:
                raise TestFailure(f'{op}: unexpected {e}') from None
            inflight = op
            break
        apply_model(model, op)
    if inflight is None:
        expect(d.stop() == 0, 'clean unmount without crash')
    else:
        code = d.reap_after_crash()
        expect(code == -signal.SIGKILL, f'daemon exit {code}, expected SIGKILL')
    d = ctx.mount({'STRAND_FAULT_RATE': '0.3', 'STRAND_SEED': str(rnd)})
    got = tree(ctx.mnt)
    if not acceptable(got, model, inflight):
        missing = sorted(set(model) ^ set(got))[:10]
        raise TestFailure(f'round {rnd}: recovered state is neither before nor after {inflight}; '
                          f'differing paths: {missing}')
    os.mkdir(ctx.path(f'post-{rnd}'))                  # writable after recovery
    expect(d.stop() == 0, 'unmount after recovery')
    return inflight is not None


def acceptable(got, model, inflight):
    """Recovered state must equal the state after all completed calls, or
    that state plus the interrupted call. Every StratumFS transaction is one
    FUSE request, and the kernel splits one write(2) into several WRITE
    requests at page boundaries (observed: a 16 KiB pwrite at an unaligned
    offset arrives as 1,494 + 14,890 bytes). So an interrupted write, whether
    it failed outright or returned a short count, may have committed any
    prefix ending at a page boundary or at its end - and nothing else."""
    if got == model:
        return True
    if inflight is None:
        return False
    if inflight[0] not in ('write', 'write-split'):   # one request: all or nothing
        after = dict(model)
        apply_model(after, inflight)
        return got == after
    _, path, off, data = inflight
    for m in range(1, len(data) + 1):
        if m == len(data) or (off + m) % 4096 == 0:
            after = dict(model)
            apply_model(after, ('write', path, off, data[:m]))
            if got == after:
                return True
    return False


def random_op(rng, model):
    dirs = [''] + [p for p, v in model.items() if v is None]
    files = [p for p, v in model.items() if v is not None]
    kind = rng.choice(['create', 'create', 'mkdir', 'write', 'write', 'write', 'truncate',
                       'unlink', 'rename', 'rmdir'])
    name = f'n{rng.randrange(10**6)}'
    parent = rng.choice(dirs)
    target = os.path.join(parent, name) if parent else name
    if kind == 'create':
        return ('create', target)
    if kind == 'mkdir':
        return ('mkdir', target)
    if kind in ('write', 'truncate', 'unlink') and files:
        f = rng.choice(files)
        if kind == 'write':
            off = rng.choice([0, rng.randrange(0, 3 * PAYLOAD)])
            n = rng.choice([1, 100, 4096, 16384])
            return ('write', f, off, bytes([rng.randrange(256)]) * n)
        if kind == 'truncate':
            return ('truncate', f, rng.choice([0, 10, PAYLOAD + 1, 2 * PAYLOAD]))
        return ('unlink', f)
    if kind == 'rename' and len(model) > 0:
        src = rng.choice(list(model))
        if model[src] is None and (target == src or target.startswith(src + '/')):
            return None
        return ('rename', src, target)
    if kind == 'rmdir':
        empty = [p for p in dirs if p and not any(q.startswith(p + '/') for q in model)]
        return ('rmdir', rng.choice(empty)) if empty else None
    return None


def apply_op(ctx, op):
    """One mutating system call (one file system transaction) per operation."""
    kind = op[0]
    p = ctx.path(op[1])
    if kind == 'create':
        os.close(os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o644))
    elif kind == 'mkdir':
        os.mkdir(p)
    elif kind == 'write':
        fd = os.open(p, os.O_WRONLY)
        try:
            n = os.pwrite(fd, op[3], op[2])
            if n != len(op[3]):
                raise ShortWrite(n)
        finally:
            try:
                os.close(fd)
            except OSError:
                pass
    elif kind == 'truncate':
        os.truncate(p, op[2])
    elif kind == 'unlink':
        os.unlink(p)
    elif kind == 'rmdir':
        os.rmdir(p)
    elif kind == 'rename':
        os.rename(p, ctx.path(op[2]))


def apply_model(model, op):
    kind = op[0]
    if kind == 'create':
        model[op[1]] = b''
    elif kind == 'mkdir':
        model[op[1]] = None
    elif kind == 'write':
        data = bytearray(model[op[1]])
        end = op[2] + len(op[3])
        if len(data) < end:
            data.extend(bytes(end - len(data)))
        data[op[2]:end] = op[3]
        model[op[1]] = bytes(data)
    elif kind == 'truncate':
        data = model[op[1]]
        model[op[1]] = data[:op[2]] + bytes(max(0, op[2] - len(data)))
    elif kind in ('unlink', 'rmdir'):
        del model[op[1]]
    elif kind == 'rename':
        src, dst = op[1], op[2]
        moved = {k: v for k, v in model.items() if k == src or k.startswith(src + '/')}
        for k in moved:
            del model[k]
        if dst in model and model[dst] is None:
            del model[dst]
        for k, v in moved.items():
            model[dst + k[len(src):]] = v


# ----------------------------------------------------------------- runner

def probe_fuse(binary):
    if not os.path.exists('/dev/fuse'):
        raise Blocked('/dev/fuse does not exist (run the container with --device /dev/fuse)')
    if not shutil.which('fusermount3'):
        raise Blocked('fusermount3 not found')
    ctx = Context(binary, False, 'probe')
    try:
        ctx.mount().stop()
    except TestFailure as e:
        raise Blocked(f'probe mount failed: {e}\n{ctx.log_tail()}') from None
    finally:
        ctx.cleanup()


def run_one(name, fn, args):
    ctx = Context(args.binary, args.sanitized, name)
    timed_out = threading.Event()

    def fire():
        timed_out.set()
        for d in list(Daemon.registry):
            if d.proc and d.proc.poll() is None:
                d.proc.kill()

    timer = threading.Timer(TEST_DEADLINE, fire)
    timer.start()
    t0 = time.monotonic()
    try:
        fn(ctx)
        ok, msg = True, ''
    except (TestFailure, OSError, subprocess.SubprocessError) as e:
        ok = False
        msg = 'TIMEOUT (daemon killed by watchdog)' if timed_out.is_set() else f'{type(e).__name__}: {e}'
        if not isinstance(e, TestFailure):
            msg += '\n' + traceback.format_exc(limit=3)
    finally:
        timer.cancel()
        tail = ctx.log_tail()
        ctx.cleanup()
    dt = time.monotonic() - t0
    if ok:
        print(f'ok   {name} ({dt:.2f}s)', flush=True)
    else:
        print(f'FAIL {name} ({dt:.2f}s): {msg}\n  daemon output:\n{tail}', flush=True)
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--binary', required=True)
    ap.add_argument('--sanitized', action='store_true', help='binary built with ASan/UBSan')
    ap.add_argument('--only', nargs='*')
    ap.add_argument('--campaign', action='store_true')
    ap.add_argument('--seeds', nargs='*', type=int, default=[1, 2, 3])
    ap.add_argument('--rounds', type=int, default=100)
    ap.add_argument('--daemon-args', default='', help='extra options for every daemon, e.g. "--cache-mib 16"')
    args = ap.parse_args()
    EXTRA_ARGS[:] = shlex.split(args.daemon_args)
    args.binary = os.path.abspath(args.binary)
    try:
        probe_fuse(args.binary)
    except Blocked as e:
        print(f'BLOCKED: real-kernel FUSE tests cannot run here: {e}')
        return 2
    failures = 0
    if args.campaign:
        for seed in args.seeds:
            crashed = 0
            t0 = time.monotonic()
            for rnd in range(args.rounds):
                holder = {}

                def one(ctx, seed=seed, rnd=rnd):
                    holder['crashed'] = campaign_round(ctx, seed, rnd)
                if not run_one_quiet(f'campaign-{seed}-{rnd}', one, args):
                    failures += 1
                crashed += holder.get('crashed', 0)
            print(f'campaign seed {seed}: {args.rounds} rounds, {crashed} with an injected crash, '
                  f'{failures} failures so far ({time.monotonic() - t0:.1f}s)'
                  f'{" with " + args.daemon_args if args.daemon_args else ""}', flush=True)
    else:
        selected = [t for t in TESTS if not args.only or t.__name__[2:] in args.only]
        for t in selected:
            if not run_one(t.__name__[2:], t, args):
                failures += 1
        print(f'{len(selected) - failures}/{len(selected)} integration tests passed'
              f'{" (sanitized daemon)" if args.sanitized else ""}'
              f'{" with " + args.daemon_args if args.daemon_args else ""}')
    return 1 if failures else 0


def run_one_quiet(name, fn, args):
    """Campaign rounds print only failures."""
    import io
    import contextlib
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf):
        ok = run_one(name, fn, args)
    if not ok:
        print(buf.getvalue(), end='', flush=True)
    return ok


if __name__ == '__main__':
    sys.exit(main())
