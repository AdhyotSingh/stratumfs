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
 *     block is either fully present and valid, or absent. A partially written
 *     frame is never reported as a block.
 *   - strand_append() alone is NOT durable across power loss or an OS crash.
 *     Data written before a successful strand_sync() is durable to the extent
 *     that fsync(2) on the host file system is.
 *   - strand_last() finds the newest valid block without walking history: it
 *     reads the frame that ends at end-of-file, and only scans backward over
 *     trailing bytes that do not form a valid frame (left by failed or torn
 *     appends).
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

/* Deterministic fault injection. All fields zero means no injected faults. */
typedef struct {
    /* Probability in [0, 1] that an append fails with EIO. A failed append
     * leaves a torn, invalid prefix of its frame on the media (wasting space,
     * as a real failed write might) but never a valid block. */
    double fault_rate;
    /* Seed for the device's private PRNG. Equal seeds and equal append
     * sequences produce identical fault decisions and identical offsets. */
    uint64_t seed;
    /* If nonzero, the process kills itself with SIGKILL around the
     * crash_at-th append that would otherwise succeed (counted from open). */
    uint64_t crash_at;
    /* 0: kill just after that append completes (the block is present).
     * 1: kill midway through writing it, leaving a torn frame (absent). */
    int crash_torn;
} strand_faults_t;

/* Fill *f from STRAND_FAULT_RATE, STRAND_SEED, STRAND_CRASH_AT and
 * STRAND_CRASH_MODE ("after" or "torn"). Unset variables leave zero/defaults.
 * Returns 0, or -1 with errno EINVAL if a variable is malformed. */
int strand_faults_from_env(strand_faults_t *f);

/*
 * Open the strand stored at path, creating an empty one if the file does not
 * exist or has length zero. faults may be NULL (no faults). Returns NULL with
 * errno set on failure; EINVAL/EBADMSG indicate a file that is not a valid
 * strand image, EBUSY that another process has the image open (an advisory
 * fcntl lock is held for the lifetime of the handle).
 */
strand_t *strand_open(const char *path, const strand_faults_t *faults);

/* Replace the fault configuration of an open device (a test hook). The PRNG
 * is reseeded and crash_at counts appends made after this call. Returns 0, or
 * -1 with errno EINVAL for an out-of-range fault rate. */
int strand_set_faults(strand_t *dev, const strand_faults_t *faults);

/*
 * Append one block of count bytes (1..STRAND_MAX_BLOCK_SIZE). Returns its
 * offset. On failure returns -1 and sets errno:
 *   EINVAL  count out of range (retrying never helps)
 *   EIO     write fault, injected or reported by the host; nothing was
 *           stored as a block and the append may be retried
 *   other   errno from the host write (e.g. ENOSPC)
 */
ssize_t strand_append(strand_t *dev, const void *buf, size_t count);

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

/* Make every block appended so far durable (fsync). 0 or -1 with errno. */
int strand_sync(strand_t *dev);

/* Sync, close and free the device. Returns 0 or -1 with errno; the handle is
 * released either way. */
int strand_close(strand_t *dev);

#endif /* STRAND_H */
