/*
 * fastix/fs_abi.h - user-visible file system ABI: open/at flags, file modes, struct stat,
 * directory entries. Values and layouts match Linux/musl AArch64 (musl 1.2.5), so libc
 * passes them through unchanged.
 */
#ifndef FASTIX_FS_ABI_H
#define FASTIX_FS_ABI_H

#include <stdint.h>

#include <fastix/pipe_abi.h> /* FASTIX_O_NONBLOCK, FASTIX_O_CLOEXEC, F_* */
#include <fastix/time_abi.h>

/* open flags (AArch64 octal values) */
#define FASTIX_O_RDONLY    0x0000u
#define FASTIX_O_WRONLY    0x0001u
#define FASTIX_O_RDWR      0x0002u
#define FASTIX_O_ACCMODE   0x0003u
#define FASTIX_O_CREAT     0x0040u  /* 0100 */
#define FASTIX_O_EXCL      0x0080u  /* 0200 */
#define FASTIX_O_NOCTTY    0x0100u  /* 0400 */
#define FASTIX_O_TRUNC     0x0200u  /* 01000 */
#define FASTIX_O_APPEND    0x0400u  /* 02000 */
#define FASTIX_O_DIRECTORY 0x4000u  /* 040000 */
#define FASTIX_O_NOFOLLOW  0x8000u  /* 0100000 */
#define FASTIX_O_LARGEFILE 0x20000u /* 0400000, accepted and ignored (64-bit offsets) */

/* *at() */
#define FASTIX_AT_FDCWD            (-100)
#define FASTIX_AT_SYMLINK_NOFOLLOW 0x100u
#define FASTIX_AT_REMOVEDIR        0x200u
#define FASTIX_AT_EACCESS          0x200u
#define FASTIX_AT_SYMLINK_FOLLOW   0x400u
#define FASTIX_AT_EMPTY_PATH       0x1000u

/* access() modes */
#define FASTIX_F_OK 0u
#define FASTIX_X_OK 1u
#define FASTIX_W_OK 2u
#define FASTIX_R_OK 4u

/* lseek whence */
#define FASTIX_SEEK_SET 0
#define FASTIX_SEEK_CUR 1
#define FASTIX_SEEK_END 2

/* renameat2 flags */
#define FASTIX_RENAME_NOREPLACE 1u

/* File type and permission bits (st_mode) */
#define FASTIX_S_IFMT    0170000u
#define FASTIX_S_IFIFO   0010000u
#define FASTIX_S_IFCHR   0020000u
#define FASTIX_S_IFDIR   0040000u
#define FASTIX_S_IFBLK   0060000u
#define FASTIX_S_IFREG   0100000u
#define FASTIX_S_IFLNK   0120000u
#define FASTIX_S_IFSOCK  0140000u
#define FASTIX_S_ISUID   04000u
#define FASTIX_S_ISGID   02000u
#define FASTIX_S_ISVTX   01000u
#define FASTIX_S_IALLUGO 07777u /* all permission + set-id + sticky bits */

/* getdents64 d_type */
#define FASTIX_DT_UNKNOWN 0
#define FASTIX_DT_FIFO    1
#define FASTIX_DT_CHR     2
#define FASTIX_DT_DIR     4
#define FASTIX_DT_BLK     6
#define FASTIX_DT_REG     8
#define FASTIX_DT_LNK     10
#define FASTIX_DT_SOCK    12

static inline uint8_t fastix_mode_to_dt(uint32_t mode)
{
    switch (mode & FASTIX_S_IFMT) {
    case FASTIX_S_IFIFO:
        return FASTIX_DT_FIFO;
    case FASTIX_S_IFCHR:
        return FASTIX_DT_CHR;
    case FASTIX_S_IFDIR:
        return FASTIX_DT_DIR;
    case FASTIX_S_IFBLK:
        return FASTIX_DT_BLK;
    case FASTIX_S_IFREG:
        return FASTIX_DT_REG;
    case FASTIX_S_IFLNK:
        return FASTIX_DT_LNK;
    case FASTIX_S_IFSOCK:
        return FASTIX_DT_SOCK;
    default:
        return FASTIX_DT_UNKNOWN;
    }
}

