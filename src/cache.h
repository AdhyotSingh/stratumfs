/*
 * cache.h - a bounded LRU cache of verified, immutable DATA payloads.
 *
 * One Cache belongs to one open Store (one device instance) and is keyed by
 * the DATA block's device offset, which names exactly one immutable block
 * for the lifetime of that instance: appends never reuse an offset. The
 * cache never sees META or COMMIT blocks and plays no part in publication.
 *
 * Capacity counts cached payload bytes: at most floor(capacity / PAYLOAD)
 * entries. Entry headers, the hash table and allocator overhead come on top
 * (cache_stats_t.overhead_bytes). Entries are allocated on admission, so an
 * unused capacity costs nothing. Single-threaded, like the rest of the file
 * system.
 */
#ifndef STRATUMFS_CACHE_H
#define STRATUMFS_CACHE_H

#include "fs.h"

#define CACHE_MAX_MIB 65536u               /* largest --cache-mib value */

typedef struct Cache Cache;

typedef struct {
    uint64_t capacity;     /* payload bytes allowed */
    uint64_t max_entries;  /* floor(capacity / PAYLOAD) */
    uint64_t lookups;      /* cache_get calls */
    uint64_t hits;         /* lookups that returned a payload: each one is a
                              device read (two pread calls and a checksum of
                              the frame) that was not issued */
    uint64_t misses;       /* lookups that found nothing */
    uint64_t admissions;   /* payloads inserted */
    uint64_t evictions;    /* least recently used entries dropped for room */
    uint64_t bypasses;     /* admissions skipped: no room for even one
                              entry, or an allocation failed */
    uint64_t entries, bytes, peak_bytes;   /* current / peak payload bytes */
    uint64_t overhead_bytes;               /* entry headers + hash table */
} cache_stats_t;

/* A cache of `capacity` payload bytes, or NULL (errno ENOMEM). */
Cache *cache_create(uint64_t capacity);
void cache_destroy(Cache *c);
/* The cached payload (PAYLOAD bytes) of the block at `key`, now most
 * recently used, or NULL. The pointer is valid until the next call that
 * admits, clears or destroys. */
const unsigned char *cache_get(Cache *c, uint64_t key);
/* Admit a copy of a verified payload. Evicts the least recently used
 * entries as needed. 0, or -ENOMEM/-ENOSPC when skipped (counted as a
 * bypass; never an error for the caller's read). */
int cache_put(Cache *c, uint64_t key, const unsigned char *payload);
void cache_stats(const Cache *c, cache_stats_t *out);

/* Parse a --cache-mib value: decimal digits only, 0 ... CACHE_MAX_MIB.
 * 0 or -EINVAL (sign, units, other characters, empty, overflow, too big). */
int cache_parse_mib(const char *s, uint64_t *mib);

/* Test hook: make the next n allocations of this cache fail. */
void cache_test_fail_allocations(Cache *c, unsigned n);

#endif
