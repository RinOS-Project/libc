/* SPDX-License-Identifier: MIT */
/*
 * RinOS libc - sys/mman.h
 * メモリマッピング
 */

#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ && \
    (!defined(RIN_FREESTANDING) || !(RIN_FREESTANDING)) && \
    defined(__linux__) && (defined(__GNUC__) || defined(__clang__)) && \
    !defined(_RIN_MMAN_SYSCALL0) && !defined(_RIN_MMAN_SYSCALL1) && \
    !defined(_RIN_MMAN_SYSCALL2) && !defined(_RIN_MMAN_SYSCALL3) && \
    !defined(_RIN_MMAN_SYSCALL4) && !defined(_RIN_MMAN_SYSCALL5) && \
    !defined(_RIN_MMAN_SYSCALL6)
#include_next <sys/mman.h>
#else

#ifndef _SYS_MMAN_H
#define _SYS_MMAN_H

#include "../features.h"
#include "types.h"
#include "syscall.h"
#include "../errno.h"
#include "../limits.h"
#include "../internal/pthread_cancel_point.h"
#include <rin/mman_abi.h>
#include <rin/linux_cachestat_abi.h>
#include <rin/linux_syscall_abi.h>
#include <rin/process/madvise_abi.h>
#include <stdarg.h>

/* Keep the POSIX base separate from Linux/GNU mmap extensions.  The hosted
 * Unix path above delegates to the host header; these selectors cover RinOS
 * and hosted-Windows consumers. */
#if defined(__RIN_FEATURES_DEFAULT) || defined(__RIN_FEATURES_GNU) || \
    defined(__USE_MISC) || defined(__USE_GNU) || \
    (defined(_POSIX_C_SOURCE) && _POSIX_C_SOURCE >= 200112L) || \
    (defined(_XOPEN_SOURCE) && _XOPEN_SOURCE >= 500) || \
    defined(__RIN_FEATURES_POSIX_2024)
#define __RIN_MMAN_POSIX_VISIBLE 1
#endif

#if defined(__RIN_FEATURES_DEFAULT) || defined(__RIN_FEATURES_GNU) || \
    defined(__USE_MISC) || defined(__USE_GNU)
#define __RIN_MMAN_LINUX_VISIBLE 1
#endif

#if defined(__RIN_FEATURES_GNU) || defined(__USE_GNU)
#define __RIN_MMAN_GNU_VISIBLE 1
#endif

#if defined(__RIN_MMAN_GNU_VISIBLE) || defined(_LARGEFILE64_SOURCE) || \
    defined(__USE_LARGEFILE64) || defined(__RIN_FILE_OFFSET_BITS64)
#define __RIN_MMAN_LARGEFILE64_VISIBLE 1
#endif

#if defined(_WIN32) && !defined(RIN_FREESTANDING)
/* Hosted Windows has no RinOS syscall provider.  An application may supply
 * an arity-specific _RIN_MMAN_SYSCALL* hook; otherwise these wrappers must
 * not send RinOS syscall numbers to the Windows host. */
#define __RIN_MMAN_HOSTED_WINDOWS 1
#endif

#ifndef _RIN_MMAN_SYSCALL0
#if defined(__RIN_MMAN_HOSTED_WINDOWS)
#define _RIN_MMAN_SYSCALL0(number) ((intptr_t)-ENOSYS)
#else
#define _RIN_MMAN_SYSCALL0(number) \
    _syscall0((uintptr_t)(number))
#endif
#endif

#ifndef _RIN_MMAN_SYSCALL1
#if defined(__RIN_MMAN_HOSTED_WINDOWS)
#define _RIN_MMAN_SYSCALL1(number, arg1) ((intptr_t)-ENOSYS)
#else
#define _RIN_MMAN_SYSCALL1(number, arg1) \
    _syscall1((uintptr_t)(number), (uintptr_t)(arg1))
#endif
#endif

#ifndef _RIN_MMAN_SYSCALL2
#if defined(__RIN_MMAN_HOSTED_WINDOWS)
#define _RIN_MMAN_SYSCALL2(number, arg1, arg2) ((intptr_t)-ENOSYS)
#else
#define _RIN_MMAN_SYSCALL2(number, arg1, arg2) \
    _syscall2((uintptr_t)(number), (uintptr_t)(arg1), (uintptr_t)(arg2))
