/* Tests for the append-only strand device (device/strand.c).
 *
 * Malformed images are produced here, deterministically, with an independent
 * bit-at-a-time CRC-32 so that forged frames can carry valid checksums. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE /* macOS hides mkdtemp under strict POSIX; no effect on Linux */
#include "strand.h"
#include "check.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char dir[] = "/tmp/strand-test-XXXXXX";
static char path[256];

static void fresh(const char *name)
{
    snprintf(path, sizeof path, "%s/%s", dir, name);
    unlink(path);
}
static off_t file_size(void)
{
    struct stat st;
    return stat(path, &st) ? -1 : st.st_size;
}
static void fill(unsigned char *b, size_t n, unsigned seed)
{
    for (size_t i = 0; i < n; i++) b[i] = (unsigned char)(seed * 131 + i * 7 + (i >> 8));
}
/* Append, retrying EIO a bounded number of times. */
static ssize_t append_retry(strand_t *d, const void *b, size_t n)
{
    ssize_t r = -1;
    for (int i = 0; i < 64; i++) {
        r = strand_append(d, b, n);
        if (r >= 0 || errno != EIO) break;
    }
    return r;
}
static unsigned char *slurp(size_t *n)
{
    off_t sz = file_size();
    CHECK(sz >= 0);
    unsigned char *b = malloc((size_t)sz + 1);
    int fd = open(path, O_RDONLY);
    CHECK(b && fd >= 0 && read(fd, b, (size_t)sz) == (ssize_t)sz);
    close(fd);
    *n = (size_t)sz;
    return b;
}
static void spit(const unsigned char *b, size_t n)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && write(fd, b, n) == (ssize_t)n);
    close(fd);
}
static void xor_byte(off_t at, unsigned char mask)
{
    int fd = open(path, O_RDWR);
    unsigned char c;
    CHECK(fd >= 0 && pread(fd, &c, 1, at) == 1);
    c ^= mask;
    CHECK(pwrite(fd, &c, 1, at) == 1);
    close(fd);
}
static void append_raw(const void *b, size_t n)
{
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT, 0644);
    CHECK(fd >= 0 && write(fd, b, n) == (ssize_t)n);
    close(fd);
}
static strand_t *open_ok(unsigned flags)
{
    strand_t *d = strand_open(path, NULL, flags);
    if (!d) fprintf(stderr, "strand_open(%s): %s\n", path, strerror(errno));
    CHECK(d);
    return d;
}
static int open_errno(unsigned flags)
{
    errno = 0;
    strand_t *d = strand_open(path, NULL, flags);
    if (d) { strand_close(d); return 0; }
    return errno;
}

/* Independent CRC-32 (bitwise) and little-endian helpers for forging. */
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
static uint64_t image_salt(void)
{
    size_t n;
    unsigned char *b = slurp(&n);
    uint64_t s = 0;
    for (int i = 7; i >= 0; i--) s = (s << 8) | b[24 + i];
    free(b);
    return s;
}
static void fix_superblock_crc(unsigned char *sb) { le32(sb + 60, crc_bits(0, sb, 60)); }
/* Forge a frame for offset off with arbitrary header fields but valid
 * checksums. Returns its size; payload_len bytes of payload are used. */
static size_t forge(unsigned char *out, uint64_t salt, uint64_t off, uint32_t len_field,
                    uint64_t seq, uint64_t prev, const unsigned char *payload, size_t payload_len)
{
    size_t size = ((32 + payload_len + 7) & ~(size_t)7) + 8;
    memset(out, 0, size);
    unsigned char s[16];
    le64(s, salt);
    le32(out, 0x4B4C4253);
    le32(out + 4, len_field);
    le64(out + 8, seq);
    le64(out + 16, prev);
    le32(out + 24, crc_bits(crc_bits(0, s, 8), payload, payload_len));
    le64(s + 8, off);
    le32(out + 28, crc_bits(crc_bits(0, s, 16), out, 28));
    memcpy(out + 32, payload, payload_len);
    le32(out + size - 8, (uint32_t)size);
    le32(out + size - 4, 0x444E4553);
    return size;
}

static void test_basic(void)
{
    fresh("basic");
    strand_t *d = open_ok(0);
    errno = 0; CHECK(strand_last(d) == -1 && errno == ENOENT);
    errno = 0; CHECK(strand_append(d, "x", 0) == -1 && errno == EINVAL);
    static unsigned char big[STRAND_MAX_BLOCK_SIZE + 1], got[STRAND_MAX_BLOCK_SIZE];
    errno = 0; CHECK(strand_append(d, big, sizeof big) == -1 && errno == EINVAL);

    ssize_t a = strand_append(d, "a", 1);
    fill(big, STRAND_MAX_BLOCK_SIZE, 1);
    ssize_t b = strand_append(d, big, STRAND_MAX_BLOCK_SIZE);
    ssize_t c = strand_append(d, "hello", 5);
    CHECK(a > 0 && b > a && c > b);
    CHECK(strand_last(d) == c);
    CHECK(strand_read(d, (uint64_t)a, got, sizeof got) == 1 && got[0] == 'a');
    CHECK(strand_read(d, (uint64_t)b, got, sizeof got) == STRAND_MAX_BLOCK_SIZE);
    CHECK(!memcmp(got, big, STRAND_MAX_BLOCK_SIZE));
    CHECK(strand_block_size(d, (uint64_t)c) == 5);
    errno = 0; CHECK(strand_read(d, (uint64_t)c, got, 4) == -1 && errno == ERANGE);
    errno = 0; CHECK(strand_read(d, (uint64_t)c, got, 0) == -1 && errno == ERANGE);
    CHECK(strand_read(d, (uint64_t)c, got, 5) == 5 && !memcmp(got, "hello", 5));
    /* Offsets the device did not return are not blocks. */
    uint64_t bogus[] = {0, 1, 8, (uint64_t)a + 8, (uint64_t)b + 64, (uint64_t)c + 4096,
                        UINT64_MAX, UINT64_MAX - 7, (uint64_t)1 << 62};
    for (size_t i = 0; i < sizeof bogus / sizeof *bogus; i++) {
        errno = 0;
        CHECK(strand_read(d, bogus[i], got, sizeof got) == -1);
        CHECK(errno == EINVAL || errno == EBADMSG);
    }
    CHECK(strand_prev(d, (uint64_t)c) == b && strand_prev(d, (uint64_t)b) == a);
    errno = 0; CHECK(strand_prev(d, (uint64_t)a) == -1 && errno == ENOENT);
    CHECK(strand_close(d) == 0);

    d = open_ok(0);
    CHECK(strand_last(d) == c);
    CHECK(strand_read(d, (uint64_t)b, got, sizeof got) == STRAND_MAX_BLOCK_SIZE);
    CHECK(!memcmp(got, big, STRAND_MAX_BLOCK_SIZE));
    ssize_t e = strand_append(d, "after-reopen", 12);
    CHECK(e > c && strand_prev(d, (uint64_t)e) == c);
    CHECK(strand_close(d) == 0);
}

