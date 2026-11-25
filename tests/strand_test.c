/* Tests for the append-only strand device (device/strand.c). */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE /* macOS hides mkdtemp under strict POSIX; no effect on Linux */
#include "strand.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Unlike assert(), CHECK is never compiled out. */
static int failures;
#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
    failures++; return; } } while (0)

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
/* Append with unbounded retry on EIO (the tests use bounded fault rates). */
static ssize_t append_retry(strand_t *d, const void *b, size_t n)
{
    ssize_t r;
    do r = strand_append(d, b, n); while (r < 0 && errno == EIO);
    return r;
}
static void flip_byte(off_t at)
{
    int fd = open(path, O_RDWR);
    unsigned char c;
    if (fd < 0 || pread(fd, &c, 1, at) != 1) { if (fd >= 0) close(fd); return; }
    c ^= 0x5A;
    if (pwrite(fd, &c, 1, at) != 1) perror("pwrite");
    close(fd);
}
static void append_raw(const void *b, size_t n)
{
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT, 0644);
    if (fd < 0 || write(fd, b, n) != (ssize_t)n) perror("append_raw");
    if (fd >= 0) close(fd);
}

static void test_basic(void)
{
    fresh("basic");
    strand_t *d = strand_open(path, NULL);
    CHECK(d);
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
    CHECK(strand_read(d, (uint64_t)c, got, 5) == 5 && !memcmp(got, "hello", 5));
    /* Offsets the device did not return are not blocks. */
    uint64_t bogus[] = {0, 1, 8, (uint64_t)a + 8, (uint64_t)b + 64, (uint64_t)c + 4096, UINT64_MAX};
    for (size_t i = 0; i < sizeof bogus / sizeof *bogus; i++) {
        errno = 0;
        CHECK(strand_read(d, bogus[i], got, sizeof got) == -1);
        CHECK(errno == EINVAL || errno == EBADMSG);
    }
    CHECK(strand_prev(d, (uint64_t)c) == b && strand_prev(d, (uint64_t)b) == a);
    errno = 0; CHECK(strand_prev(d, (uint64_t)a) == -1 && errno == ENOENT);
    CHECK(strand_close(d) == 0);

    d = strand_open(path, NULL);
    CHECK(d);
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
        strand_t *d = strand_open(path, &f);
        CHECK(d);
        for (int i = 0; i < N; i++) {
            size_t n = 1 + (size_t)(i * 37 % (int)sizeof buf);
            fill(buf, n, (unsigned)i);
            ssize_t r = strand_append(d, buf, n);
            if (r < 0) { CHECK(errno == EIO); saw_fault = 1; r = append_retry(d, buf, n); }
            CHECK(r > 0);
            off[run][i] = r;
        }
        /* End the image with a failed append (garbage after the last block). */
        for (int tries = 0; tries < 64; tries++) {
            if (strand_append(d, buf, sizeof buf) < 0) break;
        }
        CHECK(strand_close(d) == 0);
        d = strand_open(path, NULL);
        CHECK(d);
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
    pid_t pid = fork();
    if (pid == 0) {
        strand_faults_t f = {.crash_at = 1, .crash_torn = torn};
        strand_t *d = strand_open(path, &f);
        if (!d) _exit(2);
        unsigned char b[10000];
        fill(b, sizeof b, 99);
        strand_append(d, b, sizeof b);
        _exit(3); /* not reached: the append kills the process */
    }
    int st;
    waitpid(pid, &st, 0);
    if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) {
        fprintf(stderr, "crash child did not die by SIGKILL\n");
        failures++;
    }
}

static void test_crash(void)
{
    for (int torn = 0; torn <= 1; torn++) {
        fresh(torn ? "crash-torn" : "crash-after");
        strand_t *d = strand_open(path, NULL);
        CHECK(d);
        ssize_t a = strand_append(d, "committed", 9);
        CHECK(a > 0 && strand_close(d) == 0);
        off_t before = file_size();
        crash_child(torn);
        CHECK(file_size() > before); /* the crashed append reached the file */
        d = strand_open(path, NULL);
        CHECK(d);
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
        d = strand_open(path, NULL);
        CHECK(d && strand_last(d) == b);
        CHECK(strand_read(d, (uint64_t)b, got, sizeof got) == 4 && !memcmp(got, "next", 4));
        CHECK(strand_close(d) == 0);
    }
}