#endif
#endif

#ifndef _RIN_MMAN_SYSCALL3
#if defined(__RIN_MMAN_HOSTED_WINDOWS)
#define _RIN_MMAN_SYSCALL3(number, arg1, arg2, arg3) ((intptr_t)-ENOSYS)
#else
#define _RIN_MMAN_SYSCALL3(number, arg1, arg2, arg3) \
    _syscall3((uintptr_t)(number), (uintptr_t)(arg1), (uintptr_t)(arg2), \
              (uintptr_t)(arg3))
#endif
#endif

#ifndef _RIN_MMAN_SYSCALL4
#if defined(__RIN_MMAN_HOSTED_WINDOWS)
#define _RIN_MMAN_SYSCALL4(number, arg1, arg2, arg3, arg4) \
    ((intptr_t)-ENOSYS)
#else
#define _RIN_MMAN_SYSCALL4(number, arg1, arg2, arg3, arg4) \
    _syscall4((uintptr_t)(number), (uintptr_t)(arg1), (uintptr_t)(arg2), \
              (uintptr_t)(arg3), (uintptr_t)(arg4))
#endif
#endif

#ifndef _RIN_MMAN_SYSCALL5
#if defined(__RIN_MMAN_HOSTED_WINDOWS)
#define _RIN_MMAN_SYSCALL5(number, arg1, arg2, arg3, arg4, arg5) \
    ((intptr_t)-ENOSYS)
#else
#define _RIN_MMAN_SYSCALL5(number, arg1, arg2, arg3, arg4, arg5) \
    _syscall5((uintptr_t)(number), (uintptr_t)(arg1), (uintptr_t)(arg2), \
              (uintptr_t)(arg3), (uintptr_t)(arg4), (uintptr_t)(arg5))
#endif
#endif

#ifndef _RIN_MMAN_SYSCALL6
#if defined(__RIN_MMAN_HOSTED_WINDOWS)
#define _RIN_MMAN_SYSCALL6(number, arg1, arg2, arg3, arg4, arg5, arg6) \
    ((intptr_t)-ENOSYS)
#else
#define _RIN_MMAN_SYSCALL6(number, arg1, arg2, arg3, arg4, arg5, arg6) \
    _syscall6((uintptr_t)(number), (uintptr_t)(arg1), (uintptr_t)(arg2), \
              (uintptr_t)(arg3), (uintptr_t)(arg4), (uintptr_t)(arg5), \
              (uintptr_t)(arg6))
#endif
#endif

#undef __RIN_MMAN_HOSTED_WINDOWS