/* Faults leave torn garbage but never blocks; the same seed reproduces the
 * same offsets; reopen finds the newest block past trailing garbage. */
static void test_faults(void)
{
    enum { N = 300 };
    static ssize_t off[2][N];
    unsigned char buf[3000], got[3000];
    int saw_fault = 0;
    for (int run = 0; run < 2; run++) {
        fresh(run ? "faults-b" : "faults-a");
        strand_faults_t f = {.fault_rate = 0.5, .seed = 42};
        strand_t *d = strand_open(path, &f, 0);
        CHECK(d);
        for (int i = 0; i < N; i++) {
            size_t n = 1 + (size_t)(i * 37 % (int)sizeof buf);
            fill(buf, n, (unsigned)i);
            ssize_t r = strand_append(d, buf, n);
            if (r < 0) { CHECK(errno == EIO); saw_fault = 1; r = append_retry(d, buf, n); }
            CHECK(r > 0);
            off[run][i] = r;
        }
        /* End the image with failed appends (garbage after the last block). */
        int failed = 0;
        for (int tries = 0; tries < 64 && !failed; tries++) failed = strand_append(d, buf, sizeof buf) < 0;
        CHECK(failed && !strand_poisoned(d));
        CHECK(strand_close(d) == 0);
        d = open_ok(0);
        CHECK(strand_last(d) >= off[run][N - 1]);
        for (int i = 0; i < N; i++) {
            size_t n = 1 + (size_t)(i * 37 % (int)sizeof buf);
            fill(buf, n, (unsigned)i);
            CHECK(strand_read(d, (uint64_t)off[run][i], got, sizeof got) == (ssize_t)n);
            CHECK(!memcmp(got, buf, n));
            if (i) CHECK(strand_prev(d, (uint64_t)off[run][i]) == off[run][i - 1]);
        }
        CHECK(strand_close(d) == 0);
    }
    CHECK(saw_fault);
    CHECK(!memcmp(off[0], off[1], sizeof off[0]));
}

static void crash_child(int torn)
{
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        strand_faults_t f = {.crash_at = 1, .crash_torn = torn};
        strand_t *d = strand_open(path, &f, 0);
        if (!d) _exit(2);
        unsigned char b[10000];
        fill(b, sizeof b, 99);
        strand_append(d, b, sizeof b);
        _exit(3); /* not reached: the append kills the process */
    }
    int st;
    CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
}

static void test_crash(void)
{
    for (int torn = 0; torn <= 1; torn++) {
        fresh(torn ? "crash-torn" : "crash-after");
        strand_t *d = open_ok(0);
        ssize_t a = strand_append(d, "committed", 9);
        CHECK(a > 0 && strand_close(d) == 0);
        off_t before = file_size();
        crash_child(torn);
        CHECK(file_size() > before); /* the crashed append reached the file */
        d = open_ok(0);
        ssize_t last = strand_last(d);
        unsigned char got[10000], want[10000];
        fill(want, sizeof want, 99);
        if (torn) {
            CHECK(last == a); /* the torn frame is not a block */
        } else {
            CHECK(last > a && strand_prev(d, (uint64_t)last) == a);
            CHECK(strand_read(d, (uint64_t)last, got, sizeof got) == 10000);
            CHECK(!memcmp(got, want, sizeof want));
        }
        ssize_t b = strand_append(d, "next", 4);
        CHECK(b > last && strand_prev(d, (uint64_t)b) == last);
        CHECK(strand_close(d) == 0);
        d = open_ok(0);
        CHECK(strand_last(d) == b);
        CHECK(strand_read(d, (uint64_t)b, got, sizeof got) == 4 && !memcmp(got, "next", 4));
        CHECK(strand_close(d) == 0);
    }
}

/* Image with blocks a (4 KiB), b (4 KiB), c ("tail"); offsets returned. */
static void three_blocks(const char *name, ssize_t *a, ssize_t *b, ssize_t *c)
{
    fresh(name);
    strand_t *d = open_ok(0);
    unsigned char buf[4096];
    fill(buf, sizeof buf, 5);
    *a = strand_append(d, buf, sizeof buf);
    fill(buf, sizeof buf, 6);
    *b = strand_append(d, buf, sizeof buf);
    *c = strand_append(d, "tail", 4);
    CHECK(*a > 0 && *b > *a && *c > *b && strand_close(d) == 0);
}

