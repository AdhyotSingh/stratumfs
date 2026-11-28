/* m2_encoder_check.c - does the Milestone 2 encoder (save() in the
 * single-file src/stratumfs.c of commit 05708c3, which copied native
 * integers) write exactly the golden format-1 stream of tests/format_test.c?
 * Build against that tree: tests/interop.sh does. Equal bytes on arm64 and
 * x86-64 show that the explicit little-endian encoding is byte-compatible
 * with Milestone 2 images. */
#define STRATUMFS_TEST
#include "stratumfs.c"
static const char golden[] =
    "080706050403020102000000000000000300000000000000a481000000000000"
    "b1ff010000000000ffffffffffffff7fffc99a3b000000000000000000000000"
    "0000000000000000020000000000000002000000000000000000000000000000"
    "2f61000000000000000088776655443322110200000000000000400000000000"
    "00000100000000000000ed41000000000000000000000000000000f153650000"
    "0000050000000000000001f1536500000000ffc99a3b00000000010000000000"
    "0000000000000000000000000000000000002f";
int main(void)
{
    (void)operations;
    const char *img = "/tmp/stratumfs-m2-golden.img";
    unlink(img);
    device = strand_open(img, NULL, 0);
    if (!device) return 1;
    Node *a = calloc(1, sizeof *a), *root = calloc(1, sizeof *root);
    root->ino = 1; root->mode = S_IFDIR | 0755; root->path = strdup("/");
    root->mtime = (struct timespec){1700000000, 5}; root->ctime = (struct timespec){1700000001, 999999999};
    a->ino = 3; a->mode = S_IFREG | 0644; a->size = 2 * PAYLOAD + 1; a->path = strdup("/a");
    a->mtime = (struct timespec){INT64_MAX, 999999999};
    a->ext = malloc(2 * sizeof *a->ext); a->count = 2;
    a->ext[0] = (Extent){0, 0x1122334455667788u}; a->ext[1] = (Extent){2, 64};
    a->next = root; state.nodes = a; state.nextino = 0x0102030405060708u;
    if (save(&state)) return 1;
    unsigned char buf[STRAND_MAX_BLOCK_SIZE]; Header h;
    read_block(committed, buf, &h); read_block(h.next, buf, &h);
    char hex[1024] = ""; for (uint64_t i = 0; i < h.used; i++) sprintf(hex + 2 * i, "%02x", buf[sizeof h + i]);
    printf("M2 META payload %llu bytes, %s golden vector\n", (unsigned long long)h.used,
           strcmp(hex, golden) ? "DIFFERS FROM" : "byte-identical to");
    strand_close(device); unlink(img);
    return strcmp(hex, golden) != 0;
}
