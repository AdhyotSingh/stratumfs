/*
 * strand.c - append-only block device emulated in a regular file.
 * See strand.h for the API and docs/device.md for the format and the
 * failure model.
 *
 * Image layout (all integers little-endian):
 *
 *   superblock, 64 bytes at offset 0
 *     0  u8[8] magic "STRNDIMG"
 *     8  u32   format version (1)
 *    12  u32   superblock size (64)
 *    16  u32   maximum payload (STRAND_MAX_BLOCK_SIZE)
 *    20  u32   frame alignment (8)
 *    24  u64   salt: random per image, mixed into every checksum
 *    32  u8[28] reserved, zero
 *    60  u32   CRC-32 of bytes 0..59
 *
 *   frames, each starting at a multiple of 8, from offset 64
 *     0  u32   frame magic
 *     4  u32   payload length (1..STRAND_MAX_BLOCK_SIZE)
 *     8  u64   sequence number (first block is 1, then +1 per block)
 *    16  u64   offset of the previous block (0 for the first block)
 *    24  u32   CRC-32 of salt || payload
 *    28  u32   CRC-32 of salt || frame offset (u64) || header bytes 0..27
 *              (binding the frame to its offset means a byte-exact copy of
 *              a frame anywhere else, e.g. inside a payload, never verifies)
 *    32  payload, then zero padding to a multiple of 8
 *   end-8 u32  total frame size (header + payload + padding + trailer)
 *   end-4 u32  trailer magic
 *
 * A frame is a block only if every field above verifies. Bytes between valid
 * frames (left by failed or interrupted appends) are never blocks.
 */
#define _POSIX_C_SOURCE 200809L
#include "strand.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SB_SIZE 64u
#define SB_VERSION 1u
#define ALIGN 8u
#define HDR_SIZE 32u
#define TRL_SIZE 8u
#define FRAME_MAGIC UINT32_C(0x4B4C4253)   /* "SBLK" */
#define TRAILER_MAGIC UINT32_C(0x444E4553) /* "SEND" */
#define MIN_FRAME (round8(HDR_SIZE + 1) + TRL_SIZE)
#define MAX_FRAME (round8(HDR_SIZE + STRAND_MAX_BLOCK_SIZE) + TRL_SIZE)
#define FIRST_WINDOW (4u * 1024u)
#define SCAN_WINDOW (256u * 1024u)
static const unsigned char SB_MAGIC[8] = {'S', 'T', 'R', 'N', 'D', 'I', 'M', 'G'};

struct strand {
    int fd;
    int poisoned;
    uint64_t salt;
    uint64_t last_off;   /* newest block, 0 if none */
    uint64_t last_seq;   /* its sequence number, 0 if none */
    uint64_t tail_end;   /* end of the newest block (SB_SIZE if none) */
    uint64_t append_at;  /* where the next frame is written */
    uint64_t discarded;  /* corrupt tail frame ignored at open, 0 if none */
    uint64_t prng;
    strand_faults_t faults;
    uint64_t good_appends;  /* successful appends since open/set (crash_at) */
    uint64_t attempts;      /* append attempts since open/set (fail_at) */
    uint64_t sync_calls;    /* strand_sync calls since open/set */
    strand_stats_t stats;
    unsigned char *buf;  /* MAX_FRAME bytes: the frame being appended / read */
    unsigned char *vbuf; /* MAX_FRAME bytes: read-back of a failed append */
};

typedef struct {
    uint32_t len;
    uint64_t seq, prev;
    uint32_t payload_crc;
    uint64_t frame_size;
} frame_t;

static uint64_t round8(uint64_t x) { return (x + ALIGN - 1) & ~(uint64_t)(ALIGN - 1); }

