/*
 * strand.h - append-only block device emulated in a regular file.
 *
 * A strand is a sequence of immutable, variable-length blocks. The only write
 * operation is append; the device chooses each block's offset and returns it,
 * and that offset is the block's permanent name. Blocks are read whole. Every
 * block carries a header checksum and a payload checksum, so reads detect
 * corruption instead of returning wrong bytes.
 *
 * The on-disk format, failure model and durability contract are specified in
 * docs/device.md. In brief:
 *
 *   - strand_append() is atomic with respect to process crashes: after a
 *     crash (including SIGKILL in the middle of the underlying write) the
 *     block is either fully present and valid, or absent.
 *   - A failed strand_append() is DEFINITE (no block was created) unless the
 *     device is poisoned afterwards (strand_poisoned()), in which case the
 *     outcome could not be determined and no further appends are accepted.
 *   - strand_append() alone is NOT durable across power loss or an OS crash.
 *     strand_sync() is the ordering/durability primitive (fsync).
 *   - strand_open() finds the newest block from the end of the image, without
 *     walking history. A complete frame that fails verification at the tail
 *     is reported as corruption (ENOTRECOVERABLE), not skipped.
 *
 * The device is not thread-safe; callers serialize access.
 */
#ifndef STRAND_H
#define STRAND_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* Largest payload one block can hold, in bytes. The smallest is 1. */
#define STRAND_MAX_BLOCK_SIZE 65536u

typedef struct strand strand_t;

/* How a deterministic append failpoint fails. EIO models a device that
 * itself reports a definite failure. The other modes model a HOST error
 * reported after an unknown amount of data landed; the device resolves them
 * by reading the region back (see strand_append). */
enum {
    STRAND_FAIL_EIO = 0,      /* torn prefix written, EIO: definite, retryable */
    STRAND_FAIL_ENOSPC,       /* nothing written, host reports ENOSPC: read-back
                                 finds no frame; definite, permanent */
    STRAND_FAIL_LIE,          /* whole frame written but EIO reported: read-back
                                 finds exactly the intended frame; success */
    STRAND_FAIL_UNVERIFIABLE, /* whole frame written, EIO reported, and the
                                 read-back fails: outcome unknown; poisoned */
    STRAND_FAIL_PARTIAL,      /* a prefix written, EIO reported: read-back finds
                                 an incomplete frame; definite, retryable */
    STRAND_FAIL_FOREIGN,      /* a different valid frame written, EIO reported:
                                 read-back finds a frame that is not the intended
                                 one; outcome inconsistent; poisoned */
};

/* Deterministic fault injection. All fields zero means no injected faults. */
typedef struct {
    /* Probability in [0, 1] that an append fails with EIO, leaving a torn,
     * invalid prefix of its frame (wasted space, never a block). */
    double fault_rate;
    /* Seed for the device's private PRNG. Equal seeds and equal append
     * sequences produce identical fault decisions and identical offsets. */
    uint64_t seed;
    /* If nonzero, the process kills itself with SIGKILL around the
     * crash_at-th append that would otherwise succeed. */
    uint64_t crash_at;
    /* 0: kill just after that append completes (the block is present).
     * 1: kill midway through writing it, leaving a torn frame (absent). */
    int crash_torn;
    /* Append failpoint: attempts fail_at .. fail_at+fail_count-1 (1-based,
     * counted over all append attempts since open/strand_set_faults) fail in
     * fail_mode. fail_count 0 means every attempt from fail_at on fails.
     * fail_at 0 disables. */
    uint64_t fail_at, fail_count;
    int fail_mode;
    /* Sync failpoint: strand_sync calls sync_fail_at .. (+count-1) fail with
     * EIO without syncing. Same counting conventions. */
    uint64_t sync_fail_at, sync_fail_count;
} strand_faults_t;

/* strand_open flags */
#define STRAND_DISCARD_CORRUPT_TAIL 1u /* see strand_open */

/* Counters for diagnostics. They never influence behavior. */
typedef struct {
    uint64_t append_attempts, appends_ok, append_failures, reconciled;
    uint64_t reads, bytes_read, syncs;
    /* Newest-block discovery performed by strand_open: */
    uint64_t discovery_reads, discovery_bytes_read;
    uint64_t discovery_candidates;  /* complete-frame candidates examined */
    uint64_t discovery_verified;    /* candidates read and checksummed in full */
    uint64_t discovery_overlaps;    /* header-valid candidates overlapping an
                                       examined one (classified as corrupt) */
    uint64_t discovery_tail_bytes;  /* bytes after the newest valid frame */
} strand_stats_t;

