/* transaction.c - live state, authoritative root, publication and degraded
 * mode (see transaction.h). */
#include "fs.h"
#include "transaction.h"
#include "namespace.h"
#include "snapshot.h"
#include "testing.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct {
    Store store;
    State live;            /* the last state this process published */
    uint64_t committed;    /* authoritative root: the COMMIT of `live` */
    /* Power-loss mode (--sync): fsync before COMMIT (so the snapshot never
     * names blocks that could be lost) and after it (so a successful
     * callback is durable). Without it, commits survive process crashes,
     * not power loss. */
    int sync_commits;
    int durability_error;
    /* Degraded mode: set when the on-device state, or its durability, can
     * no longer be known from inside this process (an append whose outcome
     * is unknown, or a failed fsync). Mutations are refused with EROFS from
     * then on, so no transaction is built on a root that may not match the
     * media; reads continue from the last state this process knows to be
     * published. A remount re-establishes the state from the media. */
    int degraded;
    uint64_t cache_mib;    /* DATA cache for each opened image; 0: none */
} fs = {.committed = NONE};

State *fs_live(void) { return &fs.live; }
Store *fs_store(void) { return &fs.store; }
uint64_t fs_committed(void) { return fs.committed; }
int fs_degraded(void) { return fs.degraded; }
void fs_set_sync(int on) { fs.sync_commits = on; }
void fs_set_cache_mib(uint64_t mib) { fs.cache_mib = mib; }

void fs_degrade(const char *why)
{
    if (!fs.degraded) fprintf(stderr, "stratumfs: %s; refusing modifications until remount\n", why);
    fs.degraded = 1;
    /* Reads now come from the device only, each one verified. */
    store_disable_cache(&fs.store);
}

/* A failed append may have poisoned the device: its outcome is unknown, so
 * no later transaction may be built on the current root. */
static void check_poisoned(void)
{
    if (store_poisoned(&fs.store)) fs_degrade("the device could not determine whether a write completed");
}

/* Encode s, append its META pages and publish them with a COMMIT. */
static int publish(State *s)
{
    Stream b;
    uint64_t first, root;
    int r = snapshot_encode(s, &b);
    if (!r) r = snapshot_write_pages(&fs.store, &b, fs.committed, &first);
    stream_free(&b);
    /* Ordering barrier: the COMMIT must not reach stable storage before the
     * blocks it references. If it fails, nothing is published, but the
     * durability of what was written since the last good sync is unknown. */
    if (!r && fs.sync_commits && store_sync(&fs.store)) {
        fs_degrade("fsync before commit failed");
        r = -EIO;
    }
    if (!r) r = store_append(&fs.store, COMMIT, fs.committed, first, NULL, 0, &root);
    if (!r) {
        /* PUBLICATION POINT: the COMMIT append returned success, so recovery
         * (absent power loss) selects this snapshot. From here on the new
         * state must be adopted; it is never rolled back. */
        fs.committed = root;
        /* DURABILITY CONFIRMATION POINT (--sync only). A failure here does
         * not unpublish anything: the caller adopts the new state and returns
         * EIO to say that its durability is unknown. */
        if (fs.sync_commits && store_sync(&fs.store)) {
            fs_degrade("fsync after commit failed (the operation is published; its durability is unknown)");
            fs.durability_error = 1;
        }
    }
    return r;
}

int txn_begin(Txn *t)
{
    memset(t, 0, sizeof *t);
    check_poisoned();
    if (fs.degraded) return -EROFS;
    t->store = &fs.store;
    t->root = fs.committed;
    return state_copy(&t->s, &fs.live);
}

int txn_finish(Txn *t, int r)
{
    if (!r) state_collect(&t->s);
    if (!r) r = publish(&t->s);
    if (!r) { state_dispose(&fs.live); fs.live = t->s; memset(&t->s, 0, sizeof t->s); }
    else check_poisoned();
    state_dispose(&t->s);
    if (!r && fs.durability_error) { fs.durability_error = 0; r = -EIO; }
    return r;
}

void txn_abort(Txn *t) { state_dispose(&t->s); }

int fs_sync(void)
{
    if (fs.degraded) return -EIO;
    if (store_sync(&fs.store)) { fs_degrade("fsync failed (durability of published state unknown)"); return -EIO; }
    return 0;
}

int fs_image_open(const char *image, const strand_faults_t *faults, unsigned flags)
{
    fs_close();
    int r = store_open(&fs.store, image, faults, flags);
    if (!r && fs.cache_mib && store_enable_cache(&fs.store, fs.cache_mib << 20))
        fprintf(stderr, "stratumfs: cannot allocate the DATA cache; continuing without it\n");
    return r;
}

int fs_load(void)
{
    uint64_t root;
    int r = snapshot_load(&fs.store, &fs.live, &root);
    if (r) return r;
    fs.committed = root;
    if (fs.live.nodes) return 0;
    /* No committed state: format. */
    Node *n = calloc(1, sizeof *n);
    if (!n) return -ENOMEM;
    n->ino = 1; n->mode = S_IFDIR | 0755; n->path = strdup("/");
    if (!n->path) { free(n); return -ENOMEM; }
    ns_stamp(n); fs.live.nodes = n; fs.live.nextino = 2;
    r = publish(&fs.live);
    if (r) state_dispose(&fs.live);
    return r;
}

int fs_mount(const char *image, const strand_faults_t *faults, unsigned flags)
{
    int r = fs_image_open(image, faults, flags);
    if (!r) r = fs_load();
    if (r) fs_close();
    return r;
}

int fs_close(void)
{
    state_dispose(&fs.live);
    int r = store_close(&fs.store);
    fs.committed = NONE; fs.degraded = 0; fs.durability_error = 0;
    return r;
}

/* ---- test hooks (testing.h) ---- */

int fs_test_publish_live(void)
{
    int r = publish(&fs.live);
    if (r) check_poisoned();
    return r;
}