/* The recovery policy for damage near the tail (docs/reliability.md). */
static void test_corruption_policy(void)
{
    ssize_t a, b, c;
    unsigned char got[4096];
    three_blocks("policy", &a, &b, &c);
    size_t n;
    unsigned char *orig = slurp(&n);

    /* Detected: newest frame complete, payload damaged. Strict open refuses;
     * the explicit override mounts the newest intact block and says so. */
    xor_byte(c + 33, 0x01);
    CHECK(open_errno(0) == ENOTRECOVERABLE);
    strand_t *d = open_ok(STRAND_DISCARD_CORRUPT_TAIL);
    CHECK(strand_last(d) == b && strand_discarded_tail(d) == (uint64_t)c);
    ssize_t e = strand_append(d, "new", 3); /* continues after the damage */
    CHECK(e > c && strand_prev(d, (uint64_t)e) == b && strand_close(d) == 0);
    d = open_ok(0); /* damage is no longer at the tail */
    CHECK(strand_last(d) == e && strand_discarded_tail(d) == 0);
    errno = 0; CHECK(strand_read(d, (uint64_t)c, got, sizeof got) == -1);
    CHECK(strand_close(d) == 0);
    spit(orig, n);

    /* Detected: newest frame's header damaged in a field other than its
     * links (sequence byte 9 keeps prev intact; checksum field). */
    xor_byte(c + 12, 0x40);
    CHECK(open_errno(0) == ENOTRECOVERABLE);
    spit(orig, n);
    xor_byte(c + 28, 0xFF);
    CHECK(open_errno(0) == ENOTRECOVERABLE);
    spit(orig, n);

    /* Ambiguous (documented): damage that removes the evidence that the
     * newest frame was completely written: trailer, header magic, length,
     * or both link fields. Indistinguishable from a torn append. */
    off_t c_end = file_size();
    off_t ambiguous[] = {c_end - 1, c_end - 6, c, c + 4};
    for (size_t i = 0; i < sizeof ambiguous / sizeof *ambiguous; i++) {
        xor_byte(ambiguous[i], 0x10);
        d = open_ok(0);
        CHECK(strand_last(d) == b);
        CHECK(strand_close(d) == 0);
        spit(orig, n);
    }
    xor_byte(c + 8, 0x10);  /* seq */
    xor_byte(c + 16, 0x10); /* prev */
    d = open_ok(0);
    CHECK(strand_last(d) == b && strand_close(d) == 0);
    spit(orig, n);

    /* Older blocks: discovery does not depend on them; reads detect damage. */
    xor_byte(b + 32 + 100, 0x01);
    xor_byte(a + 9, 0x01);
    d = open_ok(0);
    CHECK(strand_last(d) == c);
    errno = 0; CHECK(strand_read(d, (uint64_t)b, got, sizeof got) == -1 && errno == EBADMSG);
    errno = 0; CHECK(strand_read(d, (uint64_t)a, got, sizeof got) == -1 && errno == EBADMSG);
    CHECK(strand_close(d) == 0);
    spit(orig, n);

    /* Trailing garbage, including a byte-exact copy of an earlier frame that
     * ends exactly at end-of-file: not a block, and not corruption evidence
     * (its links do not continue the chain). */
    unsigned char junk[24];
    memset(junk, 0xEE, sizeof junk);
    append_raw(junk, sizeof junk);
    append_raw(orig + a, (size_t)(b - a));
    d = open_ok(0);
    CHECK(strand_last(d) == c);
    ssize_t f = strand_append(d, "ok", 2);
    CHECK(f > c && strand_close(d) == 0);
    d = open_ok(0);
    CHECK(strand_last(d) == f && strand_prev(d, (uint64_t)f) == c);
    CHECK(strand_close(d) == 0);
    free(orig);

    /* With no valid block at all, any complete-but-corrupt frame is
     * corruption: the device must not look empty (which would let the file
     * system format over the image). */
    fresh("single");
    d = open_ok(0);
    ssize_t only = strand_append(d, "only block", 10);
    CHECK(only > 0 && strand_close(d) == 0);
    xor_byte(only + 34, 0x01);
    CHECK(open_errno(0) == ENOTRECOVERABLE);
}

/* An append torn at any byte leaves the previous block as the newest. */
static void test_torn_cuts(void)
{
    static unsigned char big[STRAND_MAX_BLOCK_SIZE];
    fill(big, sizeof big, 3);
    size_t lens[] = {1, 100, STRAND_MAX_BLOCK_SIZE};
    unsigned cuts = 0;
    for (size_t k = 0; k < sizeof lens / sizeof *lens; k++) {
        fresh("torn");
        strand_t *d = open_ok(0);
        ssize_t prev = strand_append(d, "previous", 8);
        ssize_t last = strand_append(d, big, lens[k]);
        CHECK(prev > 0 && last > prev && strand_close(d) == 0);
        size_t n;
        unsigned char *img = slurp(&n);
        size_t frame = n - (size_t)last;
        /* Every cut for small frames; for the 64 KiB frame, the first and
         * last 64 bytes exhaustively and every 509th byte in between. */
        for (size_t cut = 1; cut < frame; cut++) {
            if (frame > 4096 && cut > 64 && frame - cut > 64 && cut % 509) continue;
            spit(img, (size_t)last + cut);
            d = open_ok(0);
            CHECK(strand_last(d) == prev);
            ssize_t z = strand_append(d, "z", 1);
            CHECK(z >= (ssize_t)((size_t)last + cut) && strand_prev(d, (uint64_t)z) == prev);
            CHECK(strand_close(d) == 0);
            cuts++;
        }
        free(img);
    }
    printf("  torn cuts tested: %u\n", cuts);
}

