# Performance methodology and results

This document describes how StratumFS performance is measured and compares
revisions against the published Milestone 2 baseline (commit `05708c3`).
Recovery-cost diagnostics are in
[reliability.md](reliability.md#recovery-complexity).

## Harness

`bench/fsbench.c` is an **in-process, filesystem-level** benchmark. It calls
one revision's own FUSE operation table (`create`, `read`, `write`,
`truncate`, ...) directly, through a thin per-revision adapter
(`bench/adapter.h`):

* `bench/adapter_m2.c` for the single-file Milestone 2 implementation;
* `bench/adapter_m3.c` for the modular Milestone 3 implementation.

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
| extent probes | extent-key comparisons in chunk lookups: counted by the revision's own code where it is instrumented, or, for Milestone 2, computed outside the timed region from its in-memory array for its linear scan (`extent_probes_source`: `modeled`) |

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

## Milestone 2 baseline

Raw results: `bench/results/m2_baseline_aarch64.json` (5 repetitions).
Comparisons with later revisions are added below as they are measured.

## Extent indexing

Each file maps chunk indices to DATA blocks: one `Extent` per allocated
65,496-byte chunk, holes have none. Since Milestone 3 the array is kept
**sorted by strictly increasing chunk index** (so it has no duplicates) by
every operation, and all of them share one lower-bound binary search
(`src/extent.c`).

| Operation | Milestone 2 | Milestone 3 |
|---|---|---|
| Lookup (`extent_find`) | O(E) comparisons, linear scan | **O(log E)** comparisons |
| Insert into a hole (`extent_set`) | O(E) scan, then append (unsorted) | O(log E) search + **O(E − i) element move** + realloc |
| Insert past the last chunk (appending writes) | O(E) scan | O(log E), no move |
| Replace a mapping | O(E) scan | O(log E), no move |
| Truncate | O(E) filter | O(log E): the kept extents are a prefix |
| Snapshot encoding / decoding | O(E) | O(E) |
| Validation at mount | O(E log E) sort + O(E) checks | O(E) order check (+ O(E log E) sort only for unsorted Milestone 2 snapshots) + O(E) checks |
| Memory | 16 bytes per extent | 16 bytes per extent (unchanged) |

Not everything is logarithmic. Insertion into the middle of a large file
still moves elements, and every mutation still copies and re-serializes the
whole snapshot (O(total metadata)), which dominates writes to large files.

**Fixture-level microbenchmark** (`make bench-extent`,
`bench/extent_bench.c`; raw: `bench/results/extent_lookup_aarch64.json`).
Not end-to-end: it times lookups on in-memory arrays. E extents at even
indices, uniformly random keys over [0, 2E) (half are holes), the
Milestone 2 loop copied verbatim; median of 5 runs, arm64, warm caches:

| E | linear (M2) ns / lookup | comparisons | binary ns / lookup | comparisons | speed-up |
|---|---|---|---|---|---|
| 10 | 9.3 | 7.8 | 27.3 | 4.5 | **0.3× (slower)** |
| 100 | 44.8 | 75.2 | 49.5 | 7.7 | 0.9× |
| 1,000 | 377.7 | 749.4 | 74.5 | 11.0 | 5.1× |
| 10,000 | 3,478.9 | 7,523 | 101.0 | 14.4 | 34× |
| 100,000 | 35,277.6 | 74,331 | 145.8 | 17.7 | 242× |

Building a map of E extents (ns per insert):

| E | sorted, appending | sorted, random order | sorted, front inserts | M2, random order |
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
