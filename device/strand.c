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
#define SCAN_WINDOW (256u * 1024u)
static const unsigned char SB_MAGIC[8] = {'S', 'T', 'R', 'N', 'D', 'I', 'M', 'G'};

struct strand {
    int fd;
    uint64_t salt;
    uint64_t last_off;   /* newest block, 0 if none */
    uint64_t last_seq;   /* its sequence number, 0 if none */
    uint64_t tail_end;   /* end of the newest block (SB_SIZE if none) */
    uint64_t append_at;  /* where the next frame is written */
    uint64_t prng;
    strand_faults_t faults;
    uint64_t good_appends;
    unsigned char *buf;  /* MAX_FRAME bytes of scratch space */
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

static int pread_all(int fd, void *buf, size_t n, uint64_t off)
{
    unsigned char *p = buf;
    while (n) {
        ssize_t r = pread(fd, p, n, (off_t)off);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return -errno;
        if (r == 0) return -EINVAL; /* past end of file: no block here */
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
 * the frame fails verification.
 */
static int load_frame(strand_t *d, uint64_t off, uint64_t limit, frame_t *f, int whole)
{
    if (off < SB_SIZE || off % ALIGN || off > limit || limit - off < MIN_FRAME) return -EINVAL;
    unsigned char *b = d->buf;
    int r = pread_all(d->fd, b, HDR_SIZE, off);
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
    if ((r = pread_all(d->fd, b + HDR_SIZE, (size_t)f->frame_size - HDR_SIZE, off + HDR_SIZE)))
        return r == -EINVAL ? -EBADMSG : r;
    const unsigned char *t = b + f->frame_size - TRL_SIZE;
    if (get32(t) != f->frame_size || get32(t + 4) != TRAILER_MAGIC) return -EBADMSG;
    if (salted_crc(d->salt, b + HDR_SIZE, f->len) != f->payload_crc) return -EBADMSG;
    return 0;
}

/* Self-consistency of a candidate newest frame. Discovery deliberately does
 * not read the predecessor: corruption of an older block must not make the
 * newest block undiscoverable. Copies of frames at other offsets are already
 * rejected by the offset-bound header checksum. */
static int chain_ok(const frame_t *f)
{
    return f->prev ? f->seq > 1 : f->seq == 1;
}

/*
 * Find the newest valid block by examining the bytes just before end. When
 * the image ends with a complete frame this costs one trailer read and one
 * frame read, regardless of how many blocks precede it. Otherwise the scan
 * steps back over trailing bytes that are not a valid frame.
 */
static int find_last(strand_t *d, uint64_t end)
{
    unsigned char *win = malloc(SCAN_WINDOW);
    if (!win) return -ENOMEM;
    uint64_t lo = 0, hi = 0;
    int r = 0;
    d->last_off = 0; d->last_seq = 0; d->tail_end = SB_SIZE;
    for (uint64_t e = end & ~(uint64_t)(ALIGN - 1); e >= SB_SIZE + MIN_FRAME; e -= ALIGN) {
        if (e - TRL_SIZE < lo || e > hi) {
            lo = e - SB_SIZE > SCAN_WINDOW ? e - SCAN_WINDOW : SB_SIZE;
            hi = e;
            if ((r = pread_all(d->fd, win, (size_t)(hi - lo), lo))) break;
        }
        const unsigned char *t = win + (e - TRL_SIZE - lo);
        uint64_t size = get32(t);
        if (get32(t + 4) != TRAILER_MAGIC || size % ALIGN || size < MIN_FRAME || size > MAX_FRAME ||
            size > e - SB_SIZE)
            continue;
        frame_t f;
        uint64_t off = e - size;
        if (load_frame(d, off, e, &f, 1) || f.frame_size != size || !chain_ok(&f)) continue;
        d->last_off = off; d->last_seq = f.seq; d->tail_end = e;
        break;
    }
    free(win);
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
        int r = n ? pread_all(d->fd, sb, n, 0) : 0;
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
    int r = pread_all(d->fd, sb, SB_SIZE, 0);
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

int strand_faults_from_env(strand_faults_t *f)
{
    memset(f, 0, sizeof *f);
    const char *v;
    char *end;
    if ((v = getenv("STRAND_FAULT_RATE")) && *v) {
        errno = 0;
        double rate = strtod(v, &end);
        if (errno || *end || !(rate >= 0 && rate <= 1)) { errno = EINVAL; return -1; }
        f->fault_rate = rate;
    }
    if ((v = getenv("STRAND_SEED")) && *v) {
        errno = 0;
        f->seed = strtoull(v, &end, 0);
        if (errno || *end) { errno = EINVAL; return -1; }
    }
    if ((v = getenv("STRAND_CRASH_AT")) && *v) {
        errno = 0;
        f->crash_at = strtoull(v, &end, 0);
        if (errno || *end) { errno = EINVAL; return -1; }
    }
    if ((v = getenv("STRAND_CRASH_MODE")) && *v) {
        if (!strcmp(v, "torn")) f->crash_torn = 1;
        else if (strcmp(v, "after")) { errno = EINVAL; return -1; }
    }
    return 0;
}

strand_t *strand_open(const char *path, const strand_faults_t *faults)
{
    crc_init();
    if (faults && !(faults->fault_rate >= 0 && faults->fault_rate <= 1)) { errno = EINVAL; return NULL; }
    strand_t *d = calloc(1, sizeof *d);
    if (!d || !(d->buf = malloc(MAX_FRAME))) { free(d); errno = ENOMEM; return NULL; }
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
    if (!r) r = find_last(d, size);
    if (r) {
        if (d->fd >= 0) close(d->fd);
        free(d->buf); free(d);
        errno = -r;
        return NULL;
    }
    d->append_at = round8(size);
    return d;
}

int strand_set_faults(strand_t *d, const strand_faults_t *faults)
{
    if (!(faults->fault_rate >= 0 && faults->fault_rate <= 1)) { errno = EINVAL; return -1; }
    d->faults = *faults;
    d->prng = faults->seed;
    d->good_appends = 0;
    return 0;
}

ssize_t strand_append(strand_t *d, const void *data, size_t count)
{
    if (count < 1 || count > STRAND_MAX_BLOCK_SIZE) { errno = EINVAL; return -1; }
    uint64_t off = d->append_at;
    uint64_t size = round8(HDR_SIZE + count) + TRL_SIZE;
    if (off > (uint64_t)SSIZE_MAX - size) { errno = EFBIG; return -1; }
    unsigned char *b = d->buf;
    memset(b, 0, (size_t)size);
    put32(b, FRAME_MAGIC);
    put32(b + 4, (uint32_t)count);
    put64(b + 8, d->last_seq + 1);
    put64(b + 16, d->last_off);
    put32(b + 24, salted_crc(d->salt, data, count));
    put32(b + 28, header_crc(d->salt, off, b));
    memcpy(b + HDR_SIZE, data, count);
    put32(b + size - TRL_SIZE, (uint32_t)size);
    put32(b + size - 4, TRAILER_MAGIC);

    if (d->faults.fault_rate > 0 && prng_unit(d) < d->faults.fault_rate) {
        /* Injected fault: a torn prefix reaches the media, then the append
         * reports EIO. The space is skipped, never reused. */
        size_t torn = 1 + (size_t)(prng_next(d) % (size - 1));
        (void)pwrite_all(d->fd, b, torn, off);
        d->append_at = round8(off + torn);
        errno = EIO;
        return -1;
    }
    int crash = d->faults.crash_at && d->good_appends + 1 == d->faults.crash_at;
    if (crash && d->faults.crash_torn) {
        (void)pwrite_all(d->fd, b, (size_t)(size / 2), off);
        raise(SIGKILL);
    }
    int r = pwrite_all(d->fd, b, (size_t)size, off);
    if (r) {
        /* Some prefix may have been written. Skip past the whole frame so a
         * retry never lands inside it. */
        d->append_at = off + size;
        errno = -r;
        return -1;
    }
    d->last_off = off;
    d->last_seq++;
    d->tail_end = d->append_at = off + size;
    d->good_appends++;
    if (crash) raise(SIGKILL);
    return (ssize_t)off;
}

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
    return fsync(d->fd) ? -1 : 0;
}

int strand_close(strand_t *d)
{
    int r = fsync(d->fd) ? errno : 0;
    if (close(d->fd) && !r) r = errno;
    free(d->buf);
    free(d);
    if (r) { errno = r; return -1; }
    return 0;
}
