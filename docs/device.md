# The strand device

`device/strand.{h,c}` emulates an append-only block device in a regular file
(the *image*). StratumFS reaches storage only through this API. The device
is small (about 750 lines of C) and has no dependencies beyond POSIX.

Failure handling, recovery policy and the measured costs are collected in
[reliability.md](reliability.md). This document specifies the device.

## Contract

| Property | Guarantee |
|---|---|
| Append-only | `strand_append` is the only write. Bytes that belong to a block are never rewritten. |
| Immutable blocks | A block's offset and contents never change once `strand_append` has returned. |
| Block size | 1 to `STRAND_MAX_BLOCK_SIZE` (65,536) payload bytes. Other sizes fail with `EINVAL`. |
| Device-chosen names | `strand_append` returns the block's offset. Callers never compute offsets. |
| Whole-block reads | `strand_read` returns a complete block or fails. There are no partial reads. |
| Integrity | Every read verifies a header checksum and a payload checksum (`EBADMSG` on mismatch). |
| Definite failures | A failed append created no block, unless the device is *poisoned* afterwards. When the host reports an error, the device decides by a byte-exact read-back (see below). |
| Latest block | `strand_open` finds the newest valid block from the end of the image, without walking history. |
| Corrupt tail | A completely written frame that fails verification at the tail makes `strand_open` fail (`ENOTRECOVERABLE`) instead of silently exposing an older block. |
| Single writer | `strand_open` takes an exclusive `fcntl` lock; a second process gets `EBUSY`. |
| Concurrency | None. The handle is not thread-safe; StratumFS runs FUSE single-threaded. |

`strand_prev` follows each block's back-link to the block appended before it.
That walk visits all history and is intended for verification tools only.
StratumFS never calls it.

## On-disk format

All integers are little-endian and encoded byte by byte, so images are
portable across architectures. (The reliability work in
`42c1dd9..05708c3` did not change the format.)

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

A frame is a block only if every field verifies: both magics, both checksums,
the length bounds, the sequence links, and a trailer size equal to the size
implied by the header.

* **The trailer** lets the device find a frame by its *end*, so discovery of
  the newest block does not depend on history length. It is also the
  evidence that a frame was written *completely*: an append writes the
  trailer last, so a torn append never contains its own trailer.
