/* Extent-map tests: the sorted invariant and binary-search lookup of
 * src/extent.c, directly and through file operations, with a seeded
 * differential test against a simple reference model. */
#include "fs.h"
#include "extent.h"
#include "fuse_ops.h"
#include "namespace.h"
#include "store.h"
#include "transaction.h"
#include "check.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint64_t rng = 88172645463325252u;
static uint64_t next_rand(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static uint64_t below(uint64_t n) { return next_rand() % n; }

static void check_sorted(const Node *n) { CHECK(extent_sorted(n)); }

/* ---- the array itself (cases 1-9) ---- */

static void unit_test(void)
{
    Node n = {0};
    /* 1. Empty. */
    CHECK(extent_find(&n, 0) == NULL && extent_find(&n, UINT64_MAX) == NULL);
    extent_truncate(&n, 0);
    CHECK(n.count == 0 && extent_sorted(&n));
    /* 2. One extent. */
    CHECK(extent_set(&n, 10, 1000) == 0 && n.count == 1);
    CHECK(extent_find(&n, 10) && extent_find(&n, 10)->address == 1000);
    /* 3, 4. Before the first, after the last. */
    CHECK(extent_find(&n, 9) == NULL && extent_find(&n, 0) == NULL);
    CHECK(extent_find(&n, 11) == NULL && extent_find(&n, UINT64_MAX) == NULL);
    /* 7. Out-of-order insertion: front, back, middle. */
    CHECK(extent_set(&n, 2, 200) == 0 && extent_set(&n, 30, 3000) == 0 && extent_set(&n, 20, 2000) == 0);
    CHECK(extent_set(&n, 0, 1) == 0 && extent_set(&n, 25, 2500) == 0);
    check_sorted(&n);
    CHECK(n.count == 6);
    static const uint64_t idx[] = {0, 2, 10, 20, 25, 30};
    for (size_t i = 0; i < 6; i++) CHECK(n.ext[i].index == idx[i]);
    /* 5. Holes between extents. */
    for (uint64_t k = 0; k <= 31; k++) {
        int mapped = k == 0 || k == 2 || k == 10 || k == 20 || k == 25 || k == 30;
        CHECK((extent_find(&n, k) != NULL) == mapped);
    }
    /* 6. Every existing extent. */
    for (size_t i = 0; i < n.count; i++) CHECK(extent_find(&n, n.ext[i].index) == &n.ext[i]);
    /* 8, 9. Replacement never duplicates. */
    CHECK(extent_set(&n, 20, 2222) == 0 && n.count == 6 && extent_find(&n, 20)->address == 2222);
    CHECK(extent_set(&n, 0, 7) == 0 && extent_set(&n, 30, 8) == 0 && n.count == 6);
    check_sorted(&n);
    /* Truncation keeps exactly the prefix below the bound. */
    extent_truncate(&n, 26);
    CHECK(n.count == 5 && extent_find(&n, 30) == NULL && extent_find(&n, 25));
    extent_truncate(&n, 25);
    CHECK(n.count == 4 && extent_find(&n, 25) == NULL);
    extent_truncate(&n, UINT64_MAX);
    CHECK(n.count == 4);
    extent_truncate(&n, 0);
    CHECK(n.count == 0 && extent_find(&n, 0) == NULL);
    /* The largest chunk indices: no overflow in the search arithmetic. */
    CHECK(extent_set(&n, UINT64_MAX - 1, 1) == 0 && extent_set(&n, UINT64_MAX, 2) == 0 && extent_set(&n, 0, 3) == 0);
    CHECK(n.count == 3 && extent_sorted(&n) && extent_find(&n, UINT64_MAX)->address == 2);
    extent_truncate(&n, UINT64_MAX);
    CHECK(n.count == 2 && extent_find(&n, UINT64_MAX - 1));
    free(n.ext);
}

/* Lookups are logarithmic: at most floor(log2 E) + 2 comparisons. */
static void complexity_test(void)
{
    Node n = {0};
    const uint64_t E = 100000;
    for (uint64_t k = 0; k < E; k++) CHECK(extent_set(&n, 2 * k, k) == 0);
    unsigned bound = 0;
    while ((UINT64_C(1) << bound) <= E) bound++;
    for (uint64_t k = 0; k < 2 * E + 2; k++) {
        uint64_t p0 = extent_probes();
        Extent *e = extent_find(&n, k);
        CHECK(extent_probes() - p0 <= bound + 1);
        CHECK((e != NULL) == (k % 2 == 0 && k < 2 * E));
    }
    free(n.ext);
}

/* Seeded random insert/replace/truncate/lookup sequences against a model:
 * model[i] = address of chunk i, or 0 for a hole. The invariant is checked
 * after every operation. */
static void differential_test(void)
{
    enum { RANGE = 512, OPS = 200000 };
    static uint64_t model[RANGE];
    Node n = {0};
    uint64_t counts[4] = {0};
    for (unsigned op = 0; op < OPS; op++) {
        uint64_t k = below(RANGE), kind = below(16);
        if (kind < 8) {                              /* insert or replace */
            uint64_t a = 1 + next_rand() % 1000000;
            CHECK(extent_set(&n, k, a) == 0);
            model[k] = a; counts[0]++;
        } else if (kind < 9) {                       /* truncate */
            uint64_t bound = below(RANGE + 1);
            if (below(4)) bound = RANGE - below(8); /* mostly shallow */
            extent_truncate(&n, bound);
            for (uint64_t i = bound; i < RANGE; i++) model[i] = 0;
            counts[1]++;
        } else {                                     /* lookup */
            Extent *e = extent_find(&n, k);
            CHECK(model[k] ? e && e->index == k && e->address == model[k] : e == NULL);
            counts[2]++;
        }
        check_sorted(&n);
        size_t live = 0;
        for (uint64_t i = 0; i < RANGE; i++) live += model[i] != 0;
        CHECK(n.count == live);
        if (op % 1000 == 0)
            for (uint64_t i = 0; i < RANGE; i++) {
                Extent *e = extent_find(&n, i);
                CHECK(model[i] ? e && e->address == model[i] : e == NULL);
            }
    }
    free(n.ext);
    printf("     differential: %u ops (%llu set, %llu truncate, %llu lookup), seed fixed\n", OPS,
           (unsigned long long)counts[0], (unsigned long long)counts[1], (unsigned long long)counts[2]);
}

/* ---- through file operations (cases 10-17) ---- */

static char image[64];
static Node *node(const char *p) { return ns_by_path(fs_live(), p); }
static void fresh(void)
{
    fs_close();
    if (image[0]) unlink(image);
    snprintf(image, sizeof image, "/tmp/stratumfs-extent-XXXXXX");
    int fd = mkstemp(image);
    CHECK(fd >= 0);
    close(fd);
    CHECK(fs_mount(image, NULL, 0) == 0);
}
static void remount(void) { CHECK(fs_close() == 0); CHECK(fs_mount(image, NULL, 0) == 0); }
static void expect_chunks(const char *p, const uint64_t *idx, size_t n)
{
    Node *x = node(p);
    CHECK(x && x->count == n && extent_sorted(x));
    for (size_t i = 0; i < n; i++) CHECK(x->ext[i].index == idx[i]);
}
/* Read the whole file and compare with the model. */
static void expect_contents(const char *p, const unsigned char *model, size_t size)
{
    unsigned char *buf = malloc(size + 1);
    CHECK(buf);
    CHECK(fs_read(p, (char *)buf, size + 1, 0, NULL) == (int)size);
    CHECK(!memcmp(buf, model, size));
    free(buf);
}

static void file_test(void)
{
    fresh();
    CHECK(fs_create("/f", 0644, NULL) == 0);
    size_t size = 12 * PAYLOAD;
    unsigned char *model = calloc(1, size), *buf = malloc(3 * PAYLOAD);
    CHECK(model && buf);
    /* 12. A multi-chunk write, issued out of order with a later one. */
    memset(buf, 'B', 3 * PAYLOAD);
    CHECK(fs_write("/f", (char *)buf, 3 * PAYLOAD, 8 * PAYLOAD + 5, NULL) == (int)(3 * PAYLOAD));
    memset(model + 8 * PAYLOAD + 5, 'B', 3 * PAYLOAD);
    uint64_t a[] = {8, 9, 10, 11};
    expect_chunks("/f", a, 4);
    /* 10. A partial overwrite in a hole creates one chunk in the gap. */
    CHECK(fs_write("/f", "pp", 2, 3 * PAYLOAD + 10, NULL) == 2);
    memcpy(model + 3 * PAYLOAD + 10, "pp", 2);
    uint64_t b[] = {3, 8, 9, 10, 11};
    expect_chunks("/f", b, 5);
    /* 11. A full-chunk overwrite of an existing chunk replaces it. */
    uint64_t old = node("/f")->ext[2].address;
    memset(buf, 'F', PAYLOAD);
    CHECK(fs_write("/f", (char *)buf, PAYLOAD, 9 * PAYLOAD, NULL) == (int)PAYLOAD);
    memset(model + 9 * PAYLOAD, 'F', PAYLOAD);
    expect_chunks("/f", b, 5);
    CHECK(node("/f")->ext[2].address != old);
    /* Chunk 0 and 11 boundaries; holes read as zeros. */
    CHECK(fs_write("/f", "z", 1, 0, NULL) == 1);
    model[0] = 'z';
    uint64_t c[] = {0, 3, 8, 9, 10, 11};
    expect_chunks("/f", c, 6);
    expect_contents("/f", model, 11 * PAYLOAD + 5);
    /* 13. Truncate smaller, inside chunk 9: chunk 9 is rewritten with its
     * tail zeroed; 10 and 11 are dropped. */
    CHECK(fs_truncate("/f", 9 * PAYLOAD + 100, NULL) == 0);
    memset(model + 9 * PAYLOAD + 100, 0, size - (9 * PAYLOAD + 100));
    uint64_t d[] = {0, 3, 8, 9};
    expect_chunks("/f", d, 4);
    /* 14. Truncate larger: holes, no stale data reappears. */
    CHECK(fs_truncate("/f", 12 * PAYLOAD, NULL) == 0);
    expect_chunks("/f", d, 4);
    expect_contents("/f", model, 12 * PAYLOAD);
    /* 17. Remount reconstructs the same sorted array. */
    Node *x = node("/f");
    Extent before[4];
    memcpy(before, x->ext, sizeof before);
    remount();
    x = node("/f");
    CHECK(x->count == 4 && !memcmp(x->ext, before, sizeof before));
    expect_contents("/f", model, 12 * PAYLOAD);

    /* 16. A failed transaction after extent changes leaves the live array
     * (and the published snapshot) unchanged. Fail the COMMIT of a write
     * that inserts two chunks and replaces one. */
    memcpy(before, x->ext, sizeof before);
    uint64_t root = fs_committed();
    strand_faults_t fail = {.fail_at = 5, .fail_count = 0, .fail_mode = STRAND_FAIL_ENOSPC}; /* 3 DATA, META, COMMIT */
    CHECK(strand_set_faults(store_device(fs_store()), &fail) == 0);
    memset(buf, 'X', 3 * PAYLOAD);
    CHECK(fs_write("/f", (char *)buf, 3 * PAYLOAD, 1 * PAYLOAD, NULL) == -ENOSPC);
    strand_faults_t none = {0};
    CHECK(strand_set_faults(store_device(fs_store()), &none) == 0);
    x = node("/f");
    CHECK(fs_committed() == root && x->count == 4 && !memcmp(x->ext, before, sizeof before));
    expect_contents("/f", model, 12 * PAYLOAD);
    remount();
    CHECK(node("/f")->count == 4 && !memcmp(node("/f")->ext, before, sizeof before));

    /* Open after unlink keeps the extents readable. */
    struct fuse_file_info fi = {0};
    CHECK(fs_open("/f", &fi) == 0 && fs_unlink("/f") == 0);
    CHECK(fs_read(NULL, (char *)buf, 1, 0, &fi) == 1 && buf[0] == 'z');
    CHECK(fs_release(NULL, &fi) == 0);
    free(model); free(buf);
}

/* 15. A large fragmented file built by random-order writes, checked
 * against a model, before and after a remount. */
static void fragmented_test(void)
{
    fresh();
    CHECK(fs_create("/g", 0644, NULL) == 0);
    enum { CHUNKS = 3000, WRITES = 1500 };
    static uint64_t tag[CHUNKS];
    for (unsigned w = 0; w < WRITES; w++) {
        uint64_t k = below(CHUNKS);
        char b[9];
        snprintf(b, sizeof b, "%08u", w);
        CHECK(fs_write("/g", b, 8, k * PAYLOAD + 7, NULL) == 8);
        tag[k] = w + 1;
    }
    for (int pass = 0; pass < 2; pass++) {
        Node *x = node("/g");
        CHECK(extent_sorted(x));
        size_t live = 0;
        for (uint64_t k = 0; k < CHUNKS; k++) {
            live += tag[k] != 0;
            char b[9] = {0}, want[9] = {0};
            if (tag[k]) snprintf(want, sizeof want, "%08u", (unsigned)(tag[k] - 1));
            if (k * PAYLOAD + 7 < x->size) CHECK(fs_read("/g", b, 8, (off_t)(k * PAYLOAD + 7), NULL) >= 0);
            CHECK(!memcmp(b, want, 8));
        }
        CHECK(x->count == live);
        remount();
    }
    fs_close();
    unlink(image);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    unit_test();
    printf("ok   empty, single, before first, after last, holes, every extent, out-of-order, replace, truncate, max index\n");
    complexity_test();
    printf("ok   lookups within floor(log2 E) + 2 comparisons at E = 100,000\n");
    differential_test();
    printf("ok   differential test against a reference model, invariant after every operation\n");
    file_test();
    printf("ok   partial, full-chunk and multi-chunk writes; truncate smaller/larger; failed transaction; remount; open after unlink\n");
    fragmented_test();
    printf("ok   fragmented file of random-order writes, before and after remount\n");
    puts("PASS: extents");
    return 0;
}
