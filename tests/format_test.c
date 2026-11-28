/* Portable-format tests: golden byte vectors, round trips, canonical
 * encoding, boundary values, truncation, invalid lengths and flags,
 * malformed references, format versions, and handling of images of
 * another format version (refused without modification and without
 * falling back to an older snapshot).
 *
 * The golden vectors were produced independently of the C encoder (by
 * Python's struct.pack('<Q', ...)) from the layout in docs/format.md. */
#include "fs.h"
#include "format.h"
#include "fuse_ops.h"
#include "namespace.h"
#include "snapshot.h"
#include "store.h"
#include "transaction.h"
#include "check.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static size_t unhex(const char *hex, unsigned char *out)
{
    size_t n = 0;
    for (; hex[0] && hex[1]; hex += 2) {
        unsigned v;
        CHECK(sscanf(hex, "%2x", &v) == 1);
        out[n++] = (unsigned char)v;
    }
    return n;
}

/* nextino 0x0102030405060708, two nodes in list order:
 *   ino 3, 0100644, size 2*PAYLOAD+1, mtime (INT64_MAX, 999999999),
 *     ctime (0, 0), "/a", extents (0, 0x1122334455667788), (2, 64)
 *   ino 1, 040755, size 0, mtime (1700000000, 5),
 *     ctime (1700000001, 999999999), "/", no extents */
static const char golden_snapshot[] =
    "080706050403020102000000000000000300000000000000a481000000000000"
    "b1ff010000000000ffffffffffffff7fffc99a3b000000000000000000000000"
    "0000000000000000020000000000000002000000000000000000000000000000"
    "2f61000000000000000088776655443322110200000000000000400000000000"
    "00000100000000000000ed41000000000000000000000000000000f153650000"
    "0000050000000000000001f1536500000000ffc99a3b00000000010000000000"
    "0000000000000000000000000000000000002f";
/* DATA header: root 0x0102030405060708, next NONE, used PAYLOAD. */
static const char golden_header[] =
    "535452415446533101000000000000000807060504030201ffffffffffffffffd8ff000000000000";

static Node *mknode(State *s, uint64_t ino, mode_t mode, uint64_t size, const char *path)
{
    Node *n = calloc(1, sizeof *n);
    CHECK(n && (n->path = strdup(path)));
    n->ino = ino; n->mode = mode; n->size = size;
    n->next = s->nodes; s->nodes = n;
    return n;
}
static void golden_state(State *s)
{
    memset(s, 0, sizeof *s);
    s->nextino = UINT64_C(0x0102030405060708);
    Node *root = mknode(s, 1, S_IFDIR | 0755, 0, "/");
    root->mtime = (struct timespec){1700000000, 5};
    root->ctime = (struct timespec){1700000001, 999999999};
    Node *a = mknode(s, 3, S_IFREG | 0644, 2 * PAYLOAD + 1, "/a");
    a->mtime = (struct timespec){INT64_MAX, 999999999};
    a->ext = malloc(2 * sizeof *a->ext);
    CHECK(a->ext);
    a->ext[0] = (Extent){0, UINT64_C(0x1122334455667788)};
    a->ext[1] = (Extent){2, 64};
    a->count = 2;
}
static int same_node(const Node *x, const Node *y)
{
    return x->ino == y->ino && x->mode == y->mode && x->size == y->size &&
           x->mtime.tv_sec == y->mtime.tv_sec && x->mtime.tv_nsec == y->mtime.tv_nsec &&
           x->ctime.tv_sec == y->ctime.tv_sec && x->ctime.tv_nsec == y->ctime.tv_nsec &&
           !strcmp(x->path, y->path) && x->count == y->count &&
           (!x->count || !memcmp(x->ext, y->ext, x->count * sizeof *x->ext));
}