static void put32(unsigned char *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) p[i] = (unsigned char)(v >> (8 * i));
}
static void put64(unsigned char *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) p[i] = (unsigned char)(v >> (8 * i));
}
static uint32_t get32(const unsigned char *p)
{
    uint32_t v = 0;
    for (int i = 3; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}
static uint64_t get64(const unsigned char *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

/* CRC-32 (IEEE 802.3, reflected polynomial 0xEDB88320), chainable. */
static uint32_t crc_table[256];
static void crc_init(void)
{
    if (crc_table[1]) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[i] = c;
    }
}
static uint32_t crc32_update(uint32_t crc, const void *data, size_t n)
{
    const unsigned char *p = data;
    crc = ~crc;
    while (n--) crc = crc_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}
static uint32_t salted_crc(uint64_t salt, const void *data, size_t n)
{
    unsigned char s[8];
    put64(s, salt);
    return crc32_update(crc32_update(0, s, sizeof s), data, n);
}
static uint32_t header_crc(uint64_t salt, uint64_t off, const unsigned char *hdr)
{
    unsigned char s[16];
    put64(s, salt);
    put64(s + 8, off);
    return crc32_update(crc32_update(0, s, sizeof s), hdr, 28);
}

/* splitmix64: small, well-distributed and independent of the C library. */
static uint64_t prng_next(strand_t *d)
{
    uint64_t z = (d->prng += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31);
}
static double prng_unit(strand_t *d) { return (double)(prng_next(d) >> 11) * 0x1.0p-53; }

/* Returns 0, -EINVAL if end of file is reached (no block there), or the
 * negated errno of the failed read. */
static int pread_all(strand_t *d, void *buf, size_t n, uint64_t off)
{
    unsigned char *p = buf;
    while (n) {
        ssize_t r = pread(d->fd, p, n, (off_t)off);
        d->stats.reads++;
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return -errno;
        if (r == 0) return -EINVAL;
        d->stats.bytes_read += (uint64_t)r;
        p += r; n -= (size_t)r; off += (uint64_t)r;
    }
    return 0;
}
static int pwrite_all(int fd, const void *buf, size_t n, uint64_t off)
{
    const unsigned char *p = buf;
    while (n) {
        ssize_t r = pwrite(fd, p, n, (off_t)off);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return -errno;
        if (r == 0) return -EIO;
        p += r; n -= (size_t)r; off += (uint64_t)r;
    }
    return 0;
}

/*
 * Verify the frame at off, which must end at or before limit. On success
 * fills *f; when whole is set, the full frame is in d->buf and the payload
 * checksum and trailer are verified too. Returns 0 or a negative errno:
 * EINVAL means no frame header is there, EBADMSG means one is there but
 * the frame fails verification, anything else is a host I/O error.
 */
static int load_frame(strand_t *d, uint64_t off, uint64_t limit, frame_t *f, int whole)
{
    if (off < SB_SIZE || off % ALIGN || off > limit || limit - off < MIN_FRAME) return -EINVAL;
    unsigned char *b = d->buf;
    int r = pread_all(d, b, HDR_SIZE, off);
    if (r) return r;
    if (get32(b) != FRAME_MAGIC) return -EINVAL;
    if (get32(b + 28) != header_crc(d->salt, off, b)) return -EBADMSG;
    f->len = get32(b + 4);
    f->seq = get64(b + 8);
    f->prev = get64(b + 16);
    f->payload_crc = get32(b + 24);
    if (f->len < 1 || f->len > STRAND_MAX_BLOCK_SIZE || f->seq == 0) return -EBADMSG;
    if (f->prev && (f->prev >= off || f->prev < SB_SIZE)) return -EBADMSG;
    f->frame_size = round8(HDR_SIZE + f->len) + TRL_SIZE;
    if (f->frame_size > limit - off) return -EINVAL; /* extends past the tail */
    if (!whole) return 0;
    if ((r = pread_all(d, b + HDR_SIZE, (size_t)f->frame_size - HDR_SIZE, off + HDR_SIZE)))
        return r == -EINVAL ? -EBADMSG : r;
    const unsigned char *t = b + f->frame_size - TRL_SIZE;
    if (get32(t) != f->frame_size || get32(t + 4) != TRAILER_MAGIC) return -EBADMSG;
    if (salted_crc(d->salt, b + HDR_SIZE, f->len) != f->payload_crc) return -EBADMSG;
    return 0;
}

/* Self-consistency of a candidate frame's sequence links. */
static int chain_ok(const frame_t *f)
{
    return f->prev ? f->seq > 1 : f->seq == 1;
}

/*
 * Classification of a "complete frame candidate": a trailer at e whose size
 * field points back to a header with the frame magic and a length that
 * implies exactly that size. An append that was torn (by a crash, or a
 * failed write) never contains its own trailer, so a candidate is a frame
 * that was written in full. If it fails verification, it was damaged after
 * being written. (Header-damaged candidates are judged in scan_tail.)
 */
enum { CAND_VALID = 1, CAND_CORRUPT_PAYLOAD };

/* Full verification of a candidate whose header checksum already verified:
 * reads and checksums up to one frame (B bytes). */
static int verify_candidate(strand_t *d, uint64_t off, uint64_t e, frame_t *f)
{
    int r = load_frame(d, off, e, f, 1);
    if (!r && chain_ok(f)) return CAND_VALID;
    if (!r || r == -EBADMSG || r == -EINVAL) return CAND_CORRUPT_PAYLOAD;
    return r; /* host I/O error */
}

/* Backward scan state: windows of the image ending at the scan position,
 * starting at 4 KiB and doubling up to 256 KiB. */
typedef struct {
    unsigned char *win;
    uint64_t lo, hi, wsize;
} scan_t;

/* Make [x, x+n) available in the window if x lies within the scanned area;
 * returns a pointer, or NULL if it must be read separately. */
static const unsigned char *in_win(const scan_t *s, uint64_t x, uint64_t n)
{
    return x >= s->lo && x + n <= s->hi ? s->win + (x - s->lo) : NULL;
}

/*
 * One backward pass from end down to (exclusive) floor, visiting every
 * complete-frame candidate. judge = 0: stop at the first VALID frame,
 * recording it; note the newest corrupt candidate; count header-damaged
 * candidates. judge = 1: (second pass, only if such candidates exist) mark
 * as corrupt the newest header-damaged candidate whose links continue the
 * newest valid block. Memory use is constant.
 *
 * Bounding verification work. A candidate costs a header checksum (32 bytes,
 * from the window). Only a candidate whose salted, offset-bound header
 * checksum verifies is read and checksummed in full (up to B bytes). Frames
 * the device wrote completely never overlap one another (each append starts
 * past every byte of earlier attempts, and a torn attempt has no trailer, so
 * it is never a candidate). So a header-valid candidate that overlaps one
 * already examined cannot be a completely written frame: it is classified as
 * corruption WITHOUT payload verification. The fully verified candidates are
 * therefore disjoint, and their total size is at most G + B, even if the
 * image was crafted by someone who knows the salt.
 *
 * The rule never hides a valid newest frame silently: verified_floor is set
 * only by a header-valid candidate that FAILED verification (a valid one
 * ends the pass), and that failure has already recorded corruption. So the
 * rule fires only when the strict open is already going to refuse
 * (ENOTRECOVERABLE); it affects only the work bound and which block the
 * explicit STRAND_DISCARD_CORRUPT_TAIL override selects.
 */
static int scan_tail(strand_t *d, scan_t *s, uint64_t end, uint64_t floor, int judge,
                     uint64_t *corrupt, uint64_t *suspects, uint64_t *verified_floor)
{
    s->lo = s->hi = 0;
    s->wsize = FIRST_WINDOW;
    for (uint64_t e = end & ~(uint64_t)(ALIGN - 1); e >= SB_SIZE + MIN_FRAME && e > floor; e -= ALIGN) {
        if (e - TRL_SIZE < s->lo || e > s->hi) {
            s->hi = e;
            s->lo = e - SB_SIZE > s->wsize ? e - s->wsize : SB_SIZE;
            int r = pread_all(d, s->win, (size_t)(s->hi - s->lo), s->lo);
            if (r) return r;
            if (s->wsize < SCAN_WINDOW) s->wsize *= 2;
        }
        const unsigned char *t = s->win + (e - TRL_SIZE - s->lo);
        uint64_t size = get32(t);
        if (get32(t + 4) != TRAILER_MAGIC || size % ALIGN || size < MIN_FRAME || size > MAX_FRAME ||
            size > e - SB_SIZE)
            continue;
        uint64_t off = e - size;
        if (off < floor) continue; /* overlaps the newest valid block */
        const unsigned char *h = in_win(s, off, HDR_SIZE);
        if (!h) {
            /* The header lies below the window: re-read a full-size window
             * ending here rather than one small read per candidate. Since
             * SCAN_WINDOW >= 2 * MAX_FRAME, this happens at most once per
             * SCAN_WINDOW - MAX_FRAME bytes of scanning. */
            s->wsize = SCAN_WINDOW;
            s->hi = e;
            s->lo = e - SB_SIZE > s->wsize ? e - s->wsize : SB_SIZE;
            int r = pread_all(d, s->win, (size_t)(s->hi - s->lo), s->lo);
            if (r) return r;
            h = in_win(s, off, HDR_SIZE);
            if (!h) continue; /* off < SB_SIZE cannot happen; defensive */
        }
        uint32_t len = get32(h + 4);
        if (get32(h) != FRAME_MAGIC || len < 1 || len > STRAND_MAX_BLOCK_SIZE ||
            round8(HDR_SIZE + len) + TRL_SIZE != size)
            continue;
        d->stats.discovery_candidates++;
        int header_ok = get32(h + 28) == header_crc(d->salt, off, h);
        if (judge) {
            if (header_ok) continue; /* judged in the first pass */
            uint64_t seq = get64(h + 8), prev = get64(h + 16);
            int linked = d->last_off ? (prev == d->last_off || seq == d->last_seq + 1) : 1;
            if (linked && off > *corrupt) *corrupt = off;
            continue;
        }
        if (!header_ok) { (*suspects)++; continue; }
        if (e > *verified_floor) {           /* overlaps an examined frame */
            d->stats.discovery_overlaps++;
            if (off > *corrupt) *corrupt = off;
            continue;
        }
        *verified_floor = off;
        frame_t f;
        d->stats.discovery_verified++;
        int c = verify_candidate(d, off, e, &f);
        if (c < 0) return c;
        if (c == CAND_VALID) {
            d->last_off = off; d->last_seq = f.seq; d->tail_end = e;
            return 0;
        }
        if (off > *corrupt) *corrupt = off;
    }
    return 0;
}

/*
 * Find the newest valid block by scanning backward from end.
 *
 * Clean tail: the first position examined is the newest frame's trailer, so
 * discovery costs one 4 KiB window read plus one frame read, independent of
 * history. Otherwise the scan steps over the G trailing bytes after the
 * newest valid frame: at most 2(G + B) window bytes in O(log G + G/256 KiB)
 * reads, O(G/8) trailer checks, O(K) 32-byte header checksums for K <= G/8
 * candidates, and full verification of disjoint candidates only (at most
 * G + B bytes in total; see scan_tail). Header-damaged candidates trigger a
 * second pass over the same G bytes.
 *
 * Every complete-frame candidate met on the way is classified. A candidate
 * with a valid header checksum but a bad payload or trailer was written whole
 * by this device and later damaged: corruption. A candidate whose header
 * checksum fails is corruption only if its link fields still name the newest
 * valid block as predecessor (or carry the successor sequence number);
 * otherwise it may be a copy of an old frame inside a torn payload and is
 * ignored. With no valid block at all, any complete-frame candidate is
 * treated as corruption.
 */
static int find_last(strand_t *d, uint64_t end, unsigned flags)
{
    uint64_t reads0 = d->stats.reads, bytes0 = d->stats.bytes_read;
    scan_t s = {.win = malloc(SCAN_WINDOW)};
    if (!s.win) return -ENOMEM;
    uint64_t corrupt = 0, suspects = 0, verified_floor = UINT64_MAX;
    d->last_off = 0; d->last_seq = 0; d->tail_end = SB_SIZE; d->discarded = 0;
    int r = scan_tail(d, &s, end, 0, 0, &corrupt, &suspects, &verified_floor);
    if (!r && suspects) r = scan_tail(d, &s, end, d->tail_end, 1, &corrupt, &suspects, &verified_floor);
    if (!r && corrupt) {
        if (flags & STRAND_DISCARD_CORRUPT_TAIL) d->discarded = corrupt;
        else r = -ENOTRECOVERABLE;
    }
    d->stats.discovery_reads = d->stats.reads - reads0;
    d->stats.discovery_bytes_read = d->stats.bytes_read - bytes0;
    d->stats.discovery_tail_bytes = end - d->tail_end;
    free(s.win);
    return r;
}

static uint64_t fresh_salt(void)
{
    uint64_t s = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        if (read(fd, &s, sizeof s) != (ssize_t)sizeof s) s = 0;
        close(fd);
    }
    if (!s) s = (uint64_t)time(NULL) ^ ((uint64_t)getpid() << 32) ^ UINT64_C(0x5DEECE66D);
    return s;
}