#ifdef __cplusplus
extern "C" {
#endif

struct iovec;

static inline int __rin_mman_zero_result(intptr_t result)
{
    if (result == 0) return 0;
    if (result > 0) {
        errno = EIO;
        return -1;
    }
    errno = result >= -4095 ? (int)(-result) : EIO;
    return -1;
}

static inline int __rin_mman_int_result(intptr_t result)
{
    if (result >= 0 && result <= INT_MAX) return (int)result;
    if (result > INT_MAX) {
        errno = EIO;
        return -1;
    }
    errno = result >= -4095 ? (int)(-result) : EIO;
    return -1;
}

/* ═══════════════════════════════════════════════════════════════
 * mmap プロテクションフラグ
 * ═══════════════════════════════════════════════════════════════*/

#if defined(__RIN_MMAN_POSIX_VISIBLE)
#define PROT_NONE      0x00       /* アクセス不可 */
#define PROT_READ      0x01       /* 読み取り可能 */
#define PROT_WRITE     0x02       /* 書き込み可能 */
#define PROT_EXEC      0x04       /* 実行可能 */
#endif
#if defined(__RIN_MMAN_LINUX_VISIBLE)
/* RinOSでは未対応。mmap()／mprotect()はEINVALを返す。 */
#define PROT_GROWSDOWN 0x01000000 /* スタック用（下方向に拡張） */
#define PROT_GROWSUP   0x02000000 /* 上方向に拡張 */
#endif

/* ═══════════════════════════════════════════════════════════════
 * mmap フラグ
 * ═══════════════════════════════════════════════════════════════*/

#if defined(__RIN_MMAN_POSIX_VISIBLE)
#define MAP_SHARED      0x01   /* 他プロセスと共有 */
#define MAP_PRIVATE     0x02   /* プライベートコピーオンライト */
#define MAP_FIXED       0x10   /* 指定アドレスに配置 */
#define MAP_FAILED ((void*)-1)
#endif
#if defined(__RIN_MMAN_LINUX_VISIBLE)
#define MAP_SHARED_VALIDATE \
    (MAP_SHARED | MAP_PRIVATE) /* 未知flagを厳密に検証する共有mapping */
#define MAP_SYNC        0x80000 /* 永続同期mappingを要求 */
#define MAP_FIXED_NOREPLACE 0x00100000 /* 既存マッピングを置換せず固定配置 */
#define MAP_ANONYMOUS   0x20   /* ファイルなし (メモリのみ) */
#define MAP_ANON        MAP_ANONYMOUS
/* RinOS未対応: 通常のmmap()はEINVAL、MAP_SHARED_VALIDATE併用は
 * EOPNOTSUPPを返す。 */
#define MAP_GROWSDOWN   0x100  /* スタック用 (下方向に拡張) */
#define MAP_LOCKED      0x2000 /* ページをロック */
#define MAP_NORESERVE   0x4000 /* スワップ予約なし */
#define MAP_POPULATE    0x8000 /* 事前にページをフォルト */
#define MAP_NONBLOCK    0x10000/* ページフォルトをブロックしない */
#define MAP_DENYWRITE   0x800  /* Linux互換用。Linuxでは無視される */
#define MAP_STACK       0x20000/* スタック用ヒント */
#define MAP_HUGETLB     0x40000/* ヒュージページを使用 */
#endif

/* The Rin mmap syscall ABI kept NOREPLACE at its original private bit.
 * Translate the Linux-facing libc flag at the wrapper boundary so existing
 * binaries that use the Rin syscall bit remain compatible. */
#if defined(__RIN_MMAN_POSIX_VISIBLE)
#define __RIN_MMAN_MAP_ANONYMOUS_ABI 0x20
#define __RIN_MMAN_MAP_DENYWRITE_ABI 0x800
#define __RIN_MMAN_MAP_FIXED_NOREPLACE_LINUX 0x00100000
#define __RIN_MMAN_MAP_NOREPLACE_ABI 0x08000000
static inline int __rin_mman_syscall_flags(int flags)
{
#if defined(__RIN_MMAN_LINUX_VISIBLE)
    if ((flags & __RIN_MMAN_MAP_FIXED_NOREPLACE_LINUX) != 0) {
        flags &= ~__RIN_MMAN_MAP_FIXED_NOREPLACE_LINUX;
        flags |= __RIN_MMAN_MAP_NOREPLACE_ABI;
    }
#endif
    return flags;
}

static inline void* __rin_mman_pointer_result(intptr_t result)
{
    if (result >= 0) return (void*)(uintptr_t)result;
    errno = result >= -4095 ? (int)(-result) : EIO;
    return MAP_FAILED;
}
#endif /* __RIN_MMAN_POSIX_VISIBLE */

/* ═══════════════════════════════════════════════════════════════
 * msync フラグ
 * ═══════════════════════════════════════════════════════════════*/

#if defined(__RIN_MMAN_POSIX_VISIBLE)
#define MS_ASYNC      1   /* 非同期書き込み */
#define MS_SYNC       4   /* 同期書き込み */
#define MS_INVALIDATE 2   /* キャッシュ無効化 */
#endif

/* ═══════════════════════════════════════════════════════════════
 * madvise アドバイス
 * ═══════════════════════════════════════════════════════════════*/

#if defined(__RIN_MMAN_LINUX_VISIBLE)
#define MADV_NORMAL      0   /* デフォルト */
#define MADV_RANDOM      1   /* ランダムアクセス */
#define MADV_SEQUENTIAL  2   /* シーケンシャルアクセス */
#define MADV_WILLNEED    3   /* すぐに必要 */
#define MADV_DONTNEED    4   /* しばらく不要 */
#define MADV_COLD       20   /* reclaim ageを下げる */
#define MADV_PAGEOUT    21   /* 内容を保ったまま退避を試みる */
#define RIN_MADV_COLD_SUPPORTED_IA32 1
#define RIN_MADV_COLD_SUPPORTED_X86_64 1
#define RIN_MADV_PAGEOUT_SUPPORTED_IA32 1
#define RIN_MADV_PAGEOUT_SUPPORTED_X86_64 1
#define MADV_DONTNEED_LOCKED 24 /* locked VMAの常駐ページを破棄 */
#define MADV_FREE        8   /* ページ解放可能 */
#define MADV_REMOVE      9   /* 削除 */
#define MADV_DONTFORK    10  /* fork時にコピーしない */
#define MADV_DOFORK      11  /* fork時にコピーする */
#define MADV_MERGEABLE   12  /* private anonymous pages may be deduplicated */
#define MADV_UNMERGEABLE 13  /* stop future page deduplication */
#define RIN_MADV_KSM_SUPPORTED_IA32 1
#define RIN_MADV_KSM_SUPPORTED_X86_64 1
#define MADV_HUGEPAGE    14  /* transparent huge-page preference */
#define MADV_NOHUGEPAGE  15  /* disable transparent huge pages for range */
#define MADV_DONTDUMP    16  /* exclude this mapping from core dumps */
#define MADV_DODUMP      17  /* include this mapping in core dumps */
#define MADV_WIPEONFORK  18  /* zero private anonymous pages in fork children */
#define MADV_KEEPONFORK  19  /* retain private anonymous contents on fork */
#define MADV_POPULATE_READ 22 /* 同期prefaultして読取可能にする */
#define MADV_POPULATE_WRITE 23 /* 同期prefaultして書込み可能にする */
#define MADV_HWPOISON   100  /* isolate an owned anonymous page as poisoned */
#define RIN_MADV_HWPOISON_SUPPORTED_IA32 1
#define RIN_MADV_HWPOISON_SUPPORTED_X86_64 1
#define MADV_SOFT_OFFLINE 101 /* migrate contents and retire the old PFN */
#define MADV_GUARD_INSTALL 102 /* access raises SIGSEGV until removed */
#define MADV_GUARD_REMOVE 103 /* remove lightweight guard pages */
#define RIN_MADV_SOFT_OFFLINE_SUPPORTED_IA32 1
#define RIN_MADV_SOFT_OFFLINE_SUPPORTED_X86_64 1

/* First-touch anonymous THP policy is implemented by the x86_64 kernel. */
#define RIN_MMAN_THP_ADVICE_SUPPORTED_X86_64 1
#define RIN_MMAN_THP_ADVICE_SUPPORTED_IA32   0
#endif /* __RIN_MMAN_LINUX_VISIBLE */

/* POSIX spells the advisory values separately from the Linux madvise names.
 * RinOS uses the same ABI values and exposes the POSIX return convention. */
#if defined(__RIN_MMAN_POSIX_VISIBLE)
#ifndef POSIX_MADV_NORMAL
#define POSIX_MADV_NORMAL     0
#define POSIX_MADV_RANDOM     1
#define POSIX_MADV_SEQUENTIAL 2
#define POSIX_MADV_WILLNEED   3
#define POSIX_MADV_DONTNEED   4
#endif
#endif /* __RIN_MMAN_POSIX_VISIBLE */

/* ═══════════════════════════════════════════════════════════════
 * mlock フラグ
 * ═══════════════════════════════════════════════════════════════*/

#if defined(__RIN_MMAN_POSIX_VISIBLE)
#define MCL_CURRENT 1   /* 現在のページをロック */
#define MCL_FUTURE  2   /* 将来のページもロック */
#endif
#if defined(__RIN_MMAN_LINUX_VISIBLE)
#define MCL_ONFAULT 4   /* フォルト時にロック */
#define MLOCK_ONFAULT 1 /* フォルト時にロック */
#endif

/* ═══════════════════════════════════════════════════════════════
 * mremap フラグ
 * ═══════════════════════════════════════════════════════════════*/

#if defined(__RIN_MMAN_GNU_VISIBLE)
#define MREMAP_MAYMOVE   1  /* 移動可能 */
#define MREMAP_FIXED     2  /* 固定アドレス */
#define MREMAP_DONTUNMAP 4  /* 元のマッピングを保持 */
#endif

/* ═══════════════════════════════════════════════════════════════
 * メモリマッピング関数
 * ═══════════════════════════════════════════════════════════════*/

#if defined(__RIN_MMAN_POSIX_VISIBLE)
static inline void* mmap(void* addr, size_t length, int prot, int flags,
                         int fd, off_t offset) {
    intptr_t ret;
    /* Linux keeps MAP_DENYWRITE for compatibility but ignores it. */
    flags &= ~__RIN_MMAN_MAP_DENYWRITE_ABI;
    flags = __rin_mman_syscall_flags(flags);
    if ((flags & __RIN_MMAN_MAP_ANONYMOUS_ABI) == 0 && fd < 0) {
        errno = EBADF;
        return MAP_FAILED;
    }
    if ((flags & __RIN_MMAN_MAP_ANONYMOUS_ABI) != 0) {
        ret = _RIN_MMAN_SYSCALL6(SYS_MMAP,
                                 (uintptr_t)addr,
                                 (uintptr_t)length,
                                 (uintptr_t)(intptr_t)prot,
                                 (uintptr_t)(intptr_t)flags,
                                 (uintptr_t)(intptr_t)fd,
                                 (uintptr_t)(intptr_t)offset);
    } else {
        ret = _RIN_MMAN_SYSCALL6(SYS_MMAP_FD,
                                 (uintptr_t)addr,
                                 (uintptr_t)length,
                                 (uintptr_t)(intptr_t)prot,
                                 (uintptr_t)(intptr_t)flags,
                                 (uintptr_t)(intptr_t)fd,
                                 (uintptr_t)(intptr_t)offset);
    }
    return __rin_mman_pointer_result(ret);
}
#endif /* __RIN_MMAN_POSIX_VISIBLE */

#if defined(__RIN_MMAN_POSIX_VISIBLE) && \
    defined(__RIN_MMAN_LARGEFILE64_VISIBLE) && \
    !defined(__RIN_SYS_TYPES_HOST_OWNER)
static inline void* __rin_mmap64(void* addr, size_t length, int prot, int flags,
                           int fd, off64_t offset) {
    RinMmapFdCallV1 call = {0};
    intptr_t result;

    /* Keep mmap64 consistent with mmap for the ignored legacy flag. */
    flags &= ~__RIN_MMAN_MAP_DENYWRITE_ABI;
    flags = __rin_mman_syscall_flags(flags);
    if ((flags & __RIN_MMAN_MAP_ANONYMOUS_ABI) != 0) {
        if (offset != 0) {
            errno = EINVAL;
            return MAP_FAILED;
        }
        return mmap(addr, length, prot, flags, fd, (off_t)0);
    }
    if (offset < 0) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    if (fd < 0) {
        errno = EBADF;
        return MAP_FAILED;
    }

    call.struct_size = (uint32_t)sizeof(call);
    call.version = RIN_MMAP_FD_CALL_VERSION;
    call.address = (uint64_t)(uintptr_t)addr;
    call.size = (uint64_t)length;
    call.protection = (uint32_t)prot;
    call.flags = (uint32_t)flags;
    call.descriptor = fd;
    call.offset = (uint64_t)offset;
    result = _RIN_MMAN_SYSCALL1(SYS_MMAP_FD64, (uintptr_t)&call);
    return __rin_mman_pointer_result(result);
}
#if defined(__RIN_MMAN_GNU_VISIBLE) || defined(_LARGEFILE64_SOURCE) || \
    defined(__USE_LARGEFILE64)
#define mmap64 __rin_mmap64
#endif
#endif /* !__RIN_SYS_TYPES_HOST_OWNER */

#if defined(__RIN_MMAN_POSIX_VISIBLE)
static inline int munmap(void* addr, size_t length) {
    intptr_t ret = _RIN_MMAN_SYSCALL2(
        SYS_MUNMAP, (uintptr_t)addr, (uintptr_t)length);
    return __rin_mman_zero_result(ret);
}

static inline int mprotect(void* addr, size_t length, int prot) {
    intptr_t ret = _RIN_MMAN_SYSCALL3(
        SYS_MPROTECT, (uintptr_t)addr, (uintptr_t)length,
        (uintptr_t)(intptr_t)prot);
    return __rin_mman_zero_result(ret);
}
#endif /* __RIN_MMAN_POSIX_VISIBLE */

#if defined(__RIN_MMAN_GNU_VISIBLE)
/* Linux mseal permanently prevents destructive changes to a mapped range.
 * flags is reserved and must be zero. */
static inline int mseal(void* addr, size_t length, unsigned long flags) {
    intptr_t ret = _RIN_MMAN_SYSCALL3(
        SYS_MSEAL, (uintptr_t)addr, (uintptr_t)length,
        (uintptr_t)flags);
    return __rin_mman_zero_result(ret);
}

#ifndef PKEY_DISABLE_ACCESS
#define PKEY_DISABLE_ACCESS 0x1
#endif
#ifndef PKEY_DISABLE_WRITE
#define PKEY_DISABLE_WRITE 0x2
#endif

static inline int pkey_mprotect(void* addr, size_t length, int prot, int pkey)
{
    intptr_t ret = _RIN_MMAN_SYSCALL4(
        SYS_PKEY_MPROTECT, (uintptr_t)addr, (uintptr_t)length,
        (uintptr_t)(intptr_t)prot, (uintptr_t)(intptr_t)pkey);
    return __rin_mman_zero_result(ret);
}

static inline int pkey_alloc(unsigned int flags, unsigned int access_rights)
{
    intptr_t ret = _RIN_MMAN_SYSCALL2(
        SYS_PKEY_ALLOC, (uintptr_t)flags, (uintptr_t)access_rights);
    return __rin_mman_int_result(ret);
}

static inline int pkey_free(int pkey)
{
    intptr_t ret = _RIN_MMAN_SYSCALL1(
        SYS_PKEY_FREE, (uintptr_t)(intptr_t)pkey);
    return __rin_mman_zero_result(ret);
}

static inline int __rin_mman_pku_enabled(void)
{
#if (defined(__i386__) || defined(__x86_64__)) && \
    (defined(__GNUC__) || defined(__clang__))
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid"
                     : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(0u), "c"(0u));
    if (eax < 7u) return 0;
    __asm__ volatile("cpuid"
                     : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(7u), "c"(0u));
    /* PKU is bit 3; OSPKE proves the current kernel enabled CR4.PKE. */
    return (ecx & ((1u << 3) | (1u << 4))) ==
           ((1u << 3) | (1u << 4));
#else
    return 0;
#endif
}