static void integer_test(void)
{
    static const struct { uint64_t v; const char *hex; } cases[] = {
        {0, "0000000000000000"}, {1, "0100000000000000"}, {0xff, "ff00000000000000"},
        {0x100, "0001000000000000"}, {UINT64_C(0x0102030405060708), "0807060504030201"},
        {INT64_MAX, "ffffffffffffff7f"}, {UINT64_C(1) << 63, "0000000000000080"},
        {UINT64_MAX, "ffffffffffffffff"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        unsigned char want[8], got[10] = {0};
        CHECK(unhex(cases[i].hex, want) == 8);
        fmt_put64(got + 1, cases[i].v);           /* unaligned destination */
        CHECK(!memcmp(got + 1, want, 8) && got[0] == 0 && got[9] == 0);
        CHECK(fmt_get64(got + 1) == cases[i].v);
    }
}

static void header_test(void)
{
    unsigned char want[HEADER_SIZE], got[HEADER_SIZE + 1];
    CHECK(unhex(golden_header, want) == HEADER_SIZE);
    Header h = {0, DATA, UINT64_C(0x0102030405060708), NONE, PAYLOAD}, d;
    fmt_encode_header(got + 1, &h);
    CHECK(!memcmp(got + 1, want, HEADER_SIZE));
    unsigned char version = 0;
    CHECK(fmt_decode_header(got + 1, &d, &version) == 0 && version == '1');
    CHECK(d.type == DATA && d.root == h.root && d.next == NONE && d.used == PAYLOAD);
    /* Another StratumFS format version: recognized, refused. */
    for (int v = 0; v < 256; v++) {
        if (v == '1') continue;
        memcpy(got, want, HEADER_SIZE); got[7] = (unsigned char)v;
        CHECK(fmt_decode_header(got, &d, &version) == -ENOTSUP && version == v);
    }
    /* Not a StratumFS block at all. */
    for (int i = 0; i < 7; i++) {
        memcpy(got, want, HEADER_SIZE); got[i] ^= 0x01;
        CHECK(fmt_decode_header(got, &d, &version) == -EIO);
    }
}

static void golden_snapshot_test(void)
{
    static unsigned char want[512];
    size_t n = unhex(golden_snapshot, want);
    CHECK(n == 211);
    State s, d;
    golden_state(&s);
    unsigned char *p; size_t size;
    CHECK(fmt_encode_snapshot(&s, &p, &size) == 0);
    CHECK(size == n && !memcmp(p, want, n));
    /* Deterministic: the same state encodes to the same bytes. */
    unsigned char *q; size_t qsize;
    CHECK(fmt_encode_snapshot(&s, &q, &qsize) == 0 && qsize == size && !memcmp(p, q, size));
    free(q);
    /* Decode (also through full semantic validation) and re-encode. */
    CHECK(fmt_decode_snapshot(want, n, &d) == 0);
    CHECK(d.nextino == s.nextino);
    const Node *x = s.nodes, *y = d.nodes;
    for (; x && y; x = x->next, y = y->next) CHECK(same_node(x, y));
    CHECK(!x && !y);
    CHECK(fmt_encode_snapshot(&d, &q, &qsize) == 0 && qsize == n && !memcmp(q, want, n));
    free(q);
    state_dispose(&d);
    CHECK(snapshot_decode(want, n, &d) == 0);
    state_dispose(&d);
    /* Every truncation fails, never reads past the end, and frees all. */
    for (size_t k = 0; k < n; k++) {
        unsigned char *t = malloc(k ? k : 1);
        CHECK(t);
        memcpy(t, want, k);
        CHECK(fmt_decode_snapshot(t, k, &d) == -EIO && !d.nodes);
        free(t);
    }
    /* Trailing bytes are invalid. */
    unsigned char longer[512];
    memcpy(longer, want, n); longer[n] = 0;
    CHECK(fmt_decode_snapshot(longer, n + 1, &d) == -EIO);
    free(p);
    state_dispose(&s);
}

/* Field offsets within the golden stream. */
#define NODE0 16                         /* the "/a" record */
#define NODE1 (16 + 80 + 2 + 32)         /* the "/" record */
static int decode_with(size_t at, uint64_t value, int semantic)
{
    static unsigned char buf[512];
    size_t n = unhex(golden_snapshot, buf);
    fmt_put64(buf + at, value);
    State d;
    int r = semantic ? snapshot_decode(buf, n, &d) : fmt_decode_snapshot(buf, n, &d);
    if (!r) state_dispose(&d);
    return r;
}

static void boundary_test(void)
{
    /* nextino and inode numbers: full 64-bit range. */
    CHECK(decode_with(0, UINT64_MAX, 1) == 0);
    /* Node count: one too many, one too few (trailing bytes), huge. */
    CHECK(decode_with(8, 3, 0) == -EIO && decode_with(8, 1, 0) == -EIO && decode_with(8, UINT64_MAX, 0) == -EIO);
    /* Mode: the largest encodable value is accepted by the decoder; one more
     * is not. Symlinks and other types fail validation. */
    CHECK(decode_with(NODE0 + 8, FMT_MODE_MAX, 0) == 0);
    CHECK(decode_with(NODE0 + 8, FMT_MODE_MAX + 1, 0) == -EIO);
    CHECK(decode_with(NODE0 + 8, 0120777, 1) == -EIO);
    /* Size: INT64_MAX is the limit (extents stay within it). */
    CHECK(decode_with(NODE0 + 16, (uint64_t)INT64_MAX, 1) == 0);
    CHECK(decode_with(NODE0 + 16, (uint64_t)INT64_MAX + 1, 0) == -EIO);
    CHECK(decode_with(NODE0 + 16, 2 * PAYLOAD, 1) == -EIO);   /* extent 2 past EOF */
    /* Timestamps: seconds are signed and must be >= 0; ns < 10^9. */
    for (size_t f = 24; f <= 40; f += 16) {
        CHECK(decode_with(NODE0 + f, (uint64_t)INT64_MAX, 0) == 0);
        CHECK(decode_with(NODE0 + f, (uint64_t)INT64_MAX + 1, 0) == -EIO);
        CHECK(decode_with(NODE0 + f, UINT64_MAX, 0) == -EIO);      /* -1 */
        CHECK(decode_with(NODE0 + f + 8, FMT_NSEC_MAX, 0) == 0);
        CHECK(decode_with(NODE0 + f + 8, FMT_NSEC_MAX + 1, 0) == -EIO);
    }
    /* Path length: 0, longer than the stream, over MAX_PATH, huge. */
    CHECK(decode_with(NODE0 + 56, 0, 0) == -EIO);
    CHECK(decode_with(NODE0 + 56, 200, 0) == -EIO);
    CHECK(decode_with(NODE0 + 56, MAX_PATH + 1, 0) == -EIO);
    CHECK(decode_with(NODE0 + 56, UINT64_MAX, 0) == -EIO);
    /* Extent count: more than the bytes left, overflowing sizes. */
    CHECK(decode_with(NODE0 + 64, 3, 0) == -EIO);
    CHECK(decode_with(NODE0 + 64, SIZE_MAX / sizeof(Extent) + 1, 0) == -EIO);
    CHECK(decode_with(NODE0 + 64, UINT64_MAX, 0) == -EIO);
    CHECK(decode_with(NODE0 + 64, UINT64_MAX / 16 + 1, 0) == -EIO);
    /* Reserved flags: every bit is unsupported, in either record. */
    for (int bit = 0; bit < 64; bit++) {
        CHECK(decode_with(NODE0 + 72, UINT64_C(1) << bit, 0) == -EIO);
        CHECK(decode_with(NODE1 + 72, UINT64_C(1) << bit, 0) == -EIO);
    }
    /* Malformed block references: NONE as a DATA address; a duplicate
     * chunk index. (A reference to a missing or non-DATA block is detected
     * on access: fs_test bad_reference_test.) */
    CHECK(decode_with(NODE0 + 80 + 2 + 8, NONE, 1) == -EIO);
    CHECK(decode_with(NODE0 + 80 + 2 + 16, 0, 1) == -EIO);
}

/* The largest metadata a snapshot may hold: a MAX_PATH-byte path of
 * 255-byte components, and a file of many extents. */
static void limits_test(void)
{
    State s = {0}, d;
    s.nextino = 100;
    Node *root = mknode(&s, 1, S_IFDIR | 0755, 0, "/");
    (void)root;
    char path[MAX_PATH + 1] = "";
    uint64_t ino = 2;
    for (int level = 0; level < 15; level++) {
        size_t len = strlen(path);
        path[len] = '/'; memset(path + len + 1, 'a' + level, 255); path[len + 256] = 0;
        mknode(&s, ino++, S_IFDIR | 0755, 0, path);
    }
    size_t len = strlen(path);
    path[len] = '/'; memset(path + len + 1, 'z', 254); path[len + 255] = 0;
    CHECK(strlen(path) == MAX_PATH);
    Node *f = mknode(&s, ino++, S_IFREG | 0644, 0, path);
    const size_t E = 100000;
    f->ext = malloc(E * sizeof *f->ext);
    CHECK(f->ext);
    for (size_t k = 0; k < E; k++) f->ext[k] = (Extent){k, 64 + k};
    f->count = E; f->size = E * PAYLOAD;
    unsigned char *p, *q; size_t size, qsize;
    CHECK(fmt_encode_snapshot(&s, &p, &size) == 0);
    /* prefix, 17 node records, paths ("/", 15 directories of 256 * k
     * bytes, the file), extents */
    CHECK(size == 16 + 17 * 80 + 1 + 256 * (15 * 16 / 2) + MAX_PATH + E * 16);
    CHECK(snapshot_decode(p, size, &d) == 0);
    CHECK(fmt_encode_snapshot(&d, &q, &qsize) == 0 && qsize == size && !memcmp(p, q, size));
    state_dispose(&d); free(p); free(q);
    /* One byte more is refused by the encoder (a published snapshot must
     * load), and by the decoder. */
    char *longer = malloc(MAX_PATH + 2);
    CHECK(longer);
    memcpy(longer, path, MAX_PATH); longer[MAX_PATH] = 'z'; longer[MAX_PATH + 1] = 0;
    free(f->path); f->path = longer;
    CHECK(fmt_encode_snapshot(&s, &p, &size) == -EINVAL);
    state_dispose(&s);
}

/* The encoder never writes a value the decoder rejects. */
static void encoder_refusal_test(void)
{
    State s;
    unsigned char *p; size_t size;
    struct timespec bad[] = {{-1, 0}, {0, -1}, {0, 1000000000}, {INT64_MIN, 0}};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        for (int field = 0; field < 2; field++) {
            golden_state(&s);
            if (field) s.nodes->ctime = bad[i]; else s.nodes->mtime = bad[i];
            CHECK(fmt_encode_snapshot(&s, &p, &size) == -EINVAL && p == NULL);
            state_dispose(&s);
        }
    }
}

