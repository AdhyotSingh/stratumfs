/* DATA-cache tests: the cache module itself (capacity, LRU order,
 * allocation failure), its integration in the store (verified read-through
 * admission, device-instance isolation, invalidation on poisoning, degraded
 * mode, close and remount), and the documented integrity trade-off: a
 * cached block no longer notices corruption of its storage. */
#include "fs.h"
#include "cache.h"
#include "fuse_ops.h"
#include "namespace.h"
#include "store.h"
#include "transaction.h"
#include "check.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static unsigned char payload[PAYLOAD];
static const unsigned char *fill(int v) { memset(payload, v, PAYLOAD); return payload; }

/* ---- the cache module (cases 5-9) ---- */

static void module_test(void)
{
    cache_stats_t s;
    /* 5. Capacity: 4 entries' worth of payload bytes. */
    Cache *c = cache_create(4 * PAYLOAD + PAYLOAD / 2);
    CHECK(c);
    for (uint64_t k = 1; k <= 10; k++) CHECK(cache_put(c, k * 4096, fill((int)k)) == 0);
    cache_stats(c, &s);
    CHECK(s.max_entries == 4 && s.entries == 4 && s.bytes == 4 * PAYLOAD && s.bytes <= s.capacity);
    CHECK(s.admissions == 10 && s.evictions == 6 && s.peak_bytes == 4 * PAYLOAD);
    /* 6. Eviction order: the four most recent survive. */
    for (uint64_t k = 1; k <= 6; k++) CHECK(cache_get(c, k * 4096) == NULL);
    for (uint64_t k = 7; k <= 10; k++) {
        const unsigned char *p = cache_get(c, k * 4096);
        CHECK(p && p[0] == k && p[PAYLOAD - 1] == k);
    }
    /* 7. A hit refreshes recency: touch 7, admit 11, so 8 is evicted. */
    CHECK(cache_get(c, 7 * 4096));
    CHECK(cache_put(c, 11 * 4096, fill(11)) == 0);
    CHECK(cache_get(c, 8 * 4096) == NULL && cache_get(c, 7 * 4096) && cache_get(c, 11 * 4096));
    /* Re-admitting a key is a no-op (contents are immutable). */
    cache_stats(c, &s);
    uint64_t adm = s.admissions;
    CHECK(cache_put(c, 7 * 4096, fill(99)) == 0);
    cache_stats(c, &s);
    CHECK(s.admissions == adm && cache_get(c, 7 * 4096)[0] == 7);
    /* 9. Allocation failure: the admission is skipped, nothing breaks. */
    cache_test_fail_allocations(c, 1);
    CHECK(cache_put(c, 12 * 4096, fill(12)) == -ENOMEM);
    cache_stats(c, &s);
    CHECK(s.bypasses == 1 && s.entries == 4 && cache_get(c, 12 * 4096) == NULL);
    /* Table growth failing keeps the old table (still correct). */
    cache_destroy(c);
    c = cache_create(4096 * (uint64_t)PAYLOAD);
    CHECK(c);
    for (uint64_t k = 0; k < 600; k++) {
        if (k == 17 || k == 33 || k == 65) cache_test_fail_allocations(c, 1);   /* growth points */
        cache_put(c, k * 8, fill((int)(k & 0xff)));
    }
    for (uint64_t k = 0; k < 600; k++) {
        const unsigned char *p = cache_get(c, k * 8);
        if (p) CHECK(p[0] == (k & 0xff));
    }
    cache_stats(c, &s);
    CHECK(s.entries + s.bypasses == 600 && s.overhead_bytes > 0);
    cache_destroy(c);
    /* 8. A capacity smaller than one block admits nothing. */
    c = cache_create(PAYLOAD - 1);
    CHECK(c);
    CHECK(cache_put(c, 8, fill(1)) == -ENOSPC && cache_get(c, 8) == NULL);
    cache_stats(c, &s);
    CHECK(s.entries == 0 && s.bypasses == 1 && s.max_entries == 0);
    cache_destroy(c);
    cache_destroy(NULL);
}

