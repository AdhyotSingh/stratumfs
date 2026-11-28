#!/usr/bin/env python3
"""Compare fsbench result files (bench/fsbench.c, bench/compare.sh).

  summarize.py BASE.json NEW.json [MORE.json ...] [--metric p50] [--md]

A file may also be COMBINED.json:REV, selecting one revision of a combined
results file (bench/results/m3_comparison_aarch64.json:m34).

For every workload configuration (workload, params, cache size) present in
BASE, prints the median over repetitions of the chosen metric for each
file, with the min-max range across repetitions, and the absolute and
relative difference of each later file against BASE. Configurations missing
from a file are shown as '-'.

Metrics: p50, p99, mean (op latency, us), tput (MiB/s), seconds,
reads (device read calls), rbytes (device bytes read), appended (bytes),
wamp, ramp, probes (extent probes per run), hits, misses.
"""
import json
import statistics
import sys

METRICS = {
    'p50': lambda r: r['latency_us']['p50'],
    'p99': lambda r: r['latency_us']['p99'],
    'mean': lambda r: r['latency_us']['mean'],
    'tput': lambda r: r['throughput_mib_s'],
    'seconds': lambda r: r['seconds'],
    'reads': lambda r: r['device_read_calls'],
    'rbytes': lambda r: r['device_bytes_read'],
    'appended': lambda r: r['bytes_appended'],
    'wamp': lambda r: r['write_amplification'],
    'ramp': lambda r: r['read_amplification'],
    'probes': lambda r: r['extent_probes'],
    'hits': lambda r: r.get('cache', {}).get('hits', 0),
    'misses': lambda r: r.get('cache', {}).get('misses', 0),
}


def key(r):
    return (r['workload'], json.dumps(r['params'], sort_keys=True), r['cache_mib'])


def load(path, metric):
    path, _, rev = path.partition('.json:')
    d = json.load(open(path if path.endswith('.json') else path + '.json'))
    if rev:
        d = d['revisions'][rev]
    groups = {}
    for r in d['runs']:
        groups.setdefault(key(r), []).append(METRICS[metric](r))
    return d['environment'], groups


def fmt(v):
    if v is None:
        return '-'
    if abs(v) >= 100:
        return f'{v:,.0f}'
    return f'{v:.3g}' if abs(v) < 10 else f'{v:.1f}'


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    metric = 'p50'
    md = '--md' in sys.argv
    for a in sys.argv[1:]:
        if a.startswith('--metric='):
            metric = a.split('=', 1)[1]
    if '--metric' in sys.argv:
        metric = sys.argv[sys.argv.index('--metric') + 1]
        args.remove(metric)
    if len(args) < 2:
        print(__doc__)
        return 2
    files = [load(p, metric) for p in args]
    names = [f"{e['adapter']}@{e['revision']}" for e, _ in files]
    base = files[0][1]
    head = ['workload', 'params', 'cache'] + [f'{n} median [min-max]' for n in names] + \
           [f'{n} vs base' for n in names[1:]]
    rows = []
    for k in base:
        row = [k[0], ', '.join(f'{a}={b}' for a, b in json.loads(k[1]).items() if a not in ('seed', 'request')),
               str(k[2])]
        meds = []
        for _, g in files:
            v = g.get(k)
            if not v:
                row.append('-'); meds.append(None); continue
            m = statistics.median(v)
            meds.append(m)
            row.append(f'{fmt(m)} [{fmt(min(v))}-{fmt(max(v))}] (n={len(v)})')
        for m in meds[1:]:
            if m is None or meds[0] is None:
                row.append('-')
            elif meds[0] == 0:
                row.append(f'{fmt(m - meds[0])}')
            else:
                row.append(f'{fmt(m - meds[0])} ({(m - meds[0]) / meds[0] * 100:+.1f}%)')
        rows.append(row)
    print(f'metric: {metric}')
    if md:
        print('| ' + ' | '.join(head) + ' |')
        print('|' + '---|' * len(head))
        for r in rows:
            print('| ' + ' | '.join(r) + ' |')
    else:
        w = [max(len(str(r[i])) for r in rows + [head]) for i in range(len(head))]
        for r in [head] + rows:
            print('  '.join(str(c).ljust(w[i]) for i, c in enumerate(r)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
