# StratumFS architecture

How the source is organized, who owns what, and where each guarantee is
implemented. The on-disk format is in [format.md](format.md) and the
commit protocol in [design.md](design.md).

## Modules

| Module | Responsibility | Depends on |
|---|---|---|
| `device/strand.[ch]` | Append-only block device in a regular file: framing, checksums, newest-block discovery, append reconciliation, poisoning, fault injection. Knows nothing about the file system | — |
| `src/fs.h` | Shared types (`Header`, `Extent`, `Node`, `State`, `Txn`) and constants | strand.h |
| `src/format.[ch]` | The persistent encoding: little-endian fields, block headers and the format version, snapshot streams with field-level validation ([format.md](format.md)) | fs.h |
| `src/cache.[ch]` | Bounded LRU cache of verified DATA payloads, keyed by block offset; `--cache-mib` parsing ([performance.md](performance.md#data-cache)) | fs.h |
| `src/store.[ch]` | Typed block access to one open device (`Store`): append with the bounded retry budget, block reads with header checks, DATA reads (through the optional cache), sync. Reports poisoning and drops its cache then; never degrades anything | format, cache, strand |
| `src/extent.[ch]` | One file's chunk-index → DATA-block map: lookup, insert/replace, truncate. In memory only | fs.h |
| `src/namespace.[ch]` | Nodes and paths (lookup, parent checks, link counts, directory listing), file data (chunk reads, read-modify-write), and every namespace mutation applied to a transaction's candidate state | store, extent |
| `src/snapshot.[ch]` | META page chains, recovery of the committed state from the device (`snapshot_read_stream`), decoding through `format` plus semantic validation | format, store, namespace |
| `src/transaction.[ch]` | The file system instance: the live state, the authoritative root, transaction begin/finish, **publication**, `--sync` barriers, degraded mode, application `fsync`, mount/format/unmount | store, namespace, snapshot |
| `src/fuse_ops.[ch]` | Kernel-facing callbacks: argument checks, one transaction per mutating request, errno results | namespace, transaction |
| `src/main.c` | Command line, startup diagnostics, FUSE startup and shutdown | fuse_ops, transaction |
| `src/testing.h` | The only test-specific hook (`fs_test_publish_live`) | transaction |

```mermaid
flowchart TD
    main --> fuse_ops
    main --> transaction
    fuse_ops --> transaction
    fuse_ops --> namespace
    transaction --> snapshot
    transaction --> namespace
    transaction --> store
    snapshot --> namespace
    snapshot --> store
    snapshot --> format
    store --> format
    store --> cache
    namespace --> extent
    namespace --> store
    store --> strand[device/strand]
```

The graph is acyclic. The only module that changes the live state, the
authoritative root or degraded mode is `transaction`; lower modules receive
what they need as arguments.

## State and ownership

* **One instance per process.** `transaction.c` holds a single static
  instance: the `Store`, the live `State`, the authoritative root
  (`committed`), the `--sync` flag, the pending durability error and the
  degraded flag. Other modules reach it only through `fs_live()`,
  `fs_store()`, `fs_committed()` and `fs_degraded()` (read access), and
  through the transaction functions (changes).
* **A `State` owns its `Node` list; a `Node` owns its path and extent
  array.** `state_copy` deep-copies, `state_dispose` frees everything, and
  `state_collect` frees unlinked nodes that have no open references. No
  pointer into one `State` is ever stored in another.
* **Transactions own a private candidate.** `txn_begin` deep-copies the
  live state into `Txn.s`. On publication, `txn_finish` frees the old live
  state and moves the candidate into its place (ownership transfer, no
  copy). On failure it frees the candidate. Pointers to candidate nodes are
  therefore invalid after `txn_finish`; callers look nodes up again in the
  live state (as `make_node` does to take a reference).
* **File handles are inode numbers** (`fi->fh`), not pointers, so they
  survive the replacement of the live state. A handle's reference is the
  `opens` counter of the live node; it is copied into candidates and is
  never serialized. `release` changes only the live state and does no I/O,
  so it also works in degraded mode.
* **The `Store` owns the strand handle and its optional DATA cache.**
  `store_close` releases both; the cache is created by `fs_image_open`
  (after the device opened) and dropped by poisoning or `fs_degrade`, so no
  entry outlives its device instance or crosses images.

## Transaction lifecycle

```
fuse_ops callback
  ├─ argument checks (EINVAL, EFBIG, ENAMETOOLONG ...)
  ├─ txn_begin(&t)          EROFS if degraded; t.s = copy(live), t.root = committed
  ├─ ns_*(&t, ...)          mutate t.s; DATA blocks appended with root = t.root
  └─ txn_finish(&t, r)
       ├─ r != 0            discard t.s; degrade if the device is now poisoned
       └─ r == 0            collect; publish(t.s):
            encode snapshot → META pages (root = committed)
            [--sync] store_sync          failure: degrade, EIO, nothing published
            store_append(COMMIT)         ── PUBLICATION POINT ──
            committed = COMMIT offset
            [--sync] store_sync          ── DURABILITY CONFIRMATION POINT ──
                                         failure: degrade; the state stays
                                         published; the callback returns EIO
          live = t.s
```

`publish()` in `src/transaction.c` is the only code that appends a COMMIT
(apart from tests that forge images) and the only code that assigns
`committed` after mounting. Every staged block records the root its
transaction started from, which is the root that is still committed at
that moment, because only one transaction runs at a time (FUSE runs with
`-s`).

**Degraded mode** (which also drops the DATA cache) is entered by
`fs_degrade()`, from three places: a failed
`--sync` barrier or durability sync in `publish()`, a failed application
`fsync` in `fs_sync()`, and `txn_finish`/`txn_begin` finding the store
poisoned after a failed append. While degraded, `txn_begin` refuses every
mutation, and reads continue from the live state.

## Storage interface

`store.h` is the only interface to the device:

| Function | Contract |
|---|---|
| `store_append(type, root, next, payload, size, &addr)` | One block; at most 32 attempts, retrying only a definite `EIO`; returns `-EIO` once the device is poisoned |
| `store_read(off, buf, &hdr)` | Any StratumFS block; `-EIO` unless the frame verifies and the header is valid; `-ENOTSUP` for a block of another format version |
| `store_read_data(off, out)` | A DATA block of exactly one chunk |
| `store_last`, `store_sync`, `store_poisoned`, `store_stats` | Thin wrappers over the device |

## DATA read path

`fs_read` → `ns_read` (EOF clamp, chunk loop) → `ns_chunk` → `extent_find`
(binary search; hole: zeros, no I/O) → `store_read_data`:

1. with a cache: `cache_get(offset)`; a hit copies the payload and returns,
   without device I/O or verification;
2. `strand_read` (checksummed frame) → header checks (StratumFS block of
   format 1, type DATA, exactly one chunk); failure: `EIO`, nothing cached;
3. with a cache: `cache_put(offset, payload)` (failure only skips caching).

A request that needs a damaged chunk fails as a whole with `EIO`. Writes use
the same path to read a partially covered chunk (read-modify-write); the new
block they append is not admitted until it is read.

## Testing interfaces

The tests and diagnostics link the modules like the daemon does; no test
includes a `.c` file.

| Need | Interface |
|---|---|
| Mount, remount, unmount | `fs_image_open` + `fs_load`, or `fs_mount`; `fs_close` (also resets the root and degraded mode) |
| Operations | the FUSE callbacks in `fuse_ops.h`, called as libfuse calls them |
| Observe the instance | `fs_live()`, `fs_committed()`, `fs_degraded()`, `store_stats()` |
| Fault injection | `strand_set_faults(store_device(fs_store()), ...)` |
| Craft images | `store_append` with an explicit root, `stream_put` |
| Publish a directly edited live state | `fs_test_publish_live()` (`src/testing.h`) |

`tests/fs_test.c`, `bench/recovery_diag.c` and `bench/adapter_m3.c` use only
these. The daemon never calls `fs_test_publish_live`.
