/* In-process file system tests, including deterministic crash boundaries.
 * A forked child is killed (SIGKILL) at each successive successful device
 * append of a multi-block write and of a rename with a multi-page metadata
 * snapshot: every DATA block, each META page and the final COMMIT. Each
 * boundary is tested twice: killed just after the append completes, and
 * killed midway through writing it (a torn frame). The parent then reopens
 * the image and checks that exactly the old or the new state is visible.
 *
 * This file still uses assert() and includes the implementation directly;
 * both are scheduled for replacement (CHECK macro, test interface). */
#ifdef NDEBUG
#error "fs_test relies on assert(); build it without NDEBUG"
#endif
#define _POSIX_C_SOURCE 200809L
#include "strand.h"
#include <signal.h>
#include <sys/wait.h>
#include <assert.h>
#define STRATUMFS_TEST
#include "../src/stratumfs.c"

static const strand_faults_t faults = {.fault_rate = 0.4, .seed = 537};

static void reopen(const char *image)
{
    dispose(&state); assert(strand_close(device) == 0); committed = NONE;
    device = strand_open(image, &faults); assert(device); assert(load() == 0);
}
static void initialize(const char *image)
{
    committed = NONE; device = strand_open(image, &faults); assert(device);
    state.nextino = 2;
    Node *root = calloc(1, sizeof *root); assert(root);
    root->path = strdup("/"); root->mode = S_IFDIR | 0755; root->ino = 1;
    state.nodes = root; stamp(root); assert(save(&state) == 0);
}
static void boundary_test(const char *image, int rename_test, int torn)
{
    /* More than one metadata page makes a partially serialized namespace
     * observable to this test, if recovery incorrectly publishes it. */
    for (int i = 0; i < 800; i++) {
        Node *n = calloc(1, sizeof *n); assert(n);
        char name[64]; snprintf(name, sizeof name, "/metadata-padding-%04d", i);
        n->path = strdup(name); n->mode = S_IFREG | 0644; n->ino = state.nextino++;
        n->next = state.nodes; state.nodes = n;
    }
    assert(save(&state) == 0);
    size_t len = PAYLOAD * 2 + 200;
    char *old = malloc(len), *fresh = malloc(len), *got = malloc(len);
    assert(old && fresh && got); memset(old, 'A', len); memset(fresh, 'B', len);
    assert(fs_create("/atomic", 0644, NULL) == 0);
    assert(fs_write("/atomic", old, len, 0, NULL) == (int)len);
    /* 3 DATA + 2 META + COMMIT for the write; 2 META + COMMIT for rename. */
    unsigned boundaries = rename_test ? 3 : 6;
    for (unsigned step = 1; step <= boundaries; step++) {
        pid_t child = fork(); assert(child >= 0);
        if (!child) {
            strand_faults_t f = faults;
            f.seed += step; f.crash_at = step; f.crash_torn = torn;
            if (strand_set_faults(device, &f)) _exit(91);
            int r = rename_test ? fs_rename("/atomic", "/renamed", 0)
                : fs_write("/atomic", fresh, len, 0, NULL);
            (void)r; _exit(90); /* Every chosen boundary must be reached. */
        }
        int status; assert(waitpid(child, &status, 0) == child);
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        reopen(image);
        /* Only a completed COMMIT append publishes the new state. */
        int expect_new = !torn && step == boundaries;
        if (rename_test) {
            Node *a = by_path(&state, "/atomic"), *b = by_path(&state, "/renamed");
            assert((a != NULL) != (b != NULL));
            assert(expect_new ? b != NULL : a != NULL);
            assert(fs_read(a ? "/atomic" : "/renamed", got, len, 0, NULL) == (int)len);
            assert(!memcmp(got, old, len));
            if (b) assert(fs_rename("/renamed", "/atomic", 0) == 0);
        } else {
            assert(fs_read("/atomic", got, len, 0, NULL) == (int)len);
            assert(!memcmp(got, expect_new ? fresh : old, len));
            assert(fs_write("/atomic", old, len, 0, NULL) == (int)len);
        }
    }
    free(old); free(fresh); free(got);
}
static void remove_padding(void)
{
    /* Keep each fixture's snapshot at exactly two pages. */
    Node **p = &state.nodes;
    while (*p) {
        Node *x = *p;
        if (x->path && strncmp(x->path, "/metadata-padding-", 18) == 0) {
            *p = x->next; free(x->path); free(x->ext); free(x);
        } else p = &x->next;
    }
}
int main(void)
{
    (void)operations;
    char image[] = "/tmp/stratumfs-unit-XXXXXX";
    int fd = mkstemp(image); assert(fd >= 0); close(fd);
    initialize(image);
    assert(fs_mkdir("/dir", 0755) == 0);
    struct fuse_file_info fi = {0};
    assert(fs_create("/dir/file", 0644, &fi) == 0);
    assert(fs_write("/dir/file", "abc", 3, PAYLOAD + 7, &fi) == 3);
    char buf[20]; memset(buf, 1, sizeof buf);
    assert(fs_read("/dir/file", buf, 10, PAYLOAD, &fi) == 10);
    assert(!memcmp(buf, "\0\0\0\0\0\0\0abc", 10));
    assert(fs_truncate("/dir/file", PAYLOAD + 8, &fi) == 0);
    assert(fs_truncate("/dir/file", PAYLOAD + 20, &fi) == 0);
    assert(fs_read("/dir/file", buf, 13, PAYLOAD + 7, &fi) == 13);
    assert(buf[0] == 'a'); for (int i = 1; i < 13; i++) assert(buf[i] == 0);
    assert(fs_rmdir("/dir") == -ENOTEMPTY);
    Node *n; assert(lookup(&state, "/dir/file/no", &n) == -ENOTDIR);
    assert(fs_rename("/dir", "/dir/inside", 0) == -EINVAL);
    assert(fs_unlink("/dir/file") == 0);
    assert(fs_read(NULL, buf, 1, PAYLOAD + 7, &fi) == 1 && buf[0] == 'a');
    assert(fs_release(NULL, &fi) == 0);
    assert(fs_rmdir("/dir") == 0);
    reopen(image); assert(by_path(&state, "/dir") == NULL);
    unsigned total = 0;
    for (int torn = 0; torn <= 1; torn++) {
        boundary_test(image, 0, torn); remove_padding();
        assert(fs_unlink("/atomic") == 0);
        boundary_test(image, 1, torn); remove_padding();
        assert(fs_unlink("/atomic") == 0);
        total += 9;
    }
    dispose(&state); assert(strand_close(device) == 0); unlink(image);
    printf("PASS: sparse/truncate/open-unlink and %u multi-page crash boundaries "
           "(after-append and torn-append, 40%% write faults)\n", total);
    return 0;
}
