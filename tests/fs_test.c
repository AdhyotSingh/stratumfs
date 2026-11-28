/* In-process file system tests: semantics, deterministic crash boundaries,
 * bounded retries, persistent failures at every transaction stage, ambiguous
 * appends, --sync publication/durability failures, and malformed snapshots.
 *
 * The tests link the file system modules normally. They mount and unmount
 * with fs_image_open/fs_load/fs_close, run operations through the FUSE callbacks
 * (fuse_ops.h), observe the instance through fs_live/fs_committed/
 * fs_degraded, and craft blocks with store_append (src/testing.h lists the
 * only test-specific hook). Assertions use CHECK (tests/check.h), which is
 * active in every build configuration. */
#include "fs.h"
#include "cache.h"
#include "format.h"
#include "fuse_ops.h"
#include "namespace.h"
#include "snapshot.h"
#include "store.h"
#include "testing.h"
#include "transaction.h"
#include "check.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static const strand_faults_t faults40 = {.fault_rate = 0.4, .seed = 537};
static const strand_faults_t nofaults;
static char image[64];

static void new_image(void)
{
    if (image[0]) unlink(image);
    snprintf(image, sizeof image, "/tmp/stratumfs-unit-XXXXXX");
    int fd = mkstemp(image);
    CHECK(fd >= 0);
    close(fd);
}
/* Root recorded by blocks the tests craft with append_block (staged
 * blocks name the last committed root; tests may forge other values). */
static uint64_t craft_root;
static int append_block(uint64_t type, uint64_t next, const void *payload, size_t size, uint64_t *address)
{
    return store_append(fs_store(), type, craft_root, next, payload, size, address);
}
static strand_t *device(void) { return store_device(fs_store()); }

/* Simulate unmount + mount: close the device, forget all in-memory state
 * (including degraded mode), reopen and recover. Returns fs_load()'s result. */
static int remount_flags(const strand_faults_t *f, unsigned flags)
{
    fs_close();                       /* may report EIO for a poisoned device */
    CHECK(fs_image_open(image, f, flags) == 0);
    int r = fs_load();
    craft_root = fs_committed();
    return r;
}
static int remount(const strand_faults_t *f) { return remount_flags(f, 0); }
static void reopen(void) { CHECK(remount(&faults40) == 0); }
static void initialize(const strand_faults_t *f)
{
    new_image();
    int r = fs_close();
    CHECK(r == 0 || r == -EIO);
    CHECK(fs_image_open(image, f, 0) == 0);
    CHECK(fs_load() == 0);            /* an empty device: formats "/" */
    CHECK(fs_live()->nextino == 2 && fs_committed() != NONE);
    craft_root = fs_committed();
}
static void set_faults(const strand_faults_t *f) { CHECK(strand_set_faults(device(), f) == 0); }
static strand_stats_t stats(void) { strand_stats_t s; store_stats(fs_store(), &s); return s; }

/* Digest of the complete logical state: every linked node's path, mode,
 * size, timestamps and contents. Equal digests mean equal visible states. */
static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const unsigned char *c = p;
    while (n--) { h ^= *c++; h *= UINT64_C(0x100000001b3); }
    return h;
}
static int by_path_cmp(const void *a, const void *b)
{
    return strcmp((*(Node *const *)a)->path, (*(Node *const *)b)->path);
}
static uint64_t digest(void)
{
    size_t n = 0;
    for (Node *x = fs_live()->nodes; x; x = x->next) if (x->path) n++;
    Node **v = malloc(n * sizeof *v);
    CHECK(v);
    n = 0;
    for (Node *x = fs_live()->nodes; x; x = x->next) if (x->path) v[n++] = x;
    qsort(v, n, sizeof *v, by_path_cmp);
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    static unsigned char buf[PAYLOAD];
    for (size_t i = 0; i < n; i++) {
        Node *x = v[i];
        uint64_t f[6] = {x->mode, x->size, (uint64_t)x->mtime.tv_sec, (uint64_t)x->mtime.tv_nsec,
                         (uint64_t)x->ctime.tv_sec, (uint64_t)x->ctime.tv_nsec};
        h = fnv(h, x->path, strlen(x->path) + 1);
        h = fnv(h, f, sizeof f);
        for (uint64_t at = 0; S_ISREG(x->mode) && at < x->size; at += PAYLOAD) {
            CHECK(ns_chunk(fs_store(), x, at / PAYLOAD, buf) == 0);
            size_t part = x->size - at < PAYLOAD ? (size_t)(x->size - at) : PAYLOAD;
            h = fnv(h, buf, part);
        }
    }
    free(v);
    return h;
}

static uint64_t digest_without(const char *skip)
{
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (Node *x = fs_live()->nodes; x; x = x->next) {
        if (!x->path || !strcmp(x->path, skip)) continue;
        uint64_t f[3] = {x->mode, x->size, x->ino};
        uint64_t e = fnv(fnv(UINT64_C(0xcbf29ce484222325), x->path, strlen(x->path)), f, sizeof f);
        h ^= e; /* order-independent */
    }
    return h;
}

/* ---- semantics and deterministic crash boundaries ---- */

