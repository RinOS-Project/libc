/* SPDX-License-Identifier: MIT */
/*
 * RinOS libc - sched.h
 * プロセススケジューリング (カーネルsched.c連携)
 */

#ifndef RIN_LIBC_SCHED_H
#define RIN_LIBC_SCHED_H

#include "features.h"

/* Hosted Windows toolchains can use a later sched.h (for example
 * winpthreads) when one is installed. An explicit RinOS syscall hook keeps
 * the RinOS ABI selected; without a host provider, the local hosted-Windows
 * path continues to return ENOSYS instead of issuing RinOS selectors. */
#if defined(_WIN32) && defined(__STDC_HOSTED__) && __STDC_HOSTED__ && \
    (!defined(RIN_FREESTANDING) || !(RIN_FREESTANDING)) && \
    (defined(__GNUC__) || defined(__clang__)) && \
    !defined(_RIN_SCHED_SYSCALL0) && \
    !defined(_RIN_SCHED_SYSCALL1) && \
    !defined(_RIN_SCHED_SYSCALL2) && \
    !defined(_RIN_SCHED_SYSCALL3)
#if defined(__has_include_next)
#if __has_include_next(<sched.h>)
#define RIN_SCHED_HOSTED_WINDOWS_PROVIDER 1
#endif
#endif
#endif

/* hosted POSIX環境では、型と宣言をhost CRTのscheduler実装に揃える。
 * RinOS syscall APIはfreestandingまたは明示的なhook指定時に使う。 */
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ && \
    (!defined(RIN_FREESTANDING) || !(RIN_FREESTANDING)) && \
    (defined(__unix__) || defined(__APPLE__)) && \
    (defined(__GNUC__) || defined(__clang__)) && \
    !defined(_RIN_SCHED_SYSCALL0) && \
    !defined(_RIN_SCHED_SYSCALL1) && \
    !defined(_RIN_SCHED_SYSCALL2) && \
    !defined(_RIN_SCHED_SYSCALL3)
#include_next <sched.h>
#elif defined(RIN_SCHED_HOSTED_WINDOWS_PROVIDER)
#include_next <sched.h>
#undef RIN_SCHED_HOSTED_WINDOWS_PROVIDER
#else

#ifndef _SCHED_H
#define _SCHED_H

#include "stddef.h"
#include "sys/types.h"
#include "time.h"  /* for struct timespec */
#include "errno.h"
#include "limits.h"
#include <rin/thread/sched_abi.h>
#include <rin/memory/numa_policy_abi.h>

/* Caller-provided syscall hooks are the explicit opt-in for the Rin POSIX
 * scheduler surface in hosted tests.  Otherwise a hosted pthread provider
 * owns the overlapping sched_* declarations. */
#if defined(_RIN_SCHED_SYSCALL0) || defined(_RIN_SCHED_SYSCALL1) || \
    defined(_RIN_SCHED_SYSCALL2) || defined(_RIN_SCHED_SYSCALL3)
#define RIN_SCHED_CUSTOM_SYSCALL_HOOK 1
#endif

#if defined(_WIN32) && defined(__STDC_HOSTED__) && __STDC_HOSTED__ && \
    (!defined(RIN_FREESTANDING) || !(RIN_FREESTANDING))
#define RIN_SCHED_HOSTED_WINDOWS 1
#endif

#if (defined(RIN_FREESTANDING) && RIN_FREESTANDING) || \
    !defined(__STDC_HOSTED__) || !__STDC_HOSTED__ || \
    defined(RIN_SCHED_CUSTOM_SYSCALL_HOOK) || !defined(WIN_PTHREADS_H)
#define RIN_SCHED_TARGET_FUNCTIONS 1
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════════
 * スケジューリングポリシー (POSIX)
 * ═══════════════════════════════════════════════════════════════*/

#define SCHED_OTHER     0   /* 通常のタイムシェアリング */
#define SCHED_FIFO      1   /* 先入れ先出しリアルタイム */
#define SCHED_RR        2   /* ラウンドロビンリアルタイム */
#define SCHED_BATCH     3   /* バッチ処理 */
#define SCHED_IDLE      5   /* アイドル優先度 */
#define SCHED_DEADLINE  6   /* デッドラインスケジューリング */

#ifndef CLONE_NEWUSER
#define CLONE_NEWUSER UINT32_C(0x10000000)
#endif

/* ═══════════════════════════════════════════════════════════════
 * RinOS内部優先度 (カーネルSchedPriority対応)
 * ═══════════════════════════════════════════════════════════════*/

#define _SCHED_PRIO_IDLE     0
#define _SCHED_PRIO_LOW      1
#define _SCHED_PRIO_NORMAL   2
#define _SCHED_PRIO_HIGH     3
#define _SCHED_PRIO_REALTIME 4

/* ═══════════════════════════════════════════════════════════════
 * スケジューリングパラメータ
 * ═══════════════════════════════════════════════════════════════*/

#if defined(RIN_SCHED_TARGET_FUNCTIONS)
struct sched_param {
    int sched_priority;
};
#endif

