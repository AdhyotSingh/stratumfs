/* fuse_ops.c - FUSE callbacks (see fuse_ops.h). */
#include "fs.h"
#include "fuse_ops.h"
#include "namespace.h"
#include "transaction.h"
#include <errno.h>
#include <limits.h>
#include <linux/fs.h>              /* RENAME_NOREPLACE */
#include <string.h>
#include <unistd.h>

static uint64_t fh(const struct fuse_file_info *fi) { return fi ? fi->fh : 0; }

int fs_getattr(const char *p, struct stat *st, struct fuse_file_info *fi)
{
    State *s = fs_live();
    Node *n = ns_by_handle(s, p, fh(fi));
    if (!n) { int r = ns_lookup(s, p, &n); if (r) return r; }
    memset(st, 0, sizeof *st); st->st_ino = n->ino; st->st_mode = n->mode;
    st->st_uid = getuid(); st->st_gid = getgid(); st->st_size = (off_t)n->size;
    st->st_nlink = ns_nlink(s, n);
    st->st_mtim = n->mtime; st->st_ctim = n->ctime; st->st_atim = n->mtime;
    st->st_blksize = PAYLOAD; st->st_blocks = (blkcnt_t)((n->count * PAYLOAD + 511) / 512);
    return 0;
}

struct dir_fill { void *buf; fuse_fill_dir_t filler; off_t offset, pos; };
static int fill_entry(void *arg, const char *name)
{
    struct dir_fill *d = arg;
    return d->pos++ >= d->offset && d->filler(d->buf, name, NULL, d->pos, 0);
}

int fs_readdir(const char *p, void *buf, fuse_fill_dir_t filler, off_t offset,
               struct fuse_file_info *fi, enum fuse_readdir_flags flags)
{
    (void)fi; (void)flags;
    State *s = fs_live();
    Node *dir; int r = ns_lookup(s, p, &dir); if (r) return r;
    if (!S_ISDIR(dir->mode)) return -ENOTDIR;
    struct dir_fill d = {buf, filler, offset, 0};
    if (fill_entry(&d, ".") || fill_entry(&d, "..")) return 0;
    ns_children(s, dir, p, fill_entry, &d);
    return 0;
}

/*
 * create/mkdir. Publishing the new name and handing a file handle to the
 * kernel are separate outcomes: the open reference is taken only after
 * txn_finish() reports success. If publication succeeded but the durability
 * sync failed (txn_finish returns EIO with the new state adopted), the file
 * exists in the published namespace but no handle was delivered, so no
 * reference may remain (the kernel will never send a release for it).
 */
static int make_node(const char *p, mode_t mode, struct fuse_file_info *fi)
{
    if (strlen(p) > MAX_PATH) return -ENAMETOOLONG; /* must stay loadable */
    Txn t; int r = txn_begin(&t); if (r) return r;
    uint64_t ino = 0;
    r = txn_finish(&t, ns_create(&t, p, mode, &ino));
    if (!r && fi) {
        Node *n = ns_by_ino(fs_live(), ino);
        n->opens++;
        fi->fh = ino;
    }
    return r;
}
int fs_mkdir(const char *p, mode_t mode) { return make_node(p, S_IFDIR | (mode & 07777), NULL); }
int fs_create(const char *p, mode_t mode, struct fuse_file_info *fi) { return make_node(p, S_IFREG | (mode & 07777), fi); }

int fs_open(const char *p, struct fuse_file_info *fi)
{
    Node *n; int r = ns_lookup(fs_live(), p, &n); if (r) return r;
    if (S_ISDIR(n->mode)) return -EISDIR;
    fi->fh = n->ino; n->opens++; return 0;
}

/* Works in degraded mode: dropping a reference does no I/O. */
int fs_release(const char *p, struct fuse_file_info *fi)
{
    State *s = fs_live();
    Node *n = ns_by_handle(s, p, fh(fi));
    if (n && n->opens) n->opens--;
    state_collect(s); return 0;
}

int fs_read(const char *p, char *out, size_t size, off_t offset, struct fuse_file_info *fi)
{
    Node *n = ns_by_handle(fs_live(), p, fh(fi)); if (!n) return -ENOENT;
    if (S_ISDIR(n->mode)) return -EISDIR;
    if (offset < 0) return -EINVAL;
    return ns_read(fs_store(), n, out, size, (uint64_t)offset);
}