static void semantics_test(void)
{
    initialize(&faults40);
    CHECK(fs_mkdir("/dir", 0755) == 0);
    struct fuse_file_info fi = {0};
    CHECK(fs_create("/dir/file", 0644, &fi) == 0);
    CHECK(fs_write("/dir/file", "abc", 3, PAYLOAD + 7, &fi) == 3);
    char buf[20]; memset(buf, 1, sizeof buf);
    CHECK(fs_read("/dir/file", buf, 10, PAYLOAD, &fi) == 10);
    CHECK(!memcmp(buf, "\0\0\0\0\0\0\0abc", 10));
    CHECK(fs_truncate("/dir/file", PAYLOAD + 8, &fi) == 0);
    CHECK(fs_truncate("/dir/file", PAYLOAD + 20, &fi) == 0);
    CHECK(fs_read("/dir/file", buf, 13, PAYLOAD + 7, &fi) == 13);
    CHECK(buf[0] == 'a'); for (int i = 1; i < 13; i++) CHECK(buf[i] == 0);
    CHECK(fs_rmdir("/dir") == -ENOTEMPTY);
    Node *n; CHECK(ns_lookup(fs_live(), "/dir/file/no", &n) == -ENOTDIR);
    CHECK(fs_rename("/dir", "/dir/inside", 0) == -EINVAL);
    CHECK(fs_unlink("/dir/file") == 0);
    CHECK(fs_read(NULL, buf, 1, PAYLOAD + 7, &fi) == 1 && buf[0] == 'a');
    CHECK(fs_release(NULL, &fi) == 0);
    CHECK(fs_rmdir("/dir") == 0);
    reopen(); CHECK(ns_by_path(fs_live(), "/dir") == NULL);
}

static void add_padding(void)
{
    /* More than one metadata page makes a partially serialized namespace
     * observable, if recovery incorrectly publishes it. */
    for (int i = 0; i < 800; i++) {
        Node *n = calloc(1, sizeof *n); CHECK(n);
        char name[64]; snprintf(name, sizeof name, "/metadata-padding-%04d", i);
        n->path = strdup(name); CHECK(n->path);
        n->mode = S_IFREG | 0644; n->ino = fs_live()->nextino++;
        n->next = fs_live()->nodes; fs_live()->nodes = n;
    }
    CHECK(fs_test_publish_live() == 0);
}
static void remove_padding(void)
{
    Node **p = &fs_live()->nodes;
    while (*p) {
        Node *x = *p;
        if (x->path && strncmp(x->path, "/metadata-padding-", 18) == 0) {
            *p = x->next; free(x->path); free(x->ext); free(x);
        } else p = &x->next;
    }
}
static unsigned boundary_test(int rename_test, int torn)
{
    add_padding();
    size_t len = PAYLOAD * 2 + 200;
    char *old = malloc(len), *fresh = malloc(len), *got = malloc(len);
    CHECK(old && fresh && got); memset(old, 'A', len); memset(fresh, 'B', len);
    CHECK(fs_create("/atomic", 0644, NULL) == 0);
    CHECK(fs_write("/atomic", old, len, 0, NULL) == (int)len);
    /* 3 DATA + 2 META + COMMIT for the write; 2 META + COMMIT for rename. */
    unsigned boundaries = rename_test ? 3 : 6;
    for (unsigned step = 1; step <= boundaries; step++) {
        fflush(NULL);
        pid_t child = fork(); CHECK(child >= 0);
        if (!child) {
            strand_faults_t f = faults40;
            f.seed += step; f.crash_at = step; f.crash_torn = torn;
            if (strand_set_faults(device(), &f)) _exit(91);
            int r = rename_test ? fs_rename("/atomic", "/renamed", 0)
                : fs_write("/atomic", fresh, len, 0, NULL);
            (void)r; _exit(90); /* Every chosen boundary must be reached. */
        }
        int status; CHECK(waitpid(child, &status, 0) == child);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        reopen();
        /* Only a completed COMMIT append publishes the new state. */
        int expect_new = !torn && step == boundaries;
        if (rename_test) {
            Node *a = ns_by_path(fs_live(), "/atomic"), *b = ns_by_path(fs_live(), "/renamed");
            CHECK((a != NULL) != (b != NULL));
            CHECK(expect_new ? b != NULL : a != NULL);
            CHECK(fs_read(a ? "/atomic" : "/renamed", got, len, 0, NULL) == (int)len);
            CHECK(!memcmp(got, old, len));
            if (b) CHECK(fs_rename("/renamed", "/atomic", 0) == 0);
        } else {
            CHECK(fs_read("/atomic", got, len, 0, NULL) == (int)len);
            CHECK(!memcmp(got, expect_new ? fresh : old, len));
            CHECK(fs_write("/atomic", old, len, 0, NULL) == (int)len);
        }
    }
    free(old); free(fresh); free(got);
    remove_padding();
    CHECK(fs_unlink("/atomic") == 0);
    return boundaries;
}

/* ---- bounded retries and persistent failures ---- */

static void fixture(void)
{
    initialize(&nofaults);
    static char data[PAYLOAD * 2 + 500];
    for (size_t i = 0; i < sizeof data; i++) data[i] = (char)(i * 31 + 7);
    CHECK(fs_mkdir("/d", 0755) == 0);
    CHECK(fs_mkdir("/d/sub", 0755) == 0);
    CHECK(fs_create("/d/sub/x", 0644, NULL) == 0);
    CHECK(fs_create("/f", 0644, NULL) == 0);
    CHECK(fs_write("/f", data, sizeof data, 0, NULL) == (int)sizeof data);
    CHECK(fs_create("/g", 0644, NULL) == 0);
    CHECK(fs_write("/g", "small", 5, 0, NULL) == 5);
}

