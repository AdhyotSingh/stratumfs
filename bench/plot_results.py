#!/usr/bin/env python3
"""Generate the performance charts in docs/assets/ from bench/results/.

  python3 bench/plot_results.py [--png DIR]   (needs matplotlib; see docs/performance.md)

--png DIR also writes PNG previews to DIR (for review; not committed).

Every chart is computed from the committed machine-readable results; no
value is typed in by hand. docs/assets/chart_data.json records every value
each chart plots, with its source file, so a chart can be checked against
the raw data. Output SVGs carry no timestamps, so regenerating them from the
same data yields the same files.

Medians are over repetitions (5); error bars, where drawn, span the minimum
and maximum over repetitions.
"""
import json
import os
import statistics

import matplotlib

matplotlib.use('svg')
import matplotlib.pyplot as plt  # noqa: E402

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
RES = os.path.join(ROOT, 'bench', 'results')
OUT = os.path.join(ROOT, 'docs', 'assets')

# Reference categorical slots 1-3 (validated all-pairs for colour-vision
# deficiency); every series also has its own marker and direct labels.
BLUE, ORANGE, AQUA = '#257de0', '#f47230', '#00b894'
INK, INK2, GRID = '#191919', '#666666', '#e6e6e6'
plt.rcParams.update({
    'font.family': 'DejaVu Sans', 'font.size': 10, 'axes.titlesize': 11,
    'axes.edgecolor': INK2, 'axes.labelcolor': INK, 'xtick.color': INK2, 'ytick.color': INK2,
    'axes.grid': True, 'grid.color': GRID, 'grid.linewidth': 0.8, 'axes.axisbelow': True,
    'axes.spines.top': False, 'axes.spines.right': False, 'legend.frameon': False,
    'svg.hashsalt': 'stratumfs', 'svg.fonttype': 'none', 'figure.facecolor': 'white',
    'axes.facecolor': 'white', 'lines.linewidth': 2, 'lines.markersize': 8,
})
trace = {}
PNG_DIR = None


def load(name):
    with open(os.path.join(RES, name)) as f:
        return json.load(f)


def runs(doc, rev, workload, cache=0, **params):
    rs = [r for r in doc['revisions'][rev]['runs'] if r['workload'] == workload and r['cache_mib'] == cache
          and all(r['params'].get(k) == v for k, v in params.items())]
    if not rs:
        raise KeyError((rev, workload, cache, params))
    return rs


def stat(values):
    return statistics.median(values), min(values), max(values)


def save(fig, name, source, data):
    trace[name] = {'source': source, 'values': data}
    path = os.path.join(OUT, name)
    fig.savefig(path, format='svg', metadata={'Date': None, 'Creator': None},
                bbox_inches='tight')
    # matplotlib ends path-data lines with a space; keep the files diff-clean.
    with open(path) as f:
        lines = [line.rstrip() for line in f]
    with open(path, 'w') as f:
        f.write('\n'.join(lines) + '\n')
    if PNG_DIR:
        fig.savefig(os.path.join(PNG_DIR, name[:-4] + '.png'), dpi=110, bbox_inches='tight')
    plt.close(fig)


def note(fig, text):
    # Reserve a band under the axes for the caption, so it never overlaps them.
    fig.tight_layout(rect=(0, 0.2, 1, 1))
    fig.text(0.01, 0.01, text, fontsize=8.5, color=INK2, ha='left', va='bottom', wrap=True)


def fmt_us(v):
    return f'{v:,.0f} µs' if v >= 100 else f'{v:.1f} µs' if v >= 10 else f'{v:.2f} µs'


