/* fsbench adapter for the single-file Milestone 2 implementation
 * (src/stratumfs.c of commit 05708c3). Build with -I<that tree>/src. */
#define STRATUMFS_TEST
#include "stratumfs.c"
#include "adapter.h"

const char *ba_name(void) { return "m2-single-file"; }
uint64_t ba_payload(void) { return PAYLOAD; }
const struct fuse_operations *ba_ops(void) { return &operations; }
void ba_device_stats(strand_stats_t *out) { strand_get_stats(device, out); }
void ba_cache_stats(ba_cache_info *out) { memset(out, 0, sizeof *out); }
uint64_t ba_extent_probes(void) { return UINT64_MAX; }

/* The same startup sequence as main() in this revision. */
int ba_mount(const char *image, uint64_t cache_mib)
{
    if (cache_mib) return -ENOTSUP;
    committed = NONE; degraded = 0; durability_error = 0;
    device = strand_open(image, NULL, 0);
    if (!device) return -errno;
    int r = load();
    if (!r && !state.nodes) {
        Node *root = calloc(1, sizeof *root);
        if (!root) r = -ENOMEM;
        else { root->ino = 1; root->mode = S_IFDIR | 0755; root->path = strdup("/");
            if (!root->path) { free(root); r = -ENOMEM; }
            else { stamp(root); state.nodes = root; state.nextino = 2; r = save(&state); } }
    }
    if (r) { dispose(&state); strand_close(device); device = NULL; }
    return r;
}
void ba_unmount(void)
{
    dispose(&state);
    if (device) strand_close(device);
    device = NULL;
}

/* extent() in this revision scans n->ext from the start: a hit at position
 * i costs i + 1 comparisons, a miss costs n->count. fs_read calls it once
 * per chunk the (EOF-clamped) request touches. */
uint64_t ba_model_probes(const char *path, uint64_t offset, uint64_t size)
{
    Node *n = by_path(&state, path);
    if (!n || offset >= n->size) return 0;
    if (size > n->size - offset) size = n->size - offset;
    uint64_t probes = 0;
    for (uint64_t c = offset / PAYLOAD; c * PAYLOAD < offset + size; c++) {
        size_t i = 0;
        while (i < n->count && n->ext[i].index != c) i++;
        probes += i < n->count ? i + 1 : n->count;
    }
    return probes;
}

int ba_fixture_sparse(const char *path, uint64_t count, uint64_t step, uint64_t pool)
{
    Node *n = by_path(&state, path);
    if (!n || !S_ISREG(n->mode) || n->count || !pool || !step) return -EINVAL;
    uint64_t *addr = malloc(pool * sizeof *addr);
    Extent *ext = malloc((count ? count : 1) * sizeof *ext);
    unsigned char *buf = malloc(PAYLOAD);
    int r = addr && ext && buf ? 0 : -ENOMEM;
    for (uint64_t j = 0; !r && j < pool; j++) {
        memset(buf, (int)((j + 1) & 0xff), PAYLOAD);
        r = append_block(DATA, NONE, buf, PAYLOAD, &addr[j]);
    }
    for (uint64_t k = 0; !r && k < count; k++) ext[k] = (Extent){k * step, addr[k % pool]};
    if (!r) {
        n->ext = ext; ext = NULL; n->count = (size_t)count;
        n->size = count * step * PAYLOAD;
        r = save(&state);
    }
    free(addr); free(ext); free(buf);
    return r;
}

int ba_fixture_files(uint64_t count)
{
    for (uint64_t i = 0; i < count; i++) {
        Node *n = calloc(1, sizeof *n);
        if (!n) return -ENOMEM;
        char name[32];
        snprintf(name, sizeof name, "/f-%07llu", (unsigned long long)i);
        n->path = strdup(name);
        if (!n->path) { free(n); return -ENOMEM; }
        n->mode = S_IFREG | 0644; n->ino = state.nextino++; stamp(n);
        n->next = state.nodes; state.nodes = n;
    }
    return save(&state);
}