/* ═══════════════════════════════════════════════════════════════
 * CPU集合 (cpuset)
 * ═══════════════════════════════════════════════════════════════*/

#if defined(_RIN_USE_GNU_CPU_SET)
#define CPU_SETSIZE 1024

typedef struct {
    unsigned long __bits[CPU_SETSIZE / (8 * sizeof(unsigned long))];
} cpu_set_t;

/* Keep the fixed cpuset ABI, but never let a caller-controlled CPU number
 * index outside the 1024-bit object.  The old macros evaluated `cpu` more
 * than once and turned negative/oversized input into an out-of-bounds write.
 * Casting once to uint64_t makes negative signed values large and therefore
 * rejects them without signed arithmetic.  NULL sets are ignored/read as
 * empty, matching the library's failure-safe boundary instead of trapping. */
static inline int __rin_sched_cpu_valid(uint64_t cpu) {
    return cpu < (uint64_t)CPU_SETSIZE;
}

static inline void __rin_sched_cpu_set(uint64_t cpu, cpu_set_t* cpuset) {
    const uint64_t word_bits = (uint64_t)(8u * sizeof(unsigned long));
    if (!cpuset || !__rin_sched_cpu_valid(cpu)) return;
    cpuset->__bits[cpu / word_bits] |=
        (1UL << (unsigned int)(cpu % word_bits));
}

static inline void __rin_sched_cpu_clear(uint64_t cpu, cpu_set_t* cpuset) {
    const uint64_t word_bits = (uint64_t)(8u * sizeof(unsigned long));
    if (!cpuset || !__rin_sched_cpu_valid(cpu)) return;
    cpuset->__bits[cpu / word_bits] &=
        ~(1UL << (unsigned int)(cpu % word_bits));
}

static inline int __rin_sched_cpu_is_set(uint64_t cpu,
                                         const cpu_set_t* cpuset) {
    const uint64_t word_bits = (uint64_t)(8u * sizeof(unsigned long));
    if (!cpuset || !__rin_sched_cpu_valid(cpu)) return 0;
    return (cpuset->__bits[cpu / word_bits] &
            (1UL << (unsigned int)(cpu % word_bits))) != 0UL;
}

static inline void __rin_sched_cpu_zero(cpu_set_t* cpuset) {
    if (!cpuset) return;
    for (unsigned int i = 0u; i < sizeof(cpuset->__bits) /
                                 sizeof(cpuset->__bits[0]); ++i)
        cpuset->__bits[i] = 0UL;
}

static inline int __rin_sched_cpu_count(const cpu_set_t* cpuset) {
    int count = 0;
    if (!cpuset) return 0;
    for (unsigned int i = 0u; i < sizeof(cpuset->__bits) /
                                 sizeof(cpuset->__bits[0]); ++i) {
        unsigned long bits = cpuset->__bits[i];
        while (bits != 0UL) {
            ++count;
            bits &= bits - 1UL;
        }
    }
    return count;
}

#define CPU_SET(cpu, cpusetp) \
    __rin_sched_cpu_set((uint64_t)(cpu), (cpusetp))
#define CPU_CLR(cpu, cpusetp) \
    __rin_sched_cpu_clear((uint64_t)(cpu), (cpusetp))
#define CPU_ISSET(cpu, cpusetp) \
    __rin_sched_cpu_is_set((uint64_t)(cpu), (cpusetp))
#define CPU_ZERO(cpusetp) __rin_sched_cpu_zero((cpusetp))
#define CPU_COUNT(cpusetp) __rin_sched_cpu_count((cpusetp))

void* calloc(size_t nmemb, size_t size);
void free(void* pointer);

static inline size_t __rin_sched_cpu_alloc_size(size_t cpu_count) {
    const size_t word_bits = 8u * sizeof(unsigned long);
    size_t words;
    if (cpu_count > SIZE_MAX - (word_bits - 1u)) return 0u;
    words = (cpu_count + word_bits - 1u) / word_bits;
    if (words > SIZE_MAX / sizeof(unsigned long)) return 0u;
    return words * sizeof(unsigned long);
}

static inline cpu_set_t* __rin_sched_cpu_alloc(size_t cpu_count) {
    size_t size = __rin_sched_cpu_alloc_size(cpu_count);
    if (size == 0u) {
        if (cpu_count != 0u) return (cpu_set_t*)0;
        size = sizeof(unsigned long);
    }
    return (cpu_set_t*)calloc(1u, size);
}

static inline void __rin_sched_cpu_set_s(size_t set_size, uint64_t cpu,
                                         cpu_set_t* cpuset) {
    unsigned char* bytes = (unsigned char*)cpuset;
    if (!cpuset || cpu / 8u >= (uint64_t)set_size) return;
    bytes[cpu / 8u] |= (unsigned char)(1u << (unsigned int)(cpu % 8u));
}

static inline void __rin_sched_cpu_clear_s(size_t set_size, uint64_t cpu,
                                           cpu_set_t* cpuset) {
    unsigned char* bytes = (unsigned char*)cpuset;
    if (!cpuset || cpu / 8u >= (uint64_t)set_size) return;
    bytes[cpu / 8u] &= (unsigned char)~(1u << (unsigned int)(cpu % 8u));
}