# ---------------------------------------------------------------- 1. FUSE
def fuse_random_read():
    d = load('fuse_m3_aarch64.json')
    configs = [('m2', 'Milestone 2'), ('m3', 'Milestone 3,\nno cache'), ('m3-cache64', 'Milestone 3,\n64 MiB cache')]
    modes = [('dropped-cache', 'pages dropped before each read', BLUE, 'o'),
             ('kernel-cache', 'kernel page cache in front', ORANGE, 's')]
    fig, ax = plt.subplots(figsize=(7, 4.4))
    data = {}
    w = 0.36
    for j, (mode, label, color, _) in enumerate(modes):
        for i, (cfg, _) in enumerate(configs):
            r = [x for x in d['runs'] if x['config'] == cfg and x['fuse_mode'] == mode][0]
            s = r['summary']['rand_read_p50_us']
            x = i + (j - 0.5) * w
            ax.bar(x, s['median'], w - 0.04, color=color)
            ax.errorbar(x, s['median'], yerr=[[s['median'] - s['min']], [s['max'] - s['median']]],
                        color=INK, capsize=3, linewidth=1)
            ax.text(x, s['max'] + 6, f"{s['median']:.0f}", ha='center', va='bottom', fontsize=9, color=INK)
            data[f'{cfg}/{mode}'] = s
    ax.set_xticks(range(3), [c[1] for c in configs])
    ax.set_ylabel('median latency per 4 KiB read (µs)')
    ax.set_ylim(0, 450)
    ax.set_title('Random 4 KiB reads through FUSE (16 MiB file)', loc='left')
    from matplotlib.patches import Patch
    ax.legend(handles=[Patch(color=c, label=lab) for _, lab, c, _ in modes], loc='upper right', ncols=2)
    ax.grid(axis='x', visible=False)
    note(fig, '2,000 random pread(2) calls per run; median of 5 runs, bars span min–max. Native arm64, Docker '
              'Desktop VM, warm host page cache, no --sync. The 16 MiB file fits the 64 MiB cache: this is the '
              "cache's favourable case, not a general speed-up. Source: bench/results/fuse_m3_aarch64.json.")
    save(fig, 'fuse_random_read.svg', 'bench/results/fuse_m3_aarch64.json', data)


# ---------------------------------------------------------------- 2. cache
def cache_working_set():
    d = load('m3_comparison_aarch64.json')
    sets = [(64, '4 MiB'), (256, '16 MiB'), (1024, '64 MiB')]
    caches = [(0, 'cache off', BLUE, 'o'), (16, '16 MiB cache', ORANGE, 's'), (64, '64 MiB cache', AQUA, 'D')]
    fig, ax = plt.subplots(figsize=(8, 4.6))
    data = {}
    for j, (c, label, color, marker) in enumerate(caches):
        xs, ys, lo, hi = [], [], [], []
        for i, (chunks, _) in enumerate(sets):
            rs = runs(d, 'm34', 'ws_random_read', c, working_set_chunks=chunks)
            m, mn, mx = stat([r['latency_us']['p50'] for r in rs])
            hit = statistics.median(r['cache']['hits'] / max(1, r['cache']['hits'] + r['cache']['misses'])
                                    for r in rs) if c else None
            x = i + (j - 1) * 0.3
            xs.append(x); ys.append(m); lo.append(m - mn); hi.append(mx - m)
            ax.annotate((f'{m:.2f}' if m < 10 else f'{m:.0f}') + (f'\n{hit * 100:.0f}%' if hit is not None else ''), (x, m),
                        textcoords='offset points', xytext=(0, 9), ha='center', fontsize=8, color=INK)
            data[f'{label}/{chunks} chunks'] = {'p50_median': m, 'min': mn, 'max': mx, 'hit_ratio': hit}
        ax.errorbar(xs, ys, yerr=[lo, hi], fmt='none', ecolor=INK, capsize=3, linewidth=1)
        ax.plot(xs, ys, marker, color=color, label=label, linestyle='none',
                markeredgecolor='white', markeredgewidth=1)
    ax.set_yscale('log')
    ax.set_ylim(1, 5000)
    ax.set_xticks(range(3), [f'{s[1]} working set' for s in sets])
    ax.set_ylabel('median latency per 4 KiB read (µs, log scale)')
    ax.set_title('DATA cache: in-process reads against working-set size', loc='left')
    ax.legend(loc='upper left', ncols=3)
    ax.text(0.99, 0.97, 'labels: median µs and cache hit ratio', transform=ax.transAxes,
            ha='right', va='top', fontsize=8, color=INK2)
    note(fig, 'In-process (no kernel, no FUSE), final revision 7692891: 4,000 random 4 KiB reads after 2,000 '
              'warm-up reads in a 64 MiB file of distinct blocks; median of 5 runs, error bars (mostly smaller '
              'than the markers) span min–max. A 16 MiB '
              'cache holds 256 chunks, exactly the 16 MiB working set. Source: bench/results/m3_comparison_aarch64.json.')
    save(fig, 'cache_working_set.svg', 'bench/results/m3_comparison_aarch64.json (m34, ws_random_read)', data)


