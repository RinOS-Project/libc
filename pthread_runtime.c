/* SPDX-License-Identifier: MIT */
/*
 * RinOS libc - pthread runtime implementation
 * libcがpthread ABIの所有者となる実装。
 */

#define _RIN_USE_GNU_CPU_SET 1
#define _RIN_USE_GNU_PTHREAD 1
#define RIN_TIME_INTERNAL 1
#define RIN_PTHREAD_RUNTIME_IMPLEMENTATION 1
#include "pthread.h"
#include "internal/pthread_cond_interrupt.h"
#include "rin_pthread_futex_policy.h"
#include "rin_thread_detach_policy.h"
#include "rin_thread_stack_policy.h"
#include "stdlib.h"
#include "string.h"
#include "unistd.h"
#include "time.h"
#include "signal.h"
#include "linux/rseq.h"
#include <rin/syscall_abi.h>
#include <rin/thread/control_abi.h>

#define CLONE_THREAD    0x00010000UL
#define CLONE_VM        0x00000100UL
#define CLONE_FS        0x00000200UL
#define CLONE_FILES     0x00000400UL
#define CLONE_SIGHAND   0x00000800UL

#define THREAD_STACK_DEFAULT (8UL * 1024UL * 1024UL)
#define THREAD_STACK_GUARD   0x1000UL
#define THREAD_PAGE_SIZE     0x1000UL

/* Keep pthread_mutex_t's public size stable.  The otherwise small `type`
 * field carries the process-shared bit alongside the POSIX mutex kind. */
#define RIN_PTHREAD_MUTEX_PSHARED_FLAG 0x100
#define RIN_PTHREAD_MUTEX_ROBUST_FLAG  0x200
#define RIN_PTHREAD_MUTEX_NOT_RECOVERABLE_FLAG 0x400
#define RIN_PTHREAD_MUTEX_PRIO_INHERIT_FLAG 0x800
#define RIN_PTHREAD_MUTEX_TYPE_MASK    0xff
#define RIN_PTHREAD_ROBUST_OWNER_MASK UINT32_C(0x3fffffff)
#define RIN_PTHREAD_ROBUST_OWNER_DIED UINT32_C(0x40000000)
#define RIN_PTHREAD_ROBUST_WAITERS UINT32_C(0x80000000)

/* The Windows host-test toolchain emulates __thread through a
 * pthread_once call, which would re-enter RinOS's own pthread_once in
 * TUs that link this runtime (and pollute futex-call accounting with its
 * one-time init wake).  A plain cell is safe on that host-only path:
 * host-test waits are single-threaded and scripted, so no second thread
 * can bump the epoch mid-wait.  Production (ELF) toolchains use real
 * TLS. */
#if defined(_WIN32)
static uint64_t g_rin_pthread_cond_signal_interrupt_epoch;
#else
static __thread uint64_t g_rin_pthread_cond_signal_interrupt_epoch;
#endif

#ifndef _RIN_PTHREAD_RUNTIME_FUTEX
#define _RIN_PTHREAD_RUNTIME_FUTEX(address, operation, value, timeout) \
    syscall(SYS_futex, address, operation, value, timeout, NULL, 0)
#endif

#ifndef _RIN_PTHREAD_RUNTIME_FUTEX_BITSET
#define _RIN_PTHREAD_RUNTIME_FUTEX_BITSET(address, operation, value, timeout, \
                                         bitset) \
    syscall(SYS_futex, address, operation, value, timeout, NULL, bitset)
#endif

#if (defined(RIN_USERSPACE) || defined(RIN_FREESTANDING)) && !defined(_WIN32)
static __thread struct rseq g_rin_pthread_rseq_area
    __attribute__((aligned(RSEQ_ALIGN)));
static __thread int g_rin_pthread_rseq_registered;

static void rin_pthread_rseq_register_current(void)
{
    if (g_rin_pthread_rseq_registered) return;
    g_rin_pthread_rseq_area.cpu_id_start =
        (uint32_t)RSEQ_CPU_ID_UNINITIALIZED;
    g_rin_pthread_rseq_area.cpu_id =
        (uint32_t)RSEQ_CPU_ID_UNINITIALIZED;
    g_rin_pthread_rseq_area.rseq_cs = 0u;
    if (syscall(SYS_rseq, &g_rin_pthread_rseq_area, RSEQ_ORIG_SIZE,
                0u, RSEQ_SIG) == 0)
        g_rin_pthread_rseq_registered = 1;
}

static void rin_pthread_rseq_unregister_current(void)
{
    if (!g_rin_pthread_rseq_registered) return;
    (void)syscall(SYS_rseq, &g_rin_pthread_rseq_area, RSEQ_ORIG_SIZE,
                  RSEQ_FLAG_UNREGISTER, RSEQ_SIG);
    g_rin_pthread_rseq_registered = 0;
}

static void rin_pthread_rseq_after_fork_child(void)
{
    g_rin_pthread_rseq_registered = 0;
    rin_pthread_rseq_register_current();
}

static void __attribute__((constructor(102))) rin_pthread_rseq_initialize(void)
{
    rin_pthread_rseq_register_current();
    (void)pthread_atfork(NULL, NULL, rin_pthread_rseq_after_fork_child);
}
#else
static void rin_pthread_rseq_register_current(void) { }
static void rin_pthread_rseq_unregister_current(void) { }
#endif

static int rin_pthread_mutexattr_is_shared(const pthread_mutexattr_t* attr) {
    return attr &&
        (attr->pshared & RIN_PTHREAD_MUTEXATTR_PSHARED_MASK) ==
            PTHREAD_PROCESS_SHARED;
}

static int rin_pthread_mutexattr_is_robust(const pthread_mutexattr_t* attr) {
    return attr &&
        (attr->pshared & RIN_PTHREAD_MUTEXATTR_ROBUST_FLAG) != 0;
}

static int rin_pthread_mutex_is_shared(const pthread_mutex_t* mutex) {
    return mutex && (mutex->type & RIN_PTHREAD_MUTEX_PSHARED_FLAG) != 0;
}

static int rin_pthread_mutex_type(const pthread_mutex_t* mutex) {
    return mutex ? (mutex->type & RIN_PTHREAD_MUTEX_TYPE_MASK) :
                   PTHREAD_MUTEX_DEFAULT;
}

static int rin_pthread_mutex_is_robust(const pthread_mutex_t* mutex) {
    return mutex && (mutex->type & RIN_PTHREAD_MUTEX_ROBUST_FLAG) != 0;
}

static int rin_pthread_mutex_is_prio_inherit(const pthread_mutex_t* mutex) {
    return mutex && (mutex->type & RIN_PTHREAD_MUTEX_PRIO_INHERIT_FLAG) != 0;
}

static int rin_pthread_mutex_uses_owner_registry(
    const pthread_mutex_t* mutex) {
    return rin_pthread_mutex_is_shared(mutex) ||
           rin_pthread_mutex_is_robust(mutex) ||
           rin_pthread_mutex_is_prio_inherit(mutex);
}

static pthread_t rin_pthread_mutex_owner_token(const pthread_mutex_t* mutex,
                                               pthread_t self) {
    if (!rin_pthread_mutex_is_shared(mutex)) return self;
#if UINTPTR_MAX > UINT32_MAX
    uintptr_t pid = (uintptr_t)(uint32_t)getpid();
    if (pid == 0u) return self;
    return (pthread_t)((pid << 32) | ((uintptr_t)self & UINT32_MAX));
#else
    /* This ABI-sized word is an expected-value witness, not the shared
     * owner identity.  The kernel registry keys that identity by generation
     * bound process and thread handles. */
    return self;
#endif
}

static int rin_pthread_mutex_futex_operation(const pthread_mutex_t* mutex,
                                              int operation) {
    return operation | (rin_pthread_mutex_is_shared(mutex) ? 0 :
                        FUTEX_PRIVATE_FLAG);
}

static int rin_pthread_cond_futex_operation(const pthread_cond_t* cond,
                                             int operation) {
    return operation |
        (cond && cond->pshared == PTHREAD_PROCESS_SHARED ? 0 :
         FUTEX_PRIVATE_FLAG);
}

static int rin_pthread_mutex_robust_owner_id(pthread_mutex_t* mutex,
                                             pthread_t owner,
                                             uint32_t* owner_id_out) {
    long result;
    if (!mutex || !owner_id_out) return EINVAL;
    result = syscall(SYS_futex, &mutex->locked,
                     FUTEX_RIN_ROBUST_REGISTER |
                         (rin_pthread_mutex_is_prio_inherit(mutex)
                              ? FUTEX_RIN_PI_FLAG : 0) |
                         (rin_pthread_mutex_is_prio_inherit(mutex) &&
                          rin_pthread_mutex_is_robust(mutex)
                              ? FUTEX_RIN_PI_ROBUST_FLAG : 0) |
                         (rin_pthread_mutex_is_shared(mutex) ? 0 :
                          FUTEX_PRIVATE_FLAG),
                     (uintptr_t)&mutex->owner, (void*)(uintptr_t)owner,
                     NULL, 0);
    if (result < 0) {
        if (result == -1 && errno > 0 && errno <= 4095) return errno;
        if (result < -1 && -result <= 4095) return (int)-result;
        return EIO;
    }
    if (result == 0 || (uint64_t)result > RIN_PTHREAD_ROBUST_OWNER_MASK)
        return EIO;
    *owner_id_out = (uint32_t)result;
    return 0;
}

static void rin_pthread_mutex_robust_owner_release(pthread_mutex_t* mutex,
                                                    pthread_t owner) {
    if (!mutex) return;
    (void)syscall(SYS_futex, &mutex->locked,
                  FUTEX_RIN_ROBUST_UNREGISTER |
                      (rin_pthread_mutex_is_prio_inherit(mutex)
                           ? FUTEX_RIN_PI_FLAG : 0) |
                      (rin_pthread_mutex_is_prio_inherit(mutex) &&
                       rin_pthread_mutex_is_robust(mutex)
                           ? FUTEX_RIN_PI_ROBUST_FLAG : 0) |
                      (rin_pthread_mutex_is_shared(mutex) ? 0 :
                       FUTEX_PRIVATE_FLAG),
                  (uintptr_t)&mutex->owner, (void*)(uintptr_t)owner,
                  NULL, 0);
}

static int rin_pthread_mutex_robust_lock(pthread_mutex_t* mutex,
                                        pthread_t owner, int type,
                                        int try_only,
                                        const struct timespec* abstime,
                                        clockid_t clock_id) {
    struct timespec checked_abstime;
    const struct timespec* wait_deadline = abstime;
    int deadline_checked = 0;
    uint32_t owner_id;
    int timed_out = 0;
    int register_error = rin_pthread_mutex_robust_owner_id(
        mutex, owner, &owner_id);
    if (register_error != 0) return register_error;
    for (;;) {
        uint32_t state = __atomic_load_n((uint32_t*)&mutex->locked,
                                         __ATOMIC_ACQUIRE);
        uint32_t current_owner = state & RIN_PTHREAD_ROBUST_OWNER_MASK;
        if ((__atomic_load_n(&mutex->type, __ATOMIC_ACQUIRE) &
             RIN_PTHREAD_MUTEX_NOT_RECOVERABLE_FLAG) != 0) {
            rin_pthread_mutex_robust_owner_release(mutex, owner);
            return ENOTRECOVERABLE;
        }
        if (current_owner == owner_id) {
            if (type == PTHREAD_MUTEX_RECURSIVE) {
                if (mutex->recursion == __INT_MAX__) return EAGAIN;
                mutex->recursion++;
                return 0;
            }
            if (type == PTHREAD_MUTEX_ERRORCHECK) return EDEADLK;
            if (try_only || timed_out)
                return timed_out ? ETIMEDOUT : EBUSY;
        }
        /* A non-robust process-shared mutex remains unavailable after its
         * owner exits.  Keep the owner-died marker so a recycled task ID
         * cannot turn that stale lock into recursive ownership. */
        if (current_owner == 0u &&
            !((state & RIN_PTHREAD_ROBUST_OWNER_DIED) != 0u &&
              rin_pthread_mutex_is_shared(mutex) &&
              !rin_pthread_mutex_is_robust(mutex))) {
            uint32_t desired = (state & (RIN_PTHREAD_ROBUST_OWNER_DIED |
                                         RIN_PTHREAD_ROBUST_WAITERS)) |
                               owner_id;
            if (__atomic_compare_exchange_n((uint32_t*)&mutex->locked,
                                            &state, desired, 0,
                                            __ATOMIC_ACQUIRE,
                                            __ATOMIC_RELAXED)) {
                __rin_pthread_mutex_owner_store(mutex, owner);
                mutex->recursion = 1;
                if (rin_pthread_mutex_is_prio_inherit(mutex)) {
                    uint32_t refreshed_owner_id = 0u;
                    (void)rin_pthread_mutex_robust_owner_id(
                        mutex, owner, &refreshed_owner_id);
                }
                return (desired & RIN_PTHREAD_ROBUST_OWNER_DIED) != 0u
                    ? EOWNERDEAD : 0;
            }
            continue;
        }
        if (try_only || timed_out) {
            rin_pthread_mutex_robust_owner_release(mutex, owner);
            return timed_out ? ETIMEDOUT : EBUSY;
        }
        if (abstime && !deadline_checked) {
            int deadline_error = _rin_time_snapshot_user_timespec(
                clock_id, abstime, &checked_abstime);
            if (deadline_error != 0) {
                rin_pthread_mutex_robust_owner_release(mutex, owner);
                return deadline_error;
            }
            wait_deadline = &checked_abstime;
            deadline_checked = 1;
        }
        if ((state & RIN_PTHREAD_ROBUST_WAITERS) == 0u) {
            uint32_t expected = state;
            uint32_t desired = state | RIN_PTHREAD_ROBUST_WAITERS;
            if (!__atomic_compare_exchange_n((uint32_t*)&mutex->locked,
                                             &expected, desired, 0,
                                             __ATOMIC_ACQ_REL,
                                             __ATOMIC_ACQUIRE))
                continue;
            state = desired;
        }
        {
            long wait_result;
            if (wait_deadline) {
                wait_result = _RIN_PTHREAD_RUNTIME_FUTEX_BITSET(
                    &mutex->locked,
                    rin_pthread_mutex_futex_operation(
                        mutex, FUTEX_WAIT_BITSET |
                            (clock_id == CLOCK_REALTIME
                                 ? FUTEX_CLOCK_REALTIME : 0)),
                    (int)state, wait_deadline, FUTEX_BITSET_MATCH_ANY);
            } else {
                wait_result = _RIN_PTHREAD_RUNTIME_FUTEX(
                    &mutex->locked,
                    rin_pthread_mutex_futex_operation(mutex, FUTEX_WAIT),
                    (int)state, NULL);
            }
            int wait_error = rin_pthread_futex_wait_error(wait_result,
                                                           errno);
            if (wait_error == ETIMEDOUT && wait_deadline) {
                /* An unlock can race with the deadline; retry acquisition
                 * before deciding that the timed operation has failed. */
                timed_out = 1;
                continue;
            }
            if (wait_deadline && (wait_error == 0 || wait_error == EINTR)) {
                /* Re-enter the checked-copy futex with the same expected
                 * state before retrying acquisition. It waits if the state
                 * is unchanged, returns EAGAIN if it changed before the
                 * deadline, and returns ETIMEDOUT if scheduling crossed the
                 * deadline. */
                do {
                    wait_result = _RIN_PTHREAD_RUNTIME_FUTEX_BITSET(
                        &mutex->locked,
                        rin_pthread_mutex_futex_operation(
                            mutex, FUTEX_WAIT_BITSET |
                                (clock_id == CLOCK_REALTIME
                                     ? FUTEX_CLOCK_REALTIME : 0)),
                        (int)state, wait_deadline,
                        FUTEX_BITSET_MATCH_ANY);
                    /* EAGAIN (state changed) is folded into 0 by the shared
                     * policy; detect it from the raw errno so the recheck
                     * returns instead of re-waiting on a changed word. */
                    if (wait_result == -1 && errno == EAGAIN) {
                        wait_error = EAGAIN;
                        break;
                    }
                    wait_error = rin_pthread_futex_wait_error(
                        wait_result, errno);
                } while (wait_error == 0 || wait_error == EINTR);
                if (wait_error == ETIMEDOUT) {
                    timed_out = 1;
                    continue;
                }
                if (wait_error != EAGAIN) {
                    rin_pthread_mutex_robust_owner_release(mutex, owner);
                    return wait_error != 0 ? wait_error : EIO;
                }
                continue;
            }
            if (wait_error == EINTR || wait_error == EAGAIN) continue;
            if (wait_error != 0) {
                rin_pthread_mutex_robust_owner_release(mutex, owner);
                return wait_error;
            }
        }
    }
}

