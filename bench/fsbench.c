/*
 * fsbench.c - in-process, filesystem-level comparative benchmark.
 *
 * Drives one StratumFS revision through its own FUSE operation table
 * (bench/adapter.h), without the kernel: there is no FUSE transport and no
 * kernel page cache in front of the file system, so the extent-lookup and
 * DATA-read paths are measured directly. The image file is still read
 * through the host's page cache, and every run here is a WARM host-cache
 * measurement; no cold-cache result is produced.
 *
 * Definitions (all per run):
 *   logical bytes      bytes the workload asked to read or write
 *   op latency         wall time of one operation call (CLOCK_MONOTONIC)
 *   seconds            sum of op latencies (harness work between calls,
 *                      such as content verification, is excluded)
 *   throughput         logical bytes / seconds, in MiB/s
 *   device read calls  pread(2) calls issued by the strand device
 *                      (strand_stats_t.reads; a whole-block read is two)
 *   device bytes read  bytes those calls returned
 *   read amp.          device bytes read / logical bytes read
 *   bytes appended     growth of the image file during the run
 *   write amp.         bytes appended / logical bytes written
 *   extent probes      extent-key comparisons made by the revision's own
 *                      lookup (instrumented) or computed from its array
 *                      layout for its known lookup loop ("modeled")
 *
 * Usage: fsbench [-o out.json] [-r reps] [-c cache-mib-list] [-w groups] [-q]
 *   -c "0,16,64"  cache capacities for the cache-sensitive workloads
 *                 (values > 0 are skipped for revisions without a cache)
 *   -w "file,frag" only these workload groups: file, frag, ws, meta, mount,
 *                 scale
 *   -q            quick smoke run with small sizes
 */
#define _POSIX_C_SOURCE 200809L
#include "adapter.h"
#include "check.h"
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#ifndef BENCH_REV
#define BENCH_REV "unknown"
#endif
#ifndef BENCH_CFLAGS
#define BENCH_CFLAGS "unknown"
#endif

static const struct fuse_operations *op;
static uint64_t P;                       /* payload bytes per DATA block */
static char image[256];
static FILE *json;
static int first_run = 1, quick;
static unsigned reps = 5;
static uint64_t caches[8] = {0};
static unsigned ncaches = 1;
static const char *groups = "file,frag,ws,meta,mount,scale";
static int group(const char *g)
{
    size_t n = strlen(g);
    for (const char *p = groups; (p = strstr(p, g)); p += n)
        if ((p == groups || p[-1] == ',') && (p[n] == ',' || !p[n])) return 1;
    return 0;
}

/* ---- deterministic data and randomness ---- */

static uint64_t rng_state;
static void seed(uint64_t s) { rng_state = s * 0x9E3779B97F4A7C15u + 1; }
static uint64_t rnd(void)
{
    uint64_t x = rng_state;          /* xorshift64* */
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    rng_state = x;
    return x * 0x2545F4914F6CDD1Du;
}
static uint64_t below(uint64_t n) { return n ? rnd() % n : 0; }
static unsigned char pattern(uint64_t at, unsigned gen)
{
    uint64_t x = at * 0x9E3779B97F4A7C15u + gen;
    return (unsigned char)(x >> 56);
}

/* ---- timing ---- */

static double now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e6 + (double)t.tv_nsec / 1e3;
}
static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

typedef struct {
    const char *workload;
    char params[192];
    unsigned rep;
    uint64_t cache_mib;
    uint64_t ops, read_bytes, write_bytes;
    double *lat; size_t nlat, cap;
    strand_stats_t d0, d1;
    ba_cache_info c0, c1;
    uint64_t img0, img1, probes0, probes1, modeled_probes, lookups;
} Run;