static int op_create(void) { return fs_create("/new", 0644, NULL); }
static int op_mkdir(void) { return fs_mkdir("/newdir", 0755); }
static int op_overwrite(void)
{
    char b[40]; memset(b, 'Z', sizeof b);
    int r = fs_write("/f", b, sizeof b, PAYLOAD - 20, NULL); /* spans two chunks */
    return r < 0 ? r : 0;
}
static int op_append(void) { int r = fs_write("/g", "-more", 5, 5, NULL); return r < 0 ? r : 0; }
static int op_shrink(void) { return fs_truncate("/f", PAYLOAD + 5, NULL); }
static int op_grow(void) { return fs_truncate("/g", 3 * PAYLOAD, NULL); }
static int op_unlink(void) { return fs_unlink("/g"); }
static int op_rename_dir(void) { return fs_rename("/d", "/d2", 0); }
static int op_rename_replace(void) { return fs_rename("/f", "/g", 0); }
static int op_utimens(void) { return fs_utimens("/f", NULL, NULL); }

static const struct { const char *name; int (*fn)(void); } ops[] = {
    {"create", op_create}, {"mkdir", op_mkdir}, {"overwrite", op_overwrite},
    {"append-write", op_append}, {"truncate-shrink", op_shrink}, {"truncate-grow", op_grow},
    {"unlink", op_unlink}, {"rename-dir", op_rename_dir}, {"rename-replace", op_rename_replace},
    {"utimens", op_utimens},
};
#define NOPS (sizeof ops / sizeof *ops)

/* Persistent EIO from the k-th append of an operation, for every k: the
 * operation fails with EIO after exactly WRITE_ATTEMPTS attempts, leaves the
 * live state unchanged, does not degrade, and later operations proceed once
 * the failure clears. The state survives a remount. Returns the number of
 * (operation, stage) cases run. */
static unsigned persistent_failure_test(void)
{
    unsigned cases = 0;
    for (size_t o = 0; o < NOPS; o++) {
        fixture();
        for (uint64_t k = 1;; k++) {
            uint64_t before = digest();
            strand_faults_t f = {.fail_at = k, .fail_mode = STRAND_FAIL_EIO};
            set_faults(&f);
            uint64_t a0 = stats().append_attempts;
            int r = ops[o].fn();
            uint64_t attempts = stats().append_attempts - a0;
            set_faults(&nofaults);
            if (r == 0) {
                /* k exceeds the operation's appends: it completed. */
                CHECK(k > 1);
                uint64_t after = digest();
                CHECK(after != before || !strcmp(ops[o].name, "utimens"));
                CHECK(remount(&nofaults) == 0 && digest() == after);
                break;
            }
            cases++;
            CHECK(r == -EIO);
            CHECK(attempts == k - 1 + WRITE_ATTEMPTS); /* bounded */
            CHECK(digest() == before && !fs_degraded());
            /* An unrelated operation proceeds once the device recovers. */
            char name[48]; snprintf(name, sizeof name, "/ok-%llu", (unsigned long long)k);
            CHECK(fs_mkdir(name, 0755) == 0);
            uint64_t live = digest();
            CHECK(remount(&nofaults) == 0 && digest() == live);
            CHECK(fs_rmdir(name) == 0);
            CHECK(k < 20);
        }
    }
    return cases;
}

static void retry_policy_test(void)
{
    /* Every attempt fails (fault rate 1): bounded, controlled EIO. */
    fixture();
    uint64_t before = digest();
    strand_faults_t all = {.fault_rate = 1.0, .seed = 1};
    set_faults(&all);
    uint64_t a0 = stats().append_attempts;
    CHECK(fs_mkdir("/never", 0755) == -EIO);
    CHECK(stats().append_attempts - a0 == WRITE_ATTEMPTS);
    CHECK(fs_write("/g", "x", 1, 0, NULL) == -EIO);
    CHECK(digest() == before && !fs_degraded());
    set_faults(&nofaults);
    CHECK(fs_mkdir("/later", 0755) == 0);
    uint64_t after = digest();
    CHECK(remount(&nofaults) == 0 && digest() == after);

    /* ENOSPC is permanent: one attempt, no retry, state unchanged. */
    before = digest();
    strand_faults_t nospc = {.fail_at = 1, .fail_count = 0, .fail_mode = STRAND_FAIL_ENOSPC};
    set_faults(&nospc);
    a0 = stats().append_attempts;
    CHECK(fs_create("/full", 0644, NULL) == -ENOSPC);
    CHECK(stats().append_attempts - a0 == 1 && digest() == before && !fs_degraded());
    set_faults(&nofaults);

    /* Transient window shorter than the budget: the operation succeeds. */
    strand_faults_t window = {.fail_at = 1, .fail_count = WRITE_ATTEMPTS - 1};
    set_faults(&window);
    CHECK(fs_create("/eventually", 0644, NULL) == 0);
    after = digest();
    CHECK(remount(&nofaults) == 0 && digest() == after);
}

/* Lying appends (frame written, error reported) at every stage: the device
 * verifies and succeeds, so the operation succeeds once, with no duplicate
 * blocks. Unverifiable appends: the operation fails, the file system
 * degrades to read-only, and the media decides the outcome on remount. */