static void parse_test(void)
{
    uint64_t v = 7;
    CHECK(cache_parse_mib("0", &v) == 0 && v == 0);
    CHECK(cache_parse_mib("16", &v) == 0 && v == 16);
    CHECK(cache_parse_mib("65536", &v) == 0 && v == CACHE_MAX_MIB);
    static const char *bad[] = {"", "-1", "+1", " 1", "1 ", "16M", "16MiB", "0x10", "1.5", "65537",
                                "18446744073709551616", "99999999999999999999999", "1e3"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) CHECK(cache_parse_mib(bad[i], &v) == -EINVAL);
}

/* ---- in the store and the file system ---- */

static char image[64], image2[64];
static void make_image(char *name)
{
    if (name[0]) unlink(name);
    snprintf(name, 64, "/tmp/stratumfs-cache-XXXXXX");
    int fd = mkstemp(name);
    CHECK(fd >= 0);
    close(fd);
}
static strand_stats_t dev(void) { strand_stats_t s; store_stats(fs_store(), &s); return s; }
static cache_stats_t cstats(void)
{
    cache_stats_t s;
    CHECK(store_cache_stats(fs_store(), &s));
    return s;
}
/* An image holding /f: chunk 0 = 'A', chunk 1 a hole, chunk 2 = 'C'. */
static void populate(const char *name, int a, int c)
{
    fs_set_cache_mib(0);
    CHECK(fs_mount(name, NULL, 0) == 0);
    CHECK(fs_create("/f", 0644, NULL) == 0);
    memset(payload, a, PAYLOAD);
    CHECK(fs_write("/f", (char *)payload, PAYLOAD, 0, NULL) == (int)PAYLOAD);
    memset(payload, c, PAYLOAD);
    CHECK(fs_write("/f", (char *)payload, PAYLOAD, 2 * PAYLOAD, NULL) == (int)PAYLOAD);
    CHECK(fs_close() == 0);
}
static void mount_cached(const char *name, uint64_t mib)
{
    fs_set_cache_mib(mib);
    CHECK(fs_mount(name, NULL, 0) == 0);
}
static int read_byte(uint64_t off, char *out)
{
    char b[16];
    int r = fs_read("/f", b, sizeof b, (off_t)off, NULL);
    if (r > 0) *out = b[0];
    return r;
}
static uint64_t chunk_address(uint64_t index)
{
    Node *n = ns_by_path(fs_live(), "/f");
    for (size_t i = 0; i < n->count; i++) if (n->ext[i].index == index) return n->ext[i].address;
    CHECK(0);
    return 0;
}
static void flip(const char *name, uint64_t at)
{
    int fd = open(name, O_RDWR);
    unsigned char c;
    CHECK(fd >= 0 && pread(fd, &c, 1, (off_t)at) == 1);
    c ^= 0x40;
    CHECK(pwrite(fd, &c, 1, (off_t)at) == 1);
    close(fd);
}