static void encode_superblock(unsigned char *sb, uint64_t salt)
{
    memset(sb, 0, SB_SIZE);
    memcpy(sb, SB_MAGIC, sizeof SB_MAGIC);
    put32(sb + 8, SB_VERSION);
    put32(sb + 12, SB_SIZE);
    put32(sb + 16, STRAND_MAX_BLOCK_SIZE);
    put32(sb + 20, ALIGN);
    put64(sb + 24, salt);
    put32(sb + 60, crc32_update(0, sb, 60));
}

static int sync_parent_dir(const char *path)
{
    const char *slash = strrchr(path, '/');
    char *dir = slash ? strndup(path, slash == path ? 1 : (size_t)(slash - path)) : strdup(".");
    if (!dir) return -ENOMEM;
    int fd = open(dir, O_RDONLY);
    free(dir);
    if (fd < 0) return -errno;
    int r = fsync(fd) ? -errno : 0;
    close(fd);
    return r == -EINVAL ? 0 : r; /* some file systems cannot fsync directories */
}

/* Create or validate the superblock. A file shorter than the superblock
 * holds no blocks; if it is empty or begins with the magic prefix it is an
 * interrupted initialization and is (re)initialized. */
static int open_superblock(strand_t *d, const char *path, uint64_t *size)
{
    struct stat st;
    if (fstat(d->fd, &st)) return -errno;
    if (!S_ISREG(st.st_mode)) return -EINVAL;
    unsigned char sb[SB_SIZE];
    if ((uint64_t)st.st_size < SB_SIZE) {
        size_t n = (size_t)st.st_size;
        int r = n ? pread_all(d, sb, n, 0) : 0;
        if (r) return r;
        if (memcmp(sb, SB_MAGIC, n < sizeof SB_MAGIC ? n : sizeof SB_MAGIC)) return -EINVAL;
        d->salt = fresh_salt();
        encode_superblock(sb, d->salt);
        if (ftruncate(d->fd, 0) || (r = pwrite_all(d->fd, sb, SB_SIZE, 0)) || fsync(d->fd))
            return r ? r : -errno;
        if ((r = sync_parent_dir(path))) return r;
        *size = SB_SIZE;
        return 0;
    }
    int r = pread_all(d, sb, SB_SIZE, 0);
    if (r) return r;
    if (memcmp(sb, SB_MAGIC, sizeof SB_MAGIC)) return -EINVAL;
    if (get32(sb + 60) != crc32_update(0, sb, 60)) return -EBADMSG;
    if (get32(sb + 8) != SB_VERSION || get32(sb + 12) != SB_SIZE ||
        get32(sb + 16) != STRAND_MAX_BLOCK_SIZE || get32(sb + 20) != ALIGN)
        return -EINVAL;
    for (unsigned i = 32; i < 60; i++) if (sb[i]) return -EINVAL;
    d->salt = get64(sb + 24);
    *size = (uint64_t)st.st_size;
    return 0;
}

