/* cache.c - bounded LRU cache of verified DATA payloads (see cache.h).
 *
 * Lookup: a chained hash table of power-of-two size, grown (doubled) while
 * the number of entries exceeds the number of buckets, so chains stay O(1)
 * on average. Replacement: a doubly linked list in recency order; the head
 * is the most recently used entry, the tail is evicted first. */
#include "fs.h"
#include "cache.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

typedef struct Entry {
    uint64_t key;
    struct Entry *chain;               /* next in the same bucket */
    struct Entry *newer, *older;       /* recency list */
    unsigned char data[];              /* PAYLOAD bytes */
} Entry;

struct Cache {
    cache_stats_t s;
    Entry **table;
    unsigned bits;                     /* table has 2^bits buckets */
    Entry *newest, *oldest;
    unsigned fail_allocs;              /* test hook */
};

static void *alloc(Cache *c, size_t n)
{
    if (c->fail_allocs) { c->fail_allocs--; return NULL; }
    return malloc(n);
}

static size_t bucket(const Cache *c, uint64_t key)
{
    return (size_t)((key * UINT64_C(0x9E3779B97F4A7C15)) >> (64 - c->bits));
}

static void overhead(Cache *c)
{
    c->s.overhead_bytes = c->s.entries * sizeof(Entry) + ((uint64_t)1 << c->bits) * sizeof(Entry *);
}

Cache *cache_create(uint64_t capacity)
{
    Cache *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->bits = 4;
    c->table = calloc((size_t)1 << c->bits, sizeof *c->table);
    if (!c->table) { free(c); return NULL; }
    c->s.capacity = capacity;
    c->s.max_entries = capacity / PAYLOAD;
    overhead(c);
    return c;
}

void cache_destroy(Cache *c)
{
    if (!c) return;
    for (Entry *e = c->newest, *next; e; e = next) { next = e->older; free(e); }
    free(c->table);
    free(c);
}

static void unlink_recency(Cache *c, Entry *e)
{
    if (e->newer) e->newer->older = e->older; else c->newest = e->older;
    if (e->older) e->older->newer = e->newer; else c->oldest = e->newer;
    e->newer = e->older = NULL;
}
static void push_newest(Cache *c, Entry *e)
{
    e->newer = NULL; e->older = c->newest;
    if (c->newest) c->newest->newer = e; else c->oldest = e;
    c->newest = e;
}

const unsigned char *cache_get(Cache *c, uint64_t key)
{
    c->s.lookups++;
    for (Entry *e = c->table[bucket(c, key)]; e; e = e->chain)
        if (e->key == key) {
            c->s.hits++;
            if (c->newest != e) { unlink_recency(c, e); push_newest(c, e); }
            return e->data;
        }
    c->s.misses++;
    return NULL;
}

static void evict_oldest(Cache *c)
{
    Entry *e = c->oldest;
    Entry **p = &c->table[bucket(c, e->key)];
    while (*p != e) p = &(*p)->chain;
    *p = e->chain;
    unlink_recency(c, e);
    free(e);
    c->s.entries--; c->s.bytes -= PAYLOAD; c->s.evictions++;
}

/* Double the table; on allocation failure keep the current one (longer
 * chains, still correct). */
static void grow(Cache *c)
{
    if (c->bits >= 30) return;
    size_t n = (size_t)1 << (c->bits + 1);
    Entry **t = alloc(c, n * sizeof *t);
    if (!t) return;
    memset(t, 0, n * sizeof *t);
    unsigned old_bits = c->bits;
    c->bits++;
    for (size_t i = 0; i < (size_t)1 << old_bits; i++)
        for (Entry *e = c->table[i], *next; e; e = next) {
            next = e->chain;
            size_t b = bucket(c, e->key);
            e->chain = t[b]; t[b] = e;
        }
    free(c->table);
    c->table = t;
}

int cache_put(Cache *c, uint64_t key, const unsigned char *payload)
{
    if (c->s.max_entries == 0) { c->s.bypasses++; return -ENOSPC; }
    for (Entry *e = c->table[bucket(c, key)]; e; e = e->chain)
        if (e->key == key) return 0;  /* immutable: already identical */
    /* Allocate before evicting, so a failure leaves the cache as it was. */
    Entry *e = alloc(c, sizeof *e + PAYLOAD);
    if (!e) { c->s.bypasses++; return -ENOMEM; }
    while (c->s.entries >= c->s.max_entries) evict_oldest(c);
    e->key = key;
    memcpy(e->data, payload, PAYLOAD);
    size_t b = bucket(c, key);
    e->chain = c->table[b]; c->table[b] = e;
    push_newest(c, e);
    c->s.entries++; c->s.bytes += PAYLOAD; c->s.admissions++;
    if (c->s.bytes > c->s.peak_bytes) c->s.peak_bytes = c->s.bytes;
    if (c->s.entries > ((uint64_t)1 << c->bits)) grow(c);
    overhead(c);
    return 0;
}

void cache_stats(const Cache *c, cache_stats_t *out) { *out = c->s; }

void cache_test_fail_allocations(Cache *c, unsigned n) { c->fail_allocs = n; }

int cache_parse_mib(const char *s, uint64_t *mib)
{
    uint64_t v = 0;
    if (!*s) return -EINVAL;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return -EINVAL;
        v = v * 10 + (uint64_t)(*s - '0');
        if (v > CACHE_MAX_MIB) return -EINVAL;   /* also stops any overflow */
    }
    *mib = v;
    return 0;
}