static void test_superblock(void)
{
    fresh("sb");
    strand_t *d = open_ok(0);
    CHECK(strand_append(d, "x", 1) > 0 && strand_close(d) == 0);
    size_t n;
    unsigned char *orig = slurp(&n);
    unsigned char sb[64];

    /* Prefixes shorter than the superblock: an interrupted initialization. */
    for (size_t len = 1; len < 64; len++) {
        spit(orig, len);
        d = open_ok(0);
        CHECK(strand_last(d) == -1 && strand_close(d) == 0 && file_size() == 64);
    }
    fresh("sb");
    spit((const unsigned char *)"garbage", 7);
    CHECK(open_errno(0) == EINVAL);

    struct { size_t at; unsigned char v; int fix; int want; } cases[] = {
        {0, 'X', 0, EINVAL},  /* magic */
        {30, 0x55, 0, EBADMSG}, /* salt byte without fixing the CRC */
        {60, 0x55, 0, EBADMSG}, /* CRC field */
        {8, 2, 1, EINVAL},    /* unsupported version, valid CRC */
        {12, 65, 1, EINVAL},  /* superblock size */
        {17, 0x01, 1, EINVAL}, /* max payload */
        {20, 16, 1, EINVAL},  /* alignment */
        {40, 1, 1, EINVAL},   /* reserved byte nonzero */
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        memcpy(sb, orig, 64);
        /* With a recomputed CRC the field takes the exact value v. Without
         * one, v is a nonzero XOR mask: the salt and CRC bytes are random,
         * so storing a constant would sometimes change nothing and leave a
         * valid superblock. */
        if (cases[i].fix) {
            sb[cases[i].at] = cases[i].v;
            fix_superblock_crc(sb);
        } else {
            sb[cases[i].at] ^= cases[i].v;
        }
        CHECK(memcmp(sb, orig, 64) != 0);
        unsigned char *img = malloc(n);
        CHECK(img);
        memcpy(img, orig, n);
        memcpy(img, sb, 64);
        spit(img, n);
        free(img);
        CHECK(open_errno(0) == cases[i].want);
    }
    /* Not a regular file. */
    snprintf(path, sizeof path, "%s", dir);
    CHECK(open_errno(0) != 0);
    free(orig);
}

/* Frames with valid checksums but invalid fields are rejected on read and
 * never drive an allocation or an out-of-range access. */
static void test_forged_frames(void)
{
    fresh("forged");
    strand_t *d = open_ok(0);
    ssize_t a = strand_append(d, "genuine", 7);
    CHECK(a > 0 && strand_close(d) == 0);
    uint64_t salt = image_salt();
    unsigned char frame[128], payload[16] = "forged-payload!";
    struct { uint32_t len; uint64_t seq, prev; } bad[] = {
        {0, 2, 0},              /* length 0 */
        {0xFFFFFFFFu, 2, 0},    /* length beyond the maximum */
        {16, 0, 0},             /* sequence 0 */
        {16, 2, 1u << 30},      /* prev beyond the frame itself */
        {16, 2, 8},             /* prev inside the superblock */
    };
    unsigned char got[STRAND_MAX_BLOCK_SIZE];
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        uint64_t off = (uint64_t)file_size();
        bad[i].prev = bad[i].prev == 0 ? (uint64_t)a : bad[i].prev;
        size_t size = forge(frame, salt, off, bad[i].len, bad[i].seq, bad[i].prev, payload, 16);
        append_raw(frame, size);
        /* Either not a candidate or not valid: the genuine block stays newest
         * unless the forged frame is a complete frame with consistent length,
         * which is then reported as corruption. */
        errno = 0;
        d = strand_open(path, NULL, 0);
        if (d) {
            CHECK(strand_last(d) == a);
            errno = 0;
            CHECK(strand_read(d, off, got, sizeof got) == -1 && (errno == EINVAL || errno == EBADMSG));
            CHECK(strand_close(d) == 0);
        } else {
            CHECK(errno == ENOTRECOVERABLE);
        }
        /* Remove the forged frame again. */
        size_t n;
        unsigned char *img = slurp(&n);
        spit(img, (size_t)off);
        free(img);
    }
    /* A forged frame that is fully valid IS a block: the format cannot tell
     * it from a genuine one (checksums are not authentication). */
    uint64_t off = (uint64_t)file_size();
    append_raw(frame, forge(frame, salt, off, 16, 2, (uint64_t)a, payload, 16));
    d = open_ok(0);
    CHECK(strand_last(d) == (ssize_t)off && strand_read(d, off, got, sizeof got) == 16);
    CHECK(strand_close(d) == 0);
}