/* ---- images ---- */

static char image[64];
static void new_image(void)
{
    if (image[0]) unlink(image);
    snprintf(image, sizeof image, "/tmp/stratumfs-format-XXXXXX");
    int fd = mkstemp(image);
    CHECK(fd >= 0);
    close(fd);
}
static uint64_t file_digest(void)
{
    int fd = open(image, O_RDONLY);
    CHECK(fd >= 0);
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    unsigned char buf[65536];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0)
        for (ssize_t i = 0; i < n; i++) { h ^= buf[i]; h *= UINT64_C(0x100000001b3); }
    CHECK(n == 0);
    close(fd);
    return h;
}
/* Append a block exactly as store_append would, but with format version
 * byte `v` (a stand-in for an image written by a future StratumFS). */
static uint64_t append_version(strand_t *dev, unsigned char v, uint64_t type, uint64_t root, uint64_t next,
                               const void *payload, size_t size)
{
    unsigned char buf[STRAND_MAX_BLOCK_SIZE];
    Header h = {0, type, root, next, size};
    fmt_encode_header(buf, &h);
    buf[7] = v;
    if (size) memcpy(buf + HEADER_SIZE, payload, size);
    ssize_t off = strand_append(dev, buf, HEADER_SIZE + size);
    CHECK(off > 0);
    return (uint64_t)off;
}