static inline uint64_t fastix_makedev(uint32_t maj, uint32_t min)
{
    return (((uint64_t)(maj & 0xFFFu) << 8) | (uint64_t)(min & 0xFFu)) |
           (((uint64_t)(maj & ~0xFFFu) << 32) | ((uint64_t)(min & ~0xFFu) << 12));
}

static inline uint32_t fastix_major(uint64_t dev)
{
    return (uint32_t)(((dev >> 8) & 0xFFFu) | ((dev >> 32) & ~0xFFFu));
}

static inline uint32_t fastix_minor(uint64_t dev)
{
    return (uint32_t)((dev & 0xFFu) | ((dev >> 12) & ~0xFFu));
}

struct fastix_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t pad1;
    int64_t st_size;
    int32_t st_blksize;
    int32_t pad2;
    int64_t st_blocks; /* 512-byte units */
    struct fastix_timespec st_atim;
    struct fastix_timespec st_mtim;
    struct fastix_timespec st_ctim;
    uint32_t unused[2];
};
_Static_assert(sizeof(struct fastix_stat) == 128, "struct stat must match musl AArch64");

/* struct flock for fcntl(F_GETLK/F_SETLK/F_SETLKW), matching musl AArch64. */
struct fastix_flock {
    int16_t l_type;
    int16_t l_whence;
    int32_t _pad0;
    int64_t l_start;
    int64_t l_len;
    int32_t l_pid;
    int32_t _pad1;
};
_Static_assert(sizeof(struct fastix_flock) == 32, "struct flock must match musl AArch64");

/* struct linux_dirent64 header; the NUL-terminated name follows, records 8-byte aligned. */
struct fastix_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    uint8_t d_type;
    char d_name[];
};

/* utimensat() sentinel tv_nsec values (match musl <sys/stat.h>). */
#define FASTIX_UTIME_NOW  0x3FFFFFFFL
#define FASTIX_UTIME_OMIT 0x3FFFFFFEL

/* ioctl() request numbers (match musl AArch64 <sys/ioctl.h>). */
#define FASTIX_TCGETS     0x5401u
#define FASTIX_TIOCGWINSZ 0x5413u
#define FASTIX_FIONREAD   0x541Bu
#define FASTIX_FIONBIO    0x5421u
#define FASTIX_FIONCLEX   0x5450u
#define FASTIX_FIOCLEX    0x5451u

/* Two additional slots for the boot program trees preserve runtime mount capacity. */
#define VFS_MAX_MOUNTS   (16u + 2u)
#define FASTIX_ST_RDONLY 1u

/* statfs() filesystem magic numbers (match Linux). */
#define FASTIX_TMPFS_MAGIC      0x01021994ULL
#define FASTIX_DEVFS_MAGIC      0x00001373ULL
#define FASTIX_EXT2_SUPER_MAGIC 0x0000EF53ULL
#define FASTIX_PROC_SUPER_MAGIC 0x00009FA0ULL
#define FASTIX_PIPEFS_MAGIC     0x50495045ULL
#define FASTIX_SOCKFS_MAGIC     0x534F434BULL

/* Matches musl/Linux AArch64 struct statfs (120 bytes). */
struct fastix_statfs {
    uint64_t f_type;
    uint64_t f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    int32_t f_fsid[2];
    uint64_t f_namelen;
    uint64_t f_frsize;
    uint64_t f_flags;
    uint64_t f_spare[4];
};
_Static_assert(sizeof(struct fastix_statfs) == 120, "struct statfs must match musl AArch64");

#endif /* FASTIX_FS_ABI_H */
