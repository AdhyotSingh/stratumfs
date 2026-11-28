/*
 * format.h - the persistent StratumFS block and snapshot encoding.
 *
 * Every persisted integer is an explicit, fixed-width, little-endian
 * field at a documented byte offset (docs/format.md); nothing is copied
 * from or to a C structure, and no alignment of the source buffer is
 * assumed. All encoding and decoding of the file-system format lives here.
 *
 * Filesystem format version 1. The block magic is the 8 bytes "STRATFS"
 * followed by the version as one ASCII digit, so a block of an unknown
 * StratumFS version is distinguished from a foreign or corrupt one. This
 * version is independent of the strand device format (docs/device.md).
 */
#ifndef STRATUMFS_FORMAT_H
#define STRATUMFS_FORMAT_H

#include "fs.h"

#define FMT_VERSION 1
#define FMT_MAGIC_PREFIX "STRATFS"         /* 7 bytes; byte 7 is the version */

/* Fixed-size record sizes and the persisted file-type values (the
 * traditional Unix values, independent of the host's macros). */
#define FMT_PREFIX_SIZE 16                 /* nextino, node count */
#define FMT_NODE_SIZE 80                   /* fixed part of a node record */
#define FMT_EXTENT_SIZE 16                 /* chunk index, DATA offset */
#define FMT_S_IFMT  UINT64_C(0170000)
#define FMT_S_IFDIR UINT64_C(0040000)
#define FMT_S_IFREG UINT64_C(0100000)
#define FMT_MODE_MAX (FMT_S_IFMT | 07777)
#define FMT_NSEC_MAX 999999999u

/* Spelled out byte by byte: defined for any alignment and host byte order,
 * and compilers merge each into a single 8-byte load or store on
 * little-endian targets. */
static inline void fmt_put64(unsigned char *p, uint64_t v)
{
    p[0] = (unsigned char)v;         p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
    p[4] = (unsigned char)(v >> 32); p[5] = (unsigned char)(v >> 40);
    p[6] = (unsigned char)(v >> 48); p[7] = (unsigned char)(v >> 56);
}
static inline uint64_t fmt_get64(const unsigned char *p)
{
    return (uint64_t)p[0] | (uint64_t)p[1] << 8 | (uint64_t)p[2] << 16 | (uint64_t)p[3] << 24 |
           (uint64_t)p[4] << 32 | (uint64_t)p[5] << 40 | (uint64_t)p[6] << 48 | (uint64_t)p[7] << 56;
}

/* Block header (HEADER_SIZE bytes at offset 0 of every block). */
void fmt_encode_header(unsigned char *out, const Header *h);
/* 0, -EIO (not a StratumFS block: wrong magic), or -ENOTSUP (a StratumFS
 * block of another format version; *version is set to its version byte). */
int fmt_decode_header(const unsigned char *in, Header *h, unsigned char *version);

/* Encode every linked node of s as a snapshot stream into a new buffer
 * (*out, *size; the caller frees it). -EINVAL if the state holds a value
 * the decoder would reject (so a published snapshot always loads),
 * -EFBIG, -ENOMEM. */
int fmt_encode_snapshot(const State *s, unsigned char **out, size_t *size);
/* Decode a snapshot stream into *out (field checks only; see
 * snapshot_decode for semantic validation). 0, -EIO for malformed input,
 * -ENOMEM. On failure *out is empty. */
int fmt_decode_snapshot(const unsigned char *p, size_t size, State *out);

#endif