#ifndef _RIN_PTHREAD_RUNTIME_CLONE
#define _RIN_PTHREAD_RUNTIME_CLONE(flags, start, argument, stack, size, guard) \
    _syscall6((uintptr_t)SYS_CLONE, (uintptr_t)(flags), (uintptr_t)(start), \
              (uintptr_t)(argument), (uintptr_t)(stack), (uintptr_t)(size), \
              (uintptr_t)(guard))
#endif

#ifndef _RIN_PTHREAD_RUNTIME_DETACH
#define _RIN_PTHREAD_RUNTIME_DETACH(thread) \
    _syscall1((uintptr_t)SYS_THREAD_DETACH, (uintptr_t)(thread))
#endif

#ifndef _RIN_PTHREAD_RUNTIME_MMAP
#define _RIN_PTHREAD_RUNTIME_MMAP(address, length, protection, flags) \
    _syscall4((uintptr_t)SYS_MMAP, (uintptr_t)(address), (uintptr_t)(length), \
              (uintptr_t)(protection), (uintptr_t)(flags))
#endif

#ifndef _RIN_PTHREAD_RUNTIME_MPROTECT
#define _RIN_PTHREAD_RUNTIME_MPROTECT(address, length, protection) \
    _syscall3((uintptr_t)SYS_MPROTECT, (uintptr_t)(address), (uintptr_t)(length), \
              (uintptr_t)(protection))
#endif

#ifndef _RIN_PTHREAD_RUNTIME_MUNMAP
#define _RIN_PTHREAD_RUNTIME_MUNMAP(address, length) \
    _syscall2((uintptr_t)SYS_MUNMAP, (uintptr_t)(address), (uintptr_t)(length))
#endif

#ifndef _RIN_PTHREAD_RUNTIME_JOIN
#define _RIN_PTHREAD_RUNTIME_JOIN(thread) \
    _syscall1((uintptr_t)SYS_THREAD_JOIN, (uintptr_t)(thread))
#endif

#ifndef _RIN_PTHREAD_RUNTIME_JOIN_TRY
#define _RIN_PTHREAD_RUNTIME_JOIN_TRY(thread) \
    _syscall1((uintptr_t)SYS_THREAD_JOIN_TRY_V1, (uintptr_t)(thread))
#endif

#ifndef _RIN_PTHREAD_JOIN_CLOCK
#define _RIN_PTHREAD_JOIN_CLOCK(clock_id, value) \
    clock_gettime((clockid_t)(clock_id), (value))
#endif

#ifndef _RIN_PTHREAD_JOIN_SNAPSHOT
#define _RIN_PTHREAD_JOIN_SNAPSHOT(clock_id, value, snapshot) \
    _rin_time_snapshot_user_timespec((clock_id), (value), (snapshot))
#endif

#ifndef _RIN_PTHREAD_RUNTIME_SELF
#define _RIN_PTHREAD_RUNTIME_SELF() pthread_self()
#endif

/* Cancellation points in blocking waits.  Host tests override this to
 * observe delivery without unwinding out of the test process. */
#ifndef _RIN_PTHREAD_RUNTIME_TESTCANCEL
#define _RIN_PTHREAD_RUNTIME_TESTCANCEL() pthread_testcancel()
#endif

#define PROT_NONE      0x00
#define PROT_READ      0x01
#define PROT_WRITE     0x02

#define MAP_PRIVATE    0x02
#define MAP_ANONYMOUS  0x20
#define MAP_STACK      0x20000

typedef struct {
    pthread_t tid;
    void* alloc_base;
    uintptr_t alloc_size;
    int alloc_kind; /* 1=mmap */
    int detached;
    int reserved;
} rin_thread_stack_rec_t;

enum {
    RIN_THREAD_ALLOC_NONE = 0,
    RIN_THREAD_ALLOC_MMAP = 1
};

#define RIN_THREAD_STACK_REC_MAX 256
static rin_thread_stack_rec_t g_thread_stack_recs[RIN_THREAD_STACK_REC_MAX];
static volatile unsigned int g_thread_stack_lock = 0;

/* pthread_tls.c で定義 */
extern void __pthread_run_destructors(void);
/* rin_atexit_registry.inc で定義 */
extern void __rin_cxa_thread_finalize(void);
/* The stdio owner is optional in small runtimes. When linked, release any
 * FILE locks left by the exiting thread after its TLS destructors run. */
extern void rin_stdio_thread_exit_cleanup(void) __attribute__((weak));
void rin_log(const char* msg);

typedef struct {
    void* (*start_routine)(void*);
    void* arg;
    volatile int start_release;
    int start_error;
    uint32_t references;
} rin_thread_start_record_t;

static uintptr_t rin_align_up_word(uintptr_t value, uintptr_t align) {
    return (value + align - (uintptr_t)1) & ~(align - (uintptr_t)1);
}

static int rin_pthread_syscall_error(intptr_t result) {
    if (result >= 0 || result < -(intptr_t)4095) return EIO;
    return (int)-result;
}

static void rin_thread_stack_lock_acquire(void) {
    while (__sync_lock_test_and_set(&g_thread_stack_lock, 1U)) {
        (void)_syscall0((uintptr_t)SYS_SCHED_YIELD);
    }
}

static void rin_thread_stack_lock_release(void) {
    __sync_lock_release(&g_thread_stack_lock);
}

static rin_thread_stack_rec_t* rin_thread_stack_find_locked(pthread_t tid) {
    for (unsigned int i = 0; i < RIN_THREAD_STACK_REC_MAX; i++) {
        if (g_thread_stack_recs[i].tid == tid) {
            return &g_thread_stack_recs[i];
        }
    }
    return NULL;
}

/* Reserve bookkeeping before clone publishes a child.  The fixed registry is
 * intentionally bounded, but exhaustion must fail pthread_create before the
 * child can run and before an owned stack becomes untracked. */
static rin_thread_stack_rec_t* rin_thread_stack_reserve(void) {
    rin_thread_stack_rec_t* rec = NULL;

    rin_thread_stack_lock_acquire();
    for (unsigned int i = 0; i < RIN_THREAD_STACK_REC_MAX; i++) {
        if (g_thread_stack_recs[i].tid == 0 &&
            !g_thread_stack_recs[i].reserved) {
            rec = &g_thread_stack_recs[i];
            rec->reserved = 1;
            break;
        }
    }
    rin_thread_stack_lock_release();
    return rec;
}

static void rin_thread_stack_release_reservation(
    rin_thread_stack_rec_t* rec) {
    if (!rec) return;

    rin_thread_stack_lock_acquire();
    if (rec->reserved && rec->tid == 0) {
        rec->alloc_base = NULL;
        rec->alloc_size = 0;
        rec->alloc_kind = RIN_THREAD_ALLOC_NONE;
        rec->detached = 0;
        rec->reserved = 0;
    }
    rin_thread_stack_lock_release();
}

static int rin_thread_stack_publish_reservation(
    rin_thread_stack_rec_t* rec, pthread_t tid, void* alloc_base,
    uintptr_t alloc_size, int alloc_kind, int detached) {
    int published = 0;

    if (!rec || tid == 0 || !alloc_base || alloc_size == 0 ||
        alloc_kind == RIN_THREAD_ALLOC_NONE)
        return -1;

    rin_thread_stack_lock_acquire();
    if (rec->reserved && rec->tid == 0) {
        rec->alloc_base = alloc_base;
        rec->alloc_size = alloc_size;
        rec->alloc_kind = alloc_kind;
        rec->detached = detached;
        rec->tid = tid;
        rec->reserved = 0;
        published = 1;
    }
    rin_thread_stack_lock_release();
    return published ? 0 : -1;
}

static int rin_thread_name_copy(char destination[16], const char* source) {
    unsigned int index;

    if (!source) return EINVAL;
    for (index = 0; index < 16u; ++index) {
        char ch = source[index];
        if (ch == '\0') {
            destination[index] = '\0';
            return 0;
        }
        destination[index] = ch;
    }
    return ERANGE;
}

static int rin_thread_stack_take(pthread_t tid, void** alloc_base,
                                 uintptr_t* alloc_size, int* alloc_kind,
                                 int* detached) {
    int found = 0;
    if (alloc_base) *alloc_base = NULL;
    if (alloc_size) *alloc_size = 0;
    if (alloc_kind) *alloc_kind = RIN_THREAD_ALLOC_NONE;
    if (detached) *detached = 0;

    if (tid == 0) return -1;

    rin_thread_stack_lock_acquire();
    rin_thread_stack_rec_t* rec = rin_thread_stack_find_locked(tid);
    if (rec) {
        if (alloc_base) *alloc_base = rec->alloc_base;
        if (alloc_size) *alloc_size = rec->alloc_size;
        if (alloc_kind) *alloc_kind = rec->alloc_kind;
        if (detached) *detached = rec->detached;
        rec->tid = 0;
        rec->alloc_base = NULL;
        rec->alloc_size = 0;
        rec->alloc_kind = RIN_THREAD_ALLOC_NONE;
        rec->detached = 0;
        rec->reserved = 0;
        found = 1;
    }
    rin_thread_stack_lock_release();

    return found ? 0 : -1;
}

static int rin_pthread_setname_np_impl(pthread_t thread, const char* name) {
    char candidate[16] = {0};
    RinThreadNameCallV1 request;
    intptr_t result;
    int validation;

    if (thread == 0) return ESRCH;
    validation = rin_thread_name_copy(candidate, name);
    if (validation != 0) return validation;
    for (size_t index = 0u; index < sizeof(request); ++index)
        ((unsigned char*)&request)[index] = 0u;
    request.struct_size = (uint32_t)sizeof(request);
    request.version = RIN_THREAD_NAME_CALL_VERSION;
    request.operation = RIN_THREAD_NAME_OPERATION_SET;
    request.thread_id = (uint64_t)thread;
    for (size_t index = 0u; index < sizeof(candidate); ++index)
        request.name[index] = candidate[index];
    result = _RIN_PTHREAD_NAME_SYSCALL1(SYS_THREAD_NAME_CALL, &request);
    return _rin_pthread_error_from_result(result);
}

int pthread_setname_np(pthread_t thread, const char* name) {
    int saved_errno = errno;
    int result = rin_pthread_setname_np_impl(thread, name);
    errno = saved_errno;
    return result;
}

static int rin_pthread_getname_np_impl(pthread_t thread, char* name,
                                       size_t length) {
    RinThreadNameCallV1 request;
    intptr_t result;
    size_t terminator = RIN_THREAD_NAME_CAPACITY;

    if (!name) return EINVAL;
    if (length == 0u) return ERANGE;
    if (thread == 0) return ESRCH;
    for (size_t index = 0u; index < sizeof(request); ++index)
        ((unsigned char*)&request)[index] = 0u;
    request.struct_size = (uint32_t)sizeof(request);
    request.version = RIN_THREAD_NAME_CALL_VERSION;
    request.operation = RIN_THREAD_NAME_OPERATION_GET;
    request.thread_id = (uint64_t)thread;
    result = _RIN_PTHREAD_NAME_SYSCALL1(SYS_THREAD_NAME_CALL, &request);
    {
        int error = _rin_pthread_error_from_result(result);
        if (error != 0) return error;
    }
    if (request.struct_size != sizeof(request) ||
        request.version != RIN_THREAD_NAME_CALL_VERSION ||
        request.operation != RIN_THREAD_NAME_OPERATION_GET ||
        request.thread_id != (uint64_t)thread || request.reserved[0] != 0u ||
        request.reserved[1] != 0u)
        return EIO;
    for (size_t index = 0u; index < RIN_THREAD_NAME_CAPACITY; ++index) {
        if (request.name[index] == '\0') {
            terminator = index;
            break;
        }
    }
    if (terminator == RIN_THREAD_NAME_CAPACITY) return EIO;
    for (size_t index = terminator + 1u;
         index < RIN_THREAD_NAME_CAPACITY; ++index) {
        if (request.name[index] != '\0') return EIO;
    }
    if (length <= terminator) return ERANGE;
    for (size_t index = 0u; index <= terminator; ++index)
        name[index] = request.name[index];
    return 0;
}

int pthread_getname_np(pthread_t thread, char* name, size_t length) {
    int saved_errno = errno;
    int result = rin_pthread_getname_np_impl(thread, name, length);
    errno = saved_errno;
    return result;
}

void __rin_pthread_run_exit_destructors(void) {
    /* Itanium C++ ABI thread_local objects precede POSIX TSD cleanup. */
    __rin_cxa_thread_finalize();
    __pthread_run_destructors();
    if (rin_stdio_thread_exit_cleanup)
        rin_stdio_thread_exit_cleanup();
}

