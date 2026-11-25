/*
 * stratumfs.c - a crash-consistent, log-structured FUSE file system on an
 * append-only block device (device/strand.h).
 *
 * All state lives in immutable device blocks. A mutation stages new DATA
 * blocks and a complete metadata snapshot (META pages), then publishes it
 * with a single COMMIT append. See docs/design.md.
 */
#define _POSIX_C_SOURCE 200809L
#define FUSE_USE_VERSION 31
#include <fuse.h>
#include "strand.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <linux/fs.h>
#include <time.h>
#include <unistd.h>

/* Every staged block names the LAST COMMITTED snapshot. The final COMMIT
 * block publishes the new snapshot in one device write. No backward scan. */
#define MAGIC UINT64_C(0x3153465441525453) /* "STRATFS1" little-endian */
#define NONE UINT64_MAX
#define DATA 1
#define META 2
#define COMMIT 3
#define PAYLOAD (STRAND_MAX_BLOCK_SIZE - sizeof(Header))
typedef struct { uint64_t magic, type, root, next, used; } Header;
typedef struct { uint64_t index, address; } Extent;
typedef struct Node {
    uint64_t ino, size;
    mode_t mode;
    struct timespec mtime, ctime;
    char *path;                    /* NULL means unlinked but possibly open */
    Extent *ext;
    size_t count;
    unsigned opens;
    struct Node *next;
} Node;
typedef struct { Node *nodes; uint64_t nextino; } State;
static State state;
static strand_t *device;
static uint64_t committed = NONE;
/* Power-loss mode (--sync): fsync before COMMIT (so the snapshot never names
 * blocks that could be lost) and after it (so a successful callback is
 * durable). Without it, commits survive process crashes, not power loss. */
static int sync_commits;
static int durability_error;

static void dispose(State *s)
{
    Node *n = s->nodes;
    while (n) { Node *next = n->next; free(n->path); free(n->ext); free(n); n = next; }
    memset(s, 0, sizeof *s);
}
static int copy_state(State *out)
{
    memset(out, 0, sizeof *out); out->nextino = state.nextino;
    Node **tail = &out->nodes;
    for (Node *n = state.nodes; n; n = n->next) {
        Node *c = calloc(1, sizeof *c);
        if (!c) goto fail;
        *c = *n; c->next = NULL; c->path = NULL; c->ext = NULL; *tail = c; tail = &c->next;
        if (n->path && !(c->path = strdup(n->path))) goto fail;
        if (n->count) {
            c->ext = malloc(n->count * sizeof *c->ext);
            if (!c->ext) goto fail;
            memcpy(c->ext, n->ext, n->count * sizeof *c->ext);
        }
    }
    return 0;
fail: dispose(out); return -ENOMEM;
}
static Node *by_path(State *s, const char *path)
{
    for (Node *n = s->nodes; n; n = n->next)
        if (n->path && !strcmp(n->path, path)) return n;
    return NULL;
}
static Node *by_handle(State *s, const char *path, struct fuse_file_info *fi)
{
    if (fi && fi->fh) {
        for (Node *n = s->nodes; n; n = n->next) if (n->ino == fi->fh) return n;
        return NULL;
    }
    return path ? by_path(s, path) : NULL;
}
/* Check every ancestor so /file/child returns ENOTDIR, rather than ENOENT. */
static int lookup(State *s, const char *path, Node **result)
{
    char *p = strdup(path);
    if (!p) return -ENOMEM;
    for (char *q = p + 1; *q; q++) if (*q == '/') {
        *q = 0; Node *n = by_path(s, p); *q = '/';
        if (!n) { free(p); return -ENOENT; }
        if (!S_ISDIR(n->mode)) { free(p); return -ENOTDIR; }
    }
    free(p); *result = by_path(s, path);
    return *result ? 0 : -ENOENT;
}
static int parent(State *s, const char *path, Node **out)
{
    if (!strcmp(path, "/")) return -EBUSY;
    const char *base = strrchr(path, '/');
    if (!base || !base[1]) return -EINVAL;
    if (strlen(base + 1) > 255) return -ENAMETOOLONG;
    char *p = strndup(path, base == path ? 1 : (size_t)(base - path));
    if (!p) return -ENOMEM;
    int r = lookup(s, p, out); free(p);
    if (!r && !S_ISDIR((*out)->mode)) r = -ENOTDIR;
    return r;
}
static int below(const char *path, const char *dir)
{
    size_t len = strlen(dir);
    return !strncmp(path, dir, len) && path[len] == '/';
}
static int has_children(State *s, Node *dir)
{
    for (Node *n = s->nodes; n; n = n->next)
        if (n->path && n != dir && (!strcmp(dir->path, "/") || below(n->path, dir->path))) return 1;
    return 0;
}
static void stamp(Node *n) { clock_gettime(CLOCK_REALTIME, &n->mtime); n->ctime = n->mtime; }
static int append_block(uint64_t type, uint64_t next, const void *payload, size_t size, uint64_t *address)
{
    unsigned char buf[STRAND_MAX_BLOCK_SIZE];
    Header h = {MAGIC, type, committed, next, size};
    memcpy(buf, &h, sizeof h); if (size) memcpy(buf + sizeof h, payload, size);
    ssize_t off;
    do { off = strand_append(device, buf, sizeof h + size); } while (off < 0 && errno == EIO);
    if (off < 0) return -errno;
    *address = (uint64_t)off; return 0;
}
static int read_block(uint64_t off, unsigned char *buf, Header *h)
{
    ssize_t size = strand_read(device, off, buf, STRAND_MAX_BLOCK_SIZE);
    if (size < (ssize_t)sizeof *h) return -EIO;
    memcpy(h, buf, sizeof *h);
    if (h->magic != MAGIC || h->used != (uint64_t)size - sizeof *h || h->used > PAYLOAD) return -EIO;
    return 0;
}
/* Snapshot stream: nextino, node count; then 10 uint64_t fields per node
 * (ino, mode, size, mtime sec/ns, ctime sec/ns, path length, extent count,
 * reserved=0), path bytes without NUL, and (chunk index, device offset) pairs.
 * Format version 1 uses the container's little-endian 64-bit integers. */
