/*
 * extent_bench.c - fixture-level microbenchmark of extent lookup and
 * maintenance (NOT end-to-end file system performance; see fsbench.c).
 *
 * For E = 10 ... 100,000 extents at even chunk indices (holes between),
 * compares on identical arrays:
 *   linear   the baseline lookup loop (extent() in 05708c3), copied here
 *   binary   extent_find() of src/extent.c
 * with uniformly random chunk indices over [0, 2E), so half the lookups hit
 * a hole. Also times building the map through extent_set() in increasing
 * (append), random and decreasing (front-insert) order, and the
 * baseline insert (linear search, then append unsorted).
 *
 * Usage: extent_bench [out.json]
 */
#include "fs.h"
#include "extent.h"
#include "check.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define REPS 5
static uint64_t rng;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static double now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}
static int cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}
static double median(double *v) { qsort(v, REPS, sizeof *v, cmp); return v[REPS / 2]; }

/* Baseline (05708c3): src/stratumfs.c extent(), with a comparison counter. */
static uint64_t linear_probes;
static Extent *linear_find(const Node *n, uint64_t index)
{
    for (size_t i = 0; i < n->count; i++) {
        linear_probes++;
        if (n->ext[i].index == index) return &n->ext[i];
    }
    return NULL;
}
/* Baseline store_chunk(): find, else append (unsorted). */
static int linear_set(Node *n, uint64_t index, uint64_t address)
{
    Extent *e = linear_find(n, index);
    if (!e) {
        Extent *v = realloc(n->ext, (n->count + 1) * sizeof *v);
        if (!v) return -1;
        n->ext = v; e = &v[n->count++]; e->index = index;
    }
    e->address = address;
    return 0;
}

static volatile uintptr_t sink;

int main(int argc, char **argv)
{
    FILE *json = argc > 1 ? fopen(argv[1], "w") : NULL;
    if (json) fprintf(json, "{\"note\": \"fixture-level extent microbenchmark; %d repetitions, median\", \"rows\": [\n", REPS);
    printf("%7s | %12s %10s | %12s %10s | %8s | %11s %11s %11s %11s\n", "E", "linear ns", "probes", "binary ns",
           "probes", "speedup", "ins-append", "ins-random", "ins-front", "m2-insert");
    uint64_t es[] = {10, 100, 1000, 10000, 100000};
    for (int ei = 0; ei < 5; ei++) {
        uint64_t E = es[ei];
        Node n = {0};
        for (uint64_t k = 0; k < E; k++) CHECK(extent_set(&n, 2 * k, k + 1) == 0);
        uint64_t L = 200000, Llin = E >= 10000 ? 2000000000 / (E * 10) : L;
        uint64_t *keys = malloc(L * sizeof *keys);
        CHECK(keys);
        double lin[REPS], bin[REPS], ins[4][REPS];
        uint64_t lp = 0, bp = 0;
        for (int r = 0; r < REPS; r++) {
            rng = 0x9E3779B97F4A7C15u + E + (uint64_t)r;
            for (uint64_t i = 0; i < L; i++) keys[i] = rnd() % (2 * E);
            linear_probes = 0;
            double t = now_ns();
            for (uint64_t i = 0; i < Llin; i++) sink += (uintptr_t)linear_find(&n, keys[i]);
            lin[r] = (now_ns() - t) / (double)Llin;
            lp = linear_probes;
            uint64_t p0 = extent_probes();
            t = now_ns();
            for (uint64_t i = 0; i < L; i++) sink += (uintptr_t)extent_find(&n, keys[i]);
            bin[r] = (now_ns() - t) / (double)L;
            bp = extent_probes() - p0;
            /* Hit/miss agreement on this sample. */
            for (uint64_t i = 0; i < 1000; i++) CHECK((linear_find(&n, keys[i]) != NULL) == (extent_find(&n, keys[i]) != NULL));
            /* Building the map: E inserts in three orders, and the baseline way. */
            for (int order = 0; order < 4; order++) {
                Node m = {0};
                uint64_t *idx = malloc(E * sizeof *idx);
                CHECK(idx);
                for (uint64_t k = 0; k < E; k++) idx[k] = order == 2 ? 2 * (E - 1 - k) : 2 * k;
                if (order == 1 || order == 3)
                    for (uint64_t k = E - 1; k > 0; k--) { uint64_t j = rnd() % (k + 1), x = idx[k]; idx[k] = idx[j]; idx[j] = x; }
                t = now_ns();
                for (uint64_t k = 0; k < E; k++) CHECK((order == 3 ? linear_set(&m, idx[k], k) : extent_set(&m, idx[k], k)) == 0);
                ins[order][r] = (now_ns() - t) / (double)E;
                if (order < 3) CHECK(m.count == E && extent_sorted(&m));
                free(m.ext); free(idx);
            }
        }
        double l = median(lin), b = median(bin);
        double ia = median(ins[0]), ir = median(ins[1]), ifr = median(ins[2]), im = median(ins[3]);
        printf("%7" PRIu64 " | %12.1f %10.1f | %12.1f %10.2f | %7.1fx | %11.1f %11.1f %11.1f %11.1f\n", E, l,
               (double)lp / (double)Llin, b, (double)bp / (double)L, l / b, ia, ir, ifr, im);
        if (json)
            fprintf(json, "%s  {\"extents\": %" PRIu64 ", \"array_bytes\": %" PRIu64 ",\n"
                    "   \"linear\": {\"lookups\": %" PRIu64 ", \"ns_per_lookup\": %.2f, \"probes_per_lookup\": %.2f},\n"
                    "   \"binary\": {\"lookups\": %" PRIu64 ", \"ns_per_lookup\": %.2f, \"probes_per_lookup\": %.3f},\n"
                    "   \"insert_ns_per_op\": {\"sorted_append\": %.2f, \"sorted_random\": %.2f, \"sorted_front\": %.2f, \"m2_linear_unsorted_random\": %.2f}}",
                    ei ? ",\n" : "", E, E * (uint64_t)sizeof(Extent), Llin, l, (double)lp / (double)Llin, L, b,
                    (double)bp / (double)L, ia, ir, ifr, im);
        free(n.ext); free(keys);
    }
    if (json) { fprintf(json, "\n]}\n"); fclose(json); }
    return 0;
}
