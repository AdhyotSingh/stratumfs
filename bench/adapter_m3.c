/* fsbench adapter for the modular Milestone 3 implementation (src/). */
#include "fs.h"
#include "adapter.h"
#include "extent.h"
#include "fuse_ops.h"
#include "namespace.h"
#include "store.h"
#include "testing.h"
#include "transaction.h"
#ifdef HAVE_CACHE
#include "cache.h"
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *ba_name(void) { return "m3-modular"; }
uint64_t ba_payload(void) { return PAYLOAD; }
const struct fuse_operations *ba_ops(void) { return &stratumfs_operations; }
void ba_device_stats(strand_stats_t *out) { store_stats(fs_store(), out); }
uint64_t ba_extent_probes(void) { return extent_probes(); }
uint64_t ba_model_probes(const char *path, uint64_t offset, uint64_t size)
{
    (void)path; (void)offset; (void)size;
    return 0;                       /* instrumented: never called */
}

#ifdef HAVE_CACHE
int ba_mount(const char *image, uint64_t cache_mib)
{
    fs_set_cache_mib(cache_mib);
    return fs_mount(image, NULL, 0);
}
void ba_cache_stats(ba_cache_info *out)
{
    memset(out, 0, sizeof *out);
    cache_stats_t c;
    if (!store_cache_stats(fs_store(), &c)) return;
    out->available = 1;
    out->capacity_bytes = c.capacity; out->hits = c.hits; out->misses = c.misses;
    out->admissions = c.admissions; out->evictions = c.evictions; out->bypasses = c.bypasses;
    out->bytes = c.bytes; out->peak_bytes = c.peak_bytes; out->entries = c.entries;
}
#else
int ba_mount(const char *image, uint64_t cache_mib)
{
    if (cache_mib) return -ENOTSUP;
    return fs_mount(image, NULL, 0);
}
void ba_cache_stats(ba_cache_info *out) { memset(out, 0, sizeof *out); }
#endif
void ba_unmount(void) { fs_close(); }

int ba_fixture_sparse(const char *path, uint64_t count, uint64_t step, uint64_t pool)
{
    Node *n = ns_by_path(fs_live(), path);
    if (!n || !S_ISREG(n->mode) || n->count || !pool || !step) return -EINVAL;
    uint64_t *addr = malloc(pool * sizeof *addr);
    unsigned char *buf = malloc(PAYLOAD);
    int r = addr && buf ? 0 : -ENOMEM;
    for (uint64_t j = 0; !r && j < pool; j++) {
        memset(buf, (int)((j + 1) & 0xff), PAYLOAD);
        r = store_append(fs_store(), DATA, fs_committed(), NONE, buf, PAYLOAD, &addr[j]);
    }
    /* In increasing index order, through the extent module's own insert. */
    for (uint64_t k = 0; !r && k < count; k++) r = extent_set(n, k * step, addr[k % pool]);
    if (!r) {
        n->size = count * step * PAYLOAD;
        r = fs_test_publish_live();
    }
    free(addr); free(buf);
    return r;
}

int ba_fixture_files(uint64_t count)
{
    State *s = fs_live();
    for (uint64_t i = 0; i < count; i++) {
        Node *n = calloc(1, sizeof *n);
        if (!n) return -ENOMEM;
        char name[32];
        snprintf(name, sizeof name, "/f-%07llu", (unsigned long long)i);
        n->path = strdup(name);
        if (!n->path) { free(n); return -ENOMEM; }
        n->mode = S_IFREG | 0644; n->ino = s->nextino++; ns_stamp(n);
        n->next = s->nodes; s->nodes = n;
    }
    return fs_test_publish_live();
}
