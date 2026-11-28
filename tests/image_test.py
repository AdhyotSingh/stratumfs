#!/usr/bin/env python3
"""Image interoperability: build an image with one StratumFS binary, check
and extend it with another, and check it again with the first.

Each step mounts one binary on one image through the real kernel and
compares the complete visible state (paths, types, contents and the
explicitly set modification times) with an independent in-memory model of
a fixed, deterministic workload:

  image_test.py --binary B --image I create          populate a new image
  image_test.py --binary B --image I check created   verify stage 1
  image_test.py --binary B --image I modify          stage 2 changes
  image_test.py --binary B --image I check modified  verify stage 2
  image_test.py --old A --new B roundtrip            all four, alternating
                                                     A, B, B, A (one host)

The steps are separate commands so that they can run on different
architectures (tests/interop.sh) or different revisions against the same
image file. Exit status: 0 pass, 1 fail, 2 FUSE unavailable (BLOCKED).
"""
import argparse
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time

PAYLOAD = 65536 - 40
NS = 1_000_000_000


def pattern(seed, n):
    rng = random.Random(seed)
    return bytes(rng.randrange(256) for _ in range(n))


def stage1():
    """(operation, args) list; times are fixed so they can be verified."""
    return [
        ('mkdir', 'a'), ('mkdir', 'a/b'), ('mkdir', 'c'),
        ('write', 'a/f1', 0, pattern(1, 200_000)),
        ('write', 'a/b/sparse', 5 * PAYLOAD + 17, b'tail-bytes' * 10),
        ('write', 'a/b/sparse', 0, b'head'),
        ('write', 'c/empty', 0, b''),
        ('write', 'big', 0, pattern(2, 1 << 20)),
        ('write', 'a/old', 0, b'renamed contents'),
        ('rename', 'a/old', 'c/new'),
        ('write', 't', 0, pattern(3, 300_000)),
        ('truncate', 't', 70_000),
        ('write', 'gone', 0, b'unlinked'),
        ('unlink', 'gone'),
        ('utime', 'a/f1', 1_234_567_890 * NS + 123_456_789),
        ('utime', 'c/new', 2_000_000_000 * NS + 999_999_999),
        ('utime', 'big', 1),
    ]


def stage2():
    return [
        ('write', 'big', 3 * PAYLOAD - 100, pattern(4, 5000)),
        ('write', 'a/f1', 200_000, pattern(5, 70_000)),
        ('mkdir', 'n'), ('mkdir', 'n/dir'),
        ('write', 'n/dir/file', 0, pattern(6, 3 * PAYLOAD + 1)),
        ('rename', 'c', 'c2'),
        ('unlink', 'a/b/sparse'),
        ('truncate', 'big', 500_000),
        ('truncate', 't', 2 * PAYLOAD + 5),
        ('utime', 'c2/new', 42 * NS),
        ('utime', 'n/dir/file', 1_700_000_000 * NS + 1),
    ]


def apply_model(model, times, op):
    kind = op[0]
    if kind == 'mkdir':
        model[op[1]] = None
    elif kind == 'write':
        data = bytearray(model.get(op[1]) or b'')
        end = op[2] + len(op[3])
        if len(data) < end:
            data.extend(bytes(end - len(data)))
        data[op[2]:end] = op[3]
        model[op[1]] = bytes(data)
        times.pop(op[1], None)
    elif kind == 'truncate':
        d = model[op[1]]
        model[op[1]] = d[:op[2]] + bytes(max(0, op[2] - len(d)))
        times.pop(op[1], None)
    elif kind == 'unlink':
        del model[op[1]]
        times.pop(op[1], None)
    elif kind == 'rename':
        src, dst = op[1], op[2]
        for k in [k for k in model if k == src or k.startswith(src + '/')]:
            model[dst + k[len(src):]] = model.pop(k)
            if k in times:
                times[dst + k[len(src):]] = times.pop(k)
    elif kind == 'utime':
        times[op[1]] = op[2]


def apply_fs(mnt, op):
    kind = op[0]
    p = os.path.join(mnt, op[1])
    if kind == 'mkdir':
        os.mkdir(p)
    elif kind == 'write':
        fd = os.open(p, os.O_WRONLY | os.O_CREAT, 0o644)
        try:
            if op[3]:
                assert os.pwrite(fd, op[3], op[2]) == len(op[3])
        finally:
            os.close(fd)
    elif kind == 'truncate':
        os.truncate(p, op[2])
    elif kind == 'unlink':
        os.unlink(p)
    elif kind == 'rename':
        os.rename(p, os.path.join(mnt, op[2]))
    elif kind == 'utime':
        os.utime(p, ns=(op[2], op[2]))


