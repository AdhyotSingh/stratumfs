# Reliability: failure semantics, recovery policy and validation

This document states what StratumFS does when storage misbehaves, and what
evidence supports each statement. Two kinds of evidence are distinguished:

* **Inspection:** argued from the code.
* **Tested:** exercised by a named test.

Finite testing is not proof. Sanitizer runs show the absence of findings on
the paths exercised, not the absence of defects. No physical power-loss
experiment has been performed.

Terms used throughout:

* **Published:** the COMMIT append returned success, so a later read of the
  image, including recovery after a process crash, finds the new snapshot.
* **Durable:** an `fsync` reported success after publication.
* **Authoritative root:** the COMMIT this process builds the next
  transaction on.

## Failure model

| Event | Modeled by | Notes |
|---|---|---|
| Process crash at any instant | `STRAND_CRASH_AT` (after / torn); SIGKILL from outside | The page cache survives. All crash tests use this model. |
| Device-reported write fault | `STRAND_FAULT_RATE`, `STRAND_FAIL_MODE=eio` | The device knows its frame is incomplete, so the failure is definite. |
| Host write error with unknown effect | `STRAND_FAIL_MODE=enospc`, `partial`, `lie`, `foreign`, `unverifiable` | Simulations. A real host error is handled by the same read-back path, but no real I/O error was produced in testing. |
| Persistent write failure | `STRAND_FAIL_AT` with `STRAND_FAIL_COUNT=0` | |
| fsync failure | `STRAND_SYNC_FAIL_AT` | Injected; a real fsync error was not produced. |
| Media corruption | Tests flip, overwrite, truncate, append or forge bytes in image files | |
| Power loss / OS crash | **Not tested.** | `--sync` and `fsync(2)` place barriers whose effect is argued, not demonstrated. |

## Units of atomicity and partial I/O

**One FUSE request is one transaction.** The kernel can split one `write(2)`
into several WRITE requests. A 16 KiB `pwrite` at an unaligned offset was
observed to arrive as 1,494 + 14,890 bytes, split at a page boundary. So a
crash during a large write can leave a page-aligned prefix committed, while
the call reports an error or a short count. That is permitted POSIX
behavior. The crash campaign accepts exactly those outcomes and nothing else.

**A FUSE read request that touches a damaged chunk fails as a whole with
`EIO`.** StratumFS never returns a partial result for such a request: in
cached FUSE mode the kernel would treat a short read as end of file and
zero-fill, which would fabricate data. Because the kernel reads whole pages
and reads ahead, an intact byte that shares a page or read-ahead window with
damaged data may also fail with `EIO`. It is never returned wrong.

**Writes read-modify-write partially covered chunks.** A write request that
covers a whole 65,496-byte chunk does not read the old contents. Chunk
boundaries are not page-aligned, though, so through the kernel even a
whole-chunk `pwrite` usually arrives as partial-chunk requests. The way to
drop a damaged chunk is to truncate to a chunk boundary below it, which
needs no read (tested in `t_reachable_corruption`).

## Retry policy

| Question | Answer |
|---|---|
| Where | Filesystem layer, per block append (`store_append` in `src/store.c`). The device does not retry, and whole transactions are never retried. |
| What is retried | Only `EIO`, and only while the device is not poisoned. By the device contract (next section), a non-poisoned failure means no block was created, so a retry with identical bytes cannot publish a duplicate. |
| What is not retried | `ENOSPC`, `EFBIG`, `EINVAL`, `EROFS` and every other errno are permanent and returned at once. |
| Budget | 32 attempts per block append (`WRITE_ATTEMPTS`). |
| On exhaustion | The operation returns `EIO`. The candidate is discarded, and the live state and authoritative root are unchanged. Later operations proceed normally, without a remount. |
| Space cost | Each failed attempt can leave up to one frame (65,576 bytes) of unreachable bytes, so an exhausted append wastes at most about 2 MiB. Under persistent failure this accumulates and becomes trailing garbage (G below). |