/* スレッド終了ラッパー: デストラクタ反復 → SYS_THREAD_EXIT */
void pthread_exit(void* retval) {
    pthread_t self = _RIN_PTHREAD_RUNTIME_SELF();
    rin_pthread_cancel_run_cleanups(self);
    rin_pthread_cancel_exit(self, retval);
    __rin_pthread_run_exit_destructors();
    rin_pthread_rseq_unregister_current();
#if defined(__x86_64__) || defined(_M_X64)
    __asm__ volatile(
        "xor %%rdi, %%rdi\n"
        "mov %0, %%rax\n"
        "syscall\n"
        "ud2\n"
        :: "i"(SYS_THREAD_EXIT)
        : "rdi", "rax", "rcx", "r11", "memory"
    );
#else
    __asm__ volatile(
        "xor %%ebx, %%ebx\n"
        "mov %0, %%eax\n"
        "int $0x80\n"
        "ud2\n"
        :: "i"(SYS_THREAD_EXIT)
        : "eax", "ebx", "memory"
    );
#endif
    __builtin_unreachable();
}

static void __thread_exit_wrapper(void* retval);

/* start_routine が return した時に __thread_exit_wrapper を呼ぶ */
static void __attribute__((naked, used)) __thread_exit_trampoline(void) {
    __asm__ volatile(
        "call __thread_exit_wrapper\n"
        "ud2\n"
    );
}

static void rin_pthread_start_record_release_ref(
    rin_thread_start_record_t* record) {
    if (record &&
        __atomic_fetch_sub(&record->references, 1u,
                           __ATOMIC_ACQ_REL) == 1u) {
        free(record);
    }
}

static void* __attribute__((used)) __pthread_thread_bootstrap(void* raw_arg) {
    rin_thread_start_record_t* start = (rin_thread_start_record_t*)raw_arg;
    void* (*start_routine)(void*) = NULL;
    void* start_arg = NULL;
    void* result = NULL;
    int start_error = 0;

    rin_pthread_rseq_register_current();
    (void)rin_pthread_cancel_register(_RIN_PTHREAD_RUNTIME_SELF());

    if (start) {
        while (__atomic_load_n(&start->start_release, __ATOMIC_ACQUIRE) == 0) {
            (void)_RIN_PTHREAD_RUNTIME_FUTEX(
                &start->start_release, FUTEX_WAIT_PRIVATE, 0, NULL);
        }
        start_error = __atomic_load_n(&start->start_error, __ATOMIC_ACQUIRE);
        if (start_error == 0) {
            start_routine = start->start_routine;
            start_arg = start->arg;
        }
        rin_pthread_start_record_release_ref(start);
        if (start_error != 0) {
            __thread_exit_wrapper(NULL);
            __builtin_unreachable();
        }
    }

    if (start_routine) {
        result = start_routine(start_arg);
    }

    __thread_exit_wrapper(result);
    __builtin_unreachable();
}

static void __attribute__((used)) __thread_exit_wrapper(void* retval) {
    pthread_exit(retval);
}

static int rin_pthread_detach_created(pthread_t thread) {
    intptr_t detach_result = _RIN_PTHREAD_RUNTIME_DETACH(thread);
    enum rin_thread_detach_outcome detach_outcome =
        rin_thread_detach_classify(detach_result);
    if (detach_outcome == RIN_THREAD_DETACH_INVALID)
        return rin_pthread_syscall_error(detach_result);

    /* Detached stack VMAs become kernel-owned.  Drop userspace bookkeeping
     * before allowing the child to leave its start gate. */
    rin_pthread_cancel_set_detached(thread);
    (void)rin_thread_stack_take(thread, NULL, NULL, NULL, NULL);
    return 0;
}

static void rin_pthread_start_release(rin_thread_start_record_t* record,
                                      int start_error) {
    __atomic_store_n(&record->start_error, start_error, __ATOMIC_RELAXED);
    __atomic_store_n(&record->start_release, 1, __ATOMIC_RELEASE);
    (void)_RIN_PTHREAD_RUNTIME_FUTEX(
        &record->start_release, FUTEX_WAKE_PRIVATE, 1, NULL);
    rin_pthread_start_record_release_ref(record);
}

static int rin_pthread_create_impl(pthread_t* thread,
                                   const pthread_attr_t* attr,
                                   void* (*start_routine)(void*), void* arg) {
    void* stack_usable_base = NULL;
    uintptr_t stack_usable_size = 0;
    uintptr_t stack_guard_size = 0;
    void* alloc_base = NULL;
    uintptr_t alloc_size = 0;
    int alloc_kind = RIN_THREAD_ALLOC_NONE;
    int caller_stack = attr && attr->stackaddr != NULL;
    int schedule_policy = SCHED_OTHER;
    int stack_error = EAGAIN;
    struct sched_param schedule_param = {0};
    uintptr_t requested_stack = THREAD_STACK_DEFAULT;
    uintptr_t requested_guard = THREAD_STACK_GUARD;

    if (!thread || !start_routine) return EINVAL;

    if (attr) {
        if (attr->detachstate != PTHREAD_CREATE_JOINABLE &&
            attr->detachstate != PTHREAD_CREATE_DETACHED)
            return EINVAL;
        if (attr->scope != PTHREAD_SCOPE_SYSTEM) return ENOTSUP;
        if (attr->guardsize >
            SIZE_MAX - (size_t)(THREAD_PAGE_SIZE - 1UL))
            return EINVAL;
        requested_guard = (uintptr_t)attr->guardsize;
        if (attr->inheritsched == PTHREAD_EXPLICIT_SCHED) {
            if (!_rin_pthread_sched_policy_supported(attr->schedpolicy))
                return attr->schedpolicy == SCHED_DEADLINE ? ENOTSUP : EINVAL;
            if (!_rin_sched_policy_priority_valid(attr->schedpolicy,
                                                  attr->sched_priority))
                return EINVAL;
            schedule_policy = attr->schedpolicy;
            schedule_param.sched_priority = attr->sched_priority;
        } else if (attr->inheritsched == PTHREAD_INHERIT_SCHED) {
            int schedule_result = pthread_getschedparam(
                _RIN_PTHREAD_RUNTIME_SELF(), &schedule_policy,
                &schedule_param);
            if (schedule_result != 0) return schedule_result;
            if (!_rin_pthread_sched_policy_supported(schedule_policy))
                return schedule_policy == SCHED_DEADLINE ? ENOTSUP : EINVAL;
            if (!_rin_sched_policy_priority_valid(
                    schedule_policy, schedule_param.sched_priority))
                return EINVAL;
        } else {
            return EINVAL;
        }
    } else {
        int schedule_result = pthread_getschedparam(
            _RIN_PTHREAD_RUNTIME_SELF(), &schedule_policy, &schedule_param);
        if (schedule_result != 0) return schedule_result;
        if (!_rin_pthread_sched_policy_supported(schedule_policy))
            return schedule_policy == SCHED_DEADLINE ? ENOTSUP : EINVAL;
        if (!_rin_sched_policy_priority_valid(
                schedule_policy, schedule_param.sched_priority))
            return EINVAL;
    }

    if (caller_stack) {
        /* A caller-provided stack is a bounded object: never enlarge its
         * declared extent to the runtime's preferred allocation minimum. */
        if (attr->stacksize < PTHREAD_STACK_MIN) return EINVAL;
        requested_stack = (uintptr_t)attr->stacksize;
        if (requested_stack >
            UINTPTR_MAX - (uintptr_t)attr->stackaddr)
            return EINVAL;
    } else if (attr && attr->stacksize > 0) {
        if (attr->stacksize < PTHREAD_STACK_MIN) return EINVAL;
        requested_stack = (uintptr_t)attr->stacksize;
    }
    if (!caller_stack) {
        if (requested_stack < PTHREAD_STACK_MIN ||
            requested_stack > (UINTPTR_MAX - (THREAD_PAGE_SIZE - 1UL)) ||
            requested_guard > (UINTPTR_MAX - (THREAD_PAGE_SIZE - 1UL))) {
            return EINVAL;
        }
        requested_stack = rin_align_up_word(requested_stack, THREAD_PAGE_SIZE);
        stack_guard_size = rin_align_up_word(requested_guard,
                                              THREAD_PAGE_SIZE);
    } else {
        /* A caller-provided stack is already a bounded mapping owned by the
         * caller; the pthread runtime must not reserve or protect its prefix. */
        stack_guard_size = 0u;
    }

    if (caller_stack) {
        stack_usable_base = attr->stackaddr;
        stack_usable_size = requested_stack;
#if defined(__x86_64__) || defined(_M_X64)
        {
            uintptr_t ignored_top = 0;
            if (!rin_thread_stack_top_checked((uintptr_t)stack_usable_base,
                                              (size_t)stack_usable_size,
                                              &ignored_top)) {
                return EINVAL;
            }
        }
#endif
    }

    if (!stack_usable_base) {
        /* Threads must use a dedicated stack VM region with guard pages.
         * Physical backing still comes from the kernel page allocator, but
         * the logical owner remains the thread stack, never malloc/free. */
        uintptr_t total_map;
        if (requested_stack > (UINTPTR_MAX - stack_guard_size)) {
            return EINVAL;
        }
        total_map = requested_stack + stack_guard_size;
        intptr_t map_result = _RIN_PTHREAD_RUNTIME_MMAP(
            0, total_map, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK);
        if (map_result >= 0 && map_result != 0) {
            void* map_base = (void*)(uintptr_t)map_result;
            intptr_t protection_result = _RIN_PTHREAD_RUNTIME_MPROTECT(
                (uintptr_t)((unsigned char*)map_base + stack_guard_size),
                requested_stack, PROT_READ | PROT_WRITE);
            if (protection_result >= 0) {
                alloc_base = map_base;
                alloc_size = total_map;
                alloc_kind = RIN_THREAD_ALLOC_MMAP;
                stack_usable_base = (void*)((unsigned char*)map_base +
                                            stack_guard_size);
                stack_usable_size = requested_stack;

#if defined(__x86_64__) || defined(_M_X64)
                {
                    uintptr_t ignored_top = 0;
                    if (!rin_thread_stack_top_checked((uintptr_t)stack_usable_base,
                                                      (size_t)stack_usable_size,
                                                      &ignored_top)) {
                        (void)_RIN_PTHREAD_RUNTIME_MUNMAP((uintptr_t)map_base,
                                                          total_map);
                        alloc_base = NULL;
                        alloc_size = 0;
                        alloc_kind = RIN_THREAD_ALLOC_NONE;
                        stack_usable_base = NULL;
                        stack_usable_size = 0;
                        stack_guard_size = 0;
                    }
                }
#endif
            } else {
                int protection_error =
                    rin_pthread_syscall_error(protection_result);
                if (protection_error != 0)
                    stack_error = protection_error;
                static const char digits[] = "0123456789ABCDEF";
                char message[] =
                    "[PTHREAD] stack mprotect failed result=0x0000000000000000\n";
                uint64_t raw_result = (uint64_t)protection_result;
                for (uint32_t index = 0u; index < 16u; ++index) {
                    uint32_t shift = 60u - index * 4u;
                    message[41u + index] = digits[
                        (raw_result >> shift) & UINT64_C(0x0f)];
                }
                rin_log(message);
                (void)_RIN_PTHREAD_RUNTIME_MUNMAP((uintptr_t)map_base, total_map);
            }
        } else {
            stack_error = map_result < 0
                ? rin_pthread_syscall_error(map_result) : ENOMEM;
            rin_log("[PTHREAD] stack mmap failed\n");
        }
    }

    if (!stack_usable_base || stack_usable_size < 32) {
        if (alloc_kind == RIN_THREAD_ALLOC_MMAP) {
            (void)_RIN_PTHREAD_RUNTIME_MUNMAP((uintptr_t)alloc_base, alloc_size);
        }
        return stack_error;
    }

    /* Private anonymous mmap stacks are zero-filled by the VMM on demand:
     * untouched pages map the pinned zero page and writes use zeroed COW
     * pages.  Do not fault in the full stack before the new thread runs. */
    {
        uintptr_t stack_top = 0;
        uintptr_t record_addr = 0;
        rin_thread_start_record_t* record = NULL;
        rin_thread_stack_rec_t* stack_rec = NULL;
#if defined(__x86_64__) || defined(_M_X64)
        {
            uintptr_t checked_top = 0;
            if (!rin_thread_stack_top_checked((uintptr_t)stack_usable_base,
                                              (size_t)stack_usable_size,
                                              &checked_top)) {
                if (alloc_kind == RIN_THREAD_ALLOC_MMAP) {
                    (void)_RIN_PTHREAD_RUNTIME_MUNMAP((uintptr_t)alloc_base,
                                                      alloc_size);
                }
                return EINVAL;
            }
            stack_top = checked_top;
        }
#else
        stack_top = (((uintptr_t)stack_usable_base + stack_usable_size) &
                     ~(uintptr_t)0xFULL);
#endif
        if (alloc_kind != RIN_THREAD_ALLOC_NONE) {
            stack_rec = rin_thread_stack_reserve();
            if (!stack_rec) {
                (void)_RIN_PTHREAD_RUNTIME_MUNMAP((uintptr_t)alloc_base,
                                                  alloc_size);
                return EAGAIN;
            }
        }
        record = (rin_thread_start_record_t*)malloc(sizeof(*record));
        if (!record) {
            rin_thread_stack_release_reservation(stack_rec);
            if (alloc_kind == RIN_THREAD_ALLOC_MMAP) {
                (void)_RIN_PTHREAD_RUNTIME_MUNMAP((uintptr_t)alloc_base,
                                                  alloc_size);
            }
            return ENOMEM;
        }
        record_addr = (uintptr_t)record;
        record->start_routine = start_routine;
        record->arg = arg;
        record->start_release = 0;
        record->start_error = 0;
        record->references = 2u;
        *(uintptr_t*)(uintptr_t)(stack_top - sizeof(uintptr_t)) =
            (uintptr_t)__thread_exit_trampoline;

        uintptr_t flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD;
        intptr_t ret = _RIN_PTHREAD_RUNTIME_CLONE(
            flags,
            (uintptr_t)__pthread_thread_bootstrap,
            record_addr,
            (uintptr_t)stack_usable_base,
            stack_usable_size,
            stack_guard_size);
        if (ret <= 0) {
            int err = rin_pthread_syscall_error(ret);
            rin_log("[PTHREAD] clone failed\n");
            free(record);
            rin_thread_stack_release_reservation(stack_rec);
            if (alloc_kind == RIN_THREAD_ALLOC_MMAP) {
                (void)_RIN_PTHREAD_RUNTIME_MUNMAP((uintptr_t)alloc_base, alloc_size);
            }
            return err;
        }

        pthread_t created_thread = (pthread_t)ret;
        int create_error =
            rin_pthread_cancel_register_created(created_thread);
        int stack_record_published = stack_rec == NULL;
        if (stack_rec) {
            if (rin_thread_stack_publish_reservation(
                    stack_rec, created_thread, alloc_base, alloc_size,
                    alloc_kind, 0) == 0) {
                stack_record_published = 1;
            } else {
                rin_thread_stack_release_reservation(stack_rec);
                stack_rec = NULL;
                if (create_error == 0) create_error = EAGAIN;
            }
        }
        if (create_error == 0) {
            create_error = pthread_setschedparam(created_thread,
                                                  schedule_policy,
                                                  &schedule_param);
        }
        if (create_error == 0 && attr && attr->affinity_set != 0u) {
            if (attr->affinity_set != 1u || attr->affinity_size == 0u ||
                attr->affinity_size > sizeof(attr->affinity_mask)) {
                create_error = EINVAL;
            } else {
                create_error = pthread_setaffinity_np(
                    created_thread, attr->affinity_size,
                    (const cpu_set_t*)attr->affinity_mask);
            }
        }
        if (create_error == 0 && attr &&
            attr->detachstate == PTHREAD_CREATE_DETACHED) {
            create_error = rin_pthread_detach_created(created_thread);
        }
        if (create_error != 0) {
            /* Do not run application code after a failed scheduler setup or
             * detach operation.  Detach internally when possible; otherwise
             * release the child into its error exit and reap it here. */
            if (rin_pthread_detach_created(created_thread) == 0) {
                rin_pthread_start_release(record, create_error);
            } else {
                rin_pthread_start_release(record, create_error);
                int join_result = pthread_join(created_thread, NULL);
                if (!stack_record_published &&
                    alloc_kind == RIN_THREAD_ALLOC_MMAP &&
                    join_result == 0) {
                    (void)_RIN_PTHREAD_RUNTIME_MUNMAP(
                        (uintptr_t)alloc_base, alloc_size);
                }
            }
            return create_error;
        }

        *thread = created_thread;
        rin_pthread_start_release(record, 0);
        return 0;
    }
}

