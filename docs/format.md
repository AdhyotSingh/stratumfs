# StratumFS on-disk format (filesystem format version 1)

This is the byte-level specification of what StratumFS stores **inside**
strand blocks. The strand device format (superblock, frames, checksums) is
separate and has its own version: see [device.md](device.md). The protocol
that uses these structures is in [design.md](design.md).

All encoding and decoding is in `src/format.c` (declarations and constants
in `src/format.h`).

## Encoding rules

* Every integer is an **unsigned 64-bit little-endian** field (`u64`) at
  a fixed byte offset, written and read byte by byte (`fmt_put64` /
  `fmt_get64`). No C structure is copied to or from storage, no alignment
  of the buffer is assumed, and there is no padding.
* Timestamps are signed seconds stored as the two's complement `u64`;
  format 1 admits only seconds in `0 … 2⁶³ − 1` and nanoseconds in
  `0 … 999,999,999`.
* File types use the traditional Unix values (`0o040000` directory,
  `0o100000` regular file), independent of the host's macros; the build
  asserts that the host agrees (`_Static_assert` in `format.c`).
* Paths are stored as raw bytes without a terminating NUL.
* The encoder refuses (`EINVAL`) any value that the decoder would reject,
  so a published snapshot always loads again.

## Format version

The first 8 bytes of every StratumFS block are the ASCII bytes
`S T R A T F S` followed by the format version as one ASCII digit:
`STRATFS1` (`53 54 52 41 54 46 53 31`) for format version 1.

| Bytes 0–6 | Byte 7 | Meaning | Result |
|---|---|---|---|
| `STRATFS` | `1` | format version 1 | decoded |
| `STRATFS` | anything else | a StratumFS block of another version | `ENOTSUP` |
| anything else | — | not a StratumFS block | `EIO` (corrupt) |

## Layout of an image

```
image file: append-only, offsets grow to the right

+------------+--------+--------+----------+---------+--------+--------+----------+----------+
| superblock | DATA   | META   | COMMIT 1 | DATA    | META   | META   | COMMIT 2 | DATA     |
| 64 bytes   | chunk0 |        |          | chunk0' | page 2 | page 1 |          | (staged) |
+------------+--------+--------+----------+---------+--------+--------+----------+----------+
             \___ transaction 1 _______/  \______ transaction 2, published _____/  never
                                                                                   committed
COMMIT 2.next ......... -> META page 1 -> META page 2 (stream order; written last page first)
META extents .......... -> DATA chunk0' (and any older DATA blocks still in use)
root field of every block staged by transaction 2 -> COMMIT 1 (the root it started from)
root field of the staged DATA -> COMMIT 2, so recovery from it reads COMMIT 2
DATA chunk0 and transaction 1's META: superseded; never read again, never reclaimed
```