static void test_failpoints(void)
{
    unsigned char got[64];
    strand_faults_t f;
    strand_stats_t st;

    /* EIO window: attempts 2..4 fail, definitely; nothing is poisoned. */
    fresh("fp-eio");
    memset(&f, 0, sizeof f);
    f.fail_at = 2; f.fail_count = 3; f.fail_mode = STRAND_FAIL_EIO;
    strand_t *d = strand_open(path, &f, 0);
    CHECK(d);
    ssize_t a = strand_append(d, "one", 3);
    CHECK(a > 0);
    for (int i = 0; i < 3; i++) { errno = 0; CHECK(strand_append(d, "two", 3) == -1 && errno == EIO); }
    ssize_t b = strand_append(d, "two", 3);
    CHECK(b > a && !strand_poisoned(d) && strand_close(d) == 0);
    d = open_ok(0);
    CHECK(strand_last(d) == b && strand_prev(d, (uint64_t)b) == a && strand_close(d) == 0);

    /* Persistent from attempt 1. */
    fresh("fp-persist");
    memset(&f, 0, sizeof f);
    f.fail_at = 1;
    d = strand_open(path, &f, 0);
    CHECK(d);
    for (int i = 0; i < 100; i++) { errno = 0; CHECK(strand_append(d, "x", 1) == -1 && errno == EIO); }
    CHECK(!strand_poisoned(d) && strand_close(d) == 0);
    d = open_ok(0);
    CHECK(strand_last(d) == -1 && strand_close(d) == 0);

    /* ENOSPC: permanent, nothing written. */
    fresh("fp-enospc");
    memset(&f, 0, sizeof f);
    f.fail_at = 1; f.fail_count = 1; f.fail_mode = STRAND_FAIL_ENOSPC;
    d = strand_open(path, &f, 0);
    CHECK(d);
    off_t before = file_size();
    errno = 0; CHECK(strand_append(d, "x", 1) == -1 && errno == ENOSPC);
    CHECK(file_size() == before && !strand_poisoned(d));
    ssize_t nx = strand_append(d, "x", 1);
    CHECK(nx >= before + 48 && strand_close(d) == 0);

    /* Lying write: the frame landed although EIO was reported. The device
     * verifies by reading back and reports success, exactly once. */
    fresh("fp-lie");
    memset(&f, 0, sizeof f);
    f.fail_at = 2; f.fail_count = 1; f.fail_mode = STRAND_FAIL_LIE;
    d = strand_open(path, &f, 0);
    CHECK(d);
    a = strand_append(d, "one", 3);
    b = strand_append(d, "two", 3);
    CHECK(a > 0 && b > a && !strand_poisoned(d));
    strand_get_stats(d, &st);
    CHECK(st.reconciled == 1 && st.appends_ok == 2);
    CHECK(strand_read(d, (uint64_t)b, got, sizeof got) == 3 && !memcmp(got, "two", 3));
    CHECK(strand_close(d) == 0);
    d = open_ok(0);
    CHECK(strand_last(d) == b && strand_prev(d, (uint64_t)b) == a && strand_close(d) == 0);

    /* Unverifiable: the outcome cannot be established. The device is
     * poisoned: no further appends or syncs; reads continue. The media
     * decides on reopen (here the frame was written in full). */
    fresh("fp-unverifiable");
    memset(&f, 0, sizeof f);
    f.fail_at = 2; f.fail_count = 1; f.fail_mode = STRAND_FAIL_UNVERIFIABLE;
    d = strand_open(path, &f, 0);
    CHECK(d);
    a = strand_append(d, "one", 3);
    CHECK(a > 0);
    errno = 0; CHECK(strand_append(d, "two", 3) == -1 && errno == EIO && strand_poisoned(d));
    errno = 0; CHECK(strand_append(d, "three", 5) == -1 && errno == EROFS);
    errno = 0; CHECK(strand_sync(d) == -1 && errno == EIO);
    CHECK(strand_read(d, (uint64_t)a, got, sizeof got) == 3);
    errno = 0; CHECK(strand_close(d) == -1 && errno == EIO);
    d = open_ok(0);
    b = strand_last(d);
    CHECK(b > a && strand_read(d, (uint64_t)b, got, sizeof got) == 3 && !memcmp(got, "two", 3));
    CHECK(strand_close(d) == 0);

    /* Partial write reported as EIO: read-back finds an incomplete frame;
     * definite failure, not poisoned; the next append starts past the whole
     * would-be frame (48 bytes for 3 payload bytes) and links to "one". */
    fresh("fp-partial");
    memset(&f, 0, sizeof f);
    f.fail_at = 2; f.fail_count = 1; f.fail_mode = STRAND_FAIL_PARTIAL;
    d = strand_open(path, &f, 0);
    CHECK(d);
    a = strand_append(d, "one", 3);
    CHECK(a > 0);
    off_t failed_at = file_size();
    errno = 0; CHECK(strand_append(d, "two", 3) == -1 && errno == EIO && !strand_poisoned(d));
    CHECK(file_size() > failed_at);                       /* a prefix did land */
    b = strand_append(d, "two", 3);
    CHECK(b >= failed_at + 48 && strand_prev(d, (uint64_t)b) == a);
    strand_get_stats(d, &st);
    CHECK(st.reconciled == 0 && st.appends_ok == 2);
    CHECK(strand_close(d) == 0);
    d = open_ok(0);
    CHECK(strand_last(d) == b && strand_prev(d, (uint64_t)b) == a && strand_close(d) == 0);

    /* Lying write, checked byte for byte: success, and the next append
     * follows it directly. */
    fresh("fp-lie-next");
    memset(&f, 0, sizeof f);
    f.fail_at = 1; f.fail_count = 1; f.fail_mode = STRAND_FAIL_LIE;
    d = strand_open(path, &f, 0);
    CHECK(d);
    a = strand_append(d, "one", 3);
    b = strand_append(d, "two", 3);
    CHECK(a > 0 && b == a + 48 && strand_prev(d, (uint64_t)b) == a && strand_close(d) == 0);

    /* A different, valid frame landed where the intended one was written
     * (same offset, sequence and link; different payload): not the intended
     * append, and not "nothing": the device must poison itself rather than
     * retry or report success. The media now holds the foreign block. */
    fresh("fp-foreign");
    memset(&f, 0, sizeof f);
    f.fail_at = 2; f.fail_count = 1; f.fail_mode = STRAND_FAIL_FOREIGN;
    d = strand_open(path, &f, 0);
    CHECK(d);
    a = strand_append(d, "one", 3);
    errno = 0; CHECK(strand_append(d, "two", 3) == -1 && errno == EIO && strand_poisoned(d));
    errno = 0; CHECK(strand_append(d, "two", 3) == -1 && errno == EROFS);
    strand_get_stats(d, &st);
    CHECK(st.reconciled == 0 && st.appends_ok == 1);
    strand_close(d);
    d = open_ok(0);
    b = strand_last(d);
    CHECK(b > a && strand_read(d, (uint64_t)b, got, sizeof got) == 3 && got[0] == ('t' ^ 0xFF));
    CHECK(strand_close(d) == 0);

    /* Sync failpoint: the 2nd sync fails, the 1st and 3rd succeed. */
    fresh("fp-sync");
    memset(&f, 0, sizeof f);
    f.sync_fail_at = 2; f.sync_fail_count = 1;
    d = strand_open(path, &f, 0);
    CHECK(d);
    CHECK(strand_sync(d) == 0);
    errno = 0; CHECK(strand_sync(d) == -1 && errno == EIO);
    CHECK(strand_sync(d) == 0 && strand_close(d) == 0);

    /* Invalid configurations are rejected. */
    strand_faults_t badf = {.fault_rate = 1.5};
    errno = 0; CHECK(strand_open(path, &badf, 0) == NULL && errno == EINVAL);
    badf = (strand_faults_t){.fail_mode = 99};
    errno = 0; CHECK(strand_open(path, &badf, 0) == NULL && errno == EINVAL);
    errno = 0; CHECK(strand_open(path, NULL, 0x80) == NULL && errno == EINVAL);
}

