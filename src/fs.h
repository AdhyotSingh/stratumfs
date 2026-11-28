/*
 * fs.h - types and constants shared by the StratumFS modules.
 *
 * Module layering (each depends only on those listed before it; see
 * docs/architecture.md):
 *
 *   format       the persistent little-endian encoding (docs/format.md)
 *   cache        bounded LRU cache of verified DATA payloads
 *   store        typed block access to the strand device
 *   extent       a file's sorted chunk-index -> DATA-block map
 *   namespace    nodes, paths, file data; mutations of a candidate state
 *   snapshot     metadata snapshot encoding, META pages, loading, validation
 *   transaction  the live state, the authoritative root, publication,
 *                durability barriers, degraded mode, mount/unmount
 *   fuse_ops     kernel-facing callbacks
 *   main         command line and FUSE startup
 *
 * Every .c file includes this header first.
 */
#ifndef STRATUMFS_FS_H
#define STRATUMFS_FS_H

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700          /* S_IFMT and the S_IF* file types */
#endif
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include "strand.h"

#define NONE UINT64_MAX            /* no block */
/* Block types (the header's type field). */
#define DATA 1
#define META 2
#define COMMIT 3
#define HEADER_SIZE 40             /* see docs/format.md */
#define PAYLOAD (STRAND_MAX_BLOCK_SIZE - HEADER_SIZE)
#define MAX_PATH 4095              /* bytes, without the NUL */

/* A decoded block header. */
typedef struct { uint64_t magic, type, root, next, used; } Header;

/* One allocated chunk of a file: logical chunk `index` (file offset
 * index * PAYLOAD) is stored in the DATA block at device offset `address`. */
typedef struct { uint64_t index, address; } Extent;

/* A file or directory. A Node is owned by exactly one State, which owns its
 * path and extent array; state_dispose frees all three. */
typedef struct Node {
    uint64_t ino, size;
    mode_t mode;
    struct timespec mtime, ctime;
    char *path;                    /* NULL: unlinked, kept while open */
    Extent *ext;                   /* see extent.h */
    size_t count;
    unsigned opens;                /* open file handles (never persisted) */
    struct Node *next;
} Node;

/* A complete namespace: the live published state, or a transaction's
 * private candidate copy of it. */
typedef struct { Node *nodes; uint64_t nextino; } State;

struct Store;

/* A transaction in progress: a private candidate state, and the committed
 * root it is built on. Every block staged for it records `root`. */
typedef struct {
    State s;
    struct Store *store;
    uint64_t root;
} Txn;

#endif