static uint64_t image_size(void)
{
    struct stat st;
    CHECK(stat(image, &st) == 0);
    return (uint64_t)st.st_size;
}
static void run_begin(Run *r, const char *workload, unsigned rep, uint64_t cache_mib)
{
    memset(r, 0, sizeof *r);
    r->workload = workload; r->rep = rep; r->cache_mib = cache_mib;
    ba_device_stats(&r->d0); ba_cache_stats(&r->c0);
    r->img0 = image_size(); r->probes0 = ba_extent_probes();
}
static void sample(Run *r, double us)
{
    if (r->nlat == r->cap) {
        r->cap = r->cap ? 2 * r->cap : 1024;
        r->lat = realloc(r->lat, r->cap * sizeof *r->lat);
        CHECK(r->lat);
    }
    r->lat[r->nlat++] = us;
    r->ops++;
}
static double pct(const double *v, size_t n, double p)
{
    if (!n) return 0;
    size_t i = (size_t)(p * (double)(n - 1) + 0.5);
    return v[i];
}

static void run_end(Run *r)
{
    ba_device_stats(&r->d1); ba_cache_stats(&r->c1);
    r->img1 = image_size(); r->probes1 = ba_extent_probes();
    double total = 0;
    for (size_t i = 0; i < r->nlat; i++) total += r->lat[i];
    qsort(r->lat, r->nlat, sizeof *r->lat, cmp_double);
    uint64_t logical = r->read_bytes + r->write_bytes;
    double secs = total / 1e6;
    uint64_t rc = r->d1.reads - r->d0.reads, rb = r->d1.bytes_read - r->d0.bytes_read;
    uint64_t app = r->img1 - r->img0;
    int instrumented = r->probes0 != UINT64_MAX;
    uint64_t probes = instrumented ? r->probes1 - r->probes0 : r->modeled_probes;
    double mib = (double)logical / 1048576.0;
    printf("%-24s %-28s c=%-3" PRIu64 " rep %u: %7" PRIu64 " ops %9.1f MiB/s p50 %9.2f p99 %9.2f us"
           " | rd %8" PRIu64 " calls %11" PRIu64 " B | app %11" PRIu64 " B",
           r->workload, r->params, r->cache_mib, r->rep, r->ops, secs > 0 ? mib / secs : 0,
           pct(r->lat, r->nlat, 0.5), pct(r->lat, r->nlat, 0.99), rc, rb, app);
    if (probes) printf(" | probes %" PRIu64, probes);
    if (r->c1.available) printf(" | hit %" PRIu64 " miss %" PRIu64, r->c1.hits - r->c0.hits, r->c1.misses - r->c0.misses);
    printf("\n");
    if (json) {
        fprintf(json, "%s    {\"workload\": \"%s\", \"params\": {%s}, \"rep\": %u, \"cache_mib\": %" PRIu64 ",\n"
                "     \"ops\": %" PRIu64 ", \"read_bytes\": %" PRIu64 ", \"write_bytes\": %" PRIu64 ",\n"
                "     \"seconds\": %.6f, \"throughput_mib_s\": %.3f,\n"
                "     \"latency_us\": {\"mean\": %.3f, \"p50\": %.3f, \"p90\": %.3f, \"p99\": %.3f, \"max\": %.3f},\n"
                "     \"device_read_calls\": %" PRIu64 ", \"device_bytes_read\": %" PRIu64 ", \"appends_ok\": %" PRIu64 ",\n"
                "     \"bytes_appended\": %" PRIu64 ", \"read_amplification\": %.4f, \"write_amplification\": %.4f,\n"
                "     \"extent_probes\": %" PRIu64 ", \"extent_probes_source\": \"%s\", \"extent_lookups\": %" PRIu64,
                first_run ? "" : ",\n", r->workload, r->params, r->rep, r->cache_mib,
                r->ops, r->read_bytes, r->write_bytes, secs, secs > 0 ? mib / secs : 0,
                r->nlat ? total / (double)r->nlat : 0, pct(r->lat, r->nlat, 0.5), pct(r->lat, r->nlat, 0.9),
                pct(r->lat, r->nlat, 0.99), r->nlat ? r->lat[r->nlat - 1] : 0,
                rc, rb, r->d1.appends_ok - r->d0.appends_ok, app,
                r->read_bytes ? (double)rb / (double)r->read_bytes : 0,
                r->write_bytes ? (double)app / (double)r->write_bytes : 0,
                probes, instrumented ? "instrumented" : (r->modeled_probes ? "modeled" : "none"), r->lookups);
        if (r->c1.available)
            fprintf(json, ",\n     \"cache\": {\"capacity_bytes\": %" PRIu64 ", \"hits\": %" PRIu64 ", \"misses\": %" PRIu64
                    ", \"admissions\": %" PRIu64 ", \"evictions\": %" PRIu64 ", \"bypasses\": %" PRIu64
                    ", \"bytes\": %" PRIu64 ", \"peak_bytes\": %" PRIu64 ", \"entries\": %" PRIu64 "}",
                    r->c1.capacity_bytes, r->c1.hits - r->c0.hits, r->c1.misses - r->c0.misses,
                    r->c1.admissions - r->c0.admissions, r->c1.evictions - r->c0.evictions,
                    r->c1.bypasses - r->c0.bypasses, r->c1.bytes, r->c1.peak_bytes, r->c1.entries);
        fprintf(json, "}");
        first_run = 0;
    }
    free(r->lat);
}