Every box is one strand frame. The device frames each block
([device.md](device.md#on-disk-format)); the StratumFS block is the frame's
payload:

```
+---------------------+--------------------------------------------+-----------+-------------+
| strand header, 32 B | payload = one StratumFS block              | zero pad  | trailer, 8B |
| "SBLK", length,     | 40-byte header: "STRATFS1", type, root,    | to a      | frame size, |
| sequence, previous, | next, used; then the body (DATA chunk,     | multiple  | "SEND"      |
| payload and header  | META page, or nothing for a COMMIT)        | of 8      |             |
| CRC-32 (salted)     |                                            |           |             |
+---------------------+--------------------------------------------+-----------+-------------+
```

## Block header (40 bytes, every block)

| Offset | Size | Field | Constraint |
|---|---|---|---|
| 0 | 8 | magic and version | `STRATFS1` |
| 8 | 8 | type | 1 DATA, 2 META, 3 COMMIT; other values are invalid |
| 16 | 8 | root | offset of the last committed COMMIT when the block was written; `0xffffffffffffffff` (NONE) before the first commit |
| 24 | 8 | next | META: next page; COMMIT: first META page; DATA: NONE |
| 32 | 8 | used | payload bytes that follow; must equal the block size − 40, ≤ 65,496 |

* **DATA:** payload = exactly 65,496 bytes of file contents (one chunk).
* **META:** payload = 1 … 65,496 bytes of the snapshot stream; pages are
  linked in stream order, each `next` strictly lower than its own offset.
* **COMMIT:** no payload (`used` = 0).

Golden vector (DATA, root `0x0102030405060708`, next NONE, used 65,496):

```
53545241544653 31 0100000000000000 0807060504030201 ffffffffffffffff d8ff000000000000
```

## Snapshot stream

The concatenated META payloads of one COMMIT:

**Prefix (16 bytes)**

| Offset | Field |
|---|---|
| 0 | next inode number |
| 8 | node count *N* |

**N node records, each:**

| Offset | Size | Field | Constraint |
|---|---|---|---|
| 0 | 8 | inode | ≥ 1, < next inode number, unique; `/` has inode 1 |
| 8 | 8 | mode | ≤ `0o177777`; type directory or regular file |
| 16 | 8 | size | ≤ 2⁶³ − 1; 0 for directories |
| 24 | 8 | mtime seconds | ≤ 2⁶³ − 1 |
| 32 | 8 | mtime nanoseconds | ≤ 999,999,999 |
| 40 | 8 | ctime seconds | ≤ 2⁶³ − 1 |
| 48 | 8 | ctime nanoseconds | ≤ 999,999,999 |
| 56 | 8 | path length *L* | 1 … 4,095, ≤ bytes remaining |
| 64 | 8 | extent count *E* | ≤ (bytes remaining) / 16; 0 for directories |
| 72 | 8 | reserved (flags) | **must be 0**; any set bit is rejected |
| 80 | *L* | path | absolute, canonical, no NUL, components 1 … 255 bytes |
| 80 + *L* | 16·*E* | extents | see below |

**Extent (16 bytes):**

| Offset | Field | Constraint |
|---|---|---|
| 0 | chunk index *i* (file offset *i* · 65,496) | unique within the file; < ⌈size / 65,496⌉ |
| 8 | DATA block offset | ≠ NONE; must name a DATA block (checked when read) |

The stream must end exactly after the last record. After decoding, the
namespace is validated as a whole (unique paths, every parent present and a
directory; [design.md](design.md#recovery)).

**Extent order.** Writers since `d52e64e` store each file's extents in
strictly increasing chunk-index order (the in-memory invariant). Earlier
revisions stored them in insertion order. The decoder accepts any order: it checks
order in O(E), sorts only if needed, then rejects duplicates, so both
decode identically.

Golden vector (`tests/format_test.c`; produced independently of the C
encoder): next inode `0x0102030405060708`; inode 3, `0o100644`, size
131,993, mtime (2⁶³ − 1, 999,999,999), ctime 0, `/a`, extents (0,
`0x1122334455667788`), (2, 64); inode 1, `0o040755`, `/`. 211 bytes:

```
0807060504030201 0200000000000000                       prefix
0300000000000000 a481000000000000 b1ff010000000000      ino, mode, size
ffffffffffffff7f ffc99a3b00000000                       mtime
0000000000000000 0000000000000000                       ctime
0200000000000000 0200000000000000 0000000000000000      path len, extents, reserved
2f61                                                    "/a"
0000000000000000 8877665544332211 0200000000000000 4000000000000000
0100000000000000 ed41000000000000 0000000000000000 ...  "/" record
```

## Compatibility policy

* **Earlier compatible images are format version 1.** The single-file
  implementation before explicit encoding (`05708c3`) copied native
  C integers: five `uint64_t` header fields, ten `uint64_t` node fields and
  two-`uint64_t` extents, all 8-byte members, so the structures had no
  padding. On both supported targets (arm64 and x86-64, little-endian) those
  bytes are exactly the explicit encoding above. Evidence:
  * `tests/m2_encoder_check.c`: the `05708c3` encoder, built from the
    published tree, writes the 211-byte golden vector byte for byte, on
    arm64 and on x86-64;
  * `tests/image_test.py` and `tests/interop.sh`: a `05708c3` binary and
    this tree create, read and extend each other's images.

  Old images are therefore read **and written** without conversion, and no
  mixed-format image can arise: there is only one format.
* **Other versions are refused, never reinterpreted.** If the newest block,
  the COMMIT it names, or any page of that snapshot carries another
  version, mounting fails with a diagnostic and exit status 1. The mount
  does not fall back to an older snapshot, does not format, and does not
  modify the image (tested at the unit level for several versions and
  positions, and through FUSE, with and without `--discard-corrupt-tail`).
  There is no automatic migration.
* **Big-endian hosts** would produce the same bytes (the encoding does not
  depend on host byte order), but no big-endian platform has been built or
  tested. The arm64/x86-64 interoperability tests alone do not establish
  that, since both are little-endian; the byte-order contract rests on the
  golden vectors and the encoding code.

## Limits

| Limit | Value |
|---|---|
| Path | 4,095 bytes; components 255 bytes |
| File size | 2⁶³ − 1 bytes |
| Inode numbers | 1 … 2⁶⁴ − 2 (`ENOSPC` once exhausted) |
| Timestamps | 1970-01-01 onward (seconds ≥ 0); earlier times are refused with `EINVAL`. This is a limitation of format version 1's representation (the decoder accepts only non-negative seconds), not a rule of Unix timestamps, which may be negative. If the system clock itself were set before 1970, every mutation would fail with `EINVAL` rather than publish an unloadable snapshot |
| Snapshot | bounded by memory; one stream across any number of META pages |
