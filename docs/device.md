# The strand device

`device/strand.{h,c}` emulates an append-only block device in a regular file
(the *image*). StratumFS reaches storage only through this API. The device
is deliberately small (under 500 lines of C) and has no dependencies beyond POSIX.

## Contract

| Property | Guarantee |
|---|---|
| Append-only | `strand_append` is the only write. Bytes that belong to a block are never rewritten. |
| Immutable blocks | A block's offset and contents never change once `strand_append` has returned. |
| Block size | 1 to `STRAND_MAX_BLOCK_SIZE` (65,536) payload bytes. Other sizes fail with `EINVAL`. |
| Device-chosen names | `strand_append` returns the block's offset. Callers never compute offsets; garbage left by failed appends makes them unpredictable anyway. |
| Whole-block reads | `strand_read` returns a complete block or fails. There are no partial reads. |
| Integrity | Every read verifies a header checksum and a payload checksum (`EBADMSG` on mismatch). |
| Latest block | `strand_last` returns the newest valid block, found at open without walking history. |
| Single writer | `strand_open` takes an exclusive `fcntl` lock; a second process gets `EBUSY`. |
| Concurrency | None. The handle is not thread-safe; StratumFS runs FUSE single-threaded. |

`strand_prev` follows each block's back-link to the block appended before it.
That walk visits all history and is intended for verification tools only.
StratumFS never calls it.

## On-disk format

All integers are little-endian and encoded byte by byte, so images are
portable across architectures.

```
superblock (64 bytes at offset 0)
  0   u8[8]   magic "STRNDIMG"
  8   u32     format version = 1
  12  u32     superblock size = 64
  16  u32     maximum payload = 65536
  20  u32     frame alignment = 8
  24  u64     salt (random per image)
  32  u8[28]  reserved, must be zero
  60  u32     CRC-32 of bytes 0..59

frame (starts at a multiple of 8, at offset >= 64)
  0   u32     frame magic "SBLK"
  4   u32     payload length L
  8   u64     sequence number (1 for the first block, +1 per block)
  16  u64     offset of the previous block (0 for the first)
  24  u32     CRC-32(salt || payload)
  28  u32     CRC-32(salt || frame offset || header bytes 0..27)
  32  payload (L bytes), zero padding to a multiple of 8
  end-8 u32   total frame size
  end-4 u32   trailer magic "SEND"
```

The block's offset is the offset of its frame. A frame is a block only if
every field verifies: both magics, both checksums, the length bounds, and a
trailer size equal to the size implied by the header.

Two design points matter for recovery:

* **The trailer.** It lets the device find a frame by its *end*. That is what
  makes discovery of the newest block independent of history length.
* **Offset-bound header checksums.** A byte-exact copy of a valid frame stored
  somewhere else, for example inside a file's data, does not verify at its new
  offset. Without this, a torn append that happened to end right after such a
  copy could make discovery return a stale block.

The per-image salt keeps frames from one image from verifying in another, and
makes accidental matches inside user data negligible. CRC-32 detects
corruption. It is not a cryptographic authenticator; anyone who can write the
image file can forge frames.

## Discovering the newest block

`strand_open` validates the superblock, then examines the bytes just before
end-of-file:

1. Read the 8-byte trailer that ends at the (8-aligned) end of the file. If it
   names a frame size, read and fully verify that frame.
2. If verification fails, step back 8 bytes and repeat.

When the image ends with a complete frame, which is the normal case after
any successful append, this costs one trailer read and one frame read,
whatever the number of blocks before it. Stepping back only happens over
trailing bytes that are not a valid frame. Those bytes come from failed or
interrupted appends after the last successful one, so the scan is bounded by
the amount of such garbage. It is not bounded by history. The scan reads
256 KiB windows, so garbage costs only a few large reads.

Discovery deliberately does not read the newest block's predecessor.
Corruption of an older block must not make the newest one undiscoverable.

## Failure model

### Process crashes

Each append writes its whole frame with one `pwrite` loop at the current
append position. If the process dies at any point (including SIGKILL in the
middle of that write, which can leave a short write on Linux), the file holds
either the complete frame or a prefix of it. A prefix lacks its trailer, or
fails its checksums, so it is never reported as a block.