int pthread_create(pthread_t* thread, const pthread_attr_t* attr,
                   void* (*start_routine)(void*), void* arg) {
    int saved_errno = errno;
    int result = rin_pthread_create_impl(thread, attr, start_routine, arg);
    errno = saved_errno;
    return result;
}

static int rin_pthread_resolve_control_thread(
    pthread_t thread, RinThreadControlV1* request) {
    intptr_t raw_result;
    if (thread == 0u || (uint64_t)thread > UINT32_MAX || !request)
        return ESRCH;
    memset(request, 0, sizeof(*request));
    request->struct_size = (uint32_t)sizeof(*request);
    request->version = RIN_THREAD_CONTROL_V1_VERSION;
    request->operation = RIN_THREAD_CONTROL_RESOLVE_GENERATION;
    request->thread_id = (uint32_t)thread;
    raw_result = _RIN_PTHREAD_NAME_SYSCALL1(
        RIN_SYS_THREAD_CONTROL_V1, request);
    if (raw_result < 0) return rin_pthread_syscall_error(raw_result);
    if (raw_result != 0 ||
        request->struct_size != sizeof(*request) ||
        request->version != RIN_THREAD_CONTROL_V1_VERSION ||
        request->operation != RIN_THREAD_CONTROL_RESOLVE_GENERATION ||
        request->thread_id != (uint32_t)thread ||
        request->process_generation == 0u ||
        request->thread_generation == 0u ||
        request->reserved_header != 0u || request->reserved0 != 0u ||
        request->reserved1 != 0u || request->reserved[0] != 0u ||
        request->reserved[1] != 0u)
        return EIO;
    return 0;
}

static int rin_pthread_thread_affinity_np(pthread_t thread,
                                          size_t cpusetsize,
                                          cpu_set_t* cpuset,
                                          uint32_t operation) {
    RinThreadControlV1 request;
    intptr_t raw_result;
    int result;
    if (!cpuset || cpusetsize == 0u || cpusetsize > 128u ||
        (operation != RIN_THREAD_CONTROL_GET_AFFINITY &&
         operation != RIN_THREAD_CONTROL_SET_AFFINITY))
        return EINVAL;
    result = rin_pthread_resolve_control_thread(thread, &request);
    if (result != 0) return result;
    request.operation = operation;
    request.reserved[0] = (uint64_t)(uintptr_t)cpuset;
    request.reserved[1] = (uint64_t)cpusetsize;
    raw_result = _RIN_PTHREAD_NAME_SYSCALL1(
        RIN_SYS_THREAD_CONTROL_V1, &request);
    if (raw_result < 0) return rin_pthread_syscall_error(raw_result);
    return raw_result == 0 ? 0 : EIO;
}

int pthread_getaffinity_np(pthread_t thread, size_t cpusetsize,
                           cpu_set_t* cpuset) {
    int saved_errno = errno;
    int result = rin_pthread_thread_affinity_np(
        thread, cpusetsize, cpuset, RIN_THREAD_CONTROL_GET_AFFINITY);
    errno = saved_errno;
    return result;
}

int pthread_setaffinity_np(pthread_t thread, size_t cpusetsize,
                           const cpu_set_t* cpuset) {
    int saved_errno = errno;
    int result = rin_pthread_thread_affinity_np(
        thread, cpusetsize, (cpu_set_t*)cpuset,
        RIN_THREAD_CONTROL_SET_AFFINITY);
    errno = saved_errno;
    return result;
}

int pthread_attr_setaffinity_np(pthread_attr_t* attr, size_t cpusetsize,
                                const cpu_set_t* cpuset) {
    const unsigned char* bytes = (const unsigned char*)cpuset;
    unsigned char any_cpu = 0u;
    if (!attr || !cpuset || cpusetsize == 0u || cpusetsize > 128u)
        return EINVAL;
    for (size_t index = 0u; index < cpusetsize; ++index)
        any_cpu |= bytes[index];
    if (any_cpu == 0u) return EINVAL;
    memset(attr->affinity_mask, 0, sizeof(attr->affinity_mask));
    memcpy(attr->affinity_mask, cpuset, cpusetsize);
    attr->affinity_size = cpusetsize;
    attr->affinity_set = 1u;
    return 0;
}

int pthread_attr_getaffinity_np(const pthread_attr_t* attr,
                                size_t cpusetsize, cpu_set_t* cpuset) {
    if (!attr || !cpuset || cpusetsize == 0u || cpusetsize > 128u)
        return EINVAL;
    if (attr->affinity_set == 0u)
        return pthread_getaffinity_np(_RIN_PTHREAD_RUNTIME_SELF(),
                                      cpusetsize, cpuset);
    if (attr->affinity_set != 1u || attr->affinity_size == 0u ||
        attr->affinity_size > sizeof(attr->affinity_mask) ||
        cpusetsize < attr->affinity_size)
        return EINVAL;
    memset(cpuset, 0, cpusetsize);
    memcpy(cpuset, attr->affinity_mask, attr->affinity_size);
    return 0;
}

/* Exit-value handoff and stack release after a join has reaped the target.
 * Shared by the blocking, try, and timed joins; the caller has already
 * observed the single reap. */
static int rin_pthread_join_finish(pthread_t thread, void** retval) {
    rin_pthread_cancel_take_exit(thread, retval);

    {
        void* alloc_base = NULL;
        uintptr_t alloc_size = 0;
        int alloc_kind = RIN_THREAD_ALLOC_NONE;
        int ignored_detached = 0;
        if (rin_thread_stack_take(thread, &alloc_base, &alloc_size, &alloc_kind, &ignored_detached) == 0) {
            if (alloc_kind == RIN_THREAD_ALLOC_MMAP) {
                (void)_RIN_PTHREAD_RUNTIME_MUNMAP((uintptr_t)alloc_base, alloc_size);
            }
        }
    }

    return 0;
}

static int rin_pthread_join_impl(pthread_t thread, void** retval) {
    int detached = 0;
    if (retval) *retval = NULL;
    if (thread == 0u) return ESRCH;
    _RIN_PTHREAD_RUNTIME_TESTCANCEL();

    rin_thread_stack_lock_acquire();
    rin_thread_stack_rec_t* rec = rin_thread_stack_find_locked(thread);
    if (rec) detached = rec->detached;
    rin_thread_stack_lock_release();

    if (detached) {
        return EINVAL;
    }

    /* SYS_THREAD_JOIN blocks until the target exits and owns the single
     * reap operation.  No liveness polling: the kernel parks the joiner on
     * the join-event cookie and a pending cancel signal interrupts the wait
     * with EINTR, which reaches the cancellation point below.  With
     * cancellation disabled the point holds the request and EINTR is
     * reported so the caller may rejoin. */
    {
        intptr_t ret = _RIN_PTHREAD_RUNTIME_JOIN(thread);
        if (ret != 0) {
            if (rin_pthread_syscall_error(ret) == EINTR) {
                _RIN_PTHREAD_RUNTIME_TESTCANCEL();
                return EINTR;
            }
            return rin_pthread_syscall_error(ret);
        }
    }

    return rin_pthread_join_finish(thread, retval);
}

/* Timed and try joins (GNU).  The kernel offers a non-blocking join
 * (SYS_THREAD_JOIN_TRY_V1) that reaps an exited target exactly once and
 * reports EBUSY for a running one.  Waiting is done here on a private futex
 * with a monotonic absolute deadline, so the caller's clock only sets the
 * deadline once at entry.  Backoff starts at 100 us and doubles to 10 ms,
 * bounding both wake latency and wasted wakeups. */
#define RIN_PTHREAD_JOIN_BACKOFF_MIN_NS 100000L
#define RIN_PTHREAD_JOIN_BACKOFF_MAX_NS 10000000L

static volatile unsigned int g_rin_pthread_join_sleep_word = 0u;

static long long rin_pthread_join_ns(const struct timespec* value) {
    return (long long)value->tv_sec * 1000000000LL + (long long)value->tv_nsec;
}

static int rin_pthread_join_now(clockid_t clock_id, long long* out) {
    struct timespec now;
    if (_RIN_PTHREAD_JOIN_CLOCK(clock_id, &now) != 0) {
        return errno != 0 ? errno : EINVAL;
    }
    *out = rin_pthread_join_ns(&now);
    return 0;
}

/* Sleeps until the monotonic deadline or an early wake (spurious, EINTR).
 * The word never changes, so only the timeout or a signal ends the wait. */
static void rin_pthread_join_sleep_until(long long deadline_mono) {
    struct timespec until;
    until.tv_sec = (time_t)(deadline_mono / 1000000000LL);
    until.tv_nsec = (long)(deadline_mono % 1000000000LL);
    (void)_RIN_PTHREAD_RUNTIME_FUTEX_BITSET(
        &g_rin_pthread_join_sleep_word,
        FUTEX_WAIT_BITSET_PRIVATE, 0u, &until, FUTEX_BITSET_MATCH_ANY);
}

static int rin_pthread_timed_join_impl(pthread_t thread, void** retval,
                                       int use_deadline, clockid_t clock_id,
                                       const struct timespec* abstime) {
    int detached = 0;
    long long deadline_mono = 0;
    long long backoff_ns = RIN_PTHREAD_JOIN_BACKOFF_MIN_NS;
    if (retval) *retval = NULL;
    if (thread == 0u) return ESRCH;
    _RIN_PTHREAD_RUNTIME_TESTCANCEL();

    if (use_deadline) {
        struct timespec checked_abstime;
        long long now_clock = 0;
        long long now_mono = 0;
        int result;
        if (clock_id != CLOCK_REALTIME && clock_id != CLOCK_MONOTONIC)
            return EINVAL;
        if (!abstime || abstime->tv_nsec < 0 ||
            abstime->tv_nsec >= 1000000000L)
            return EINVAL;
        result = _RIN_PTHREAD_JOIN_SNAPSHOT(
            clock_id, abstime, &checked_abstime);
        if (result != 0) return result;
        result = rin_pthread_join_now(clock_id, &now_clock);
        if (result != 0) return result;
        result = rin_pthread_join_now(CLOCK_MONOTONIC, &now_mono);
        if (result != 0) return result;
        /* Convert the remaining span of the caller's clock to the monotonic
         * deadline once.  An already-expired deadline still gets one try. */
        deadline_mono = now_mono +
            (rin_pthread_join_ns(&checked_abstime) - now_clock);
    }

    rin_thread_stack_lock_acquire();
    rin_thread_stack_rec_t* rec = rin_thread_stack_find_locked(thread);
    if (rec) detached = rec->detached;
    rin_thread_stack_lock_release();
    if (detached) return EINVAL;

    for (;;) {
        intptr_t ret;
        int error;
        long long now_mono = 0;
        _RIN_PTHREAD_RUNTIME_TESTCANCEL();
        ret = _RIN_PTHREAD_RUNTIME_JOIN_TRY(thread);
        if (ret == 0) return rin_pthread_join_finish(thread, retval);
        error = rin_pthread_syscall_error(ret);
        if (error != EBUSY) return error;
        if (!use_deadline) return EBUSY;

        if (rin_pthread_join_now(CLOCK_MONOTONIC, &now_mono) != 0)
            return EINVAL;
        if (now_mono >= deadline_mono) return ETIMEDOUT;
        {
            long long step = deadline_mono - now_mono;
            if (step > backoff_ns) step = backoff_ns;
            rin_pthread_join_sleep_until(now_mono + step);
        }
        if (backoff_ns < RIN_PTHREAD_JOIN_BACKOFF_MAX_NS) {
            backoff_ns *= 2;
            if (backoff_ns > RIN_PTHREAD_JOIN_BACKOFF_MAX_NS)
                backoff_ns = RIN_PTHREAD_JOIN_BACKOFF_MAX_NS;
        }
    }
}

int pthread_tryjoin_np(pthread_t thread, void** retval) {
    int saved_errno = errno;
    int result = rin_pthread_timed_join_impl(
        thread, retval, 0, CLOCK_MONOTONIC, NULL);
    errno = saved_errno;
    return result;
}

int pthread_timedjoin_np(pthread_t thread, void** retval,
                         const struct timespec* abstime) {
    int saved_errno = errno;
    int result = rin_pthread_timed_join_impl(
        thread, retval, 1, CLOCK_REALTIME, abstime);
    errno = saved_errno;
    return result;
}

int pthread_clockjoin_np(pthread_t thread, void** retval, clockid_t clock_id,
                         const struct timespec* abstime) {
    int saved_errno = errno;
    int result = rin_pthread_timed_join_impl(
        thread, retval, 1, clock_id, abstime);
    errno = saved_errno;
    return result;
}

int pthread_join(pthread_t thread, void** retval) {
    int saved_errno = errno;
    int result = rin_pthread_join_impl(thread, retval);
    errno = saved_errno;
    return result;
}