static void unsupported_version_test(void)
{
    static const unsigned char versions[] = {'0', '2', '9', 0, 0xff};
    for (size_t i = 0; i < sizeof versions; i++) {
        for (int where = 0; where < 3; where++) {
            /* A valid image with two commits, then a block of another
             * version: as the newest COMMIT (0), as the newest staged block
             * naming the current root (1), or as a META page of an
             * otherwise valid newest COMMIT (2). */
            new_image();
            CHECK(fs_mount(image, NULL, 0) == 0);
            CHECK(fs_mkdir("/kept", 0755) == 0);
            uint64_t root = fs_committed();
            strand_t *dev = store_device(fs_store());
            if (where == 0) append_version(dev, versions[i], COMMIT, root, root, NULL, 0);
            if (where == 1) append_version(dev, versions[i], DATA, root, NONE, "x", 1);
            if (where == 2) {
                uint64_t meta = append_version(dev, versions[i], META, root, NONE, "y", 1);
                uint64_t c;
                CHECK(store_append(fs_store(), COMMIT, root, meta, NULL, 0, &c) == 0);
            }
            CHECK(fs_close() == 0);
            uint64_t before = file_digest();
            for (unsigned flags = 0; flags <= STRAND_DISCARD_CORRUPT_TAIL; flags += STRAND_DISCARD_CORRUPT_TAIL) {
                /* Refused, also with the override; never the older snapshot,
                 * never formatted over; the image is unchanged. */
                CHECK(fs_mount(image, NULL, flags) == -ENOTSUP);
                CHECK(!fs_live()->nodes && fs_committed() == NONE);
                CHECK(file_digest() == before);
            }
        }
    }
    /* A foreign (non-StratumFS) newest block is corruption, not a version. */
    new_image();
    CHECK(fs_mount(image, NULL, 0) == 0);
    unsigned char junk[64] = "NOTSTRAT";
    CHECK(strand_append(store_device(fs_store()), junk, sizeof junk) > 0);
    CHECK(fs_close() == 0);
    CHECK(fs_mount(image, NULL, 0) == -EIO);
    unlink(image);
}