**`strand_append` is atomic with respect to process crashes.** The device does
not rely on `write(2)` being atomic. It relies on detecting incomplete frames.

### Power loss and OS crashes

Without `fsync`, the host may lose recently written pages, and may persist
them out of order. **`strand_append` alone is not durable across power loss.**
Each frame is still validated independently, so lost or zero-filled pages make
the affected frames invalid rather than wrong. What reordering can break is
the *file system's* invariant that a commit block is written after the blocks
it references. `strand_sync()` (`fsync`) is the ordering and durability
primitive:

* `stratumfs --sync` calls `strand_sync` before each COMMIT append, as a
  barrier, and again after it, for durability. See `docs/design.md`.
* Image creation fsyncs the superblock and the parent directory.
* `strand_close` fsyncs.

These guarantees are only as strong as `fsync` on the host file system and
hardware. They are reasoned from the design; they are not tested by
power-cut experiments. On macOS, `fsync` does not flush the drive cache
(`F_FULLFSYNC` would be needed). Linux is the supported target.

### Write faults

Real devices sometimes fail writes; the emulator injects such failures on
demand:

* With probability `fault_rate`, an append writes a random-length torn prefix
  of its frame and then fails with `EIO`. The space is skipped and never
  reused. The caller may retry; a retry appends a fresh frame after the garbage.
* Errors from the host (`ENOSPC`, real `EIO`) are returned as-is. The append
  position skips the whole would-be frame, because some prefix of it may have
  been written.

Faults are driven by a private splitmix64 PRNG, not `rand()`. The same seed and
the same sequence of appends reproduce the same faults and the same offsets.

### Crash injection

For deterministic crash testing, the device can kill its own process with
SIGKILL around the *N*-th append that would otherwise succeed:

* `after` mode: kill once the frame is completely written. The block is present.
* `torn` mode: kill after writing half the frame. The block is absent.

Faulted attempts are not counted.

| Environment variable | Meaning | Default |
|---|---|---|
| `STRAND_FAULT_RATE` | Probability in [0, 1] that an append fails | 0 |
| `STRAND_SEED` | PRNG seed (decimal or 0x hex) | 0 |
| `STRAND_CRASH_AT` | Crash around the N-th successful append; 0 disables | 0 |
| `STRAND_CRASH_MODE` | `after` or `torn` | `after` |

Malformed values make `strand_faults_from_env` fail with `EINVAL`. The
`stratumfs` binary then refuses to start. Tests can also change faults on an
open handle with `strand_set_faults`.

### Errors

| Call | errno | Meaning |
|---|---|---|
| `strand_open` | `EINVAL` | Not a strand image (bad magic, version or layout) |
| | `EBADMSG` | Superblock checksum mismatch |
| | `EBUSY` | Image is open in another process |
| `strand_append` | `EINVAL` | Size out of range |
| | `EIO` | Write fault; nothing stored; retry is allowed |
| `strand_read` | `EINVAL` | No block starts at that offset |
| | `ERANGE` | Buffer smaller than the block; nothing copied |
| | `EBADMSG` | A frame header is present but the frame fails verification |
| `strand_last` | `ENOENT` | No blocks |
| `strand_prev` | `ENOENT` | First block |

A file shorter than the superblock holds no blocks. If it is empty, or starts
with a prefix of the magic (an interrupted creation), it is initialized.
Anything else is rejected.

## Known limitations

* **Silent rollback on corruption of the newest block.** If bit rot damages
  the newest complete frame, discovery cannot tell it apart from a torn
  append. It falls back to the previous valid block, so the file system
  recovers an earlier committed state instead of refusing to mount.
* **Cost of discovery on garbage.** An image whose trailing region is large
  and invalid makes discovery cost proportional to that region. A file of
  pure garbage after a valid superblock is scanned in full.
* **No space reclamation.** Faulted and superseded space is never reclaimed;
  compaction is out of scope.
* **Advisory locking.** The single-writer lock is advisory. It protects
  against a second `strand_open`, not against other programs writing the file.
