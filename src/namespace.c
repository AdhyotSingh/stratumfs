/* namespace.c - files, directories and file data (see namespace.h). */
#include "fs.h"
#include "namespace.h"
#include "extent.h"
#include <errno.h>
#include <limits.h>
#include <linux/fs.h>              /* RENAME_NOREPLACE */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void state_dispose(State *s)
{
    Node *n = s->nodes;
    while (n) { Node *next = n->next; free(n->path); free(n->ext); free(n); n = next; }
    memset(s, 0, sizeof *s);
}

int state_copy(State *out, const State *in)
{
    memset(out, 0, sizeof *out); out->nextino = in->nextino;
    Node **tail = &out->nodes;
    for (const Node *n = in->nodes; n; n = n->next) {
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
fail: state_dispose(out); return -ENOMEM;
}

void state_collect(State *s)
{
    Node **p = &s->nodes;
    while (*p) {
        Node *n = *p;
        if (!n->path && !n->opens) { *p = n->next; free(n->ext); free(n); }
        else p = &n->next;
    }
}

Node *ns_by_path(State *s, const char *path)
{
    for (Node *n = s->nodes; n; n = n->next)
        if (n->path && !strcmp(n->path, path)) return n;
    return NULL;
}

Node *ns_by_ino(State *s, uint64_t ino)
{
    for (Node *n = s->nodes; n; n = n->next) if (n->ino == ino) return n;
    return NULL;
}

Node *ns_by_handle(State *s, const char *path, uint64_t fh)
{
    if (fh) return ns_by_ino(s, fh);
    return path ? ns_by_path(s, path) : NULL;
}

int ns_lookup(State *s, const char *path, Node **result)
{
    char *p = strdup(path);
    if (!p) return -ENOMEM;
    for (char *q = p + 1; *q; q++) if (*q == '/') {
        *q = 0; Node *n = ns_by_path(s, p); *q = '/';
        if (!n) { free(p); return -ENOENT; }
        if (!S_ISDIR(n->mode)) { free(p); return -ENOTDIR; }
    }
    free(p); *result = ns_by_path(s, path);
    return *result ? 0 : -ENOENT;
}

int ns_parent(State *s, const char *path, Node **out)
{
    if (!strcmp(path, "/")) return -EBUSY;
    const char *base = strrchr(path, '/');
    if (!base || !base[1]) return -EINVAL;
    if (strlen(base + 1) > 255) return -ENAMETOOLONG;
    char *p = strndup(path, base == path ? 1 : (size_t)(base - path));
    if (!p) return -ENOMEM;
    int r = ns_lookup(s, p, out); free(p);
    if (!r && !S_ISDIR((*out)->mode)) r = -ENOTDIR;
    return r;
}

int ns_below(const char *path, const char *dir)
{
    size_t len = strlen(dir);
    return !strncmp(path, dir, len) && path[len] == '/';
}

int ns_has_children(State *s, Node *dir)
{
    for (Node *n = s->nodes; n; n = n->next)
        if (n->path && n != dir && (!strcmp(dir->path, "/") || ns_below(n->path, dir->path))) return 1;
    return 0;
}

/* Length of the parent part of an absolute path ("/" for top-level). */
static size_t parent_len(const char *path)
{
    const char *base = strrchr(path, '/');
    return base == path ? 1 : (size_t)(base - path);
}

unsigned ns_nlink(State *s, Node *n)
{
    unsigned links = S_ISDIR(n->mode) ? 2 : (n->path ? 1 : 0);
    if (S_ISDIR(n->mode)) for (Node *c = s->nodes; c; c = c->next) {
        if (!c->path || c == n || !S_ISDIR(c->mode)) continue;
        size_t len = parent_len(c->path);
        if (strlen(n->path) == len && !strncmp(n->path, c->path, len)) links++;
    }
    return links;
}

void ns_children(State *s, Node *dir, const char *p, int (*fn)(void *, const char *), void *arg)
{
    for (Node *n = s->nodes; n; n = n->next) {
        if (!n->path || n == dir) continue;
        size_t len = parent_len(n->path);
        if (strlen(p) == len && !strncmp(p, n->path, len))
            if (fn(arg, strrchr(n->path, '/') + 1)) break;
    }
}

int ns_valid_path(const char *p)
{
    if (p[0] != '/') return 0;
    if (!p[1]) return 1;
    for (const char *c = p; *c;) {   /* c points at a '/' */
        const char *end = strchr(c + 1, '/');
        size_t len = end ? (size_t)(end - c - 1) : strlen(c + 1);
        if (len == 0 || len > 255) return 0;
        if ((len == 1 && c[1] == '.') || (len == 2 && c[1] == '.' && c[2] == '.')) return 0;
        if (!end) break;
        c = end;
    }
    return 1;
}

void ns_stamp(Node *n) { clock_gettime(CLOCK_REALTIME, &n->mtime); n->ctime = n->mtime; }

/* ---- file data ---- */

int ns_chunk(Store *st, const Node *n, uint64_t index, unsigned char *out)
{
    Extent *e = extent_find(n, index);
    if (!e) { memset(out, 0, PAYLOAD); return 0; }
    return store_read_data(st, e->address, out);
}

int ns_read(Store *st, const Node *n, char *out, size_t size, uint64_t offset)
{
    if (offset >= n->size) return 0;
    if (size > n->size - offset) size = (size_t)(n->size - offset);
    if (size > INT_MAX) size = INT_MAX;
    size_t done = 0; unsigned char buf[PAYLOAD];
    while (done < size) {
        uint64_t at = offset + done; size_t within = at % PAYLOAD;
        size_t part = PAYLOAD - within; if (part > size - done) part = size - done;
        int r = ns_chunk(st, n, at / PAYLOAD, buf); if (r) return r;
        memcpy(out + done, buf + within, part); done += part;
    }
    return (int)size;
}

/* Stage one chunk of t's candidate as a new DATA block and map it. */
static int store_chunk(Txn *t, Node *n, uint64_t index, const unsigned char *buf)
{
    uint64_t address;
    int r = store_append(t->store, DATA, t->root, NONE, buf, PAYLOAD, &address);
    return r ? r : extent_set(n, index, address);
}

/* ---- mutations of a candidate ---- */

int ns_create(Txn *t, const char *p, mode_t mode, uint64_t *ino)
{
    State *s = &t->s;
    Node *par;
    int r = ns_parent(s, p, &par);
    if (!r && ns_by_path(s, p)) r = -EEXIST;
    if (!r && s->nextino == UINT64_MAX) r = -ENOSPC; /* inode numbers exhausted */
    if (r) return r;
    Node *n = calloc(1, sizeof *n);
    if (!n) return -ENOMEM;
    n->path = strdup(p);
    if (!n->path) { free(n); return -ENOMEM; }
    n->ino = *ino = s->nextino++; n->mode = mode; ns_stamp(n); ns_stamp(par);
    n->next = s->nodes; s->nodes = n;
    return 0;
}

int ns_write(Txn *t, Node *n, const char *data, size_t size, uint64_t offset)
{
    int r = 0;
    size_t done = 0; unsigned char buf[PAYLOAD];
    while (!r && done < size) {
        uint64_t at = offset + done; size_t within = at % PAYLOAD;
        size_t part = PAYLOAD - within; if (part > size - done) part = size - done;
        /* Read-modify-write only a partially covered chunk. A write covering
         * the whole chunk never depends on (possibly damaged) old contents. */
        r = part == PAYLOAD ? 0 : ns_chunk(t->store, n, at / PAYLOAD, buf);
        if (!r) { memcpy(buf + within, data + done, part); r = store_chunk(t, n, at / PAYLOAD, buf); }
        done += part;
    }
    if (!r && size) { if (offset + size > n->size) n->size = offset + size; ns_stamp(n); }
    return r;
}

int ns_truncate(Txn *t, Node *n, uint64_t size)
{
    int r = 0;
    if (size < n->size) {
        extent_truncate(n, (size + PAYLOAD - 1) / PAYLOAD);
        if (size % PAYLOAD && extent_find(n, size / PAYLOAD)) {
            unsigned char buf[PAYLOAD]; r = ns_chunk(t->store, n, size / PAYLOAD, buf);
            if (!r) { memset(buf + size % PAYLOAD, 0, PAYLOAD - size % PAYLOAD);
                r = store_chunk(t, n, size / PAYLOAD, buf); }
        }
    }
    if (!r) { n->size = size; ns_stamp(n); }
    return r;
}

int ns_remove(Txn *t, const char *p, int directory)
{
    State *s = &t->s;
    Node *n, *par;
    int r = ns_lookup(s, p, &n);
    if (!r) r = ns_parent(s, p, &par);
    if (!r && directory && !S_ISDIR(n->mode)) r = -ENOTDIR;
    if (!r && !directory && S_ISDIR(n->mode)) r = -EISDIR;
    if (!r && directory && ns_has_children(s, n)) r = -ENOTEMPTY;
    if (!r) { free(n->path); n->path = NULL; ns_stamp(par); }
    return r;
}

int ns_rename(Txn *t, const char *from, const char *to, unsigned flags)
{
    State *s = &t->s;
    Node *src, *oldpar, *newpar;
    int r = ns_lookup(s, from, &src);
    if (!r) r = ns_parent(s, from, &oldpar);
    if (!r) r = ns_parent(s, to, &newpar);
    if (r) return r;
    if (!strcmp(from, to)) return 1;
    if (S_ISDIR(src->mode) && ns_below(to, from)) return -EINVAL;
    Node *dst = ns_by_path(s, to);
    if (dst && (flags & RENAME_NOREPLACE)) r = -EEXIST;
    if (!r && dst && S_ISDIR(src->mode) != S_ISDIR(dst->mode)) r = S_ISDIR(src->mode) ? -ENOTDIR : -EISDIR;
    if (!r && dst && S_ISDIR(dst->mode) && ns_has_children(s, dst)) r = -ENOTEMPTY;
    size_t oldlen = strlen(from);
    /* Every renamed path must stay within the length a snapshot may hold;
     * libfuse builds full paths without a PATH_MAX limit. */
    for (Node *n = s->nodes; !r && n; n = n->next)
        if (n->path && (n == src || ns_below(n->path, from)) && strlen(to) + strlen(n->path) - oldlen > MAX_PATH)
            r = -ENAMETOOLONG;
    if (!r && dst) { free(dst->path); dst->path = NULL; }
    for (Node *n = s->nodes; !r && n; n = n->next) {
        if (!n->path || (n != src && !ns_below(n->path, from))) continue;
        size_t len = strlen(to) + strlen(n->path + oldlen) + 1;
        char *replacement = malloc(len);
        if (!replacement) { r = -ENOMEM; break; }
        snprintf(replacement, len, "%s%s", to, n->path + oldlen);
        free(n->path); n->path = replacement;
    }
    if (!r) { ns_stamp(oldpar); ns_stamp(newpar); clock_gettime(CLOCK_REALTIME, &src->ctime); }
    return r;
}

void ns_utimens(Node *n, const struct timespec tv[2])
{
    struct timespec now; clock_gettime(CLOCK_REALTIME, &now);
    if (!tv || tv[1].tv_nsec == UTIME_NOW) n->mtime = now;
    else if (tv[1].tv_nsec != UTIME_OMIT) n->mtime = tv[1];
    n->ctime = now;
}