/* ---- file system helpers ---- */

static void fresh(uint64_t cache_mib)
{
    ba_unmount();
    unlink(image);
    CHECK(ba_mount(image, cache_mib) == 0);
}
static void remount(uint64_t cache_mib)
{
    ba_unmount();
    CHECK(ba_mount(image, cache_mib) == 0);
}
static void create(const char *path)
{
    struct fuse_file_info fi = {0};
    CHECK(op->create(path, 0644, &fi) == 0);
    CHECK(op->release(path, &fi) == 0);
}
static double timed_read(const char *path, char *buf, uint64_t size, uint64_t off)
{
    double t = now_us();
    int r = op->read(path, buf, (size_t)size, (off_t)off, NULL);
    t = now_us() - t;
    CHECK(r >= 0 && (uint64_t)r == size);
    return t;
}
static double timed_write(const char *path, const char *buf, uint64_t size, uint64_t off)
{
    double t = now_us();
    int r = op->write(path, buf, (size_t)size, (off_t)off, NULL);
    t = now_us() - t;
    CHECK(r >= 0 && (uint64_t)r == size);
    return t;
}

/* ---- workloads ---- */

#define REQ 131072u  /* FUSE's default max_write / max_read */

/* Sequential write then read of one file; random reads and overwrites on
 * it. The in-memory model verifies every byte read. */
static void w_file(uint64_t bytes, unsigned rep)
{
    char *model = malloc(bytes), *buf = malloc(REQ);
    CHECK(model && buf);
    for (uint64_t i = 0; i < bytes; i++) model[i] = (char)pattern(i, 1);
    Run r;
    fresh(0);
    create("/s");
    run_begin(&r, "seq_write", rep, 0);
    snprintf(r.params, sizeof r.params, "\"file_bytes\": %" PRIu64 ", \"request\": %u", bytes, REQ);
    for (uint64_t at = 0; at < bytes; at += REQ) {
        uint64_t n = bytes - at < REQ ? bytes - at : REQ;
        sample(&r, timed_write("/s", model + at, n, at)); r.write_bytes += n;
    }
    run_end(&r);

    remount(0);
    run_begin(&r, "seq_read", rep, 0);
    snprintf(r.params, sizeof r.params, "\"file_bytes\": %" PRIu64 ", \"request\": %u", bytes, REQ);
    for (uint64_t at = 0; at < bytes; at += REQ) {
        uint64_t n = bytes - at < REQ ? bytes - at : REQ;
        sample(&r, timed_read("/s", buf, n, at)); r.read_bytes += n;
        CHECK(!memcmp(buf, model + at, n));
    }
    run_end(&r);

    unsigned nreads = quick ? 300 : 4000;
    remount(0);
    seed(537);
    run_begin(&r, "rand_read_aligned", rep, 0);
    snprintf(r.params, sizeof r.params, "\"file_bytes\": %" PRIu64 ", \"size\": 4096, \"seed\": 537", bytes);
    for (unsigned i = 0; i < nreads; i++) {
        uint64_t at = below(bytes / 4096) * 4096;
        sample(&r, timed_read("/s", buf, 4096, at)); r.read_bytes += 4096;
        CHECK(!memcmp(buf, model + at, 4096));
    }
    run_end(&r);

    remount(0);
    seed(538);
    run_begin(&r, "rand_read_unaligned", rep, 0);
    snprintf(r.params, sizeof r.params, "\"file_bytes\": %" PRIu64 ", \"size\": \"1..16384\", \"seed\": 538", bytes);
    for (unsigned i = 0; i < nreads; i++) {
        uint64_t n = 1 + below(16384), at = below(bytes - n);
        sample(&r, timed_read("/s", buf, n, at)); r.read_bytes += n;
        CHECK(!memcmp(buf, model + at, n));
    }
    run_end(&r);

    unsigned nwrites = quick ? 30 : 300;
    remount(0);
    seed(539);
    run_begin(&r, "rand_overwrite", rep, 0);
    snprintf(r.params, sizeof r.params, "\"file_bytes\": %" PRIu64 ", \"size\": 4096, \"seed\": 539", bytes);
    for (unsigned i = 0; i < nwrites; i++) {
        uint64_t at = below(bytes / 4096) * 4096;
        for (unsigned k = 0; k < 4096; k++) model[at + k] = (char)pattern(at + k, 2 + i);
        sample(&r, timed_write("/s", model + at, 4096, at)); r.write_bytes += 4096;
    }
    run_end(&r);
    remount(0);
    for (uint64_t at = 0; at < bytes; at += REQ) {
        uint64_t n = bytes - at < REQ ? bytes - at : REQ;
        CHECK(op->read("/s", buf, (size_t)n, (off_t)at, NULL) == (int)n && !memcmp(buf, model + at, n));
    }
    free(model); free(buf);
}

