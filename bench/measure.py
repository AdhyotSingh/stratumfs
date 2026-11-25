#!/usr/bin/env python3
"""Preliminary StratumFS measurements: write amplification and mount latency
as storage history grows. Run inside a FUSE-capable Linux environment after
`make`; prints JSON. Images and mountpoints live in a temporary directory.

Usage: python3 bench/measure.py [path/to/stratumfs] > results.json
"""
import json
import os
import pathlib
import platform
import statistics
import subprocess
import sys
import tempfile
import time

binary = str(pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else 'build/stratumfs').resolve())
results = {'environment': {'machine': platform.machine(), 'kernel': platform.release(),
                           'python': platform.python_version()},
           'seed': 537, 'units': 'bytes and milliseconds', 'runs': []}
with tempfile.TemporaryDirectory(prefix='stratumfs-measure-') as tmp:
    mountpoint = pathlib.Path(tmp) / 'mnt'
    mountpoint.mkdir()
    log = open(pathlib.Path(tmp) / 'fuse.log', 'w')
    for rate in (0, 0.4):
        env = dict(os.environ, STRAND_FAULT_RATE=str(rate), STRAND_SEED='537')
        def mount(image):
            start = time.perf_counter_ns()
            process = subprocess.Popen([binary, str(image), str(mountpoint), '-f'], env=env,
                                       stdout=log, stderr=log)
            for _ in range(5000):
                if os.path.ismount(mountpoint):
                    list(mountpoint.iterdir())
                    return process, (time.perf_counter_ns() - start) / 1e6
                if process.poll() is not None:
                    raise RuntimeError('mount failed; see ' + log.name)
                time.sleep(0.001)
            raise RuntimeError('mount timeout')
        def unmount(process):
            subprocess.run(['fusermount3', '-u', str(mountpoint)], check=True)
            assert process.wait(timeout=5) == 0
        def times(image):
            samples = []
            for _ in range(7):
                process, elapsed = mount(image)
                samples.append(elapsed)
                unmount(process)
            return {'median_ms': round(statistics.median(samples), 3),
                    'samples_ms': [round(x, 3) for x in samples]}
        image = pathlib.Path(tmp) / ('stream-' + str(rate) + '.img')
        process, _ = mount(image)
        data = bytes(range(256)) * 4096  # 1 MiB covering every byte value
        with open(mountpoint / 'file', 'wb', buffering=0) as f:
            assert f.write(data) == len(data)
        unmount(process)
        size = image.stat().st_size
        results['runs'].append({'workload': 'one sequential 1 MiB write', 'fault_rate': rate,
                                'data_written': len(data), 'image_bytes': size,
                                'amplification': round(size / len(data), 3),
                                'mount': times(image)})
        image = pathlib.Path(tmp) / ('history-' + str(rate) + '.img')
        process, _ = mount(image)
        data = b'x' * 4096
        with open(mountpoint / 'file', 'wb', buffering=0) as f:
            assert f.write(data) == len(data)
        unmount(process)
        previous = 0
        for iterations in (10, 4000):
            process, _ = mount(image)
            fd = os.open(mountpoint / 'file', os.O_RDWR)
            for _ in range(iterations - previous):
                assert os.pwrite(fd, data, 0) == len(data)
            os.close(fd)
            unmount(process)
            size = image.stat().st_size
            written = (iterations + 1) * len(data)
            results['runs'].append({'workload': '4096-byte overwrite', 'overwrites': iterations,
                                    'fault_rate': rate, 'live_file_bytes': len(data),
                                    'data_written': written, 'image_bytes': size,
                                    'amplification': round(size / written, 3),
                                    'mount': times(image)})
            previous = iterations
        process, _ = mount(image)
        assert (mountpoint / 'file').read_bytes() == data
        unmount(process)
    log.close()
print(json.dumps(results, indent=2))
