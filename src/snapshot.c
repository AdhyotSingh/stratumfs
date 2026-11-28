/* snapshot.c - snapshot encoding, META pages, loading and validation
 * (see snapshot.h). */
#include "fs.h"
#include "snapshot.h"
#include "namespace.h"
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* Snapshot stream: nextino, node count; then 10 uint64_t fields per node
 * (ino, mode, size, mtime sec/ns, ctime sec/ns, path length, extent count,
 * reserved=0), path bytes without NUL, and (chunk index, device offset) pairs.
 * Format version 1 uses the container's little-endian 64-bit integers. */
int stream_put(Stream *b, const void *p, size_t size)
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
void stream_free(Stream *b) { free(b->p); memset(b, 0, sizeof *b); }

int snapshot_encode(const State *s, Stream *b)
{
    memset(b, 0, sizeof *b);
    uint64_t count = 0;
    for (const Node *n = s->nodes; n; n = n->next) if (n->path) count++;
    uint64_t prefix[] = {s->nextino, count};
    int r = stream_put(b, prefix, sizeof prefix);
    for (const Node *n = s->nodes; !r && n; n = n->next) if (n->path) {
        uint64_t fields[] = {n->ino, n->mode, n->size, (uint64_t)n->mtime.tv_sec,
            (uint64_t)n->mtime.tv_nsec, (uint64_t)n->ctime.tv_sec,
            (uint64_t)n->ctime.tv_nsec, strlen(n->path), n->count, 0};
        r = stream_put(b, fields, sizeof fields);
        if (!r) r = stream_put(b, n->path, strlen(n->path));
        if (!r) r = stream_put(b, n->ext, n->count * sizeof *n->ext);
    }
    if (r) stream_free(b);
    return r;
}

int snapshot_write_pages(Store *st, const Stream *b, uint64_t root, uint64_t *first)
{
    uint64_t next = NONE;
    int r = 0;
    /* Write from the end so the forward snapshot links are already known. */
    for (size_t end = b->size; !r && end;) {
        size_t start = end > PAYLOAD ? end - PAYLOAD : 0;
        r = store_append(st, META, root, next, b->p + start, end - start, &next); end = start;
    }
    if (!r) *first = next;
    return r;
}

static int by_path_cmp(const void *a, const void *b)
{
    return strcmp((*(Node *const *)a)->path, (*(Node *const *)b)->path);
}
static int by_ino_cmp(const void *a, const void *b)
{
    uint64_t x = (*(Node *const *)a)->ino, y = (*(Node *const *)b)->ino;
    return x < y ? -1 : x > y;
}
static int by_index_cmp(const void *a, const void *b)
{
    uint64_t x = ((const Extent *)a)->index, y = ((const Extent *)b)->index;
    return x < y ? -1 : x > y;
}

/*
 * Semantic validation of a loaded snapshot, so that no later code acts on an
 * impossible namespace: valid unique paths, a root directory with inode 1,
 * every parent present and a directory, unique inodes below nextino, regular
 * files and directories only, directories without data, and extents unique
 * and within the file size (a stale extent past EOF would resurface old
 * bytes after a truncate-extend). Sorting makes this O(n log n) in the number
 * of nodes; extents are left sorted by index, which is semantically neutral.
 */
int snapshot_validate(State *s)
{
    size_t n = 0;
    for (Node *x = s->nodes; x; x = x->next) n++;
    if (!n) return -EIO;
    Node **v = malloc(n * sizeof *v);
    if (!v) return -ENOMEM;
    size_t i = 0;
    int r = 0;
    for (Node *x = s->nodes; x; x = x->next) v[i++] = x;
    for (i = 0; !r && i < n; i++) {
        Node *x = v[i];
        int dir = S_ISDIR(x->mode);
        if (!ns_valid_path(x->path) || (!dir && !S_ISREG(x->mode)) || x->ino == 0 || x->ino >= s->nextino)
            r = -EIO;
        else if (!strcmp(x->path, "/") && (!dir || x->ino != 1)) r = -EIO;
        else if (dir && (x->size || x->count)) r = -EIO;
        else if (x->count) {
            qsort(x->ext, x->count, sizeof *x->ext, by_index_cmp);
            uint64_t chunks = x->size / PAYLOAD + (x->size % PAYLOAD != 0);
            for (size_t k = 0; !r && k < x->count; k++)
                if (x->ext[k].index >= chunks || x->ext[k].address == NONE ||
                    (k && x->ext[k].index == x->ext[k - 1].index))
                    r = -EIO;
        }
    }
    if (!r) {
        qsort(v, n, sizeof *v, by_ino_cmp);
        for (i = 1; !r && i < n; i++) if (v[i]->ino == v[i - 1]->ino) r = -EIO;
    }
    if (!r) {
        qsort(v, n, sizeof *v, by_path_cmp);
        if (strcmp(v[0]->path, "/")) r = -EIO; /* "/" sorts first when present */
        for (i = 1; !r && i < n; i++) {
            if (!strcmp(v[i]->path, v[i - 1]->path)) { r = -EIO; break; }
            const char *slash = strrchr(v[i]->path, '/');
            Node key = {0};
            key.path = slash == v[i]->path ? strdup("/") : strndup(v[i]->path, (size_t)(slash - v[i]->path));
            if (!key.path) { r = -ENOMEM; break; }
            Node *kp = &key, **hit = bsearch(&kp, v, n, sizeof *v, by_path_cmp);
            free(key.path);
            if (!hit || !S_ISDIR((*hit)->mode)) r = -EIO;
        }
    }
    free(v);
    return r;
}

