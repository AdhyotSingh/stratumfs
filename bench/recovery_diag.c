/* Recovery-cost diagnostics (Milestone 2): not a benchmark.
 *
 * Measures the three phases of mounting separately, on warm page cache:
 *   1. newest-block discovery (strand_open),
 *   2. committed-root lookup (read the newest block, then the COMMIT it names),
 *   3. metadata reconstruction (read the META chain, parse, validate),
 * while varying one parameter at a time:
 *   - G, trailing garbage bytes: random; "adversarial" (a header-damaged
 *     candidate every 16 bytes); "forged" (overlapping candidates with VALID
 *     salted header checksums, as someone who can read the image could make),
 *   - H, append history (image bytes) with a fixed live state,
 *   - M, live metadata (number of live files), and E, extents of one file.
 * Device counters (reads, bytes) come from strand_get_stats.
 *
 * Usage: recovery_diag [output.json]   (default: print tables only)
 */
#define _POSIX_C_SOURCE 200809L
#include "strand.h"
#include "check.h"
#include <sys/stat.h>
#define STRATUMFS_TEST
#include "../src/stratumfs.c"

#define SAMPLES 7
static char image[] = "/tmp/stratumfs-diag-XXXXXX";
static FILE *json;
static int first_row = 1;

static double now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}
static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}
static uint64_t image_bytes(void)
{
    struct stat st;
    CHECK(stat(image, &st) == 0);
    return (uint64_t)st.st_size;
}

static void fresh_fs(void)
{
    dispose(&state);
    if (device) strand_close(device);
    unlink(image);
    committed = NONE;
    device = strand_open(image, NULL, 0);
    CHECK(device);
    Node *root = calloc(1, sizeof *root);
    CHECK(root);
    root->path = strdup("/"); root->mode = S_IFDIR | 0755; root->ino = 1;
    state.nodes = root; state.nextino = 2; stamp(root);
    CHECK(save(&state) == 0);
}
/* Live state: `files` regular files of 10,000 bytes each, built directly
 * in memory and published with a single commit (each holds one extent). */
static void live_state(unsigned files)
{
    fresh_fs();
    static unsigned char chunkbuf[PAYLOAD];
    memset(chunkbuf, 'd', sizeof chunkbuf);
    uint64_t data;
    CHECK(append_block(DATA, NONE, chunkbuf, PAYLOAD, &data) == 0);
    for (unsigned i = 0; i < files; i++) {
        Node *n = calloc(1, sizeof *n);
        CHECK(n);
        char name[64];
        snprintf(name, sizeof name, "/file-%06u", i);
        n->path = strdup(name); n->mode = S_IFREG | 0644; n->ino = state.nextino++;
        n->size = 10000; n->count = 1; n->ext = malloc(sizeof *n->ext);
        CHECK(n->path && n->ext);
        n->ext[0] = (Extent){0, data};
        stamp(n);
        n->next = state.nodes; state.nodes = n;
    }
    CHECK(save(&state) == 0);
}
static void close_fs(void)
{
    dispose(&state);
    CHECK(strand_close(device) == 0);
    device = NULL;
}
/* Bitwise CRC-32, independent of the device's table implementation. */
static uint32_t crc_bits(uint32_t crc, const unsigned char *p, size_t n)
{
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return ~crc;
}
static void le32(unsigned char *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (unsigned char)(v >> (8 * i)); }
static void le64(unsigned char *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (unsigned char)(v >> (8 * i)); }
/* Forged garbage: repeated blocks, each holding N_FORGED headers 40 bytes
 * apart that claim maximum-size frames, with valid salted, offset-bound
 * header checksums, and the matching trailers one frame size later. Within
 * a block every candidate overlaps the first one examined. */
#define N_FORGED 1600
static void append_forged(uint64_t g)
{
    FILE *f = fopen(image, "r+b");
    CHECK(f);
    unsigned char sb[64];
    CHECK(fread(sb, 1, 64, f) == 64);
    CHECK(fseek(f, 0, SEEK_END) == 0);
    uint64_t base = (uint64_t)ftell(f), size = 32 + STRAND_MAX_BLOCK_SIZE + 8;
    uint64_t blk = size + 40u * N_FORGED;
    unsigned char *b = calloc(1, (size_t)blk), s16[16];
    CHECK(b);
    memcpy(s16, sb + 24, 8);
    for (uint64_t at = 0; at + blk <= g; at += blk) {
        memset(b, 0, (size_t)blk);
        for (int k = 0; k < N_FORGED; k++) {
            unsigned char *h = b + 40u * (size_t)k, *t = h + size - 8;
            le32(h, 0x4B4C4253); le32(h + 4, STRAND_MAX_BLOCK_SIZE); le64(h + 8, 2); le64(h + 16, 64);
            le64(s16 + 8, base + at + 40u * (uint64_t)k);
            le32(h + 28, crc_bits(crc_bits(0, s16, 16), h, 28));
            le32(t, (uint32_t)size); le32(t + 4, 0x444E4553);
        }
        CHECK(fwrite(b, 1, (size_t)blk, f) == blk);
    }
    free(b);
    CHECK(fclose(f) == 0);
}
static void append_garbage(uint64_t g, int adversarial)
{
    FILE *f = fopen(image, "ab");
    CHECK(f);
    uint64_t x = 0x9E3779B97F4A7C15u;
    unsigned char slot[16];
    for (uint64_t i = 0; i < g; i += 16) {
        if (adversarial) {
            unsigned char p[16] = {0x53, 0x42, 0x4C, 0x4B, 1, 0, 0, 0, 48, 0, 0, 0, 0x53, 0x45, 0x4E, 0x44};
            memcpy(slot, p, 16);
        } else {
            for (int k = 0; k < 16; k++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; slot[k] = (unsigned char)x; }
        }
        CHECK(fwrite(slot, 1, g - i < 16 ? (size_t)(g - i) : 16, f) > 0);
    }
    CHECK(fclose(f) == 0);
}