static inline int pkey_get(int pkey)
{
    uint32_t rights;
    uint32_t high;
    if (pkey < 0 || pkey > 15) {
        errno = EINVAL;
        return -1;
    }
    if (!__rin_mman_pku_enabled()) {
        errno = ENOSYS;
        return -1;
    }
#if (defined(__i386__) || defined(__x86_64__)) && \
    (defined(__GNUC__) || defined(__clang__))
    __asm__ volatile("rdpkru"
                     : "=a"(rights), "=d"(high)
                     : "c"(0u)
                     : "memory");
    (void)high;
    return (int)((rights >> ((uint32_t)pkey * 2u)) & 3u);
#else
    errno = ENOSYS;
    return -1;
#endif
}

static inline int pkey_set(int pkey, unsigned int access_rights)
{
    uint32_t rights;
    uint32_t high;
    uint32_t shift;
    if (pkey < 0 || pkey > 15 || (access_rights & ~3u) != 0u) {
        errno = EINVAL;
        return -1;
    }
    if (!__rin_mman_pku_enabled()) {
        errno = ENOSYS;
        return -1;
    }
#if (defined(__i386__) || defined(__x86_64__)) && \
    (defined(__GNUC__) || defined(__clang__))
    __asm__ volatile("rdpkru"
                     : "=a"(rights), "=d"(high)
                     : "c"(0u)
                     : "memory");
    (void)high;
    shift = (uint32_t)pkey * 2u;
    rights = (rights & ~(3u << shift)) | (access_rights << shift);
    __asm__ volatile("wrpkru\n\tlfence"
                     :
                     : "a"(rights), "c"(0u), "d"(0u)
                     : "memory");
    return 0;
#else
    errno = ENOSYS;
    return -1;
#endif
}
#endif /* __RIN_MMAN_GNU_VISIBLE */