static int rin_pthread_detach_impl(pthread_t thread) {
    int found = 0;
    int already_detached = 0;

    if (thread == 0) return EINVAL;

    rin_thread_stack_lock_acquire();
    rin_thread_stack_rec_t* rec = rin_thread_stack_find_locked(thread);
    if (rec) {
        found = 1;
        if (rec->detached) {
            already_detached = 1;
        }
    }
    rin_thread_stack_lock_release();

    if (found && already_detached) {
        return EINVAL;
    }

    {
        intptr_t ret = _RIN_PTHREAD_RUNTIME_DETACH(thread);
        enum rin_thread_detach_outcome outcome =
            rin_thread_detach_classify(ret);
        if (outcome == RIN_THREAD_DETACH_INVALID)
            return rin_pthread_syscall_error(ret);

        /* The kernel owns and reclaims the MAP_STACK VMA after detach.  Do
         * not munmap it here: an active detached thread is still executing
         * on that VMA, and an already reaped thread has already had it
         * reclaimed by the kernel.  Forget only the user bookkeeping record
         * so repeated short-lived detached workers cannot exhaust the table.
         */
        rin_pthread_cancel_set_detached(thread);
        (void)rin_thread_stack_take(thread, NULL, NULL, NULL, NULL);
        return 0;
    }
}

int pthread_detach(pthread_t thread) {
    int saved_errno = errno;
    int result = rin_pthread_detach_impl(thread);
    errno = saved_errno;
    return result;
}

int pthread_mutex_init(pthread_mutex_t* mutex, const pthread_mutexattr_t* attr) {
    if (!mutex) return EINVAL;
    if (attr) {
        int type = attr->type & RIN_PTHREAD_MUTEX_TYPE_MASK;
        if (type != PTHREAD_MUTEX_NORMAL &&
            type != PTHREAD_MUTEX_RECURSIVE &&
            type != PTHREAD_MUTEX_ERRORCHECK) return EINVAL;
        if ((attr->type & ~(RIN_PTHREAD_MUTEX_TYPE_MASK |
                            RIN_PTHREAD_MUTEXATTR_PRIO_INHERIT_FLAG)) != 0)
            return EINVAL;
        int pshared = attr->pshared & RIN_PTHREAD_MUTEXATTR_PSHARED_MASK;
        if (pshared != PTHREAD_PROCESS_PRIVATE &&
            pshared != PTHREAD_PROCESS_SHARED) return EINVAL;
#if defined(RIN_PTHREAD_PROCESS_SHARED_UNSUPPORTED)
        if (pshared == PTHREAD_PROCESS_SHARED) return ENOTSUP;
#endif
    }
    mutex->locked = 0;
    __rin_pthread_mutex_owner_store(mutex, 0);
    mutex->type = (attr
                       ? (attr->type & RIN_PTHREAD_MUTEX_TYPE_MASK)
                       : PTHREAD_MUTEX_DEFAULT) |
        (rin_pthread_mutexattr_is_shared(attr) ?
             RIN_PTHREAD_MUTEX_PSHARED_FLAG : 0);
    if (rin_pthread_mutexattr_is_robust(attr))
        mutex->type |= RIN_PTHREAD_MUTEX_ROBUST_FLAG;
    if (attr &&
        (attr->type & RIN_PTHREAD_MUTEXATTR_PRIO_INHERIT_FLAG) != 0)
        mutex->type |= RIN_PTHREAD_MUTEX_PRIO_INHERIT_FLAG;
    mutex->recursion = 0;
    return 0;
}

int pthread_mutex_destroy(pthread_mutex_t* mutex) {
    if (!mutex) return EINVAL;
    if (rin_pthread_mutex_uses_owner_registry(mutex)) {
        uint32_t state = __atomic_load_n((uint32_t*)&mutex->locked,
                                         __ATOMIC_ACQUIRE);
        if ((state & (RIN_PTHREAD_ROBUST_OWNER_MASK |
                      RIN_PTHREAD_ROBUST_OWNER_DIED)) != 0u ||
            (state & RIN_PTHREAD_ROBUST_WAITERS) != 0u)
            return EBUSY;
    } else if (mutex->locked) {
        return EBUSY;
    }
    return 0;
}

static int rin_pthread_mutex_lock_impl(pthread_mutex_t* mutex) {
    if (!mutex) return EINVAL;

    pthread_t self = _RIN_PTHREAD_RUNTIME_SELF();
    pthread_t owner = rin_pthread_mutex_owner_token(mutex, self);
    int type = rin_pthread_mutex_type(mutex);

    if (rin_pthread_mutex_uses_owner_registry(mutex)) {
        return rin_pthread_mutex_robust_lock(mutex, owner, type, 0, NULL,
                                             CLOCK_REALTIME);
    }

    if (type == PTHREAD_MUTEX_RECURSIVE &&
        __rin_pthread_mutex_owner_load(mutex) == owner) {
        if (mutex->recursion == __INT_MAX__) return EAGAIN;
        mutex->recursion++;
        return 0;
    }

    if (type == PTHREAD_MUTEX_ERRORCHECK &&
        __rin_pthread_mutex_owner_load(mutex) == owner) {
        return EDEADLK;
    }

    {
        int c = 0;
        if (!__atomic_compare_exchange_n(&mutex->locked, &c, 1, 0,
                                          __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            if (c != 2) {
                c = __atomic_exchange_n(&mutex->locked, 2, __ATOMIC_ACQUIRE);
            }
            while (c != 0) {
                long wait_result = _RIN_PTHREAD_RUNTIME_FUTEX(
                    &mutex->locked,
                    rin_pthread_mutex_futex_operation(mutex, FUTEX_WAIT),
                    2, NULL);
                int wait_error = rin_pthread_futex_wait_error(wait_result,
                                                               errno);
                if (wait_error == EINTR) {
                    c = __atomic_exchange_n(&mutex->locked, 2,
                                            __ATOMIC_ACQUIRE);
                    continue;
                }
                if (wait_error != 0) return wait_error;
                c = __atomic_exchange_n(&mutex->locked, 2, __ATOMIC_ACQUIRE);
            }
        }
    }

    __rin_pthread_mutex_owner_store(mutex, owner);
    mutex->recursion = 1;
    return 0;
}

int pthread_mutex_lock(pthread_mutex_t* mutex) {
    int saved_errno = errno;
    int result = rin_pthread_mutex_lock_impl(mutex);
    errno = saved_errno;
    return result;
}

static int rin_pthread_mutex_timedlock_impl(
    pthread_mutex_t* mutex, const struct timespec* abstime,
    clockid_t clock_id) {
    struct timespec checked_abstime;
    const struct timespec* wait_deadline = abstime;
    if (!mutex || !abstime) return EINVAL;
    if (clock_id != CLOCK_REALTIME && clock_id != CLOCK_MONOTONIC)
        return EINVAL;
    if (abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000L)
        return EINVAL;
    pthread_t self = _RIN_PTHREAD_RUNTIME_SELF();
    pthread_t owner = rin_pthread_mutex_owner_token(mutex, self);
    int type = rin_pthread_mutex_type(mutex);

    if (rin_pthread_mutex_uses_owner_registry(mutex)) {
        return rin_pthread_mutex_robust_lock(mutex, owner, type, 0, abstime,
                                             clock_id);
    }

    if (type == PTHREAD_MUTEX_RECURSIVE &&
        __rin_pthread_mutex_owner_load(mutex) == owner) {
        if (mutex->recursion == __INT_MAX__) return EAGAIN;
        mutex->recursion++;
        return 0;
    }
    if (type == PTHREAD_MUTEX_ERRORCHECK &&
        __rin_pthread_mutex_owner_load(mutex) == owner)
        return EDEADLK;

    {
        int c = 0;
        if (!__atomic_compare_exchange_n(&mutex->locked, &c, 1, 0,
                                         __ATOMIC_ACQUIRE,
                                         __ATOMIC_RELAXED)) {
            int deadline_error = _rin_time_snapshot_user_timespec(
                clock_id, abstime, &checked_abstime);
            if (deadline_error != 0) return deadline_error;
            wait_deadline = &checked_abstime;
            if (c != 2)
                c = __atomic_exchange_n(&mutex->locked, 2, __ATOMIC_ACQUIRE);
            while (c != 0) {
                long wait_result = _RIN_PTHREAD_RUNTIME_FUTEX_BITSET(
                    &mutex->locked,
                    rin_pthread_mutex_futex_operation(
                        mutex, FUTEX_WAIT_BITSET |
                            (clock_id == CLOCK_REALTIME
                                 ? FUTEX_CLOCK_REALTIME : 0)),
                    2, wait_deadline, FUTEX_BITSET_MATCH_ANY);
                int wait_error = rin_pthread_futex_wait_error(wait_result,
                                                               errno);
                if (wait_error == 0 || wait_error == EINTR) {
                    /* Recheck the deadline in the kernel before trying to
                     * acquire after a wake. A changed futex word yields
                     * EAGAIN while an expired deadline yields ETIMEDOUT. */
                    do {
                        wait_result = _RIN_PTHREAD_RUNTIME_FUTEX_BITSET(
                            &mutex->locked,
                            rin_pthread_mutex_futex_operation(
                                mutex, FUTEX_WAIT_BITSET |
                                    (clock_id == CLOCK_REALTIME
                                         ? FUTEX_CLOCK_REALTIME : 0)),
                            2, wait_deadline, FUTEX_BITSET_MATCH_ANY);
                        /* The shared error policy folds EAGAIN into 0, so a
                         * changed word must be recognised from the raw errno;
                         * otherwise this recheck would loop on it forever. */
                        if (wait_result == -1 && errno == EAGAIN) {
                            wait_error = EAGAIN;
                            break;
                        }
                        wait_error = rin_pthread_futex_wait_error(
                            wait_result, errno);
                    } while (wait_error == 0 || wait_error == EINTR);
                    if (wait_error == ETIMEDOUT) return ETIMEDOUT;
                    if (wait_error != EAGAIN)
                        return wait_error != 0 ? wait_error : EIO;
                    c = __atomic_exchange_n(&mutex->locked, 2,
                                            __ATOMIC_ACQUIRE);
                    continue;
                }
                /* The absolute futex deadline has elapsed. Do not acquire a
                 * mutex that became free only after that deadline while this
                 * waiter was being scheduled back onto the CPU. */
                if (wait_error == ETIMEDOUT) return ETIMEDOUT;
                if (wait_error != 0) return wait_error;
                c = __atomic_exchange_n(&mutex->locked, 2, __ATOMIC_ACQUIRE);
            }
        }
    }

    __rin_pthread_mutex_owner_store(mutex, owner);
    mutex->recursion = 1;
    return 0;
}

int pthread_mutex_timedlock(pthread_mutex_t* mutex,
                            const struct timespec* abstime) {
    int saved_errno = errno;
    int result = rin_pthread_mutex_timedlock_impl(
        mutex, abstime, CLOCK_REALTIME);
    errno = saved_errno;
    return result;
}

int pthread_mutex_clocklock(pthread_mutex_t* mutex, clockid_t clock_id,
                            const struct timespec* abstime) {
    int saved_errno = errno;
    int result = rin_pthread_mutex_timedlock_impl(
        mutex, abstime, clock_id);
    errno = saved_errno;
    return result;
}

static int rin_pthread_mutex_trylock_impl(pthread_mutex_t* mutex) {
    if (!mutex) return EINVAL;

    pthread_t self = _RIN_PTHREAD_RUNTIME_SELF();
    pthread_t owner = rin_pthread_mutex_owner_token(mutex, self);
    int type = rin_pthread_mutex_type(mutex);

    if (rin_pthread_mutex_uses_owner_registry(mutex)) {
        return rin_pthread_mutex_robust_lock(mutex, owner, type, 1, NULL,
                                             CLOCK_REALTIME);
    }

    if (type == PTHREAD_MUTEX_RECURSIVE &&
        __rin_pthread_mutex_owner_load(mutex) == owner) {
        if (mutex->recursion == __INT_MAX__) return EAGAIN;
        mutex->recursion++;
        return 0;
    }

    {
        int expected = 0;
        if (!__atomic_compare_exchange_n(&mutex->locked, &expected, 1, 0,
                                         __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return EBUSY;
        }
    }

    __rin_pthread_mutex_owner_store(mutex, owner);
    mutex->recursion = 1;
    return 0;
}

int pthread_mutex_trylock(pthread_mutex_t* mutex) {
    int saved_errno = errno;
    int result = rin_pthread_mutex_trylock_impl(mutex);
    errno = saved_errno;
    return result;
}

static int rin_pthread_mutex_unlock_impl(pthread_mutex_t* mutex) {
    if (!mutex) return EINVAL;

    pthread_t self = _RIN_PTHREAD_RUNTIME_SELF();
    pthread_t owner = rin_pthread_mutex_owner_token(mutex, self);
    int type = rin_pthread_mutex_type(mutex);

    if (rin_pthread_mutex_uses_owner_registry(mutex)) {
        uint32_t state;
        uint32_t previous;
        uint32_t owner_id;
        int wake_error = 0;
        if (!rin_pthread_mutex_is_shared(mutex) &&
            __rin_pthread_mutex_owner_load(mutex) != owner)
            return EPERM;
        wake_error = rin_pthread_mutex_robust_owner_id(mutex, owner,
                                                       &owner_id);
        if (wake_error != 0) return wake_error;
        state = __atomic_load_n((uint32_t*)&mutex->locked, __ATOMIC_ACQUIRE);
        if ((state & RIN_PTHREAD_ROBUST_OWNER_MASK) != owner_id) {
            rin_pthread_mutex_robust_owner_release(mutex, owner);
            return EPERM;
        }
        if (type == PTHREAD_MUTEX_RECURSIVE) {
            if (mutex->recursion <= 0) return EPERM;
            if (mutex->recursion > 1) {
                mutex->recursion--;
                return 0;
            }
        }
        if (rin_pthread_mutex_is_robust(mutex) &&
            (state & RIN_PTHREAD_ROBUST_OWNER_DIED) != 0u)
            __atomic_fetch_or(&mutex->type,
                              RIN_PTHREAD_MUTEX_NOT_RECOVERABLE_FLAG,
                              __ATOMIC_RELEASE);
        mutex->recursion = 0;
        for (;;) {
            uint32_t unlocked_state;
            if ((state & RIN_PTHREAD_ROBUST_OWNER_MASK) != owner_id) {
                rin_pthread_mutex_robust_owner_release(mutex, owner);
                return EPERM;
            }
            /* Keep the waiter bit in the unlocked word when waking one
             * waiter.  The next owner then carries the bit forward and
             * wakes another waiter on its unlock.  Clearing it here can
             * strand every waiter except the one just woken. */
            unlocked_state = state & RIN_PTHREAD_ROBUST_WAITERS;
            previous = state;
            if (__atomic_compare_exchange_n((uint32_t*)&mutex->locked,
                                            &state, unlocked_state, 0,
                                            __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE))
                break;
        }
        if (!rin_pthread_mutex_is_shared(mutex)) {
            pthread_t expected_owner = owner;
            (void)__atomic_compare_exchange_n(&mutex->owner, &expected_owner,
                                              (pthread_t)0, 0,
                                              __ATOMIC_ACQ_REL,
                                              __ATOMIC_ACQUIRE);
        }
        if ((previous & RIN_PTHREAD_ROBUST_WAITERS) != 0u) {
            int wake_count = 1;
            if ((__atomic_load_n(&mutex->type, __ATOMIC_ACQUIRE) &
                 RIN_PTHREAD_MUTEX_NOT_RECOVERABLE_FLAG) != 0)
                wake_count = 0x7fffffff;
            long wake_result = _RIN_PTHREAD_RUNTIME_FUTEX(
                &mutex->locked,
                rin_pthread_mutex_futex_operation(
                    mutex, FUTEX_WAKE),
                wake_count,
                NULL);
            wake_error = rin_pthread_futex_wake_error(wake_result, errno);
        }
        rin_pthread_mutex_robust_owner_release(mutex, owner);
        return wake_error;
    }

    if ((type == PTHREAD_MUTEX_ERRORCHECK ||
         type == PTHREAD_MUTEX_RECURSIVE) &&
        __rin_pthread_mutex_owner_load(mutex) != owner) {
        return EPERM;
    }

    if (type == PTHREAD_MUTEX_RECURSIVE) {
        if (mutex->recursion <= 0) return EPERM;
        if (mutex->recursion > 1) {
            mutex->recursion--;
            return 0;
        }
    }

    __rin_pthread_mutex_owner_store(mutex, 0);
    mutex->recursion = 0;

    if (__atomic_exchange_n(&mutex->locked, 0, __ATOMIC_RELEASE) == 2) {
        long wake_result = _RIN_PTHREAD_RUNTIME_FUTEX(
            &mutex->locked,
            rin_pthread_mutex_futex_operation(mutex, FUTEX_WAKE), 1, NULL);
        int wake_error = rin_pthread_futex_wake_error(wake_result, errno);
        if (wake_error != 0) return wake_error;
    }

    return 0;
}

int pthread_mutex_unlock(pthread_mutex_t* mutex) {
    int saved_errno = errno;
    int result = rin_pthread_mutex_unlock_impl(mutex);
    errno = saved_errno;
    return result;
}

static int rin_pthread_mutex_consistent_impl(pthread_mutex_t* mutex) {
    pthread_t self;
    pthread_t owner;
    uint32_t state;
    uint32_t owner_id;
    int result;
    if (!mutex) return EINVAL;
    if (!rin_pthread_mutex_is_robust(mutex))
        return EINVAL;
    self = _RIN_PTHREAD_RUNTIME_SELF();
    owner = rin_pthread_mutex_owner_token(mutex, self);
    if (!rin_pthread_mutex_is_shared(mutex) &&
        __rin_pthread_mutex_owner_load(mutex) != owner)
        return EPERM;
    result = rin_pthread_mutex_robust_owner_id(mutex, owner, &owner_id);
    if (result != 0) return result;
    state = __atomic_load_n((uint32_t*)&mutex->locked, __ATOMIC_ACQUIRE);
    if ((state & RIN_PTHREAD_ROBUST_OWNER_MASK) != owner_id) {
        rin_pthread_mutex_robust_owner_release(mutex, owner);
        return EPERM;
    }
    if ((state & RIN_PTHREAD_ROBUST_OWNER_DIED) == 0u) return EINVAL;
    __atomic_fetch_and((uint32_t*)&mutex->locked,
                       ~RIN_PTHREAD_ROBUST_OWNER_DIED,
                       __ATOMIC_RELEASE);
    return 0;
}

int pthread_mutex_consistent(pthread_mutex_t* mutex) {
    int saved_errno = errno;
    int result = rin_pthread_mutex_consistent_impl(mutex);
    errno = saved_errno;
    return result;
}

int pthread_cond_init(pthread_cond_t* cond, const pthread_condattr_t* attr) {
    if (!cond) return EINVAL;
    if (attr && attr->pshared != PTHREAD_PROCESS_PRIVATE &&
        attr->pshared != PTHREAD_PROCESS_SHARED)
        return EINVAL;
#if defined(RIN_PTHREAD_PROCESS_SHARED_UNSUPPORTED)
    if (attr && attr->pshared == PTHREAD_PROCESS_SHARED) return ENOTSUP;
#endif
    cond->generation = 0;
    cond->waiting = 0;
    cond->clock_id = attr ? attr->clock_id : CLOCK_REALTIME;
    cond->pshared = attr ? attr->pshared : PTHREAD_PROCESS_PRIVATE;
    return 0;
}

int pthread_cond_destroy(pthread_cond_t* cond) {
    if (!cond) return EINVAL;
    if (cond->waiting > 0) return EBUSY;
    return 0;
}

static int rin_pthread_cond_wait_impl(pthread_cond_t* cond,
                                      pthread_mutex_t* mutex) {
    int result = 0;
    int mutex_result;
    int cancel_wait_registered = 0;

    if (!cond || !mutex) return EINVAL;
    pthread_testcancel();

    unsigned int gen = __atomic_load_n(&cond->generation, __ATOMIC_ACQUIRE);
    __atomic_fetch_add(&cond->waiting, 1, __ATOMIC_SEQ_CST);
    mutex_result = pthread_mutex_unlock(mutex);
    if (mutex_result != 0) {
        __atomic_fetch_sub(&cond->waiting, 1, __ATOMIC_SEQ_CST);
        return mutex_result;
    }

    result = __rin_pthread_cancel_wait_register(
        &cond->generation,
        rin_pthread_cond_futex_operation(cond, FUTEX_WAKE));
    if (result == 0) cancel_wait_registered = 1;
    while (result == 0 &&
           __atomic_load_n(&cond->generation, __ATOMIC_ACQUIRE) == gen) {
        long wait_result = _RIN_PTHREAD_RUNTIME_FUTEX(
            &cond->generation,
            rin_pthread_cond_futex_operation(cond, FUTEX_WAIT),
            (int)gen, NULL);
        int signal_interrupted = wait_result == -1 && errno == EINTR;
        int wait_error = rin_pthread_futex_wait_error(wait_result, errno);
        if (rin_pthread_cancel_pending_enabled(_RIN_PTHREAD_RUNTIME_SELF())) {
            result = EINTR;
            break;
        }
        if (signal_interrupted) {
            ++g_rin_pthread_cond_signal_interrupt_epoch;
            result = EINTR;
            break;
        }
        if (wait_error != 0) {
            result = wait_error;
            break;
        }
    }

    mutex_result = pthread_mutex_lock(mutex);
    if (cancel_wait_registered &&
        __rin_pthread_cancel_wait_unregister(&cond->generation))
        result = EINTR;
    __atomic_fetch_sub(&cond->waiting, 1, __ATOMIC_SEQ_CST);
    if (mutex_result != 0) return mutex_result;
    pthread_testcancel();
    return result == EINTR ? 0 : result;
}

int pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex) {
    int saved_errno = errno;
    int result = rin_pthread_cond_wait_impl(cond, mutex);
    errno = saved_errno;
    return result;
}

static int rin_pthread_cond_timedwait_impl(
    pthread_cond_t* cond, pthread_mutex_t* mutex,
    const struct timespec* abstime, clockid_t clock_id) {
    struct timespec checked_abstime;
    int mutex_result;
    int result;
    int cancel_wait_registered = 0;

    if (!cond || !mutex || !abstime) return EINVAL;
    pthread_testcancel();
    if (clock_id != CLOCK_REALTIME && clock_id != CLOCK_MONOTONIC)
        return EINVAL;
    if (abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000L)
        return EINVAL;
    result = _rin_time_snapshot_user_timespec(
        clock_id, abstime, &checked_abstime);
    if (result != 0) return result;
    abstime = &checked_abstime;

    unsigned int gen = __atomic_load_n(&cond->generation, __ATOMIC_ACQUIRE);
    __atomic_fetch_add(&cond->waiting, 1, __ATOMIC_SEQ_CST);
    mutex_result = pthread_mutex_unlock(mutex);
    if (mutex_result != 0) {
        __atomic_fetch_sub(&cond->waiting, 1, __ATOMIC_SEQ_CST);
        return mutex_result;
    }

    result = __rin_pthread_cancel_wait_register(
        &cond->generation,
        rin_pthread_cond_futex_operation(cond, FUTEX_WAKE));
    if (result == 0) cancel_wait_registered = 1;
    while (result == 0 &&
           __atomic_load_n(&cond->generation, __ATOMIC_ACQUIRE) == gen) {
        int operation = FUTEX_WAIT_BITSET |
            (clock_id == CLOCK_REALTIME ? FUTEX_CLOCK_REALTIME : 0);
        long ret = _RIN_PTHREAD_RUNTIME_FUTEX_BITSET(
            &cond->generation,
            rin_pthread_cond_futex_operation(cond, operation),
            (int)gen, abstime, FUTEX_BITSET_MATCH_ANY);
        int signal_interrupted = ret == -1 && errno == EINTR;
        int wait_error = rin_pthread_futex_wait_error(ret, errno);
        if (wait_error == ETIMEDOUT) {
            if (__atomic_load_n(&cond->generation, __ATOMIC_ACQUIRE) != gen)
                break;
            if (rin_pthread_cancel_pending_enabled(
                    _RIN_PTHREAD_RUNTIME_SELF())) {
                result = EINTR;
                break;
            }
            result = ETIMEDOUT;
            break;
        }
        if (rin_pthread_cancel_pending_enabled(_RIN_PTHREAD_RUNTIME_SELF())) {
            result = EINTR;
            break;
        }
        if (signal_interrupted) {
            ++g_rin_pthread_cond_signal_interrupt_epoch;
            result = EINTR;
            break;
        }
        if (wait_error != 0) {
            result = wait_error;
            break;
        }
    }

    mutex_result = pthread_mutex_lock(mutex);
    if (cancel_wait_registered &&
        __rin_pthread_cancel_wait_unregister(&cond->generation))
        result = EINTR;
    __atomic_fetch_sub(&cond->waiting, 1, __ATOMIC_SEQ_CST);
    if (mutex_result != 0) return mutex_result;
    pthread_testcancel();
    return result == EINTR ? 0 : result;
}

int pthread_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex,
                           const struct timespec* abstime) {
    int saved_errno = errno;
    int result = rin_pthread_cond_timedwait_impl(
        cond, mutex, abstime, cond ? cond->clock_id : CLOCK_REALTIME);
    errno = saved_errno;
    return result;
}