/* Expected byte of the sparse fixture at a logical offset. */
static unsigned char sparse_byte(uint64_t at, uint64_t step, uint64_t pool)
{
    uint64_t c = at / P;
    if (c % step) return 0;
    return (unsigned char)(((c / step) % pool + 1) & 0xff);
}
static void check_sparse(const char *buf, uint64_t at, uint64_t n, uint64_t step, uint64_t pool)
{
    for (uint64_t k = 0; k < n; k += 509) CHECK((unsigned char)buf[k] == sparse_byte(at + k, step, pool));
    CHECK((unsigned char)buf[n - 1] == sparse_byte(at + n - 1, step, pool));
}

/* Fragmented sparse file with E allocated chunks at even indices: lookups
 * across allocated chunks and holes, reads spanning chunk boundaries, and
 * whole-chunk writes that insert into a hole or replace a mapping. */
static void w_fragmented(uint64_t e, unsigned rep)
{
    const uint64_t step = 2, pool = 64;
    uint64_t size = e * step * P;
    char *buf = malloc(P + 8192);
    CHECK(buf);
    Run r;
    fresh(0);
    create("/frag");
    CHECK(ba_fixture_sparse("/frag", e, step, pool) == 0);
    unsigned nreads = quick ? 300 : 2000;
    uint64_t *offs = malloc(nreads * sizeof *offs);
    CHECK(offs);

    remount(0);
    seed(540 + e);
    for (unsigned i = 0; i < nreads; i++) offs[i] = below(size - 4096);
    run_begin(&r, "frag_random_read", rep, 0);
    snprintf(r.params, sizeof r.params, "\"extents\": %" PRIu64 ", \"step\": 2, \"size\": 4096, \"seed\": %" PRIu64, e, 540 + e);
    for (unsigned i = 0; i < nreads; i++) {
        sample(&r, timed_read("/frag", buf, 4096, offs[i])); r.read_bytes += 4096;
        check_sparse(buf, offs[i], 4096, step, pool);
    }
    if (r.probes0 == UINT64_MAX)
        for (unsigned i = 0; i < nreads; i++) r.modeled_probes += ba_model_probes("/frag", offs[i], 4096);
    for (unsigned i = 0; i < nreads; i++) r.lookups += (offs[i] + 4095) / P - offs[i] / P + 1;
    run_end(&r);

    remount(0);
    seed(640 + e);
    for (unsigned i = 0; i < nreads; i++) offs[i] = (1 + below(e * step - 1)) * P - 4096;
    run_begin(&r, "frag_boundary_read", rep, 0);
    snprintf(r.params, sizeof r.params, "\"extents\": %" PRIu64 ", \"size\": 8192, \"seed\": %" PRIu64, e, 640 + e);
    for (unsigned i = 0; i < nreads; i++) {
        sample(&r, timed_read("/frag", buf, 8192, offs[i])); r.read_bytes += 8192;
        check_sparse(buf, offs[i], 8192, step, pool);
    }
    if (r.probes0 == UINT64_MAX)
        for (unsigned i = 0; i < nreads; i++) r.modeled_probes += ba_model_probes("/frag", offs[i], 8192);
    r.lookups = 2 * (uint64_t)nreads;
    run_end(&r);

    /* Whole-chunk writes need no read-modify-write. Each is a transaction
     * that copies and serializes the whole snapshot (E extents). */
    unsigned nw = quick ? 5 : (e >= 100000 ? 20 : 50);
    for (int kind = 0; kind < 2; kind++) {
        remount(0);
        seed(740 + e + (uint64_t)kind);
        memset(buf, 0x5a, P);
        run_begin(&r, kind ? "frag_write_replace" : "frag_write_into_hole", rep, 0);
        snprintf(r.params, sizeof r.params, "\"extents\": %" PRIu64 ", \"size\": %" PRIu64 ", \"seed\": %" PRIu64,
                 e, P, 740 + e + (uint64_t)kind);
        for (unsigned i = 0; i < nw; i++) {
            uint64_t c = below(e) * step + (kind ? 0 : 1);
            sample(&r, timed_write("/frag", buf, P, c * P)); r.write_bytes += P;
        }
        run_end(&r);
    }
    free(offs); free(buf);
}