static int env_u64(const char *name, uint64_t *out)
{
    const char *v = getenv(name);
    if (!v || !*v) return 0;
    if (*v == '-') return -1;
    char *end;
    errno = 0;
    unsigned long long x = strtoull(v, &end, 0);
    if (errno || *end) return -1;
    *out = x;
    return 0;
}

static int faults_valid(const strand_faults_t *f)
{
    return f->fault_rate >= 0 && f->fault_rate <= 1 && f->fail_mode >= STRAND_FAIL_EIO &&
           f->fail_mode <= STRAND_FAIL_FOREIGN && (f->crash_torn == 0 || f->crash_torn == 1);
}

int strand_faults_from_env(strand_faults_t *f)
{
    memset(f, 0, sizeof *f);
    const char *v;
    char *end;
    if ((v = getenv("STRAND_FAULT_RATE")) && *v) {
        errno = 0;
        double rate = strtod(v, &end);
        if (errno || *end || !(rate >= 0 && rate <= 1)) goto bad;
        f->fault_rate = rate;
    }
    if (env_u64("STRAND_SEED", &f->seed) || env_u64("STRAND_CRASH_AT", &f->crash_at) ||
        env_u64("STRAND_FAIL_AT", &f->fail_at) || env_u64("STRAND_FAIL_COUNT", &f->fail_count) ||
        env_u64("STRAND_SYNC_FAIL_AT", &f->sync_fail_at) ||
        env_u64("STRAND_SYNC_FAIL_COUNT", &f->sync_fail_count))
        goto bad;
    if ((v = getenv("STRAND_CRASH_MODE")) && *v) {
        if (!strcmp(v, "torn")) f->crash_torn = 1;
        else if (strcmp(v, "after")) goto bad;
    }
    if ((v = getenv("STRAND_FAIL_MODE")) && *v) {
        static const char *const modes[] = {"eio", "enospc", "lie", "unverifiable", "partial", "foreign"};
        int m = -1;
        for (int i = 0; i < 6; i++) if (!strcmp(v, modes[i])) m = i;
        if (m < 0) goto bad;
        f->fail_mode = m;
    }
    return 0;
bad:
    memset(f, 0, sizeof *f);
    errno = EINVAL;
    return -1;
}

