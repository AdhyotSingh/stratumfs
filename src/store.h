/*
 * store.h - typed block access to one open strand device.
 *
 * A Store owns its strand handle. It appends and reads StratumFS blocks
 * (header + payload), retries definite append failures within a fixed
 * budget, and reports, but never acts on, device poisoning: deciding what a
 * poisoned device means for the file system is the transaction layer's job.
 * It knows nothing about snapshots, namespaces or transactions.
 *
 * Optionally (store_enable_cache) a Store owns a bounded cache of verified
 * DATA payloads, keyed by block offset within this device instance. It is
 * created after open, dropped when the device is poisoned or the file
 * system degrades, and destroyed by store_close: no entry outlives the
 * device instance it was read from. See docs/performance.md#data-cache.
 */
#ifndef STRATUMFS_STORE_H
#define STRATUMFS_STORE_H

#include "fs.h"
#include "cache.h"

/* Attempts per block append, including the first. Only a definite EIO is
 * retried: the device guarantees that no block was created, so a retry
 * cannot duplicate a block. See docs/reliability.md#retry-policy. */
#define WRITE_ATTEMPTS 32

typedef struct Store {
    strand_t *dev;
    Cache *cache;                  /* NULL: no DATA cache */
} Store;

/* Open (creating if absent) the image. 0, or -errno from strand_open
 * (-ENOTRECOVERABLE: corrupt tail; see strand.h). */
int store_open(Store *st, const char *path, const strand_faults_t *faults, unsigned flags);
/* Sync and close. 0, or -errno; the store is released either way. A store
 * that is not open closes successfully. */
int store_close(Store *st);
int store_is_open(const Store *st);

/* Append one block of `type` whose header records committed root `root`
 * and link `next`. On success *address is its device offset. Errors:
 * -EIO (retry budget exhausted, or the device is now poisoned: see
 * store_poisoned), or another permanent -errno (e.g. -ENOSPC). */
int store_append(Store *st, uint64_t type, uint64_t root, uint64_t next,
                 const void *payload, size_t size, uint64_t *address);
/* Read the block at `off` into buf (STRAND_MAX_BLOCK_SIZE bytes) and decode
 * its header. -EIO for a missing, damaged or non-StratumFS block, -ENOTSUP
 * for a StratumFS block of another format version (format.h). */
int store_read(Store *st, uint64_t off, unsigned char *buf, Header *h);
/* Read the DATA block at `off` and copy its PAYLOAD bytes to out. -EIO
 * unless it is a valid DATA block of exactly PAYLOAD bytes. With a cache, a
 * hit is served from memory WITHOUT reading or re-verifying the device, and
 * a successfully verified block is admitted; failed reads never are. */
int store_read_data(Store *st, uint64_t off, unsigned char *out);
/* Offset of the newest block: 0, -ENOENT (empty device), or -errno. */
int store_last(Store *st, uint64_t *off);
/* fsync the device. 0 or -EIO. */
int store_sync(Store *st);
/* Nonzero once an append's outcome could not be determined. */
int store_poisoned(const Store *st);
/* Offset of the tail frame discarded by STRAND_DISCARD_CORRUPT_TAIL, or 0. */
uint64_t store_discarded_tail(const Store *st);
/* Device counters (strand_get_stats). */
void store_stats(const Store *st, strand_stats_t *out);
/* Attach a DATA cache of `bytes` payload capacity (none if 0). 0, or
 * -ENOMEM: the store then works without a cache. */
int store_enable_cache(Store *st, uint64_t bytes);
/* Drop the cache and stop caching for the rest of this instance. */
void store_disable_cache(Store *st);
/* Nonzero (and *out filled) if a cache is attached. */
int store_cache_stats(const Store *st, cache_stats_t *out);
/* The device, for tests that inject faults. */
strand_t *store_device(Store *st);

#endif
