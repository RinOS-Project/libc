/*
 * RinOS libc - shared file open flags
 */

#ifndef _FCNTL_FLAGS_H
#define _FCNTL_FLAGS_H

#include "features.h"

#ifndef O_RDONLY
#define O_RDONLY    0x0001
#endif
#ifndef O_WRONLY
#define O_WRONLY    0x0002
#endif
#ifndef O_RDWR
#define O_RDWR      0x0003
#endif
#ifndef O_ACCMODE
#define O_ACCMODE   0x0003
#endif

#ifndef O_CREAT
#define O_CREAT     0x0004
#endif
#ifndef O_EXCL
#define O_EXCL      0x0008
#endif
#ifndef O_TRUNC
#define O_TRUNC     0x0010
#endif
#ifndef O_APPEND
#define O_APPEND    0x0020
#endif

#ifndef O_NONBLOCK
#define O_NONBLOCK  0x0040
#endif
#ifndef O_NDELAY
#define O_NDELAY    O_NONBLOCK
#endif
#ifndef O_SYNC
#define O_SYNC      0x0080
#endif
#ifndef O_ASYNC
#define O_ASYNC     0x40000
#endif
#ifndef O_DSYNC
#define O_DSYNC     O_SYNC
#endif
#ifndef O_RSYNC
#define O_RSYNC     O_SYNC
#endif

#ifndef O_NOCTTY
#define O_NOCTTY    0x0100
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC   0x0200
#endif
#define __RIN_O_CLOFORK 0x20000
#if defined(__RIN_FEATURES_POSIX_2024) || \
    defined(__RIN_FEATURES_GNU) || defined(__RIN_FEATURES_DEFAULT)
#ifndef O_CLOFORK
#define O_CLOFORK   __RIN_O_CLOFORK
#endif
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0x0400
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW  0x0800
#endif

#ifndef O_LARGEFILE
#define O_LARGEFILE 0x1000
#endif
#ifndef O_PATH
#define O_PATH      0x2000
#endif
#ifndef O_TMPFILE
#define O_TMPFILE   0x4000
#endif
#ifndef O_DIRECT
#define O_DIRECT    0x8000
#endif

#ifndef O_CREATE
#define O_CREATE    O_CREAT
#endif

/* Path-relative and rename flags shared by the fcntl and stdio owners. */
#ifndef AT_FDCWD
#define AT_FDCWD            (-100) /* カレントディレクトリ */
#endif
#ifndef AT_SYMLINK_NOFOLLOW
#define AT_SYMLINK_NOFOLLOW 0x100  /* シンボリックリンクを辿らない */
#endif
#ifndef AT_REMOVEDIR
#define AT_REMOVEDIR        0x200  /* ディレクトリを削除 */
#endif
#ifndef AT_SYMLINK_FOLLOW
#define AT_SYMLINK_FOLLOW   0x400  /* シンボリックリンクを辿る */
#endif
#ifndef AT_NO_AUTOMOUNT
#define AT_NO_AUTOMOUNT     0x800  /* 自動マウントしない */
#endif
#ifndef AT_EMPTY_PATH
#define AT_EMPTY_PATH       0x1000 /* 空パスを許可 */
#endif
#ifndef AT_STATX_SYNC_TYPE
#define AT_STATX_SYNC_TYPE  0x6000
#endif
#ifndef AT_STATX_FORCE_SYNC
#define AT_STATX_FORCE_SYNC 0x2000
#endif
#ifndef AT_STATX_DONT_SYNC
#define AT_STATX_DONT_SYNC  0x4000
#endif
#ifndef AT_EACCESS
#define AT_EACCESS          0x200  /* 実効IDでアクセスチェック */
#endif
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE  (1u << 0)
#endif
#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE   (1u << 1)
#endif
#ifndef RENAME_WHITEOUT
#define RENAME_WHITEOUT   (1u << 2)
#endif
#ifndef RIN_PATH_AT_RENAME_IF_NEWER
#define RIN_PATH_AT_RENAME_IF_NEWER 0x0010u
#endif

#endif /* _FCNTL_FLAGS_H */