int pthread_cond_clockwait(pthread_cond_t* cond, pthread_mutex_t* mutex,
                           clockid_t clock_id,
                           const struct timespec* abstime) {
    int saved_errno = errno;
    int result = rin_pthread_cond_timedwait_impl(
        cond, mutex, abstime, clock_id);
    errno = saved_errno;
    return result;
}

int __rin_pthread_cond_wait_interruptible(pthread_cond_t* cond,
                                          pthread_mutex_t* mutex) {
    uint64_t before = g_rin_pthread_cond_signal_interrupt_epoch;
    int result = pthread_cond_wait(cond, mutex);
    if (result != 0) return result;
    return g_rin_pthread_cond_signal_interrupt_epoch != before ? EINTR : 0;
}

int __rin_pthread_cond_timedwait_interruptible(
    pthread_cond_t* cond, pthread_mutex_t* mutex,
    const struct timespec* abstime) {
    uint64_t before = g_rin_pthread_cond_signal_interrupt_epoch;
    int result = pthread_cond_timedwait(cond, mutex, abstime);
    if (result != 0) return result;
    return g_rin_pthread_cond_signal_interrupt_epoch != before ? EINTR : 0;
}

static int rin_pthread_cond_signal_impl(pthread_cond_t* cond) {
    if (!cond) return EINVAL;
    __atomic_fetch_add(&cond->generation, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&cond->waiting, __ATOMIC_SEQ_CST) > 0) {
        long wake_result = _RIN_PTHREAD_RUNTIME_FUTEX(
            &cond->generation,
            rin_pthread_cond_futex_operation(cond, FUTEX_WAKE), 1, NULL);
        int wake_error = rin_pthread_futex_wake_error(wake_result, errno);
        if (wake_error != 0) return wake_error;
    }
    return 0;
}

int pthread_cond_signal(pthread_cond_t* cond) {
    int saved_errno = errno;
    int result = rin_pthread_cond_signal_impl(cond);
    errno = saved_errno;
    return result;
}

static int rin_pthread_cond_broadcast_impl(pthread_cond_t* cond) {
    if (!cond) return EINVAL;
    __atomic_fetch_add(&cond->generation, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&cond->waiting, __ATOMIC_SEQ_CST) > 0) {
        long wake_result = _RIN_PTHREAD_RUNTIME_FUTEX(
            &cond->generation,
            rin_pthread_cond_futex_operation(cond, FUTEX_WAKE),
            0x7fffffff, NULL);
        int wake_error = rin_pthread_futex_wake_error(wake_result, errno);
        if (wake_error != 0) return wake_error;
    }
    return 0;
}

int pthread_cond_broadcast(pthread_cond_t* cond) {
    int saved_errno = errno;
    int result = rin_pthread_cond_broadcast_impl(cond);
    errno = saved_errno;
    return result;
}

static void rin_pthread_once_cancel_reset(void* argument) {
    pthread_once_t* once_control = (pthread_once_t*)argument;
    if (once_control == NULL) return;
    __atomic_store_n(once_control, 0, __ATOMIC_RELEASE);
    (void)_RIN_PTHREAD_RUNTIME_FUTEX(
        once_control, FUTEX_WAKE_PRIVATE, 0x7fffffff, NULL);
}

static int rin_pthread_once_impl(pthread_once_t* once_control,
                                 void (*init_routine)(void)) {
    if (!once_control || !init_routine) return EINVAL;

retry_initialization:
    if (__sync_val_compare_and_swap(once_control, 0, 1) == 0) {
        pthread_cleanup_push(rin_pthread_once_cancel_reset, once_control);
        init_routine();
        pthread_cleanup_pop(0);
        __atomic_store_n(once_control, 2, __ATOMIC_RELEASE);
        {
            int saved_errno = errno;
            long wake_result = _RIN_PTHREAD_RUNTIME_FUTEX(
                once_control, FUTEX_WAKE_PRIVATE, 0x7fffffff, NULL);
            int wake_error = rin_pthread_futex_wake_error(wake_result, errno);
            errno = saved_errno;
            if (wake_error != 0) return wake_error;
        }
    } else {
        while (__atomic_load_n(once_control, __ATOMIC_ACQUIRE) == 1) {
            int saved_errno = errno;
            long wait_result = _RIN_PTHREAD_RUNTIME_FUTEX(
                once_control, FUTEX_WAIT_PRIVATE, 1, NULL);
            int wait_error = rin_pthread_futex_wait_error(wait_result, errno);
            errno = saved_errno;
            if (wait_error != 0) return wait_error;
        }
        /* Cancellation of the initializer resets the control word to zero.
         * A waiter that observes that reset must compete to run the routine;
         * treating zero as completed would let every waiter return early. */
        if (__atomic_load_n(once_control, __ATOMIC_ACQUIRE) == 0)
            goto retry_initialization;
    }
    return 0;
}