/* Repeated reads against a dense file of `chunks` distinct DATA blocks. */
static void w_working_set(uint64_t cache_mib, unsigned rep)
{
    const uint64_t chunks = quick ? 128 : 1024;
    char *buf = malloc(REQ);
    CHECK(buf);
    Run r;
    fresh(cache_mib);
    create("/ws");
    CHECK(ba_fixture_sparse("/ws", chunks, 1, chunks) == 0);
    uint64_t size = chunks * P;
    unsigned n = quick ? 500 : 4000, warm = quick ? 200 : 2000;
    uint64_t sets[] = {quick ? 16 : 64, quick ? 64 : 256, chunks};
    for (int s = 0; s < 3; s++) {
        uint64_t w = sets[s];
        remount(cache_mib);
        seed(840 + w);
        for (unsigned i = 0; i < warm; i++) (void)timed_read("/ws", buf, 4096, below(w * P - 4096));
        run_begin(&r, "ws_random_read", rep, cache_mib);
        snprintf(r.params, sizeof r.params, "\"working_set_chunks\": %" PRIu64 ", \"working_set_bytes\": %" PRIu64
                 ", \"size\": 4096, \"warmup_ops\": %u, \"seed\": %" PRIu64, w, w * P, warm, 840 + w);
        for (unsigned i = 0; i < n; i++) {
            uint64_t at = below(w * P - 4096);
            sample(&r, timed_read("/ws", buf, 4096, at)); r.read_bytes += 4096;
            check_sparse(buf, at, 4096, 1, chunks);
        }
        run_end(&r);
    }

    remount(cache_mib);
    for (int pass = 0; pass < 2; pass++) {
        if (pass) {
            run_begin(&r, "seq_scan_second_pass", rep, cache_mib);
            snprintf(r.params, sizeof r.params, "\"file_bytes\": %" PRIu64 ", \"request\": %u", size, REQ);
        }
        for (uint64_t at = 0; at < size; at += REQ) {
            uint64_t len = size - at < REQ ? size - at : REQ;
            double t = timed_read("/ws", buf, len, at);
            if (pass) { sample(&r, t); r.read_bytes += len; check_sparse(buf, at, len, 1, chunks); }
        }
    }
    run_end(&r);

    remount(cache_mib);
    seed(940);
    const uint64_t hot = quick ? 8 : 32;
    for (unsigned i = 0; i < warm; i++) (void)timed_read("/ws", buf, 4096, below(hot * P - 4096));
    run_begin(&r, "hot_cold_mix", rep, cache_mib);
    snprintf(r.params, sizeof r.params, "\"hot_chunks\": %" PRIu64 ", \"hot_fraction\": 0.9, \"size\": 4096, \"seed\": 940", hot);
    for (unsigned i = 0; i < n; i++) {
        uint64_t at = below(10) ? below(hot * P - 4096) : below(size - 4096);
        sample(&r, timed_read("/ws", buf, 4096, at)); r.read_bytes += 4096;
        check_sparse(buf, at, 4096, 1, chunks);
    }
    run_end(&r);

    /* Partial overwrites read the old chunk (read-modify-write). */
    remount(cache_mib);
    seed(941);
    unsigned nw = quick ? 20 : 200;
    memset(buf, 0x77, 4096);
    run_begin(&r, "rmw_overwrite_hot", rep, cache_mib);
    snprintf(r.params, sizeof r.params, "\"hot_chunks\": 16, \"size\": 4096, \"seed\": 941");
    for (unsigned i = 0; i < nw; i++) {
        uint64_t at = below(16 * P - 4096);
        sample(&r, timed_write("/ws", buf, 4096, at)); r.write_bytes += 4096;
    }
    run_end(&r);
    free(buf);
}

