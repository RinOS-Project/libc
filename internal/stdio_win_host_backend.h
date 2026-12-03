/* SPDX-License-Identifier: MIT */
/* Hosted Windows fd backend for the shared stdio implementation.
 *
 * The RinOS stdio logic (buffering, orientation, wide conversion, flush and
 * error semantics) is kept.  Only its descriptor syscalls are routed to the
 * host C runtime's native file provider on a hosted Windows build, because
 * the RinOS syscall numbers and register convention are not a Windows host
 * ABI.  Freestanding, kernel and non-Windows builds do not get these
 * definitions and keep their existing backends.
 *
 * Errors follow the RinOS syscall convention: a negative errno, with the
 * host errno translated to the RinOS numbering. */

#ifndef RIN_INTERNAL_STDIO_WIN_HOST_BACKEND_H
#define RIN_INTERNAL_STDIO_WIN_HOST_BACKEND_H

#if defined(_WIN32) && defined(__STDC_HOSTED__) && __STDC_HOSTED__ && \
    (!defined(RIN_FREESTANDING) || !(RIN_FREESTANDING)) && \
    !defined(RIN_KERNEL)

#include <stdint.h>

#include "../errno.h"
#include "../fcntl_flags.h"
#include "../sys/syscall.h"

/* Marks that this translation unit's fd syscalls are host-routed, so other
 * frontends (unistd.h) can bind their own macros to the same providers. */
#define _RIN_STDIO_WIN_HOST_BACKEND_ACTIVE 1

/* Host C runtime entry points (MSVCRT), bound by symbol name.  The host
 * headers are not included here: they define conflicting SYS_*, O_* and
 * stdio names, and the RinOS stdio layer provides its own rename(). */
int _rin_host_read(int fd, void* buffer, unsigned int count)
    __asm__("_read");
int _rin_host_write(int fd, const void* buffer, unsigned int count)
    __asm__("_write");
int _rin_host_open(const char* path, int oflag, ...) __asm__("_open");
int _rin_host_close(int fd) __asm__("_close");
long long _rin_host_lseeki64(int fd, long long offset, int origin)
    __asm__("_lseeki64");
int _rin_host_unlink(const char* path) __asm__("_unlink");
int _rin_host_rmdir(const char* path) __asm__("_rmdir");
int _rin_host_rename(const char* oldpath, const char* newpath)
    __asm__("rename");
int _rin_host_getpid(void) __asm__("_getpid");
__declspec(dllimport) int* _rin_host_errno(void) __asm__("_errno");

/* MSVCRT open flags. */
#define _RIN_STDIO_WIN_O_RDONLY  0x0000
#define _RIN_STDIO_WIN_O_WRONLY  0x0001
#define _RIN_STDIO_WIN_O_RDWR    0x0002
#define _RIN_STDIO_WIN_O_APPEND  0x0008
#define _RIN_STDIO_WIN_O_CREAT   0x0100
#define _RIN_STDIO_WIN_O_TRUNC   0x0200
#define _RIN_STDIO_WIN_O_EXCL    0x0400
#define _RIN_STDIO_WIN_O_BINARY  0x8000
#define _RIN_STDIO_WIN_S_IREAD   0x0100
#define _RIN_STDIO_WIN_S_IWRITE  0x0080

/* Map a host errno onto the RinOS errno numbering.  Values outside the
 * set the stdio path can produce collapse to EIO. */
static inline int _rin_stdio_win_errno(int host_error)
{
    switch (host_error) {
        case 1:  return EPERM;
        case 2:  return ENOENT;
        case 5:  return EIO;
        case 9:  return EBADF;
        case 12: return ENOMEM;
        case 13: return EACCES;
        case 17: return EEXIST;
        case 22: return EINVAL;
        case 24: return EMFILE;
        case 28: return ENOSPC;
        case 40: return ENOSYS;  /* MSVCRT ENOSYS */
        default: return EIO;
    }
}

static inline intptr_t _rin_stdio_win_result_int(int value)
{
    if (value < 0)
        return -(intptr_t)_rin_stdio_win_errno(*_rin_host_errno());
    return (intptr_t)value;
}

/* Translate RinOS open flags into MSVCRT _open flags.  Files are always
 * opened binary: stdio text handling is owned by the RinOS layer. */
static inline int _rin_stdio_win_open_flags(unsigned int flags)
{
    int oflag;
    switch (flags & O_ACCMODE) {
        case O_WRONLY: oflag = _RIN_STDIO_WIN_O_WRONLY; break;
        case O_RDWR:   oflag = _RIN_STDIO_WIN_O_RDWR; break;
        default:       oflag = _RIN_STDIO_WIN_O_RDONLY; break;
    }
    if (flags & O_CREAT)  oflag |= _RIN_STDIO_WIN_O_CREAT;
    if (flags & O_EXCL)   oflag |= _RIN_STDIO_WIN_O_EXCL;
    if (flags & O_TRUNC)  oflag |= _RIN_STDIO_WIN_O_TRUNC;
    if (flags & O_APPEND) oflag |= _RIN_STDIO_WIN_O_APPEND;
    return oflag | _RIN_STDIO_WIN_O_BINARY;
}