static void ambiguous_append_test(void)
{
    /* Count the appends of the operation under test. */
    fixture();
    set_faults(&nofaults);
    uint64_t ok0 = stats().appends_ok;
    CHECK(op_overwrite() == 0);
    uint64_t n = stats().appends_ok - ok0;
    CHECK(n == 4); /* 2 DATA + 1 META + COMMIT */
    for (uint64_t k = 1; k <= n; k++) {
        fixture();
        strand_faults_t lie = {.fail_at = k, .fail_count = 1, .fail_mode = STRAND_FAIL_LIE};
        strand_stats_t s0 = stats();
        set_faults(&lie);
        CHECK(op_overwrite() == 0 && !fs_degraded());
        strand_stats_t s = stats();
        CHECK(s.appends_ok - s0.appends_ok == n && s.append_attempts - s0.append_attempts == n &&
              s.reconciled - s0.reconciled == 1);
        uint64_t after = digest();
        CHECK(remount(&nofaults) == 0 && digest() == after);
    }
    for (uint64_t k = 1; k <= n; k++) {
        fixture();
        uint64_t before = digest();
        strand_faults_t unv = {.fail_at = k, .fail_count = 1, .fail_mode = STRAND_FAIL_UNVERIFIABLE};
        set_faults(&unv);
        CHECK(op_overwrite() == -EIO);
        CHECK(fs_degraded() && strand_poisoned(device()));
        CHECK(digest() == before);                    /* live view: last known published */
        CHECK(fs_mkdir("/blocked", 0755) == -EROFS);  /* no mutation on an uncertain root */
        char b[8];
        CHECK(fs_read("/g", b, 5, 0, NULL) == 5);     /* reads continue */
        /* Remount: the frame was written in full, so the outcome is
         * "published" exactly when the ambiguous append was the COMMIT. */
        CHECK(remount(&nofaults) == 0);
        uint64_t recovered = digest();
        if (k == n) {
            /* Timestamps differ from the separate run; compare contents. */
            Node *x = ns_by_path(fs_live(), "/f");
            CHECK(x && fs_read("/f", b, 1, PAYLOAD - 20, NULL) == 1 && b[0] == 'Z');
        } else {
            CHECK(recovered == before);
        }
    }
}

/* A different valid frame where the intended one was written: the device
 * poisons itself; the file system degrades; the foreign block is not a valid
 * StratumFS block, so a remount refuses (EIO) rather than mounting it. A
 * partial frame with an error is a definite failure and is retried. */
static void foreign_and_partial_append_test(void)
{
    fixture();
    uint64_t before = digest();
    strand_faults_t foreign = {.fail_at = 1, .fail_count = 1, .fail_mode = STRAND_FAIL_FOREIGN};
    set_faults(&foreign);
    CHECK(op_overwrite() == -EIO && fs_degraded() && strand_poisoned(device()) && digest() == before);
    CHECK(fs_mkdir("/x", 0755) == -EROFS);
    CHECK(remount(&nofaults) == -EIO);

    fixture();
    strand_faults_t partial = {.fail_at = 2, .fail_count = 1, .fail_mode = STRAND_FAIL_PARTIAL};
    strand_stats_t s0 = stats();
    set_faults(&partial);
    CHECK(op_overwrite() == 0 && !fs_degraded());
    strand_stats_t s1 = stats();
    CHECK(s1.append_attempts - s0.append_attempts == 5 && s1.appends_ok - s0.appends_ok == 4);
    uint64_t after = digest();
    CHECK(remount(&nofaults) == 0 && digest() == after);
}