# ---------------------------------------------------------------- 3. extents
def extent_comparisons():
    d = load('m3_comparison_aarch64.json')
    es = [10, 100, 1000, 10000, 100000]
    series = [('m2', 'Milestone 2 linear scan (modeled count)', ORANGE, 's', '--'),
              ('m34', 'Milestone 3 binary search (counted)', BLUE, 'o', '-')]
    fig, ax = plt.subplots(figsize=(7, 4.6))
    data = {}
    for rev, label, color, marker, style in series:
        ys = []
        for e in es:
            r = runs(d, rev, 'frag_random_read', extents=e)[0]   # counts are identical across repetitions
            ys.append(r['extent_probes'] / r['extent_lookups'])
            data[f'{rev}/E={e}'] = {'comparisons_per_lookup': ys[-1], 'source': r['extent_probes_source']}
        ax.plot(es, ys, marker=marker, color=color, linestyle=style, label=label,
                markeredgecolor='white', markeredgewidth=1)
        ax.annotate(f'{ys[-1]:,.0f}' if ys[-1] >= 100 else f'{ys[-1]:.1f}', (es[-1], ys[-1]),
                    textcoords='offset points', xytext=(8, 0), va='center', fontsize=9, color=INK)
    ax.set_xscale('log'); ax.set_yscale('log')
    ax.set_xlabel('extents in the file (log scale)')
    ax.set_ylabel('comparisons per chunk lookup (log scale)')
    ax.set_title('Extent lookup cost: linear scan against binary search', loc='left')
    ax.legend(loc='upper left')
    note(fig, 'frag_random_read: 2,000 random 4 KiB reads over a sparse file whose even chunks are allocated '
              '(half the lookups hit holes). Milestone 3 counts come from its instrumented lookup; Milestone 2 '
              'counts are computed from its extent arrays for its linear loop, outside the timed region. '
              'Source: bench/results/m3_comparison_aarch64.json.')
    save(fig, 'extent_comparisons.svg', 'bench/results/m3_comparison_aarch64.json (frag_random_read)', data)


