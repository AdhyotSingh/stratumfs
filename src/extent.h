/*
 * extent.h - a file's map from logical chunk index to DATA block.
 *
 * Each Extent maps exactly one chunk (PAYLOAD bytes at index * PAYLOAD);
 * chunks without an extent are holes. INVARIANT: n->ext is sorted by
 * strictly increasing index, so it has no duplicates; lookups are binary
 * searches (costs in extent.c). The functions here only manipulate the
 * in-memory array of one Node; they do no I/O.
 */
#ifndef STRATUMFS_EXTENT_H
#define STRATUMFS_EXTENT_H

#include "fs.h"

/* The extent for chunk `index`, or NULL for a hole. */
Extent *extent_find(const Node *n, uint64_t index);
/* Map chunk `index` to `address`, replacing an existing mapping. 0 or
 * -ENOMEM (the node is then unchanged). */
int extent_set(Node *n, uint64_t index, uint64_t address);
/* Remove every extent whose index is >= chunks. */
void extent_truncate(Node *n, uint64_t chunks);
/* Nonzero if the array satisfies the invariant. O(E). */
int extent_sorted(const Node *n);

/* Extent-key comparisons made by lookups since the process started
 * (diagnostics; never affects behavior). */
uint64_t extent_probes(void);

#endif
