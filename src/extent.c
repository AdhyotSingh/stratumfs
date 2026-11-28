/* extent.c - per-file chunk maps (see extent.h).
 *
 * Representation: n->ext[0 .. n->count) holds one Extent per allocated
 * chunk, in STRICTLY INCREASING chunk-index order (so no index occurs
 * twice). Every function below preserves that invariant; lookups are binary
 * searches. Costs for a file of E extents:
 *
 *   extent_find      O(log E) comparisons
 *   extent_set       O(log E) comparisons; replacing a mapping moves
 *                    nothing; inserting moves the E - i extents after the
 *                    insertion point (O(E) bytes) and reallocates the array
 *                    (O(E) in the worst case); appending past the last
 *                    chunk moves nothing
 *   extent_truncate  O(log E) to find the cutoff (the kept extents are a
 *                    prefix); dropping the rest is O(1). The truncate
 *                    operation as a whole also copies the state, may
 *                    rewrite one chunk and re-encodes the snapshot.
 */
#include "fs.h"
#include "extent.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static uint64_t probes;

uint64_t extent_probes(void) { return probes; }

/* The first position whose index is >= `index` (n->count if none). */
static size_t lower_bound(const Node *n, uint64_t index)
{
    size_t lo = 0, hi = n->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        probes++;
        if (n->ext[mid].index < index) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* Position i holds `index` exactly. */
static int at(const Node *n, size_t i, uint64_t index)
{
    if (i >= n->count) return 0;
    probes++;
    return n->ext[i].index == index;
}

Extent *extent_find(const Node *n, uint64_t index)
{
    size_t i = lower_bound(n, index);
    return at(n, i, index) ? &n->ext[i] : NULL;
}

int extent_set(Node *n, uint64_t index, uint64_t address)
{
    size_t i = lower_bound(n, index);
    if (at(n, i, index)) { n->ext[i].address = address; return 0; }
    if (n->count >= SIZE_MAX / sizeof *n->ext - 1) return -ENOMEM;
    Extent *v = realloc(n->ext, (n->count + 1) * sizeof *v);
    if (!v) return -ENOMEM;
    n->ext = v;
    memmove(&v[i + 1], &v[i], (n->count - i) * sizeof *v);
    v[i] = (Extent){index, address};
    n->count++;
    return 0;
}

void extent_truncate(Node *n, uint64_t chunks)
{
    n->count = lower_bound(n, chunks);
}

int extent_sorted(const Node *n)
{
    for (size_t i = 1; i < n->count; i++)
        if (n->ext[i - 1].index >= n->ext[i].index) return 0;
    return 1;
}
