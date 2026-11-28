# StratumFS

A crash-consistent, log-structured userspace filesystem with copy-on-write
snapshots, atomic commits, and history-independent recovery.

StratumFS is a FUSE file system for Linux that stores all of its state as
immutable blocks on an append-only device. Every mutation publishes a
complete metadata snapshot with a single atomic append. After a crash at any
point, the file system recovers exactly the last committed state, and finding
that state does not depend on how much history the device holds.

> **Status:** early development (Milestone 3 of 4). The core file system, an
> independent storage backend, a reliability and regression baseline (fault
> injection, sanitizers, real-kernel FUSE tests), a modular architecture, a
> versioned portable on-disk format, sorted extent indexing, an optional
> DATA cache and comparative benchmarks are in place. Publication-quality
> benchmarks and CI are still to come.

## How it works

```mermaid
flowchart LR
    K[Kernel VFS] -->|FUSE| F[stratumfs<br/>src/*.c]
    F -->|append / read whole blocks| D[strand device<br/>device/strand.c]
    D -->|pwrite / pread / fsync| I[(image file)]
```

* **Append-only, immutable storage.** The [strand device](docs/device.md)
  only appends variable-length blocks (≤ 64 KiB) and returns each block's
  offset as its permanent name. Every block is checksummed and bound to its
  offset.
* **Copy-on-write.** File data lives in 64 KiB DATA chunks. A write appends
  replacement chunks; the old ones are never touched.
* **Atomic commit.** Each operation appends its new DATA blocks, then its full
  metadata snapshot (META pages), then one COMMIT block. Nothing is visible
  until the COMMIT append completes.
* **History-independent recovery.** Every staged block records the last
  committed root. Mounting has three costs, none of which grows with
  overwritten data, deleted files or old snapshots:
  1. *Newest-block discovery.* When the image ends with a complete frame
     (the normal case), the device reads one trailer and one frame. When it
     ends with bytes left by failed or torn appends, the device scans
     backward over them, costing time proportional to that trailing garbage.
  2. *Committed-root lookup.* The newest block names the committed COMMIT,
     so finding it takes two block reads.
  3. *Metadata reconstruction.* This is proportional to the size of the
     live metadata snapshot (live files, path lengths, extents).

Details: [docs/design.md](docs/design.md) (commit protocol, recovery
argument), [docs/format.md](docs/format.md) (byte-level format, versioning,
compatibility), [docs/architecture.md](docs/architecture.md) (modules) and
[docs/device.md](docs/device.md) (device format, failure model, durability).

## Durability

By default a completed operation survives **process crashes**, including
`kill -9` at any instant; the tests verify this.

`--sync` adds explicit durability barriers: an `fsync` before each COMMIT
append, so the commit cannot be persisted ahead of the blocks it references,
and an `fsync` after it. These barriers are intended to make commits survive
power loss and OS crashes, but **no power-loss guarantee is claimed**. The
behavior is reasoned from the design, has not been tested by cutting power,
and is only as strong as `fsync` on the host.

A completed operation is *published* (it survives a process crash) but is
not *durable* until it has been fsynced: use `fsync(2)`, which StratumFS
implements, or mount with `--sync`. `close(2)` gives no durability.