static inline int __rin_sched_cpu_is_set_s(size_t set_size, uint64_t cpu,
                                           const cpu_set_t* cpuset) {
    const unsigned char* bytes = (const unsigned char*)cpuset;
    if (!cpuset || cpu / 8u >= (uint64_t)set_size) return 0;
    return (bytes[cpu / 8u] &
            (unsigned char)(1u << (unsigned int)(cpu % 8u))) != 0u;
}

static inline void __rin_sched_cpu_zero_s(size_t set_size,
                                          cpu_set_t* cpuset) {
    unsigned char* bytes = (unsigned char*)cpuset;
    if (!cpuset) return;
    for (size_t index = 0u; index < set_size; ++index) bytes[index] = 0u;
}

static inline int __rin_sched_cpu_count_s(size_t set_size,
                                          const cpu_set_t* cpuset) {
    const unsigned char* bytes = (const unsigned char*)cpuset;
    int count = 0;
    if (!cpuset) return 0;
    for (size_t index = 0u; index < set_size; ++index) {
        unsigned char bits = bytes[index];
        while (bits != 0u) {
            if (count == INT_MAX) return count;
            ++count;
            bits = (unsigned char)(bits & (unsigned char)(bits - 1u));
        }
    }
    return count;
}

static inline void __rin_sched_cpu_logic_s(size_t set_size,
                                           cpu_set_t* destination,
                                           const cpu_set_t* left,
                                           const cpu_set_t* right,
                                           unsigned int operation) {
    unsigned char* output = (unsigned char*)destination;
    const unsigned char* a = (const unsigned char*)left;
    const unsigned char* b = (const unsigned char*)right;
    if (!destination || !left || !right) return;
    for (size_t index = 0u; index < set_size; ++index) {
        const unsigned char left_byte = a[index];
        const unsigned char right_byte = b[index];
        if (operation == 0u)
            output[index] = (unsigned char)(left_byte & right_byte);
        else if (operation == 1u)
            output[index] = (unsigned char)(left_byte | right_byte);
        else
            output[index] = (unsigned char)(left_byte ^ right_byte);
    }
}

static inline int __rin_sched_cpu_equal_s(size_t set_size,
                                          const cpu_set_t* left,
                                          const cpu_set_t* right) {
    const unsigned char* a = (const unsigned char*)left;
    const unsigned char* b = (const unsigned char*)right;
    if (!left || !right) return left == right;
    for (size_t index = 0u; index < set_size; ++index)
        if (a[index] != b[index]) return 0;
    return 1;
}

#define CPU_ALLOC_SIZE(count) __rin_sched_cpu_alloc_size((size_t)(count))
#define CPU_ALLOC(count) __rin_sched_cpu_alloc((size_t)(count))
#define CPU_FREE(cpusetp) free((cpusetp))
#define CPU_SET_S(cpu, setsize, cpusetp) \
    __rin_sched_cpu_set_s((size_t)(setsize), (uint64_t)(cpu), (cpusetp))
#define CPU_CLR_S(cpu, setsize, cpusetp) \
    __rin_sched_cpu_clear_s((size_t)(setsize), (uint64_t)(cpu), (cpusetp))
#define CPU_ISSET_S(cpu, setsize, cpusetp) \
    __rin_sched_cpu_is_set_s((size_t)(setsize), (uint64_t)(cpu), (cpusetp))
#define CPU_ZERO_S(setsize, cpusetp) \
    __rin_sched_cpu_zero_s((size_t)(setsize), (cpusetp))
#define CPU_COUNT_S(setsize, cpusetp) \
    __rin_sched_cpu_count_s((size_t)(setsize), (cpusetp))
#define CPU_AND_S(setsize, destination, left, right) \
    __rin_sched_cpu_logic_s((size_t)(setsize), (destination), (left), \
                            (right), 0u)
#define CPU_OR_S(setsize, destination, left, right) \
    __rin_sched_cpu_logic_s((size_t)(setsize), (destination), (left), \
                            (right), 1u)
#define CPU_XOR_S(setsize, destination, left, right) \
    __rin_sched_cpu_logic_s((size_t)(setsize), (destination), (left), \
                            (right), 2u)
#define CPU_EQUAL_S(setsize, left, right) \
    __rin_sched_cpu_equal_s((size_t)(setsize), (left), (right))
#define CPU_AND(destination, left, right) \
    CPU_AND_S(sizeof(cpu_set_t), (destination), (left), (right))
#define CPU_OR(destination, left, right) \
    CPU_OR_S(sizeof(cpu_set_t), (destination), (left), (right))
#define CPU_XOR(destination, left, right) \
    CPU_XOR_S(sizeof(cpu_set_t), (destination), (left), (right))
#define CPU_EQUAL(left, right) \
    CPU_EQUAL_S(sizeof(cpu_set_t), (left), (right))
#endif

/* ═══════════════════════════════════════════════════════════════
 * カーネルスケジューラAPI (syscall経由)
 * ═══════════════════════════════════════════════════════════════*/

#include "sys/syscall.h"

