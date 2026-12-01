# StratumFS design

StratumFS is a FUSE file system whose entire state lives in immutable blocks
on an append-only device ([device.md](device.md)). Nothing is updated in
place. Each mutating operation stages new blocks and then publishes a
complete new metadata snapshot with one final append.

> The code is organized in modules described in
> [architecture.md](architecture.md); byte layouts are in
> [format.md](format.md). Failure semantics, the recovery policy and measured
> recovery costs are in [reliability.md](reliability.md).

## Block types

Every file system block begins with a 40-byte header of five 64-bit
little-endian fields (byte layouts, validation and the compatibility policy:
[format.md](format.md)):

| Field | Meaning |
|---|---|
| `magic` | `"STRATFS1"`: `STRATFS` and the format version (1) as one ASCII digit |
| `type` | `DATA` = 1, `META` = 2, `COMMIT` = 3 |
| `root` | Offset of the last **committed** COMMIT block when this block was written (`UINT64_MAX` before the first commit) |
| `next` | Type-specific link (`UINT64_MAX` if none) |
| `used` | Payload bytes after the header |

The payload limit is 65,536 − 40 = 65,496 bytes.

* **DATA** holds one fixed-size chunk of file contents (65,496 bytes). A file
  is a sparse map from chunk index to DATA block offset. Missing chunks read
  as zeros.
* **META** holds one page of the serialized metadata snapshot. `next` links
  the pages in stream order.
* **COMMIT** has no payload. Its `next` points to the first META page of the
  snapshot it publishes.

