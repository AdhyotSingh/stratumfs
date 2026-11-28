/*
 * main.c - StratumFS daemon: a crash-consistent, log-structured FUSE file
 * system on an append-only block device (device/strand.h).
 *
 * All state lives in immutable device blocks. A mutation stages new DATA
 * blocks and a complete metadata snapshot (META pages), then publishes it
 * with a single COMMIT append. See docs/design.md and docs/architecture.md.
 */
#include "fs.h"
#include "cache.h"
#include "format.h"
#include "fuse_ops.h"
#include "transaction.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    const char *prog = argv[0];
    unsigned open_flags = 0;
    while (argc > 1 && !strncmp(argv[1], "--", 2)) {
        const char *mib = NULL;
        if (!strcmp(argv[1], "--sync")) fs_set_sync(1);
        else if (!strcmp(argv[1], "--discard-corrupt-tail")) open_flags |= STRAND_DISCARD_CORRUPT_TAIL;
        else if (!strncmp(argv[1], "--cache-mib=", 12)) mib = argv[1] + 12;
        else if (!strcmp(argv[1], "--cache-mib")) {
            if (argc < 3) { fprintf(stderr, "%s: --cache-mib needs a value\n", prog); return 2; }
            mib = argv[2]; argv++; argc--;
        } else break;
        if (mib) {
            uint64_t v;
            if (cache_parse_mib(mib, &v)) {
                fprintf(stderr, "%s: invalid --cache-mib '%s': a whole number of MiB from 0 to %u\n",
                        prog, mib, CACHE_MAX_MIB);
                return 2;
            }
            fs_set_cache_mib(v);
        }
        argv++; argc--;
    }
    if (argc < 3) {
        fprintf(stderr, "usage: %s [--sync] [--discard-corrupt-tail] [--cache-mib N] image mountpoint "
                "[FUSE options]\n", prog);
        return 2;
    }
    strand_faults_t faults;
    if (strand_faults_from_env(&faults)) { perror("STRAND_* environment"); return 2; }
    int r = fs_image_open(argv[1], &faults, open_flags);
    if (r == -ENOTRECOVERABLE) {
        fprintf(stderr, "%s: %s: the newest data in the image is a completely written block that "
                "fails its checksum (corruption, not an interrupted write). Mounting would silently "
                "expose an older state, so the mount is refused. To mount the newest intact state "
                "and discard the damaged tail, use --discard-corrupt-tail.\n", prog, argv[1]);
        return 1;
    }
    if (r) { fprintf(stderr, "%s: %s: %s\n", prog, argv[1], strerror(-r)); return 1; }
    if (store_discarded_tail(fs_store()))
        fprintf(stderr, "%s: warning: discarded corrupt block at offset %llu and everything after it; "
                "mounting the newest intact state\n", prog, (unsigned long long)store_discarded_tail(fs_store()));
    r = fs_load();
    if (r == -ENOTSUP) {
        fprintf(stderr, "%s: %s: the image was written in a StratumFS format version that this build "
                "does not support (it reads format version %d). The image was not modified.\n",
                prog, argv[1], FMT_VERSION);
        fs_close(); return 1;
    }
    if (r) {
        fprintf(stderr, "%s: %s: cannot recover file system state: %s\n", prog, argv[1], strerror(-r));
        fs_close(); return 1;
    }
    char **args = calloc((size_t)argc + 1, sizeof *args);
    if (!args) { fs_close(); return 1; }
    int n = 0; args[n++] = (char *)prog;
    for (int i = 2; i < argc; i++) args[n++] = argv[i];
    args[n++] = "-s"; /* The device and all callbacks are serialized. */
    r = fuse_main(n, args, &stratumfs_operations, NULL);
    free(args);
    int c = fs_close();
    if (c) { fprintf(stderr, "closing image: %s\n", strerror(-c)); if (!r) r = 1; }
    return r;
}
