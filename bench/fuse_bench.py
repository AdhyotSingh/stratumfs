#!/usr/bin/env python3
"""End-to-end FUSE benchmark: application system calls through the kernel.

  fuse_bench.py --binary NAME=PATH[:OPTIONS] [...] [--reps 5] [-o out.json]

Each binary is mounted on a fresh image in a temporary directory, with its
OPTIONS (comma-separated daemon options, e.g. "--cache-mib,64"), in two
modes: "kernel-cache", where the kernel page cache sits in front of the file
system as usual (StratumFS disables kernel_cache, so it is dropped at every
open, but repeated reads within one open file may be served by the kernel),
and "dropped-cache", where the file's pages are dropped
(posix_fadvise(DONTNEED)) and readahead is disabled (FADV_RANDOM) before
every timed read, so each one reaches the daemon. (libfuse 3.14 no longer
accepts -o direct_io on the command line.) Workloads, fixed seeds:

  seq_write     write a 16 MiB file in 128 KiB pwrite calls (each call may
                become several FUSE requests and transactions)
  seq_read      read it back in 128 KiB calls, after reopening
  rand_read     2,000 x 4 KiB preads at random 4 KiB-aligned offsets
  hot_read      2,000 x 4 KiB preads within the first 1 MiB (16 chunks)
  create        create 300 empty files

Reported: wall time of the timed calls, throughput (MiB/s) or median op
latency (us). These include the kernel, the FUSE transport and context
switches; device counters are only available in bench/fsbench.c.
"""
import argparse
import json
import os
import platform
import random
import shutil
import statistics
import subprocess
import tempfile
import time

MIB = 1 << 20


def mount(binary, opts, fuse_opts, image, mnt, log):
    p = subprocess.Popen([binary, *opts, image, mnt, '-f', *fuse_opts], stdout=log, stderr=log)
    deadline = time.monotonic() + 15
    while not os.path.ismount(mnt):
        if p.poll() is not None or time.monotonic() > deadline:
            raise SystemExit(f'mount failed: {binary} {opts}')
        time.sleep(0.005)
    return p


def unmount(p, mnt):
    subprocess.run(['fusermount3', '-u', mnt], check=True)
    if p.wait(timeout=15) != 0:
        raise SystemExit('daemon exit status nonzero')


def run(binary, opts, drop):
    out = {}
    tmp = tempfile.mkdtemp(prefix='stratumfs-fusebench-')
    try:
        mnt, image = os.path.join(tmp, 'mnt'), os.path.join(tmp, 'disk.img')
        os.mkdir(mnt)
        log = open(os.path.join(tmp, 'log'), 'w')
        data = random.Random(537).randbytes(16 * MIB)
        p = mount(binary, opts, [], image, mnt, log)
        f = os.path.join(mnt, 'f')
        fd = os.open(f, os.O_CREAT | os.O_WRONLY, 0o644)
        t = time.perf_counter()
        for at in range(0, len(data), 128 * 1024):
            os.pwrite(fd, data[at:at + 128 * 1024], at)
        out['seq_write_mib_s'] = 16 / (time.perf_counter() - t)
        os.close(fd)
        fd = os.open(f, os.O_RDONLY)
        if drop:
            os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_RANDOM)
        got = bytearray()
        elapsed = 0.0
        for at in range(0, len(data), 128 * 1024):
            if drop:
                os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
            t = time.perf_counter()
            got += os.pread(fd, 128 * 1024, at)
            elapsed += time.perf_counter() - t
        out['seq_read_mib_s'] = 16 / elapsed
        assert bytes(got) == data, 'sequential read returned wrong data'
        os.close(fd)
        for name, span, seed in (('rand_read', 16 * MIB, 540), ('hot_read', MIB, 541)):
            rng = random.Random(seed)
            offs = [rng.randrange(span // 4096) * 4096 for _ in range(2000)]
            fd = os.open(f, os.O_RDONLY)
            if drop:
                os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_RANDOM)
            lat = []
            for o in offs:
                if drop:
                    os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
                t = time.perf_counter()
                b = os.pread(fd, 4096, o)
                lat.append(time.perf_counter() - t)
                assert b == data[o:o + 4096], f'{name} returned wrong data'
            os.close(fd)
            out[name + '_p50_us'] = statistics.median(lat) * 1e6
            out[name + '_mib_s'] = 2000 * 4096 / MIB / sum(lat)
        t = time.perf_counter()
        for i in range(300):
            os.close(os.open(os.path.join(mnt, f'c{i}'), os.O_CREAT | os.O_WRONLY, 0o644))
        out['create_us_per_op'] = (time.perf_counter() - t) / 300 * 1e6
        unmount(p, mnt)
        out['image_bytes'] = os.path.getsize(image)
        log.close()
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--binary', action='append', required=True, help='NAME=PATH[:opt,opt]')
    ap.add_argument('--reps', type=int, default=5)
    ap.add_argument('-o', '--output')
    a = ap.parse_args()
    results = {'environment': {'machine': platform.machine(), 'kernel': platform.release(),
                               'page_cache': 'warm, not controlled', 'reps': a.reps}, 'runs': []}
    for spec in a.binary:
        name, rest = spec.split('=', 1)
        path, _, opts = rest.partition(':')
        daemon_opts = [o for o in opts.split(',') if o]
        for mode, drop in (('kernel-cache', False), ('dropped-cache', True)):
            reps = [run(os.path.abspath(path), daemon_opts, drop) for _ in range(a.reps)]
            summary = {k: {'median': statistics.median(r[k] for r in reps),
                           'min': min(r[k] for r in reps), 'max': max(r[k] for r in reps)} for k in reps[0]}
            results['runs'].append({'config': name, 'options': daemon_opts, 'fuse_mode': mode,
                                    'reps': reps, 'summary': summary})
            print(f'{name:12s} {mode:12s} ' + '  '.join(
                f'{k}={v["median"]:.1f}' for k, v in summary.items() if k != 'image_bytes'), flush=True)
    if a.output:
        json.dump(results, open(a.output, 'w'), indent=1)


if __name__ == '__main__':
    main()