int pthread_once(pthread_once_t* once_control, void (*init_routine)(void)) {
    int saved_errno = errno;
    int result = rin_pthread_once_impl(once_control, init_routine);
    errno = saved_errno;
    return result;
}

int pthread_rwlock_init(pthread_rwlock_t* rwlock, const pthread_rwlockattr_t* attr) {
    int result;
    int pshared = attr ? attr->pshared : PTHREAD_PROCESS_PRIVATE;
    pthread_mutexattr_t mutex_attr;
    pthread_condattr_t cond_attr;
    if (!rwlock) return EINVAL;
    if (pshared != PTHREAD_PROCESS_PRIVATE &&
        pshared != PTHREAD_PROCESS_SHARED)
        return EINVAL;
#if defined(RIN_PTHREAD_PROCESS_SHARED_UNSUPPORTED)
    if (pshared == PTHREAD_PROCESS_SHARED) return ENOTSUP;
#endif
    result = pthread_mutexattr_init(&mutex_attr);
    if (result != 0) return result;
    result = pthread_condattr_init(&cond_attr);
    if (result != 0) {
        (void)pthread_mutexattr_destroy(&mutex_attr);
        return result;
    }
    result = pthread_mutexattr_setpshared(&mutex_attr, pshared);
    if (result == 0)
        result = pthread_condattr_setpshared(&cond_attr, pshared);
    if (result != 0) {
        (void)pthread_condattr_destroy(&cond_attr);
        (void)pthread_mutexattr_destroy(&mutex_attr);
        return result;
    }
    rwlock->readers = 0;
    rwlock->writer = pshared == PTHREAD_PROCESS_SHARED
        ? RIN_PTHREAD_RWLOCK_PROCESS_SHARED : 0;
    rwlock->waiting_readers = 0;
    rwlock->waiting_writers = 0;
    result = pthread_mutex_init(&rwlock->mutex, &mutex_attr);
    if (result == 0) {
        result = pthread_cond_init(&rwlock->can_read, &cond_attr);
        if (result != 0) (void)pthread_mutex_destroy(&rwlock->mutex);
    }
    if (result == 0) {
        result = pthread_cond_init(&rwlock->can_write, &cond_attr);
        if (result != 0) {
            (void)pthread_cond_destroy(&rwlock->can_read);
            (void)pthread_mutex_destroy(&rwlock->mutex);
        }
    }
    (void)pthread_condattr_destroy(&cond_attr);
    (void)pthread_mutexattr_destroy(&mutex_attr);
    return result;
}

int pthread_rwlock_destroy(pthread_rwlock_t* rwlock) {
    if (!rwlock) return EINVAL;
    if (rin_pthread_rwlock_reader_count(rwlock) > 0 ||
        rin_pthread_rwlock_writer_active(rwlock) ||
        rin_pthread_rwlock_writer_pending(rwlock) ||
        rwlock->waiting_readers > 0 || rwlock->waiting_writers > 0) {
        return EBUSY;
    }
    {
        int result = pthread_cond_destroy(&rwlock->can_read);
        if (result != 0) return result;
        result = pthread_cond_destroy(&rwlock->can_write);
        if (result != 0) return result;
        return pthread_mutex_destroy(&rwlock->mutex);
    }
}

static int rin_pthread_mutex_owned_by_current_thread(
    const pthread_mutex_t* mutex) {
    return mutex && __atomic_load_n(&mutex->locked, __ATOMIC_ACQUIRE) != 0 &&
           __rin_pthread_mutex_owner_load(mutex) ==
               _RIN_PTHREAD_RUNTIME_SELF();
}

static int rin_pthread_rwlock_reacquire_mutex(pthread_rwlock_t* rwlock) {
    if (!rwlock) return EINVAL;
    if (rin_pthread_mutex_owned_by_current_thread(&rwlock->mutex)) return 0;
    return pthread_mutex_lock(&rwlock->mutex);
}

static int rin_pthread_rwlock_notify_waiters_locked(
    pthread_rwlock_t* rwlock) {
    if (rwlock->waiting_writers > 0) {
        if (!rin_pthread_rwlock_writer_active(rwlock) &&
            rin_pthread_rwlock_reader_count(rwlock) == 0) {
            int result;
            do {
                result = pthread_cond_signal(&rwlock->can_write);
                if (result != 0) (void)sched_yield();
            } while (result != 0);
        }
    } else if (rwlock->waiting_readers > 0) {
        int result;
        do {
            result = pthread_cond_broadcast(&rwlock->can_read);
            if (result != 0) (void)sched_yield();
        } while (result != 0);
    }
    return 0;
}

static int rin_pthread_rwlock_notify_reader_change(
    pthread_rwlock_t* rwlock, int notify_writer) {
    int result;
    int unlock_result;
    if (!notify_writer) return 0;
    for (;;) {
        do {
            result = pthread_mutex_lock(&rwlock->mutex);
            if (result != 0) (void)sched_yield();
        } while (result != 0);
        result = rin_pthread_rwlock_notify_waiters_locked(rwlock);
        unlock_result = pthread_mutex_unlock(&rwlock->mutex);
        if (result == 0 && unlock_result == 0) return 0;
        (void)sched_yield();
    }
}

typedef struct {
    pthread_rwlock_t* rwlock;
    int writer;
} RinPthreadRwlockWaitCleanup;

/* pthread_cond_wait() reacquires rwlock->mutex before cancellation cleanup. */
static void rin_pthread_rwlock_wait_cancel_cleanup(void* argument) {
    RinPthreadRwlockWaitCleanup* cleanup =
        (RinPthreadRwlockWaitCleanup*)argument;
    pthread_rwlock_t* rwlock;
    if (!cleanup || !cleanup->rwlock) return;
    rwlock = cleanup->rwlock;
    if (cleanup->writer)
        rin_pthread_rwlock_writer_waiter_remove_locked(rwlock);
    else
        --rwlock->waiting_readers;
    (void)rin_pthread_rwlock_notify_waiters_locked(rwlock);
    (void)pthread_mutex_unlock(&rwlock->mutex);
}

static void rin_pthread_rwlock_rollback_acquire(pthread_rwlock_t* rwlock,
                                                int writer) {
    if (pthread_mutex_lock(&rwlock->mutex) != 0) return;
    if (writer) {
        rin_pthread_rwlock_writer_clear_active(rwlock);
    } else {
        int notify_writer = 0;
        (void)rin_pthread_rwlock_reader_drop(rwlock, &notify_writer);
    }
    (void)rin_pthread_rwlock_notify_waiters_locked(rwlock);
    (void)pthread_mutex_unlock(&rwlock->mutex);
}

int pthread_rwlock_rdlock(pthread_rwlock_t* rwlock) {
    int result;
    int notify_writer;
    RinPthreadRwlockWaitCleanup cleanup;
    if (!rwlock) return EINVAL;
    result = rin_pthread_rwlock_reader_try_acquire(rwlock, &notify_writer);
    if (result == 1) return 0;
    if (result != 0) return result;
    result = rin_pthread_rwlock_notify_reader_change(rwlock, notify_writer);
    if (result != 0) return result;
    cleanup.rwlock = rwlock;
    cleanup.writer = 0;
    result = pthread_mutex_lock(&rwlock->mutex);
    if (result != 0) return result;
    while (rin_pthread_rwlock_writer_active(rwlock) ||
           rin_pthread_rwlock_writer_pending(rwlock) ||
           rwlock->waiting_writers > 0) {
        rwlock->waiting_readers++;
        pthread_cleanup_push(rin_pthread_rwlock_wait_cancel_cleanup,
                             &cleanup);
        result = pthread_cond_wait(&rwlock->can_read, &rwlock->mutex);
        pthread_cleanup_pop(0);
        if (result != 0) {
            int lock_result = rin_pthread_rwlock_reacquire_mutex(rwlock);
            int notify_result;
            int unlock_result;
            if (lock_result != 0) return lock_result;
            --rwlock->waiting_readers;
            notify_result = rin_pthread_rwlock_notify_waiters_locked(rwlock);
            unlock_result = pthread_mutex_unlock(&rwlock->mutex);
            if (notify_result != 0) return notify_result;
            return unlock_result != 0 ? unlock_result : result;
        }
        --rwlock->waiting_readers;
    }
    result = rin_pthread_rwlock_reader_try_acquire(rwlock, &notify_writer);
    if (result != 1) {
        int unlock_result = pthread_mutex_unlock(&rwlock->mutex);
        if (unlock_result != 0) return unlock_result;
        return result != 0 ? result : EBUSY;
    }
    result = pthread_mutex_unlock(&rwlock->mutex);
    if (result != 0) {
        rin_pthread_rwlock_rollback_acquire(rwlock, 0);
        return result;
    }
    return 0;
}

int pthread_rwlock_wrlock(pthread_rwlock_t* rwlock) {
    int result;
    RinPthreadRwlockWaitCleanup cleanup;
    if (!rwlock) return EINVAL;
    cleanup.rwlock = rwlock;
    cleanup.writer = 1;
    result = pthread_mutex_lock(&rwlock->mutex);
    if (result != 0) return result;
    result = rin_pthread_rwlock_writer_waiter_add_locked(rwlock);
    if (result != 0) {
        int unlock_result = pthread_mutex_unlock(&rwlock->mutex);
        return unlock_result != 0 ? unlock_result : result;
    }
    while (rin_pthread_rwlock_writer_active(rwlock) ||
           rin_pthread_rwlock_reader_count(rwlock) > 0) {
        pthread_cleanup_push(rin_pthread_rwlock_wait_cancel_cleanup,
                             &cleanup);
        result = pthread_cond_wait(&rwlock->can_write, &rwlock->mutex);
        pthread_cleanup_pop(0);
        if (result != 0) {
            int lock_result = rin_pthread_rwlock_reacquire_mutex(rwlock);
            int notify_result;
            int unlock_result;
            if (lock_result != 0) return lock_result;
            rin_pthread_rwlock_writer_waiter_remove_locked(rwlock);
            notify_result = rin_pthread_rwlock_notify_waiters_locked(rwlock);
            unlock_result = pthread_mutex_unlock(&rwlock->mutex);
            if (notify_result != 0) return notify_result;
            return unlock_result != 0 ? unlock_result : result;
        }
    }
    rin_pthread_rwlock_writer_mark_active(rwlock);
    rin_pthread_rwlock_writer_waiter_remove_locked(rwlock);
    result = pthread_mutex_unlock(&rwlock->mutex);
    if (result != 0) {
        rin_pthread_rwlock_rollback_acquire(rwlock, 1);
        return result;
    }
    return 0;
}

static int rin_pthread_rwlock_timedlock_impl(
    pthread_rwlock_t* rwlock, const struct timespec* abstime,
    clockid_t clock_id, int writer) {
    struct timespec checked_abstime;
    int result;
    int acquired = 0;
    int waiter_registered = 0;
    int notify_writer = 0;
    RinPthreadRwlockWaitCleanup cleanup;
    if (!rwlock || !abstime) return EINVAL;

    if (clock_id != CLOCK_REALTIME && clock_id != CLOCK_MONOTONIC)
        return EINVAL;
    if (abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000L)
        return EINVAL;
    if (!writer) {
        result = rin_pthread_rwlock_reader_try_acquire(
            rwlock, &notify_writer);
        if (result == 1) return 0;
        if (result != 0) return result;
        result = rin_pthread_rwlock_notify_reader_change(
            rwlock, notify_writer);
        if (result != 0) return result;
    }
    /* This mutex protects only the rwlock's bookkeeping. Its short internal
     * contention must not consume the caller's deadline: if the rwlock is
     * immediately available, the timed operation must still acquire it. */
    result = pthread_mutex_lock(&rwlock->mutex);
    if (result != 0) return result;
    cleanup.rwlock = rwlock;
    cleanup.writer = writer;

    if ((writer && (rin_pthread_rwlock_writer_active(rwlock) ||
                    rin_pthread_rwlock_reader_count(rwlock) > 0)) ||
        (!writer && (rin_pthread_rwlock_writer_active(rwlock) ||
                     rin_pthread_rwlock_writer_pending(rwlock) ||
                     rwlock->waiting_writers > 0))) {
        result = _rin_time_snapshot_user_timespec(
            clock_id, abstime, &checked_abstime);
        if (result != 0) {
            int unlock_result = pthread_mutex_unlock(&rwlock->mutex);
            return unlock_result != 0 ? unlock_result : result;
        }
        abstime = &checked_abstime;
    }

    if (writer) {
        result = rin_pthread_rwlock_writer_waiter_add_locked(rwlock);
        if (result != 0) {
            int unlock_result = pthread_mutex_unlock(&rwlock->mutex);
            return unlock_result != 0 ? unlock_result : result;
        }
        waiter_registered = 1;
        while (rin_pthread_rwlock_writer_active(rwlock) ||
               rin_pthread_rwlock_reader_count(rwlock) > 0) {
            pthread_cleanup_push(rin_pthread_rwlock_wait_cancel_cleanup,
                                 &cleanup);
            result = pthread_cond_clockwait(&rwlock->can_write,
                                           &rwlock->mutex, clock_id, abstime);
            pthread_cleanup_pop(0);
            if (result != 0) {
                int lock_result = rin_pthread_rwlock_reacquire_mutex(rwlock);
                int notify_result;
                int unlock_result;
                if (lock_result != 0) return lock_result;
                if (result == ETIMEDOUT &&
                    !rin_pthread_rwlock_writer_active(rwlock) &&
                    rin_pthread_rwlock_reader_count(rwlock) == 0 &&
                    rwlock->waiting_writers == 1) {
                    rin_pthread_rwlock_writer_mark_active(rwlock);
                    rin_pthread_rwlock_writer_waiter_remove_locked(rwlock);
                    waiter_registered = 0;
                    acquired = 1;
                    result = 0;
                    break;
                }
                rin_pthread_rwlock_writer_waiter_remove_locked(rwlock);
                waiter_registered = 0;
                notify_result = rin_pthread_rwlock_notify_waiters_locked(
                    rwlock);
                unlock_result = pthread_mutex_unlock(&rwlock->mutex);
                if (notify_result != 0) return notify_result;
                return unlock_result != 0 ? unlock_result : result;
            }
        }
        if (!acquired) {
            if (!rin_pthread_rwlock_writer_active(rwlock) &&
                rin_pthread_rwlock_reader_count(rwlock) == 0) {
                rin_pthread_rwlock_writer_mark_active(rwlock);
            } else {
                (void)rin_pthread_rwlock_notify_waiters_locked(rwlock);
                (void)pthread_mutex_unlock(&rwlock->mutex);
                return EBUSY;
            }
        }
        if (waiter_registered) {
            rin_pthread_rwlock_writer_waiter_remove_locked(rwlock);
            waiter_registered = 0;
        }
    } else {
        while (rin_pthread_rwlock_writer_active(rwlock) ||
               rin_pthread_rwlock_writer_pending(rwlock) ||
               rwlock->waiting_writers > 0) {
            rwlock->waiting_readers++;
            pthread_cleanup_push(rin_pthread_rwlock_wait_cancel_cleanup,
                                 &cleanup);
            result = pthread_cond_clockwait(&rwlock->can_read,
                                           &rwlock->mutex, clock_id, abstime);
            pthread_cleanup_pop(0);
            if (result != 0) {
                int lock_result = rin_pthread_rwlock_reacquire_mutex(rwlock);
                int notify_result;
                int unlock_result;
                if (lock_result != 0) return lock_result;
                --rwlock->waiting_readers;
                if (result == ETIMEDOUT &&
                    !rin_pthread_rwlock_writer_active(rwlock) &&
                    !rin_pthread_rwlock_writer_pending(rwlock) &&
                    rwlock->waiting_writers == 0) {
                    result = rin_pthread_rwlock_reader_try_acquire(
                        rwlock, &notify_writer);
                    if (result == 1) {
                        acquired = 1;
                        result = 0;
                        break;
                    }
                    if (result == 0) result = ETIMEDOUT;
                }
                if (result != 0) {
                    notify_result =
                        rin_pthread_rwlock_notify_waiters_locked(rwlock);
                    unlock_result = pthread_mutex_unlock(&rwlock->mutex);
                    if (notify_result != 0) return notify_result;
                    return unlock_result != 0 ? unlock_result : result;
                }
                break;
            }
            --rwlock->waiting_readers;
        }
        if (!acquired) {
            if (!rin_pthread_rwlock_writer_active(rwlock) &&
                !rin_pthread_rwlock_writer_pending(rwlock) &&
                rwlock->waiting_writers == 0) {
                result = rin_pthread_rwlock_reader_try_acquire(
                    rwlock, &notify_writer);
                if (result != 1) {
                    (void)rin_pthread_rwlock_notify_waiters_locked(rwlock);
                    (void)pthread_mutex_unlock(&rwlock->mutex);
                    return result != 0 ? result : EBUSY;
                }
            } else {
                (void)pthread_mutex_unlock(&rwlock->mutex);
                return EBUSY;
            }
        }
    }

    result = pthread_mutex_unlock(&rwlock->mutex);
    if (result != 0) {
        rin_pthread_rwlock_rollback_acquire(rwlock, writer);
        return result;
    }
    return 0;
}