/* utimens with a time the format cannot represent fails cleanly instead of
 * publishing a snapshot that could never be mounted again. */
static void unrepresentable_time_test(void)
{
    new_image();
    CHECK(fs_mount(image, NULL, 0) == 0);
    CHECK(fs_create("/t", 0644, NULL) == 0);
    struct timespec tv[2] = {{0, UTIME_OMIT}, {-1, 0}};
    uint64_t root = fs_committed();
    CHECK(fs_utimens("/t", tv, NULL) == -EINVAL && fs_committed() == root);
    tv[1] = (struct timespec){0, 1000000000};
    CHECK(fs_utimens("/t", tv, NULL) == -EINVAL && fs_committed() == root);
    tv[1] = (struct timespec){0, 0};                 /* the epoch is fine */
    CHECK(fs_utimens("/t", tv, NULL) == 0);
    tv[1] = (struct timespec){INT64_MAX, 999999999};
    CHECK(fs_utimens("/t", tv, NULL) == 0);
    CHECK(fs_close() == 0);
    CHECK(fs_mount(image, NULL, 0) == 0);
    Node *n = ns_by_path(fs_live(), "/t");
    CHECK(n && n->mtime.tv_sec == INT64_MAX && n->mtime.tv_nsec == 999999999);
    CHECK(fs_close() == 0);
    unlink(image);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    integer_test();
    printf("ok   little-endian integers: known bytes, boundaries, unaligned buffers\n");
    header_test();
    printf("ok   block header: golden vector, round trip, 255 other versions, foreign magic\n");
    golden_snapshot_test();
    printf("ok   snapshot: golden vector, deterministic, canonical round trip, every truncation\n");
    boundary_test();
    printf("ok   field boundaries, invalid lengths, overflow, reserved flags, bad references\n");
    limits_test();
    printf("ok   maximum metadata: %d-byte path, 100,000 extents\n", MAX_PATH);
    encoder_refusal_test();
    unrepresentable_time_test();
    printf("ok   encoder refuses unrepresentable values; utimens rejects them with EINVAL\n");
    unsupported_version_test();
    printf("ok   other format versions refused at mount (also with the override), image unchanged\n");
    puts("PASS: format");
    return 0;
}
