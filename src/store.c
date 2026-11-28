/* store.c - typed block access to one strand device (see store.h). */
#include "fs.h"
#include "store.h"
#include "format.h"
#include <errno.h>
#include <string.h>

int store_open(Store *st, const char *path, const strand_faults_t *faults, unsigned flags)
{
    memset(st, 0, sizeof *st);
    st->dev = strand_open(path, faults, flags);
    return st->dev ? 0 : -errno;
}

int store_close(Store *st)
{
    store_disable_cache(st);
    if (!st->dev) return 0;
    int r = strand_close(st->dev) ? -errno : 0;
    memset(st, 0, sizeof *st);
    return r;
}

int store_is_open(const Store *st) { return st->dev != NULL; }

int store_append(Store *st, uint64_t type, uint64_t root, uint64_t next,
                 const void *payload, size_t size, uint64_t *address)
{
    unsigned char buf[STRAND_MAX_BLOCK_SIZE];
    Header h = {0, type, root, next, size};
    if (size > PAYLOAD) return -EINVAL;
    fmt_encode_header(buf, &h); if (size) memcpy(buf + HEADER_SIZE, payload, size);
    for (unsigned attempt = 1;; attempt++) {
        ssize_t off = strand_append(st->dev, buf, HEADER_SIZE + size);
        if (off >= 0) { *address = (uint64_t)off; return 0; }
        int e = errno;
        /* The outcome is unknown; the caller must not build on it, and
         * nothing read from this instance is served from memory any more. */
        if (strand_poisoned(st->dev)) { store_disable_cache(st); return -EIO; }
        /* EIO is definite and transient; everything else is permanent. */
        if (e != EIO || attempt >= WRITE_ATTEMPTS) return -e;
    }
}

int store_read(Store *st, uint64_t off, unsigned char *buf, Header *h)
{
    ssize_t size = strand_read(st->dev, off, buf, STRAND_MAX_BLOCK_SIZE);
    if (size < HEADER_SIZE) return -EIO;
    unsigned char version;
    int r = fmt_decode_header(buf, h, &version);
    if (r) return r;
    if (h->used != (uint64_t)size - HEADER_SIZE || h->used > PAYLOAD) return -EIO;
    return 0;
}

int store_read_data(Store *st, uint64_t off, unsigned char *out)
{
    if (st->cache) {
        const unsigned char *p = cache_get(st->cache, off);
        if (p) { memcpy(out, p, PAYLOAD); return 0; }
    }
    unsigned char buf[STRAND_MAX_BLOCK_SIZE]; Header h;
    int r = store_read(st, off, buf, &h);
    if (r || h.type != DATA || h.used != PAYLOAD) return -EIO;
    memcpy(out, buf + HEADER_SIZE, PAYLOAD);
    /* Admission: the frame passed the device checksum and the header says
     * DATA of one whole chunk. A failed admission only skips caching. */
    if (st->cache) (void)cache_put(st->cache, off, out);
    return 0;
}

int store_enable_cache(Store *st, uint64_t bytes)
{
    store_disable_cache(st);
    if (!bytes) return 0;
    st->cache = cache_create(bytes);
    return st->cache ? 0 : -ENOMEM;
}

void store_disable_cache(Store *st)
{
    cache_destroy(st->cache);
    st->cache = NULL;
}

int store_cache_stats(const Store *st, cache_stats_t *out)
{
    if (!st->cache) return 0;
    cache_stats(st->cache, out);
    return 1;
}

int store_last(Store *st, uint64_t *off)
{
    ssize_t last = strand_last(st->dev);
    if (last < 0) return -errno;
    *off = (uint64_t)last;
    return 0;
}

int store_sync(Store *st) { return strand_sync(st->dev) ? -EIO : 0; }
int store_poisoned(const Store *st) { return st->dev && strand_poisoned(st->dev); }
uint64_t store_discarded_tail(const Store *st) { return strand_discarded_tail(st->dev); }
void store_stats(const Store *st, strand_stats_t *out) { strand_get_stats(st->dev, out); }
strand_t *store_device(Store *st) { return st->dev; }