All persisted integers are encoded field by field in little-endian order
(`src/format.c`); no C structure is stored. Images from the
earlier single-file implementation (`05708c3`), which copied native
structures, are byte-identical to this encoding on both supported targets and remain readable and writable ([format.md](format.md#compatibility-policy)).
A block of another format version makes the mount fail without modifying
the image.

## Metadata snapshot

The snapshot is a byte stream holding the next inode number, the node count,
and then for each linked node:

* ten 64-bit little-endian fields: inode, mode, size, mtime s/ns, ctime
  s/ns, path length, extent count, reserved (must be 0);
* the path bytes;
* `(chunk index, DATA offset)` extent pairs.

Paths are stored in full; the namespace is a flat list of nodes keyed by path.
The stream is cut into ≤ 65,496-byte META pages. The pages are appended
**last page first**, so each page's `next` link is already known when it is
written. The COMMIT then points at the first page.

## Commit protocol

Every mutating callback (create, mkdir, write, truncate, unlink, rmdir,
rename, utimens) follows the same path:

1. Refuse the operation with `EROFS` if the file system is degraded (see
   below); otherwise deep-copy the in-memory state into a *candidate*.
2. Apply the operation to the candidate. Writes and truncates append new DATA
   blocks for every touched chunk: read the old chunk (or zeros), overlay the
   new bytes, append.
3. Serialize the candidate and append its META pages.
4. Append one COMMIT block naming the first META page.
5. The COMMIT append returning success is the **publication point**. Only
   then is the candidate swapped into memory; once published, it is never
   rolled back.
6. With `--sync`, a sync after the COMMIT is the **durability confirmation
   point**. Then return to the kernel.

Every block appended in steps 2–4 records the *previous* committed COMMIT in
its `root` field. The COMMIT itself records it too, but recovery never needs
that value.

On any definite failure before the publication point the candidate is
discarded. The staged blocks stay on the device, unreachable, and the
operation reports the error.

* **Bounded retries.** Each block append is attempted at most 32 times. Only
  `EIO` is retried, and only while the device is not poisoned: a host error
  is resolved by a byte-exact read-back, so a non-poisoned failure means no
  block was created. Other errors (`ENOSPC`, ...) are returned at once.
* **Degraded mode.** If the device cannot tell whether an append completed
  (it becomes *poisoned*), or any `fsync` fails (the `--sync` barriers or an
  application `fsync(2)`), the process can no longer know the authoritative
  root or its durability. It then refuses all further mutations with
  `EROFS`. Reads, `release` and the cleanup of unlinked files continue; a
  remount re-establishes the state from the media.
* **Handles.** `create` takes the file's open reference only after
  publication succeeds. A create that was published but whose durability
  sync failed returns `EIO` and leaves no reference, since the kernel never
  received a handle to release.

**Power-loss mode (`--sync`).** These are explicit durability barriers; they
are not a proven power-loss guarantee, and no power-cut testing has been done.
The mode adds a `strand_sync` before the COMMIT append, so the COMMIT can never
be persisted ahead of the blocks it references, and another after it. If the
second sync fails, the snapshot is already published, so memory adopts it, the
callback returns `EIO` (durability unknown), and the file system degrades.
The full matrix of outcomes is in
[reliability.md](reliability.md#publication-durability-and-application-level-synchronization).

## Recovery

Mounting:

1. `strand_last()` gives the newest device block (see device.md for how the
   device finds it without walking history).
2. If it is a COMMIT, that is the committed root. If it is DATA or META, its
   `root` field names the committed root directly. A `root` of `UINT64_MAX`
   means no commit ever completed, so the file system is initialized empty.
3. Read and validate that COMMIT, follow its META chain (links must point to
   strictly earlier offsets, which rules out cycles), rebuild nodes and extent
   maps, and validate the result semantically before using it. File contents
   are not read.

Any inconsistency makes the mount fail with `EIO`. A mount failure never
formats over an image: initialization happens only when the device holds no
committed root at all.

**Snapshot validation.** Every field is range-checked before it sizes an
allocation or is narrowed: path length, extent count against the bytes that
remain, mode bits, nanoseconds and the reserved field. Then the namespace is
checked:

* paths are absolute and canonical (no empty, `.` or `..` components, no NUL
  bytes, components of at most 255 bytes, total of at most 4,095 bytes) and
  unique;
* `/` exists, is a directory and has inode 1;
* every parent exists and is a directory;
* inodes are unique and below the next-inode counter;
* only regular files and directories occur, and directories have no data;
* extents are unique and lie within the file size (a stale extent past EOF
  would resurface old bytes after a truncate-extend).

This costs O(L · n log n + E) for n nodes, E extents (sorted on disk since
`d52e64e`; O(E log E) for unsorted snapshots from earlier revisions) and paths of up to
L bytes ([reliability.md](reliability.md#recovery-complexity)). Extent references are checked
when they are read: a reference to a missing block or a non-DATA block
fails that read with `EIO`, and contents are never fabricated.

Mount cost has three separate parts:

* **Newest-block discovery (device).** With a clean tail this is one trailer
  read and one frame read. When the image ends with bytes from failed or torn
  appends, the device scans backward over them, at a cost proportional to the
  amount of trailing garbage (see device.md).
* **Committed-root lookup.** This is constant in history: two block reads, the
  newest block and the COMMIT it names, regardless of how many blocks,
  overwrites, deletions or abandoned transactions precede it.
* **Metadata reconstruction.** See below.

**Total mount cost is proportional to live metadata:** M META reads, where
M = ⌈snapshot bytes / 65,496⌉, plus parsing. The snapshot size grows with the
number of live files and directories, path lengths, and the number of extents
(one per 64 KiB chunk of each file). It does not grow with overwritten data,
deleted files or old snapshots.

## Why this is crash-consistent

Invariant: **a COMMIT only references blocks that were completely appended
before it.**

* Kill before the COMMIT append completes. Every block written for the
  operation carries the old committed root, and the device never reports a
  torn frame as a block. Whichever block is newest, recovery selects the old
  snapshot. Staged DATA and partial META chains are unreachable.
* Kill after the COMMIT append completes. Recovery selects the new COMMIT,
  whose snapshot is complete.

There is no third outcome: the result is exactly the old state or exactly the
new state, never a mixture. Once a callback has returned success, its COMMIT
exists, so the operation survives. Callbacks are serialized (`-s`), so one
operation cannot publish another's partial state.

**The unit of atomicity is one FUSE request, not one system call.** The
kernel may split a single `write(2)` into several WRITE requests; it was
observed splitting a 16 KiB unaligned `pwrite` at a page boundary into
1,494 + 14,890 bytes. Each request is its own transaction, so a crash can
leave a prefix of a large write committed. That is ordinary POSIX behavior
(a short or failed write), and the randomized crash campaign models it
explicitly.

**These arguments assume crashes, not corruption.** Corruption handling is a
separate policy ([reliability.md](reliability.md#recovery-policy-for-damaged-images)).
Detectable damage to a completely written frame at the tail makes the mount
fail rather than roll back silently. Damage that erases the evidence of
completeness cannot be told apart from a torn append and still rolls back.

`tests/fs_test.c` checks the crash argument at every append boundary of a
multi-block write and of a rename whose snapshot spans two pages, killing the
process both just after an append and midway through one, with 40% write
faults. `tests/integration_test.py --campaign` checks it end to end through
the kernel with random workloads and crash points.

## Synchronization callbacks

* `fsync`, `fdatasync` and `fsync` on a directory call `strand_sync`, which
  makes everything published so far durable as far as `fsync` can. Failure
  returns `EIO` and degrades. Without these callbacks, libfuse would answer
  `ENOSYS` and the kernel would then report success for every `fsync`
  without flushing.
* `flush` (on `close`) is not implemented, because nothing is buffered, and
  `close` gives no durability.
* `release` drops a reference and does no I/O.

Details and the full failure matrix:
[reliability.md](reliability.md#publication-durability-and-application-level-synchronization).

## File system semantics

* **Sparse files.** Unwritten chunks are holes that read as zeros. Writing
  past EOF zero-fills the gap.
* **Writes** read-modify-write a partially covered chunk; a write request
  covering a whole chunk does not read the old contents.
* **Damaged data.** A read or write request that needs a chunk whose block
  fails verification returns `EIO` as a whole; data is never fabricated, and
  damage is never treated as a hole.
* **Limits.** Paths are limited to 4,095 bytes at create and at rename
  (including renamed descendants), and inode exhaustion returns `ENOSPC`,
  so every published snapshot passes mount-time validation.
* **Truncate.** Shrinking drops whole chunks past EOF and rewrites the
  boundary chunk with its tail zeroed, so old bytes never reappear when the
  file grows again.
* **Open after unlink.** An unlinked file stays readable and writable through
  open handles (handles are inode numbers) and is freed on last release. It
  is never serialized.
* **Rename.** Directory renames rewrite every descendant path in the same
  candidate, so a subtree move is atomic. Moving a directory into itself
  fails with `EINVAL`. `RENAME_NOREPLACE` is honored; replacement follows
  POSIX type and emptiness rules.
* **Errors.** `ENOENT`, `ENOTDIR` (non-directory ancestor), `EEXIST`,
  `EISDIR`, `ENOTEMPTY`, `ENAMETOOLONG` (component > 255 bytes).
* **Not supported:** symlinks, hard links, chmod/chown, extended attributes,
  permission checks, and concurrent mounts of one image (prevented by the
  device lock).

## Costs and limitations

* **Whole-snapshot rewrite.** Every mutation rewrites the complete live
  metadata snapshot, so metadata cost per operation grows with namespace size
  and extent count.
* **Whole-chunk rewrite.** A small write rewrites each touched 64 KiB chunk.
  A 4 KiB overwrite costs about 16× its size in DATA bytes.
* **Lookups.** Path lookup scans the namespace linearly. Extent lookup is a
  binary search of each file's sorted extent array (O(log E)), but inserting
  a chunk into a hole moves the extents after it (O(E))
  ([performance.md](performance.md#extent-indexing)).
* **Unit of atomicity.** One FUSE request; large writes may be split.
* **No reclamation.** History is never reclaimed; the image only grows.
* **Single-threaded.** FUSE runs with `-s`.

Measured costs, including write amplification and metadata scaling, are in
[performance.md](performance.md).