strand_t *strand_open(const char *path, const strand_faults_t *faults, unsigned flags)
{
    crc_init();
    if ((faults && !faults_valid(faults)) || (flags & ~STRAND_DISCARD_CORRUPT_TAIL)) {
        errno = EINVAL;
        return NULL;
    }
    strand_t *d = calloc(1, sizeof *d);
    if (!d || !(d->buf = malloc(MAX_FRAME)) || !(d->vbuf = malloc(MAX_FRAME))) {
        if (d) free(d->buf);
        free(d);
        errno = ENOMEM;
        return NULL;
    }
    if (faults) d->faults = *faults;
    d->prng = d->faults.seed;
    uint64_t size = 0;
    int r = 0;
    d->fd = open(path, O_RDWR | O_CREAT, 0644);
    if (d->fd < 0) r = -errno;
    if (!r) {
        /* One writer per image: a second process opening it gets EBUSY. */
        struct flock lk = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
        if (fcntl(d->fd, F_SETLK, &lk))
            r = (errno == EACCES || errno == EAGAIN) ? -EBUSY : -errno;
    }
    if (!r) r = open_superblock(d, path, &size);
    if (!r) r = find_last(d, size, flags);
    if (r) {
        if (d->fd >= 0) close(d->fd);
        free(d->buf); free(d->vbuf); free(d);
        errno = -r;
        return NULL;
    }
    d->append_at = round8(size);
    return d;
}