def expected(stage):
    model, times = {}, {}
    for op in stage1() + (stage2() if stage == 'modified' else []):
        apply_model(model, times, op)
    return model, times


class Mount:
    def __init__(self, binary, image):
        self.binary, self.image = binary, image
        self.dir = tempfile.mkdtemp(prefix='stratumfs-image-')
        self.mnt = os.path.join(self.dir, 'mnt')
        os.mkdir(self.mnt)

    def __enter__(self):
        self.log = open(os.path.join(self.dir, 'log'), 'w+')
        self.proc = subprocess.Popen([self.binary, self.image, self.mnt, '-f'],
                                     stdout=self.log, stderr=subprocess.STDOUT)
        deadline = time.monotonic() + 15
        while not os.path.ismount(self.mnt):
            if self.proc.poll() is not None or time.monotonic() > deadline:
                self.log.seek(0)
                raise SystemExit(f'FAIL: {self.binary} did not mount {self.image}: {self.log.read()}')
            time.sleep(0.005)
        return self.mnt

    def __exit__(self, *exc):
        subprocess.run(['fusermount3', '-u', self.mnt], check=False)
        code = self.proc.wait(timeout=15)
        self.log.close()
        shutil.rmtree(self.dir, ignore_errors=True)
        if code != 0 and exc[0] is None:
            raise SystemExit(f'FAIL: daemon exit status {code}')


def snapshot(mnt):
    out, times = {}, {}
    for dirpath, dirnames, filenames in os.walk(mnt):
        rel = os.path.relpath(dirpath, mnt)
        for d in dirnames:
            out[os.path.normpath(os.path.join(rel, d))] = None
        for f in filenames:
            p = os.path.join(dirpath, f)
            k = os.path.normpath(os.path.join(rel, f))
            with open(p, 'rb') as fh:
                out[k] = fh.read()
            times[k] = os.stat(p).st_mtime_ns
    return out, times


def check(binary, image, stage):
    model, mtimes = expected(stage)
    with Mount(binary, image) as mnt:
        got, times = snapshot(mnt)
    if got != model:
        diff = sorted(k for k in set(got) | set(model) if got.get(k, 0) != model.get(k, 0))
        raise SystemExit(f'FAIL: {stage} state differs at {diff[:10]}')
    for k, t in mtimes.items():
        if times.get(k) != t:
            raise SystemExit(f'FAIL: {stage}: mtime of {k} is {times.get(k)}, expected {t}')
    print(f'ok   {stage}: {len(model)} entries, {sum(len(v) for v in model.values() if v)} bytes, '
          f'{len(mtimes)} fixed mtimes ({os.path.basename(binary)})')


def run(binary, image, ops):
    with Mount(binary, image) as mnt:
        for op in ops:
            apply_fs(mnt, op)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--binary')
    ap.add_argument('--image')
    ap.add_argument('--old')
    ap.add_argument('--new')
    ap.add_argument('step', choices=['create', 'check', 'modify', 'roundtrip'])
    ap.add_argument('stage', nargs='?', choices=['created', 'modified'])
    a = ap.parse_args()
    if not os.path.exists('/dev/fuse') or not shutil.which('fusermount3'):
        print('BLOCKED: FUSE is not available')
        return 2
    if a.step == 'roundtrip':
        tmp = tempfile.mkdtemp(prefix='stratumfs-roundtrip-')
        image = os.path.join(tmp, 'disk.img')
        old, new = os.path.abspath(a.old), os.path.abspath(a.new)
        run(old, image, stage1()); check(old, image, 'created')
        check(new, image, 'created')
        run(new, image, stage2()); check(new, image, 'modified')
        check(old, image, 'modified')
        shutil.rmtree(tmp)
        print('PASS: image round trip')
        return 0
    binary, image = os.path.abspath(a.binary), os.path.abspath(a.image)
    if a.step == 'create':
        if os.path.exists(image):
            raise SystemExit(f'FAIL: {image} already exists')
        run(binary, image, stage1())
        print(f'ok   created {image}')
    elif a.step == 'modify':
        run(binary, image, stage2())
        print(f'ok   modified {image}')
    else:
        check(binary, image, a.stage)
    return 0


if __name__ == '__main__':
    sys.exit(main())