static void store_test(void)
{
    char b;
    make_image(image);
    populate(image, 'A', 'C');

    /* 1. Disabled by default: no cache, every read goes to the device. */
    mount_cached(image, 0);
    cache_stats_t cs;
    CHECK(!store_cache_stats(fs_store(), &cs));
    uint64_t r0 = dev().reads;
    CHECK(read_byte(0, &b) > 0 && b == 'A' && read_byte(0, &b) > 0);
    CHECK(dev().reads - r0 == 4);                      /* 2 block reads */
    CHECK(fs_close() == 0);

    /* 2, 3. Miss, then hit with no device read. */
    mount_cached(image, 1);
    cs = cstats();
    CHECK(cs.capacity == 1u << 20 && cs.max_entries == (1u << 20) / PAYLOAD && cs.entries == 0);
    r0 = dev().reads;
    CHECK(read_byte(10, &b) > 0 && b == 'A');
    CHECK(cstats().misses == 1 && cstats().admissions == 1 && dev().reads - r0 == 2);
    CHECK(read_byte(20, &b) > 0 && b == 'A');
    CHECK(cstats().hits == 1 && dev().reads - r0 == 2);
    /* 13. A hole needs no block: no lookup, no admission. */
    uint64_t l0 = cstats().lookups;
    CHECK(read_byte(PAYLOAD + 5, &b) > 0 && b == 0);
    CHECK(cstats().lookups == l0 && cstats().entries == 1);

    /* 12. An overwrite publishes a new block at a new offset: the next read
     * misses on that offset and returns the new contents, never the old
     * block (which stays cached under its own offset, still immutable). */
    uint64_t old = chunk_address(0);
    memset(payload, 'N', PAYLOAD);
    CHECK(fs_write("/f", (char *)payload, PAYLOAD, 0, NULL) == (int)PAYLOAD);
    CHECK(chunk_address(0) != old);
    uint64_t m0 = cstats().misses;
    CHECK(read_byte(0, &b) > 0 && b == 'N' && cstats().misses == m0 + 1);
    /* A partial overwrite reads the chunk through the cache (read-modify-
     * write) and its result is a new block again. */
    CHECK(fs_write("/f", "pq", 2, 3, NULL) == 2);
    CHECK(read_byte(0, &b) > 0 && b == 'N' && read_byte(3, &b) > 0 && b == 'p');

    /* 19. A failed transaction: its staged DATA block was never read, so it
     * was never admitted, and reads still return the published contents. */
    uint64_t adm = cstats().admissions;
    strand_faults_t fail = {.fail_at = 2, .fail_count = 0, .fail_mode = STRAND_FAIL_ENOSPC};
    CHECK(strand_set_faults(store_device(fs_store()), &fail) == 0);
    memset(payload, 'X', PAYLOAD);
    CHECK(fs_write("/f", (char *)payload, PAYLOAD, 2 * PAYLOAD, NULL) == -ENOSPC);
    strand_faults_t none = {0};
    CHECK(strand_set_faults(store_device(fs_store()), &none) == 0);
    CHECK(cstats().admissions == adm);
    CHECK(read_byte(2 * PAYLOAD, &b) > 0 && b == 'C');

    /* 17, 18. Closing destroys the cache; a remount starts empty. */
    CHECK(fs_close() == 0);
    mount_cached(image, 1);
    cs = cstats();
    CHECK(cs.entries == 0 && cs.hits == 0 && cs.lookups == 0);
    CHECK(read_byte(0, &b) > 0 && b == 'N' && cstats().misses == 1);
    CHECK(fs_close() == 0);
}

/* 4, 10, 11. Admission only after verification; and the trade-off. */
static void integrity_test(void)
{
    char b;
    make_image(image);
    populate(image, 'A', 'C');
    /* Corrupt chunk 2's block before it is ever read. */
    mount_cached(image, 0);
    uint64_t c2 = chunk_address(2), c0 = chunk_address(0);
    CHECK(fs_close() == 0);
    flip(image, c2 + 32 + 40 + 999);
    mount_cached(image, 1);
    for (int i = 0; i < 3; i++) CHECK(read_byte(2 * PAYLOAD, &b) == -EIO);   /* never admitted */
    CHECK(cstats().entries == 0 && cstats().admissions == 0 && cstats().misses == 3);
    /* Corruption after admission: chunk 0 is verified and cached, then its
     * bytes on storage are damaged (an isolated test image, never a mounted
     * production one). The cached copy keeps being served: a cache hit does
     * not re-verify storage. */
    CHECK(read_byte(0, &b) > 0 && b == 'A' && cstats().admissions == 1);
    flip(image, c0 + 32 + 40 + 123);
    CHECK(read_byte(0, &b) > 0 && b == 'A');
    uint64_t r0 = dev().reads;
    CHECK(read_byte(0, &b) > 0 && dev().reads == r0);  /* storage not read */
    CHECK(fs_close() == 0);
    /* Without the cache (the strict baseline) the same read fails. */
    mount_cached(image, 0);
    CHECK(read_byte(0, &b) == -EIO);
    CHECK(fs_close() == 0);
    /* With the cache but after a remount the damage is detected too. */
    mount_cached(image, 1);
    CHECK(read_byte(0, &b) == -EIO && cstats().entries == 0);
    CHECK(fs_close() == 0);
}