int strand_set_faults(strand_t *d, const strand_faults_t *faults)
{
    if (!faults_valid(faults)) { errno = EINVAL; return -1; }
    d->faults = *faults;
    d->prng = faults->seed;
    d->good_appends = d->attempts = d->sync_calls = 0;
    return 0;
}

static int in_window(uint64_t n, uint64_t at, uint64_t count)
{
    return at && n >= at && (count == 0 || n - at < count);
}

static ssize_t append_ok(strand_t *d, uint64_t off, uint64_t size)
{
    d->last_off = off;
    d->last_seq++;
    d->tail_end = d->append_at = off + size;
    d->good_appends++;
    d->stats.appends_ok++;
    return (ssize_t)off;
}

/* Encode the frame for `data` at offset off into out; returns its size. */
static uint64_t encode_frame(const strand_t *d, unsigned char *out, uint64_t off, const void *data,
                             size_t count)
{
    uint64_t size = round8(HDR_SIZE + count) + TRL_SIZE;
    memset(out, 0, (size_t)size);
    put32(out, FRAME_MAGIC);
    put32(out + 4, (uint32_t)count);
    put64(out + 8, d->last_seq + 1);
    put64(out + 16, d->last_off);
    put32(out + 24, salted_crc(d->salt, data, count));
    put32(out + 28, header_crc(d->salt, off, out));
    memcpy(out + HDR_SIZE, data, count);
    put32(out + size - TRL_SIZE, (uint32_t)size);
    put32(out + size - 4, TRAILER_MAGIC);
    return size;
}

