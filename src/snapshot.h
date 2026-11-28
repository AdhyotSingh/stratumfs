/*
 * snapshot.h - the serialized metadata snapshot (docs/format.md).
 *
 * A snapshot is the complete namespace of one committed state, encoded as a
 * byte stream and stored as a chain of META pages that a COMMIT names. This
 * module encodes, writes, loads and validates snapshots. It never publishes
 * one: appending the COMMIT is the transaction layer's job.
 */
#ifndef STRATUMFS_SNAPSHOT_H
#define STRATUMFS_SNAPSHOT_H

#include "fs.h"
#include "store.h"

/* A growable byte buffer with a read position. */
typedef struct { unsigned char *p; size_t size, capacity, pos; } Stream;
int stream_put(Stream *b, const void *p, size_t size);   /* 0, -EFBIG, -ENOMEM */
void stream_free(Stream *b);

/* Encode every linked node of s. 0 or -errno; the stream is owned by the
 * caller (stream_free). */
int snapshot_encode(const State *s, Stream *out);
/* Append the stream as META pages, last page first, each recording root.
 * *first is the first page's offset. 0 or -errno from store_append. */
int snapshot_write_pages(Store *st, const Stream *b, uint64_t root, uint64_t *first);
/* Decode and validate a complete snapshot stream into *out (which must be
 * empty). 0, -EIO for any malformed or semantically invalid content, or
 * -ENOMEM. On failure *out is empty. */
int snapshot_decode(const unsigned char *p, size_t size, State *out);
/* Semantic validation of a decoded namespace (see docs/design.md). */
int snapshot_validate(State *s);

/* Recover the committed state of the device: find the authoritative root
 * (the newest block, or the COMMIT it names), read its META chain and
 * decode it. On success *root is that COMMIT's offset, or NONE (with an
 * empty *out) if the device holds no committed state. On failure *out is
 * empty and -EIO (inconsistent content) or another -errno is returned. */
int snapshot_load(Store *st, State *out, uint64_t *root);

#endif