/* --sync: the pre-commit barrier and the post-commit durability point. */
static void sync_semantics_test(void)
{
    fs_set_sync(1);
    /* Case B: both syncs succeed. */
    fixture();
    uint64_t s0 = stats().syncs;
    CHECK(fs_create("/b", 0644, NULL) == 0);
    CHECK(stats().syncs == s0 + 2 && !fs_degraded());

    /* Case A: the barrier before COMMIT fails. Nothing is published. */
    fixture();
    uint64_t before = digest();
    strand_faults_t pre = {.sync_fail_at = 1, .sync_fail_count = 1};
    set_faults(&pre);
    CHECK(fs_create("/a", 0644, NULL) == -EIO);
    CHECK(fs_degraded() && digest() == before && ns_by_path(fs_live(), "/a") == NULL);
    CHECK(fs_mkdir("/x", 0755) == -EROFS && fs_unlink("/g") == -EROFS);
    CHECK(remount(&nofaults) == 0 && digest() == before);
    CHECK(!fs_degraded() && fs_mkdir("/x", 0755) == 0); /* remount clears it */

    /* Case C: COMMIT appended, then the durability sync fails. The new state
     * is published and adopted (not rolled back); EIO reports unknown
     * durability; further mutations are refused. */
    fixture();
    strand_faults_t post = {.sync_fail_at = 2, .sync_fail_count = 1};
    set_faults(&post);
    CHECK(fs_create("/c", 0644, NULL) == -EIO);
    CHECK(fs_degraded() && ns_by_path(fs_live(), "/c") != NULL);
    uint64_t live = digest();
    CHECK(fs_write("/g", "y", 1, 0, NULL) == -EROFS);
    CHECK(remount(&nofaults) == 0 && digest() == live && ns_by_path(fs_live(), "/c"));

    /* Process death right after a complete COMMIT append (before the
     * durability sync and before the callback returns): recovery selects
     * the new state. */
    fixture();
    fflush(NULL);
    pid_t child = fork(); CHECK(child >= 0);
    if (!child) {
        strand_faults_t f = {.crash_at = 2}; /* create = META + COMMIT */
        if (strand_set_faults(device(), &f)) _exit(91);
        (void)fs_create("/d1", 0644, NULL);
        _exit(90);
    }
    int st; CHECK(waitpid(child, &st, 0) == child && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    CHECK(remount(&nofaults) == 0 && ns_by_path(fs_live(), "/d1") != NULL);
    fs_set_sync(0);
}

/* ---- malformed snapshots ---- */

/* Snapshot fixtures are written field by field in the persistent
 * little-endian encoding (docs/format.md). */
static void put64s(Stream *b, uint64_t v)
{
    unsigned char x[8];
    fmt_put64(x, v);
    CHECK(stream_put(b, x, sizeof x) == 0);
}
static void put_fields(Stream *b, const uint64_t *f, size_t n) { for (size_t i = 0; i < n; i++) put64s(b, f[i]); }
static void node(Stream *b, uint64_t ino, uint64_t mode, uint64_t size, const char *path,
                 const Extent *ext, uint64_t count, uint64_t nsec, uint64_t reserved)
{
    uint64_t f[10] = {ino, mode, size, 1, nsec, 1, 0, strlen(path), count, reserved};
    put_fields(b, f, 10);
    CHECK(stream_put(b, path, strlen(path)) == 0);
    for (uint64_t k = 0; k < count; k++) { put64s(b, ext[k].index); put64s(b, ext[k].address); }
}
/* Publish an arbitrary snapshot stream as META pages plus COMMIT. */
static void publish(Stream *b, int commit_payload)
{
    uint64_t next = NONE;
    for (size_t end = b->size; end;) {
        size_t start = end > PAYLOAD ? end - PAYLOAD : 0;
        CHECK(append_block(META, next, b->p + start, end - start, &next) == 0);
        end = start;
    }
    uint64_t root;
    CHECK(append_block(COMMIT, next, "x", commit_payload ? 1 : 0, &root) == 0);
    craft_root = root;
}

enum { M_COUNT_HUGE, M_PATHLEN_HUGE, M_EXTCOUNT_HUGE, M_DUP_PATH, M_NO_ROOT, M_ROOT_FILE,
       M_NO_PARENT, M_PARENT_FILE, M_EXT_PAST_EOF, M_DUP_EXT, M_DIR_SIZE, M_INO_RANGE, M_DUP_INO,
       M_BAD_MODE, M_BAD_NSEC, M_PATH_SLASHES, M_PATH_RELATIVE, M_PATH_DOTDOT, M_PATH_NUL,
       M_TRAILING, M_RESERVED, M_SHORT, M_COMMIT_PAYLOAD, M_META_TO_DATA, M_COMMIT_TO_DATA,
       M_BAD_TYPE, M_ROOT_NOT_COMMIT, M_COUNT };

static void malformed_case(int m)
{
    initialize(&nofaults);
    uint64_t data_block;
    unsigned char chunkbuf[PAYLOAD];
    memset(chunkbuf, 'D', sizeof chunkbuf);
    CHECK(append_block(DATA, NONE, chunkbuf, PAYLOAD, &data_block) == 0);
    Extent e1 = {0, data_block}, e2[2] = {{0, data_block}, {0, data_block}};
    Stream b = {0};
    uint64_t nodes = 2;
    if (m == M_COUNT_HUGE) nodes = UINT64_MAX;
    if (m == M_NO_ROOT || m == M_SHORT) nodes = 1;
    if (m == M_PARENT_FILE) nodes = 3;
    put64s(&b, 10); /* nextino */
    if (m == M_SHORT) { publish(&b, 0); goto check; }
    put64s(&b, nodes);
    if (m != M_NO_ROOT) node(&b, 1, m == M_ROOT_FILE ? (S_IFREG | 0644) : (S_IFDIR | 0755), 0, "/", NULL, 0, 0, 0);
    switch (m) {
    case M_PATHLEN_HUGE: {
        uint64_t f[10] = {2, S_IFREG | 0644, 0, 0, 0, 0, 0, UINT64_C(1) << 40, 0, 0};
        put_fields(&b, f, 10);
        break;
    }
    case M_EXTCOUNT_HUGE: {
        uint64_t f[10] = {2, S_IFREG | 0644, PAYLOAD, 0, 0, 0, 0, 2, UINT64_MAX / 16, 0};
        put_fields(&b, f, 10);
        CHECK(stream_put(&b, "/f", 2) == 0);
        break;
    }
    case M_DUP_PATH: node(&b, 2, S_IFDIR | 0755, 0, "/", NULL, 0, 0, 0); break;
    case M_NO_PARENT: node(&b, 2, S_IFREG | 0644, 0, "/missing/f", NULL, 0, 0, 0); break;
    case M_PARENT_FILE:
        node(&b, 2, S_IFREG | 0644, 0, "/f", NULL, 0, 0, 0);
        node(&b, 3, S_IFREG | 0644, 0, "/f/child", NULL, 0, 0, 0);
        break;
    case M_EXT_PAST_EOF: { Extent far = {5, data_block}; node(&b, 2, S_IFREG | 0644, 10, "/f", &far, 1, 0, 0); break; }
    case M_DUP_EXT: node(&b, 2, S_IFREG | 0644, 10, "/f", e2, 2, 0, 0); break;
    case M_DIR_SIZE: node(&b, 2, S_IFDIR | 0755, 4096, "/d", NULL, 0, 0, 0); break;
    case M_INO_RANGE: node(&b, 10, S_IFREG | 0644, 0, "/f", NULL, 0, 0, 0); break;
    case M_DUP_INO: node(&b, 1, S_IFREG | 0644, 0, "/f", NULL, 0, 0, 0); break;
    case M_BAD_MODE: node(&b, 2, S_IFLNK | 0777, 0, "/l", NULL, 0, 0, 0); break;
    case M_BAD_NSEC: node(&b, 2, S_IFREG | 0644, 0, "/f", NULL, 0, 1000000000u, 0); break;
    case M_PATH_SLASHES: node(&b, 2, S_IFREG | 0644, 0, "//f", NULL, 0, 0, 0); break;
    case M_PATH_RELATIVE: node(&b, 2, S_IFREG | 0644, 0, "f", NULL, 0, 0, 0); break;
    case M_PATH_DOTDOT: node(&b, 2, S_IFDIR | 0755, 0, "/..", NULL, 0, 0, 0); break;
    case M_PATH_NUL: {
        uint64_t f[10] = {2, S_IFREG | 0644, 0, 0, 0, 0, 0, 3, 0, 0};
        put_fields(&b, f, 10);
        CHECK(stream_put(&b, "/a\0", 3) == 0);
        break;
    }
    case M_TRAILING: node(&b, 2, S_IFREG | 0644, 10, "/f", &e1, 1, 0, 0); put64s(&b, 0); break;
    case M_RESERVED: node(&b, 2, S_IFREG | 0644, 0, "/f", NULL, 0, 0, 1); break;
    default: node(&b, 2, S_IFREG | 0644, 10, "/f", &e1, 1, 0, 0); break;
    }
    if (m == M_COMMIT_PAYLOAD) { publish(&b, 1); goto check; }
    if (m == M_META_TO_DATA || m == M_COMMIT_TO_DATA) {
        /* A META page whose next link names a DATA block; or a COMMIT whose
         * snapshot link names a DATA block. */
        uint64_t meta, root;
        if (m == M_META_TO_DATA) {
            CHECK(append_block(META, data_block, b.p, b.size, &meta) == 0);
            CHECK(append_block(COMMIT, meta, NULL, 0, &root) == 0);
        } else {
            CHECK(append_block(COMMIT, data_block, NULL, 0, &root) == 0);
        }
        craft_root = root;
        goto check;
    }
    if (m == M_BAD_TYPE) { uint64_t x; CHECK(append_block(7, NONE, "?", 1, &x) == 0); goto check; }
    if (m == M_ROOT_NOT_COMMIT) {
        /* A staged block whose committed-root field names a DATA block. */
        uint64_t x; craft_root = data_block;
        CHECK(append_block(META, NONE, "?", 1, &x) == 0);
        goto check;
    }
    publish(&b, 0);
check:
    free(b.p);
    int r = remount(&nofaults);
    if (r != -EIO) fprintf(stderr, "malformed case %d: load() returned %d\n", m, r);
    CHECK(r == -EIO);
}

/* ---- file-handle references ---- */

static Node *node_at(const char *path) { return ns_by_path(fs_live(), path); }

static void handle_reference_test(void)
{
    struct fuse_file_info fi = {0}, held = {0}, orphan = {0};

    /* Successful create: exactly one reference, delivered as fi->fh. */
    fixture();
    CHECK(fs_create("/ok", 0644, &fi) == 0);
    CHECK(fi.fh == node_at("/ok")->ino && node_at("/ok")->opens == 1);
    CHECK(fs_release(NULL, &fi) == 0 && node_at("/ok")->opens == 0);

    /* Definite pre-publication failure: no node, no reference, no handle. */
    memset(&fi, 0, sizeof fi);
    strand_faults_t eio = {.fail_at = 1, .fail_count = WRITE_ATTEMPTS};
    set_faults(&eio);
    CHECK(fs_create("/failed", 0644, &fi) == -EIO && fi.fh == 0 && node_at("/failed") == NULL);
    set_faults(&nofaults);

    /* Opening a directory takes no reference. */
    CHECK(fs_open("/d", &fi) == -EISDIR && node_at("/d")->opens == 0);

    /* Published create whose durability sync fails (--sync Case C): the file
     * exists in the published namespace, EIO is returned, no handle is
     * delivered and no reference remains. */
    fs_set_sync(1);
    fixture();
    CHECK(fs_open("/g", &held) == 0 && node_at("/g")->opens == 1);
    CHECK(fs_open("/f", &orphan) == 0);
    CHECK(fs_unlink("/f") == 0);                 /* open-after-unlink */
    Node *unlinked = ns_by_ino(fs_live(), orphan.fh);
    CHECK(unlinked && unlinked->path == NULL && unlinked->opens == 1);
    memset(&fi, 0, sizeof fi);
    strand_faults_t post = {.sync_fail_at = 2, .sync_fail_count = 1};
    set_faults(&post);
    CHECK(fs_create("/c", 0644, &fi) == -EIO);
    CHECK(fs_degraded() && fi.fh == 0);
    CHECK(node_at("/c") != NULL && node_at("/c")->opens == 0);   /* no leaked reference */
    CHECK(fs_mkdir("/x", 0755) == -EROFS);
    /* Cleanup still works in degraded mode: existing handles release, and an
     * unlinked file is freed on its last release. */
    char b[8];
    CHECK(fs_read(NULL, b, 5, 0, &held) == 5);
    CHECK(fs_release(NULL, &held) == 0 && node_at("/g")->opens == 0);
    CHECK(fs_release(NULL, &orphan) == 0 && ns_by_ino(fs_live(), orphan.fh) == NULL);
    unsigned total = 0;
    for (Node *n = fs_live()->nodes; n; n = n->next) total += n->opens;
    CHECK(total == 0);
    CHECK(remount(&nofaults) == 0 && node_at("/c") != NULL && node_at("/f") == NULL);
    fs_set_sync(0);
}

/* ---- limits that must keep every published snapshot loadable ---- */

static void limits_test(void)
{
    fixture();
    static char path[MAX_PATH + 64];
    memset(path, 'p', sizeof path);
    path[0] = '/';
    path[MAX_PATH + 1] = 0;                          /* MAX_PATH + 1 bytes */
    CHECK(fs_mkdir(path, 0755) == -ENAMETOOLONG);
    /* Build a tree whose deepest path is just under the limit, then try to
     * rename its top directory to a longer name. */
    char *cur = path;
    strcpy(cur, "/top");
    while (strlen(cur) + 256 < MAX_PATH - 10) {
        CHECK(fs_mkdir(cur, 0755) == 0);
        size_t len = strlen(cur);
        cur[len] = '/';
        memset(cur + len + 1, 'n', 250);
        cur[len + 251] = 0;
    }
    CHECK(fs_mkdir(cur, 0755) == 0);
    uint64_t before = digest();
    char longer[300];
    longer[0] = '/';
    memset(longer + 1, 'L', 200);
    longer[201] = 0;
    CHECK(fs_rename("/top", longer, 0) == -ENAMETOOLONG && digest() == before);
    CHECK(fs_rename("/top", "/t", 0) == 0);          /* shorter is fine */
    uint64_t after = digest();
    CHECK(remount(&nofaults) == 0 && digest() == after);

    /* Inode numbers exhausted: creation fails cleanly; image stays valid. */
    fs_live()->nextino = UINT64_MAX;
    CHECK(fs_test_publish_live() == 0);
    CHECK(fs_create("/one-too-many", 0644, NULL) == -ENOSPC);
    after = digest();
    CHECK(remount(&nofaults) == 0 && digest() == after && fs_live()->nextino == UINT64_MAX);
}

/* ---- application fsync ---- */

static void app_fsync_test(void)
{
    fixture();
    uint64_t s0 = stats().syncs;
    CHECK(fs_fsync("/g", 0, NULL) == 0 && fs_fsyncdir("/d", 0, NULL) == 0);
    CHECK(stats().syncs == s0 + 2 && !fs_degraded());
    /* A failed fsync: EIO, degraded; the published state is unaffected and
     * a retried fsync cannot claim durability. */
    CHECK(fs_write("/g", "SYNC", 4, 0, NULL) == 4);
    uint64_t live = digest();
    strand_faults_t f = {.sync_fail_at = 1, .sync_fail_count = 1};
    set_faults(&f);
    CHECK(fs_fsync("/g", 0, NULL) == -EIO && fs_degraded());
    CHECK(fs_fsync("/g", 0, NULL) == -EIO);          /* not a false success */
    CHECK(fs_mkdir("/x", 0755) == -EROFS && digest() == live);
    CHECK(remount(&nofaults) == 0 && digest() == live);
}

/* ---- corruption of blocks reachable from a valid COMMIT ---- */

static void corrupt_image_byte(uint64_t at)
{
    CHECK(fs_close() == 0);
    int fd = open(image, O_RDWR);
    unsigned char c;
    CHECK(fd >= 0 && pread(fd, &c, 1, (off_t)at) == 1);
    c ^= 0x20;
    CHECK(pwrite(fd, &c, 1, (off_t)at) == 1);
    close(fd);
}

static void reachable_corruption_test(void)
{
    /* 1. A META page of the committed snapshot (not the newest block). */
    fixture();
    for (int i = 0; i < 900; i++) {                  /* make the snapshot 2 pages */
        char name[48]; snprintf(name, sizeof name, "/pad-%04d", i);
        Node *n = calloc(1, sizeof *n); CHECK(n);
        n->path = strdup(name); n->mode = S_IFREG | 0644; n->ino = fs_live()->nextino++;
        n->next = fs_live()->nodes; fs_live()->nodes = n;
    }
    CHECK(fs_test_publish_live() == 0);
    unsigned char buf[STRAND_MAX_BLOCK_SIZE]; Header h;
    CHECK(store_read(fs_store(), fs_committed(), buf, &h) == 0 && h.type == COMMIT);
    uint64_t first_meta = h.next;
    CHECK(store_read(fs_store(), first_meta, buf, &h) == 0 && h.type == META && h.next != NONE);
    corrupt_image_byte(h.next + 32 + 40 + 100);      /* inside the second page */
    CHECK(remount(&nofaults) == -EIO);               /* never an older snapshot */
    CHECK(remount_flags(&nofaults, STRAND_DISCARD_CORRUPT_TAIL) == -EIO); /* override cannot mask it */

    /* 2-6, 8. DATA blocks: a file with a hole in chunk 0, data in chunks 1-2. */
    fixture();
    static char data[2 * PAYLOAD];
    memset(data, 'Q', PAYLOAD); memset(data + PAYLOAD, 'R', PAYLOAD);
    CHECK(fs_create("/s", 0644, NULL) == 0);
    CHECK(fs_write("/s", data, sizeof data, PAYLOAD, NULL) == (int)sizeof data);
    Node *x = node_at("/s");
    uint64_t chunk1 = 0;
    for (size_t k = 0; k < x->count; k++) if (x->ext[k].index == 1) chunk1 = x->ext[k].address;
    CHECK(chunk1);
    corrupt_image_byte(chunk1 + 32 + 40 + 1000);
    CHECK(remount(&nofaults) == 0);                  /* detected lazily, on access */
    uint64_t before = digest_without("/s");
    static char got[3 * PAYLOAD];
    CHECK(fs_read("/s", got, 100, 0, NULL) == 100);  /* the hole still reads zeros */
    for (int i = 0; i < 100; i++) CHECK(got[i] == 0);
    CHECK(fs_read("/s", got, 100, 2 * PAYLOAD, NULL) == 100 && got[0] == 'R'); /* intact chunk */
    CHECK(fs_read("/s", got, 100, PAYLOAD + 5, NULL) == -EIO);  /* damaged chunk: an error, not data */
    CHECK(fs_read("/s", got, 200, PAYLOAD - 100, NULL) == -EIO); /* hole -> damaged: whole request fails */
    CHECK(fs_read("/s", got, 200, 2 * PAYLOAD - 100, NULL) == -EIO); /* damaged -> intact */
    CHECK(fs_write("/s", "zz", 2, PAYLOAD + 7, NULL) == -EIO);  /* read-modify-write of damage */
    CHECK(fs_truncate("/s", PAYLOAD + 10, NULL) == -EIO);       /* shrink inside the damage */
    CHECK(!fs_degraded() && digest_without("/s") == before);
    /* Operations that do not read the damaged chunk still work, and replacing
     * the whole damaged chunk heals the file. */
    CHECK(fs_write("/s", data, PAYLOAD, PAYLOAD, NULL) == PAYLOAD);
    CHECK(fs_read("/s", got, 10, PAYLOAD + 5, NULL) == 10 && got[0] == 'Q');
    CHECK(fs_truncate("/s", PAYLOAD / 2, NULL) == 0);
}

/* Damaged references that are only detected on access must fail the access,
 * never return fabricated contents. */
static void bad_reference_test(void)
{
    initialize(&nofaults);
    uint64_t meta;
    CHECK(append_block(META, NONE, "not data", 8, &meta) == 0);
    Stream b = {0};
    Extent wrong_type = {0, meta}, nowhere = {0, UINT64_C(1) << 40};
    put64s(&b, 10); put64s(&b, 3);
    node(&b, 1, S_IFDIR | 0755, 0, "/", NULL, 0, 0, 0);
    node(&b, 2, S_IFREG | 0644, 100, "/wrongtype", &wrong_type, 1, 0, 0);
    node(&b, 3, S_IFREG | 0644, 100, "/nowhere", &nowhere, 1, 0, 0);
    publish(&b, 0);
    free(b.p);
    CHECK(remount(&nofaults) == 0);
    char buf[100];
    CHECK(fs_read("/wrongtype", buf, sizeof buf, 0, NULL) == -EIO);
    CHECK(fs_read("/nowhere", buf, sizeof buf, 0, NULL) == -EIO);
    /* A write that must read-modify-write the damaged chunk fails cleanly. */
    CHECK(fs_write("/nowhere", "x", 1, 0, NULL) == -EIO && !fs_degraded());
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    /* STRATUMFS_TEST_CACHE_MIB=N runs every test with an N MiB DATA cache. */
    const char *cache = getenv("STRATUMFS_TEST_CACHE_MIB");
    uint64_t mib = 0;
    if (cache) CHECK(cache_parse_mib(cache, &mib) == 0);
    fs_set_cache_mib(mib);
    if (mib) printf("     (every mount with a %llu MiB DATA cache)\n", (unsigned long long)mib);

    semantics_test();
    printf("ok   semantics (sparse, truncate/regrow, open-after-unlink, errors), 40%% faults\n");

    unsigned boundaries = 0;
    for (int torn = 0; torn <= 1; torn++) {
        boundaries += boundary_test(0, torn);
        boundaries += boundary_test(1, torn);
    }
    CHECK(boundaries == 18);
    printf("ok   %u deterministic crash boundaries (after-append and torn-append, 40%% faults)\n", boundaries);

    retry_policy_test();
    printf("ok   retry policy (budget %d attempts, permanent ENOSPC, transient window)\n", WRITE_ATTEMPTS);

    unsigned cases = persistent_failure_test();
    printf("ok   persistent EIO at every append stage: %u cases over %zu operations\n", cases, NOPS);

    ambiguous_append_test();
    foreign_and_partial_append_test();
    printf("ok   ambiguous appends (lying, unverifiable at every stage; foreign; partial)\n");

    sync_semantics_test();
    printf("ok   --sync publication/durability semantics (cases A, B, C, crash after COMMIT)\n");

    for (int m = 0; m < M_COUNT; m++) malformed_case(m);
    bad_reference_test();
    printf("ok   %d malformed snapshots rejected at mount; 2 bad references fail on access\n", M_COUNT);

    reachable_corruption_test();
    printf("ok   reachable corruption: damaged META fails the mount (also with the override); "
           "damaged DATA fails exactly the accesses that need it\n");

    handle_reference_test();
    printf("ok   handle references: create/open/release, open-after-unlink, Case C create, degraded cleanup\n");

    limits_test();
    printf("ok   limits: path length at create and rename, inode exhaustion\n");

    app_fsync_test();
    printf("ok   application fsync/fsyncdir, including failure\n");

    CHECK(fs_close() == 0);
    unlink(image);
    puts("PASS: file system");
    return 0;
}