int pthread_rwlock_timedrdlock(pthread_rwlock_t* rwlock,
                               const struct timespec* abstime) {
    int saved_errno = errno;
    int result = rin_pthread_rwlock_timedlock_impl(
        rwlock, abstime, CLOCK_REALTIME, 0);
    errno = saved_errno;
    return result;
}

int pthread_rwlock_timedwrlock(pthread_rwlock_t* rwlock,
                               const struct timespec* abstime) {
    int saved_errno = errno;
    int result = rin_pthread_rwlock_timedlock_impl(
        rwlock, abstime, CLOCK_REALTIME, 1);
    errno = saved_errno;
    return result;
}

int pthread_rwlock_clockrdlock(pthread_rwlock_t* rwlock, clockid_t clock_id,
                               const struct timespec* abstime) {
    int saved_errno = errno;
    int result = rin_pthread_rwlock_timedlock_impl(
        rwlock, abstime, clock_id, 0);
    errno = saved_errno;
    return result;
}

int pthread_rwlock_clockwrlock(pthread_rwlock_t* rwlock, clockid_t clock_id,
                               const struct timespec* abstime) {
    int saved_errno = errno;
    int result = rin_pthread_rwlock_timedlock_impl(
        rwlock, abstime, clock_id, 1);
    errno = saved_errno;
    return result;
}

int pthread_rwlock_tryrdlock(pthread_rwlock_t* rwlock) {
    int result;
    int notify_writer;
    if (!rwlock) return EINVAL;
    result = rin_pthread_rwlock_reader_try_acquire(rwlock, &notify_writer);
    if (result == 1) return 0;
    if (result != 0) return result;
    result = rin_pthread_rwlock_notify_reader_change(rwlock, notify_writer);
    return result != 0 ? result : EBUSY;
}

int pthread_rwlock_trywrlock(pthread_rwlock_t* rwlock) {
    int result;
    if (!rwlock) return EINVAL;
    result = pthread_mutex_trylock(&rwlock->mutex);
    if (result != 0) return result;
    if (!rin_pthread_rwlock_writer_try_activate(rwlock)) {
        result = pthread_mutex_unlock(&rwlock->mutex);
        return result != 0 ? result : EBUSY;
    }
    result = pthread_mutex_unlock(&rwlock->mutex);
    if (result != 0) {
        rin_pthread_rwlock_rollback_acquire(rwlock, 1);
        return result;
    }
    return 0;
}

int pthread_rwlock_unlock(pthread_rwlock_t* rwlock) {
    int notify_result;
    int unlock_result;
    int notify_writer = 0;
    if (!rwlock) return EINVAL;
    if (!rin_pthread_rwlock_writer_active(rwlock)) {
        notify_result = rin_pthread_rwlock_reader_drop(rwlock,
                                                        &notify_writer);
        if (notify_result != 0) return notify_result;
        return rin_pthread_rwlock_notify_reader_change(rwlock,
                                                        notify_writer);
    }
    unlock_result = pthread_mutex_lock(&rwlock->mutex);
    if (unlock_result != 0) return unlock_result;
    if (rin_pthread_rwlock_writer_active(rwlock)) {
        rin_pthread_rwlock_writer_clear_active(rwlock);
    } else if (rin_pthread_rwlock_reader_count(rwlock) > 0) {
        (void)rin_pthread_rwlock_reader_drop(rwlock, &notify_writer);
    } else {
        unlock_result = pthread_mutex_unlock(&rwlock->mutex);
        return unlock_result != 0 ? unlock_result : EPERM;
    }

    notify_result = rin_pthread_rwlock_notify_waiters_locked(rwlock);
    unlock_result = pthread_mutex_unlock(&rwlock->mutex);
    return notify_result != 0 ? notify_result : unlock_result;
}

/* 初期化印の後ろに12 bitのnext/serving ticketを持ち、待機数を上限化する。 */
#define RIN_PTHREAD_SPIN_SIGNATURE UINT32_C(0xa5000000)
#define RIN_PTHREAD_SPIN_SIGNATURE_MASK UINT32_C(0xff000000)
#define RIN_PTHREAD_SPIN_NEXT_SHIFT 12u
#define RIN_PTHREAD_SPIN_TICKET_MASK UINT32_C(0x00000fff)
#define RIN_PTHREAD_SPIN_NEXT_MASK UINT32_C(0x00fff000)
#define RIN_PTHREAD_SPIN_YIELD_INTERVAL 4096u

static uint32_t rin_pthread_spin_next(uint32_t state)
{
    return (state >> RIN_PTHREAD_SPIN_NEXT_SHIFT) &
        RIN_PTHREAD_SPIN_TICKET_MASK;
}

static uint32_t rin_pthread_spin_serving(uint32_t state)
{
    return state & RIN_PTHREAD_SPIN_TICKET_MASK;
}

static uint32_t rin_pthread_spin_outstanding(uint32_t state)
{
    return (rin_pthread_spin_next(state) -
            rin_pthread_spin_serving(state)) &
        RIN_PTHREAD_SPIN_TICKET_MASK;
}

static int rin_pthread_spin_state_valid(uint32_t state)
{
    return (state & RIN_PTHREAD_SPIN_SIGNATURE_MASK) ==
        RIN_PTHREAD_SPIN_SIGNATURE;
}

static void rin_pthread_spin_relax(void)
{
#if defined(__i386__) || defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

static int rin_pthread_spin_init_impl(pthread_spinlock_t* lock, int pshared)
{
    if (lock == NULL || (pshared != PTHREAD_PROCESS_PRIVATE &&
                         pshared != PTHREAD_PROCESS_SHARED))
        return EINVAL;
#if defined(RIN_PTHREAD_PROCESS_SHARED_UNSUPPORTED)
    if (pshared == PTHREAD_PROCESS_SHARED) return ENOTSUP;
#endif
    /* Process-shared locks use the same lock-free word in shared mappings. */
    __atomic_store_n(&lock->state, RIN_PTHREAD_SPIN_SIGNATURE,
                     __ATOMIC_RELEASE);
    return 0;
}

int pthread_spin_init(pthread_spinlock_t* lock, int pshared)
{
    int saved_errno = errno;
    int result = rin_pthread_spin_init_impl(lock, pshared);
    errno = saved_errno;
    return result;
}

static int rin_pthread_spin_destroy_impl(pthread_spinlock_t* lock)
{
    uint32_t state;
    if (lock == NULL) return EINVAL;
    state = __atomic_load_n(&lock->state, __ATOMIC_ACQUIRE);
    for (;;) {
        if (!rin_pthread_spin_state_valid(state)) return EINVAL;
        if (rin_pthread_spin_outstanding(state) != 0u) return EBUSY;
        if (__atomic_compare_exchange_n(&lock->state, &state, 0u, 0,
                                        __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            return 0;
    }
}

int pthread_spin_destroy(pthread_spinlock_t* lock)
{
    int saved_errno = errno;
    int result = rin_pthread_spin_destroy_impl(lock);
    errno = saved_errno;
    return result;
}

static int rin_pthread_spin_trylock_impl(pthread_spinlock_t* lock)
{
    uint32_t state;
    if (lock == NULL) return EINVAL;
    state = __atomic_load_n(&lock->state, __ATOMIC_ACQUIRE);
    for (;;) {
        uint32_t next;
        if (!rin_pthread_spin_state_valid(state)) return EINVAL;
        if (rin_pthread_spin_outstanding(state) != 0u) return EBUSY;
        next = (rin_pthread_spin_next(state) + 1u) &
            RIN_PTHREAD_SPIN_TICKET_MASK;
        if (__atomic_compare_exchange_n(
                &lock->state, &state,
                (state & ~RIN_PTHREAD_SPIN_NEXT_MASK) |
                    (next << RIN_PTHREAD_SPIN_NEXT_SHIFT),
                0, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE))
            return 0;
    }
}

int pthread_spin_trylock(pthread_spinlock_t* lock)
{
    int saved_errno = errno;
    int result = rin_pthread_spin_trylock_impl(lock);
    errno = saved_errno;
    return result;
}

static int rin_pthread_spin_lock_impl(pthread_spinlock_t* lock)
{
    uint32_t state;
    uint32_t ticket;
    uint32_t spins = 0u;
    if (lock == NULL) return EINVAL;
    state = __atomic_load_n(&lock->state, __ATOMIC_ACQUIRE);
    for (;;) {
        uint32_t next;
        uint32_t outstanding;
        if (!rin_pthread_spin_state_valid(state)) return EINVAL;
        outstanding = rin_pthread_spin_outstanding(state);
        if (outstanding == RIN_PTHREAD_SPIN_TICKET_MASK) return EAGAIN;
        ticket = rin_pthread_spin_next(state);
        next = (ticket + 1u) & RIN_PTHREAD_SPIN_TICKET_MASK;
        if (__atomic_compare_exchange_n(
                &lock->state, &state,
                (state & ~RIN_PTHREAD_SPIN_NEXT_MASK) |
                    (next << RIN_PTHREAD_SPIN_NEXT_SHIFT),
                0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            break;
    }

    for (;;) {
        if (!rin_pthread_spin_state_valid(state)) return EINVAL;
        if (rin_pthread_spin_serving(state) == ticket) return 0;
        if (++spins >= RIN_PTHREAD_SPIN_YIELD_INTERVAL) {
            (void)sched_yield();
            spins = 0u;
        } else {
            rin_pthread_spin_relax();
        }
        state = __atomic_load_n(&lock->state, __ATOMIC_ACQUIRE);
    }
}

int pthread_spin_lock(pthread_spinlock_t* lock)
{
    int saved_errno = errno;
    int result = rin_pthread_spin_lock_impl(lock);
    errno = saved_errno;
    return result;
}

static int rin_pthread_spin_unlock_impl(pthread_spinlock_t* lock)
{
    uint32_t state;
    if (lock == NULL) return EINVAL;
    state = __atomic_load_n(&lock->state, __ATOMIC_ACQUIRE);
    for (;;) {
        uint32_t serving;
        if (!rin_pthread_spin_state_valid(state) ||
            rin_pthread_spin_outstanding(state) == 0u)
            return EINVAL;
        serving = (rin_pthread_spin_serving(state) + 1u) &
            RIN_PTHREAD_SPIN_TICKET_MASK;
        if (__atomic_compare_exchange_n(
                &lock->state, &state,
                (state & ~RIN_PTHREAD_SPIN_TICKET_MASK) | serving, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 0;
    }
}

int pthread_spin_unlock(pthread_spinlock_t* lock)
{
    int saved_errno = errno;
    int result = rin_pthread_spin_unlock_impl(lock);
    errno = saved_errno;
    return result;
}

int pthread_sigmask(int how, const sigset_t* set, sigset_t* oldset)
{
    intptr_t result;
    sigset_t set_snapshot = 0u;
    const sigset_t* effective_set = set;
    int saved_errno = errno;
    if (set && how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK) {
        errno = saved_errno;
        return EINVAL;
    }
    if (set) {
        if (__rin_signal_mask_snapshot(set, &set_snapshot) != 0) {
            const int error = errno != 0 ? errno : EFAULT;
            errno = saved_errno;
            return error;
        }
        effective_set = &set_snapshot;
    }
    result = _RIN_PTHREAD_SIGMASK_SYSCALL4(
        SYS_rt_sigprocmask, how, effective_set, oldset, sizeof(sigset_t));
    int error = _rin_pthread_error_from_result(result);
    errno = saved_errno;
    return error;
}

int pthread_kill(pthread_t thread, int sig)
{
    intptr_t result;
    intptr_t process_id;
    int saved_errno = errno;
    if (sig < 0 || sig >= NSIG || sig == __RIN_SIGCANCEL ||
        __rin_signal_is_private_timer_wake(sig)) return EINVAL;
    process_id = _RIN_PTHREAD_SYSCALL0(SYS_GETPID);
    if (process_id <= 0) {
        int error = _rin_pthread_error_from_result(process_id);
        errno = saved_errno;
        return error;
    }
    result = _syscall3((uintptr_t)SYS_tgkill, (uintptr_t)process_id,
                       (uintptr_t)thread, (uintptr_t)sig);
    int error = _rin_pthread_error_from_result(result);
    errno = saved_errno;
    return error;
}