/* ═══════════════════════════════════════════════════════════════
 * 追加メモリ管理関数
 * ═══════════════════════════════════════════════════════════════*/

#if defined(__RIN_MMAN_POSIX_VISIBLE)
static inline int msync(void* addr, size_t length, int flags) {
    __rin_pthread_cancel_point_if_linked();
    intptr_t ret = _RIN_MMAN_SYSCALL3(
        SYS_MSYNC, (uintptr_t)addr, (uintptr_t)length,
        (uintptr_t)(intptr_t)flags);
    int result = __rin_mman_zero_result(ret);
    __rin_pthread_cancel_point_if_linked();
    return result;
}
#endif /* __RIN_MMAN_POSIX_VISIBLE */

#if defined(__RIN_MMAN_GNU_VISIBLE)
static inline int cachestat(int fd, const struct cachestat_range* range,
                            struct cachestat* stats, unsigned int flags) {
    return __rin_mman_zero_result(_RIN_MMAN_SYSCALL4(
        RIN_LINUX_NR_CACHESTAT, fd, range, stats, flags));
}
#endif /* __RIN_MMAN_GNU_VISIBLE */

#if defined(__RIN_MMAN_POSIX_VISIBLE) || \
    defined(__RIN_MMAN_LINUX_VISIBLE) || \
    defined(RIN_MMAN_POSIX_ADVISE_RUNTIME_IMPLEMENTATION)
