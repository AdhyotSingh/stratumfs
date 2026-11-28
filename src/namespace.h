/*
 * namespace.h - files, directories and file data.
 *
 * Everything here operates on one State: the live state for lookups and
 * reads, or a transaction's private candidate (Txn) for mutations. Nothing
 * here publishes anything; a mutation that fails leaves a candidate that the
 * transaction layer discards.
 *
 * Ownership: a State owns its Node list; each Node owns its path and extent
 * array. state_dispose frees all of it. A Node with a NULL path is unlinked
 * and is kept only while it has open references (opens > 0).
 */
#ifndef STRATUMFS_NAMESPACE_H
#define STRATUMFS_NAMESPACE_H

#include "fs.h"
#include "store.h"

void state_dispose(State *s);
/* Deep copy (paths and extents included). 0 or -ENOMEM (out is empty). */
int state_copy(State *out, const State *in);
/* Free unlinked nodes without open references. */
void state_collect(State *s);

Node *ns_by_path(State *s, const char *path);
Node *ns_by_ino(State *s, uint64_t ino);
/* The node an open handle names (fh = inode, 0 for none), else by path. */
Node *ns_by_handle(State *s, const char *path, uint64_t fh);
/* Lookup that checks every ancestor: ENOENT, or ENOTDIR for /file/child. */
int ns_lookup(State *s, const char *path, Node **out);
/* The parent directory of path. EBUSY for "/", ENAMETOOLONG for a final
 * component over 255 bytes. */
int ns_parent(State *s, const char *path, Node **out);
/* Nonzero if path lies strictly below directory dir. */
int ns_below(const char *path, const char *dir);
int ns_has_children(State *s, Node *dir);
/* Link count: 2 + child directories for a directory, 1 or 0 for a file. */
unsigned ns_nlink(State *s, Node *n);
/* Call fn(arg, name) for each entry of directory `dir` (path `p`), in list
 * order, until fn returns nonzero. */
void ns_children(State *s, Node *dir, const char *p, int (*fn)(void *, const char *), void *arg);
/* Canonical absolute path: no empty, "." or ".." components, components of
 * 1..255 bytes. */
int ns_valid_path(const char *p);
/* Set mtime and ctime to now. */
void ns_stamp(Node *n);

/* File data. ns_chunk fills out (PAYLOAD bytes) with chunk `index`: zeros
 * for a hole, -EIO if its block cannot be read as DATA. ns_read returns the
 * number of bytes read (clamped at EOF and INT_MAX) or -errno; a request
 * that needs a damaged chunk fails as a whole. */
int ns_chunk(Store *st, const Node *n, uint64_t index, unsigned char *out);
int ns_read(Store *st, const Node *n, char *out, size_t size, uint64_t offset);

/* Mutations of t->s. Data appends record t->root. */
int ns_create(Txn *t, const char *path, mode_t mode, uint64_t *ino);
int ns_write(Txn *t, Node *n, const char *data, size_t size, uint64_t offset);
int ns_truncate(Txn *t, Node *n, uint64_t size);
int ns_remove(Txn *t, const char *path, int directory);
/* Returns 1 (and changes nothing) when renaming a path onto itself. */
int ns_rename(Txn *t, const char *from, const char *to, unsigned flags);
void ns_utimens(Node *n, const struct timespec tv[2]);

#endif