#if defined(RIN_SCHED_TARGET_FUNCTIONS)
static inline int unshare(int flags) {
    long result = syscall(SYS_UNSHARE, (uint32_t)flags);
    return (int)result;
}
static inline int setns(int fd, int nstype) {
    long result = syscall(SYS_SETNS, (int32_t)fd, (uint32_t)nstype);
    return (int)result;
}
#endif

#ifndef _RIN_SCHED_SYSCALL0
#if defined(RIN_SCHED_HOSTED_WINDOWS)
#define _RIN_SCHED_SYSCALL0(number) \
    ((void)(number), -(intptr_t)ENOSYS)
#else
#define _RIN_SCHED_SYSCALL0(number) \
    _syscall0((uintptr_t)(number))
#endif
#endif

#ifndef _RIN_SCHED_SYSCALL1
#if defined(RIN_SCHED_HOSTED_WINDOWS)
#define _RIN_SCHED_SYSCALL1(number, argument1) \
    ((void)(number), (void)(argument1), -(intptr_t)ENOSYS)
#else
#define _RIN_SCHED_SYSCALL1(number, argument1) \
    _syscall1((uintptr_t)(number), (uintptr_t)(argument1))
#endif
#endif

#ifndef _RIN_SCHED_SYSCALL3
#if defined(RIN_SCHED_HOSTED_WINDOWS)
#define _RIN_SCHED_SYSCALL3(number, argument1, argument2, argument3) \
    ((void)(number), (void)(argument1), (void)(argument2), \
     (void)(argument3), -(intptr_t)ENOSYS)
#else
#define _RIN_SCHED_SYSCALL3(number, argument1, argument2, argument3) \
    _syscall3((uintptr_t)(number), (uintptr_t)(argument1), \
              (uintptr_t)(argument2), (uintptr_t)(argument3))
#endif
#endif

#ifndef _RIN_SCHED_SYSCALL2
#if defined(RIN_SCHED_HOSTED_WINDOWS)
#define _RIN_SCHED_SYSCALL2(number, argument1, argument2) \
    ((void)(number), (void)(argument1), (void)(argument2), \
     -(intptr_t)ENOSYS)
#else
#define _RIN_SCHED_SYSCALL2(number, argument1, argument2) \
    _syscall2((uintptr_t)(number), (uintptr_t)(argument1), \
              (uintptr_t)(argument2))
#endif
#endif

static inline intptr_t _rin_sched_result(intptr_t result) {
    result = __rin_syscall_posixize(result);
    if (result < 0) {
        if (result != -1) errno = EIO;
        return -1;
    }
    return result;
}

static inline int _rin_sched_status(intptr_t result) {
    result = _rin_sched_result(result);
    if (result < 0) return -1;
    if (result != 0) {
        errno = (uintptr_t)result > (uintptr_t)INT_MAX ? EOVERFLOW : EIO;
        return -1;
    }
    return 0;
}

/* SYS_SCHED_YIELD = 132, SYS_SLEEP = 62, SYS_GETPID = 4 */
static inline void rin_sched_yield(void) {
    (void)_RIN_SCHED_SYSCALL0(SYS_SCHED_YIELD);
}

static inline void rin_sched_sleep(unsigned int ticks) {
    (void)_RIN_SCHED_SYSCALL1(SYS_SLEEP, (uintptr_t)ticks);
}