/*
 * The host reported error err for the append of the frame in d->buf at off;
 * any prefix of it may have reached the file. Decide what happened by
 * reading the region back into d->vbuf (read_fails simulates a failing
 * read-back):
 *   - the region holds exactly the intended frame, byte for byte (header,
 *     sequence and back-link, payload, padding, trailer): the append took
 *     effect; report success, so no retry can duplicate it;
 *   - the region is incomplete (end of file) or holds bytes that do not
 *     verify as a frame: no block exists at off; definite failure, the
 *     append position skips the whole would-be frame, and err is returned;
 *   - the region holds a valid frame that is NOT the intended one, or the
 *     read-back fails: the outcome cannot be established; poison the device.
 * This establishes what a subsequent read of the file returns (visibility),
 * not what is on stable storage (durability).
 */
static ssize_t reconcile(strand_t *d, uint64_t off, uint64_t size, int err, int read_fails)
{
    int r = read_fails ? -EIO : pread_all(d, d->vbuf, (size_t)size, off);
    if (!r && !memcmp(d->vbuf, d->buf, (size_t)size)) {
        d->stats.reconciled++;
        return append_ok(d, off, size);
    }
    if (!r || r == -EINVAL) {
        frame_t f;
        int v = load_frame(d, off, off + size, &f, 1);
        if (v == -EINVAL || v == -EBADMSG) {
            d->append_at = off + size;
            d->stats.append_failures++;
            errno = -err;
            return -1;
        }
        /* v == 0: an unexpected valid frame; otherwise a read error. */
    }
    d->poisoned = 1;
    d->stats.append_failures++;
    errno = EIO;
    return -1;
}

