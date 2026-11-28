/*
 * transaction.h - the file system instance: live state, authoritative root,
 * publication, durability and degraded mode.
 *
 * This module is the only owner of the live (published) State and of the
 * authoritative committed root, and the only place that changes either.
 * Every mutation goes through txn_begin / txn_finish:
 *
 *   txn_begin    refuse (EROFS) when degraded, else copy the live state
 *                into the transaction's private candidate
 *   (namespace)  mutate the candidate; stage DATA blocks
 *   txn_finish   on success: collect, encode and append the snapshot's
 *                META pages, [--sync barrier], append COMMIT. The COMMIT
 *                append returning success is the PUBLICATION POINT: the
 *                candidate becomes the live state and the root advances.
 *                [--sync: the DURABILITY CONFIRMATION POINT follows.]
 *                On any failure before publication the candidate is
 *                discarded and nothing changes.
 *
 * One process serves one image; FUSE runs single-threaded.
 */
#ifndef STRATUMFS_TRANSACTION_H
#define STRATUMFS_TRANSACTION_H

#include "fs.h"
#include "store.h"

/* Open the image's device. 0 or -errno from store_open. */
int fs_image_open(const char *image, const strand_faults_t *faults, unsigned flags);
/* Recover the committed state, or format an empty device (a root
 * directory, published as the first commit). 0 or -errno; on failure the
 * live state is empty and the device stays open (fs_close releases it). */
int fs_load(void);
/* fs_image_open + fs_load; on failure everything is released. */
int fs_mount(const char *image, const strand_faults_t *faults, unsigned flags);
/* Release the live state and close the device; forget the root and
 * degraded mode. 0, or -errno from closing the device. */
int fs_close(void);

/* --sync: fsync before every COMMIT (barrier) and after it (durability). */
void fs_set_sync(int on);
/* --cache-mib: DATA cache capacity for images opened from now on (0, the
 * default, disables it; at most CACHE_MAX_MIB). */
void fs_set_cache_mib(uint64_t mib);

State *fs_live(void);
Store *fs_store(void);
uint64_t fs_committed(void);
int fs_degraded(void);
/* Enter degraded mode (idempotent): refuse mutations until a remount, and
 * drop the DATA cache. */
void fs_degrade(const char *why);

int txn_begin(Txn *t);
/* Publish t (r == 0) or discard it (r != 0). Returns r, the publication
 * error, or -EIO if publication succeeded but the --sync durability
 * confirmation failed (the new state is then live, not rolled back). */
int txn_finish(Txn *t, int r);
/* Discard t without publishing. */
void txn_abort(Txn *t);

/* Application fsync: make everything published durable. -EIO when
 * degraded or when the sync fails (which degrades). */
int fs_sync(void);

#endif