static void w_metadata(unsigned rep)
{
    unsigned n = quick ? 100 : 1000;
    char a[64], b[64];
    struct fuse_file_info fi;
    Run r;
    fresh(0);
    CHECK(op->mkdir("/d", 0755) == 0);
    const char *names[] = {"create", "rename", "truncate", "utimens", "unlink", "mkdir", "rmdir"};
    for (int k = 0; k < 7; k++) {
        run_begin(&r, names[k], rep, 0);
        snprintf(r.params, sizeof r.params, "\"files\": %u", n);
        for (unsigned i = 0; i < n; i++) {
            snprintf(a, sizeof a, "/d/f%05u", i);
            snprintf(b, sizeof b, "/d/g%05u", i);
            double t = now_us();
            int x = 0;
            switch (k) {
            case 0: memset(&fi, 0, sizeof fi); x = op->create(a, 0644, &fi); if (!x) x = op->release(a, &fi); break;
            case 1: x = op->rename(a, b, 0); break;
            case 2: x = op->truncate(b, 1000, NULL); break;
            case 3: x = op->utimens(b, NULL, NULL); break;
            case 4: x = op->unlink(b); break;
            case 5: x = op->mkdir(a, 0755); break;
            case 6: x = op->rmdir(a); break;
            }
            sample(&r, now_us() - t);
            CHECK(x == 0);
        }
        run_end(&r);
    }
}

static void w_mount(unsigned rep)
{
    uint64_t files[] = {100, 1000, 10000, 50000};
    for (int i = 0; i < 4; i++) {
        if (quick && files[i] > 1000) continue;
        fresh(0);
        CHECK(ba_fixture_files(files[i]) == 0);
        Run r;
        run_begin(&r, "mount_files", rep, 0);
        snprintf(r.params, sizeof r.params, "\"files\": %" PRIu64 ", \"samples\": 7", files[i]);
        for (int k = 0; k < 7; k++) {
            ba_unmount();
            double t = now_us();
            CHECK(ba_mount(image, 0) == 0);
            sample(&r, now_us() - t);
        }
        run_end(&r);
    }
    uint64_t exts[] = {1000, 100000};
    for (int i = 0; i < 2; i++) {
        if (quick && exts[i] > 1000) continue;
        fresh(0);
        create("/e");
        CHECK(ba_fixture_sparse("/e", exts[i], 1, 1) == 0);
        Run r;
        run_begin(&r, "mount_extents", rep, 0);
        snprintf(r.params, sizeof r.params, "\"extents\": %" PRIu64 ", \"samples\": 7", exts[i]);
        for (int k = 0; k < 7; k++) {
            ba_unmount();
            double t = now_us();
            CHECK(ba_mount(image, 0) == 0);
            sample(&r, now_us() - t);
        }
        run_end(&r);
    }
}

/* Metadata scaling: the cost of one small mutation as the live namespace
 * grows. Every mutation re-serializes the whole snapshot, so latency and
 * bytes appended per operation grow with the number of live nodes. */