static void test_env(void)
{
    strand_faults_t f;
    const char *vars[] = {"STRAND_FAULT_RATE", "STRAND_SEED", "STRAND_CRASH_AT", "STRAND_CRASH_MODE",
                          "STRAND_FAIL_AT", "STRAND_FAIL_COUNT", "STRAND_FAIL_MODE",
                          "STRAND_SYNC_FAIL_AT", "STRAND_SYNC_FAIL_COUNT"};
    setenv("STRAND_FAULT_RATE", "0.25", 1); setenv("STRAND_SEED", "9", 1);
    setenv("STRAND_CRASH_AT", "3", 1); setenv("STRAND_CRASH_MODE", "torn", 1);
    setenv("STRAND_FAIL_AT", "4", 1); setenv("STRAND_FAIL_COUNT", "0x10", 1);
    setenv("STRAND_FAIL_MODE", "unverifiable", 1);
    setenv("STRAND_SYNC_FAIL_AT", "2", 1); setenv("STRAND_SYNC_FAIL_COUNT", "1", 1);
    CHECK(strand_faults_from_env(&f) == 0);
    CHECK(f.fault_rate == 0.25 && f.seed == 9 && f.crash_at == 3 && f.crash_torn == 1);
    CHECK(f.fail_at == 4 && f.fail_count == 16 && f.fail_mode == STRAND_FAIL_UNVERIFIABLE);
    CHECK(f.sync_fail_at == 2 && f.sync_fail_count == 1);
    struct { const char *var, *val; } bad[] = {
        {"STRAND_FAULT_RATE", "1.5"}, {"STRAND_FAULT_RATE", "abc"}, {"STRAND_FAULT_RATE", "-0.1"},
        {"STRAND_SEED", "12x"}, {"STRAND_CRASH_AT", "-1"}, {"STRAND_CRASH_MODE", "sometimes"},
        {"STRAND_FAIL_AT", "99999999999999999999999"}, {"STRAND_FAIL_MODE", "EIO"},
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        char saved[64];
        snprintf(saved, sizeof saved, "%s", getenv(bad[i].var));
        setenv(bad[i].var, bad[i].val, 1);
        errno = 0;
        CHECK(strand_faults_from_env(&f) == -1 && errno == EINVAL);
        setenv(bad[i].var, saved, 1);
    }
    for (size_t i = 0; i < sizeof vars / sizeof *vars; i++) unsetenv(vars[i]);
    CHECK(strand_faults_from_env(&f) == 0 && f.fault_rate == 0 && !f.crash_at && !f.fail_at);
}

/* Someone who knows the salt can forge many complete-frame candidates with
 * valid header checksums. Overlapping ones cannot all be frames the device
 * wrote, so only the first examined is verified in full; the rest are
 * classified as corruption without reading their (64 KiB) payloads. */
static void test_overlapping_forgeries(void)
{
    fresh("overlap");
    strand_t *d = open_ok(0);
    ssize_t a = strand_append(d, "genuine", 7);
    CHECK(a > 0 && strand_close(d) == 0);
    uint64_t salt = image_salt(), base = (uint64_t)file_size();
    enum { N = 1500 };
    uint64_t size = 32 + STRAND_MAX_BLOCK_SIZE + 8;      /* claimed frame size */
    size_t region = (size_t)(size + 40 * N);
    unsigned char *img = calloc(1, region);
    CHECK(img);
    unsigned char s16[16];
    le64(s16, salt);
    for (int k = 0; k < N; k++) {
        uint64_t off = base + 40u * (uint64_t)k;
        unsigned char *h = img + 40u * (size_t)k;
        le32(h, 0x4B4C4253); le32(h + 4, STRAND_MAX_BLOCK_SIZE);
        le64(h + 8, 2); le64(h + 16, (uint64_t)a); le32(h + 24, 0);
        le64(s16 + 8, off);
        le32(h + 28, crc_bits(crc_bits(0, s16, 16), h, 28));
        unsigned char *t = img + 40u * (size_t)k + size - 8;
        le32(t, (uint32_t)size); le32(t + 4, 0x444E4553);
    }
    append_raw(img, region);
    free(img);
    CHECK(open_errno(0) == ENOTRECOVERABLE);
    d = open_ok(STRAND_DISCARD_CORRUPT_TAIL);
    strand_stats_t st;
    strand_get_stats(d, &st);
    CHECK(strand_last(d) == a && strand_discarded_tail(d) == base + 40u * (N - 1));
    CHECK(st.discovery_verified <= 2 && st.discovery_overlaps >= N - 1);
    CHECK(st.discovery_bytes_read <= 2 * (region + 2 * 262144) + 4 * size);
    CHECK(strand_close(d) == 0);
    printf("  %d overlapping forged frames: %llu verified in full, %llu overlaps, %llu bytes read\n", N,
           (unsigned long long)st.discovery_verified, (unsigned long long)st.discovery_overlaps,
           (unsigned long long)st.discovery_bytes_read);
}

