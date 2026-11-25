# StratumFS design

StratumFS is a FUSE file system whose entire state lives in immutable blocks
on an append-only device ([device.md](device.md)). Nothing is updated in
place. Each mutating operation stages new blocks and then publishes a
complete new metadata snapshot with one final append.

> Status: this describes the Milestone 1 implementation, a single source file
> `src/stratumfs.c`. Planned changes (portable serialization, sorted extents,
> caching, bounded retries, modularization) are noted where relevant.

## Block types

Every file system block begins with a 40-byte header of five 64-bit fields:

| Field | Meaning |
|---|---|
| `magic` | `"STRATFS1"`, which also identifies format version 1 |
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

The header is currently copied as a native C struct. Both supported targets
(arm64 and x86-64 Linux) are little-endian with identical layout, so images
move between them. Explicit field-by-field encoding is planned (Milestone 3).

## Metadata snapshot

The snapshot is a byte stream holding the next inode number, the node count,
and then for each linked node:

* ten 64-bit fields: inode, mode, size, mtime s/ns, ctime s/ns, path length,
  extent count, reserved;
* the path bytes;
* `(chunk index, DATA offset)` extent pairs.

Paths are stored in full; the namespace is a flat list of nodes keyed by path.
The stream is cut into ≤ 65,496-byte META pages. The pages are appended
**last page first**, so each page's `next` link is already known when it is
written. The COMMIT then points at the first page.

## Commit protocol

Every mutating callback (create, mkdir, write, truncate, unlink, rmdir,
rename, utimens) follows the same path:

1. Deep-copy the in-memory state into a *candidate*.
2. Apply the operation to the candidate. Writes and truncates append new DATA
   blocks for every touched chunk: read the old chunk (or zeros), overlay the
   new bytes, append.
3. Serialize the candidate and append its META pages.
4. Append one COMMIT block naming the first META page.
5. Only after the COMMIT append returns, swap the candidate into memory and
   return success to the kernel.

Every block appended in steps 2–4 records the *previous* committed COMMIT in
its `root` field. The COMMIT itself records it too, but recovery never needs
that value.

On any error before step 4 the candidate is discarded. The staged blocks stay
on the device, unreachable, and the operation reports the error. Write faults
(`EIO`) are retried indefinitely with identical bytes; a bounded retry policy
is planned for Milestone 2.

**Power-loss mode (`--sync`).** These are explicit durability barriers; they
are not a proven power-loss guarantee, and no power-cut testing has been done.
The mode adds `strand_sync` before step 4, so the
COMMIT can never be persisted ahead of the blocks it references, and again
after it, so a successful return is durable. If the second sync fails, the
snapshot is already published, so memory adopts it, but the callback returns
`EIO` because durability is unknown.

## Recovery

Mounting:

1. `strand_last()` gives the newest device block (see device.md for how the
   device finds it without walking history).
2. If it is a COMMIT, that is the committed root. If it is DATA or META, its
   `root` field names the committed root directly. A `root` of `UINT64_MAX`
   means no commit ever completed, so the file system is initialized empty.
3. Read and validate that COMMIT, follow its META chain, and rebuild nodes and
   extent maps. File contents are not read.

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

**These arguments assume crashes, not corruption.** If the newest
*complete* block is damaged after it was written (bit rot), the device cannot
tell it apart from a torn append. It reports the previous valid block as the
newest, and recovery silently mounts an older committed state (a rollback)
rather than failing. This is a known limitation.

`tests/fs_test.c` checks this at every append boundary of a multi-block write
and of a rename whose snapshot spans two pages. It kills both just after an
append and midway through one, with 40% write faults.

## File system semantics

* **Sparse files.** Unwritten chunks are holes that read as zeros. Writing
  past EOF zero-fills the gap.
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
* **Linear lookups.** Path lookup and extent lookup scan linearly.
* **No reclamation.** History is never reclaimed; the image only grows.
* **Single-threaded.** FUSE runs with `-s`.

Measurement and mitigation of these costs are the subject of Milestones 3–4.