typedef struct {
    double discover_us, root_us, meta_us;
    strand_stats_t disc;
    uint64_t root_reads, meta_bytes, pages;
} mount_cost;

/* One measured mount: phase timings and device counters. */
static mount_cost measure_mount(void)
{
    mount_cost c = {0};
    committed = NONE;
    double t0 = now_us();
    /* The override lets forged rows (reported as corrupt) still be timed;
     * it does not change discovery work. */
    device = strand_open(image, NULL, STRAND_DISCARD_CORRUPT_TAIL);
    double t1 = now_us();
    CHECK(device);
    strand_get_stats(device, &c.disc);
    /* Phase 2 (as in load()): newest block, then the COMMIT it names. */
    unsigned char buf[STRAND_MAX_BLOCK_SIZE];
    Header h;
    ssize_t last = strand_last(device);
    CHECK(last > 0);
    CHECK(read_block((uint64_t)last, buf, &h) == 0);
    uint64_t root = h.type == COMMIT ? (uint64_t)last : h.root;
    CHECK(read_block(root, buf, &h) == 0 && h.type == COMMIT);
    double t2 = now_us();
    strand_stats_t s2;
    strand_get_stats(device, &s2);
    c.root_reads = 2; /* block reads */
    /* Phase 3: the full load() repeats phase 2 (2 reads) and adds the META
     * chain and parsing; its time minus phase 2 is the reconstruction. */
    double t3 = now_us();
    CHECK(load() == 0);
    double t4 = now_us();
    strand_stats_t s4;
    strand_get_stats(device, &s4);
    c.discover_us = t1 - t0;
    c.root_us = t2 - t1;
    c.meta_us = (t4 - t3) - c.root_us;
    if (c.meta_us < 0) c.meta_us = 0;
    /* Each whole-block strand_read is two preads (header, rest); load()
     * reads the newest block, the COMMIT and then M META pages. */
    c.pages = (s4.reads - s2.reads) / 2 - 2;
    c.meta_bytes = s4.bytes_read - s2.bytes_read;
    close_fs();
    return c;
}

static void report(const char *experiment, const char *param, uint64_t value, const char *note)
{
    double d[SAMPLES], r[SAMPLES], m[SAMPLES];
    mount_cost c = {0};
    for (int i = 0; i < SAMPLES; i++) {
        c = measure_mount();
        d[i] = c.discover_us; r[i] = c.root_us; m[i] = c.meta_us;
    }
    qsort(d, SAMPLES, sizeof *d, cmp_double);
    qsort(r, SAMPLES, sizeof *r, cmp_double);
    qsort(m, SAMPLES, sizeof *m, cmp_double);
    uint64_t img = image_bytes();
    printf("%-14s %-5s %9llu %10llu | %9.1f %9.1f | %4llu %9llu %8llu %5llu %8llu %9llu | %2llu %5.1f | %4llu %8.1f\n",
           experiment, param, (unsigned long long)value, (unsigned long long)img,
           d[SAMPLES / 2], d[SAMPLES - 1],
           (unsigned long long)c.disc.discovery_reads, (unsigned long long)c.disc.discovery_bytes_read,
           (unsigned long long)c.disc.discovery_candidates, (unsigned long long)c.disc.discovery_verified,
           (unsigned long long)c.disc.discovery_overlaps, (unsigned long long)c.disc.discovery_tail_bytes,
           (unsigned long long)c.root_reads, r[SAMPLES / 2],
           (unsigned long long)c.pages, m[SAMPLES / 2]);
    (void)note;
    if (json) {
        fprintf(json, "%s  {\"experiment\": \"%s\", \"%s\": %llu, \"image_bytes\": %llu, \"samples\": %d,\n"
                "   \"discovery_us\": {\"median\": %.1f, \"min\": %.1f, \"max\": %.1f},\n"
                "   \"discovery_reads\": %llu, \"discovery_bytes_read\": %llu, \"discovery_candidates\": %llu,\n"
                "   \"discovery_verified\": %llu, \"discovery_overlaps\": %llu,\n"
                "   \"tail_bytes\": %llu, \"root_lookup_reads\": %llu, \"root_lookup_us_median\": %.1f,\n"
                "   \"meta_pages\": %llu, \"meta_bytes_read\": %llu, \"reconstruction_us\": {\"median\": %.1f, \"min\": %.1f, \"max\": %.1f}}",
                first_row ? "" : ",\n", experiment, param, (unsigned long long)value, (unsigned long long)img, SAMPLES,
                d[SAMPLES / 2], d[0], d[SAMPLES - 1],
                (unsigned long long)c.disc.discovery_reads, (unsigned long long)c.disc.discovery_bytes_read,
                (unsigned long long)c.disc.discovery_candidates, (unsigned long long)c.disc.discovery_verified,
                (unsigned long long)c.disc.discovery_overlaps, (unsigned long long)c.disc.discovery_tail_bytes,
                (unsigned long long)c.root_reads, r[SAMPLES / 2], (unsigned long long)c.pages,
                (unsigned long long)c.meta_bytes, m[SAMPLES / 2], m[0], m[SAMPLES - 1]);
        first_row = 0;
    }
}