static void w_scale(unsigned rep)
{
    uint64_t sizes[] = {100, 1000, 10000};
    const char *names[] = {"scale_create", "scale_utimens"};
    for (int i = 0; i < 3; i++) {
        if (quick && sizes[i] > 1000) continue;
        fresh(0);
        CHECK(ba_fixture_files(sizes[i]) == 0);
        unsigned n = quick ? 20 : 200;
        for (int k = 0; k < 2; k++) {
            Run r;
            run_begin(&r, names[k], rep, 0);
            snprintf(r.params, sizeof r.params, "\"live_files\": %" PRIu64 ", \"ops\": %u", sizes[i], n);
            for (unsigned j = 0; j < n; j++) {
                char name[32];
                snprintf(name, sizeof name, "/new-%05u", j);
                struct fuse_file_info fi = {0};
                double t = now_us();
                int x = k ? op->utimens(name, NULL, NULL) : op->create(name, 0644, &fi);
                sample(&r, now_us() - t);
                CHECK(x == 0);
                if (!k) CHECK(op->release(name, &fi) == 0);
            }
            run_end(&r);
        }
    }
}

static int cache_supported(uint64_t mib)
{
    if (!mib) return 1;
    ba_unmount();
    unlink(image);
    int r = ba_mount(image, mib);
    ba_unmount();
    return r == 0;
}

int main(int argc, char **argv)
{
    const char *out = NULL;
    int c;
    while ((c = getopt(argc, argv, "o:r:c:w:q")) != -1) {
        if (c == 'o') out = optarg;
        else if (c == 'w') groups = optarg;
        else if (c == 'r') reps = (unsigned)strtoul(optarg, NULL, 10);
        else if (c == 'q') quick = 1;
        else if (c == 'c') {
            ncaches = 0;
            for (char *s = strtok(optarg, ","); s && ncaches < 8; s = strtok(NULL, ","))
                caches[ncaches++] = strtoull(s, NULL, 10);
        } else { fprintf(stderr, "usage: fsbench [-o out.json] [-r reps] [-c 0,16,64] [-w groups] [-q]\n"); return 2; }
    }
    if (!reps) reps = 1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    op = ba_ops();
    P = ba_payload();
    char dir[] = "/tmp/stratumfs-bench-XXXXXX";
    CHECK(mkdtemp(dir));
    snprintf(image, sizeof image, "%s/bench.img", dir);
    struct utsname u;
    CHECK(uname(&u) == 0);
    if (out) {
        json = fopen(out, "w");
        CHECK(json);
        fprintf(json, "{\"environment\": {\"adapter\": \"%s\", \"revision\": \"%s\", \"machine\": \"%s\", "
                "\"kernel\": \"%s\", \"compiler\": \"%s\", \"cflags\": \"%s\", \"payload\": %" PRIu64 ", "
                "\"reps\": %u, \"quick\": %d, \"groups\": \"%s\", \"host_page_cache\": \"warm (not controlled)\", "
                "\"transport\": \"in-process calls of the FUSE operation table; no kernel\"},\n  \"runs\": [\n",
                ba_name(), BENCH_REV, u.machine, u.release, __VERSION__, BENCH_CFLAGS, P, reps, quick, groups);
    }
    printf("fsbench: %s (%s), %s, %u reps%s\n", ba_name(), BENCH_REV, u.machine, reps, quick ? ", quick" : "");
    uint64_t sizes[] = {1u << 20, 16u << 20};
    for (unsigned rep = 0; rep < reps; rep++) {
        if (group("file")) for (int i = 0; i < 2; i++) if (!quick || !i) w_file(sizes[i], rep);
        uint64_t es[] = {10, 100, 1000, 10000, 100000};
        if (group("frag")) for (int i = 0; i < 5; i++) if (!quick || es[i] <= 1000) w_fragmented(es[i], rep);
        for (unsigned k = 0; group("ws") && k < ncaches; k++) {
            if (!cache_supported(caches[k])) {
                if (!rep) printf("cache %" PRIu64 " MiB not supported by this revision; skipped\n", caches[k]);
                continue;
            }
            w_working_set(caches[k], rep);
        }
        if (group("meta")) w_metadata(rep);
        if (group("mount")) w_mount(rep);
        if (group("scale")) w_scale(rep);
    }
    ba_unmount();
    unlink(image);
    rmdir(dir);
    if (json) { fprintf(json, "\n  ]}\n"); fclose(json); }
    return 0;
}