static void test_corruption(void)
{
    fresh("corrupt");
    strand_t *d = strand_open(path, NULL);
    CHECK(d);
    unsigned char b[4096], got[4096];
    fill(b, sizeof b, 5);
    ssize_t a = strand_append(d, b, sizeof b);
    ssize_t c = strand_append(d, "tail", 4);
    CHECK(a > 0 && c > a && strand_close(d) == 0);

    /* Payload corruption is detected on read; the header still names a block. */
    flip_byte(a + 32 + 100);
    d = strand_open(path, NULL);
    CHECK(d && strand_last(d) == c);
    errno = 0; CHECK(strand_read(d, (uint64_t)a, got, sizeof got) == -1 && errno == EBADMSG);
    CHECK(strand_read(d, (uint64_t)c, got, sizeof got) == 4);
    CHECK(strand_close(d) == 0);
    flip_byte(a + 32 + 100);

    /* Header corruption. */
    flip_byte(a + 9);
    d = strand_open(path, NULL);
    CHECK(d);
    errno = 0; CHECK(strand_read(d, (uint64_t)a, got, sizeof got) == -1 && errno == EBADMSG);
    CHECK(strand_close(d) == 0);
    flip_byte(a + 9);

    /* Trailing garbage, including a byte-exact copy of an earlier frame that
     * ends exactly at end-of-file, must not be mistaken for the newest block. */
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    size_t frame = (size_t)(c - a);
    unsigned char *copy = malloc(frame);
    CHECK(copy && pread(fd, copy, frame, a) == (ssize_t)frame);
    close(fd);
    unsigned char junk[24];
    memset(junk, 0xEE, sizeof junk);
    append_raw(junk, sizeof junk);
    append_raw(copy, frame);
    free(copy);
    d = strand_open(path, NULL);
    CHECK(d && strand_last(d) == c);
    ssize_t e = strand_append(d, "ok", 2);
    CHECK(e > c && strand_close(d) == 0);
    d = strand_open(path, NULL);
    CHECK(d && strand_last(d) == e && strand_prev(d, (uint64_t)e) == c);
    CHECK(strand_close(d) == 0);

    /* Superblock corruption and non-strand files are rejected. */
    flip_byte(30);
    errno = 0; CHECK(strand_open(path, NULL) == NULL && errno == EBADMSG);
    fresh("not-a-strand");
    append_raw("this is not a strand image, just text....................................", 72);
    errno = 0; CHECK(strand_open(path, NULL) == NULL && errno == EINVAL);
    fresh("short-garbage");
    append_raw("garbage", 7);
    errno = 0; CHECK(strand_open(path, NULL) == NULL && errno == EINVAL);
    /* A short prefix of a superblock is an interrupted initialization. */
    fresh("short-prefix");
    append_raw("STRN", 4);
    d = strand_open(path, NULL);
    CHECK(d && strand_last(d) == -1);
    CHECK(strand_close(d) == 0 && file_size() == 64);
}

static void test_env(void)
{
    strand_faults_t f;
    setenv("STRAND_FAULT_RATE", "0.25", 1); setenv("STRAND_SEED", "9", 1);
    setenv("STRAND_CRASH_AT", "3", 1); setenv("STRAND_CRASH_MODE", "torn", 1);
    CHECK(strand_faults_from_env(&f) == 0);
    CHECK(f.fault_rate == 0.25 && f.seed == 9 && f.crash_at == 3 && f.crash_torn == 1);
    setenv("STRAND_FAULT_RATE", "1.5", 1);
    errno = 0; CHECK(strand_faults_from_env(&f) == -1 && errno == EINVAL);
    setenv("STRAND_FAULT_RATE", "abc", 1);
    CHECK(strand_faults_from_env(&f) == -1);
    unsetenv("STRAND_FAULT_RATE"); unsetenv("STRAND_SEED");
    unsetenv("STRAND_CRASH_AT"); unsetenv("STRAND_CRASH_MODE");
    CHECK(strand_faults_from_env(&f) == 0 && f.fault_rate == 0 && !f.crash_at);
}

/* A second process cannot open an image that is already open. */
static void test_lock(void)
{
    fresh("lock");
    strand_t *d = strand_open(path, NULL);
    CHECK(d);
    pid_t pid = fork();
    if (pid == 0) {
        errno = 0;
        strand_t *e = strand_open(path, NULL);
        _exit(!e && errno == EBUSY ? 0 : 1);
    }
    int st;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(strand_close(d) == 0);
    d = strand_open(path, NULL); /* released on close */
    CHECK(d && strand_close(d) == 0);
}

int main(void)
{
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    struct { const char *name; void (*fn)(void); } tests[] = {
        {"basic", test_basic}, {"faults", test_faults}, {"crash", test_crash},
        {"corruption", test_corruption}, {"env", test_env}, {"lock", test_lock},
    };
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        int before = failures;
        tests[i].fn();
        printf("%-12s %s\n", tests[i].name, failures == before ? "ok" : "FAILED");
    }
    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    if (system(cmd)) fprintf(stderr, "could not remove %s\n", dir);
    if (failures) { printf("strand_test: %d failure(s)\n", failures); return 1; }
    puts("PASS: strand device");
    return 0;
}
