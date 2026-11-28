/* snapshot.c - snapshot encoding, META pages, loading and validation
 * (see snapshot.h). */
#include "fs.h"
#include "snapshot.h"
#include "namespace.h"
#include "format.h"
#include "extent.h"
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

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
void stream_free(Stream *b) { free(b->p); memset(b, 0, sizeof *b); }

int snapshot_encode(const State *s, Stream *b)
{
    memset(b, 0, sizeof *b);
    int r = fmt_encode_snapshot(s, &b->p, &b->size);
    b->capacity = b->size;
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
 * of nodes. Extents are left sorted by index (the in-memory invariant of
 * extent.h): O(E) when already sorted, O(E log E) otherwise.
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
            /* Writers since Milestone 3 keep extents sorted, which is checked
             * in O(E); Milestone 2 stored them in insertion order. */
            if (!extent_sorted(x)) qsort(x->ext, x->count, sizeof *x->ext, by_index_cmp);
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
    int r = fmt_decode_snapshot(p, size, out);
    if (!r) r = snapshot_validate(out);
    if (r) state_dispose(out);
    return r;
}

int snapshot_read_stream(Store *st, Stream *b, uint64_t *root)
{
    memset(b, 0, sizeof *b);
    uint64_t last, committed;
    int r = store_last(st, &last);
    if (r) return r == -ENOENT ? (*root = NONE, 0) : r;
    unsigned char buf[STRAND_MAX_BLOCK_SIZE]; Header h;
    /* The newest block decides everything; a block of another format
     * version (-ENOTSUP) is never skipped in favor of an older one. */
    if ((r = store_read(st, last, buf, &h))) return r;
    if (h.type != COMMIT && h.type != META && h.type != DATA) return -EIO;
    committed = h.type == COMMIT ? last : h.root;
    if (committed == NONE) { *root = NONE; return 0; } /* Interrupted initial format. */
    if ((r = store_read(st, committed, buf, &h))) return r;
    if (h.type != COMMIT || h.used) return -EIO;
    uint64_t next = h.next;
    if (next == NONE) return -EIO;                     /* a snapshot is never empty */
    while (next != NONE) {
        r = store_read(st, next, buf, &h);
        if (r || h.type != META) { r = r == -ENOTSUP ? r : -EIO; goto fail; }
        r = stream_put(b, buf + HEADER_SIZE, (size_t)h.used); if (r) goto fail;
        /* Snapshot links always point to earlier blocks, so cycles are invalid. */
        if (h.next != NONE && h.next >= next) { r = -EIO; goto fail; }
        next = h.next;
    }
    *root = committed;
    return 0;
fail:
    stream_free(b);
    return r;
}

int snapshot_load(Store *st, State *out, uint64_t *root)
{
    memset(out, 0, sizeof *out);
    Stream b;
    uint64_t committed;
    int r = snapshot_read_stream(st, &b, &committed);
    if (r) return r;
    if (committed != NONE) r = snapshot_decode(b.p, b.size, out);
    if (!r) *root = committed;
    stream_free(&b);
    return r;
}