static inline int __rin_mman_madvise(void* addr, size_t length, int advice) {
    intptr_t ret = _RIN_MMAN_SYSCALL3(
        SYS_MADVISE, (uintptr_t)addr, (uintptr_t)length,
        (uintptr_t)(intptr_t)advice);
    return __rin_mman_zero_result(ret);
}
#endif

#if defined(__RIN_MMAN_POSIX_VISIBLE) || \
    defined(RIN_MMAN_POSIX_ADVISE_RUNTIME_IMPLEMENTATION)
static inline int __rin_mman_posix_madvise(void* addr, size_t length,
                                           int advice) {
    int saved_errno = errno;
    int error;
    switch (advice) {
        case 0: /* POSIX_MADV_NORMAL */
        case 1: /* POSIX_MADV_RANDOM */
        case 2: /* POSIX_MADV_SEQUENTIAL */
        case 3: /* POSIX_MADV_WILLNEED */
        case 4: /* POSIX_MADV_DONTNEED */
            break;
        default:
            return EINVAL;
    }
    /* POSIX DONTNEED is a hint and must not discard mapped contents. */
    if (advice == 4) advice = 0;
    if (__rin_mman_madvise(addr, length, advice) == 0) {
        errno = saved_errno;
        return 0;
    }
    error = errno;
    errno = saved_errno;
    return error;
}
#endif

