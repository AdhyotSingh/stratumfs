/* extent.c - per-file chunk maps (see extent.h).
 *
 * Milestone 2 representation: an unsorted array (new chunks are appended),
 * searched linearly. */
#include "fs.h"
#include "extent.h"
#include <errno.h>
#include <stdlib.h>

static uint64_t probes;

uint64_t extent_probes(void) { return probes; }

Extent *extent_find(const Node *n, uint64_t index)
{
    for (size_t i = 0; i < n->count; i++) {
        probes++;
        if (n->ext[i].index == index) return &n->ext[i];
    }
    return NULL;
}

int extent_set(Node *n, uint64_t index, uint64_t address)
{
    Extent *e = extent_find(n, index);
    if (!e) {
        Extent *v = realloc(n->ext, (n->count + 1) * sizeof *v);
        if (!v) return -ENOMEM;
        n->ext = v; e = &v[n->count++]; e->index = index;
    }
    e->address = address;
    return 0;
}

void extent_truncate(Node *n, uint64_t chunks)
{
    size_t keep = 0;
    for (size_t i = 0; i < n->count; i++)
        if (n->ext[i].index < chunks) n->ext[keep++] = n->ext[i];
    n->count = keep;
}
