/*
 * testing.h - hooks for in-process tests and diagnostics.
 *
 * Nothing reachable from the FUSE callbacks uses these. Tests otherwise use
 * the ordinary internal interfaces: fs_mount/fs_close for mount and unmount,
 * fs_live/fs_committed/fs_degraded to observe the instance, the fs_*
 * callbacks of fuse_ops.h as operations, and store_* to craft blocks.
 */
#ifndef STRATUMFS_TESTING_H
#define STRATUMFS_TESTING_H

/* Publish the live state exactly as it is (after a test has edited it
 * directly), through the normal publication path. 0 or -errno. */
int fs_test_publish_live(void);

#endif