/* MSVCRT has no descriptor status query, so the open flags issued through
 * this adapter are recorded per descriptor.  F_GETFL answers from the record;
 * a descriptor that was not opened here reports EBADF rather than a guessed
 * mode, so fdopen() stays fail-closed for foreign descriptors. */
#ifndef F_GETFL
#define F_GETFL 3 /* RinOS value; see fcntl.h */
#endif
#define _RIN_STDIO_WIN_FD_TABLE_SIZE 1024
#define SEEK_END_HOST 2 /* MSVCRT SEEK_END */
#ifndef F_SETFL
#define F_SETFL 4 /* RinOS value; see fcntl.h */
#endif
/* The tracked marker lives above every open-flag bit, so it cannot clash with
 * an access mode or O_APPEND. */
#define _RIN_STDIO_WIN_FD_TRACKED 0x80000000u
static unsigned int _rin_stdio_win_fd_flags[_RIN_STDIO_WIN_FD_TABLE_SIZE];

static inline void _rin_stdio_win_fd_record(int fd, unsigned int flags)
{
    if (fd >= 0 && fd < _RIN_STDIO_WIN_FD_TABLE_SIZE)
        _rin_stdio_win_fd_flags[fd] = flags | _RIN_STDIO_WIN_FD_TRACKED;
}

static inline void _rin_stdio_win_fd_forget(int fd)
{
    if (fd >= 0 && fd < _RIN_STDIO_WIN_FD_TABLE_SIZE)
        _rin_stdio_win_fd_flags[fd] = 0u;
}

static inline intptr_t _rin_stdio_win_fd_status(int fd)
{
    if (fd < 0 || fd >= _RIN_STDIO_WIN_FD_TABLE_SIZE ||
        (_rin_stdio_win_fd_flags[fd] & _RIN_STDIO_WIN_FD_TRACKED) == 0u)
        return -(intptr_t)EBADF;
    return (intptr_t)(_rin_stdio_win_fd_flags[fd] & ~_RIN_STDIO_WIN_FD_TRACKED);
}

/* Only O_APPEND can change on an existing descriptor.  Descriptors that were
 * not opened through this adapter stay fail-closed (EBADF), like F_GETFL. */
static inline int _rin_stdio_win_fd_append(int fd)
{
    if (fd < 0 || fd >= _RIN_STDIO_WIN_FD_TABLE_SIZE) return 0;
    return (_rin_stdio_win_fd_flags[fd] & _RIN_STDIO_WIN_FD_TRACKED) != 0u &&
           (_rin_stdio_win_fd_flags[fd] & O_APPEND) != 0u;
}

static inline intptr_t _rin_stdio_win_fd_set_append(int fd, unsigned int arg)
{
    unsigned int flags;
    if (fd < 0 || fd >= _RIN_STDIO_WIN_FD_TABLE_SIZE ||
        (_rin_stdio_win_fd_flags[fd] & _RIN_STDIO_WIN_FD_TRACKED) == 0u)
        return -(intptr_t)EBADF;
    flags = _rin_stdio_win_fd_flags[fd] & ~(unsigned int)O_APPEND;
    flags |= arg & (unsigned int)O_APPEND;
    _rin_stdio_win_fd_flags[fd] = flags | _RIN_STDIO_WIN_FD_TRACKED;
    return 0;
}

static inline intptr_t _rin_stdio_win_syscall0(uintptr_t number)
{
    if (number == (uintptr_t)SYS_GETPID)
        return _rin_stdio_win_result_int(_rin_host_getpid());
    return -(intptr_t)ENOSYS;
}

static inline intptr_t _rin_stdio_win_syscall1(uintptr_t number,
                                               uintptr_t a1)
{
    switch (number) {
        case SYS_CLOSE: {
            int result = _rin_host_close((int)a1);
            if (result == 0) _rin_stdio_win_fd_forget((int)a1);
            return _rin_stdio_win_result_int(result);
        }
        case SYS_UNLINK:
            return _rin_stdio_win_result_int(
                _rin_host_unlink((const char*)a1));
        case SYS_RMDIR:
            return _rin_stdio_win_result_int(
                _rin_host_rmdir((const char*)a1));
        default:
            return -(intptr_t)ENOSYS;
    }
}

static inline intptr_t _rin_stdio_win_syscall2(uintptr_t number,
                                               uintptr_t a1, uintptr_t a2)
{
    if (number == (uintptr_t)SYS_RENAME)
        return _rin_stdio_win_result_int(
            _rin_host_rename((const char*)a1, (const char*)a2));
    return -(intptr_t)ENOSYS;
}