When the outcome of a write cannot be determined, or an `fsync` fails, the
file system stops accepting modifications (`EROFS`) until it is remounted,
rather than building on a state it cannot vouch for. Write faults are
retried a bounded number of times (32) and then reported as `EIO`. See
[reliability.md](docs/reliability.md#publication-durability-and-application-level-synchronization) for the full
matrix of outcomes.

## Supported operations

create, open, read, write (including sparse writes), truncate (shrink and
regrow), unlink (including open-after-unlink), mkdir, rmdir, rename (files
and whole directory trees, `RENAME_NOREPLACE`), getattr, readdir, utimens.

Not supported: symlinks, hard links, chmod/chown, extended attributes.

## Build and run

StratumFS needs Linux with libfuse3. On other hosts, use Docker; the image
builds natively on arm64 and amd64.

```sh
make docker-test        # -Werror build, device and file system tests, in a container
make docker-check       # the whole regression workflow, including FUSE (privileged container)
make docker-shell       # interactive shell with /dev/fuse available
```

Inside a Linux environment with `gcc`, `pkg-config` and `libfuse3-dev`:

```sh
make                    # builds build/stratumfs
make test               # device tests and in-process file system tests
make check              # also release (-DNDEBUG), ASan and UBSan builds of the tests
make check-fuse         # real-kernel FUSE tests (plain, ASan, UBSan) and crash campaigns

mkdir -p mnt
./build/stratumfs disk.img mnt -f &     # creates disk.img on first use
echo hello > mnt/greeting
fusermount3 -u mnt
```

Usage: `stratumfs [--sync] [--discard-corrupt-tail] [--cache-mib N] IMAGE
MOUNTPOINT [FUSE options]`. StratumFS always runs FUSE single-threaded.

`--cache-mib N` enables a bounded cache of up to N MiB of verified file data
blocks (off by default). Cache hits skip the device and its checksum, so
storage damage that occurs after a block was cached goes unnoticed until
a remount; see [performance.md](docs/performance.md#data-cache).

`--discard-corrupt-tail` is an explicit, **potentially data-losing**
override for a mount that was refused because the newest block is corrupt.
It can expose an older state. Copy the image before using it; see
[reliability.md](docs/reliability.md#--discard-corrupt-tail-an-explicit-data-losing-override).

## Testing and fault injection

All tests are independent of the original coursework's test suites.

* **Device** (`tests/strand_test.c`, 14 groups): size limits, invalid
  offsets, reopen, crashes after and during an append, a torn tail at 446 cut
  points, superblock and frame corruption, forged and overlapping-forged
  frames, failpoints (definite faults, byte-exact read-back of
  partial / complete / foreign / unverifiable writes, ENOSPC, fsync),
  single-writer locking, a 3,000-image deterministic mutation corpus, and
  discovery cost.
* **File system, in process** (`tests/fs_test.c`):
  * semantics;
  * 18 deterministic crash boundaries: every append of a three-chunk write
    and of a two-page rename, both after and during the append, with 40%
    write faults;
  * bounded retries;
  * persistent failure at every append stage of ten operations;
  * ambiguous appends;
  * `--sync` publication and durability failures;
  * file-handle references across failures;
  * path and inode limits;
  * application `fsync`;
  * 27 malformed snapshots and corruption of blocks reachable from a valid
    commit.
* **Format** (`tests/format_test.c`): golden byte vectors for headers and
  snapshots, canonical round trips, every truncation, field boundaries,
  reserved flags, maximum sizes, and refusal of other format versions
  without modifying the image.
* **Real kernel** (`tests/integration_test.py`): 25 FUSE tests through
  ordinary system calls (namespace, data, handles, persistence, injected
  failures, `fsync`, corrupt tails and the override, reachable corruption,
  unsupported format versions, startup errors), with deadlines and a
  watchdog. The suite also runs with the DATA cache enabled and against
  sanitizer-instrumented daemons.
* **Extents and cache** (`tests/extent_test.c`, `tests/cache_test.c`): the
  sorted-extent invariant with a seeded differential test, and cache
  capacity, LRU order, verified admission, device-instance isolation and
  invalidation.
* **Interoperability** (`tests/interop.sh`): images move between arm64 and
  amd64 and between Milestone 2 and current builds, with identical
  snapshot bytes on both architectures.
  Plus a seeded, model-based **crash campaign**: random workloads, the daemon
  killed at a random append (or mid-append), and recovery checked against
  "every completed call, plus all or none of the interrupted one".
* Unit tests also run under `-DNDEBUG`, AddressSanitizer (with leak
  detection) and UndefinedBehaviorSanitizer. The FUSE tests also run against
  instrumented daemons.

Assertions in tests use an always-active `CHECK` macro (`tests/check.h`).
Fault and crash injection are deterministic and seeded (`STRAND_*`
environment variables, [device.md](docs/device.md#deterministic-fault-injection)),
so the same injection drives in-process tests and the real FUSE daemon.

## Known limitations

* A small write rewrites the whole 64 KiB chunk it touches.
* Path lookups are linear scans of the namespace. Extent lookups are
  binary searches of a sorted array, whose insertions still move elements
  ([docs/performance.md](docs/performance.md)).
* Storage is never reclaimed.
* **Rollback on some corruption.** A completely written newest block that
  fails its checksum makes the mount fail instead of silently exposing an
  older state. But damage that erases the evidence that the block was
  complete (its trailer, magic or length, or a truncated image) looks
  exactly like an interrupted write, and recovery then silently falls back
  to the previous block. Closing this gap needs a format change; see
  [reliability.md](docs/reliability.md#recovery-policy-for-damaged-images).
* Newest-block discovery costs time linear in any trailing garbage: about
  0.65 ms per MiB of random bytes and up to about 12.5 ms per MiB of crafted
  bytes (warm-cache diagnostics). History size does not matter. Total mount
  work also grows with live metadata: O(G + S + E + L · n log n). Mount
  time is never constant.
* The unit of atomicity is one FUSE request; the kernel may split a large
  `write(2)` into several.
* Benchmarks ([docs/performance.md](docs/performance.md)) are warm-cache
  measurements on one machine (in-process and through FUSE); no cold-cache
  or physical-storage results are claimed. Numbers from the original
  coursework are not reused, because they were measured on a different
  storage emulator.
* Every mutation still rewrites the full metadata snapshot, which dominates
  write cost and write amplification for large namespaces and large files.

## Provenance

StratumFS began as a university operating-systems course project and has
since been extended independently, including a new storage backend. See
[PROVENANCE.md](PROVENANCE.md).

No license has been granted yet; all rights reserved.