/* Blocks that verify at the device level but are not one whole DATA chunk
 * (a META block; a DATA block of the wrong length) fail and are never
 * admitted, however often they are read. */
static void wrong_block_test(void)
{
    make_image(image);
    mount_cached(image, 1);
    uint64_t meta, shortdata;
    CHECK(store_append(fs_store(), META, fs_committed(), NONE, fill('M'), PAYLOAD, &meta) == 0);
    CHECK(store_append(fs_store(), DATA, fs_committed(), NONE, fill('S'), PAYLOAD - 1, &shortdata) == 0);
    unsigned char out[PAYLOAD];
    for (int i = 0; i < 3; i++) {
        CHECK(store_read_data(fs_store(), meta, out) == -EIO);
        CHECK(store_read_data(fs_store(), shortdata, out) == -EIO);
        CHECK(store_read_data(fs_store(), UINT64_C(1) << 40, out) == -EIO);   /* no block there */
    }
    cache_stats_t cs = cstats();
    CHECK(cs.entries == 0 && cs.admissions == 0 && cs.misses == 9 && cs.hits == 0);
    CHECK(fs_close() == 0);
    unlink(image);
}

/* 14. Two device instances, identical offsets, different contents. */
static void isolation_test(void)
{
    make_image(image);
    make_image(image2);
    populate(image, 'A', 'C');
    populate(image2, 'x', 'z');
    Store s1, s2;
    CHECK(store_open(&s1, image, NULL, 0) == 0 && store_open(&s2, image2, NULL, 0) == 0);
    CHECK(store_enable_cache(&s1, 1u << 20) == 0 && store_enable_cache(&s2, 1u << 20) == 0);
    /* Find chunk 0's block: the same offset in both images. */
    mount_cached(image, 0);
    uint64_t a = chunk_address(0);
    CHECK(fs_close() == 0);
    mount_cached(image2, 0);
    CHECK(chunk_address(0) == a);
    CHECK(fs_close() == 0);
    unsigned char out[PAYLOAD];
    CHECK(store_read_data(&s1, a, out) == 0 && out[0] == 'A');
    CHECK(store_read_data(&s2, a, out) == 0 && out[0] == 'x');
    CHECK(store_read_data(&s1, a, out) == 0 && out[0] == 'A');   /* hits, each its own */
    CHECK(store_read_data(&s2, a, out) == 0 && out[0] == 'x');
    cache_stats_t c1, c2;
    CHECK(store_cache_stats(&s1, &c1) && store_cache_stats(&s2, &c2));
    CHECK(c1.hits == 1 && c2.hits == 1 && c1.entries == 1 && c2.entries == 1);
    CHECK(store_close(&s1) == 0 && store_close(&s2) == 0);
    /* Sequentially through the file system: the second image never sees the
     * first one's cached block. */
    mount_cached(image, 1);
    char b;
    CHECK(read_byte(0, &b) > 0 && b == 'A');
    CHECK(fs_close() == 0);
    mount_cached(image2, 1);
    CHECK(read_byte(0, &b) > 0 && b == 'x' && cstats().hits == 0);
    CHECK(fs_close() == 0);
    unlink(image2);
}

/* 15, 16. Poisoning and degraded mode drop the cache; reads still work and
 * go to the device. */