/* The overlap rule never hides a valid newest frame silently. Layout:
 *   [a][40-byte gap][v][16-byte tail]
 * A candidate X has its header in the gap (before v) and its trailer in the
 * tail (after v), so X overlaps v. X is examined first (scan goes backward).
 *   - X with a VALID header checksum fails payload verification: corruption
 *     is recorded, v is then passed over as overlapping, and the strict open
 *     refuses (ENOTRECOVERABLE): nothing older is selected silently. The
 *     explicit override mounts the newest non-overlapped intact block (a).
 *   - X with a DAMAGED header (no valid checksum, links not continuing v):
 *     X does not affect the scan; v is found, and the open succeeds. */
static void test_overlap_never_hides_newest(void)
{
    for (int valid_header = 1; valid_header >= 0; valid_header--) {
        fresh("overlap-newest");
        strand_t *d = open_ok(0);
        ssize_t a = strand_append(d, "older", 5);
        CHECK(a > 0 && strand_close(d) == 0);
        uint64_t g = (uint64_t)file_size();
        unsigned char gap[40] = {0};
        append_raw(gap, sizeof gap);                 /* torn-attempt space */
        d = open_ok(0);
        ssize_t v = strand_append(d, "newest", 6);
        CHECK(v == (ssize_t)(g + 40) && strand_close(d) == 0);
        uint64_t ve = (uint64_t)file_size(), xsize = ve + 16 - g;
        unsigned char h[32] = {0}, tail[16] = {0}, s16[16];
        le32(h, 0x4B4C4253); le32(h + 4, (uint32_t)(xsize - 40));
        le64(h + 8, 2); le64(h + 16, (uint64_t)a);
        le64(s16, image_salt()); le64(s16 + 8, g);
        le32(h + 28, crc_bits(crc_bits(0, s16, 16), h, 28) ^ (valid_header ? 0 : 1));
        int fd = open(path, O_RDWR);
        CHECK(fd >= 0 && pwrite(fd, h, 32, (off_t)g) == 32);
        close(fd);
        le32(tail + 8, (uint32_t)xsize); le32(tail + 12, 0x444E4553);
        append_raw(tail, sizeof tail);
        if (valid_header) {
            CHECK(open_errno(0) == ENOTRECOVERABLE);
            d = open_ok(STRAND_DISCARD_CORRUPT_TAIL);
            strand_stats_t st;
            strand_get_stats(d, &st);
            CHECK(st.discovery_overlaps == 1 && st.discovery_verified == 2); /* X, then a */
            CHECK(strand_last(d) == a && strand_discarded_tail(d) == (uint64_t)v);
        } else {
            d = open_ok(0);
            CHECK(strand_last(d) == v);
        }
        CHECK(strand_close(d) == 0);
    }
}

/* A second process cannot open an image that is already open. */
static void test_lock(void)
{
    fresh("lock");
    strand_t *d = open_ok(0);
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        errno = 0;
        strand_t *e = strand_open(path, NULL, 0);
        _exit(!e && errno == EBUSY ? 0 : 1);
    }
    int st;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(strand_close(d) == 0);
    d = open_ok(0); /* released on close */
    CHECK(strand_close(d) == 0);
}

/* Bounded deterministic mutation corpus. Every mutated image must open or
 * fail with a defined error, without crashing, within the CHECKs below.
 * Damage strictly inside older blocks must not change the newest block. */
static void test_mutations(void)
{
    fresh("mut-base");
    strand_faults_t ff = {.fault_rate = 0.3, .seed = 11};
    strand_t *d = strand_open(path, &ff, 0);
    CHECK(d);
    unsigned char buf[9000];
    ssize_t offs[40];
    for (int i = 0; i < 40; i++) {
        size_t len = 1 + (size_t)(i * 997) % sizeof buf;
        fill(buf, len, (unsigned)i);
        offs[i] = append_retry(d, buf, len);
        CHECK(offs[i] > 0);
    }
    CHECK(strand_close(d) == 0);
    size_t n;
    unsigned char *base = slurp(&n);
    uint64_t x = 0x1234567u;
    unsigned outcomes[6] = {0};
    unsigned char *img = malloc(n + 4096);
    CHECK(img);
    fresh("mut");
    for (int i = 0; i < 3000; i++) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        memcpy(img, base, n);
        size_t len = n, pos = (size_t)(x % n);
        int kind = (int)((x >> 32) % 4);
        if (kind == 0) img[pos] ^= (unsigned char)(1u << ((x >> 40) % 8));
        else if (kind == 1) img[pos] = (unsigned char)(x >> 48);
        else if (kind == 2) len = pos;
        else {
            size_t extra = 1 + (size_t)((x >> 20) % 4096);
            for (size_t k = 0; k < extra; k++) img[n + k] = (unsigned char)(x >> (k % 56));
            len = n + extra;
        }
        spit(img, len);
        errno = 0;
        d = strand_open(path, NULL, 0);
        if (!d) {
            int e = errno;
            CHECK(e == EINVAL || e == EBADMSG || e == ENOTRECOVERABLE);
            outcomes[e == EINVAL ? 0 : e == EBADMSG ? 1 : 2]++;
            continue;
        }
        ssize_t last = strand_last(d);
        /* Damage confined to an older block (after the superblock, before
         * the newest frame) cannot change discovery. */
        if (kind < 2 && pos >= 64 && pos < (size_t)offs[39]) CHECK(last == offs[39]);
        int steps = 0;
        for (ssize_t o = last; o > 0 && steps < 100; steps++) {
            static unsigned char got[STRAND_MAX_BLOCK_SIZE];
            ssize_t r = strand_read(d, (uint64_t)o, got, sizeof got);
            CHECK(r > 0 || errno == EINVAL || errno == EBADMSG);
            o = strand_prev(d, (uint64_t)o);
        }
        CHECK(steps < 100);
        outcomes[last == offs[39] ? 3 : last < 0 ? 4 : 5]++;
        CHECK(strand_close(d) == 0);
    }
    printf("  3000 mutations: rejected EINVAL %u, EBADMSG %u, ENOTRECOVERABLE %u; "
           "opened with newest unchanged %u, empty %u, older newest %u\n",
           outcomes[0], outcomes[1], outcomes[2], outcomes[3], outcomes[4], outcomes[5]);
    free(img);
    free(base);
}