static inline int rin_sched_task_current_id(void) {
    intptr_t result = _rin_sched_result(_RIN_SCHED_SYSCALL0(SYS_GETPID));
    if (result < 0) return -1;
    if (result > (intptr_t)INT_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    return (int)result;
}

/* カーネルタスク情報取得 (優先度) - SchedTask*はvoid*として扱う */
void* rin_sched_task_get(int task_id);
void* rin_sched_task_current(void);
int rin_sched_task_get_priority(void* task);
void rin_sched_task_set_priority(void* task, int priority);
int rin_sched_task_sched_get(void* task, int* policy, int* priority);
int rin_sched_task_sched_set(void* task, int policy, int priority);
int rin_sched_task_sched_setparam(void* task, int priority);

static inline int __rin_sched_kernel_result(int result) {
    if (result == 0) return 0;
    if (result < 0 && -(int64_t)result <= INT_MAX)
        errno = (int)(-(int64_t)result);
    else
        errno = EIO;
    return -1;
}

/* システム情報取得 */
unsigned int rin_sched_get_ticks(void);

/* ═══════════════════════════════════════════════════════════════
 * 内部ヘルパー: POSIXポリシー <-> RinOS優先度変換
 * ═══════════════════════════════════════════════════════════════*/

static inline int _policy_to_rinos_priority(int policy) {
    switch (policy) {
        case SCHED_FIFO:
        case SCHED_RR:
            return _SCHED_PRIO_REALTIME;
        case SCHED_BATCH:
            return _SCHED_PRIO_LOW;
        case SCHED_IDLE:
            return _SCHED_PRIO_IDLE;
        case SCHED_OTHER:
            return _SCHED_PRIO_NORMAL;
        default:
            return -1;
    }
}

static inline int _rin_sched_policy_priority_valid(int policy,
                                                    int priority) {
    switch (policy) {
        case SCHED_OTHER:
        case SCHED_BATCH:
        case SCHED_IDLE:
            return priority == 0;
        case SCHED_FIFO:
        case SCHED_RR:
        /* DEADLINE shares the RT range advertised by sched_get_priority_min/max. */
        case SCHED_DEADLINE:
            return priority >= 1 && priority <= 99;
        default:
            return 0;
    }
}

static inline int _rinos_priority_to_policy(int priority) {
    switch (priority) {
        case _SCHED_PRIO_REALTIME:
            return SCHED_RR;
        case _SCHED_PRIO_HIGH:
            return SCHED_RR;
        case _SCHED_PRIO_LOW:
            return SCHED_BATCH;
        case _SCHED_PRIO_IDLE:
            return SCHED_IDLE;
        case _SCHED_PRIO_NORMAL:
        default:
            return SCHED_OTHER;
    }
}

/* ═══════════════════════════════════════════════════════════════
 * スケジューリング関数 (カーネル連携)
 * ═══════════════════════════════════════════════════════════════*/

#if defined(RIN_SCHED_TARGET_FUNCTIONS)
extern uint32_t platform_thread_current_tid(void);
extern int platform_thread_sched_rr_interval(void* thread,
                                             uint32_t* milliseconds);
/* CPUを明け渡す (カーネルsched_yield呼び出し) */
#ifndef __SCHED_YIELD_DEFINED
#define __SCHED_YIELD_DEFINED
static inline int sched_yield(void) {
    return _rin_sched_status(_RIN_SCHED_SYSCALL0(SYS_SCHED_YIELD));
}
#endif

/* スケジューリングポリシーを取得 */
static inline int sched_getscheduler(pid_t pid) {
#if defined(RIN_FREESTANDING) && defined(RIN_USERSPACE)
    RinThreadSchedParametersV1 parameters = {
        (uint32_t)sizeof(parameters), RIN_THREAD_SCHED_ABI_VERSION, 0u,
        SCHED_OTHER, 0, 0u};
    intptr_t result;
    uint32_t thread_id;
    if (pid < 0) { errno = EINVAL; return -1; }
    if ((uint64_t)pid > UINT32_MAX) { errno = EOVERFLOW; return -1; }
    if (pid == 0) {
        result = __rin_syscall_posixize(
            _RIN_SCHED_SYSCALL0(SYS_GETTID));
        if (result < 0) return -1;
        if (result == 0 || (uintptr_t)result > UINT32_MAX) {
            errno = result == 0 ? ESRCH : EOVERFLOW;
            return -1;
        }
        thread_id = (uint32_t)result;
    } else {
        thread_id = (uint32_t)pid;
    }
    result = _rin_sched_result(_RIN_SCHED_SYSCALL2(
        SYS_THREAD_SCHED_GET, thread_id, &parameters));
    if (result < 0) return -1;
    if (result != 0 || parameters.struct_size != sizeof(parameters) ||
        parameters.version != RIN_THREAD_SCHED_ABI_VERSION ||
        parameters.reserved0 != 0u || parameters.reserved1 != 0u) {
        errno = EIO;
        return -1;
    }
    return parameters.policy;
#elif defined(RIN_FREESTANDING) && !defined(RIN_USERSPACE)
    int policy;
    int priority;
    if (pid < 0) { errno = EINVAL; return -1; }
    void* task = rin_sched_task_get((int)pid);
    if (!task && pid == 0) {
        /* 現在のタスクを取得 */
        task = rin_sched_task_current();
    }
    if (!task) { errno = ESRCH; return -1; }
    if (__rin_sched_kernel_result(
            rin_sched_task_sched_get(task, &policy, &priority)) != 0)
        return -1;
    return policy;
#else
    (void)pid;
    errno = ENOSYS;
    return -1;
#endif
}

/* スケジューリングポリシーを設定 */
static inline int sched_setscheduler(pid_t pid, int policy, const struct sched_param* param) {
#if defined(RIN_FREESTANDING) && defined(RIN_USERSPACE)
    RinThreadSchedParametersV2 parameters;
    intptr_t result;
    uint32_t thread_id;
    if (!param) { errno = EINVAL; return -1; }
    if (pid < 0) { errno = EINVAL; return -1; }
    if ((uint64_t)pid > UINT32_MAX) { errno = EOVERFLOW; return -1; }
    thread_id = pid == 0 ? 0u : (uint32_t)pid;
    if (thread_id == 0u) {
        result = _rin_sched_result(_RIN_SCHED_SYSCALL0(SYS_GETTID));
        if (result < 0 || result == 0 || (uintptr_t)result > UINT32_MAX) {
            if (result >= 0) errno = result == 0 ? ESRCH : EOVERFLOW;
            return -1;
        }
        thread_id = (uint32_t)result;
    }
    parameters.struct_size = (uint32_t)sizeof(parameters);
    parameters.version = RIN_THREAD_SCHED_ABI_VERSION_2;
    parameters.reserved0 = 0u;
    parameters.policy = policy;
    parameters.priority = 0;
    parameters.user_priority_address = (uint64_t)(uintptr_t)&param->sched_priority;
    result = _rin_sched_result(_RIN_SCHED_SYSCALL2(
        SYS_THREAD_SCHED_SET, thread_id, &parameters));
    if (result < 0) return -1;
    if (result != 0) { errno = EIO; return -1; }
    return 0;
#elif defined(RIN_FREESTANDING) && !defined(RIN_USERSPACE)
    if (!param) { errno = EINVAL; return -1; }
    if (pid < 0) { errno = EINVAL; return -1; }
    if (!_rin_sched_policy_priority_valid(policy, param->sched_priority)) {
        errno = EINVAL;
        return -1;
    }
    void* task = rin_sched_task_get((int)pid);
    if (!task && pid == 0) {
        task = rin_sched_task_current();
    }
    if (!task) { errno = ESRCH; return -1; }
    return __rin_sched_kernel_result(
        rin_sched_task_sched_set(task, policy, param->sched_priority));
#else
    (void)pid;
    (void)policy;
    (void)param;
    errno = ENOSYS;
    return -1;
#endif
}

/* スケジューリングパラメータを取得 */
static inline int sched_getparam(pid_t pid, struct sched_param* param) {
    if (!param) {
        errno = EINVAL;
        return -1;
    }
#if defined(RIN_FREESTANDING) && defined(RIN_USERSPACE)
    intptr_t result;
    uint32_t thread_id = pid == 0 ? 0u : (uint32_t)pid;
    if (pid < 0) { errno = EINVAL; return -1; }
    if ((uint64_t)pid > UINT32_MAX) { errno = EOVERFLOW; return -1; }
    if (thread_id == 0u) {
        result = _rin_sched_result(_RIN_SCHED_SYSCALL0(SYS_GETTID));
        if (result < 0 || result == 0 || (uintptr_t)result > UINT32_MAX) {
            if (result >= 0) errno = result == 0 ? ESRCH : EOVERFLOW;
            return -1;
        }
        thread_id = (uint32_t)result;
    }
    result = _rin_sched_result(_RIN_SCHED_SYSCALL2(
        SYS_THREAD_SCHED_GETPARAM, thread_id,
        (uintptr_t)&param->sched_priority));
    if (result < 0) return -1;
    if (result != 0) { errno = EIO; return -1; }
    return 0;
#elif defined(RIN_FREESTANDING) && !defined(RIN_USERSPACE)
    int policy;
    int priority;
    if (pid < 0) { errno = EINVAL; return -1; }
    void* task = rin_sched_task_get((int)pid);
    if (!task && pid == 0) {
        task = rin_sched_task_current();
    }
    if (!task) { errno = ESRCH; return -1; }
    if (__rin_sched_kernel_result(
            rin_sched_task_sched_get(task, &policy, &priority)) != 0)
        return -1;
    param->sched_priority = priority;
    return 0;
#else
    (void)pid;
    errno = ENOSYS;
    return -1;
#endif
}

/* スケジューリングパラメータを設定 */
static inline int sched_setparam(pid_t pid, const struct sched_param* param) {
    if (!param) {
        errno = EINVAL;
        return -1;
    }

#if defined(RIN_FREESTANDING) && defined(RIN_USERSPACE)
    intptr_t result;
    uint32_t thread_id;
    if (pid < 0) { errno = EINVAL; return -1; }
    if ((uint64_t)pid > UINT32_MAX) { errno = EOVERFLOW; return -1; }
    if (pid == 0) {
        result = __rin_syscall_posixize(
            _RIN_SCHED_SYSCALL0(SYS_GETTID));
        if (result < 0) return -1;
        if (result == 0 || (uintptr_t)result > UINT32_MAX) {
            errno = result == 0 ? ESRCH : EOVERFLOW;
            return -1;
        }
        thread_id = (uint32_t)result;
    } else {
        thread_id = (uint32_t)pid;
    }
    {
        RinThreadSchedParametersV2 parameters;
        parameters.struct_size = (uint32_t)sizeof(parameters);
        parameters.version = RIN_THREAD_SCHED_ABI_VERSION_2;
        parameters.reserved0 = 0u;
        parameters.policy = RIN_THREAD_SCHED_POLICY_KEEP_CURRENT;
        parameters.priority = 0;
        parameters.user_priority_address =
            (uint64_t)(uintptr_t)&param->sched_priority;
        result = _rin_sched_result(_RIN_SCHED_SYSCALL2(
            SYS_THREAD_SCHED_SET, thread_id, &parameters));
    }
    if (result < 0) return -1;
    if (result != 0) { errno = EIO; return -1; }
    return 0;
#elif defined(RIN_FREESTANDING) && !defined(RIN_USERSPACE)
    if (pid < 0) { errno = EINVAL; return -1; }
    void* task = rin_sched_task_get((int)pid);
    if (!task && pid == 0) {
        task = rin_sched_task_current();
    }
    if (!task) { errno = ESRCH; return -1; }
    return __rin_sched_kernel_result(
        rin_sched_task_sched_setparam(task, param->sched_priority));
#else
    (void)pid;
    errno = ENOSYS;
    return -1;
#endif
}

/* 最大優先度を取得 */
static inline int sched_get_priority_max(int policy) {
    switch (policy) {
        case SCHED_FIFO:
        case SCHED_RR:
        /* B55: DEADLINE joins the RT range (both contract tests pin
         * 1/99 with errno preserved; Linux answers 0/0 here, kept as
         * a deliberate delta so RT-aware code treats all RT policies
         * uniformly). */
        case SCHED_DEADLINE:
            return 99;
        case SCHED_OTHER:
        case SCHED_BATCH:
        case SCHED_IDLE:
            return 0;
        default:
            errno = EINVAL;
            return -1;
    }
}

/* 最小優先度を取得 */
static inline int sched_get_priority_min(int policy) {
    switch (policy) {
        case SCHED_FIFO:
        case SCHED_RR:
        /* B55: see sched_get_priority_max (DEADLINE in RT range). */
        case SCHED_DEADLINE:
            return 1;
        case SCHED_OTHER:
        case SCHED_BATCH:
        case SCHED_IDLE:
            return 0;
        default:
            errno = EINVAL;
            return -1;
    }
}

/* タイムスライスを取得 */
static inline int sched_rr_get_interval(pid_t pid, struct timespec* interval) {
    if (!interval) {
        errno = EFAULT;
        return -1;
    }
#if defined(RIN_FREESTANDING) && defined(RIN_USERSPACE)
    RinThreadSchedRrIntervalUserV1 request = {0};
    intptr_t result;
    uint32_t thread_id = pid == 0 ? 0u : (uint32_t)pid;
    if (pid < 0) { errno = EINVAL; return -1; }
    if ((uint64_t)pid > UINT32_MAX) { errno = EOVERFLOW; return -1; }
    if (thread_id == 0u) {
        result = _rin_sched_result(_RIN_SCHED_SYSCALL0(SYS_GETTID));
        if (result < 0 || result == 0 || (uintptr_t)result > UINT32_MAX) {
            if (result >= 0) errno = result == 0 ? ESRCH : EOVERFLOW;
            return -1;
        }
        thread_id = (uint32_t)result;
    }
    request.struct_size = (uint32_t)sizeof(request);
    request.version = RIN_THREAD_SCHED_RR_INTERVAL_USER_ABI_VERSION;
    request.request_magic =
        RIN_THREAD_SCHED_RR_INTERVAL_USER_REQUEST_MAGIC;
    request.time_width = (uint32_t)sizeof(time_t);
    request.long_width = (uint32_t)sizeof(long);
    request.timespec_address = (uint64_t)(uintptr_t)interval;
    result = _rin_sched_result(_RIN_SCHED_SYSCALL2(
        SYS_THREAD_SCHED_RR_INTERVAL_USER_V1, thread_id, &request));
    if (result < 0) return -1;
    if (result != 0) { errno = EIO; return -1; }
    return 0;
#elif defined(RIN_FREESTANDING) && !defined(RIN_USERSPACE)
    uint32_t milliseconds = 0u;
    int result;
    if (pid < 0) { errno = EINVAL; return -1; }
    result = platform_thread_sched_rr_interval(
        (void*)(pid == 0 ? (uintptr_t)platform_thread_current_tid()
                         : (uintptr_t)pid),
        &milliseconds);
    if (result != 0) {
        errno = result;
        return -1;
    }
    interval->tv_sec = (time_t)(milliseconds / 1000u);
    interval->tv_nsec = (long)(milliseconds % 1000u) * 1000000L;
    return 0;
#else
    (void)pid;
    errno = ENOSYS;
    return -1;
#endif
}

/* CPU affinity を取得 */
#if defined(_RIN_USE_GNU_CPU_SET)
static inline int sched_getaffinity(pid_t pid, size_t cpusetsize, cpu_set_t* mask) {
    if (!mask || cpusetsize == 0u || cpusetsize > sizeof(cpu_set_t)) {
        errno = EINVAL;
        return -1;
    }
    return _rin_sched_status(_RIN_SCHED_SYSCALL3(
        SYS_SCHED_GETAFFINITY, (uintptr_t)pid, cpusetsize,
        (uintptr_t)mask));
}

/* CPU affinity を設定 */
static inline int sched_setaffinity(pid_t pid, size_t cpusetsize, const cpu_set_t* mask) {
    if (!mask || cpusetsize == 0u || cpusetsize > sizeof(cpu_set_t)) {
        errno = EINVAL;
        return -1;
    }
    return _rin_sched_status(_RIN_SCHED_SYSCALL3(
        SYS_SCHED_SETAFFINITY, (uintptr_t)pid, cpusetsize, (uintptr_t)mask));
}
#endif

/* Process-local NUMA placement policy.  The kernel accepts only the current
 * process and validates every field, so a stale or malformed policy cannot
 * silently change another address space. */
static inline int rin_sched_get_numa_policy(RinNumaMemoryPolicyV1* policy)
{
    if (!policy) {
        errno = EINVAL;
        return -1;
    }
    return _rin_sched_status(_RIN_SCHED_SYSCALL2(
        SYS_PROCESS_NUMA_POLICY, RIN_NUMA_POLICY_OPERATION_GET,
        (uintptr_t)policy));
}

static inline int rin_sched_set_numa_policy(
    const RinNumaMemoryPolicyV1* policy)
{
    if (!policy) {
        errno = EINVAL;
        return -1;
    }
    return _rin_sched_status(_RIN_SCHED_SYSCALL2(
        SYS_PROCESS_NUMA_POLICY, RIN_NUMA_POLICY_OPERATION_SET,
        (uintptr_t)policy));
}

/* Linux set_mempolicy() is thread scoped.  Keep the older Rin process-wide
 * policy helpers above for runtimes which configure a child-process default. */
static inline int rin_sched_get_thread_numa_policy(
    RinNumaMemoryPolicyV1* policy)
{
    if (!policy) {
        errno = EINVAL;
        return -1;
    }
    return _rin_sched_status(_RIN_SCHED_SYSCALL2(
        SYS_PROCESS_NUMA_POLICY, RIN_NUMA_POLICY_OPERATION_GET_THREAD,
        (uintptr_t)policy));
}

static inline int rin_sched_set_thread_numa_policy(
    const RinNumaMemoryPolicyV1* policy)
{
    if (!policy) {
        errno = EINVAL;
        return -1;
    }
    return _rin_sched_status(_RIN_SCHED_SYSCALL2(
        SYS_PROCESS_NUMA_POLICY, RIN_NUMA_POLICY_OPERATION_SET_THREAD,
        (uintptr_t)policy));
}

static inline int rin_sched_get_numa_policy_range(
    RinNumaMemoryPolicyRangeV1* range)
{
    if (!range) {
        errno = EINVAL;
        return -1;
    }
    return _rin_sched_status(_RIN_SCHED_SYSCALL2(
        SYS_PROCESS_NUMA_POLICY, RIN_NUMA_POLICY_OPERATION_GET_RANGE,
        (uintptr_t)range));
}

static inline int rin_sched_set_numa_policy_range(
    const RinNumaMemoryPolicyRangeV1* range)
{
    if (!range) {
        errno = EINVAL;
        return -1;
    }
    return _rin_sched_status(_RIN_SCHED_SYSCALL2(
        SYS_PROCESS_NUMA_POLICY, RIN_NUMA_POLICY_OPERATION_SET_RANGE,
        (uintptr_t)range));
}

static inline int rin_sched_move_numa_pages(RinNumaMovePagesV1* request)
{
    if (!request) {
        errno = EINVAL;
        return -1;
    }
    return _rin_sched_status(_RIN_SCHED_SYSCALL2(
        SYS_PROCESS_NUMA_POLICY, RIN_NUMA_POLICY_OPERATION_MOVE_PAGES,
        (uintptr_t)request));
}

static inline long rin_sched_migrate_numa_pages(
    RinNumaMigratePagesV1* request)
{
    if (!request) {
        errno = EINVAL;
        return -1;
    }
    return _rin_sched_result(_RIN_SCHED_SYSCALL2(
        SYS_PROCESS_NUMA_POLICY, RIN_NUMA_POLICY_OPERATION_MIGRATE_PAGES,
        (uintptr_t)request));
}
static inline int rin_sched_get_numa_allowed_nodes(RinNumaNodeMaskV1* mask)
{
    if (!mask) {
        errno = EINVAL;
        return -1;
    }
    return _rin_sched_status(_RIN_SCHED_SYSCALL2(
        SYS_PROCESS_NUMA_POLICY,
        RIN_NUMA_POLICY_OPERATION_GET_ALLOWED_NODES, (uintptr_t)mask));
}

static inline int rin_sched_set_numa_allowed_nodes(
    const RinNumaNodeMaskV1* mask)
{
    if (!mask) {
        errno = EINVAL;
        return -1;
    }
    return _rin_sched_status(_RIN_SCHED_SYSCALL2(
        SYS_PROCESS_NUMA_POLICY,
        RIN_NUMA_POLICY_OPERATION_SET_ALLOWED_NODES, (uintptr_t)mask));
}

#if defined(_RIN_USE_GNU_GETCPU)
/* 現在実行中のCPU番号を取得 */
static inline int sched_getcpu(void) {
    intptr_t cpu = _rin_sched_result(_RIN_SCHED_SYSCALL0(SYS_GETCPU));
    if (cpu < 0) return -1;
    if (cpu > (intptr_t)INT_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    return (int)cpu;
}
static inline int getcpu(unsigned int* cpu, unsigned int* node) {
    return _rin_sched_status(_RIN_SCHED_SYSCALL2(
        SYS_GETCPU_V1, (uintptr_t)cpu, (uintptr_t)node));
}
#endif
#endif /* RIN_SCHED_TARGET_FUNCTIONS */

#ifdef __cplusplus
}
#endif

#undef RIN_SCHED_TARGET_FUNCTIONS
#undef RIN_SCHED_CUSTOM_SYSCALL_HOOK
#undef RIN_SCHED_HOSTED_WINDOWS

#endif /* _SCHED_H */

#endif /* hosted POSIX scheduler delegation */
#endif /* RIN_LIBC_SCHED_H */