#if defined(__RIN_MMAN_LINUX_VISIBLE)
static inline int madvise(void* addr, size_t length, int advice) {
    return __rin_mman_madvise(addr, length, advice);
}
#endif

#if defined(__RIN_MMAN_GNU_VISIBLE)
static inline ssize_t process_madvise(int pidfd, const struct iovec* iovec,
                                      size_t vlen, int advice,
                                      unsigned int flags) {
    RinProcessMadviseRequestV1 request = {0};
    intptr_t result;
    if (pidfd < 0) {
        errno = EBADF;
        return (ssize_t)-1;
    }
    if (vlen > RIN_PROCESS_MADVISE_MAX_COUNT ||
        (vlen != 0u && iovec == 0) || flags != 0u ||
        (advice != RIN_PROCESS_MADVISE_ADVICE_NORMAL &&
         advice != RIN_PROCESS_MADVISE_ADVICE_RANDOM &&
         advice != RIN_PROCESS_MADVISE_ADVICE_SEQUENTIAL &&
         advice != RIN_PROCESS_MADVISE_ADVICE_WILLNEED &&
         advice != RIN_PROCESS_MADVISE_ADVICE_DONTNEED)) {
        errno = EINVAL;
        return (ssize_t)-1;
    }
    request.struct_size = (uint32_t)sizeof(request);
    request.version = RIN_PROCESS_MADVISE_ABI_VERSION;
    request.pidfd = pidfd;
    request.advice = advice;
    request.iovec_count = (uint32_t)vlen;
    request.iovec_width = (uint32_t)sizeof(uintptr_t);
    request.iovec_address = (uint64_t)(uintptr_t)iovec;
    result = _RIN_MMAN_SYSCALL1(SYS_PROCESS_MADVISE,
                                (uintptr_t)&request);
    if (result < 0) {
        errno = result >= -4095 ? (int)(-result) : EIO;
        return (ssize_t)-1;
    }
    if ((uintptr_t)result > (uintptr_t)SSIZE_MAX) {
        errno = EOVERFLOW;
        return (ssize_t)-1;
    }
    return (ssize_t)result;
}
#endif /* __RIN_MMAN_GNU_VISIBLE */