static inline intptr_t _rin_stdio_win_syscall3(uintptr_t number,
                                               uintptr_t a1, uintptr_t a2,
                                               uintptr_t a3)
{
    switch (number) {
        case SYS_READ:
            return _rin_stdio_win_result_int(
                _rin_host_read((int)a1, (void*)a2, (unsigned int)a3));
        case SYS_WRITE: {
            /* MSVCRT honours O_APPEND only for handles opened with it.  A
             * descriptor whose status later gained O_APPEND through F_SETFL
             * is moved to end-of-file before each write, which keeps the
             * append contract for fdopen(fd, "a") on an existing handle. */
            if (_rin_stdio_win_fd_append((int)a1)) {
                long long end = _rin_host_lseeki64((int)a1, 0, SEEK_END_HOST);
                if (end < 0)
                    return -(intptr_t)_rin_stdio_win_errno(*_rin_host_errno());
            }
            return _rin_stdio_win_result_int(
                _rin_host_write((int)a1, (const void*)a2,
                                (unsigned int)a3));
        }
        case SYS_OPEN: {
            int fd = _rin_host_open(
                (const char*)a1,
                _rin_stdio_win_open_flags((unsigned int)a2),
                (int)(_RIN_STDIO_WIN_S_IREAD | _RIN_STDIO_WIN_S_IWRITE));
            if (fd >= 0)
                _rin_stdio_win_fd_record(fd, (unsigned int)a2 &
                                             (O_ACCMODE | O_APPEND));
            return _rin_stdio_win_result_int(fd);
        }
        case SYS_SEEK: {
            /* Legacy word-sized seek: signed offset in, new position out. */
            long long position = _rin_host_lseeki64(
                (int)a1, (long long)(intptr_t)a2, (int)a3);
            if (position < 0)
                return -(intptr_t)_rin_stdio_win_errno(*_rin_host_errno());
            return (intptr_t)position;
        }
        case SYS_FCNTL:
            if ((unsigned int)a2 == (unsigned int)F_GETFL)
                return _rin_stdio_win_fd_status((int)a1);
            if ((unsigned int)a2 == (unsigned int)F_SETFL)
                return _rin_stdio_win_fd_set_append((int)a1,
                                                    (unsigned int)a3);
            /* Other descriptor status changes are not supported on the host. */
            return -(intptr_t)ENOSYS;
        default:
            return -(intptr_t)ENOSYS;
    }
}

/* SYS_LSEEK64 passes the offset as low/high words and returns the new
 * position through the final pointer argument. */
static inline intptr_t _rin_stdio_win_syscall5(uintptr_t number,
                                               uintptr_t a1, uintptr_t a2,
                                               uintptr_t a3, uintptr_t a4,
                                               uintptr_t a5)
{
    long long offset;
    long long position;
    if (number != (uintptr_t)SYS_LSEEK64)
        return -(intptr_t)ENOSYS;
    offset = (long long)(((uint64_t)(uint32_t)a3 << 32) |
                         (uint64_t)(uint32_t)a2);
    position = _rin_host_lseeki64((int)a1, offset, (int)a4);
    if (position < 0)
        return -(intptr_t)_rin_stdio_win_errno(*_rin_host_errno());
    if (a5 != 0u)
        *(long long*)a5 = position;
    return 0;
}

/* Each route is a default: a translation unit that supplies its own
 * backend macro before including stdio keeps it. */
#ifndef _RIN_STDIO_SYSCALL0
#define _RIN_STDIO_SYSCALL0(number) \
    _rin_stdio_win_syscall0((uintptr_t)(number))
#endif
#ifndef _RIN_STDIO_SYSCALL1
#define _RIN_STDIO_SYSCALL1(number, arg1) \
    _rin_stdio_win_syscall1((uintptr_t)(number), (uintptr_t)(arg1))
#endif
#ifndef _RIN_STDIO_SYSCALL2
#define _RIN_STDIO_SYSCALL2(number, arg1, arg2) \
    _rin_stdio_win_syscall2((uintptr_t)(number), (uintptr_t)(arg1), \
                            (uintptr_t)(arg2))
#endif
#ifndef _RIN_STDIO_SYSCALL3
#define _RIN_STDIO_SYSCALL3(number, arg1, arg2, arg3) \
    _rin_stdio_win_syscall3((uintptr_t)(number), (uintptr_t)(arg1), \
                            (uintptr_t)(arg2), (uintptr_t)(arg3))
#endif
#ifndef _RIN_STDIO_SYSCALL5
#define _RIN_STDIO_SYSCALL5(number, arg1, arg2, arg3, arg4, arg5) \
    _rin_stdio_win_syscall5((uintptr_t)(number), (uintptr_t)(arg1), \
                            (uintptr_t)(arg2), (uintptr_t)(arg3), \
                            (uintptr_t)(arg4), (uintptr_t)(arg5))
#endif

#endif /* hosted Windows stdio fd backend */
#endif /* RIN_INTERNAL_STDIO_WIN_HOST_BACKEND_H */
