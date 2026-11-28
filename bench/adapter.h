/*
 * adapter.h - the narrow interface bench/fsbench.c drives.
 *
 * fsbench runs identical workloads against different StratumFS revisions
 * (the published Milestone 2 tree and each Milestone 3 stage). Each revision
 * links one adapter that implements these functions on top of its own
 * internals; the workloads themselves only call the revision's FUSE
 * operation table, in process, with no kernel involved.
 *
 *   bench/adapter_m2.c  the single-file Milestone 2 implementation
 *   bench/adapter_m3.c  the modular Milestone 3 implementation
 */
#ifndef STRATUMFS_BENCH_ADAPTER_H
#define STRATUMFS_BENCH_ADAPTER_H

#define FUSE_USE_VERSION 31
#include <fuse.h>
#include <stdint.h>
#include "strand.h"

typedef struct {
    int available;                  /* 0: this revision has no DATA cache */
    uint64_t capacity_bytes;
    uint64_t hits, misses, admissions, evictions, bypasses;
    uint64_t bytes, peak_bytes, entries;
} ba_cache_info;

const char *ba_name(void);
/* Bytes of file data per DATA block. */
uint64_t ba_payload(void);
/* Open the image (creating and formatting it if empty). cache_mib > 0 asks
 * for a DATA cache; a revision without one returns -ENOTSUP. 0 or -errno. */
int ba_mount(const char *image, uint64_t cache_mib);
void ba_unmount(void);
const struct fuse_operations *ba_ops(void);
void ba_device_stats(strand_stats_t *out);
void ba_cache_stats(ba_cache_info *out);
/* Extent-key comparisons performed by the revision's own lookup code, or
 * UINT64_MAX if the revision is not instrumented (then fsbench calls
 * ba_model_probes outside the timed region). */
uint64_t ba_extent_probes(void);
/* Comparisons that the revision's lookup loop performs for one read
 * request, computed from its in-memory extent array without timing. */
uint64_t ba_model_probes(const char *path, uint64_t offset, uint64_t size);

/* Fixtures, published with a single commit through the revision's own
 * serializer. They exist because building large states one transaction at a
 * time costs a full snapshot per operation; results that use them measure
 * reads of the state, not how it was built.
 *
 * ba_fixture_sparse: the existing, empty regular file `path` becomes a
 * sparse file whose chunks step*k (k < count) are allocated, referencing
 * `pool` distinct DATA blocks round-robin (block j holds bytes j+1). Its size
 * is step*count chunks. */
int ba_fixture_sparse(const char *path, uint64_t count, uint64_t step, uint64_t pool);
/* ba_fixture_files: add `count` empty regular files /f-NNNNNNN. */
int ba_fixture_files(uint64_t count);

#endif