/* Fill *f from STRAND_FAULT_RATE, STRAND_SEED, STRAND_CRASH_AT,
 * STRAND_CRASH_MODE ("after"|"torn"), STRAND_FAIL_AT, STRAND_FAIL_COUNT,
 * STRAND_FAIL_MODE ("eio"|"enospc"|"lie"|"unverifiable"|"partial"|"foreign"),
 * STRAND_SYNC_FAIL_AT
 * and STRAND_SYNC_FAIL_COUNT. Unset variables leave zero. Returns 0, or -1
 * with errno EINVAL if a variable is malformed or out of range. */
int strand_faults_from_env(strand_faults_t *f);

/*
 * Open the strand stored at path, creating an empty one if the file does not
 * exist or has length zero. faults may be NULL. Returns NULL with errno:
 *   EINVAL           not a strand image (bad magic, version or layout)
 *   EBADMSG          superblock checksum mismatch
 *   EBUSY            another process has the image open
 *   ENOTRECOVERABLE  after the newest valid block there is a frame that was
 *                    completely written but fails verification (corruption,
 *                    not an interrupted append). Opening anyway would expose
 *                    an older state. With STRAND_DISCARD_CORRUPT_TAIL the open
 *                    succeeds, the newest valid block before it is used, and
 *                    strand_discarded_tail() reports the corrupt frame.
 */
strand_t *strand_open(const char *path, const strand_faults_t *faults, unsigned flags);

/* Replace the fault configuration of an open device (a test hook). The PRNG
 * is reseeded and crash/fail counters restart. Returns 0, or -1 with errno
 * EINVAL for an invalid configuration. */
int strand_set_faults(strand_t *dev, const strand_faults_t *faults);

/*
 * Append one block of count bytes (1..STRAND_MAX_BLOCK_SIZE). Returns its
 * offset. If the host reports a write error, the device reads the region
 * back and compares it byte for byte with the intended frame: an exact match
 * is reported as success (the append took effect exactly once); no valid
 * frame there is a definite failure; anything else, including a failed
 * read-back, poisons the device. On failure returns -1 and sets errno;
 * unless strand_poisoned() is now true, no block was created:
 *   EINVAL  count out of range (permanent)
 *   EIO     write fault; retry is allowed
 *   EROFS   the device is poisoned
 *   other   errno from the host write, e.g. ENOSPC (permanent)
 */
ssize_t strand_append(strand_t *dev, const void *buf, size_t count);

/* Nonzero once an append's outcome could not be determined. A poisoned
 * device rejects appends (EROFS) and syncs (EIO); reads still work. Reopening
 * the image re-establishes the truth from the media. */
int strand_poisoned(const strand_t *dev);

/* Offset of the corrupt tail frame ignored under STRAND_DISCARD_CORRUPT_TAIL,
 * or 0. */
uint64_t strand_discarded_tail(const strand_t *dev);

/*
 * Read the whole block at offset into buf (bufsize bytes). Returns its size.
 * Fails with -1 and errno:
 *   EINVAL   no block starts at offset
 *   ERANGE   bufsize is smaller than the block (nothing copied)
 *   EBADMSG  a block header is present but its contents fail verification
 *   other    errno from the host read
 */
ssize_t strand_read(strand_t *dev, uint64_t offset, void *buf, size_t bufsize);

/* Size of the block at offset, or -1 (errno as for strand_read). */
ssize_t strand_block_size(strand_t *dev, uint64_t offset);

/* Offset of the newest block, or -1 with errno ENOENT if there is none. */
ssize_t strand_last(strand_t *dev);

/* Offset of the block appended just before the one at offset; -1 with errno
 * ENOENT for the first block or EINVAL if no block starts at offset. Walking
 * this chain visits all history; it is meant for verification tools. */
ssize_t strand_prev(strand_t *dev, uint64_t offset);

/* Make every block appended so far durable (fsync). 0, or -1 with errno.
 * After a failure the durability of earlier appends is unknown. */
int strand_sync(strand_t *dev);

void strand_get_stats(const strand_t *dev, strand_stats_t *out);

/* Sync, close and free the device. Returns 0 or -1 with errno; the handle is
 * released either way. A poisoned device is closed without syncing (EIO). */
int strand_close(strand_t *dev);

#endif /* STRAND_H */