int main(int argc, char **argv)
{
    (void)operations;
    setvbuf(stdout, NULL, _IOLBF, 0);
    int fd = mkstemp(image);
    CHECK(fd >= 0);
    close(fd);
    if (argc > 1) {
        json = fopen(argv[1], "w");
        CHECK(json);
        fprintf(json, "{\"note\": \"Milestone 2 recovery diagnostics; warm page cache; %d samples per row\",\n"
                "\"rows\": [\n", SAMPLES);
    }
    printf("times in microseconds (median of %d; disc max = slowest sample); warm page cache\n", SAMPLES);
    printf("%-14s %-5s %9s %10s | %9s %9s | %4s %9s %8s %5s %8s %9s | %2s %5s | %4s %8s\n",
           "experiment", "param", "value", "image_B", "disc_med", "disc_max", "rds", "bytes",
           "cands", "verif", "overlaps", "tail_B", "rr", "root", "pgs", "recon_us");

    /* G: trailing garbage with a fixed live state (100 files). */
    uint64_t gs[] = {0, 64, 4096, 65536, 1u << 20, 8u << 20, 32u << 20};
    static const char *const kinds[] = {"garbage", "garbage-adv", "garbage-forged"};
    static const char *const notes[] = {"random bytes", "damaged-header candidate every 16 B",
                                        "overlapping valid-header candidates"};
    for (int kind = 0; kind < 3; kind++)
        for (size_t i = 0; i < sizeof gs / sizeof *gs; i++) {
            if (kind && gs[i] < 64) continue;
            if (kind == 2 && gs[i] < 131072) continue; /* one forged block is ~129 KB */
            live_state(100);
            close_fs();
            if (kind == 2) append_forged(gs[i]);
            else append_garbage(gs[i], kind);
            report(kinds[kind], "G", gs[i], notes[kind]);
        }

    /* H: history growth with the same live state (100 files): N metadata
     * updates (utimens: META + COMMIT each) and one data overwrite per 100. */
    unsigned hs[] = {0, 1000, 5000, 20000};
    for (size_t i = 0; i < sizeof hs / sizeof *hs; i++) {
        live_state(100);
        static char data[4096];
        memset(data, 'h', sizeof data);
        for (unsigned k = 0; k < hs[i]; k++) {
            if (k % 100 == 0) CHECK(fs_write("/file-000000", data, sizeof data, 0, NULL) == (int)sizeof data);
            else CHECK(fs_utimens("/file-000001", NULL, NULL) == 0);
        }
        close_fs();
        report("history", "ops", hs[i], "same live state");
    }

    /* M: live metadata size. */
    unsigned ms[] = {10, 100, 1000, 10000, 50000};
    for (size_t i = 0; i < sizeof ms / sizeof *ms; i++) {
        live_state(ms[i]);
        close_fs();
        report("live-meta", "files", ms[i], "");
    }
    /* E: extents of one file (sparse file, one shared DATA block). */
    unsigned es[] = {1000, 10000, 100000};
    for (size_t i = 0; i < sizeof es / sizeof *es; i++) {
        live_state(10);
        Node *n = by_path(&state, "/file-000000");
        CHECK(n);
        uint64_t addr = n->ext[0].address;
        free(n->ext);
        n->ext = malloc(es[i] * sizeof *n->ext);
        CHECK(n->ext);
        for (unsigned k = 0; k < es[i]; k++) n->ext[k] = (Extent){es[i] - 1 - k, addr}; /* reverse order */
        n->count = es[i];
        n->size = (uint64_t)es[i] * PAYLOAD;
        CHECK(save(&state) == 0);
        close_fs();
        report("extents", "E", es[i], "one file, extents stored in reverse order");
    }
    if (json) {
        fprintf(json, "\n]}\n");
        fclose(json);
    }
    unlink(image);
    return 0;
}