static void invalidation_test(void)
{
    char b;
    make_image(image);
    populate(image, 'A', 'C');
    mount_cached(image, 1);
    CHECK(read_byte(0, &b) > 0 && cstats().entries == 1);
    strand_faults_t unv = {.fail_at = 1, .fail_count = 1, .fail_mode = STRAND_FAIL_UNVERIFIABLE};
    CHECK(strand_set_faults(store_device(fs_store()), &unv) == 0);
    CHECK(fs_mkdir("/x", 0755) == -EIO && fs_degraded() && store_poisoned(fs_store()));
    cache_stats_t cs;
    CHECK(!store_cache_stats(fs_store(), &cs));         /* dropped */
    /* Caching stays off for the rest of the instance: repeated reads of the
     * same and of other blocks all go to the device, and none re-creates or
     * repopulates a cache. */
    uint64_t r0 = dev().reads;
    for (int i = 0; i < 4; i++) {
        CHECK(read_byte(0, &b) > 0 && b == 'A');
        CHECK(read_byte(2 * PAYLOAD, &b) > 0 && b == 'C');
    }
    CHECK(dev().reads - r0 == 16 && !store_cache_stats(fs_store(), &cs));
    CHECK(fs_mkdir("/y", 0755) == -EROFS);             /* no mutation through the cache */
    fs_close();

    mount_cached(image, 1);
    CHECK(read_byte(0, &b) > 0 && cstats().entries == 1);
    strand_faults_t sync = {.sync_fail_at = 1, .sync_fail_count = 1};
    CHECK(strand_set_faults(store_device(fs_store()), &sync) == 0);
    CHECK(fs_fsync("/f", 0, NULL) == -EIO && fs_degraded());
    CHECK(!store_cache_stats(fs_store(), &cs));
    r0 = dev().reads;
    for (int i = 0; i < 4; i++) {
        CHECK(read_byte(0, &b) > 0 && b == 'A');
        CHECK(read_byte(2 * PAYLOAD, &b) > 0 && b == 'C');
    }
    CHECK(dev().reads - r0 == 16 && !store_cache_stats(fs_store(), &cs));
    fs_close();
    /* After the remount the cache is back, empty. */
    mount_cached(image, 1);
    CHECK(cstats().entries == 0 && !fs_degraded());
    CHECK(fs_close() == 0);
}

/* The largest configurable capacity allocates on demand only. */
static void max_capacity_test(void)
{
    make_image(image);
    populate(image, 'A', 'C');
    mount_cached(image, CACHE_MAX_MIB);                /* allocated lazily */
    cache_stats_t cs = cstats();
    CHECK(cs.capacity == (uint64_t)CACHE_MAX_MIB << 20 && cs.entries == 0 && cs.overhead_bytes < 4096);
    char b;
    CHECK(read_byte(0, &b) > 0 && b == 'A');
    CHECK(fs_close() == 0);
    unlink(image);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    module_test();
    printf("ok   capacity, LRU order, recency refresh, immutable re-admission, allocation failure, block > capacity\n");
    parse_test();
    printf("ok   --cache-mib parsing: 0, limits, signs, units, overflow\n");
    store_test();
    printf("ok   disabled by default, miss then hit, holes, overwrite, failed transaction, close, remount\n");
    integrity_test();
    printf("ok   only verified blocks admitted; corruption after admission is served from the cache (documented), detected uncached\n");
    wrong_block_test();
    printf("ok   META blocks, wrong-length DATA and missing blocks fail and are never admitted\n");
    isolation_test();
    printf("ok   two device instances with equal offsets and different contents\n");
    invalidation_test();
    printf("ok   poisoning and degraded mode drop the cache; reads continue from the device\n");
    max_capacity_test();
    printf("ok   the maximum capacity reserves no memory up front\n");
    puts("PASS: cache");
    return 0;
}
