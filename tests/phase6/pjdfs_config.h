/* pjdfs_config.h - config.h for pjdfstest on Fastix (replaces its autoconf step). */
#ifndef FASTIX_PJDFS_CONFIG_H
#define FASTIX_PJDFS_CONFIG_H

#define HAVE_SYS_SYSMACROS_H     1
#define HAVE_LCHOWN              1
#define HAVE_LSTAT               1
#define HAVE_FTRUNCATE           1
#define HAVE_TRUNCATE            1
#define HAVE_UTIMENSAT           1
#define HAVE_SYMLINK             1
#define HAVE_LINK                1
#define HAVE_UNLINK              1
#define HAVE_RENAME              1
#define HAVE_MKDIR               1
#define HAVE_RMDIR               1
#define HAVE_CHMOD               1
#define HAVE_CHOWN               1
#define HAVE_OPENAT              1
#define HAVE_UNLINKAT            1
#define HAVE_MKDIRAT             1
#define HAVE_LINKAT              1
#define HAVE_SYMLINKAT           1
#define HAVE_RENAMEAT            1
#define HAVE_FCHMODAT            1
#define HAVE_FCHOWNAT            1
#define HAVE_STAT_ST_CTIM        1
#define HAVE_STAT_ST_MTIM        1
#define HAVE_STAT_ST_ATIM        1
#define HAVE_STRUCT_STAT_ST_CTIM 1

#endif
