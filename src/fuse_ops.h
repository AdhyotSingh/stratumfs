/*
 * fuse_ops.h - the kernel-facing FUSE callbacks.
 *
 * Each callback validates its FUSE arguments, then reads the live state or
 * runs one transaction (transaction.h) around a namespace operation, and
 * returns 0, a byte count, or -errno. They are exported so that in-process
 * tests and benchmarks can call them exactly as libfuse does.
 */
#ifndef STRATUMFS_FUSE_OPS_H
#define STRATUMFS_FUSE_OPS_H

#define FUSE_USE_VERSION 31
#include <fuse.h>

extern const struct fuse_operations stratumfs_operations;

int fs_getattr(const char *p, struct stat *st, struct fuse_file_info *fi);
int fs_readdir(const char *p, void *buf, fuse_fill_dir_t filler, off_t offset,
               struct fuse_file_info *fi, enum fuse_readdir_flags flags);
int fs_mkdir(const char *p, mode_t mode);
int fs_create(const char *p, mode_t mode, struct fuse_file_info *fi);
int fs_open(const char *p, struct fuse_file_info *fi);
int fs_release(const char *p, struct fuse_file_info *fi);
int fs_read(const char *p, char *out, size_t size, off_t offset, struct fuse_file_info *fi);
int fs_write(const char *p, const char *data, size_t size, off_t offset, struct fuse_file_info *fi);
int fs_truncate(const char *p, off_t size, struct fuse_file_info *fi);
int fs_unlink(const char *p);
int fs_rmdir(const char *p);
int fs_rename(const char *from, const char *to, unsigned flags);
int fs_utimens(const char *p, const struct timespec tv[2], struct fuse_file_info *fi);
int fs_fsync(const char *p, int datasync, struct fuse_file_info *fi);
int fs_fsyncdir(const char *p, int datasync, struct fuse_file_info *fi);

#endif
