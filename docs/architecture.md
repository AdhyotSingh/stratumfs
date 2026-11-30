# StratumFS architecture

How the source is organized, who owns what, and where each guarantee is
implemented. The on-disk format is in [format.md](format.md) and the
commit protocol in [design.md](design.md).

## Modules

| Module | Responsibility | Depends on |
|---|---|---|
| `device/strand.[ch]` | Append-only block device in a regular file: framing, checksums, newest-block discovery, append reconciliation, poisoning, fault injection. Knows nothing about the file system | — |
| `src/fs.h` | Shared types (`Header`, `Extent`, `Node`, `State`, `Txn`) and constants | strand.h |
| `src/format.[ch]` | The persistent encoding: little-endian fields, block headers and the format version, snapshot streams with field-level validation ([format.md](format.md)) | namespace (cleanup only: `state_dispose`) |
| `src/cache.[ch]` | Bounded LRU cache of verified DATA payloads, keyed by block offset; `--cache-mib` parsing ([performance.md](performance.md#data-cache)) | fs.h |
| `src/store.[ch]` | Typed block access to one open device (`Store`): append with the bounded retry budget, block reads with header checks, DATA reads (through the optional cache), sync. Reports poisoning and drops its cache then; never degrades anything | format, cache, strand |
| `src/extent.[ch]` | One file's chunk-index → DATA-block map: lookup, insert/replace, truncate. In memory only | fs.h |
| `src/namespace.[ch]` | Nodes and paths (lookup, parent checks, link counts, directory listing), file data (chunk reads, read-modify-write), and every namespace mutation applied to a transaction's candidate state | store, extent |
| `src/snapshot.[ch]` | META page chains, recovery of the committed state from the device (`snapshot_read_stream`), decoding through `format` plus semantic validation | format, store, namespace, extent |
| `src/transaction.[ch]` | The file system instance: the live state, the authoritative root, transaction begin/finish, **publication**, `--sync` barriers, degraded mode, application `fsync`, mount/format/unmount | store, namespace, snapshot |
| `src/fuse_ops.[ch]` | Kernel-facing callbacks: argument checks, one transaction per mutating request, errno results | namespace, transaction |
| `src/main.c` | Command line, startup diagnostics, FUSE startup and shutdown | fuse_ops, transaction, store, cache, format (constant), strand |
| `src/testing.h` | The only test-specific hook (`fs_test_publish_live`) | transaction |

```mermaid
flowchart TD
    app["Application"] -->|"system calls"| vfs["Linux VFS + FUSE kernel module"]
    vfs -->|"FUSE requests, one at a time (-s)"| fuse_ops
    subgraph daemon["stratumfs daemon (src/)"]
        main["main<br/>command line, startup"] -->|"registers callbacks"| fuse_ops["fuse_ops<br/>kernel-facing callbacks"]
        main -->|"open, recover, close"| transaction
        main -->|"discarded-tail warning"| store
        main -->|"parse --cache-mib"| cache
        main -.->|"version constant"| format
        fuse_ops -->|"txn_begin / txn_finish, fs_sync"| transaction["transaction<br/>owns live state, committed root,<br/>degraded mode; sole publisher"]
        fuse_ops -->|"lookups, reads, mutations of the candidate"| namespace["namespace<br/>nodes, paths, file data"]
        transaction -->|"encode, write META pages, load"| snapshot["snapshot<br/>META chains, recovery, validation"]
        transaction -->|"copy, collect"| namespace
        transaction -->|"COMMIT append, fsync, drop cache"| store
        snapshot -->|"byte codec"| format["format<br/>little-endian encoding, version"]
        snapshot -->|"META reads and appends"| store
        snapshot -->|"path checks, state_dispose"| namespace
        snapshot -->|"order check"| extent
        namespace -->|"chunk map"| extent["extent<br/>sorted index, binary search"]
        namespace -->|"DATA reads and appends"| store["store<br/>typed block I/O, retry budget"]
        store -->|"block headers"| format
        store -.->|"optional, off by default"| cache["cache<br/>verified DATA payloads, LRU"]
        format -.->|"state_dispose on a failed decode"| namespace
    end
    store -->|"append, read, sync"| strand["device/strand<br/>append-only frames"]
    main -->|"fault settings from the environment"| strand
    strand --> img[("image file")]
```

Solid arrows inside the daemon are direct function calls, as resolved from
the symbols of the compiled modules. Dotted arrows are the optional cache, a
compile-time constant (`main` prints `FMT_VERSION`), and one cleanup call.
`fuse_ops` does not call `store`: it passes the `Store` it obtains from
`transaction` to `ns_read`.

**The module graph is not acyclic.** Ordinary execution is layered, but when
`fmt_decode_snapshot` (format) rejects a stream part-way, it frees the
partially built state with `state_dispose` (namespace). Since namespace calls
store and store calls format, this closes the loop `format → namespace →
store → format`. `state_dispose` only frees memory, and it is the only
function format calls in namespace, so the loop is never followed at run
time.

The only module that changes the live state, the authoritative root or
degraded mode is `transaction`; lower modules receive what they need as
arguments.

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

The same lifecycle as a decision diagram, including both failure classes:
failures **before** the COMMIT append leave the previous root authoritative;
a failure **after** it (the `--sync` durability confirmation) cannot
unpublish anything.

```mermaid
flowchart TD
    req["mutating FUSE request"] --> deg{"degraded or<br/>device poisoned?"}
    deg -->|"yes"| erofs["return EROFS<br/>nothing appended"]
    deg -->|"no"| copy["txn_begin: copy live state into a private candidate;<br/>record root = committed"]
    copy --> mut["namespace mutation on the candidate;<br/>new DATA blocks appended, each recording root"]
    mut --> ok1{"failed?"}
    ok1 -->|"yes"| discard["discard candidate; root and live state unchanged;<br/>degrade only if the device is now poisoned;<br/>return the error"]
    ok1 -->|"no"| meta["encode snapshot; append META pages, last page first"]
    meta --> ok2{"failed?"}
    ok2 -->|"yes"| discard
    ok2 -->|"no"| bar{"--sync?"}
    bar -->|"yes"| fs1["fsync barrier"]
    fs1 -->|"fails"| deg1["degrade; return EIO;<br/>nothing published"]
    fs1 -->|"ok"| commit
    bar -->|"no"| commit["append COMMIT naming the first META page"]
    commit -->|"fails"| discard
    commit -->|"succeeds"| pub["PUBLICATION POINT<br/>committed = COMMIT offset; candidate becomes live;<br/>never rolled back"]
    pub --> dur{"--sync?"}
    dur -->|"no"| done["return success<br/>(published, durable only after fsync)"]
    dur -->|"yes"| fs2["fsync: durability confirmation"]
    fs2 -->|"ok"| done2["return success (fsync succeeded)"]
    fs2 -->|"fails"| deg2["degrade; return EIO;<br/>the new state stays published"]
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

## Recovery (mount)

Mounting reads the newest block and the snapshot it names; it never walks
older snapshots or history. Costs: [reliability.md](reliability.md#recovery-complexity).

```mermaid
flowchart TD
    open["strand_open: check the superblock"] --> scan["scan backward from the end of the file:<br/>trailers locate complete-frame candidates"]
    scan --> cls{"newest candidate"}
    cls -->|"none: empty device"| fmt["format: root directory, first COMMIT"]
    cls -->|"complete but corrupt"| refuse1["refuse: ENOTRECOVERABLE<br/>(--discard-corrupt-tail: open the newest intact<br/>block before the damage, data-losing)"]
    cls -->|"valid"| newest["read the newest block"]
    refuse1 -.->|"override"| newest
    newest --> ver{"StratumFS format 1?"}
    ver -->|"other version"| refuse2["refuse: ENOTSUP; image unchanged"]
    ver -->|"not StratumFS"| refuse3["refuse: EIO"]
    ver -->|"yes"| root{"block type"}
    root -->|"COMMIT"| r1["root = this block"]
    root -->|"DATA or META"| r2["root = its recorded root field"]
    r2 -->|"NONE: no commit ever completed"| fmt
    r1 --> chain["read that COMMIT and its META chain<br/>(offsets strictly decreasing)"]
    r2 --> chain
    chain --> decode["decode fields; validate the namespace and extents"]
    decode -->|"invalid or damaged"| refuse3
    decode -->|"valid"| mounted["mounted: live state and authoritative root"]
```

## DATA read path

```mermaid
flowchart TD
    rd["read(offset, size)"] --> clamp["clamp to EOF; split into 65,496-byte chunks"]
    clamp --> find["extent_find: binary search of the sorted extent array"]
    find -->|"no extent: hole"| zeros["zeros, no I/O"]
    find -->|"extent found"| en{"DATA cache enabled?<br/>(off by default)"}
    en -->|"yes"| get{"cache_get(block offset)"}
    get -->|"hit"| copy1["copy cached payload<br/>no device read, no re-verification"]
    get -->|"miss"| dev
    en -->|"no"| dev["strand_read: frame checksums"]
    dev --> chk{"format-1 DATA header,<br/>exactly one chunk?"}
    chk -->|"no, or read failed"| eio["EIO for the whole request; never cached"]
    chk -->|"yes"| adm{"cache enabled?"}
    adm -->|"yes"| put["cache_put: admit a copy<br/>(allocation failure only skips caching)"]
    adm -->|"no"| copy2["copy payload"]
    put --> copy2
```

`fs_read` → `ns_read` (EOF clamp, chunk loop) → `ns_chunk` → `extent_find`
→ `store_read_data`. A request that needs a damaged chunk fails as a whole
with `EIO`. Writes use the same path to read a partially covered chunk
(read-modify-write); the new block they append is not admitted to the cache
until it is read. A cache hit is served without device I/O and without
re-verification ([reliability.md](reliability.md#data-cache-and-integrity)).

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