# ---------------------------------------------------------------- 4/5. recovery
def recovery():
    d = load('recovery_diag_m3_aarch64.json')['rows']
    hist = [r for r in d if r['experiment'] == 'history']
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(8.5, 4.4))
    xs = [r['image_bytes'] / 2**20 for r in hist]
    a1.plot(xs, [r['discovery_reads'] for r in hist], marker='o', color=BLUE, label='newest-block discovery')
    a1.plot(xs, [r['root_lookup_reads'] for r in hist], marker='s', color=ORANGE, linestyle='--',
            label='committed-root lookup')
    a1.set_xscale('log'); a1.set_ylim(0, 6)
    a1.set_xlabel('image size, same live state (MiB, log scale)'); a1.set_ylabel('read calls / block reads')
    a1.set_title('Work against history size', loc='left'); a1.legend(loc='upper left')
    a2.plot(xs, [r['discovery_us']['median'] for r in hist], marker='o', color=BLUE, label='discovery')
    a2.plot(xs, [r['reconstruction_us']['median'] for r in hist], marker='D', color=AQUA, linestyle=':',
            label='metadata reconstruction')
    a2.set_xscale('log'); a2.set_ylim(0, 80)
    a2.set_xlabel('image size, same live state (MiB, log scale)'); a2.set_ylabel('median time (µs)')
    a2.set_title('Time against history size', loc='left'); a2.legend(loc='upper left')
    note(fig, '100 live files; 0, 1,000, 5,000 and 20,000 earlier operations (images of 0.08–234 MB). Median of '
              '7 mounts, warm page cache, final tree. Discovery reads 3 calls and root lookup 2 block reads at every '
              'history size; total mount time still grows with live metadata and trailing garbage, so mounting is '
              'not constant-time. Source: bench/results/recovery_diag_m3_aarch64.json.')
    save(fig, 'recovery_history.svg', 'bench/results/recovery_diag_m3_aarch64.json (history)',
         {r['ops']: {'image_bytes': r['image_bytes'], 'discovery_reads': r['discovery_reads'],
                     'root_lookup_reads': r['root_lookup_reads'], 'discovery_us': r['discovery_us']['median'],
                     'reconstruction_us': r['reconstruction_us']['median']} for r in hist})

    fig, ax = plt.subplots(figsize=(7, 4.6))
    data = {}
    for kind, label, color, marker, style in (('garbage', 'random bytes', BLUE, 'o', '-'),
                                              ('garbage-forged', 'forged valid-header frames', AQUA, 'D', ':'),
                                              ('garbage-adv', 'damaged-header candidate every 16 B', ORANGE, 's', '--')):
        rows = [r for r in d if r['experiment'] == kind and r['G'] > 0]
        xs = [r['G'] / 2**20 for r in rows]
        ys = [r['discovery_us']['median'] / 1000 for r in rows]
        ax.plot(xs, ys, marker=marker, color=color, linestyle=style, label=label,
                markeredgecolor='white', markeredgewidth=1)
        ax.annotate(f'{ys[-1]:,.0f} ms', (xs[-1], ys[-1]), textcoords='offset points', xytext=(8, 0),
                    va='center', fontsize=9, color=INK)
        data[kind] = {r['G']: {'discovery_ms': r['discovery_us']['median'] / 1000,
                               'reads': r['discovery_reads'], 'bytes_read': r['discovery_bytes_read']} for r in rows}
    ax.set_xscale('log'); ax.set_yscale('log')
    ax.set_xlabel('trailing garbage after the newest valid frame (MiB, log scale)')
    ax.set_ylabel('newest-block discovery (ms, log scale)')
    ax.set_title('Newest-block discovery against trailing garbage', loc='left')
    ax.legend(loc='upper left')
    note(fig, 'Live state: 100 files. Median of 7 mounts, warm page cache, final tree. A clean tail costs 3 read '
              'calls; garbage is scanned backwards, so beyond fixed overheads its cost grows in proportion to '
              'its size (unbounded). '
              'Source: bench/results/recovery_diag_m3_aarch64.json.')
    save(fig, 'recovery_garbage.svg', 'bench/results/recovery_diag_m3_aarch64.json (garbage*)', data)


# ---------------------------------------------------------------- 6. metadata
def metadata_scaling():
    d = load('scale_aarch64.json')
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(8.5, 4.4))
    data = {}
    for rev, label, color, marker, style in (('m2', 'Milestone 2', ORANGE, 's', '--'),
                                             ('m3', 'Milestone 3', BLUE, 'o', '-')):
        sizes = sorted({r['params']['live_files'] for r in d['revisions'][rev]['runs']})
        lat, byt = [], []
        for n in sizes:
            rs = [r for r in d['revisions'][rev]['runs'] if r['workload'] == 'scale_create'
                  and r['params']['live_files'] == n]
            lat.append(stat([r['latency_us']['p50'] for r in rs])[0] / 1000)
            byt.append(statistics.median(r['bytes_appended'] / r['ops'] for r in rs) / 1000)
            data[f'{rev}/{n}'] = {'create_p50_ms': lat[-1], 'kB_appended_per_create': byt[-1]}
        a1.plot(sizes, lat, marker=marker, color=color, linestyle=style, label=label)
        a2.plot(sizes, byt, marker=marker, color=color, linestyle=style, label=label)
    for ax, yl, title in ((a1, 'median create latency (ms, log)', 'Create latency'),
                          (a2, 'bytes appended per create (kB, log)', 'Bytes appended per create')):
        ax.set_xscale('log'); ax.set_yscale('log')
        ax.set_xlabel('live files before the creates (log scale)'); ax.set_ylabel(yl)
        ax.set_title(title, loc='left'); ax.legend(loc='upper left')
    note(fig, 'In-process: 200 creates after a fixture of N empty files; median of 5 runs. Every mutation '
              're-serializes the whole metadata snapshot, so a metadata-only operation appends bytes '
              'proportional to the namespace (no file data is written). Source: bench/results/scale_aarch64.json.')
    save(fig, 'metadata_scaling.svg', 'bench/results/scale_aarch64.json (scale_create)', data)