* **Offset-bound header checksums** mean that a byte-exact copy of a frame
  stored elsewhere (inside a file's data, say) does not verify at its new
  offset.
* **The per-image salt** keeps frames from one image from verifying in
  another. CRC-32 detects accidental corruption. It is **not** authentication:
  anyone who can write the image file can forge a valid frame (one test
  demonstrates this).

## Opening an image: newest-block discovery

`strand_open` validates the superblock, then scans backward from the
8-aligned end of the file, one 8-byte position at a time. The scan reads
windows that start at 4 KiB and double up to 256 KiB.

At each position it checks for a trailer. A position becomes a
**complete-frame candidate** if the trailer's size points back to a header
whose magic and length imply exactly that size. Candidate headers are read
from the scan window. Each candidate is classified:

| Class | Meaning | Action |
|---|---|---|
| valid | every field verifies | the newest block; stop |
| corrupt payload | header checksum (salted, offset-bound) verifies, but the payload checksum or trailer does not | written in full by this device, damaged later: **corruption** |
| corrupt header | header checksum fails | corruption **if** its link fields continue the newest valid block (prev = that block, or sequence = its successor), or if there is no valid block at all; otherwise ignored, since it may be a copy of an old frame inside a torn payload |

Header-damaged candidates can only be judged once the newest valid block is
known. When there are any, a second pass over the same trailing bytes judges
them, computing header checksums only. Memory use is constant.

Frames the device writes completely never overlap, because each append
starts beyond every byte of earlier attempts. A header-valid candidate that
overlaps one already examined is therefore classified as corrupt without
reading its payload. This keeps full verification work below G + B bytes,
even for an image crafted by someone who knows the salt.

The overlap rule cannot hide a valid newest frame silently. Only a
header-valid candidate that *failed* verification can be overlapped (a valid
one ends the scan), and that failure has already recorded corruption. So
whenever the rule applies, the strict open refuses anyway. Under the override
it can also discard an intact frame that a damaged or forged candidate
overlaps.

When a candidate's header lies below the current window, the window is
re-read as a full 256 KiB window ending at the scan position, instead of
issuing one small read per candidate.

If corruption was found, `strand_open` fails with `ENOTRECOVERABLE`. With
`STRAND_DISCARD_CORRUPT_TAIL` (`stratumfs --discard-corrupt-tail`) it instead
opens at the newest valid block before the damage and reports the damaged
frame's offset through `strand_discarded_tail()`. New appends go after the
damage, so a later strict open succeeds.

What this can and cannot distinguish is listed in
[reliability.md](reliability.md#recovery-policy-for-damaged-images). Measured
costs and complexity bounds are in
[reliability.md](reliability.md#recovery-complexity).

## Failure model

### Process crashes

Each append writes its whole frame with one `pwrite` loop at the append
position. If the process dies at any point, including SIGKILL in the middle
of that write (which can leave a short write on Linux), the file holds the
complete frame or a prefix of it. A prefix has no trailer, so it is never a
block and never a corruption candidate. **`strand_append` is atomic with
respect to process crashes.** This does not rely on `write(2)` being
atomic.

### Host write errors and ambiguous completion

A failed `pwrite` does not prove that nothing changed: earlier iterations of
the write loop, or the failing call itself, may have written part of the
frame. So the device never infers the outcome from the error. It **reads the
region back** and compares it **byte for byte** with the intended frame:
header, sequence number, back-link, payload, padding and trailer.

* **Exactly the intended frame:** the append took effect. It is reported as
  successful (`reconciled` counter), so it is never retried and cannot be
  duplicated.
* **Incomplete** (end of file first), **or bytes that do not verify as a
  frame:** the failure is **definite**; no block exists. The append position
  skips the whole would-be frame, and the host errno is returned (`EIO` may
  be retried; others are permanent).
* **A valid frame that is not the intended one, or a failed read:** the
  outcome cannot be established. The device becomes **poisoned**. It returns
  `EIO` for this append and rejects every later append (`EROFS`) and sync
  (`EIO`). Reads continue, and `strand_close` reports `EIO`. Reopening the
  image establishes the truth from the media.

**Assumptions:**

* Only this process writes the image (the lock).
* Each append targets a region beyond every byte written before.
* Reads return the page-cache contents.

Read-back therefore establishes **visibility** (what later reads and crash
recovery see), not durability.

### Power loss and OS crashes

Without `fsync`, the host may lose recently written pages and may persist
them out of order. **`strand_append` alone is not durable across power
loss.** `strand_sync()` (`fsync`) is the ordering and durability primitive.
StratumFS's `--sync` mode uses it as a barrier before every COMMIT and as a
durability point after it (see [reliability.md](reliability.md#publication-durability-and-application-level-synchronization)).
These guarantees are only as strong as `fsync` on the host. They are
reasoned from the design and have not been tested by cutting power.

On macOS, `fsync` does not flush the drive cache. Linux is the supported
target.

Out-of-order persistence can also produce a frame whose trailer reached the
disk while a middle page did not. Strict open then reports corruption
(`ENOTRECOVERABLE`), and `--discard-corrupt-tail` is the recovery path. This
is the availability cost of refusing silent rollback.

## Deterministic fault injection

Faults use a private splitmix64 PRNG, not `rand()`. The same configuration
and the same sequence of appends reproduce the same faults, offsets and
outcomes. Counters restart at open and at every `strand_set_faults`.

| Environment variable | Meaning | Default |
|---|---|---|
| `STRAND_FAULT_RATE` | Probability in [0, 1] that an append fails with EIO, leaving a torn prefix | 0 |
| `STRAND_SEED` | PRNG seed (decimal or 0x hex) | 0 |
| `STRAND_CRASH_AT` | SIGKILL around the N-th append that would otherwise succeed; 0 disables | 0 |
| `STRAND_CRASH_MODE` | `after` (block present) or `torn` (half the frame written; block absent) | `after` |
| `STRAND_FAIL_AT` | First append **attempt** (1-based) of a deterministic failpoint; 0 disables | 0 |
| `STRAND_FAIL_COUNT` | Consecutive failing attempts; 0 means every attempt from `FAIL_AT` on | 0 |
| `STRAND_FAIL_MODE` | `eio`: device-reported fault, torn prefix, definite, retryable. The rest simulate a host error and go through read-back: `enospc` (nothing written, permanent); `partial` (a prefix written: definite, retryable); `lie` (exactly the intended frame written: success); `foreign` (a different valid frame written: poisoned); `unverifiable` (the intended frame written, but the read-back fails: poisoned) | `eio` |
| `STRAND_SYNC_FAIL_AT` | First `strand_sync` call that fails with EIO (without syncing) | 0 |
| `STRAND_SYNC_FAIL_COUNT` | Consecutive failing syncs; 0 means all from `SYNC_FAIL_AT` | 0 |

Malformed or out-of-range values make `strand_faults_from_env` fail with
`EINVAL`, and the `stratumfs` binary then refuses to start (exit status 2).
In-process tests use `strand_set_faults` on an open handle.

The host-error modes are simulations. They exercise the read-back and
poisoning paths, which a real host error would take; no real I/O error was
produced in testing.

## Errors

| Call | errno | Meaning |
|---|---|---|
| `strand_open` | `EINVAL` | Not a strand image (bad magic, version, layout or flags) |
| | `EBADMSG` | Superblock checksum mismatch |
| | `EBUSY` | Image is open in another process |
| | `ENOTRECOVERABLE` | Corrupt complete frame after the newest valid block |
| `strand_append` | `EINVAL` | Size out of range |
| | `EIO` | Write fault: definite unless now poisoned; retry allowed |
| | `EROFS` | Device poisoned |
| | other | Host error, e.g. `ENOSPC` (permanent) |
| `strand_read` | `EINVAL` | No block starts at that offset |
| | `ERANGE` | Buffer smaller than the block; nothing copied |
| | `EBADMSG` | A frame header is present but the frame fails verification |
| `strand_sync` | `EIO` | fsync failed, injected failure, or poisoned |
| `strand_last` | `ENOENT` | No blocks |
| `strand_prev` | `ENOENT` | First block |

A file shorter than the superblock holds no blocks. If it is empty, or starts
with a prefix of the magic (an interrupted creation), it is initialized.
Anything else is rejected.

## Instrumentation

`strand_get_stats` returns counters that never influence behavior:

* append attempts, successes, failures and reconciliations;
* `pread` calls and bytes read;
* syncs;
* for discovery: reads, bytes read, candidates examined, candidates
  verified in full, overlapping candidates, and the number of trailing bytes
  after the newest valid frame.

`bench/recovery_diag.c` uses them.

## Known limitations

* Corruption that destroys the evidence of a complete frame at the tail
  (its trailer, header magic or length field, or both link fields) is
  indistinguishable from a torn append. Discovery then falls back to the
  previous block, a silent rollback. Truncation of the image file is
  likewise undetectable. See [reliability.md](reliability.md).
* Discovery over trailing garbage costs time proportional to that garbage:
  about 1.3 window passes, doubled when header-damaged candidates are
  present. Exact bounds are in
  [reliability.md](reliability.md#recovery-complexity).
* Faulted and superseded space is never reclaimed.
* The single-writer lock is advisory.