int fs_write(const char *p, const char *data, size_t size, off_t offset, struct fuse_file_info *fi)
{
    if (offset < 0) return -EINVAL;
    if (size > INT_MAX || (uint64_t)offset > INT64_MAX - size) return -EFBIG;
    Txn t; int r = txn_begin(&t); if (r) return r;
    Node *n = ns_by_handle(&t.s, p, fh(fi));
    if (!n) r = -ENOENT; else if (S_ISDIR(n->mode)) r = -EISDIR;
    if (!r) r = ns_write(&t, n, data, size, (uint64_t)offset);
    r = txn_finish(&t, r); return r ? r : (int)size;
}

int fs_truncate(const char *p, off_t size, struct fuse_file_info *fi)
{
    if (size < 0) return -EINVAL;
    Txn t; int r = txn_begin(&t); if (r) return r;
    Node *n = ns_by_handle(&t.s, p, fh(fi));
    if (!n) r = -ENOENT; else if (S_ISDIR(n->mode)) r = -EISDIR;
    if (!r) r = ns_truncate(&t, n, (uint64_t)size);
    return txn_finish(&t, r);
}

static int remove_node(const char *p, int directory)
{
    Txn t; int r = txn_begin(&t); if (r) return r;
    return txn_finish(&t, ns_remove(&t, p, directory));
}
int fs_unlink(const char *p) { return remove_node(p, 0); }
int fs_rmdir(const char *p) { return remove_node(p, 1); }

int fs_rename(const char *from, const char *to, unsigned flags)
{
    if (flags & ~RENAME_NOREPLACE) return -EINVAL;
    Txn t; int r = txn_begin(&t); if (r) return r;
    r = ns_rename(&t, from, to, flags);
    if (r == 1) { txn_abort(&t); return 0; }    /* onto itself: nothing to publish */
    return txn_finish(&t, r);
}

/* A time the format can store: seconds >= 0 (docs/format.md). */
static int representable(const struct timespec *t)
{
    if (t->tv_nsec == UTIME_NOW || t->tv_nsec == UTIME_OMIT) return 1;
    return t->tv_sec >= 0 && t->tv_nsec >= 0 && t->tv_nsec < 1000000000;
}

int fs_utimens(const char *p, const struct timespec tv[2], struct fuse_file_info *fi)
{
    /* Before 1970 (or malformed): refused rather than published. A snapshot
     * holding such a time could not be loaded again. */
    if (tv && !representable(&tv[1])) return -EINVAL;
    Txn t; int r = txn_begin(&t); if (r) return r;
    Node *n = ns_by_handle(&t.s, p, fh(fi));
    if (!n) r = -ENOENT;
    if (!r) ns_utimens(n, tv);
    return txn_finish(&t, r);
}

/*
 * Application fsync(2)/fdatasync(2) and fsync on a directory. Every mutating
 * callback has already published its transaction before returning, so the
 * only remaining work is to make the device durable. Without these
 * callbacks libfuse answers ENOSYS and the kernel then reports success for
 * every later fsync without flushing anything. After a failed sync, or in
 * degraded mode, durability cannot be confirmed and EIO is returned.
 */
int fs_fsync(const char *p, int datasync, struct fuse_file_info *fi)
{
    (void)p; (void)datasync; (void)fi;
    return fs_sync();
}
int fs_fsyncdir(const char *p, int datasync, struct fuse_file_info *fi)
{
    return fs_fsync(p, datasync, fi);
}

static void *fs_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    (void)conn; cfg->kernel_cache = 0; cfg->entry_timeout = 0; cfg->attr_timeout = 0;
    cfg->negative_timeout = 0; cfg->use_ino = 1;
    /* No writeback cache: a completed write callback is the commit boundary. */
    conn->want &= ~FUSE_CAP_WRITEBACK_CACHE;
    return NULL;
}

const struct fuse_operations stratumfs_operations = {
    .init = fs_init, .getattr = fs_getattr, .readdir = fs_readdir,
    .mkdir = fs_mkdir, .rmdir = fs_rmdir, .create = fs_create, .open = fs_open,
    .release = fs_release, .read = fs_read, .write = fs_write, .truncate = fs_truncate,
    .unlink = fs_unlink, .rename = fs_rename, .utimens = fs_utimens,
    .fsync = fs_fsync, .fsyncdir = fs_fsyncdir
};
