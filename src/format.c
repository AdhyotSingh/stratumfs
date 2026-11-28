/* format.c - persistent block and snapshot encoding (see format.h and
 * docs/format.md). */
#include "fs.h"
#include "format.h"
#include "namespace.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* The persisted type values are the traditional Unix ones; the decoder
 * converts them to mode_t by identity, which is valid only if the host
 * agrees. Every supported (Linux) target does. */
_Static_assert(S_IFMT == 0170000 && S_IFDIR == 0040000 && S_IFREG == 0100000,
               "host file-type bits differ from the persisted values");
_Static_assert(sizeof(time_t) == 8, "64-bit time_t required");

/* ---- block header: magic, type, root, next, used (5 x u64 LE) ---- */

void fmt_encode_header(unsigned char *out, const Header *h)
{
    memcpy(out, FMT_MAGIC_PREFIX, 7);
    out[7] = (unsigned char)('0' + FMT_VERSION);
    fmt_put64(out + 8, h->type);
    fmt_put64(out + 16, h->root);
    fmt_put64(out + 24, h->next);
    fmt_put64(out + 32, h->used);
}

int fmt_decode_header(const unsigned char *in, Header *h, unsigned char *version)
{
    if (memcmp(in, FMT_MAGIC_PREFIX, 7)) return -EIO;
    *version = in[7];
    if (in[7] != '0' + FMT_VERSION) return -ENOTSUP;
    h->magic = fmt_get64(in);
    h->type = fmt_get64(in + 8);
    h->root = fmt_get64(in + 16);
    h->next = fmt_get64(in + 24);
    h->used = fmt_get64(in + 32);
    return 0;
}

/* ---- snapshot stream (docs/format.md#snapshot-stream) ----
 *
 *   prefix   0 nextino | 8 node count                       (16 bytes)
 *   node     0 ino | 8 mode | 16 size | 24 mtime s | 32 mtime ns
 *            | 40 ctime s | 48 ctime ns | 56 path length
 *            | 64 extent count | 72 reserved = 0          (80 bytes)
 *            then the path bytes (no NUL),
 *            then per extent: 0 chunk index | 8 DATA offset (16 bytes)
 */

/* A timestamp the decoder accepts: 0 <= sec <= INT64_MAX, ns < 10^9. */
static int time_ok(struct timespec t)
{
    return t.tv_sec >= 0 && t.tv_nsec >= 0 && t.tv_nsec <= (long)FMT_NSEC_MAX;
}

int fmt_encode_snapshot(const State *s, unsigned char **out, size_t *size)
{
    *out = NULL; *size = 0;
    size_t total = FMT_PREFIX_SIZE;
    uint64_t count = 0;
    /* Size the stream exactly, refusing anything the decoder would reject:
     * a published snapshot must always load. */
    for (const Node *n = s->nodes; n; n = n->next) {
        if (!n->path) continue;
        size_t len = strlen(n->path);
        if (len == 0 || len > MAX_PATH || (uint64_t)n->mode > FMT_MODE_MAX ||
            n->size > (uint64_t)INT64_MAX || !time_ok(n->mtime) || !time_ok(n->ctime))
            return -EINVAL;
        size_t room = SIZE_MAX - total;
        if (room < FMT_NODE_SIZE + len || n->count > (room - FMT_NODE_SIZE - len) / FMT_EXTENT_SIZE)
            return -EFBIG;
        total += FMT_NODE_SIZE + len + n->count * FMT_EXTENT_SIZE;
        count++;
    }
    unsigned char *p = malloc(total);
    if (!p) return -ENOMEM;
    fmt_put64(p, s->nextino);
    fmt_put64(p + 8, count);
    size_t pos = FMT_PREFIX_SIZE;
    for (const Node *n = s->nodes; n; n = n->next) {
        if (!n->path) continue;
        size_t len = strlen(n->path);
        unsigned char *f = p + pos;
        fmt_put64(f, n->ino);
        fmt_put64(f + 8, (uint64_t)n->mode);
        fmt_put64(f + 16, n->size);
        fmt_put64(f + 24, (uint64_t)n->mtime.tv_sec);
        fmt_put64(f + 32, (uint64_t)n->mtime.tv_nsec);
        fmt_put64(f + 40, (uint64_t)n->ctime.tv_sec);
        fmt_put64(f + 48, (uint64_t)n->ctime.tv_nsec);
        fmt_put64(f + 56, len);
        fmt_put64(f + 64, n->count);
        fmt_put64(f + 72, 0);
        pos += FMT_NODE_SIZE;
        memcpy(p + pos, n->path, len);
        pos += len;
        for (size_t k = 0; k < n->count; k++, pos += FMT_EXTENT_SIZE) {
            fmt_put64(p + pos, n->ext[k].index);
            fmt_put64(p + pos + 8, n->ext[k].address);
        }
    }
    *out = p; *size = total;
    return 0;
}

