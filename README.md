# StratumFS

**A log-structured FUSE file system in C11 that checks uncertain writes
instead of guessing, publishes each mutating request atomically, and finds
its last committed state after a process crash without replaying history.**

Storage code has to answer hard questions. Did a write that returned an error
still reach the file? What survives if the process dies mid-transaction? How
much must a mount read to recover? What do fragmented files and repeated
reads cost? StratumFS gives each one an explicit mechanism and documents its
tests, measurements and limits. It runs on Linux (libfuse3) and stores
everything in Strand, its own append-only storage backend.

| Result | Change | Scope |
|---|---|---|
| **FUSE random-read latency** | **≈ 75 % lower** with caching | Median 4 KiB read; the 16 MiB file fits in the optional 64 MiB cache (off by default). Compared with the same build uncached, which reads like Milestone 2 |
| **Mount latency at 100,000 extents** | **≈ 50 % lower** than Milestone 2 | In-process mount of one file whose extents are already stored in order |
| **Extent lookup** | **O(E) → O(log E)** since Milestone 2 | Comparisons to find one of a file's E extents; inserting into the middle still moves up to E entries |

The latency figures are medians on one arm64 machine with a warm host page
cache, not physical disk performance
([methodology and ranges](docs/performance.md#headline-figures-and-how-to-reproduce-them)).

## What makes StratumFS different?

"Different" here means different from earlier StratumFS milestones. No
comparison with other file systems has been measured.

**Core design (since Milestone 1)**

| Problem | Solution | Practical benefit |
|---|---|---|
| Interrupted transactions | New blocks are staged without overwriting old ones; one COMMIT append publishes them | After a process crash, each mutating request is either fully applied or absent |
| Recovery that grows with history | Each block records the committed root it was built on | Finding the root from the newest block takes two block reads, however long the history. Total mount time still grows with live metadata and trailing garbage |

**Improvements over earlier milestones**

| Problem | Solution | Practical benefit |
|---|---|---|
| Uncertain write outcomes (Milestone 2) | After a host write error, read the region back and compare it byte for byte. Milestone 1 treated every error as a failed write | A write that did land is not duplicated. If the outcome is still unknown, changes are refused until remount |
| Lookups in fragmented files (Milestone 3) | Sorted extent arrays with binary search replace a linear scan | Far fewer comparisons in files with many extents. Fragmentation itself is not reduced, and most reads are still dominated by the block read |
| Redundant sorting at mount (Milestone 3) | Check extent order in O(E), and sort only if needed | Faster mounts for files with many extents already in order; binary search plays no part |
| Redundant storage reads (Milestone 3) | Optional, bounded LRU cache of verified, immutable DATA blocks | Faster repeated reads when the working set fits. Hits skip re-verification, and a cache that is too small adds overhead |

**Where it is useful.** StratumFS is a compact codebase for studying:

- **Crash consistency:** a documented commit protocol and failure matrix, with
  [deterministic fault injection and crash tests](docs/reliability.md).
- **Append-only storage:** a small [storage backend](docs/device.md) and a
  [byte-level format](docs/format.md) that can be read separately from the
  file system logic.
- **File system performance:** [reproducible comparisons between
  revisions](docs/performance.md), with raw data and measured regressions.

**Main trade-offs.** Every change rewrites the full metadata snapshot, old
blocks are never reclaimed, and FUSE requests run on a single thread. Power
loss has not been tested. StratumFS is an engineering and portfolio project,
not production storage software or a replacement for an established file
system ([limitations](#limitations)).

## Highlights

| Area | What it does |
|---|---|
| **Append-only storage backend** | Strand stores checksummed, offset-bound frames in a regular file, finds the newest block from the end of the image, and reconciles failed writes byte for byte ([device.md](docs/device.md)) |
| **Atomic publication** | Every mutating request stages new DATA and META blocks, then publishes a complete metadata snapshot with a single COMMIT append ([design.md](docs/design.md)) |
| **Explicit failure semantics** | Bounded write retries, device poisoning when an outcome is unknown, a read-only degraded mode, and publication kept distinct from durability (`--sync`, `fsync(2)`) ([reliability.md](docs/reliability.md)) |
| **Defensive recovery** | Complete-but-corrupt tail frames refuse the mount instead of silently rolling back; every snapshot field and the whole namespace are validated before use |
| **Deterministic fault injection** | Seeded write faults, crash points (after or in the middle of an append) and ambiguous-write modes, usable both in process and against the real daemon |
| **Portable format** | Explicit little-endian encoding with a format version in every block; identical bytes on arm64 and x86-64; Milestone 2 images remain readable and writable ([format.md](docs/format.md)) |
| **Extent indexing** | Sorted per-file extent arrays with binary-search lookup |
| **Optional DATA cache** | A bounded LRU cache of verified, immutable data blocks, scoped to one device instance and off by default |
| **Validation** | Unit, real-kernel FUSE, sanitizer and randomized crash testing on arm64 and amd64: locally on native arm64 and emulated amd64, and in hosted CI on native runners for both (with a shorter crash campaign) |

## Selected performance results

Measured on an Apple Silicon laptop in a Docker Desktop VM (native arm64),
warm host page cache, medians of 5 runs. Full methodology, every workload,
regressions and raw data: [performance.md](docs/performance.md).

![Random 4 KiB reads through FUSE](docs/assets/fuse_random_read.svg)

- **Reads through FUSE.** With a 64 MiB DATA cache, random 4 KiB reads of a
  16 MiB file fall from 315 µs to 79 µs (−75 %) at the median, also when the
  kernel page cache is kept out of the way. This is the cache's favourable
  case: the file fits in it. Without the cache, Milestone 3 reads like
  Milestone 2.
- **Large fragmented files.** Binary search cuts extent comparisons by
  98.5–99.98 % for files of 1,000–100,000 extents (Milestone 2 counts are
  computed for its linear loop) and speeds up reads that straddle chunk
  boundaries at 100,000 extents by 24 %. Mounting such a file takes half as
  long, because validation now checks the order in linear time instead of
  always sorting.
- **Costs, also measured.** Explicit encoding makes whole-chunk writes to
  10,000+-extent files 3–7 % slower; a cache smaller than the working set
  adds 1.7 %; and every mutation rewrites the full metadata snapshot, so a
  4 KiB overwrite appends 16–21× its size and creating a file in a
  10,000-file namespace appends 0.9 MB.

<table><tr>
<td><img src="docs/assets/cache_working_set.svg" alt="DATA cache against working-set size"></td>
<td><img src="docs/assets/extent_comparisons.svg" alt="Extent lookup comparisons"></td>
</tr></table>

## Architecture

```mermaid
flowchart TD
    app["Application"] -->|"system calls"| kernel["Linux VFS + FUSE"]
    kernel -->|"one request at a time"| ops["fuse_ops<br/>callbacks"]
    ops --> txn["transaction<br/>live state, committed root,<br/>publication, degraded mode"]
    ops --> ns["namespace<br/>nodes, paths, file data"]
    txn --> snap["snapshot<br/>META chains, recovery, validation"]
    txn --> ns
    ns --> ext["extent<br/>sorted index, binary search"]
    snap --> fmt["format<br/>little-endian encoding"]
    ns --> store["store<br/>typed block I/O, retries"]
    snap --> store
    txn --> store
    store -.->|"optional"| cache["cache<br/>verified DATA blocks"]
    store --> strand["Strand device<br/>append-only frames"]
    strand --> img[("image file")]
```

Nine modules in `src/` (`main` is not shown), plus the Strand device in
`device/`. This overview shows the main paths only; module responsibilities,
ownership rules and the complete call graph, including one cleanup-only
cycle, are in [architecture.md](docs/architecture.md).

## Storage and transactions

The image is a log of immutable blocks. A file's data lives in 64 KiB DATA
chunks; the whole namespace is serialized into META pages; a COMMIT names the
first META page and thereby publishes that snapshot.

```mermaid
flowchart LR
    w["mutating request"] --> data["append DATA<br/>(changed chunks)"]
    data --> meta["append META<br/>(full snapshot)"]
    meta --> commit["append COMMIT<br/>= publication"]
    commit --> sync["fsync<br/>(--sync or fsync(2))<br/>= durability"]
```

- Nothing is overwritten. Blocks staged by a transaction record the root they
  were built on, so a crash before the COMMIT append leaves the previous
  snapshot authoritative, and recovery finds the root from the newest block
  without scanning history.
- The COMMIT append returning success is the publication point; it is never
  rolled back. Durability is a separate step: only a successful `fsync`
  (`--sync` mode or the application's `fsync(2)`) confirms it.
- If a write's outcome cannot be determined, or an `fsync` fails, the file
  system refuses further modifications (`EROFS`) until it is remounted.

Details: the commit protocol and crash argument in
[design.md](docs/design.md), byte layouts in [format.md](docs/format.md), the
failure matrix in [reliability.md](docs/reliability.md), and diagrams of the
transaction lifecycle, recovery and read path in
[architecture.md](docs/architecture.md).

## Quick start

StratumFS needs Linux with FUSE 3. On Debian 12 or Ubuntu 24.04:

```sh
sudo apt-get install gcc make pkg-config libfuse3-dev fuse3 python3
git clone https://github.com/AdhyotSingh/stratumfs.git && cd stratumfs
make                                    # builds build/stratumfs

mkdir -p mnt
./build/stratumfs disk.img mnt -f &     # creates and formats disk.img on first use
echo hello > mnt/greeting
mkdir mnt/docs && cp README.md mnt/docs/
ls -l mnt mnt/docs
fusermount3 -u mnt                      # unmount; the daemon exits

./build/stratumfs disk.img mnt -f &     # remount: the committed state is recovered
cat mnt/greeting
fusermount3 -u mnt
```

Usage: `stratumfs [--sync] [--discard-corrupt-tail] [--cache-mib N] IMAGE
MOUNTPOINT [FUSE options]`.

| Option | Effect |
|---|---|
| `--sync` | `fsync` before and after every COMMIT, so a successful call has been fsynced (not a proven power-loss guarantee) |
| `--cache-mib N` | DATA cache of up to N MiB of verified blocks (0–65,536; default 0, off). Cache hits are not re-verified; see [performance.md](docs/performance.md#data-cache) |
| `--discard-corrupt-tail` | **Potentially data-losing** override for a mount refused because the newest block is corrupt; copy the image first ([reliability.md](docs/reliability.md#--discard-corrupt-tail-an-explicit-data-losing-override)) |

**macOS, Windows or any host with Docker** (Docker Desktop works):

```sh
make docker-test      # build with -Werror and run the unit tests in a Debian 12 container
make docker-shell     # interactive shell with FUSE available; inside it:
                      #   cp -r /src /tmp/w && cd /tmp/w && make clean all   (then as above)
```

The FUSE container is not privileged: it gets the FUSE device and one
capability, `--device /dev/fuse --cap-add SYS_ADMIN`, plus `--security-opt
apparmor=unconfined`, which matters on AppArmor hosts such as Ubuntu.
Mounting FUSE inside a container requires `CAP_SYS_ADMIN`.

## Testing

| Suite | Command | Contents |
|---|---|---|
| Device | `make test` | 14 test groups, including a torn tail at 446 cut points and a 3,000-image mutation corpus |
| File system (in process) | `make test` | 11 sections: 18 crash boundaries with 40 % injected write faults, persistent failure at 24 append stages, ambiguous appends, `--sync` and `fsync` failures, 27 malformed snapshots, reachable corruption; run uncached and with a DATA cache |
| Format | `make test` | Golden byte vectors, every truncation, field boundaries, reserved flags, maximum sizes, refusal of other format versions |
| Extents | `make test` | The sorted invariant and a seeded 200,000-operation differential test against a reference model |
| Cache | `make test` | Capacity, LRU order, verified admission, device isolation, invalidation on poisoning and degraded mode |
| Build configurations | `make check` | All of the above with `-Werror`, `-DNDEBUG`, AddressSanitizer (with leak detection) and UndefinedBehaviorSanitizer |
| Real-kernel FUSE | `make check-fuse` | 26 integration tests (plain, ASan, UBSan, with cache, with cache under ASan) and seeded crash campaigns (random workloads, the daemon killed at random appends, 100 rounds per seed) |
| Interoperability | `make docker-interop` | Images moved between arm64 and amd64 and between Milestone 2 and current builds, with identical snapshot bytes on both architectures |

The counts are of different kinds (test groups, cases, images, rounds) and
are not added up. In Docker, `make docker-check` runs `check` and
`check-fuse`; `make docker-check PLATFORM=linux/amd64` does the same under
emulation. Fault injection is controlled by `STRAND_*` environment variables
([device.md](docs/device.md#deterministic-fault-injection)). Testing finds
defects; it does not prove their absence. What each test establishes:
[reliability.md](docs/reliability.md).

GitHub Actions ([`.github/workflows/`](.github/workflows/)) runs `make check`
on native amd64 and arm64 runners and the FUSE suite in a job that fails,
rather than skips, if the runner does not permit FUSE mounts. The full crash
campaigns are a manually triggered workflow.

## Benchmarks

```sh
make docker-image
bench/compare.sh m2=05708c3 current=WORKTREE   # in-process workloads, any two revisions
make docker-charts                              # regenerate docs/assets/ from bench/results/
```

[performance.md](docs/performance.md) defines every metric, lists each
workload with its seed, and records the raw results (`bench/results/`), the
headline figures with their exact configurations, the end-to-end FUSE
benchmark (`bench/fuse_bench.py`), recovery-cost diagnostics and all
measured regressions. All results are warm-cache measurements on one
machine; none describe physical disk performance.

## Limitations

- **Durability:** no physical power-loss testing has been done; `--sync` and
  `fsync(2)` are only as strong as the host's `fsync`.
- **Corruption:** damage that destroys the evidence that the newest block was
  written completely (its trailer, magic or length, or a truncated image)
  looks like an interrupted write and silently rolls back to the previous
  block. CRC-32 detects accidents, not tampering.
- **Cache:** cache hits do not re-verify storage, so damage after a block
  was cached is not noticed until eviction or remount. Under Linux memory
  overcommit, a cache larger than available memory can get the daemon
  killed.
- **Scalability:** every mutation rewrites the full metadata snapshot (write
  amplification grows with the namespace); inserting a chunk into the middle
  of a large file moves array elements; history is never reclaimed and
  trailing garbage is scanned in full. Mount time is never constant.
- **Execution:** one writer, single-threaded FUSE. The unit of atomicity is
  one FUSE request; the kernel may split a large `write(2)`.
- **Portability:** tested on little-endian arm64 and x86-64 only; times
  before 1970 cannot be stored.
- **Features:** no symlinks, hard links, permission checks, `chmod`/`chown`
  or extended attributes.

## Documentation

| Document | Contents |
|---|---|
| [architecture.md](docs/architecture.md) | Modules, ownership, transaction lifecycle, recovery and read-path diagrams, testing interfaces |
| [design.md](docs/design.md) | Block types, commit protocol, recovery, crash-consistency argument, semantics |
| [device.md](docs/device.md) | The Strand device: frame format, newest-block discovery, failure model |
| [format.md](docs/format.md) | Byte-level on-disk format, versioning, compatibility policy |
| [reliability.md](docs/reliability.md) | Failure semantics, recovery policy for damaged images, complexity, test evidence |
| [performance.md](docs/performance.md) | Benchmark methodology, results, charts, trade-offs |
| [PROVENANCE.md](PROVENANCE.md) | Academic origin, what is and is not included, development tools |
| [CHANGELOG.md](CHANGELOG.md) | Development milestones |

## Status and provenance

The planned development scope is complete: four milestones (core file system
and storage backend; reliability hardening; architecture, format and
performance work; presentation and release preparation), summarized in
[CHANGELOG.md](CHANGELOG.md). Version 1.0.0 marks that completion; it does
not certify production readiness.

StratumFS began as a CS 537 (Introduction to Operating Systems) project at
the University of Wisconsin–Madison and has since been extended
independently, including a new storage backend. No course-provided material
is included, and publication was permitted by the relevant academic
authority. See [PROVENANCE.md](PROVENANCE.md).

No software license has been granted: all rights are reserved.