int snapshot_decode(const unsigned char *p, size_t size, State *out)
{
    Stream b = {(unsigned char *)p, size, size, 0};
    State *s = out;
    int r;
    uint64_t prefix[2];
    if ((r = take(&b, prefix, sizeof prefix))) goto done;
    s->nextino = prefix[0];
    Node **tail = &s->nodes;
    for (uint64_t i = 0; i < prefix[1]; i++) {
        uint64_t f[10]; if ((r = take(&b, f, sizeof f))) goto done;
        /* Validate every field before it sizes an allocation or is narrowed. */
        if (f[7] == 0 || f[7] > b.size - b.pos || f[7] > MAX_PATH || f[8] > SIZE_MAX / sizeof(Extent) ||
            f[1] > (S_IFMT | 07777) || f[2] > (uint64_t)INT64_MAX || f[3] > (uint64_t)INT64_MAX ||
            f[5] > (uint64_t)INT64_MAX || f[4] >= 1000000000u || f[6] >= 1000000000u || f[9])
            { r = -EIO; goto done; }
        Node *n = calloc(1, sizeof *n); if (!n) { r = -ENOMEM; goto done; }
        *tail = n; tail = &n->next;
        n->ino = f[0]; n->mode = (mode_t)f[1]; n->size = f[2];
        n->mtime = (struct timespec){(time_t)f[3], (long)f[4]};
        n->ctime = (struct timespec){(time_t)f[5], (long)f[6]}; n->count = (size_t)f[8];
        n->path = malloc((size_t)f[7] + 1);
        if (!n->path) { r = -ENOMEM; goto done; }
        if ((r = take(&b, n->path, (size_t)f[7]))) goto done;
        n->path[f[7]] = 0;
        if (memchr(n->path, 0, (size_t)f[7])) { r = -EIO; goto done; }
        if (n->count) {
            if (n->count > (b.size - b.pos) / sizeof *n->ext) { r = -EIO; goto done; }
            n->ext = malloc(n->count * sizeof *n->ext);
            if (!n->ext) { r = -ENOMEM; goto done; }
            if ((r = take(&b, n->ext, n->count * sizeof *n->ext))) goto done;
        }
    }
    if (b.pos != b.size) r = -EIO;
    if (!r) r = snapshot_validate(s);
done:
    if (r) state_dispose(s);
    return r;
}

int snapshot_load(Store *st, State *out, uint64_t *root)
{
    memset(out, 0, sizeof *out);
    uint64_t last, committed;
    int r = store_last(st, &last);
    if (r) return r == -ENOENT ? (*root = NONE, 0) : r;
    unsigned char buf[STRAND_MAX_BLOCK_SIZE]; Header h;
    if ((r = store_read(st, last, buf, &h))) return r;
    if (h.type != COMMIT && h.type != META && h.type != DATA) return -EIO;
    committed = h.type == COMMIT ? last : h.root;
    if (committed == NONE) { *root = NONE; return 0; } /* Interrupted initial format. */
    if ((r = store_read(st, committed, buf, &h))) return r;
    if (h.type != COMMIT || h.used) return -EIO;
    Stream b = {0}; uint64_t next = h.next;
    while (next != NONE) {
        r = store_read(st, next, buf, &h);
        if (r || h.type != META) { r = -EIO; goto done; }
        r = stream_put(&b, buf + HEADER_SIZE, (size_t)h.used); if (r) goto done;
        /* Snapshot links always point to earlier blocks, so cycles are invalid. */
        if (h.next != NONE && h.next >= next) { r = -EIO; goto done; }
        next = h.next;
    }
    r = snapshot_decode(b.p, b.size, out);
    if (!r) *root = committed;
done:
    stream_free(&b);
    return r;
}
