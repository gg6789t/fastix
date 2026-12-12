/* devfs_nodes.h - device names, types and major/minor numbers for devfs.c. */
#ifndef VFSD_DEVFS_NODES_H
#define VFSD_DEVFS_NODES_H
#include <fastix/fs_abi.h>
#include <fastix/tty_proto.h>

enum dev_kind {
    DEV_ROOT = 0,
    DEV_NULL,
    DEV_ZERO,
    DEV_FULL,
    DEV_RANDOM,
    DEV_URANDOM,
    DEV_CONSOLE,
    DEV_TTY,
    DEV_PTMX,
    DEV_VDA,
    DEV_PTS,
    DEV_SHM,
    DEV_TTY1,
    DEV_TTY2,
    DEV_TTY3,
    DEV_TTY4,
    DEV_TTY5,
    DEV_TTY6,
    DEV_COUNT,
    DEV_PTS_SLAVE
};

_Static_assert(DEV_TTY6 - DEV_TTY1 + 1 == FASTIX_VT_COUNT, "VT names");

struct dev_spec {
    const char *name;
    size_t name_len;
    uint32_t mode;
    uint32_t maj, min;
    uint8_t dtype;
};

/* clang-format off */ /* hand-aligned table */
static const struct dev_spec dev_specs[DEV_COUNT] = {
    [DEV_ROOT]    = { "",        0, FASTIX_S_IFDIR | 0755u,   0, 0, FASTIX_DT_DIR },
    [DEV_NULL]    = { "null",    4, FASTIX_S_IFCHR | 0666u,   1, 3, FASTIX_DT_CHR },
    [DEV_ZERO]    = { "zero",    4, FASTIX_S_IFCHR | 0666u,   1, 5, FASTIX_DT_CHR },
    [DEV_FULL]    = { "full",    4, FASTIX_S_IFCHR | 0666u,   1, 7, FASTIX_DT_CHR },
    [DEV_RANDOM]  = { "random",  6, FASTIX_S_IFCHR | 0666u,   1, 8, FASTIX_DT_CHR },
    [DEV_URANDOM] = { "urandom", 7, FASTIX_S_IFCHR | 0666u,   1, 9, FASTIX_DT_CHR },
    [DEV_CONSOLE] = { "console", 7, FASTIX_S_IFCHR | 0620u,   5, 1, FASTIX_DT_CHR },
    [DEV_TTY]     = { "tty",     3, FASTIX_S_IFCHR | 0666u,   5, 0, FASTIX_DT_CHR },
    [DEV_PTMX]    = { "ptmx",    4, FASTIX_S_IFCHR | 0666u,   5, 2, FASTIX_DT_CHR },
    [DEV_VDA]     = { "vda",     3, FASTIX_S_IFBLK | 0660u, 254, 0, FASTIX_DT_BLK },
    [DEV_PTS]     = { "pts",     3, FASTIX_S_IFDIR | 0755u,   0, 0, FASTIX_DT_DIR },
    [DEV_TTY1]    = { "tty1",    4, 0,                        0, 0, FASTIX_DT_CHR },
    [DEV_TTY2]    = { "tty2",    4, FASTIX_S_IFCHR | 0620u,   4, 2, FASTIX_DT_CHR },
    [DEV_TTY3]    = { "tty3",    4, FASTIX_S_IFCHR | 0620u,   4, 3, FASTIX_DT_CHR },
    [DEV_TTY4]    = { "tty4",    4, FASTIX_S_IFCHR | 0620u,   4, 4, FASTIX_DT_CHR },
    [DEV_TTY5]    = { "tty5",    4, FASTIX_S_IFCHR | 0620u,   4, 5, FASTIX_DT_CHR },
    [DEV_TTY6]    = { "tty6",    4, FASTIX_S_IFCHR | 0620u,   4, 6, FASTIX_DT_CHR },
    [DEV_SHM]     = { "shm",     3, FASTIX_S_IFDIR | 01777u,  0, 0, FASTIX_DT_DIR },
};

static const char *const pts_names[FASTIX_MAX_PTYS] = {
    "0",  "1",  "2",  "3",  "4",  "5",  "6",  "7",  "8",  "9",  "10", "11", "12", "13", "14", "15",
    "16", "17", "18", "19", "20", "21", "22", "23", "24", "25", "26", "27", "28", "29", "30", "31",
};
/* clang-format on */

#endif