int fmt_decode_snapshot(const unsigned char *p, size_t size, State *s)
{
    memset(s, 0, sizeof *s);
    if (size < FMT_PREFIX_SIZE) return -EIO;
    s->nextino = fmt_get64(p);
    uint64_t count = fmt_get64(p + 8);
    size_t pos = FMT_PREFIX_SIZE;
    Node **tail = &s->nodes;
    int r = 0;
    for (uint64_t i = 0; !r && i < count; i++) {
        if (size - pos < FMT_NODE_SIZE) { r = -EIO; break; }
        const unsigned char *f = p + pos;
        pos += FMT_NODE_SIZE;
        uint64_t ino = fmt_get64(f), mode = fmt_get64(f + 8), fsize = fmt_get64(f + 16),
                 msec = fmt_get64(f + 24), mns = fmt_get64(f + 32), csec = fmt_get64(f + 40),
                 cns = fmt_get64(f + 48), len = fmt_get64(f + 56), ext = fmt_get64(f + 64),
                 reserved = fmt_get64(f + 72);
        /* Validate every field before it sizes an allocation or is narrowed.
         * Timestamps are signed 64-bit; the format admits only >= 0. */
        if (len == 0 || len > size - pos || len > MAX_PATH || ext > SIZE_MAX / sizeof(Extent) ||
            mode > FMT_MODE_MAX || fsize > (uint64_t)INT64_MAX || msec > (uint64_t)INT64_MAX ||
            csec > (uint64_t)INT64_MAX || mns > FMT_NSEC_MAX || cns > FMT_NSEC_MAX || reserved)
            { r = -EIO; break; }
        Node *n = calloc(1, sizeof *n);
        if (!n) { r = -ENOMEM; break; }
        *tail = n; tail = &n->next;
        n->ino = ino; n->mode = (mode_t)mode; n->size = fsize;
        n->mtime = (struct timespec){(time_t)msec, (long)mns};
        n->ctime = (struct timespec){(time_t)csec, (long)cns};
        n->path = malloc((size_t)len + 1);
        if (!n->path) { r = -ENOMEM; break; }
        memcpy(n->path, p + pos, (size_t)len);
        n->path[len] = 0;
        pos += (size_t)len;
        if (memchr(n->path, 0, (size_t)len)) { r = -EIO; break; }
        if (ext) {
            if (ext > (size - pos) / FMT_EXTENT_SIZE) { r = -EIO; break; }
            n->ext = malloc((size_t)ext * sizeof *n->ext);
            if (!n->ext) { r = -ENOMEM; break; }
            n->count = (size_t)ext;
            for (size_t k = 0; k < n->count; k++, pos += FMT_EXTENT_SIZE)
                n->ext[k] = (Extent){fmt_get64(p + pos), fmt_get64(p + pos + 8)};
        }
    }
    if (!r && pos != size) r = -EIO;
    if (r) state_dispose(s);
    return r;
}
