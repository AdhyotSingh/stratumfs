# StratumFS

A crash-consistent, log-structured userspace filesystem with copy-on-write
snapshots, atomic commits, and history-independent recovery.

StratumFS is a FUSE file system for Linux that stores all of its state as
immutable blocks on an append-only device. Every mutation publishes a
complete metadata snapshot with a single atomic append. After a crash at any
point, the file system recovers exactly the last committed state, and finding
that state does not depend on how much history the device holds.

> **Status:** early development (Milestone 1 of 4). The core file system and
> an independent storage backend are working and tested. Modularization,
> performance work, full benchmarks and CI are still to come.

## How it works

```mermaid
flowchart LR
    K[Kernel VFS] -->|FUSE| F[stratumfs<br/>src/stratumfs.c]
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

Details: [docs/design.md](docs/design.md) (format, commit protocol, recovery
argument) and [docs/device.md](docs/device.md) (device format, failure model,
durability).

## Durability

By default a completed operation survives **process crashes**, including
`kill -9` at any instant; the tests verify this.

`--sync` adds explicit durability barriers: an `fsync` before each COMMIT
append, so the commit cannot be persisted ahead of the blocks it references,
and an `fsync` after it. These barriers are intended to make commits survive
power loss and OS crashes, but **no power-loss guarantee is claimed**. The
behavior is reasoned from the design, has not been tested by cutting power,
and is only as strong as `fsync` on the host. See
[device.md](docs/device.md#failure-model).

## Supported operations

create, open, read, write (including sparse writes), truncate (shrink and
regrow), unlink (including open-after-unlink), mkdir, rmdir, rename (files
and whole directory trees, `RENAME_NOREPLACE`), getattr, readdir, utimens.

Not supported: symlinks, hard links, chmod/chown, extended attributes.

## Build and run

StratumFS needs Linux with libfuse3. On other hosts, use Docker; the image
builds natively on arm64 and amd64.

```sh
make docker-test        # build with -Werror and run unit + crash tests in a container
make docker-shell       # interactive shell with /dev/fuse available
```

Inside a Linux environment with `gcc`, `pkg-config` and `libfuse3-dev`:

```sh
make                    # builds build/stratumfs
make test               # device tests and in-process crash-boundary tests
make check              # also release (-DNDEBUG), ASan and UBSan builds of the tests

mkdir -p mnt
./build/stratumfs disk.img mnt -f &     # creates disk.img on first use
echo hello > mnt/greeting
fusermount3 -u mnt
```

Usage: `stratumfs [--sync] IMAGE MOUNTPOINT [FUSE options]`. StratumFS always
runs FUSE single-threaded.

## Testing and fault injection

* `tests/strand_test.c` covers the device: round trips at the size limits,
  invalid offsets, reopen, deterministic fault injection, crashes after and
  during an append, corrupted payloads, headers and superblocks, trailing
  garbage (including a planted copy of a valid frame), and single-writer
  locking.
* `tests/fs_test.c` covers file system semantics (sparse files, truncate and
  regrow, open-after-unlink, error cases). It also tests crashes at **every
  device append boundary** of a three-chunk write and of a rename with a
  two-page metadata snapshot, killing the process both after and in the
  middle of each append, with 40% write faults. After each crash it checks
  that the recovered state is exactly the old or exactly the new one.

The device injects faults deterministically through `STRAND_FAULT_RATE`,
`STRAND_SEED`, `STRAND_CRASH_AT` and `STRAND_CRASH_MODE`, so the same
injection works against the real FUSE binary.

## Known limitations

* Every mutation rewrites the full metadata snapshot, and a small write
  rewrites the whole 64 KiB chunk it touches.
* Path and extent lookups are linear scans.
* Storage is never reclaimed.
* **Silent rollback.** If the newest block is corrupted (as opposed to torn),
  the device cannot tell the two apart. Discovery falls back to the previous
  valid block, and the file system mounts an *older* committed state without
  reporting an error.
* An image ending in a large region of invalid bytes makes newest-block
  discovery scan that whole region.
* There are no benchmark results yet. Numbers from the original coursework
  are not reused, because they were measured on a different storage emulator.

## Provenance

StratumFS began as a university operating-systems course project and has
since been extended independently, including a new storage backend. See
[PROVENANCE.md](PROVENANCE.md).

No license has been granted yet; all rights reserved.