**Choice of 32.** Under independent faults at rate *p*, an append exhausts
the budget with probability *p*³². The tests use p = 0.4
(1.8 × 10⁻¹³ per append) and p = 0.05 (2.3 × 10⁻⁴²), so transient faults
essentially never surface as errors. The added latency before reporting a
persistent failure is at most 32 frame writes. The budget bounds the
software retry loop; it does not bound how long a single kernel `pwrite` or
`fsync` can block.

## Write-outcome reconciliation

A real `pwrite` that fails can still have modified bytes: earlier iterations
of the write loop may have written part of the frame, and on some systems a
failing call may write a prefix. The device therefore never infers the
outcome from the error. It **reads the region back** and compares it **byte
for byte** with the intended frame: header, sequence number, back-link,
payload (which carries the filesystem's committed-root field), padding and
trailer (`reconcile` in `device/strand.c`).

| Read-back result | Conclusion | Action | Test |
|---|---|---|---|
| Exactly the intended frame | The append took effect | Report success; no retry, so no duplicate | `lie` mode (device + FS: appends = n, reconciled = 1) |
| End of file before the frame ends (incomplete) | No block exists at that offset | Definite failure: return the host errno; the next append starts past the whole would-be frame | `partial` mode; `enospc` mode (nothing written) |
| Bytes that do not verify as a frame | No block exists | Definite failure, as above | `partial` mode |
| A valid frame that is **not** the intended one | Inconsistent: something else is on the media | **Poison** the device | `foreign` mode |
| The read-back itself fails | Unknown | **Poison** the device | `unverifiable` mode |

A poisoned device refuses all appends (`EROFS`) and syncs (`EIO`); reads
continue and `strand_close` reports `EIO`.

**Assumptions:**

* Only this process writes the image. This is enforced by an advisory
  `fcntl` lock.
* Appends go beyond every byte written before them, so the region belongs to
  this append alone.
* A read after a failed `pwrite` returns what is in the page cache.

**Limits:**

* Read-back establishes **visibility**, not **durability**: what a later
  read, or recovery after a process crash, will find, not what reached stable
  storage.
* It cannot observe other writers that ignore the lock.
* A short read is handled by the read loop: it continues until the frame is
  complete, end of file (meaning incomplete) or an error (meaning poison).
  Short reads in the middle of a file could not be injected without intrusive
  hooks, so this case is covered by inspection only.

## Degraded mode

The filesystem degrades when the device is poisoned or any `fsync` fails
(the `--sync` barriers, or an application `fsync(2)`). The reason is that the
process can no longer vouch for the authoritative root or its durability.

| Callback | In degraded mode |
|---|---|
| create, mkdir, write, truncate, unlink, rmdir, rename, utimens | `EROFS` (`txn_begin()`); nothing is appended |
| getattr, readdir, open, read | Work, from the last state this process knows to be published. The DATA cache is dropped, so every read goes to the device and is verified |
| release | Works: drops the handle's reference and frees an unlinked file on its last release (in-memory only, no I/O) |
| fsync, fsyncdir | `EIO`: durability cannot be confirmed (a repeated fsync must not report false success) |

Leaving degraded mode requires a remount, which re-reads the media. Recovery
without a remount is not attempted.

## Publication, durability and application-level synchronization

* **Publication point:** the COMMIT append returning success (`publish()` in `src/transaction.c`). The
  in-memory state is swapped only after it, and it is never rolled back
  afterwards.
* **Durability point:** a successful `strand_sync` after publication.

Separate mechanisms:

| Mechanism | What it does | Guarantee |
|---|---|---|
| Every mutating callback | Publishes its transaction before returning | Visible to later reads and to recovery after a process crash; **not** durable by itself |
| `--sync` mount option | `fsync` before each COMMIT (barrier) and after it (durability point) | A successful callback has been fsynced. Before a COMMIT is appended, every block it references has been fsynced. |
| Application `fsync(2)` / `fdatasync(2)` / `fsync` on a directory | `fs_fsync` / `fs_fsyncdir` → `strand_sync` | Everything published so far has been fsynced; on failure, `EIO` and degraded mode |
| `close(2)` → FUSE `flush` | Not implemented; libfuse answers `ENOSYS`, which the kernel treats as success | Nothing is buffered, so there is nothing to flush; `close` gives no durability |
| FUSE `release` | Drops a handle reference; frees an unlinked file on last release | No I/O |
| Unmount (`strand_close`) | `fsync` and close | Reported as a nonzero exit if it fails |

All "durable" statements mean only that `fsync` reported success. Physical
power-loss behavior has not been established.

**Handles versus publication.** `create` publishes the new name first; the
file handle (and its open reference) is created only after `txn_finish()`
succeeds. If the name was published but the durability sync failed, the
file exists, `EIO` is returned, and no reference is held, because the kernel
will never send a `release` for a handle it never received. This is tested
in `handle_reference_test` and `t_create_sync_failure`.

### Failure-semantics matrix

"Recovered" outcomes are those of the process-crash model (tested unless
noted). After a real power loss, only states made durable by a successful
`fsync` are argued to survive.

| Failure stage | COMMIT publication | Returns | Authoritative root | Live view | Recovered | Durability | Further mutations | Release existing handles | Remount needed |
|---|---|---|---|---|---|---|---|---|---|
| Transient EIO within the budget | definite (after retry) | success | new | new | new | as configured | yes | yes | no |
| Retry budget exhausted | absent | `EIO` | old | old | old | unchanged | yes | yes | no |
| `ENOSPC` (read-back finds nothing) | absent | `ENOSPC` | old | old | old | unchanged | yes | yes | no |
| Torn append (process killed mid-append) | absent | — (process dead) | — | — | old | n/a | after remount | — | yes |
| Process killed right after a complete COMMIT | definite | — (process dead) | — | — | new | not confirmed | after remount | — | yes |
| Complete intended frame, error reported (`lie`) | definite, exactly once | success | new | new | new | as configured | yes | yes | no |
| Partial frame, error reported (`partial`) | absent for that attempt | retried; success if a retry succeeds, `EIO` once the budget is exhausted | old until a retry publishes | old, then new | as published | as configured | yes | yes | no |
| Different valid frame found (`foreign`) | **unknown** | `EIO` | old | old | device: the foreign block becomes the newest; filesystem: it is not a valid StratumFS block, so the mount fails with `EIO` (tested) | unknown | `EROFS` | yes | yes (and repair) |
| Read-back fails (`unverifiable`) | **unknown** | `EIO` | old | old | new iff the ambiguous append was the COMMIT and it landed (both tested) | unknown | `EROFS` | yes | yes |
| `--sync`: barrier before COMMIT fails | absent | `EIO` | old | old | old | staged blocks unknown | `EROFS` | yes | yes |
| `--sync`: COMMIT appended, durability sync fails | **definite** | `EIO` (not a rollback) | new | new | new | unknown | `EROFS` | yes (no handle was delivered for a failed create) | yes |
| `--sync`: both syncs succeed | definite | success | new | new | new | fsync succeeded | yes | yes | no |
| Application `fsync(2)` fails | earlier operations: definite | `EIO` | unchanged | unchanged | published state | unknown | `EROFS` | yes | yes |
| Detectable corrupt complete frame at the tail | — | mount refused (`ENOTRECOVERABLE`) | — | — | refused; older state only through the override | — | — | — | — |
| Damaged META of the committed snapshot | — | mount fails (`EIO`), also with the override | — | — | refused | — | — | — | — |
| Damaged DATA reachable from the snapshot | definite (earlier) | `EIO` for every request needing that chunk | unchanged | other data readable | unchanged | — | yes (operations not reading the chunk) | yes | no |
| Ambiguous tail damage (see below) | — | silent rollback to the previous block | — | — | an older state | — | — | — | — |

A failed operation is not necessarily without effect: in the rows marked
**definite** or **unknown**, the media may already hold its result.

## Recovery policy for damaged images

The device scans backward from the end of the image
([device.md](device.md#opening-an-image-newest-block-discovery)). A torn
append never contains its own trailer, because the trailer is written last.
So a frame whose trailer, header magic and length all agree was written
completely; if it then fails verification, it was damaged afterwards. Frames
written completely also never overlap.

| # | Scenario | Classification | Behavior | Test |
|---|---|---|---|---|
| 1 | Append interrupted (torn frame at the tail, any cut point) | tolerated | ignored; the previous block is newest | `torn-cuts` (446 cut points), crash tests |
| 2 | Trailing garbage after a valid frame | tolerated | ignored | `faults`, `discovery-cost`, mutation corpus |
| 3 | Complete newest frame whose payload or trailer fails verification | **detected** | mount refused (`ENOTRECOVERABLE`, exit 1, diagnostic) | `corruption-policy`, `t_corrupt_tail_refused` |
| 3b | Complete newest frame with a damaged header (other than both link fields) | **detected** | as 3 | `corruption-policy` |
| 3c | Overlapping header-valid candidates (forged by someone who knows the salt), including ones overlapping a valid newest frame | **detected** | as 3, without reading their payloads | `overlapping-forgeries`, `overlap-never-hides-newest` |
| 4 | Corrupted newest COMMIT | detected | as 3 | `t_corrupt_tail_refused` |
| 5 | Corrupted META or COMMIT reachable from a valid newest block | detected | mount fails (`EIO`); never an older snapshot, and never formatted over | `reachable_corruption_test`, `t_reachable_corruption`, malformed snapshot cases |
| 6 | Corrupted DATA reachable from committed metadata | detected on access | requests needing that chunk fail with `EIO`; holes still read as zeros; never treated as a hole | `reachable_corruption_test`, `t_reachable_corruption` |
| 7 | Extent naming a missing block or a non-DATA block | detected on access | `EIO` | `bad_reference_test` |
| 8 | Damage that erases the evidence of completeness: the newest frame's trailer, header magic or length, or both its link fields | **ambiguous** | indistinguishable from a torn append; recovery falls back to the previous block, a **silent rollback** | `corruption-policy` (documents the behavior) |
| 9 | Image truncated (bytes lost from the end) | **ambiguous** | as 8 | — |
| 10 | Superblock damaged | detected | mount refused (`EBADMSG` / `EINVAL`) | `superblock` |
| 11 | Byte-exact copy of an old frame at the tail | tolerated | ignored (offset-bound checksum; links do not continue the chain) | `corruption-policy` |
| 12 | A fully forged valid frame | out of scope | accepted as a block: CRC-32 is not authentication | `forged-frames` |
| 13 | Newest block, its COMMIT or a snapshot page of another StratumFS format version | **unsupported** | mount refused with a diagnostic (also with the override); no fallback to an older snapshot; the image is not modified | `format_test` (unsupported versions), `t_unsupported_format` |

**This is not comprehensive corruption detection.** Cases 8 and 9 cannot be
resolved by the current format, which records nothing outside the tail
about how far the log extended. They are an accepted, documented limitation
for this development cycle. Closing them would need new persistent
redundancy, which is deliberately not implemented now. Physical power-loss
behavior has not been established. Out-of-order persistence after a power
loss can produce the case-3 pattern for a write that was never acknowledged
as durable, and the strict mount will then refuse.

### `--discard-corrupt-tail` (an explicit, data-losing override)

1. **When it matters.** Only when the strict mount would refuse because of
   cases 3, 3b, 3c or 4. On any other image it changes nothing (tested on a
   healthy image).
2. **Effect.** It mounts the newest intact block that is not overlapped by
   a damaged candidate, so it **can expose an older committed state**.
   Everything after that block is lost to the filesystem, including, in
   crafted or badly damaged images, an intact frame that a damaged candidate
   overlaps (tested in `overlap-never-hides-newest`). A warning names the
   offset of the newest discarded frame.
3. **It is not ordinary recovery.** It deliberately accepts possible data
   loss.
4. **Mutations are permitted** after mounting with it.
5. **After new commits** the damaged frame is no longer at the tail. A later
   strict mount succeeds and will never report that damage again: the
   evidence is effectively buried. Without new commits, nothing changes on
   the image, and a strict mount keeps refusing (tested across repeated
   attempts, comparing the image byte for byte).
6. **Preserve a copy of the image before using it.** That keeps the damaged
   frame available for analysis, and keeps the decision reversible.
7. **It does not mask other corruption.** Damaged META still fails the mount
   with `EIO`, and damaged DATA still fails reads (tested).
8. **After a power loss** a refusal does not mean the override is safe. The
   refused frame may hold an operation whose loss matters, and the override
   cannot tell which.

## Snapshot validation and limits

Every field of a loaded snapshot is range-checked before it sizes an
allocation, is narrowed or is used as an index. The namespace is then
validated before use: canonical unique paths, the root directory with inode
1, every parent present and a directory, unique inodes below the counter,
only files and directories, directories without data, and extents unique and
within the file size. The META chain must strictly decrease, which rules out
cycles. Extent block addresses are checked when read.

The same limits are enforced when state is **created**, so a published
snapshot always reloads:

* paths at most 4,095 bytes at create and at rename, including every
  renamed descendant (libfuse builds full paths without a `PATH_MAX` limit);
* inode exhaustion returns `ENOSPC`;
* times before 1970 (negative seconds) are refused by `utimens` with
  `EINVAL`, and the encoder refuses any unrepresentable value. This is a
  limitation of the format-1 representation, not of Unix timestamps. Commit `05708c3`
  accepted such a time and published a snapshot that its own decoder
  rejected, so the image could no longer be mounted (`t_pre_epoch_utime`
  reproduces this against a `05708c3` build).

Tested in `limits_test`, in 27 malformed-snapshot cases, and in
`tests/format_test.c` (golden vectors, every truncation, field boundaries,
reserved flags, maximum sizes, unsupported versions).

## Recovery complexity

**Notation:**

| Symbol | Meaning |
|---|---|
| G | trailing bytes after the newest valid frame |
| H | total image size (history) |
| B | maximum frame size, 65,576 bytes |
| W | maximum scan window, 262,144 bytes (W ≥ 2B) |
| K | complete-frame candidates examined (K ≤ (G + B)/8 per pass) |
| M | META pages of the live snapshot |
| S | serialized snapshot bytes (S ≤ M · 65,496) |
| P | payload per META page (65,496) |
| n | live nodes |
| E = Σ eᵢ | live extents (eᵢ: extents of file i) |
| L | maximum path length, at most 4,095 |

The bounds below are derived from `scan_tail`, `find_last`, `snapshot_load` and
`snapshot_validate`, and are inspected rather than proven. B, W and L are
fixed by the format; O(·) treats them as constants only where stated.

| Phase | Read calls | Bytes read | CPU | Auxiliary memory |
|---|---|---|---|---|
| Clean-tail discovery | 3 (one ≤ 4 KiB window, frame header, frame rest) | ≤ 4,096 + B | O(B): one payload checksum | W + 2B (fixed buffers) |
| Garbage-tail scan, per pass | O(log W + G/(W − B)): windows grow to W, and are re-centred at most once per W − B scanned bytes when a candidate's header lies below the window | ≤ (G + B) · W/(W − B) + W ≈ 1.34(G + B) + W | O(G/8) trailer checks | same |
| Candidate identification | 0 extra | 0 | O(1) per position (magic, length, alignment, from the window) | none |
| Header validation | 0 extra | 0 | one checksum over 44 bytes per candidate: O(K) | none |
| Full candidate verification | 2 per verified candidate | Σ sizes ≤ G + B: only header-valid, non-overlapping candidates are verified (overlaps are classified as corrupt unread) | O(G + B) checksum bytes in total | none |
| Second pass (only when header-damaged candidates exist) | as one pass | as one pass | trailer checks and header checksums only | none |
| **Discovery total** | O(log W + (G + B)/(W − B) + V), where V is the number of verified candidates | ≤ 2 × 1.34(G + B) + 2W + (G + B) | **O(G + B)** for the fixed format | O(W + B) |
| Committed-root lookup | 2 block reads | ≤ 2B | O(B) | O(B) |
| META chain | M block reads | ≤ M · B | O(S) checksums and copies | stream ≤ 2S |
| Deserialization | 0 | 0 | O(S) | nodes, paths and extents: O(S) |
| Path validation and sorting | 0 | 0 | O(Σ path lengths) + O(n log n) comparisons of up to L bytes = O(L · n log n) | O(n) pointers |
| Parent lookup | 0 | 0 | n × (copy O(L) + binary search O(L log n)) = O(L · n log n) | O(L) transient |
| Inode uniqueness | 0 | 0 | O(n log n) | O(n) |
| Extent order and checks | 0 | 0 | O(E) for sorted arrays (all snapshots written since `d52e64e`); Σ eᵢ log eᵢ ≤ E log E for unsorted snapshots from earlier revisions | in place |
| **Mount total** | | | **O(G + B + S + E + L · n log n)** (E log E for unsorted snapshots from earlier revisions), independent of H | O(W + B + S + n) |

Mount time is never constant. Discovery is history-independent and, for a
clean tail, bounded by the format constants. Every other phase grows with the
live metadata.

**Adversarial verification costs.** Damaged-header candidates cost a 44-byte
checksum each and never a payload read. Header-valid candidates (genuine
frames, or frames forged by someone who knows the per-image salt) are fully
verified only while they do not overlap one already examined. Without that
rule, K overlapping forgeries could force K × B bytes of checksum work; with
it, verified bytes stay below G + B. This is tested in
`overlapping-forgeries`: 1,500 forged 64 KiB frames, of which 2 are verified
in full.

The rule does not trade correctness for the bound. A candidate can be
overlapped only after a header-valid candidate has failed verification and
corruption has been recorded, so the strict mount refuses in every case
where the rule applies. A valid newest frame overlapped by a damaged
candidate therefore yields a refused mount, never a silent older state.
A merely malformed overlapping candidate does not affect the scan at all.
Both are tested in `overlap-never-hides-newest`.

### Measurements

Run with `make diag-recovery` (`bench/recovery_diag.c`). The raw results are
in `bench/results/recovery_diag_aarch64.json`.

* **Method.** Each image is built in process. Each row reports the median
  and maximum of seven mounts, separately for discovery
  (`strand_open`), root lookup and reconstruction. Counts come from the
  device's counters.
* **Environment.** arm64 Linux in Docker Desktop (linuxkit kernel), gcc 12.2
  `-O2`, **warm page cache**.
* **Caveat.** These are diagnostics of how cost scales, not hardware
  performance figures.

**Trailing garbage G** (live state: 100 files; discovery µs, median; reads /
bytes read):

| G | random | adversarial (header-damaged candidate every 16 B) | forged (overlapping valid-header candidates) |
|---|---|---|---|
| 0 | 10.5 µs; 3 / 4,176 B | — | — |
| 64 KiB | 54.7; 7 / 127 KB | 783; 6 / 285 KB; 8,189 candidates | — |
| 1 MiB | 653; 12 / 1.13 MB | 12,301; 12 / 2.11 MB; 131,069 | 3,479; 23 / 1.58 MB; 9 verified, 12,792 overlaps |
| 8 MiB | 4,963; 40 / 8.47 MB | 98,828; 68 / 16.8 MB; 1,048,573 | 27,689; 163 / 12.6 MB; 65 verified |
| 32 MiB | 21,053; 136 / 33.6 MB | 399,945; 261 / 67.2 MB; 4,194,301 | 113,171; 648 / 50.7 MB; 259 verified, 412,542 overlaps |

All three grow linearly:

* random about 0.65 ms per MiB;
* adversarial about 12.5 ms per MiB (two passes; about 2G bytes read);
* forged about 3.5 ms per MiB (one full verification per 129 KB block;
  about 1.5G bytes read).

**History H, identical live state:** 0, 1,000, 5,000 and 20,000 operations
give images of 77 KB, 11.8 MB, 58.7 MB and 234 MB. Discovery stays at
3 reads and 4,176 bytes (5.0–6.5 µs median), and root lookup at 2 reads
(2.2 µs).

**Live metadata:**

| files n (one extent each) | META pages | reconstruction µs |
|---|---|---|
| 10 | 1 | 7.7 |
| 100 | 1 | 54.3 |
| 1,000 | 2 | 551 |
| 10,000 | 17 | 5,828 |
| 50,000 | 83 | 31,136 |

| extents E (one sparse file) | META pages | reconstruction µs |
|---|---|---|
| 1,000 | 1 | 105 |
| 10,000 | 3 | 1,049 |
| 100,000 | 25 | 13,013 |

The ×5 step from 10,000 to 50,000 files costs ×5.3, and the ×10 step from
10,000 to 100,000 extents costs ×12.4. Both are consistent with the n log n
and E log E sorting terms.

**Pathological cases that remain:**

* G is unbounded: persistent failures and failed appends keep adding up to
  about 2 MiB each.
* Crafted tails cost about 12.5 ms per MiB.
* A file of pure garbage after the superblock is scanned in full.
* Very long paths multiply the n log n validation term by L.
* No scan limit is imposed, since one could silently discard valid state.

## Engineering invariants

| # | Invariant | Inspection | Tested by |
|---|---|---|---|
| 1 | Published snapshots never reference incompletely written blocks | the COMMIT is appended only after every DATA/META append succeeded; appends are atomic under process crashes | 18 crash boundaries; crash campaigns |
| 2 | Definite pre-publication failures leave the authoritative root unchanged | `committed` changes only after the COMMIT append; the candidate is discarded | `persistent_failure_test` (24 cases); `partial`/`enospc` modes; `t_persistent_eio`, `t_transient_eio`, `t_enospc` |
| 3 | Publication is distinct from durability | separate points in `publish()`; post-publication failure adopts the new state and returns `EIO` | `sync_semantics_test`, `handle_reference_test`, `t_sync_failures`, `t_create_sync_failure` |
| 4 | Recovery never treats an unpublished staged snapshot as committed | staged blocks carry the old root | boundary tests at META stages |
| 5 | Later transactions use the correct root, or are refused | the root advances only at publication; degraded mode when unknown | persistent and ambiguous tests (later operations, then remount equality); `EROFS` checks |
| 6 | A retry cannot duplicate a publication | retries only after definite failures; byte-exact read-back reports a landed frame as success once | `lie` (appends = n, reconciled = 1); `foreign` → poison |
| 7 | No indefinite software retry loop | bounded loop in `store_append` | fault rate 1 → exactly 32 attempts; `t_persistent_eio` within its deadline |
| 8 | Untrusted image contents are validated before use | device header and length checks; snapshot field checks before allocation; semantic validation; limits enforced at creation too | 27 malformed snapshots, 3,000 mutated images, forged frames, superblock cases, reachable corruption; under ASan and UBSan |
| 9 | Detectable committed-state corruption is not silently ignored | tail classification, the overlap rule, checksummed reads, read-or-fail for damaged DATA | `corruption-policy`, `overlapping-forgeries`, `reachable_corruption_test`, `t_corrupt_tail_refused`, `t_reachable_corruption`; ambiguous cases 8–9 remain |
| 10 | Handles and references stay consistent across failures | the reference is taken only after publication; `release` works in degraded mode | `handle_reference_test`, `t_create_sync_failure`, `t_open_after_unlink` |
| 11 | Semantics hold across mount, failure and recovery | — | 26 integration tests (plain, ASan, UBSan, with cache, with cache under ASan); 100-round campaigns per seed (101, 202, 303, ASan 404) per architecture, with and without the cache |

## Regression workflow

All targets need Linux; from macOS use `make docker-check`. `make help` lists
the targets.

| Command | What it runs |
|---|---|
| `make WERROR=1 all test` | Debug build with `-Werror`; device tests (14 groups), filesystem tests (11 sections, run uncached and with a 16 MiB DATA cache), format tests (7 sections), extent tests (5 sections) and cache tests (9 sections) |
| `make test-release` | The same tests built with `-DNDEBUG`, in `build/release` |
| `make test-asan` / `make test-ubsan` | Unit tests under AddressSanitizer (with LeakSanitizer) / UndefinedBehaviorSanitizer |
| `make integration` | 26 real-kernel FUSE tests (`integration-cache`, `integration-cache-asan` and `crash-campaign-cache` repeat them with `--cache-mib 16`) |
| `make integration-asan` / `integration-ubsan` | The same against an instrumented daemon; a sanitizer report or exit status 86/87 fails the test |
| `make crash-campaign SEEDS="..." ROUNDS=100` | Seeded, model-based randomized crash campaign through FUSE |
| `make diag-recovery` | Recovery-cost diagnostics |
| `tests/interop.sh` | Cross-architecture (arm64 ⇄ amd64) and baseline (`05708c3`) image interoperability, snapshot digests, the baseline encoder against the golden vector (Docker) |
| `tests/image_test.py --old A --new B roundtrip` | Image interoperability between two binaries (e.g. a `05708c3` build and this tree): A creates, B checks and extends, A checks |
| `make check` / `make check-fuse` | All unit-level / all FUSE-level targets above |
| `make docker-check [PLATFORM=linux/amd64]` | `check` and `check-fuse` in a fresh container copy |

Each configuration builds in its own directory, and a flags stamp forces a
rebuild when compiler flags change.

* Unit tests run under a 900-second kill timeout.
* The integration harness enforces mount, unmount and per-test deadlines,
  with a watchdog that kills the daemon to unblock stuck system calls.
* When `/dev/fuse` is unavailable, the harness exits with status 2
  (**BLOCKED**) and reports nothing as passed.
* Sanitizer runs halt on the first finding with distinct exit codes, and
  crash-injection SIGKILLs are distinguished from sanitizer exits.

## DATA cache and integrity

The optional DATA cache (`--cache-mib`, off by default;
[performance.md](performance.md#data-cache)) changes one observable
behavior and nothing else:

* **Damage after admission is not noticed by cache hits.** A cached block
  was verified once, when it was read from the device; later hits do not
  read or re-verify storage. If the image is damaged under a cached block,
  reads keep returning the verified bytes until the entry is evicted or the
  file system is remounted, and then fail with `EIO` as they would have
  without the cache (`tests/cache_test.c`).
* Damage present before a block is first read is detected exactly as
  without the cache, on every read; failed reads are never cached.
* The cache never holds META or COMMIT blocks and takes no part in
  recovery, publication, durability or the authoritative root. Poisoning
  and degraded mode drop it. Closing or remounting discards it.

The uncached mode remains the strict baseline. The cached configuration is
regression-tested with the same suites: `fs_test` with
`STRATUMFS_TEST_CACHE_MIB=16`, `make integration-cache`,
`integration-cache-asan` and `crash-campaign-cache`.

## Known limitations

* Ambiguous tail damage (cases 8–9) still rolls back silently.
* Physical power loss is untested. `--sync` and `fsync(2)` are only as good
  as the host's `fsync`.
* `close(2)` gives no durability, and without `--sync` neither does a
  successful write callback; applications need `fsync(2)`.
* Degraded mode requires a remount, and reads after degradation serve the
  last state known to be published.
* Host-error handling is exercised only by simulation.
* G is unbounded.
* CRC-32 is not authentication.
* With `--cache-mib`, storage damage after a block was cached is not
  detected until the entry is evicted or the image is remounted.
