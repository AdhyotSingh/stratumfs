# Performance methodology and results

This document describes how StratumFS performance is measured and compares
revisions against the pre-optimization baseline (commit `05708c3`).
[Compared revisions](#compared-revisions) maps each label to its commit and
to its identifier in the raw results.
Recovery-cost diagnostics are in
[reliability.md](reliability.md#recovery-complexity).

Charts: [Charts](#charts) (generated from `bench/results/` by
`bench/plot_results.py`). Headline numbers with their exact configurations:
[Headline figures](#headline-figures-and-how-to-reproduce-them).

## Harness

`bench/fsbench.c` is an **in-process, filesystem-level** benchmark. It calls
one revision's own FUSE operation table (`create`, `read`, `write`,
`truncate`, ...) directly, through a thin per-revision adapter
(`bench/adapter.h`):

* `bench/adapter_m2.c` for the single-file baseline implementation;
* `bench/adapter_m3.c` for the modular implementation (every later revision).

The workload code is identical for every revision. There is no kernel, no
FUSE transport and no kernel page cache in front of the file system, so the
extent-lookup and DATA-read paths are measured directly. These are
**internal measurements, not end-to-end application performance.**

`bench/compare.sh NAME=REV ...` exports each revision with `git archive`
(nothing is checked out), copies the *current* harness over it, builds it
with the same compiler and flags, and runs it in a fresh container:

```sh
make docker-image
bench/compare.sh m2=05708c3 current=WORKTREE   # -> build/bench/results/*.json
make bench BENCH_ARGS="-q"                     # quick run of this tree (Linux)
```

Every byte that a workload reads is checked against an in-memory model.

## Metrics

| Metric | Definition |
|---|---|
| logical bytes | bytes the workload asked to read or write |
| op latency | wall time of one operation call (`CLOCK_MONOTONIC`); p50/p90/p99/max over the run |
| seconds | sum of op latencies; harness work between calls (verification) is excluded |
| throughput | logical bytes / seconds (MiB/s) |
| device read calls | `pread(2)` calls issued by the strand device (`strand_stats_t.reads`). A whole-block read is two calls (header, then the rest). These are host system calls, which the host page cache may satisfy; they are **not** physical storage reads |
| device bytes read | bytes returned by those calls |
| read amplification | device bytes read / logical bytes read |
| bytes appended | growth of the image file during the run (frames include device framing) |
| write amplification | bytes appended / logical bytes written |
| extent probes | extent-key comparisons in chunk lookups: counted by the revision's own code where it is instrumented, or, for the baseline, computed outside the timed region from its in-memory array for its linear scan (`extent_probes_source`: `modeled`) |

## Workloads

All seeds are fixed and recorded in each result's `params`. File data is a
deterministic pattern. Requests are 128 KiB (FUSE's default `max_read` /
`max_write`) unless stated. Chunks (DATA payloads) are 65,496 bytes.

| Workload | Definition |
|---|---|
| `seq_write` | create one file, write 1 MiB and 16 MiB sequentially |
| `seq_read` | after a remount, read the file sequentially |
| `rand_read_aligned` | 4,000 × 4 KiB reads at 4 KiB-aligned offsets (seed 537) |
| `rand_read_unaligned` | 4,000 reads of 1–16,384 bytes at arbitrary offsets (seed 538) |
| `rand_overwrite` | 300 × 4 KiB overwrites at aligned offsets (seed 539); one transaction each |
| `frag_random_read` | sparse file with E allocated chunks at even indices (holes between), E = 10 … 100,000; 2,000 × 4 KiB reads uniformly over the file |
| `frag_boundary_read` | the same file; 2,000 × 8 KiB reads straddling a chunk boundary |
| `frag_write_into_hole` / `frag_write_replace` | 50 (20 for E = 100,000) whole-chunk writes into a hole (insertion) or onto an allocated chunk (replacement) |
| `ws_random_read` | dense 1,024-chunk (64 MiB) file of distinct DATA blocks; 2,000 warm-up reads, then 4,000 × 4 KiB random reads within the first W chunks, W = 64 (4 MiB), 256 (16 MiB), 1,024 (64 MiB) |
| `seq_scan_second_pass` | two sequential scans of the 64 MiB file; the second is measured |
| `hot_cold_mix` | 90 % of reads within 32 hot chunks, 10 % uniform over the file |
| `rmw_overwrite_hot` | 200 × 4 KiB overwrites within 16 chunks (each reads the old chunk) |
| `create`, `rename`, `truncate`, `utimens`, `unlink`, `mkdir`, `rmdir` | 1,000 operations each in one directory |
| `mount_files` / `mount_extents` | 7 mounts of an image holding 100 … 50,000 empty files, or one file of 1,000 / 100,000 extents |
| `scale_create` / `scale_utimens` | 200 creates, or 200 `utimens` calls, after a fixture of 100, 1,000 or 10,000 empty files (`-w scale`) |

The fragmented, working-set and mount images are built by **fixtures**
(`ba_fixture_sparse`, `ba_fixture_files`), which publish a large state with
a single commit through the revision's own serializer. Building them one
transaction at a time would rewrite the full snapshot per operation. Results
on fixtures measure access to the state, not its construction.

## Experimental conditions

| Condition | Value |
|---|---|
| Host | Apple Silicon MacBook Air, Docker Desktop (10 CPUs, 7.7 GiB VM memory) |
| Kernel | `7.0.14-linuxkit` (Docker Desktop VM), native arm64 |
| Image | `stratumfs-dev` (Debian 12.15), gcc 12.2.0, libfuse 3.14.0 |
| Flags | `-std=c11 -O2 -g -D_FILE_OFFSET_BITS=64` |
| Image location | container `/tmp` (overlay file system on the VM disk) |
| Durability | default (no `--sync`); no fsync in any workload |
| Page cache | **warm and not controlled.** The image is read through the VM's page cache, which Docker Desktop does not let us drop reliably. No cold-cache result is claimed |
| Repetitions | 5 per workload; tables report the median of the per-repetition values, with the min–max range |

Emulated amd64 timings are not reported: QEMU emulation dominates them.

## Compared revisions

File names, raw results and reproduction commands keep their original short
identifiers, so every result stays reproducible:

| Label | Commit | Raw identifier | What it is |
|---|---|---|---|
| Baseline | `05708c3` | `m2` | Pre-optimization, single-file implementation: linear extent lookup, native-structure encoding |
| Modular | `1dfb332` | `m31` | Baseline split into modules |
| Portable encoding | `bf01595` | `m32` | Adds explicit little-endian encoding |
| Sorted extents | `d52e64e` | `m33` | Adds sorted extents, binary search and the O(E) order check at mount |
| Optimized | `7692891` | `m34`; `m3` and `m3-cache64` in the FUSE results | Adds the optional DATA cache (off unless stated) |
| Optimized, metadata-scaling run | `172749f` | `m3` in `scale_aarch64.json` | The tree measured by the `scale` workload |

Each row from Modular to Optimized includes the changes above it.

## Pre-optimization baseline

Raw results: `bench/results/m2_baseline_aarch64.json` (5 repetitions,
measured before any later change). The comparison below re-measures
the baseline in the same session as every later revision.

## Extent indexing

Each file maps chunk indices to DATA blocks: one `Extent` per allocated
65,496-byte chunk, holes have none. Since `d52e64e` the array is kept
**sorted by strictly increasing chunk index** (so it has no duplicates) by
every operation, and all of them share one lower-bound binary search
(`src/extent.c`).

| Operation | Baseline (linear, unsorted) | Optimized (sorted, binary search) |
|---|---|---|
| Lookup (`extent_find`) | O(E) comparisons, linear scan | **O(log E)** comparisons |
| Insert into a hole (`extent_set`) | O(E) scan, then append (unsorted) | O(log E) search + **O(E − i) element move** + realloc |
| Insert past the last chunk (appending writes) | O(E) scan | O(log E), no move |
| Replace a mapping | O(E) scan | O(log E), no move |
| Truncate: index work (`extent_truncate`) | O(E) filter | O(log E) to locate the cutoff; dropping the tail is O(1) (the count shrinks, memory is kept) |
| Snapshot encoding / decoding | O(E) | O(E) |
| Validation at mount | O(E log E) sort + O(E) checks | O(E) order check (+ O(E log E) sort only for unsorted snapshots from earlier revisions) + O(E) checks |
| Memory | 16 bytes per extent | 16 bytes per extent (unchanged) |

These rows are the **extent-index work only**. A complete mutation, including a
truncate, also pays, unchanged from the baseline:

| Cost of every mutating request | Size |
|---|---|
| copying the live state into the transaction (`state_copy`) | O(n + E + Σ path lengths) for the whole namespace |
| reading and rewriting each partially covered chunk (writes; a truncate inside a chunk) | one 64 KiB read and one 64 KiB append per such chunk |
| encoding and appending the full snapshot | O(S) bytes, S ≥ 16 · E for the extents alone |
| the COMMIT append (and, with `--sync`, two `fsync` calls) | O(1) |

So a truncate of a large file is O(n + E + S) overall, dominated by the copy
and the snapshot; only its index step became logarithmic. Not everything is
logarithmic either: inserting into the middle of a large file still moves
elements.

**Fixture-level microbenchmark** (`make bench-extent`,
`bench/extent_bench.c`; raw: `bench/results/extent_lookup_aarch64.json`).
Not end-to-end: it times lookups on in-memory arrays. E extents at even
indices, uniformly random keys over [0, 2E) (half are holes), the
baseline loop copied verbatim; median of 5 runs, arm64, warm caches:

| E | linear (baseline) ns / lookup | comparisons | binary ns / lookup | comparisons | speed-up |
|---|---|---|---|---|---|
| 10 | 9.3 | 7.8 | 27.3 | 4.5 | **0.3× (slower)** |
| 100 | 44.8 | 75.2 | 49.5 | 7.7 | 0.9× |
| 1,000 | 377.7 | 749.4 | 74.5 | 11.0 | 5.1× |
| 10,000 | 3,478.9 | 7,523 | 101.0 | 14.4 | 34× |
| 100,000 | 35,277.6 | 74,331 | 145.8 | 17.7 | 242× |

Building a map of E extents (ns per insert):

| E | sorted, appending | sorted, random order | sorted, front inserts | baseline, random order |
|---|---|---|---|---|
| 1,000 | 27.2 | 167.8 | 191.2 | 271.1 |
| 10,000 | 29.1 | 986.4 | 1,862.2 | 2,340.1 |
| 100,000 | 24.2 | 11,832.0 | 23,866.0 | 23,103.3 |

Comparisons follow log₂ E as expected (`tests/extent_test.c` checks the
bound at E = 100,000). For tiny files the binary search is slower than the
linear scan (by about 18 ns, including the diagnostic counter), which is
negligible against a block read. Front insertion costs as much as the old
linear insert; appending writes, the common case, cost nothing extra.

## DATA cache

An optional, bounded, in-memory cache of DATA payloads (`src/cache.c`,
integrated in `src/store.c`). **It is disabled by default.** Without it,
every DATA read goes to the device and is verified, exactly as before; that
uncached mode remains the strict integrity baseline.

```sh
stratumfs --cache-mib 64 disk.img mnt     # or --cache-mib=64; 0 disables
```

| Aspect | Design |
|---|---|
| Scope | One cache per open device instance (`Store`), created after the image is opened, destroyed when it is closed. A remount starts empty. Two open devices never share a cache |
| Key | The DATA block's device offset. Within one device instance an offset names exactly one immutable block for the instance's lifetime (appends never reuse an offset), so a key never needs invalidation |
| Contents | Only DATA payloads, never META or COMMIT blocks; the cache plays no part in recovery or publication |
| Admission | Read-through only: after `strand_read` verified the frame's checksums and the StratumFS header decoded as DATA of exactly one chunk. Failed, partial, damaged, foreign, wrongly typed and unverifiable blocks are never admitted. Blocks being written are not inserted: the next read of a new block is a miss |
| Lookup | Chained hash table, power-of-two size, doubled while entries exceed buckets: O(1) expected |
| Replacement | Least recently used; a hit makes an entry most recent. Deterministic |
| Overwrites | A write publishes a new block at a new offset, so a later read misses on the new offset and can never see the old block's bytes. The old entry stays until evicted (still immutable, merely unreachable) |
| Poisoning, degraded mode | The cache is dropped and caching stops for the rest of the instance; all later reads go to the device and are verified. Mutations stay refused as before; the cache does not change any mutation path |
| Failure | If the cache or an entry cannot be allocated, the read proceeds uncached (counted as a bypass); reads never fail because of the cache |
| Concurrency | None needed: FUSE runs single-threaded |

**Capacity accounting.** `--cache-mib N` allows N × 2²⁰ bytes of cached
payload, that is ⌊N × 2²⁰ / 65,496⌋ entries (16 per MiB). Actual memory is
higher: each entry carries a 32-byte header plus the allocator's overhead
(typically 16 bytes) and the hash table holds one pointer per bucket
(`overhead_bytes` in the statistics reports headers and table). Entries are
allocated on admission, so an unused capacity costs nothing: even the
maximum, 65,536 MiB, allocates 264 bytes up front (a 136-byte descriptor
and a 16-bucket table). Values: decimal digits
only, 0 … 65,536; signs, units, fractions, hexadecimal and overflowing
numbers are rejected with exit status 2 before anything is opened.

**Large capacities.** At the maximum (65,536 MiB) the cache may hold
1,049,232 payloads (64 GiB); the entry headers add ≈ 34 MB, the hash table
grows by doubling to 2²¹ buckets (16 MiB, and briefly the old 8 MiB table as
well), and the allocator adds its per-allocation overhead. None of this is
reserved in advance. A failed allocation of the cache, an entry or a larger
table only skips caching. On Linux with memory overcommit, however, `malloc`
rarely fails: a capacity larger than the memory actually available is not
refused, and the daemon can be killed by the out-of-memory killer as the
cache fills. That is a process crash: published state survives, but the
mount is lost. **Choose a capacity well below the available memory**; 65,536
is an input limit, not a memory guarantee.

**Integrity trade-off.** A cache hit does **not** read or re-verify the
device. If the storage under a cached block is damaged after the block was
verified and admitted, the cache keeps serving the verified bytes; an
uncached mount (or the next remount) detects the damage and fails the read
with `EIO`. Recomputing a checksum over the cached copy would not detect
damage to the storage, so none is done. Cached operation therefore does not
preserve identical detection of corruption introduced after admission
(tested in `tests/cache_test.c`, `integrity_test`). Damage present before
admission is detected exactly as without the cache, every time.

**Counters** (`cache_stats_t`; `store_cache_stats`):

| Counter | Counts |
|---|---|
| `lookups` | DATA reads that consulted the cache (holes never do) |
| `hits` | lookups served from memory; each avoided one device block read (two `pread` calls and a checksum). It does not mean that physical storage was spared: the host page cache may hold those bytes |
| `misses` | lookups that went to the device |
| `admissions`, `evictions` | payloads inserted; least recently used payloads dropped for room |
| `bypasses` | admissions skipped (allocation failure, or a capacity below one block) |
| `entries`, `bytes`, `peak_bytes` | current and peak cached payload |
| `overhead_bytes` | entry headers and hash table |

## Baseline and optimized comparison

All revisions were measured in **one session**, one after another, with the
same harness, compiler and flags (`bench/compare.sh -a "-r 5 -c 0,16,64"
m2=05708c3 m31=1dfb332 m32=bf01595 m33=d52e64e m34=7692891`). Native arm64,
warm host page cache, no `--sync`, 5 repetitions; cells are the median of
the per-repetition values with the min–max range. Raw runs:
`bench/results/m3_comparison_aarch64.json` (`bench/summarize.py
bench/results/m3_comparison_aarch64.json:m2 ...:m34 --metric p50` prints
any metric). The columns are the [compared revisions](#compared-revisions);
the optimized revision runs with its cache disabled.

These are **in-process filesystem-level** measurements (no kernel, no FUSE
transport). End-to-end FUSE results follow separately. Differences of 1–2 %
are within run-to-run variation (compare the ranges).

### Sequential and random I/O

Throughput, MiB/s:

| workload | Baseline | Modular | Portable encoding | Sorted extents | Optimized, no cache | optimized vs baseline |
|---|---|---|---|---|---|---|
| seq_write 1 MiB | 131 [129–132] | 131 [129–132] | 129 [79.8–132] | 129 [125–130] | 131 [124–132] | 0.01 (+0.0%) |
| seq_write 16 MiB | 124 [117–126] | 125 [123–126] | 123 [118–125] | 123 [120–124] | 122 [119–125] | -1.50 (-1.2%) |
| seq_read 1 MiB | 177 [175–178] | 177 [176–178] | 175 [106–178] | 176 [175–177] | 177 [175–178] | 0.46 (+0.3%) |
| seq_read 16 MiB | 172 [168–176] | 176 [169–176] | 171 [169–176] | 172 [170–175] | 172 [142–175] | 0.67 (+0.4%) |
| rand_read_aligned 16 MiB | 15.5 [15.4–15.6] | 15.5 [15.1–15.7] | 15.5 [15.1–15.6] | 15.3 [15.1–15.7] | 15.5 [15.2–15.7] | -0.03 (-0.2%) |
| rand_read_unaligned 16 MiB | 29.2 [28.6–29.2] | 29.3 [29.0–29.5] | 29.3 [27.8–29.4] | 29.2 [28.4–29.5] | 28.9 [27.4–29.5] | -0.30 (-1.0%) |
| rand_overwrite 16 MiB | 7.02 [5.70–7.08] | 7.15 [7.05–7.27] | 6.84 [6.62–7.08] | 6.95 [6.70–7.06] | 7.00 [4.73–7.05] | -0.01 (-0.2%) |

Median latency, µs:

| workload | Baseline | Modular | Portable encoding | Sorted extents | Optimized, no cache | optimized vs baseline |
|---|---|---|---|---|---|---|
| seq_write 16 MiB | 1,008 [994–1,038] | 1000 [990–1,006] | 1,012 [1,003–1,056] | 1,012 [1,010–1,027] | 1,016 [1,004–1,033] | 8.71 (+0.9%) |
| seq_read 16 MiB | 720 [711–722] | 710 [709–715] | 715 [711–726] | 718 [715–724] | 717 [715–822] | -2.75 (-0.4%) |
| rand_read_aligned 16 MiB | 235 [235–237] | 235 [233–238] | 234 [234–238] | 238 [233–239] | 235 [233–238] | -0.38 (-0.2%) |
| rand_read_unaligned 16 MiB | 237 [236–240] | 236 [234–238] | 236 [235–246] | 237 [234–240] | 237 [234–240] | 0.17 (+0.1%) |
| rand_overwrite 16 MiB | 518 [518–583] | 508 [500–515] | 526 [512–545] | 519 [514–528] | 518 [515–865] | 0.42 (+0.1%) |

p99 latency, µs:

| workload | Baseline | Modular | Portable encoding | Sorted extents | Optimized, no cache | optimized vs baseline |
|---|---|---|---|---|---|---|
| rand_read_aligned 16 MiB | 480 [480–483] | 481 [476–492] | 478 [477–491] | 493 [475–514] | 483 [475–494] | 2.58 (+0.5%) |
| rand_overwrite 16 MiB | 1,037 [1,017–1,702] | 1,007 [985–1,024] | 1,048 [1,026–1,154] | 1,026 [1,019–1,113] | 1,030 [1,020–1,932] | -6.67 (-0.6%) |

Sequential and random I/O on ordinary files is unchanged (within ±1.5 %):
it is dominated by reading and checksumming whole 64 KiB blocks (a 4 KiB
random read costs ≈ 235 µs, read amplification ≈ 16) and, for writes, by
whole-chunk rewrites and full-snapshot commits.

### Fragmented and sparse files (E extents, holes between)

Median latency, µs:

| workload | Baseline | Modular | Portable encoding | Sorted extents | Optimized, no cache | optimized vs baseline |
|---|---|---|---|---|---|---|
| frag_random_read E=10 | 231 [231–231] | 230 [230–230] | 230 [230–230] | 230 [230–230] | 230 [230–230] | -1.50 (-0.6%) |
| frag_random_read E=1,000 | 231 [231–231] | 230 [230–230] | 230 [230–230] | 230 [230–230] | 230 [230–230] | -1.54 (-0.7%) |
| frag_random_read E=10,000 | 231 [231–231] | 231 [230–231] | 231 [230–231] | 230 [188–230] | 230 [230–230] | -1.29 (-0.6%) |
| frag_random_read E=100,000 | 238 [237–241] | 236 [236–237] | 236 [235–236] | 230 [230–231] | 230 [230–232] | -7.92 (-3.3%) |
| frag_boundary_read E=10 | 233 [233–235] | 232 [232–232] | 232 [232–232] | 232 [231–233] | 232 [232–232] | -1.62 (-0.7%) |
| frag_boundary_read E=1,000 | 234 [234–235] | 234 [234–235] | 233 [233–235] | 234 [232–237] | 234 [232–241] | -0.42 (-0.2%) |
| frag_boundary_read E=10,000 | 240 [240–242] | 240 [239–240] | 240 [239–242] | 234 [233–238] | 234 [232–239] | -6.88 (-2.9%) |
| frag_boundary_read E=100,000 | 308 [304–309] | 306 [304–308] | 304 [303–307] | 234 [233–238] | 236 [233–244] | -72.6 (-23.6%) |
| frag_write_into_hole E=10 | 258 [257–274] | 258 [253–261] | 258 [253–262] | 260 [256–263] | 260 [258–267] | 2.33 (+0.9%) |
| frag_write_into_hole E=1,000 | 324 [320–325] | 325 [322–326] | 326 [318–332] | 329 [327–334] | 331 [326–349] | 7.58 (+2.3%) |
| frag_write_into_hole E=10,000 | 889 [886–956] | 894 [892–897] | 920 [912–927] | 927 [916–934] | 932 [926–1,007] | 42.5 (+4.8%) |
| frag_write_into_hole E=100,000 | 6,534 [6,479–6,600] | 6,492 [6,472–6,647] | 6,946 [6,914–7,567] | 6,956 [6,881–7,506] | 7,016 [6,882–7,727] | 482 (+7.4%) |
| frag_write_replace E=10 | 258 [253–261] | 255 [254–261] | 259 [252–263] | 259 [257–261] | 261 [258–264] | 3.08 (+1.2%) |
| frag_write_replace E=1,000 | 325 [323–327] | 324 [321–327] | 328 [321–336] | 330 [328–341] | 332 [325–343] | 6.42 (+2.0%) |
| frag_write_replace E=10,000 | 893 [879–952] | 882 [872–896] | 927 [909–934] | 931 [913–955] | 922 [920–960] | 28.9 (+3.2%) |
| frag_write_replace E=100,000 | 6,616 [6,460–6,697] | 6,462 [6,443–6,534] | 6,970 [6,879–7,568] | 7,059 [7,034–7,468] | 7,104 [7,002–9,124] | 488 (+7.4%) |

p99 latency, µs:

| workload | Baseline | Modular | Portable encoding | Sorted extents | Optimized, no cache | optimized vs baseline |
|---|---|---|---|---|---|---|
| frag_random_read E=10 | 248 [244–280] | 247 [240–249] | 249 [244–317] | 278 [245–327] | 251 [244–313] | 3.04 (+1.2%) |
| frag_random_read E=1,000 | 244 [241–249] | 248 [245–277] | 252 [244–256] | 271 [247–291] | 245 [244–253] | 0.92 (+0.4%) |
| frag_random_read E=10,000 | 250 [249–258] | 252 [250–255] | 253 [247–264] | 251 [246–389] | 252 [242–253] | 2.04 (+0.8%) |
| frag_random_read E=100,000 | 323 [318–334] | 317 [316–322] | 318 [316–320] | 315 [247–340] | 268 [244–336] | -54.7 (-16.9%) |
| frag_boundary_read E=10 | 251 [248–327] | 252 [252–272] | 254 [246–310] | 265 [251–308] | 256 [248–337] | 4.12 (+1.6%) |
| frag_boundary_read E=1,000 | 250 [246–252] | 253 [250–258] | 266 [250–291] | 275 [245–314] | 277 [247–467] | 27.6 (+11.1%) |
| frag_boundary_read E=10,000 | 255 [252–288] | 262 [251–291] | 274 [254–334] | 282 [253–336] | 287 [249–1,302] | 31.6 (+12.4%) |
| frag_boundary_read E=100,000 | 352 [331–372] | 341 [338–373] | 334 [332–371] | 264 [255–378] | 320 [247–354] | -32.0 (-9.1%) |
| frag_write_into_hole E=10 | 325 [305–458] | 330 [283–2,142] | 351 [319–424] | 326 [308–353] | 345 [330–445] | 19.7 (+6.0%) |
| frag_write_into_hole E=1,000 | 396 [376–418] | 374 [350–1,420] | 380 [370–450] | 422 [396–452] | 377 [364–606] | -19.3 (-4.9%) |
| frag_write_into_hole E=10,000 | 1,111 [955–1,407] | 1,019 [948–1,029] | 1,006 [974–1,060] | 1,080 [1,012–1,089] | 1,116 [1,010–1,346] | 5.00 (+0.4%) |
| frag_write_into_hole E=100,000 | 6,822 [6,650–6,899] | 6,594 [6,568–7,264] | 7,463 [7,180–8,025] | 7,412 [7,172–11,714] | 7,716 [7,166–9,744] | 894 (+13.1%) |
| frag_write_replace E=10 | 287 [272–376] | 281 [274–284] | 296 [274–347] | 277 [271–423] | 294 [279–558] | 7.42 (+2.6%) |
| frag_write_replace E=1,000 | 455 [340–459] | 415 [357–1,597] | 382 [376–454] | 457 [424–531] | 461 [383–737] | 6.58 (+1.4%) |
| frag_write_replace E=10,000 | 1,004 [962–1,297] | 929 [888–1,155] | 1,044 [960–1,256] | 1,133 [986–1,465] | 1,074 [951–1,296] | 69.5 (+6.9%) |
| frag_write_replace E=100,000 | 7,018 [6,668–8,793] | 6,742 [6,552–7,272] | 7,491 [7,451–8,189] | 7,801 [7,505–9,391] | 8,043 [7,486–15,246] | 1,025 (+14.6%) |

Extent-key comparisons per run (2,000 reads; 50 or 20 writes). Baseline
read counts are computed from its array layout for its linear loop
(`extent_probes_source`: `modeled`); its writes were not modeled:

| workload | Baseline | Modular | Portable encoding | Sorted extents | Optimized, no cache | optimized vs baseline |
|---|---|---|---|---|---|---|
| frag_random_read E=10 | 16,488 [16,488–16,488] | 16,488 [16,488–16,488] | 16,488 [16,488–16,488] | 9,595 [9,595–9,595] | 9,595 [9,595–9,595] | -6,893 (-41.8%) |
| frag_random_read E=1,000 | 1,604,948 [1,604,948–1,604,948] | 1,604,948 [1,604,948–1,604,948] | 1,604,948 [1,604,948–1,604,948] | 23,369 [23,369–23,369] | 23,369 [23,369–23,369] | -1,581,579 (-98.5%) |
| frag_random_read E=10,000 | 16,156,024 [16,156,024–16,156,024] | 16,156,024 [16,156,024–16,156,024] | 16,156,024 [16,156,024–16,156,024] | 30,803 [30,803–30,803] | 30,803 [30,803–30,803] | -16,125,221 (-99.8%) |
| frag_random_read E=100,000 | 154,289,124 [154,289,124–154,289,124] | 154,289,124 [154,289,124–154,289,124] | 154,289,124 [154,289,124–154,289,124] | 37,051 [37,051–37,051] | 37,051 [37,051–37,051] | -154,252,073 (-100.0%) |
| frag_boundary_read E=10 | 31,757 [31,757–31,757] | 31,757 [31,757–31,757] | 31,757 [31,757–31,757] | 18,007 [18,007–18,007] | 18,007 [18,007–18,007] | -13,750 (-43.3%) |
| frag_boundary_read E=1,000 | 3,004,944 [3,004,944–3,004,944] | 3,004,944 [3,004,944–3,004,944] | 3,004,944 [3,004,944–3,004,944] | 43,897 [43,897–43,897] | 43,897 [43,897–43,897] | -2,961,047 (-98.5%) |
| frag_boundary_read E=10,000 | 30,183,112 [30,183,112–30,183,112] | 30,183,112 [30,183,112–30,183,112] | 30,183,112 [30,183,112–30,183,112] | 57,434 [57,434–57,434] | 57,434 [57,434–57,434] | -30,125,678 (-99.8%) |
| frag_boundary_read E=100,000 | 301,294,088 [301,294,088–301,294,088] | 301,294,088 [301,294,088–301,294,088] | 301,294,088 [301,294,088–301,294,088] | 70,748 [70,748–70,748] | 70,748 [70,748–70,748] | -301,223,340 (-100.0%) |
| frag_write_into_hole E=10 | not modeled | 720 [720–720] | 720 [720–720] | 261 [261–261] | 261 [261–261] | - |
| frag_write_into_hole E=1,000 | not modeled | 51,225 [51,225–51,225] | 51,225 [51,225–51,225] | 551 [551–551] | 551 [551–551] | - |
| frag_write_into_hole E=10,000 | not modeled | 501,225 [501,225–501,225] | 501,225 [501,225–501,225] | 722 [722–722] | 722 [722–722] | - |
| frag_write_into_hole E=100,000 | not modeled | 2,000,190 [2,000,190–2,000,190] | 2,000,190 [2,000,190–2,000,190] | 355 [355–355] | 355 [355–355] | - |
| frag_write_replace E=10 | not modeled | 576 [576–576] | 576 [576–576] | 275 [275–275] | 275 [275–275] | - |
| frag_write_replace E=1,000 | not modeled | 28,239 [28,239–28,239] | 28,239 [28,239–28,239] | 555 [555–555] | 555 [555–555] | - |
| frag_write_replace E=10,000 | not modeled | 250,215 [250,215–250,215] | 250,215 [250,215–250,215] | 712 [712–712] | 712 [712–712] | - |
| frag_write_replace E=100,000 | not modeled | 1,007,104 [1,007,104–1,007,104] | 1,007,104 [1,007,104–1,007,104] | 356 [356–356] | 356 [356–356] | - |

### Metadata operations and mount

Median latency per operation (1,000 operations in one directory), µs:

| workload | Baseline | Modular | Portable encoding | Sorted extents | Optimized, no cache | optimized vs baseline |
|---|---|---|---|---|---|---|
| create | 215 [205–217] | 208 [204–211] | 208 [200–210] | 214 [204–233] | 204 [203–227] | -10.9 (-5.1%) |
| rename | 454 [450–458] | 439 [435–445] | 443 [433–460] | 449 [442–458] | 437 [435–446] | -17.6 (-3.9%) |
| truncate | 431 [419–437] | 415 [408–419] | 414 [407–437] | 426 [409–439] | 406 [405–435] | -25.2 (-5.8%) |
| utimens | 424 [419–435] | 411 [409–430] | 410 [404–432] | 421 [403–429] | 402 [402–436] | -22.2 (-5.2%) |
| unlink | 214 [209–234] | 208 [207–215] | 208 [205–218] | 215 [203–224] | 203 [202–224] | -11.3 (-5.3%) |
| mkdir | 219 [207–224] | 208 [205–221] | 207 [201–209] | 205 [197–214] | 200 [198–221] | -19.2 (-8.8%) |
| rmdir | 224 [214–226] | 214 [207–222] | 209 [206–225] | 209 [204–218] | 223 [215–226] | -1.63 (-0.7%) |

Mount latency (in-process: open, recover, validate), µs:

| workload | Baseline | Modular | Portable encoding | Sorted extents | Optimized, no cache | optimized vs baseline |
|---|---|---|---|---|---|---|
| 100 files | 58.7 [58.3–69.2] | 56.3 [55.1–58.1] | 60.0 [56.8–65.1] | 61.8 [57.2–66.0] | 61.2 [56.2–65.5] | 2.54 (+4.3%) |
| 1,000 files | 482 [477–499] | 485 [472–489] | 482 [474–490] | 485 [476–496] | 474 [474–484] | -8.25 (-1.7%) |
| 10,000 files | 5,171 [5,010–5,281] | 5,068 [5,013–5,105] | 5,046 [4,977–5,083] | 5,014 [4,986–5,083] | 4,948 [4,937–4,980] | -222 (-4.3%) |
| 50,000 files | 27,154 [26,523–27,258] | 26,778 [26,483–27,027] | 26,627 [26,098–27,964] | 27,735 [26,029–29,093] | 26,350 [25,915–27,392] | -803 (-3.0%) |
| 1,000 extents | 97.2 [93.8–100] | 96.4 [94.8–97.8] | 107 [97.0–125] | 70.5 [69.8–75.5] | 70.2 [68.9–75.0] | -27.0 (-27.7%) |
| 100,000 extents | 12,000 [11,622–12,030] | 10,592 [10,535–10,684] | 11,976 [10,185–12,952] | 6,053 [5,935–6,129] | 5,978 [5,957–6,031] | -6,021 (-50.2%) |

### Write amplification

| workload | Baseline | Modular | Portable encoding | Sorted extents | Optimized, no cache | optimized vs baseline |
|---|---|---|---|---|---|---|
| seq_write 1 MiB | 1.50 [1.50–1.50] | 1.50 [1.50–1.50] | 1.50 [1.50–1.50] | 1.50 [1.50–1.50] | 1.50 [1.50–1.50] | 0.00 (+0.0%) |
| seq_write 16 MiB | 1.52 [1.52–1.52] | 1.52 [1.52–1.52] | 1.52 [1.52–1.52] | 1.52 [1.52–1.52] | 1.52 [1.52–1.52] | 0.00 (+0.0%) |
| rand_overwrite 16 MiB | 18.3 [18.3–18.3] | 18.3 [18.3–18.3] | 18.3 [18.3–18.3] | 18.3 [18.3–18.3] | 18.3 [18.3–18.3] | 0.00 (+0.0%) |
| rmw_overwrite_hot (64 MiB file) | 20.8 [20.8–20.8] | 20.8 [20.8–20.8] | 20.8 [20.8–20.8] | 20.8 [20.8–20.8] | 20.8 [20.8–20.8] | 0.00 (+0.0%) |
| frag_write_replace E=10 | 1.01 [1.01–1.01] | 1.01 [1.01–1.01] | 1.01 [1.01–1.01] | 1.01 [1.01–1.01] | 1.01 [1.01–1.01] | 0.00 (+0.0%) |
| frag_write_replace E=100,000 | 25.5 [25.5–25.5] | 25.5 [25.5–25.5] | 25.5 [25.5–25.5] | 25.5 [25.5–25.5] | 25.5 [25.5–25.5] | 0.00 (+0.0%) |
| create (bytes appended per op) | 44,908 [44,908–44,908] | 44,908 [44,908–44,908] | 44,908 [44,908–44,908] | 44,908 [44,908–44,908] | 44,908 [44,908–44,908] | 0.00 (+0.0%) |

**Metadata-only operations** write no file data, so a ratio would divide by
zero; they are reported as bytes appended per operation
(`bench/results/scale_aarch64.json`, 200 operations, median of 5 runs):

| Live files | create p50, baseline | create p50, optimized (`172749f`) | bytes appended per create (both) | `utimens` p50, optimized (`172749f`) | bytes per `utimens` (both) |
|---|---|---|---|---|---|
| 100 | 88.5 µs | 86.0 µs | 18,306 | 122.4 µs | 27,264 |
| 1,000 | 457.6 µs | 450.8 µs | 99,386 | 479.5 µs | 108,344 |
| 10,000 | 4,184.7 µs | 4,094.2 µs | 910,351 | 4,031.5 µs | 919,384 |

Both grow roughly in proportion to the namespace: each operation
re-serializes the whole snapshot. The bytes are identical in both revisions. The
2–3 % differences in create latency are not evidence of an improvement: no
change targeted this path, and differences of this size occur between
revisions and sessions.

These figures and the 44,908 bytes per `create` in the table above measure
different things. `create` starts from an **empty** directory and averages
over 1,000 creates, so the namespace holds about 500 files on average, with
paths such as `/d/f00000`. `scale_create` **starts** with N files named
`/f-0000000` and averages over the next 200 creates, so its 1,000-file row
covers 1,000–1,200 files. Neither replaces the other.

**Through FUSE, with injected faults** (`bench/measure.py`, single runs,
`bench/results/measure_m3_aarch64.json`): a sequential 1 MiB write amplifies
1.06× without faults and 1.45× with 40 % injected write faults (failed
attempts leave unreachable bytes); 4,000 4 KiB overwrites amplify 16.1×
without faults and 21.4× with 40 % faults. Mounting the 264 MB and 350 MB
images left by those 4,000 overwrites takes 1.7–1.8 ms end to end (process
start included), the same as the 0.7 MB image after 10 overwrites (1.6–1.7 ms):
mount cost does not grow with history.

Amplification counts **image bytes appended through the device interface**
(including strand framing) per logical byte written. Host `pwrite` calls and
physical storage activity are not measured.

Write amplification is identical in every revision: the optimizations changed no
on-disk structure. A 4 KiB overwrite rewrites a 64 KiB chunk plus the full
snapshot (×18); 1,000 creates starting from an empty directory append 45 KB
each on average, and creates that start from 1,000 live files append 99 KB
each; a whole-chunk write to a 100,000-extent file appends 1.6 MB of
snapshot (×25.5). **Full-snapshot serialization remains the principal
write-amplification and write-latency bottleneck**, and it is what makes
writes to very large files cost milliseconds.

### DATA cache (final revision)

| workload | cache | p50 µs | p99 µs | MiB/s | hit ratio | device read calls | device bytes read | evictions |
|---|---|---|---|---|---|---|---|---|
| ws_random_read W=64 chunks (4 MiB) | off | 230 | 470 | 15.8 | - | 8,470 | 277,714,360 | - |
| ws_random_read W=64 chunks (4 MiB) | 16 | 2.75 | 5.46 | 1,324 | 100.0% | 0.00 | 0.00 | 0.00 |
| ws_random_read W=64 chunks (4 MiB) | 64 | 2.75 | 5.42 | 1,328 | 100.0% | 0.00 | 0.00 | 0.00 |
| ws_random_read W=256 chunks (16 MiB) | off | 234 | 475 | 15.7 | - | 8,484 | 278,173,392 | - |
| ws_random_read W=256 chunks (16 MiB) | 16 | 2.92 | 6.04 | 1,236 | 100.0% | 0.00 | 0.00 | 0.00 |
| ws_random_read W=256 chunks (16 MiB) | 64 | 3.00 | 6.42 | 1,193 | 100.0% | 0.00 | 0.00 | 0.00 |
| ws_random_read W=1024 chunks (64 MiB) | off | 238 | 481 | 15.3 | - | 8,504 | 278,829,152 | - |
| ws_random_read W=1024 chunks (64 MiB) | 16 | 242 | 493 | 20.2 | 26.2% | 6,280 | 205,908,640 | 3,140 |
| ws_random_read W=1024 chunks (64 MiB) | 64 | 4.21 | 275 | 317 | 97.3% | 232 | 7,606,816 | 0.00 |
| seq_scan_second_pass | off | 715 | 734 | 175 | - | 3,070 | 100,659,160 | - |
| seq_scan_second_pass | 16 | 494 | 585 | 250 | 33.3% | 2,048 | 67,149,824 | 1,024 |
| seq_scan_second_pass | 64 | 15.3 | 24.1 | 7,958 | 100.0% | 0.00 | 0.00 | 0.00 |
| hot_cold_mix | off | 231 | 474 | 15.8 | - | 8,454 | 277,189,752 | - |
| hot_cold_mix | 16 | 2.83 | 253 | 158 | 91.5% | 716 | 23,476,208 | 134 |
| hot_cold_mix | 64 | 2.83 | 252 | 164 | 91.9% | 686 | 22,492,568 | 0.00 |
| rmw_overwrite_hot | off | 569 | 1,059 | 6.59 | - | 418 | 13,705,384 | - |
| rmw_overwrite_hot | 16 | 561 | 1,067 | 6.69 | 0.0% | 418 | 13,705,384 | 0.00 |
| rmw_overwrite_hot | 64 | 563 | 1,057 | 6.65 | 0.0% | 418 | 13,705,384 | 0.00 |

16 MiB holds 256 chunks, 64 MiB holds 1,024 (one 4 KiB read touches one
65,496-byte chunk). Measured characteristics:

* **Working sets that fit** (4 and 16 MiB in a 16 MiB cache): every read
  hits, latency falls from ≈ 232 µs to ≈ 2.8 µs, and the device is not read
  at all. A hit still copies 64 KiB.
* **Working set larger than the cache** (64 MiB in 16 MiB): 26 % hits, and
  the misses pay for admission and eviction: the median read is 242 µs
  instead of 238 µs (**+1.7 %, a cost**), the p99 493 µs instead of 481 µs.
* **Sequential re-scan of 64 MiB with 16 MiB**: LRU evicts each block
  before it is needed again; the 33 % hits come only from requests that
  share a boundary chunk, which a re-scan without cache cannot reuse. With
  64 MiB the second scan is served entirely from memory.
* **Hot/cold mix** (90 % of reads in 2 MiB): 92 % hits, median 2.8 µs, but
  the p99 is still a device read (≈ 253 µs).
* **Partial overwrites** gain nothing (0 % hits): each overwrite publishes
  its chunk as a new block at a new offset, and new blocks are admitted only
  when read, so the next read-modify-write of that chunk misses again.
* Device read calls fall in proportion to the hit ratio. These are host
  `pread` calls avoided, not necessarily physical I/O, since the image is
  in the warm host page cache throughout.
* Memory: the peak cached payload was 16 MiB (`peak_bytes` = 16,766,976)
  and 64 MiB; overhead is 32 bytes per entry plus the bucket table
  (`overhead_bytes` in the raw results), plus allocator overhead.

### End to end through FUSE

`bench/fuse_bench.py` (raw: `bench/results/fuse_m3_aarch64.json`) mounts
each binary through the real kernel and times ordinary system calls; 5
repetitions, median. "kernel-cache": the normal configuration, where
repeated reads within one open file may be served by the kernel page cache.
"dropped-cache": the file's pages are dropped (`posix_fadvise(DONTNEED)`,
readahead disabled) before every read, so each read reaches the daemon.

| Configuration | mode | seq write MiB/s | seq read MiB/s | random 4 KiB read p50 µs | hot 4 KiB read p50 µs | create µs/op |
|---|---|---|---|---|---|---|
| Baseline | kernel-cache | 109.6 | 152.1 | 315.2 | 36.8 | 168.7 |
| Optimized, no cache | kernel-cache | 110.9 | 154.0 | 313.4 | 36.9 | 168.8 |
| Optimized, 64 MiB cache | kernel-cache | 107.3 | 182.2 | 80.2 | 37.0 | 184.9 |
| Baseline | dropped-cache | 110.7 | 145.3 | 318.7 | 313.6 | 170.3 |
| Optimized, no cache | dropped-cache | 111.0 | 147.3 | 315.4 | 311.4 | 169.1 |
| Optimized, 64 MiB cache | dropped-cache | 108.2 | 184.7 | 79.1 | 76.8 | 168.6 |

Through the kernel, the optimized build without a cache performs like the
baseline.
With the cache, random reads within a 16 MiB file fall from ≈ 315 µs to
≈ 80 µs, and repeated reads that the kernel would otherwise reissue to the
daemon from ≈ 312 µs to ≈ 77 µs; where the kernel page cache already serves
the reads ("hot", kernel-cache) the DATA cache changes nothing. The
remaining ≈ 75 µs is the FUSE round trip, kernel page handling and the
chunk copy.

### Recovery

`bench/recovery_diag.c` re-run on the baseline and on the final tree
(`bench/results/recovery_diag_m2_rerun_aarch64.json`,
`recovery_diag_m3_aarch64.json`): device read counts, bytes, candidates and
META pages are identical in every row, and discovery times agree within
run-to-run variation (the device was not changed). History size still does
not matter; discovery is still linear in trailing garbage; reconstruction
is still proportional to live metadata. Mount time is not constant.

**Where the mount improvement comes from.** Mounting performs no extent
lookups, so binary search plays no part in it. The `mount_extents` fixture
inserts extents in increasing order, so its image is already sorted in every
revision. The baseline, modular and portable-encoding revisions sort every
extent array at validation regardless (`qsort`, O(E log E)); the
sorted-extents revision first checks the order in O(E) and
skips the sort (`snapshot_validate`). That check alone is the 11.98 → 6.05 ms
step between portable encoding and sorted extents at 100,000 extents. The image format and the
decoding did not change in that step. The diagnostic's own extent rows store
extents in reverse order on purpose and still take the O(E log E) path, so
they show no improvement. Absolute mount times also vary between sessions:
the same baseline configuration measured 10.67 ms in the earlier baseline
session (`m2_baseline_aarch64.json`) and 12.00 ms here, and the five
portable-encoding repetitions span 10.2–13.0 ms.

### Conclusions

* **Modularization** (`1dfb332`) added no measurable overhead: every workload is
  within run-to-run variation of the baseline.
* **Portable serialization** (`bf01595`): with byte-wise helpers that compile to
  single loads and stores, metadata operations and mounts cost the same as
  native struct copies. Snapshots dominated by extents cost more to encode
  field by field: whole-chunk writes to 10,000- and 100,000-extent files are
  **3–7 % slower** in the optimized revision than in the baseline (median; p99 up
  to +15 %). Isolated to the encoding change (`bf01595` against `1dfb332`), the same
  writes are 3–8 % slower. A first version with
  loop-based helpers was 8–20 % slower and was replaced before committing.
* **Binary search** (`d52e64e`) cut extent comparisons by 98.5–99.98 % for files
  of 1,000+ extents (−42 % even at 10), and removed the lookup cost from
  reads of large fragmented files (−24 % median and −9 % p99 for
  boundary reads at 100,000 extents), but most reads are dominated by the
  block read and were already unaffected. Sorted-array maintenance did not
  add measurable cost to the writes measured here (each is dominated by the
  snapshot); its O(E) insertion cost appears in the fixture benchmark
  (front insertion ≈ 24 µs per insert at 100,000 extents). Mounting files
  with 100,000 sorted extents is about 50 % faster in this session, because
  validation now checks the order instead of always sorting (not because of
  binary search).
* **DATA caching** (`7692891`) helps repeated reads of working sets that fit in
  it (≈ 84× for one in-process 4 KiB random-read workload, ≈ 4× for random
  reads through FUSE; neither describes file system operations in general), reduces device read calls in
  proportion to its hit ratio, and does nothing for sequential scans larger
  than the cache, for working sets much larger than the cache (slightly
  slower), or for read-modify-write overwrites. It is off by default.
* **Recovery behavior and complexity are unchanged**, apart from the O(E)
  validation of sorted extents.
* **Remaining bottleneck:** the full-snapshot rewrite per transaction
  (in process, write amplification of ×18–21 for 4 KiB overwrites and ×25.5
  for whole-chunk writes to a 100,000-extent file; 99 KB appended per create
  starting from 1,000 live files, 910 KB from 10,000). Addressing it needs a metadata redesign, which is
  outside the scope of these optimizations.

### Headline figures and how to reproduce them

All on native arm64 (Docker Desktop VM, kernel 7.0.14-linuxkit, gcc 12.2.0,
`-O2 -g`), warm host page cache, no `--sync`, 5 repetitions, the median of the
per-repetition medians with the min–max over repetitions. In-process figures:
`bench/results/m3_comparison_aarch64.json`, reproduced by `bench/compare.sh
-a "-r 5 -c 0,16,64" m2=05708c3 m31=1dfb332 m32=bf01595 m33=d52e64e
m34=7692891`. FUSE figures: `bench/results/fuse_m3_aarch64.json`, reproduced by
`bench/fuse_bench.py --binary m2=PATH --binary m3=PATH --binary
m3-cache64=PATH:--cache-mib,64 --reps 5` inside the development container.

| Figure | Compared | Workload | Result [range] |
|---|---|---|---|
| Repeated-read latency, in process | 7692891, cache off vs 16 MiB | `ws_random_read`, 4 KiB random reads within a 4 MiB working set (64 chunks) of a 64 MiB file, after 2,000 warm-up reads; 4,000 measured | p50 230.46 [230.21–231.67] → 2.75 [2.75–2.83] µs (83.8×; this workload only) |
| Random-read latency, through FUSE | 7692891 binary, no cache vs 64 MiB | `rand_read`, 2,000 × 4 KiB `pread`s over a 16 MiB file (fits the cache), pages dropped before each read (`dropped-cache`) | p50 315.4 [314.5–321.6] → 79.1 [78.6–80.0] µs; with the kernel page cache in front: 313.4 → 80.2 |
| Mount, 100,000 extents | 05708c3 vs 7692891 | `mount_extents`, 7 mounts per repetition | 12.00 [11.62–12.03] → 5.98 [5.96–6.03] ms; from the O(E) order check, see above |
| Extent comparisons | 05708c3 (modeled) vs 7692891 (counted) | `frag_random_read` / `frag_boundary_read`, E = 1,000 … 100,000 | −98.54 % (E = 1,000) to −99.98 % (E = 100,000) |
| Boundary-straddling reads | 05708c3 vs 7692891 | `frag_boundary_read`, 8 KiB across a chunk boundary, E = 100,000 | p50 308.3 [304.2–309.3] → 235.7 [232.6–244.1] µs (−23.6 %) |
| Portable-encoding cost | 05708c3 vs 7692891 (and 1dfb332 vs bf01595) | `frag_write_into_hole` / `frag_write_replace`, whole-chunk writes, E = 10,000 and 100,000 | +3.2 % to +7.4 % (`bf01595` vs `1dfb332`: +2.9 % to +7.9 %) |
| Cache cost on a working set too large | 7692891, cache off vs 16 MiB | `ws_random_read`, 64 MiB working set | p50 237.83 [237.54–243.25] → 241.83 [240.04–242.62] µs (+1.7 %); p99 481 → 493 µs |

StratumFS mounts with `kernel_cache` off, zero attribute and entry timeouts
and no writeback cache, in every revision, so the kernel drops a file's pages
at each open; within one open file, it may still serve repeated reads, which
is why the FUSE benchmark reports the `dropped-cache` mode as well.

## Charts

Generated by `bench/plot_results.py` from the raw results (`make charts`
with matplotlib 3.9.2 installed, or `make docker-charts`, which installs the
pinned version from `bench/requirements-plot.txt` in a `python:3.12-slim`
container). Regeneration from the same data is byte-identical.
`docs/assets/chart_data.json` lists every plotted value and its source file.
Each chart's caption states its configuration; the tables above hold the same
numbers.

![Random 4 KiB reads through FUSE](assets/fuse_random_read.svg)

![DATA cache against working-set size](assets/cache_working_set.svg)

![Extent lookup comparisons](assets/extent_comparisons.svg)

![Recovery work against history size](assets/recovery_history.svg)

![Newest-block discovery against trailing garbage](assets/recovery_garbage.svg)

![Metadata scaling](assets/metadata_scaling.svg)

![Write amplification](assets/write_amplification.svg)