/* Discovery cost: independent of history with a clean tail; proportional to
 * the trailing garbage otherwise. */
static void test_discovery_cost(void)
{
    strand_stats_t st[2];
    unsigned char buf[512];
    fill(buf, sizeof buf, 1);
    int history[2] = {10, 5000};
    for (int h = 0; h < 2; h++) {
        fresh(h ? "hist-long" : "hist-short");
        strand_t *d = open_ok(0);
        for (int i = 0; i < history[h]; i++) CHECK(strand_append(d, buf, sizeof buf) > 0);
        CHECK(strand_close(d) == 0);
        d = open_ok(0);
        strand_get_stats(d, &st[h]);
        CHECK(strand_close(d) == 0);
        CHECK(st[h].discovery_tail_bytes == 0 && st[h].discovery_candidates == 1);
    }
    CHECK(st[0].discovery_reads == st[1].discovery_reads);
    CHECK(st[0].discovery_bytes_read == st[1].discovery_bytes_read);
    CHECK(st[1].discovery_bytes_read <= 4096 + 2 * 600);
    /* Garbage: bytes read grow with G but stay within G plus one window and
     * one frame. */
    unsigned char *junk = malloc(1 << 20);
    CHECK(junk);
    uint64_t x = 99;
    for (size_t i = 0; i < (1u << 20); i++) { x = x * 6364136223846793005u + 1; junk[i] = (unsigned char)(x >> 56); }
    append_raw(junk, 1 << 20);
    strand_t *d = open_ok(0);
    strand_stats_t g;
    strand_get_stats(d, &g);
    CHECK(strand_close(d) == 0);
    CHECK(g.discovery_tail_bytes == (1u << 20));
    CHECK(g.discovery_bytes_read >= (1u << 20) && g.discovery_bytes_read <= (1u << 20) + 2 * 262144);
    /* Adversarial garbage: every other 8-byte slot is a plausible trailer
     * pointing at a plausible frame header (magic and length consistent), so
     * half of all positions are complete-frame candidates with damaged
     * headers. Candidates are judged from the scan window: the cost stays
     * O(G) bytes in a few large reads, with constant memory. */
    unsigned char *adv = malloc(1 << 20);
    CHECK(adv);
    for (size_t i = 0; i < (1u << 20); i += 16) {
        le32(adv + i, 0x4B4C4253); le32(adv + i + 4, 1);   /* header: magic, len 1 => size 48 */
        le32(adv + i + 8, 48); le32(adv + i + 12, 0x444E4553); /* trailer: size 48, magic */
    }
    fresh("adversarial");
    d = open_ok(0);
    ssize_t v = strand_append(d, buf, sizeof buf);
    CHECK(v > 0 && strand_close(d) == 0);
    append_raw(adv, 1 << 20);
    d = open_ok(0);
    strand_stats_t a;
    strand_get_stats(d, &a);
    CHECK(strand_last(d) == v && strand_close(d) == 0);
    CHECK(a.discovery_candidates >= (1u << 20) / 16);
    /* Two passes over G (the second judges damaged-header candidates); reads
     * are window-sized, never one per candidate. */
    CHECK(a.discovery_reads <= 100 && a.discovery_bytes_read <= 2 * ((1u << 20) + 2 * 262144));
    free(adv);
    free(junk);
    printf("  clean tail: %llu reads / %llu bytes (10 and 5000 blocks); 1 MiB garbage: %llu reads / %llu bytes;\n"
           "  1 MiB adversarial garbage: %llu candidates, %llu reads / %llu bytes\n",
           (unsigned long long)st[1].discovery_reads, (unsigned long long)st[1].discovery_bytes_read,
           (unsigned long long)g.discovery_reads, (unsigned long long)g.discovery_bytes_read,
           (unsigned long long)a.discovery_candidates, (unsigned long long)a.discovery_reads,
           (unsigned long long)a.discovery_bytes_read);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    struct { const char *name; void (*fn)(void); } tests[] = {
        {"basic", test_basic}, {"faults", test_faults}, {"crash", test_crash},
        {"corruption-policy", test_corruption_policy}, {"torn-cuts", test_torn_cuts},
        {"superblock", test_superblock}, {"forged-frames", test_forged_frames},
        {"failpoints", test_failpoints}, {"env", test_env}, {"lock", test_lock},
        {"mutations", test_mutations}, {"discovery-cost", test_discovery_cost},
        {"overlapping-forgeries", test_overlapping_forgeries},
        {"overlap-never-hides-newest", test_overlap_never_hides_newest},
    };
    size_t count = sizeof tests / sizeof *tests;
    for (size_t i = 0; i < count; i++) {
        tests[i].fn(); /* a failed CHECK exits with status 1 */
        printf("ok   %s\n", tests[i].name);
    }
    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    if (system(cmd)) fprintf(stderr, "could not remove %s\n", dir);
    printf("PASS: strand device (%zu groups)\n", count);
    return 0;
}
