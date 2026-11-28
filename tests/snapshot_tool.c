/* snapshot_tool IMAGE - describe the committed snapshot of an existing
 * image without modifying it (tests/interop.sh).
 *
 * Prints the format version, the node and extent counts, an FNV-1a digest
 * of the snapshot stream exactly as stored in the META pages, and a digest
 * of the stream this build produces when it re-encodes the decoded state.
 * Equal digests on two architectures mean they store and produce the same
 * serialized bytes for the same logical state. */
#include "fs.h"
#include "format.h"
#include "namespace.h"
#include "snapshot.h"
#include "store.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static uint64_t fnv(const unsigned char *p, size_t n)
{
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    while (n--) { h ^= *p++; h *= UINT64_C(0x100000001b3); }
    return h;
}

int main(int argc, char **argv)
{
    struct stat st;
    if (argc != 2 || stat(argv[1], &st) || st.st_size == 0) {
        fprintf(stderr, "usage: snapshot_tool EXISTING-IMAGE\n");
        return 2;
    }
    Store store;
    int r = store_open(&store, argv[1], NULL, 0);
    if (r) { fprintf(stderr, "open: %s\n", strerror(-r)); return 1; }
    Stream b;
    uint64_t root;
    State s;
    r = snapshot_read_stream(&store, &b, &root);
    if (!r && root == NONE) r = -ENOENT;
    if (!r) r = snapshot_decode(b.p, b.size, &s);
    if (r) { fprintf(stderr, "snapshot: %s\n", strerror(-r)); store_close(&store); return 1; }
    uint64_t nodes = 0, extents = 0;
    for (Node *n = s.nodes; n; n = n->next) { nodes++; extents += n->count; }
    Stream again;
    r = snapshot_encode(&s, &again);
    if (r) { fprintf(stderr, "encode: %s\n", strerror(-r)); return 1; }
    printf("format %d nodes %" PRIu64 " extents %" PRIu64 " stream_bytes %zu stored_fnv %016" PRIx64
           " reencoded_fnv %016" PRIx64 " canonical %s\n", FMT_VERSION, nodes, extents, b.size,
           fnv(b.p, b.size), fnv(again.p, again.size),
           again.size == b.size && !memcmp(again.p, b.p, b.size) ? "yes" : "no");
    stream_free(&b); stream_free(&again); state_dispose(&s);
    return store_close(&store) ? 1 : 0;
}