typedef struct { unsigned char *p; size_t size, capacity, pos; } Stream;
static int put(Stream *b, const void *p, size_t size)
{
    if (size > SIZE_MAX - b->size) return -EFBIG;
    size_t need = b->size + size;
    if (need > b->capacity) {
        size_t cap = need < SIZE_MAX / 2 ? need * 2 : need;
        void *v = realloc(b->p, cap); if (!v) return -ENOMEM;
        b->p = v; b->capacity = cap;
    }
    if (size) memcpy(b->p + b->size, p, size);
    b->size += size; return 0;
}
static int take(Stream *b, void *p, size_t size)
{
    if (size > b->size - b->pos) return -EIO;
    if (size) memcpy(p, b->p + b->pos, size);
    b->pos += size; return 0;
}
static int save(State *s)
{
    Stream b = {0}; uint64_t count = 0;
    for (Node *n = s->nodes; n; n = n->next) if (n->path) count++;
    uint64_t prefix[] = {s->nextino, count};
    int r = put(&b, prefix, sizeof prefix);
    for (Node *n = s->nodes; !r && n; n = n->next) if (n->path) {
        uint64_t fields[] = {n->ino, n->mode, n->size, (uint64_t)n->mtime.tv_sec,
            (uint64_t)n->mtime.tv_nsec, (uint64_t)n->ctime.tv_sec,
            (uint64_t)n->ctime.tv_nsec, strlen(n->path), n->count, 0};
        r = put(&b, fields, sizeof fields);
        if (!r) r = put(&b, n->path, strlen(n->path));
        if (!r) r = put(&b, n->ext, n->count * sizeof *n->ext);
    }
    uint64_t next = NONE;
    /* Write from the end so the forward snapshot links are already known. */
    for (size_t end = b.size; !r && end;) {
        size_t start = end > PAYLOAD ? end - PAYLOAD : 0;
        r = append_block(META, next, b.p + start, end - start, &next); end = start;
    }
    uint64_t root;
    if (!r && sync_commits && strand_sync(device)) r = -EIO;
    if (!r) r = append_block(COMMIT, next, NULL, 0, &root);
    free(b.p);
    if (!r) {
        committed = root;
        /* The snapshot is published either way; report that durability of
         * this operation is unknown. */
        if (sync_commits && strand_sync(device)) durability_error = 1;
    }
    return r;
}
static void collect(State *s)
{
    Node **p = &s->nodes;
    while (*p) {
        Node *n = *p;
        if (!n->path && !n->opens) { *p = n->next; free(n->ext); free(n); }
        else p = &n->next;
    }
}
static int finish(State *s, int r)
{
    if (!r) collect(s);
    if (!r) r = save(s);
    if (!r) { dispose(&state); state = *s; memset(s, 0, sizeof *s); }
    dispose(s);
    if (!r && durability_error) { durability_error = 0; r = -EIO; }
    return r;
}
static int load(void)
{
    ssize_t last = strand_last(device);
    if (last < 0) return errno == ENOENT ? 0 : -errno;
    unsigned char buf[STRAND_MAX_BLOCK_SIZE]; Header h;
    int r = read_block((uint64_t)last, buf, &h); if (r) return r;
    if (h.type != COMMIT && h.type != META && h.type != DATA) return -EIO;
    committed = h.type == COMMIT ? (uint64_t)last : h.root;
    if (committed == NONE) return 0; /* Interrupted initial format. */
    if ((r = read_block(committed, buf, &h))) return r;
    if (h.type != COMMIT || h.used) return -EIO;
    Stream b = {0}; uint64_t next = h.next;
    while (next != NONE) {
        r = read_block(next, buf, &h);
        if (r || h.type != META) { r = -EIO; goto done; }
        r = put(&b, buf + sizeof h, (size_t)h.used); if (r) goto done;
        /* Snapshot links always point to earlier blocks, so cycles are invalid. */
        if (h.next != NONE && h.next >= next) { r = -EIO; goto done; }
        next = h.next;
    }
    uint64_t prefix[2];
    if ((r = take(&b, prefix, sizeof prefix))) goto done;
    state.nextino = prefix[0];
    Node **tail = &state.nodes;
    for (uint64_t i = 0; i < prefix[1]; i++) {
        uint64_t f[10]; if ((r = take(&b, f, sizeof f))) goto done;
        if (f[7] > b.size - b.pos || f[7] == SIZE_MAX || f[8] > SIZE_MAX / sizeof(Extent)) { r = -EIO; goto done; }
        Node *n = calloc(1, sizeof *n); if (!n) { r = -ENOMEM; goto done; }
        *tail = n; tail = &n->next;
        n->ino = f[0]; n->mode = (mode_t)f[1]; n->size = f[2];
        n->mtime = (struct timespec){(time_t)f[3], (long)f[4]};
        n->ctime = (struct timespec){(time_t)f[5], (long)f[6]}; n->count = (size_t)f[8];
        n->path = malloc((size_t)f[7] + 1);
        if (!n->path) { r = -ENOMEM; goto done; }
        if ((r = take(&b, n->path, (size_t)f[7]))) goto done;
        n->path[f[7]] = 0;
        if (n->count) {
            if (n->count > (b.size - b.pos) / sizeof *n->ext) { r = -EIO; goto done; }
            n->ext = malloc(n->count * sizeof *n->ext);
            if (!n->ext) { r = -ENOMEM; goto done; }
            if ((r = take(&b, n->ext, n->count * sizeof *n->ext))) goto done;
        }
    }
    if (b.pos != b.size || !by_path(&state, "/")) r = -EIO;
done: free(b.p); return r;
}
static Extent *extent(Node *n, uint64_t index)
{
    for (size_t i = 0; i < n->count; i++) if (n->ext[i].index == index) return &n->ext[i];
    return NULL;
}
static int chunk(Node *n, uint64_t index, unsigned char *out)
{
    memset(out, 0, PAYLOAD); Extent *e = extent(n, index);
    if (!e) return 0;
    unsigned char buf[STRAND_MAX_BLOCK_SIZE]; Header h;
    int r = read_block(e->address, buf, &h);
    if (r || h.type != DATA || h.used != PAYLOAD) return -EIO;
    memcpy(out, buf + sizeof h, PAYLOAD); return 0;
}
static int store_chunk(Node *n, uint64_t index, const unsigned char *buf)
{
    Extent *e = extent(n, index);
    if (!e) {
        Extent *v = realloc(n->ext, (n->count + 1) * sizeof *v);
        if (!v) return -ENOMEM;
        n->ext = v; e = &v[n->count++]; e->index = index;
    }
    return append_block(DATA, NONE, buf, PAYLOAD, &e->address);
}
static int fs_getattr(const char *p, struct stat *st, struct fuse_file_info *fi)
{
    Node *n = by_handle(&state, p, fi);
    if (!n) { int r = lookup(&state, p, &n); if (r) return r; }
    memset(st, 0, sizeof *st); st->st_ino = n->ino; st->st_mode = n->mode;
    st->st_uid = getuid(); st->st_gid = getgid(); st->st_size = (off_t)n->size;
    st->st_nlink = S_ISDIR(n->mode) ? 2 : (n->path ? 1 : 0);
    if (S_ISDIR(n->mode)) for (Node *c = state.nodes; c; c = c->next) {
        if (!c->path || c == n || !S_ISDIR(c->mode)) continue;
        const char *base = strrchr(c->path, '/');
        size_t len = base == c->path ? 1 : (size_t)(base - c->path);
        if (strlen(n->path) == len && !strncmp(n->path, c->path, len)) st->st_nlink++;
    }
    st->st_mtim = n->mtime; st->st_ctim = n->ctime; st->st_atim = n->mtime;
    st->st_blksize = PAYLOAD; st->st_blocks = (blkcnt_t)((n->count * PAYLOAD + 511) / 512);
    return 0;
}
static int fs_readdir(const char *p, void *buf, fuse_fill_dir_t filler, off_t offset,
                      struct fuse_file_info *fi, enum fuse_readdir_flags flags)
{
    (void)fi; (void)flags;
    Node *dir; int r = lookup(&state, p, &dir); if (r) return r;
    if (!S_ISDIR(dir->mode)) return -ENOTDIR;
    off_t pos = 0;
    if (pos++ >= offset && filler(buf, ".", NULL, pos, 0)) return 0;
    if (pos++ >= offset && filler(buf, "..", NULL, pos, 0)) return 0;
    for (Node *n = state.nodes; n; n = n->next) {
        if (!n->path || n == dir) continue;
        const char *base = strrchr(n->path, '/');
        size_t len = base == n->path ? 1 : (size_t)(base - n->path);
        if (strlen(p) == len && !strncmp(p, n->path, len))
            if (pos++ >= offset && filler(buf, base + 1, NULL, pos, 0)) break;
    }
    return 0;
}
static int make_node(const char *p, mode_t mode, struct fuse_file_info *fi)
{
    State s; int r = copy_state(&s); if (r) return r;
    Node *par;
    r = parent(&s, p, &par);
    if (!r && by_path(&s, p)) r = -EEXIST;
    uint64_t ino = 0;
    if (!r) {
        Node *n = calloc(1, sizeof *n);
        if (!n) r = -ENOMEM;
        else {
            n->path = strdup(p);
            if (!n->path) { free(n); r = -ENOMEM; }
            else { n->opens = fi ? 1 : 0; n->ino = ino = s.nextino++; n->mode = mode; stamp(n); stamp(par);
                n->next = s.nodes; s.nodes = n; }
        }
    }
    r = finish(&s, r); if (!r && fi) fi->fh = ino; return r;
}
static int fs_mkdir(const char *p, mode_t mode) { return make_node(p, S_IFDIR | (mode & 07777), NULL); }
static int fs_create(const char *p, mode_t mode, struct fuse_file_info *fi) { return make_node(p, S_IFREG | (mode & 07777), fi); }
static int fs_open(const char *p, struct fuse_file_info *fi)
{
    Node *n; int r = lookup(&state, p, &n); if (r) return r;
    if (S_ISDIR(n->mode)) return -EISDIR;
    fi->fh = n->ino; n->opens++; return 0;
}
static int fs_release(const char *p, struct fuse_file_info *fi)
{
    Node *n = by_handle(&state, p, fi);
    if (n && n->opens) n->opens--;
    collect(&state); return 0;
}
static int fs_read(const char *p, char *out, size_t size, off_t offset, struct fuse_file_info *fi)
{
    Node *n = by_handle(&state, p, fi); if (!n) return -ENOENT;
    if (S_ISDIR(n->mode)) return -EISDIR;
    if (offset < 0) return -EINVAL;
    if ((uint64_t)offset >= n->size) return 0;
    if (size > n->size - (uint64_t)offset) size = (size_t)(n->size - (uint64_t)offset);
    if (size > INT_MAX) size = INT_MAX;
    size_t done = 0; unsigned char buf[PAYLOAD];
    while (done < size) {
        uint64_t at = (uint64_t)offset + done; size_t within = at % PAYLOAD;
        size_t part = PAYLOAD - within; if (part > size - done) part = size - done;
        int r = chunk(n, at / PAYLOAD, buf); if (r) return r;
        memcpy(out + done, buf + within, part); done += part;
    }
    return (int)size;
}
static int fs_write(const char *p, const char *data, size_t size, off_t offset, struct fuse_file_info *fi)
{
    if (offset < 0) return -EINVAL;
    if (size > INT_MAX || (uint64_t)offset > INT64_MAX - size) return -EFBIG;
    State s; int r = copy_state(&s); if (r) return r;
    Node *n = by_handle(&s, p, fi);
    if (!n) r = -ENOENT; else if (S_ISDIR(n->mode)) r = -EISDIR;
    size_t done = 0; unsigned char buf[PAYLOAD];
    while (!r && done < size) {
        uint64_t at = (uint64_t)offset + done; size_t within = at % PAYLOAD;
        size_t part = PAYLOAD - within; if (part > size - done) part = size - done;
        r = chunk(n, at / PAYLOAD, buf);
        if (!r) { memcpy(buf + within, data + done, part); r = store_chunk(n, at / PAYLOAD, buf); }
        done += part;
    }
    if (!r && size) { if ((uint64_t)offset + size > n->size) n->size = (uint64_t)offset + size; stamp(n); }
    r = finish(&s, r); return r ? r : (int)size;
}
static int fs_truncate(const char *p, off_t size, struct fuse_file_info *fi)
{
    if (size < 0) return -EINVAL;
    State s; int r = copy_state(&s); if (r) return r;
    Node *n = by_handle(&s, p, fi);
    if (!n) r = -ENOENT; else if (S_ISDIR(n->mode)) r = -EISDIR;
    if (!r && (uint64_t)size < n->size) {
        size_t keep = 0;
        for (size_t i = 0; i < n->count; i++)
            if (n->ext[i].index < ((uint64_t)size + PAYLOAD - 1) / PAYLOAD) n->ext[keep++] = n->ext[i];
        n->count = keep;
        if (size % PAYLOAD && extent(n, (uint64_t)size / PAYLOAD)) {
            unsigned char buf[PAYLOAD]; r = chunk(n, (uint64_t)size / PAYLOAD, buf);
            if (!r) { memset(buf + size % PAYLOAD, 0, PAYLOAD - size % PAYLOAD);
                r = store_chunk(n, (uint64_t)size / PAYLOAD, buf); }
        }
    }
    if (!r) { n->size = (uint64_t)size; stamp(n); }
    return finish(&s, r);
}
static int remove_node(const char *p, int directory)
{
    State s; int r = copy_state(&s); if (r) return r;
    Node *n, *par; r = lookup(&s, p, &n);
    if (!r) r = parent(&s, p, &par);
    if (!r && directory && !S_ISDIR(n->mode)) r = -ENOTDIR;
    if (!r && !directory && S_ISDIR(n->mode)) r = -EISDIR;
    if (!r && directory && has_children(&s, n)) r = -ENOTEMPTY;
    if (!r) { free(n->path); n->path = NULL; stamp(par); }
    return finish(&s, r);
}
static int fs_unlink(const char *p) { return remove_node(p, 0); }
static int fs_rmdir(const char *p) { return remove_node(p, 1); }
static int fs_rename(const char *from, const char *to, unsigned flags)
{
    if (flags & ~RENAME_NOREPLACE) return -EINVAL;
    State s; int r = copy_state(&s); if (r) return r;
    Node *src, *oldpar, *newpar;
    r = lookup(&s, from, &src);
    if (!r) r = parent(&s, from, &oldpar);
    if (!r) r = parent(&s, to, &newpar);
    if (r) return finish(&s, r);
    if (!strcmp(from, to)) { dispose(&s); return 0; }
    if (S_ISDIR(src->mode) && below(to, from)) return finish(&s, -EINVAL);
    Node *dst = by_path(&s, to);
    if (dst && (flags & RENAME_NOREPLACE)) r = -EEXIST;
    if (!r && dst && S_ISDIR(src->mode) != S_ISDIR(dst->mode)) r = S_ISDIR(src->mode) ? -ENOTDIR : -EISDIR;
    if (!r && dst && S_ISDIR(dst->mode) && has_children(&s, dst)) r = -ENOTEMPTY;
    if (!r && dst) { free(dst->path); dst->path = NULL; }
    size_t oldlen = strlen(from);
    for (Node *n = s.nodes; !r && n; n = n->next) {
        if (!n->path || (n != src && !below(n->path, from))) continue;
        size_t len = strlen(to) + strlen(n->path + oldlen) + 1;
        char *replacement = malloc(len);
        if (!replacement) { r = -ENOMEM; break; }
        snprintf(replacement, len, "%s%s", to, n->path + oldlen);
        free(n->path); n->path = replacement;
    }
    if (!r) { stamp(oldpar); stamp(newpar); clock_gettime(CLOCK_REALTIME, &src->ctime); }
    return finish(&s, r);
}
static int fs_utimens(const char *p, const struct timespec tv[2], struct fuse_file_info *fi)
{
    State s; int r = copy_state(&s); if (r) return r;
    Node *n = by_handle(&s, p, fi);
    if (!n) r = -ENOENT;
    if (!r) {
        struct timespec now; clock_gettime(CLOCK_REALTIME, &now);
        if (!tv || tv[1].tv_nsec == UTIME_NOW) n->mtime = now;
        else if (tv[1].tv_nsec != UTIME_OMIT) n->mtime = tv[1];
        n->ctime = now;
    }
    return finish(&s, r);
}
static void *fs_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    (void)conn; cfg->kernel_cache = 0; cfg->entry_timeout = 0; cfg->attr_timeout = 0;
    cfg->negative_timeout = 0; cfg->use_ino = 1;
    /* No writeback cache: a completed write callback is the commit boundary. */
    conn->want &= ~FUSE_CAP_WRITEBACK_CACHE;
    return NULL;
}
static const struct fuse_operations operations = {
    .init = fs_init, .getattr = fs_getattr, .readdir = fs_readdir,
    .mkdir = fs_mkdir, .rmdir = fs_rmdir, .create = fs_create, .open = fs_open,
    .release = fs_release, .read = fs_read, .write = fs_write, .truncate = fs_truncate,
    .unlink = fs_unlink, .rename = fs_rename, .utimens = fs_utimens
};
#ifndef STRATUMFS_TEST
int main(int argc, char **argv)
{
    const char *prog = argv[0];
    if (argc > 1 && !strcmp(argv[1], "--sync")) { sync_commits = 1; argv++; argc--; }
    if (argc < 3) {
        fprintf(stderr, "usage: %s [--sync] image mountpoint [FUSE options]\n", prog);
        return 2;
    }
    strand_faults_t faults;
    if (strand_faults_from_env(&faults)) { perror("STRAND_* environment"); return 2; }
    device = strand_open(argv[1], &faults);
    if (!device) { fprintf(stderr, "%s: %s: %s\n", prog, argv[1], strerror(errno)); return 1; }
    int r = load();
    if (!r && !state.nodes) {
        Node *root = calloc(1, sizeof *root);
        if (!root) r = -ENOMEM;
        else { root->ino = 1; root->mode = S_IFDIR | 0755; root->path = strdup("/");
            if (!root->path) { free(root); r = -ENOMEM; }
            else { stamp(root); state.nodes = root; state.nextino = 2; r = save(&state); } }
    }
    if (r) { fprintf(stderr, "mount recovery: %s\n", strerror(-r)); dispose(&state); strand_close(device); return 1; }
    char **args = calloc((size_t)argc + 1, sizeof *args);
    if (!args) { dispose(&state); strand_close(device); return 1; }
    int n = 0; args[n++] = (char *)prog;
    for (int i = 2; i < argc; i++) args[n++] = argv[i];
    args[n++] = "-s"; /* The device and all callbacks are serialized. */
    r = fuse_main(n, args, &operations, NULL);
    free(args); dispose(&state);
    if (strand_close(device)) { perror("closing image"); if (!r) r = 1; }
    return r;
}
#endif