#if defined(__RIN_MMAN_POSIX_VISIBLE) && \
    ((defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)) || \
     defined(RIN_MMAN_POSIX_ADVISE_RUNTIME_IMPLEMENTATION))
int posix_madvise(void* addr, size_t length, int advice);
#elif defined(__RIN_MMAN_POSIX_VISIBLE)
static inline int posix_madvise(void* addr, size_t length, int advice) {
    return __rin_mman_posix_madvise(addr, length, advice);
}
#endif

#if defined(__RIN_MMAN_POSIX_VISIBLE)
static inline int mlock(const void* addr, size_t length) {
    intptr_t ret = _RIN_MMAN_SYSCALL2(
        SYS_MLOCK, (uintptr_t)addr, (uintptr_t)length);
    return __rin_mman_zero_result(ret);
}

static inline int munlock(const void* addr, size_t length) {
    intptr_t ret = _RIN_MMAN_SYSCALL2(
        SYS_MUNLOCK, (uintptr_t)addr, (uintptr_t)length);
    return __rin_mman_zero_result(ret);
}

static inline int mlockall(int flags) {
    intptr_t ret = _RIN_MMAN_SYSCALL1(
        SYS_MLOCKALL, (uintptr_t)(intptr_t)flags);
    return __rin_mman_zero_result(ret);
}

static inline int munlockall(void) {
    intptr_t ret = _RIN_MMAN_SYSCALL0(SYS_MUNLOCKALL);
    return __rin_mman_zero_result(ret);
}
#endif /* __RIN_MMAN_POSIX_VISIBLE */

#if defined(__RIN_MMAN_GNU_VISIBLE)
static inline int mlock2(const void* addr, size_t length,
                         unsigned int flags) {
    intptr_t ret = _RIN_MMAN_SYSCALL3(
        SYS_MLOCK2, (uintptr_t)addr, (uintptr_t)length,
        (uintptr_t)flags);
    return __rin_mman_zero_result(ret);
}
#endif /* __RIN_MMAN_GNU_VISIBLE */

#if defined(__RIN_MMAN_LINUX_VISIBLE)
static inline int mincore(void* addr, size_t length, unsigned char* vec) {
    intptr_t ret = _RIN_MMAN_SYSCALL3(
        SYS_MINCORE, (uintptr_t)addr, (uintptr_t)length, (uintptr_t)vec);
    return __rin_mman_zero_result(ret);
}
#endif /* __RIN_MMAN_LINUX_VISIBLE */

#if defined(__RIN_MMAN_GNU_VISIBLE)
static inline void* mremap(void* old_addr, size_t old_size, size_t new_size,
                           int flags, ...) {
    uintptr_t new_addr = 0u;
    intptr_t ret;
    if ((flags & MREMAP_FIXED) != 0) {
        va_list arguments;
        va_start(arguments, flags);
        new_addr = (uintptr_t)va_arg(arguments, void*);
        va_end(arguments);
    }
    ret = _RIN_MMAN_SYSCALL5(
        SYS_MREMAP, (uintptr_t)old_addr, (uintptr_t)old_size,
        (uintptr_t)new_size, (uintptr_t)(intptr_t)flags, new_addr);
    return __rin_mman_pointer_result(ret);
}
#endif /* __RIN_MMAN_GNU_VISIBLE */

#if defined(__RIN_MMAN_POSIX_VISIBLE)
int shm_open(const char* name, int oflag, mode_t mode);
int shm_unlink(const char* name);
#endif

#if defined(__RIN_MMAN_GNU_VISIBLE)
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002U
#endif
#if defined(__RIN_FEATURES_GNU) || defined(__RIN_FEATURES_DEFAULT)
#ifndef MFD_CLOFORK
#define MFD_CLOFORK 0x00020000U
#endif
#endif
int memfd_create(const char* name, unsigned int flags);
int memfd_secret(unsigned int flags);
#endif /* __RIN_MMAN_GNU_VISIBLE */

#ifdef __cplusplus
}
#endif

#if defined(__RIN_MMAN_POSIX_VISIBLE) && \
    defined(__RIN_FILE_OFFSET_BITS64) && \
    !defined(__RIN_SYS_TYPES_HOST_OWNER)
#define mmap __rin_mmap64
#endif

#endif /* _SYS_MMAN_H */

#endif /* hosted Linux delegation */