# ---------------------------------------------------------------- 7. amplification
def write_amplification():
    d = load('m3_comparison_aarch64.json')
    m = load('measure_m3_aarch64.json')
    items = []

    def wamp(label, w, **p):
        v = statistics.median(r['write_amplification'] for r in runs(d, 'm34', w, **p))
        items.append((label, v, BLUE, 'in process'))
    wamp('sequential 16 MiB write, 128 KiB requests', 'seq_write', file_bytes=16 << 20)
    wamp('whole-chunk write, 10-extent file', 'frag_write_replace', extents=10)
    wamp('4 KiB random overwrite, 16 MiB file', 'rand_overwrite', file_bytes=16 << 20)
    wamp('4 KiB overwrite in a hot 16-chunk region', 'rmw_overwrite_hot')
    wamp('whole-chunk write, 100,000-extent file', 'frag_write_replace', extents=100000)
    for r in m['runs']:
        if r['workload'] == '4096-byte overwrite' and r['overwrites'] == 4000:
            items.append((f"4 KiB overwrite through FUSE, {r['fault_rate'] * 100:.0f}% write faults",
                          r['amplification'], ORANGE, 'through FUSE'))
    items.sort(key=lambda x: x[1])
    fig, ax = plt.subplots(figsize=(8.5, 4.6))
    ys = range(len(items))
    for y, (label, v, color, _) in zip(ys, items):
        ax.barh(y, v, 0.6, color=color)
        ax.text(v + 0.4, y, f'{v:.1f}×', va='center', fontsize=9, color=INK)
    ax.set_yticks(list(ys), [i[0] for i in items])
    ax.set_xlim(0, 30)
    ax.set_xlabel('write amplification (image bytes appended / logical bytes written)')
    ax.set_title('Write amplification', loc='left')
    from matplotlib.patches import Patch
    ax.legend(handles=[Patch(color=BLUE, label='in process (fsbench)'), Patch(color=ORANGE, label='through FUSE (measure.py)')],
              loc='lower right')
    ax.grid(axis='y', visible=False)
    note(fig, 'Each mutation appends rewritten 64 KiB chunks plus the complete metadata snapshot. Device framing '
              'is included; physical storage activity is not measured. Medians of 5 runs (in process) or single '
              'runs (FUSE, 4,000 overwrites). Sources: bench/results/m3_comparison_aarch64.json, '
              'bench/results/measure_m3_aarch64.json.')
    save(fig, 'write_amplification.svg', 'm3_comparison_aarch64.json (m34), measure_m3_aarch64.json',
         {i[0]: {'amplification': i[1], 'kind': i[3]} for i in items})


if __name__ == '__main__':
    import sys
    if '--png' in sys.argv:
        PNG_DIR = sys.argv[sys.argv.index('--png') + 1]
        os.makedirs(PNG_DIR, exist_ok=True)
    os.makedirs(OUT, exist_ok=True)
    fuse_random_read()
    cache_working_set()
    extent_comparisons()
    recovery()
    metadata_scaling()
    write_amplification()
    with open(os.path.join(OUT, 'chart_data.json'), 'w') as f:
        json.dump(trace, f, indent=1, sort_keys=True)
        f.write('\n')
    print('wrote', ', '.join(sorted(trace)))
