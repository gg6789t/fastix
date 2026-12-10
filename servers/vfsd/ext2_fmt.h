/*
 * ext2_fmt.h - the ext2 on-disk format: byte offsets of the fields Fastix uses, flags and
 * little-endian load/store helpers. Fields are read from raw bytes, never through packed
 * structs, so a corrupted or unaligned disk image cannot cause unaligned or wild accesses.
 */
#ifndef VFSD_EXT2_FMT_H
#define VFSD_EXT2_FMT_H

#include <stdint.h>

#define EXT2_SUPER_OFF     1024u /* bytes from the start of the disk */
#define EXT2_SUPER_SIZE    1024u
#define EXT2_MAGIC         0xEF53u
#define EXT2_ROOT_INO      2u
#define EXT2_GOOD_OLD_INO  11u /* first normal inode of revision 0 */
#define EXT2_OLD_INODE_SZ  128u
#define EXT2_NDIR          12u /* direct block pointers in an inode */
#define EXT2_IND           12u /* i_block[] slot of the single indirect block */
#define EXT2_DIND          13u
#define EXT2_TIND          14u
#define EXT2_NBLOCKS       15u
#define EXT2_FAST_LINK_MAX 60u /* symlink targets shorter than this live in i_block[] */
#define EXT2_GD_SIZE       32u
#define EXT2_MIN_LOG_BS    10u /* 1 KB */
#define EXT2_MAX_LOG_BS    12u /* 4 KB: one block never spans two cache pages */

/* Superblock field offsets. */
#define SB_INODES_COUNT  0u
#define SB_BLOCKS_COUNT  4u
#define SB_FREE_BLOCKS   12u
#define SB_FREE_INODES   16u
#define SB_FIRST_DATA    20u
#define SB_LOG_BS        24u
#define SB_BPG           32u
#define SB_IPG           40u
#define SB_MTIME         44u
#define SB_WTIME         48u
#define SB_MNT_COUNT     52u
#define SB_MAGIC         56u
#define SB_STATE         58u
#define SB_REV           76u
#define SB_FIRST_INO     84u
#define SB_INODE_SIZE    88u
#define SB_FEAT_COMPAT   92u
#define SB_FEAT_INCOMPAT 96u
#define SB_FEAT_RO       100u

#define EXT2_STATE_VALID 1u /* cleanly unmounted */

#define EXT2_INCOMPAT_FILETYPE 0x0002u /* directory entries carry the file type */
#define EXT2_RO_SPARSE_SUPER   0x0001u
#define EXT2_RO_LARGE_FILE     0x0002u
#define EXT2_INCOMPAT_OK       EXT2_INCOMPAT_FILETYPE
#define EXT2_RO_OK             (EXT2_RO_SPARSE_SUPER | EXT2_RO_LARGE_FILE)

/* Group descriptor field offsets. */
#define GD_BLOCK_BITMAP 0u
#define GD_INODE_BITMAP 4u
#define GD_INODE_TABLE  8u
#define GD_FREE_BLOCKS  12u
#define GD_FREE_INODES  14u
#define GD_USED_DIRS    16u

/* Inode field offsets. */
#define I_MODE       0u
#define I_UID        2u
#define I_SIZE       4u
#define I_ATIME      8u
#define I_CTIME      12u
#define I_MTIME      16u
#define I_DTIME      20u
#define I_GID        24u
#define I_LINKS      26u
#define I_BLOCKS     28u /* in 512-byte units */
#define I_FLAGS      32u
#define I_BLOCK      40u
#define I_GENERATION 100u
#define I_FILE_ACL   104u
#define I_SIZE_HIGH  108u
#define I_UID_HIGH   120u
#define I_GID_HIGH   122u

#define EXT2_S_IFSOCK 0140000u /* sockets: no Fastix constant, but valid on disk */
#define EXT2_LINK_MAX 65000u   /* most links (and subdirectories) an inode may have */

#define EXT2_INDEX_FL 0x1000u /* hashed directory: cleared when Fastix changes the directory */

/* Extended-attribute block header. */
#define XATTR_MAGIC    0xEA020000u
#define XATTR_REFCOUNT 4u

/* Directory entry header: inode u32, rec_len u16, name_len u8, file_type u8, then the name. */
#define DE_INODE    0u
#define DE_REC_LEN  4u
#define DE_NAME_LEN 6u
#define DE_TYPE     7u
#define DE_HDR      8u

#define EXT2_FT_UNKNOWN 0u
#define EXT2_FT_REG     1u
#define EXT2_FT_DIR     2u
#define EXT2_FT_CHR     3u
#define EXT2_FT_BLK     4u
#define EXT2_FT_FIFO    5u
#define EXT2_FT_SOCK    6u
#define EXT2_FT_LNK     7u

static inline uint16_t ld16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static inline uint32_t ld32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void st16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static inline void st32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* Smallest record that holds a name of `len` bytes (records are 4-byte aligned). */
static inline uint32_t de_need(uint32_t len)
{
    return (DE_HDR + len + 3u) & ~3u;
}

#endif /* VFSD_EXT2_FMT_H */