ssize_t strand_append(strand_t *d, const void *data, size_t count)
{
    if (count < 1 || count > STRAND_MAX_BLOCK_SIZE) { errno = EINVAL; return -1; }
    if (d->poisoned) { errno = EROFS; return -1; }
    uint64_t off = d->append_at;
    if (off > (uint64_t)SSIZE_MAX - MAX_FRAME) { errno = EFBIG; return -1; }
    d->attempts++;
    d->stats.append_attempts++;
    unsigned char *b = d->buf;
    uint64_t size = encode_frame(d, b, off, data, count);

    int failpoint = in_window(d->attempts, d->faults.fail_at, d->faults.fail_count);
    int mode = failpoint ? d->faults.fail_mode : -1;
    if (mode == STRAND_FAIL_ENOSPC)          /* nothing written, host says ENOSPC */
        return reconcile(d, off, size, -ENOSPC, 0);
    if (mode == STRAND_FAIL_PARTIAL) {        /* a prefix landed, host says EIO */
        (void)pwrite_all(d->fd, b, 1 + (size_t)(prng_next(d) % (size - 1)), off);
        return reconcile(d, off, size, -EIO, 0);
    }
    if (mode == STRAND_FAIL_FOREIGN) {        /* a different valid frame landed */
        unsigned char *alt = malloc(count);
        if (!alt) { errno = ENOMEM; return -1; }
        memcpy(alt, data, count);
        alt[0] ^= 0xFF;
        encode_frame(d, d->vbuf, off, alt, count);
        free(alt);
        (void)pwrite_all(d->fd, d->vbuf, (size_t)size, off);
        return reconcile(d, off, size, -EIO, 0);
    }
    if (mode == STRAND_FAIL_LIE || mode == STRAND_FAIL_UNVERIFIABLE) {
        int r = pwrite_all(d->fd, b, (size_t)size, off);
        if (r) return reconcile(d, off, size, r, 0);
        return reconcile(d, off, size, -EIO, mode == STRAND_FAIL_UNVERIFIABLE);
    }
    if (mode == STRAND_FAIL_EIO || (d->faults.fault_rate > 0 && prng_unit(d) < d->faults.fault_rate)) {
        /* Simulated device-reported write fault: a torn prefix reaches the
         * media and the device itself reports the failure as definite (it
         * knows the frame is incomplete). Never a block; space is skipped. */
        size_t torn = 1 + (size_t)(prng_next(d) % (size - 1));
        (void)pwrite_all(d->fd, b, torn, off);
        d->append_at = round8(off + torn);
        d->stats.append_failures++;
        errno = EIO;
        return -1;
    }
    int crash = d->faults.crash_at && d->good_appends + 1 == d->faults.crash_at;
    if (crash && d->faults.crash_torn) {
        (void)pwrite_all(d->fd, b, (size_t)(size / 2), off);
        raise(SIGKILL);
    }
    int r = pwrite_all(d->fd, b, (size_t)size, off);
    if (r) return reconcile(d, off, size, r, 0); /* a real host write error */
    append_ok(d, off, size);
    if (crash) raise(SIGKILL);
    return (ssize_t)off;
}

int strand_poisoned(const strand_t *d) { return d->poisoned; }
uint64_t strand_discarded_tail(const strand_t *d) { return d->discarded; }
void strand_get_stats(const strand_t *d, strand_stats_t *out) { *out = d->stats; }

ssize_t strand_read(strand_t *d, uint64_t offset, void *buf, size_t bufsize)
{
    frame_t f;
    int r = load_frame(d, offset, d->tail_end, &f, 1);
    if (!r && bufsize < f.len) r = -ERANGE;
    if (r) { errno = -r; return -1; }
    memcpy(buf, d->buf + HDR_SIZE, f.len);
    return (ssize_t)f.len;
}

ssize_t strand_block_size(strand_t *d, uint64_t offset)
{
    frame_t f;
    int r = load_frame(d, offset, d->tail_end, &f, 1);
    if (r) { errno = -r; return -1; }
    return (ssize_t)f.len;
}

ssize_t strand_last(strand_t *d)
{
    if (!d->last_off) { errno = ENOENT; return -1; }
    return (ssize_t)d->last_off;
}

ssize_t strand_prev(strand_t *d, uint64_t offset)
{
    frame_t f;
    int r = load_frame(d, offset, d->tail_end, &f, 0);
    if (r) { errno = -r; return -1; }
    if (!f.prev) { errno = ENOENT; return -1; }
    return (ssize_t)f.prev;
}

int strand_sync(strand_t *d)
{
    d->sync_calls++;
    d->stats.syncs++;
    if (d->poisoned || in_window(d->sync_calls, d->faults.sync_fail_at, d->faults.sync_fail_count)) {
        errno = EIO;
        return -1;
    }
    return fsync(d->fd) ? -1 : 0;
}

int strand_close(strand_t *d)
{
    int r = d->poisoned ? EIO : (fsync(d->fd) ? errno : 0);
    if (close(d->fd) && !r) r = errno;
    free(d->buf);
    free(d->vbuf);
    free(d);
    if (r) { errno = r; return -1; }
    return 0;
}
