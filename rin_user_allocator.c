/* SPDX-License-Identifier: MIT */
/*
 * RinOS user-space allocator.
 *
 * The kernel-facing contract is deliberately small: the runtime supplies
 * anonymous-map and unmap hooks, while all block metadata, bins, splitting,
 * coalescing, and ownership decisions remain in this file.  A map header is
 * stored inside the mapping itself, so the allocator does not need a hidden
 * kernel-side allocation table.
 */

#include "rin_user_allocator.h"

#include <stdint.h>

#define RIN_USER_PAGE_SIZE ((size_t)4096u)
#define RIN_USER_BLOCK_ALIGNMENT 16u
#define RIN_USER_ARENA_CHUNK_SIZE ((size_t)64u * 1024u)
#define RIN_USER_ARENA_BOUNDARY_WORDS \
    ((RIN_USER_ARENA_CHUNK_SIZE / RIN_USER_BLOCK_ALIGNMENT + 63u) / 64u)
#define RIN_USER_ARENA_MIN_BLOCKS 8u
#define RIN_USER_ARENA_MAX_ALLOCATION ((size_t)32768u)
#define RIN_USER_ARENA_CLASS_COUNT 12u
#define RIN_USER_FREE_TREE_MAX_HEIGHT 32u
#define RIN_USER_MAP_TREE_MAX_HEIGHT 64u
#define RIN_USER_ARENA_LARGE_CLASS UINT16_MAX
#define RIN_USER_ARENA_MAP_MAGIC UINT32_C(0x52494e4d)
#define RIN_USER_ARENA_MAGIC_ALLOCATED UINT32_C(0x52494e41)
#define RIN_USER_ARENA_MAGIC_FREE UINT32_C(0x46524545)
#define RIN_USER_ARENA_MAGIC_CACHED UINT32_C(0x43414348)
#define RIN_USER_ARENA_KIND 1u
#define RIN_USER_LARGE_KIND 2u
#define RIN_USER_BLOCK_FLAG_ALLOCATED 1u
#define RIN_USER_BLOCK_FLAG_FREE 2u
#define RIN_USER_BLOCK_FLAG_LARGE 4u
#define RIN_USER_BLOCK_FLAG_CACHED 8u
#define RIN_USER_ARENA_TAIL_GUARD UINT64_C(0x72696e2d68656170)
#define RIN_USER_ARENA_TAIL_GUARD_SIZE ((size_t)16u)
#define RIN_USER_FREE_POISON ((unsigned char)0xddu)
#define RIN_USER_ALLOCATOR_BACKTRACE_DEPTH 4u
#define RIN_USER_MAGAZINE_CAPACITY 8u
#define RIN_USER_MAGAZINE_MAX_BYTES ((size_t)16u * 1024u)
#define RIN_USER_MAGAZINE_REFILL_COUNT 8u
#define RIN_USER_MAGAZINE_ACTIVITY_BATCH 256u
#define RIN_USER_MAGAZINE_REAP_CADENCE 1u
#define RIN_USER_REAPER_REMOTE_FREE_BATCH 8u
#define RIN_USER_MAGAZINE_IDLE_EPOCHS 128u
#define RIN_USER_ALLOCATOR_METRICS_VERSION 1u

typedef unsigned int RinUserAllocatorPthreadKey;
extern int pthread_key_create(RinUserAllocatorPthreadKey* key,
                              void (*destructor)(void*))
    __attribute__((weak));
extern int pthread_setspecific(RinUserAllocatorPthreadKey key,
                               const void* value) __attribute__((weak));
extern void rin_runtime_allocator_map_insert_failure(
    uint32_t reason, uintptr_t map, uintptr_t root, uintptr_t map_size,
    uintptr_t data_offset, uintptr_t data_end) __attribute__((weak));
extern void rin_runtime_allocator_failure_context(
    uint32_t reason, uintptr_t map, uintptr_t size,
    uintptr_t class_index, uintptr_t cache_enabled,
    uintptr_t attempt) __attribute__((weak));

/* Cache arena selection and a bounded set of same-thread blocks. Cross-thread
 * frees still return directly to the owning arena under its lock. */
#if defined(__GNUC__) || defined(__clang__)
#define RIN_USER_THREAD_LOCAL __thread
#define RIN_USER_THREAD_LOCAL_AVAILABLE 1
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define RIN_USER_THREAD_LOCAL _Thread_local
#define RIN_USER_THREAD_LOCAL_AVAILABLE 1
#else
#define RIN_USER_THREAD_LOCAL
#define RIN_USER_THREAD_LOCAL_AVAILABLE 0
#endif

#ifndef RIN_USER_ALLOCATOR_DEBUG_GUARD
#define RIN_USER_ALLOCATOR_DEBUG_GUARD 0
#endif

#ifndef RIN_USER_ALLOCATOR_DEBUG_GRAPH_CHECK
#define RIN_USER_ALLOCATOR_DEBUG_GRAPH_CHECK 0
#endif

#define RIN_USER_PROT_NONE 0

typedef struct RinUserAllocatorMap RinUserAllocatorMap;
typedef struct RinUserAllocationHeader RinUserAllocationHeader;

typedef struct RinUserFreeLinks {
    struct RinUserFreeLinks* left;
    struct RinUserFreeLinks* right;
    struct RinUserFreeLinks* parent;
    uint32_t height;
} RinUserFreeLinks;

struct RinUserAllocationHeader {
    size_t total_size;
    size_t previous_size;
    size_t requested_size;
    uintptr_t map;
    uint32_t magic;
    uint16_t flags;
    uint16_t bin_index;
    uint64_t reserved;
    uint32_t backtrace_count;
    uint32_t reserved2;
    uint64_t reserved3;
    uint64_t owner_token;
    uint32_t owner_generation;
    uint32_t reserved4;
    RinUserAllocationHeader* volatile remote_next;
    volatile uint32_t remote_state;
    uint32_t reserved5;
    uintptr_t backtrace[RIN_USER_ALLOCATOR_BACKTRACE_DEPTH];
} __attribute__((aligned(RIN_USER_BLOCK_ALIGNMENT)));

/* This keeps every user payload naturally 16-byte aligned on both targets. */
_Static_assert(_Alignof(RinUserAllocationHeader) >= RIN_USER_BLOCK_ALIGNMENT,
               "allocator block headers must be 16-byte aligned");
_Static_assert(sizeof(RinUserAllocationHeader) % RIN_USER_BLOCK_ALIGNMENT == 0u,
               "allocator block headers must be 16-byte aligned");

struct RinUserAllocatorMap {
    uint32_t magic;
    uint16_t kind;
    uint16_t reserved;
    size_t map_size;
    size_t data_offset;
    size_t data_end;
    RinUserAllocatorMap* next;
    RinUserAllocatorMap* list_previous;
    RinUserAllocatorMap* tree_left;
    RinUserAllocatorMap* tree_right;
    RinUserAllocatorMap* tree_parent;
    uint32_t tree_height;
    RinUserAllocatorMap* class_previous[RIN_USER_ARENA_CLASS_COUNT];
    RinUserAllocatorMap* class_next[RIN_USER_ARENA_CLASS_COUNT];
    uint16_t candidate_mask;
    uint16_t reserved_candidate;
    volatile unsigned lock;
    uint32_t reserved2;
    RinUserAllocationHeader* first;
    uint64_t block_boundary_index[RIN_USER_ARENA_BOUNDARY_WORDS];
    RinUserFreeLinks* free_tree_roots[RIN_USER_ARENA_CLASS_COUNT];
    RinUserAllocationHeader* volatile remote_free_head;
    volatile unsigned remote_free_lock;
    volatile uint64_t remote_free_depth;
    uint32_t remote_free_class_depth[RIN_USER_ARENA_CLASS_COUNT];
    volatile uint64_t remote_free_peak_depth;
    volatile uint64_t remote_free_enqueues;
    volatile uint64_t remote_free_drains;
    uint32_t remote_corrupt;
    uint32_t allocator_corrupt;
};

static RinUserAllocatorMap* rin_user_allocator_maps = 0;
static RinUserAllocatorMap* rin_user_allocator_map_tree_root = 0;
static RinUserAllocatorMap*
    rin_user_allocator_class_candidates[RIN_USER_ARENA_CLASS_COUNT] = {0};
static volatile unsigned rin_user_allocator_directory_corrupt = 0u;
static volatile unsigned rin_user_allocator_directory_lock = 0u;
static RinUserAllocatorMap* rin_user_allocator_reap_map_cursor = 0;

typedef struct RinUserAllocatorTlsCache {
    RinUserAllocatorMap* arena_by_class[RIN_USER_ARENA_CLASS_COUNT];
    RinUserAllocationHeader*
        magazine[RIN_USER_ARENA_CLASS_COUNT][RIN_USER_MAGAZINE_CAPACITY];
    uint64_t owner_token;
    uint64_t cached_bytes;
    uint64_t arena_lock_acquisitions;
    uint64_t magazine_hits;
    uint64_t magazine_refills;
    uint64_t magazine_flushes;
    volatile uint64_t last_activity_epoch;
    uint32_t owner_generation;
    uint32_t operations_since_epoch;
    uint32_t magazine_count[RIN_USER_ARENA_CLASS_COUNT];
    unsigned lock;
    unsigned registered;
    struct RinUserAllocatorTlsCache* registry_next;
} RinUserAllocatorTlsCache;

static RIN_USER_THREAD_LOCAL RinUserAllocatorTlsCache
    rin_user_allocator_tls_cache;
static RinUserAllocatorTlsCache* rin_user_allocator_cache_registry = 0;
static volatile unsigned rin_user_allocator_cache_registry_lock = 0u;
static RinUserAllocatorTlsCache* rin_user_allocator_reap_cache_cursor = 0;
static volatile unsigned rin_user_allocator_pthread_key_state = 0u;
static volatile uint64_t rin_user_allocator_next_owner_token = 1u;
static volatile uint32_t rin_user_allocator_fork_generation = 1u;
static volatile uint64_t rin_user_allocator_activity_epoch = 1u;
static RinUserAllocatorPthreadKey rin_user_allocator_pthread_key = 0u;
static volatile unsigned rin_user_allocator_fork_prepared = 0u;
static volatile uint64_t rin_user_allocator_retired_arena_lock_acquisitions = 0u;
static volatile uint64_t rin_user_allocator_retired_magazine_hits = 0u;
static volatile uint64_t rin_user_allocator_retired_magazine_refills = 0u;
static volatile uint64_t rin_user_allocator_retired_magazine_flushes = 0u;

static const uint32_t rin_user_size_classes[RIN_USER_ARENA_CLASS_COUNT] = {
    16u, 32u, 64u, 128u, 256u, 512u,
    1024u, 2048u, 4096u, 8192u, 16384u, 32768u,
};

static void rin_user_allocator_lock(volatile unsigned* lock)
{
    while (__atomic_exchange_n(lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__i386__) || defined(__x86_64__)
        __asm__ volatile("pause");
#endif
    }
}

static void rin_user_allocator_unlock(volatile unsigned* lock)
{
    __atomic_store_n(lock, 0u, __ATOMIC_RELEASE);
}

static void rin_user_cache_lock(RinUserAllocatorTlsCache* cache)
{
    rin_user_allocator_lock(&cache->lock);
}

static void rin_user_cache_unlock(RinUserAllocatorTlsCache* cache)
{
    rin_user_allocator_unlock(&cache->lock);
}

static void rin_user_allocator_drain_remote_frees_locked(
    RinUserAllocatorMap* map);
static int rin_user_allocator_candidate_refresh_locked(
    RinUserAllocatorMap* map);

static void rin_user_map_lock(RinUserAllocatorMap* map)
{
    rin_user_allocator_lock(&map->lock);
    __atomic_add_fetch(
        &rin_user_allocator_tls_cache.arena_lock_acquisitions, 1u,
        __ATOMIC_RELAXED);
    rin_user_allocator_drain_remote_frees_locked(map);
}

static void rin_user_allocator_thread_cache_destructor(void* value);
static int rin_user_allocator_thread_cache_ensure(
    RinUserAllocatorTlsCache* cache);
static int rin_user_allocator_cache_flush_locked(
    RinUserAllocatorTlsCache* cache);
static void rin_user_allocator_cache_reap_idle(uint64_t epoch);
static int rin_user_allocator_drain_all_remote_queues(void);
static void rin_user_allocator_drain_remote_frees_bounded_locked(
    RinUserAllocatorMap* map);

/* Compatibility declarations let older host fixtures keep using the old
 * bump backend while product runtimes migrate to map/unmap.  New product
 * code must provide the map hooks. */
extern void* rin_user_allocator_backend_allocate(size_t size)
    __attribute__((weak));
extern void rin_user_allocator_backend_release(void* pointer)
    __attribute__((weak));

/* Hosted allocator tests may provide sanitizer hooks.  A weak undefined
 * function in a freestanding PIE is not a reliable optional hook: its PLT/GOT
 * slot can be nonzero even though no resolver is present.  Product RIN images
 * have no ASan runtime, so omit those references unless a hosted build is
 * being used.  The free-list link prefix remains addressable because the
 * allocator stores metadata there while a block is free. */
#if defined(RIN_FREESTANDING) && RIN_FREESTANDING && \
    defined(RIN_USERSPACE) && RIN_USERSPACE
#define RIN_USER_ALLOCATOR_ASAN_HOOKS 0
#else
#define RIN_USER_ALLOCATOR_ASAN_HOOKS 1
#endif
#if RIN_USER_ALLOCATOR_ASAN_HOOKS
extern void __asan_poison_memory_region(const void* address, size_t size)
    __attribute__((weak));
extern void __asan_unpoison_memory_region(const void* address, size_t size)
    __attribute__((weak));
#endif

static void rin_user_asan_poison(const void* address, size_t size)
{
#if RIN_USER_ALLOCATOR_ASAN_HOOKS
    if (address && size != 0u && __asan_poison_memory_region)
        __asan_poison_memory_region(address, size);
#else
    (void)address;
    (void)size;
#endif
}

static void rin_user_asan_unpoison(const void* address, size_t size)
{
#if RIN_USER_ALLOCATOR_ASAN_HOOKS
    if (address && size != 0u && __asan_unpoison_memory_region)
        __asan_unpoison_memory_region(address, size);
#else
    (void)address;
    (void)size;
#endif
}

__attribute__((weak)) void* rin_user_allocator_backend_map(size_t size)
{
    if (rin_user_allocator_backend_allocate)
        return rin_user_allocator_backend_allocate(size);
    return (void*)0;
}

__attribute__((weak)) int rin_user_allocator_backend_unmap(void* pointer,
                                                            size_t size)
{
    (void)size;
    if (rin_user_allocator_backend_release) {
        rin_user_allocator_backend_release(pointer);
        return 0;
    }
    return -1;
}

__attribute__((weak)) int rin_user_allocator_backend_protect(void* pointer,
                                                              size_t size,
                                                              int prot)
{
    (void)pointer;
    (void)size;
    (void)prot;
    return -1;
}

__attribute__((weak)) void rin_user_allocator_corruption(void)
{
    /* A hosted test can observe this hook.  Product runtimes provide a
     * strong implementation that logs and terminates the process. */
}

__attribute__((weak)) size_t rin_user_allocator_capture_backtrace(
    uintptr_t* frames, size_t capacity)
{
    (void)frames;
    (void)capacity;
    return 0u;
}

static size_t rin_user_align_up(size_t value)
{
    const size_t mask = RIN_USER_BLOCK_ALIGNMENT - 1u;
    if (value > (size_t)-1 - mask) return 0u;
    return (value + mask) & ~mask;
}

static size_t rin_user_page_align_up(size_t value)
{
    const size_t mask = RIN_USER_PAGE_SIZE - 1u;
    if (value > (size_t)-1 - mask) return 0u;
    return (value + mask) & ~mask;
}

static size_t rin_user_min_block_size(void)
{
    size_t size = sizeof(RinUserAllocationHeader) +
                  RIN_USER_ARENA_TAIL_GUARD_SIZE +
                  sizeof(RinUserFreeLinks);
    return rin_user_align_up(size);
}

static size_t rin_user_min_allocated_block_size(void)
{
    size_t size = sizeof(RinUserAllocationHeader) +
                  RIN_USER_ARENA_TAIL_GUARD_SIZE +
                  RIN_USER_BLOCK_ALIGNMENT;
    return rin_user_align_up(size);
}

static size_t rin_user_block_minimum_size(uint32_t magic)
{
    if (magic == RIN_USER_ARENA_MAGIC_FREE)
        return rin_user_min_block_size();
    if (magic == RIN_USER_ARENA_MAGIC_ALLOCATED ||
        magic == RIN_USER_ARENA_MAGIC_CACHED)
        return rin_user_min_allocated_block_size();
    return 0u;
}

static size_t rin_user_block_total_for_request(size_t request)
{
    size_t payload = rin_user_align_up(request);
    size_t total;
    if (payload == 0u && request != 0u) return 0u;
    if (payload > (size_t)-1 - sizeof(RinUserAllocationHeader) -
                      RIN_USER_ARENA_TAIL_GUARD_SIZE)
        return 0u;
    total = payload + sizeof(RinUserAllocationHeader) +
            RIN_USER_ARENA_TAIL_GUARD_SIZE;
    total = rin_user_align_up(total);
    if (total != 0u && total < rin_user_min_block_size())
        total = rin_user_min_block_size();
    return total;
}

static unsigned rin_user_bin_for_size(size_t size)
{
    unsigned index;
    for (index = 0u; index < RIN_USER_ARENA_CLASS_COUNT; ++index) {
        if (size <= (size_t)rin_user_size_classes[index]) return index;
    }
    return RIN_USER_ARENA_CLASS_COUNT - 1u;
}

static unsigned char* rin_user_block_payload(RinUserAllocationHeader* block)
{
    return (unsigned char*)(block + 1);
}

static unsigned char* rin_user_block_tail(const RinUserAllocationHeader* block)
{
    return (unsigned char*)(uintptr_t)block + block->total_size -
           RIN_USER_ARENA_TAIL_GUARD_SIZE;
}

static void rin_user_block_store_tail(RinUserAllocationHeader* block)
{
    uint64_t guard = RIN_USER_ARENA_TAIL_GUARD;
    uint64_t inverse = ~RIN_USER_ARENA_TAIL_GUARD;
    unsigned char* tail = rin_user_block_tail(block);
    unsigned index;
    for (index = 0u; index < 8u; ++index) {
        tail[index] = (unsigned char)(guard & 0xffu);
        guard >>= 8u;
        tail[8u + index] = (unsigned char)(inverse & 0xffu);
        inverse >>= 8u;
    }
}

static void rin_user_block_poison_free(RinUserAllocationHeader* block)
{
    unsigned char* payload = rin_user_block_payload(block);
    size_t payload_size = block->total_size - sizeof(*block) -
                          RIN_USER_ARENA_TAIL_GUARD_SIZE;
    size_t index;
    for (index = 0u; index < payload_size; ++index)
        payload[index] = RIN_USER_FREE_POISON;
}

static int rin_user_block_tail_valid(const RinUserAllocationHeader* block)
{
    const unsigned char* tail = rin_user_block_tail(block);
    uint64_t guard = 0u;
    uint64_t inverse = 0u;
    unsigned index;
    for (index = 0u; index < 8u; ++index) {
        guard |= (uint64_t)tail[index] << (index * 8u);
        inverse |= (uint64_t)tail[8u + index] << (index * 8u);
    }
    return guard == RIN_USER_ARENA_TAIL_GUARD &&
           inverse == ~RIN_USER_ARENA_TAIL_GUARD;
}

static int rin_user_map_shape_valid(const RinUserAllocatorMap* map)
{
    uintptr_t base;
    uintptr_t end;
    size_t minimum_offset;
    size_t minimum_map_size;
    if (!map || map->magic != RIN_USER_ARENA_MAP_MAGIC ||
        (map->kind != RIN_USER_ARENA_KIND &&
         map->kind != RIN_USER_LARGE_KIND))
        return 0;
    minimum_offset = rin_user_align_up(sizeof(RinUserAllocatorMap));
    minimum_map_size = rin_user_min_block_size();
    if (minimum_offset == 0u || minimum_map_size == 0u ||
        map->data_offset < minimum_offset ||
        map->data_offset > (size_t)-1 - minimum_map_size ||
        map->data_offset + minimum_map_size > map->data_end ||
        map->data_end > map->map_size)
        return 0;
    base = (uintptr_t)map;
    if (base > UINTPTR_MAX - map->map_size) return 0;
    end = base + map->map_size;
    if (end <= base || ((base | map->data_offset) &
                        (RIN_USER_BLOCK_ALIGNMENT - 1u)) != 0u)
        return 0;
    return 1;
}

static int rin_user_map_range_valid(const RinUserAllocatorMap* map,
                                    uintptr_t address, size_t size)
{
    uintptr_t base;
    uintptr_t end;
    if (!rin_user_map_shape_valid(map)) return 0;
    base = (uintptr_t)map;
    end = base + map->map_size;
    if (address < base || address > end) return 0;
    return size <= (size_t)(end - address);
}

static int rin_user_block_boundary_test(
    const RinUserAllocatorMap* map, const RinUserAllocationHeader* block)
{
    uintptr_t address;
    uintptr_t begin;
    size_t offset;
    size_t bit_index;
    uint64_t mask;
    if (!map || !block || !rin_user_map_shape_valid(map)) return 0;
    address = (uintptr_t)block;
    begin = (uintptr_t)map + map->data_offset;
    if (address < begin || address >= (uintptr_t)map + map->data_end ||
        ((address - begin) & (RIN_USER_BLOCK_ALIGNMENT - 1u)) != 0u)
        return 0;
    if (map->kind == RIN_USER_LARGE_KIND)
        return block == map->first && address == begin;
    if (map->map_size != RIN_USER_ARENA_CHUNK_SIZE) return 0;
    offset = (size_t)(address - (uintptr_t)map);
    bit_index = offset / RIN_USER_BLOCK_ALIGNMENT;
    if (bit_index >= RIN_USER_ARENA_CHUNK_SIZE /
                         RIN_USER_BLOCK_ALIGNMENT)
        return 0;
    mask = UINT64_C(1) << (bit_index & 63u);
    return (__atomic_load_n(
                &map->block_boundary_index[bit_index >> 6u],
                __ATOMIC_ACQUIRE) & mask) != 0u;
}

static int rin_user_block_boundary_update(RinUserAllocatorMap* map,
                                          RinUserAllocationHeader* block,
                                          int present)
{
    uintptr_t address;
    uintptr_t begin;
    size_t offset;
    size_t bit_index;
    uint64_t mask;
    uint64_t previous_bits;
    if (!map || !block || map->kind != RIN_USER_ARENA_KIND ||
        map->map_size != RIN_USER_ARENA_CHUNK_SIZE ||
        !rin_user_map_shape_valid(map))
        return 0;
    address = (uintptr_t)block;
    begin = (uintptr_t)map + map->data_offset;
    if (address < begin || address >= (uintptr_t)map + map->data_end ||
        ((address - begin) & (RIN_USER_BLOCK_ALIGNMENT - 1u)) != 0u)
        return 0;
    offset = (size_t)(address - (uintptr_t)map);
    bit_index = offset / RIN_USER_BLOCK_ALIGNMENT;
    if (bit_index >= RIN_USER_ARENA_CHUNK_SIZE /
                         RIN_USER_BLOCK_ALIGNMENT)
        return 0;
    mask = UINT64_C(1) << (bit_index & 63u);
    if (present != 0) {
        previous_bits = __atomic_fetch_or(
            &map->block_boundary_index[bit_index >> 6u], mask,
            __ATOMIC_RELEASE);
        if ((previous_bits & mask) == 0u) return 1;
    } else {
        previous_bits = __atomic_fetch_and(
            &map->block_boundary_index[bit_index >> 6u], ~mask,
            __ATOMIC_RELEASE);
        if ((previous_bits & mask) != 0u) return 1;
    }
    __atomic_store_n(&map->allocator_corrupt, 1u, __ATOMIC_RELEASE);
    return 0;
}

static void rin_user_map_mark_corrupt(RinUserAllocatorMap* map)
{
    if (map)
        __atomic_store_n(&map->allocator_corrupt, 1u, __ATOMIC_RELEASE);
}

static RinUserAllocationHeader* rin_user_next_block(
    const RinUserAllocatorMap* map, RinUserAllocationHeader* block)
{
    uintptr_t address;
    uintptr_t end;
    if (!map || !block || block->total_size == 0u)
        return (RinUserAllocationHeader*)0;
    address = (uintptr_t)block;
    end = (uintptr_t)map + map->data_end;
    if (address < (uintptr_t)map + map->data_offset ||
        address > end || block->total_size > (size_t)(end - address))
        return (RinUserAllocationHeader*)0;
    address += block->total_size;
    return address == end ? (RinUserAllocationHeader*)0
                          : (RinUserAllocationHeader*)(uintptr_t)address;
}

static RinUserAllocationHeader* rin_user_previous_block(
    const RinUserAllocatorMap* map, RinUserAllocationHeader* block)
{
    uintptr_t address;
    if (!map || !block || block->previous_size == 0u)
        return (RinUserAllocationHeader*)0;
    address = (uintptr_t)block;
    if (address < (uintptr_t)map + map->data_offset + block->previous_size)
        return (RinUserAllocationHeader*)0;
    return (RinUserAllocationHeader*)(uintptr_t)(address -
                                                  block->previous_size);
}

static int rin_user_block_is_live(const RinUserAllocationHeader* block)
{
    uint32_t state;
    if (!block) return 0;
    state = __atomic_load_n(&block->remote_state, __ATOMIC_ACQUIRE);
    return (block->magic == RIN_USER_ARENA_MAGIC_ALLOCATED &&
            (block->flags == RIN_USER_BLOCK_FLAG_ALLOCATED ||
             block->flags == RIN_USER_BLOCK_FLAG_LARGE) &&
            state == 0u) ||
           (block->magic == RIN_USER_ARENA_MAGIC_CACHED &&
            block->flags == RIN_USER_BLOCK_FLAG_CACHED && state == 3u);
}

#if RIN_USER_ALLOCATOR_DEBUG_GRAPH_CHECK
static int rin_user_map_remote_queue_valid_locked(
    const RinUserAllocatorMap* map)
{
    const RinUserAllocationHeader* block;
    size_t maximum_nodes;
    size_t nodes = 0u;
    uint64_t depth;
    if (!map || map->kind != RIN_USER_ARENA_KIND) return 1;
    maximum_nodes = (map->data_end - map->data_offset) /
                        rin_user_min_allocated_block_size() +
                    1u;
    depth = __atomic_load_n(&map->remote_free_depth, __ATOMIC_RELAXED);
    block = __atomic_load_n(&map->remote_free_head, __ATOMIC_RELAXED);
    while (block) {
        uintptr_t address = (uintptr_t)block;
        if (++nodes > maximum_nodes ||
            !rin_user_map_range_valid(map, address, sizeof(*block)) ||
            address < (uintptr_t)map + map->data_offset ||
            !rin_user_block_boundary_test(map, block) ||
            block->map != (uintptr_t)map ||
            __atomic_load_n(&block->remote_state, __ATOMIC_ACQUIRE) != 1u)
            return 0;
        block = __atomic_load_n(&block->remote_next, __ATOMIC_RELAXED);
    }
    return nodes == depth;
}

static int rin_user_map_block_graph_valid(
    const RinUserAllocatorMap* map,
    size_t free_counts[RIN_USER_ARENA_CLASS_COUNT])
{
    uintptr_t begin;
    uintptr_t end;
    uintptr_t cursor;
    size_t previous_size = 0u;
    size_t maximum_blocks;
    size_t block_count = 0u;
    int saw_block = 0;

    unsigned index;
    if (!rin_user_map_shape_valid(map) || !free_counts) return 0;
    for (index = 0u; index < RIN_USER_ARENA_CLASS_COUNT; ++index)
        free_counts[index] = 0u;
    begin = (uintptr_t)map + map->data_offset;
    end = (uintptr_t)map + map->data_end;
    cursor = begin;
    maximum_blocks = (map->data_end - map->data_offset) /
                         rin_user_min_allocated_block_size() + 1u;
    while (cursor < end) {
        RinUserAllocationHeader* block =
            (RinUserAllocationHeader*)(uintptr_t)cursor;
        size_t capacity;
        size_t requested_size;
        uint32_t remote_state;
        uint32_t backtrace_count;
        if (++block_count > maximum_blocks ||
            !rin_user_block_boundary_test(map, block) ||
            block->map != (uintptr_t)map ||
            block->previous_size != previous_size ||
            block->total_size < rin_user_min_allocated_block_size() ||
            (block->total_size & (RIN_USER_BLOCK_ALIGNMENT - 1u)) != 0u ||
            block->total_size > (size_t)(end - cursor) ||
            (block->magic != RIN_USER_ARENA_MAGIC_ALLOCATED &&
             block->magic != RIN_USER_ARENA_MAGIC_FREE &&
             block->magic != RIN_USER_ARENA_MAGIC_CACHED))
            return 0;
        if (block->total_size < rin_user_block_minimum_size(block->magic))
            return 0;
        for (;;) {
            uint32_t state_after_fields;
            remote_state = __atomic_load_n(&block->remote_state,
                                           __ATOMIC_ACQUIRE);
            requested_size = __atomic_load_n(&block->requested_size,
                                             __ATOMIC_RELAXED);
            backtrace_count = __atomic_load_n(&block->backtrace_count,
                                              __ATOMIC_RELAXED);
            state_after_fields = __atomic_load_n(&block->remote_state,
                                                 __ATOMIC_ACQUIRE);
            if (remote_state == state_after_fields) break;
        }
        capacity = block->total_size - sizeof(*block) -
                   RIN_USER_ARENA_TAIL_GUARD_SIZE;
        if (block->magic == RIN_USER_ARENA_MAGIC_FREE) {
            if (block->flags != RIN_USER_BLOCK_FLAG_FREE ||
                requested_size != 0u ||
                block->bin_index != rin_user_bin_for_size(capacity) ||
                backtrace_count != 0u || block->owner_token != 0u ||
                block->owner_generation != 0u ||
                __atomic_load_n(&block->remote_next, __ATOMIC_RELAXED) != NULL ||
                (remote_state != 0u && remote_state != 2u))
                return 0;
            if (free_counts[block->bin_index] == SIZE_MAX) return 0;
            ++free_counts[block->bin_index];
        } else if (block->magic == RIN_USER_ARENA_MAGIC_CACHED) {
            if (block->flags != RIN_USER_BLOCK_FLAG_CACHED ||
                block->bin_index >= RIN_USER_ARENA_CLASS_COUNT ||
                capacity < (size_t)rin_user_size_classes[block->bin_index] ||
                block->owner_token == 0u ||
                block->owner_generation == 0u ||
                map->kind != RIN_USER_ARENA_KIND)
                return 0;
            if (remote_state == 2u) {
                if (requested_size != 0u || backtrace_count != 0u ||
                    __atomic_load_n(&block->remote_next,
                                    __ATOMIC_RELAXED) != NULL)
                    return 0;
            } else if (remote_state == 3u) {
                if (requested_size == 0u || requested_size > capacity ||
                    block->bin_index != rin_user_bin_for_size(requested_size) ||
                    backtrace_count > RIN_USER_ALLOCATOR_BACKTRACE_DEPTH ||
                    __atomic_load_n(&block->remote_next,
                                    __ATOMIC_RELAXED) != NULL)
                    return 0;
            } else if (remote_state == 1u) {
                if (requested_size == 0u || requested_size > capacity ||
                    block->bin_index != rin_user_bin_for_size(requested_size) ||
                    backtrace_count > RIN_USER_ALLOCATOR_BACKTRACE_DEPTH)
                    return 0;
            } else if (remote_state == 5u) {
                /* A remote free has claimed the block and is publishing it. */
                if (requested_size == 0u || requested_size > capacity ||
                    block->bin_index != rin_user_bin_for_size(requested_size) ||
                    backtrace_count > RIN_USER_ALLOCATOR_BACKTRACE_DEPTH ||
                    __atomic_load_n(&block->remote_next,
                                    __ATOMIC_RELAXED) != NULL)
                    return 0;
            } else if (remote_state == 4u) {
                /* Magazine allocation is initializing while state 4 is set. */
                if (__atomic_load_n(&block->remote_next,
                                    __ATOMIC_RELAXED) != NULL)
                    return 0;
            } else {
                return 0;
            }
        } else if (block->flags != RIN_USER_BLOCK_FLAG_ALLOCATED &&
                   block->flags != RIN_USER_BLOCK_FLAG_LARGE) {
            return 0;
        } else if (requested_size == 0u || requested_size > capacity ||
                   backtrace_count > RIN_USER_ALLOCATOR_BACKTRACE_DEPTH ||
                   (remote_state != 0u && remote_state != 1u &&
                    remote_state != 5u) ||
                   (map->kind == RIN_USER_LARGE_KIND &&
                    remote_state != 0u)) {
            return 0;
        } else if ((block->flags == RIN_USER_BLOCK_FLAG_ALLOCATED &&
                    (map->kind != RIN_USER_ARENA_KIND ||
                     block->bin_index >= RIN_USER_ARENA_CLASS_COUNT ||
                     block->bin_index !=
                         rin_user_bin_for_size(requested_size))) ||
                   (block->flags == RIN_USER_BLOCK_FLAG_LARGE &&
                    (map->kind != RIN_USER_LARGE_KIND ||
                     block->bin_index != RIN_USER_ARENA_LARGE_CLASS))) {
            return 0;
        }
        if (remote_state != 2u && remote_state != 4u &&
            !rin_user_block_tail_valid(block))
            return 0;
        saw_block = 1;
        previous_size = block->total_size;
        cursor += block->total_size;
    }
    return saw_block && cursor == end;
}
#endif

static int rin_user_header_is_exact(const RinUserAllocatorMap* map,
                                    RinUserAllocationHeader* candidate)
{
    RinUserAllocationHeader* previous;
    RinUserAllocationHeader* next;
    uintptr_t address;
    uintptr_t begin;
    uintptr_t end;
    size_t minimum_size;
    if (!rin_user_map_shape_valid(map) ||
        !rin_user_map_range_valid(map, (uintptr_t)candidate,
                                  sizeof(*candidate)) ||
        !rin_user_block_boundary_test(map, candidate))
        return 0;
    address = (uintptr_t)candidate;
    begin = (uintptr_t)map + map->data_offset;
    end = (uintptr_t)map + map->data_end;
    minimum_size = rin_user_block_minimum_size(candidate->magic);
    if (candidate->map != (uintptr_t)map ||
        minimum_size == 0u || candidate->total_size < minimum_size ||
        (candidate->total_size & (RIN_USER_BLOCK_ALIGNMENT - 1u)) != 0u ||
        candidate->total_size > (size_t)(end - address))
        return 0;
    if (address == begin) {
        if (candidate != map->first || candidate->previous_size != 0u)
            return 0;
    } else {
        if (candidate->previous_size <
                rin_user_min_allocated_block_size() ||
            (candidate->previous_size &
             (RIN_USER_BLOCK_ALIGNMENT - 1u)) != 0u ||
            candidate->previous_size > (size_t)(address - begin))
            return 0;
        previous = (RinUserAllocationHeader*)(uintptr_t)(
            address - candidate->previous_size);
        if (!rin_user_map_range_valid(map, (uintptr_t)previous,
                                      sizeof(*previous)) ||
            !rin_user_block_boundary_test(map, previous) ||
            previous->map != (uintptr_t)map ||
            previous->total_size != candidate->previous_size ||
            previous->total_size > (size_t)(end - (uintptr_t)previous) ||
            (previous->magic != RIN_USER_ARENA_MAGIC_ALLOCATED &&
             previous->magic != RIN_USER_ARENA_MAGIC_FREE &&
             previous->magic != RIN_USER_ARENA_MAGIC_CACHED) ||
            previous->total_size <
                rin_user_block_minimum_size(previous->magic))
            return 0;
    }
    address += candidate->total_size;
    if (address != end) {
        next = (RinUserAllocationHeader*)(uintptr_t)address;
        if (!rin_user_map_range_valid(map, address, sizeof(*next)) ||
            !rin_user_block_boundary_test(map, next) ||
            next->map != (uintptr_t)map ||
            next->previous_size != candidate->total_size ||
            next->total_size < rin_user_min_allocated_block_size() ||
            (next->total_size & (RIN_USER_BLOCK_ALIGNMENT - 1u)) != 0u ||
            next->total_size > (size_t)(end - address) ||
            (next->magic != RIN_USER_ARENA_MAGIC_ALLOCATED &&
             next->magic != RIN_USER_ARENA_MAGIC_FREE &&
             next->magic != RIN_USER_ARENA_MAGIC_CACHED) ||
            next->total_size < rin_user_block_minimum_size(next->magic))
            return 0;
    }
    return 1;
}

static RinUserAllocationHeader* rin_user_block_from_free_link(
    const RinUserAllocatorMap* map, RinUserFreeLinks* link)
{
    uintptr_t link_address;
    uintptr_t header_address;
    if (!map || !link) return (RinUserAllocationHeader*)0;
    link_address = (uintptr_t)link;
    if (link_address < (uintptr_t)map + map->data_offset +
                           sizeof(RinUserAllocationHeader) ||
        link_address > UINTPTR_MAX - sizeof(RinUserAllocationHeader))
        return (RinUserAllocationHeader*)0;
    header_address = link_address - sizeof(RinUserAllocationHeader);
    if (!rin_user_header_is_exact(
            map, (RinUserAllocationHeader*)(uintptr_t)header_address) ||
        (uintptr_t)rin_user_block_payload(
            (RinUserAllocationHeader*)(uintptr_t)header_address) !=
            link_address)
        return (RinUserAllocationHeader*)0;
    return (RinUserAllocationHeader*)(uintptr_t)header_address;
}

static int rin_user_free_tree_node_valid(
    RinUserAllocatorMap* map, RinUserFreeLinks* links, unsigned index,
    RinUserAllocationHeader** block_out)
{
    RinUserAllocationHeader* block;
    size_t capacity;
    uint32_t remote_state;
    if (!map || map->kind != RIN_USER_ARENA_KIND || !links ||
        index >= RIN_USER_ARENA_CLASS_COUNT ||
        (block = rin_user_block_from_free_link(map, links)) == NULL)
        return 0;
    capacity = block->total_size - sizeof(*block) -
               RIN_USER_ARENA_TAIL_GUARD_SIZE;
    remote_state = __atomic_load_n(&block->remote_state, __ATOMIC_ACQUIRE);
    if (block->magic != RIN_USER_ARENA_MAGIC_FREE ||
        block->flags != RIN_USER_BLOCK_FLAG_FREE ||
        block->requested_size != 0u || block->bin_index != index ||
        block->bin_index != rin_user_bin_for_size(capacity) ||
        block->owner_token != 0u || block->owner_generation != 0u ||
        __atomic_load_n(&block->remote_next, __ATOMIC_RELAXED) != NULL ||
        (remote_state != 0u && remote_state != 2u) ||
        (links->height == 0u ||
         links->height > RIN_USER_FREE_TREE_MAX_HEIGHT) ||
        !rin_user_block_tail_valid(block))
        return 0;
    if (block_out) *block_out = block;
    return 1;
}

static int rin_user_free_tree_compare(
    const RinUserAllocationHeader* lhs,
    const RinUserAllocationHeader* rhs)
{
    if (lhs->total_size < rhs->total_size) return -1;
    if (lhs->total_size > rhs->total_size) return 1;
    if ((uintptr_t)lhs < (uintptr_t)rhs) return -1;
    return (uintptr_t)lhs > (uintptr_t)rhs ? 1 : 0;
}

static int rin_user_free_tree_height(RinUserAllocatorMap* map,
                                     RinUserFreeLinks* links,
                                     unsigned index, uint32_t* height_out)
{
    if (!height_out) return 0;
    if (!links) {
        *height_out = 0u;
        return 1;
    }
    if (!rin_user_free_tree_node_valid(map, links, index, NULL)) return 0;
    *height_out = links->height;
    return 1;
}

static int rin_user_free_tree_update_height(RinUserAllocatorMap* map,
                                            RinUserFreeLinks* links,
                                            unsigned index)
{
    uint32_t left_height;
    uint32_t right_height;
    uint32_t height;
    if (!rin_user_free_tree_node_valid(map, links, index, NULL) ||
        !rin_user_free_tree_height(map, links->left, index, &left_height) ||
        !rin_user_free_tree_height(map, links->right, index, &right_height) ||
        (links->left && links->left->parent != links) ||
        (links->right && links->right->parent != links))
        return 0;
    height = left_height > right_height ? left_height : right_height;
    if (height >= RIN_USER_FREE_TREE_MAX_HEIGHT) return 0;
    links->height = height + 1u;
    return 1;
}

static int rin_user_free_tree_replace(RinUserAllocatorMap* map,
                                      unsigned index,
                                      RinUserFreeLinks* old_links,
                                      RinUserFreeLinks* new_links)
{
    RinUserFreeLinks* parent;
    if (!map || index >= RIN_USER_ARENA_CLASS_COUNT ||
        !rin_user_free_tree_node_valid(map, old_links, index, NULL))
        return 0;
    parent = old_links->parent;
    if (parent) {
        if (!rin_user_free_tree_node_valid(map, parent, index, NULL))
            return 0;
        if (parent->left == old_links) parent->left = new_links;
        else if (parent->right == old_links) parent->right = new_links;
        else return 0;
    } else {
        if (map->free_tree_roots[index] != old_links) return 0;
        map->free_tree_roots[index] = new_links;
    }
    if (new_links) {
        if (!rin_user_free_tree_node_valid(map, new_links, index, NULL))
            return 0;
        new_links->parent = parent;
    }
    return 1;
}

static int rin_user_free_tree_rotate_left(RinUserAllocatorMap* map,
                                           RinUserFreeLinks* root,
                                           unsigned index,
                                           RinUserFreeLinks** result_out)
{
    RinUserFreeLinks* pivot;
    RinUserFreeLinks* inner;
    if (!result_out ||
        !rin_user_free_tree_node_valid(map, root, index, NULL) ||
        (pivot = root->right) == NULL ||
        !rin_user_free_tree_node_valid(map, pivot, index, NULL) ||
        pivot->parent != root)
        return 0;
    inner = pivot->left;
    if (inner && (!rin_user_free_tree_node_valid(map, inner, index, NULL) ||
                  inner->parent != pivot))
        return 0;
    if (!rin_user_free_tree_replace(map, index, root, pivot)) return 0;
    pivot->left = root;
    root->parent = pivot;
    root->right = inner;
    if (inner) inner->parent = root;
    if (!rin_user_free_tree_update_height(map, root, index) ||
        !rin_user_free_tree_update_height(map, pivot, index))
        return 0;
    *result_out = pivot;
    return 1;
}

static int rin_user_free_tree_rotate_right(RinUserAllocatorMap* map,
                                            RinUserFreeLinks* root,
                                            unsigned index,
                                            RinUserFreeLinks** result_out)
{
    RinUserFreeLinks* pivot;
    RinUserFreeLinks* inner;
    if (!result_out ||
        !rin_user_free_tree_node_valid(map, root, index, NULL) ||
        (pivot = root->left) == NULL ||
        !rin_user_free_tree_node_valid(map, pivot, index, NULL) ||
        pivot->parent != root)
        return 0;
    inner = pivot->right;
    if (inner && (!rin_user_free_tree_node_valid(map, inner, index, NULL) ||
                  inner->parent != pivot))
        return 0;
    if (!rin_user_free_tree_replace(map, index, root, pivot)) return 0;
    pivot->right = root;
    root->parent = pivot;
    root->left = inner;
    if (inner) inner->parent = root;
    if (!rin_user_free_tree_update_height(map, root, index) ||
        !rin_user_free_tree_update_height(map, pivot, index))
        return 0;
    *result_out = pivot;
    return 1;
}

static int rin_user_free_tree_rebalance(RinUserAllocatorMap* map,
                                         RinUserFreeLinks* links,
                                         unsigned index)
{
    unsigned depth = 0u;
    while (links) {
        RinUserFreeLinks* subtree = links;
        RinUserFreeLinks* parent;
        uint32_t left_height;
        uint32_t right_height;
        if (++depth > RIN_USER_FREE_TREE_MAX_HEIGHT ||
            !rin_user_free_tree_update_height(map, links, index) ||
            !rin_user_free_tree_height(map, links->left, index,
                                       &left_height) ||
            !rin_user_free_tree_height(map, links->right, index,
                                       &right_height))
            return 0;
        if (left_height > right_height + 1u) {
            uint32_t left_left_height;
            uint32_t left_right_height;
            if (!links->left ||
                !rin_user_free_tree_height(map, links->left->left, index,
                                           &left_left_height) ||
                !rin_user_free_tree_height(map, links->left->right, index,
                                           &left_right_height))
                return 0;
            if (left_right_height > left_left_height) {
                RinUserFreeLinks* rotated;
                if (!rin_user_free_tree_rotate_left(
                        map, links->left, index, &rotated))
                    return 0;
            }
            if (!rin_user_free_tree_rotate_right(map, links, index,
                                                  &subtree))
                return 0;
        } else if (right_height > left_height + 1u) {
            uint32_t right_left_height;
            uint32_t right_right_height;
            if (!links->right ||
                !rin_user_free_tree_height(map, links->right->left, index,
                                           &right_left_height) ||
                !rin_user_free_tree_height(map, links->right->right, index,
                                           &right_right_height))
                return 0;
            if (right_left_height > right_right_height) {
                RinUserFreeLinks* rotated;
                if (!rin_user_free_tree_rotate_right(
                        map, links->right, index, &rotated))
                    return 0;
            }
            if (!rin_user_free_tree_rotate_left(map, links, index,
                                                 &subtree))
                return 0;
        }
        parent = subtree->parent;
        links = parent;
    }
    return 1;
}

static int rin_user_free_tree_insert(RinUserAllocatorMap* map,
                                      RinUserAllocationHeader* block,
                                      unsigned index)
{
    RinUserFreeLinks* links;
    RinUserFreeLinks* parent = NULL;
    RinUserFreeLinks* cursor;
    unsigned depth = 0u;
    if (!map || map->kind != RIN_USER_ARENA_KIND || !block ||
        index >= RIN_USER_ARENA_CLASS_COUNT || block->bin_index != index)
        return 0;
    links = (RinUserFreeLinks*)rin_user_block_payload(block);
    cursor = map->free_tree_roots[index];
    while (cursor) {
        RinUserAllocationHeader* cursor_block;
        int comparison;
        if (++depth > RIN_USER_FREE_TREE_MAX_HEIGHT ||
            !rin_user_free_tree_node_valid(map, cursor, index,
                                           &cursor_block) ||
            cursor->parent != parent)
            return 0;
        comparison = rin_user_free_tree_compare(block, cursor_block);
        if (comparison == 0) return 0;
        parent = cursor;
        cursor = comparison < 0 ? cursor->left : cursor->right;
    }
    links->left = NULL;
    links->right = NULL;
    links->parent = parent;
    links->height = 1u;
    if (!parent) {
        if (map->free_tree_roots[index] != NULL) return 0;
        map->free_tree_roots[index] = links;
        return 1;
    }
    {
        RinUserAllocationHeader* parent_block;
        if (!rin_user_free_tree_node_valid(map, parent, index,
                                           &parent_block))
            return 0;
        if (rin_user_free_tree_compare(block, parent_block) < 0) {
            if (parent->left != NULL) return 0;
            parent->left = links;
        } else {
            if (parent->right != NULL) return 0;
            parent->right = links;
        }
    }
    return rin_user_free_tree_rebalance(map, parent, index);
}

static int rin_user_free_tree_remove(RinUserAllocatorMap* map,
                                      RinUserAllocationHeader* block,
                                      unsigned index)
{
    RinUserFreeLinks* links;
    RinUserFreeLinks* left;
    RinUserFreeLinks* right;
    RinUserFreeLinks* parent;
    RinUserFreeLinks* rebalance_from;
    if (!map || map->kind != RIN_USER_ARENA_KIND || !block ||
        index >= RIN_USER_ARENA_CLASS_COUNT || block->bin_index != index)
        return 0;
    links = (RinUserFreeLinks*)rin_user_block_payload(block);
    if (!rin_user_free_tree_node_valid(map, links, index, NULL)) return 0;
    left = links->left;
    right = links->right;
    parent = links->parent;
    if (left && (!rin_user_free_tree_node_valid(map, left, index, NULL) ||
                 left->parent != links))
        return 0;
    if (right && (!rin_user_free_tree_node_valid(map, right, index, NULL) ||
                  right->parent != links))
        return 0;
    if (parent &&
        (!rin_user_free_tree_node_valid(map, parent, index, NULL) ||
         (parent->left != links && parent->right != links)))
        return 0;
    if (!parent && map->free_tree_roots[index] != links) return 0;

    if (!left || !right) {
        RinUserFreeLinks* child = left ? left : right;
        if (!rin_user_free_tree_replace(map, index, links, child)) return 0;
        rebalance_from = parent ? parent : child;
    } else {
        RinUserFreeLinks* successor = right;
        RinUserFreeLinks* successor_parent;
        unsigned successor_depth = 0u;
        while (successor->left) {
            if (++successor_depth > RIN_USER_FREE_TREE_MAX_HEIGHT ||
                !rin_user_free_tree_node_valid(map, successor, index, NULL) ||
                !rin_user_free_tree_node_valid(map, successor->left, index,
                                               NULL) ||
                successor->left->parent != successor)
                return 0;
            successor = successor->left;
        }
        if (!rin_user_free_tree_node_valid(map, successor, index, NULL))
            return 0;
        successor_parent = successor->parent;
        if (successor_parent != links) {
            RinUserFreeLinks* successor_right = successor->right;
            if (!successor_parent ||
                !rin_user_free_tree_node_valid(map, successor_parent, index,
                                               NULL) ||
                successor_parent->left != successor ||
                !rin_user_free_tree_replace(map, index, successor,
                                            successor_right))
                return 0;
            successor->right = right;
            right->parent = successor;
            rebalance_from = successor_parent;
        } else {
            rebalance_from = successor;
        }
        if (!rin_user_free_tree_replace(map, index, links, successor)) return 0;
        successor->left = left;
        left->parent = successor;
        if (!rin_user_free_tree_update_height(map, successor, index)) return 0;
    }
    links->left = NULL;
    links->right = NULL;
    links->parent = NULL;
    links->height = 0u;
    return rebalance_from
        ? rin_user_free_tree_rebalance(map, rebalance_from, index)
        : 1;
}

#if RIN_USER_ALLOCATOR_DEBUG_GRAPH_CHECK
static int rin_user_free_tree_validate_node(
    RinUserAllocatorMap* map, RinUserFreeLinks* links,
    RinUserFreeLinks* expected_parent, unsigned index,
    RinUserAllocationHeader* lower_bound,
    RinUserAllocationHeader* upper_bound, unsigned depth,
    size_t* count_out, uint32_t* height_out)
{
    RinUserAllocationHeader* block;
    uint32_t left_height;
    uint32_t right_height;
    uint32_t expected_height;
    size_t count = 0u;
    if (!links) {
        *count_out = 0u;
        *height_out = 0u;
        return 1;
    }
    if (depth > RIN_USER_FREE_TREE_MAX_HEIGHT ||
        !rin_user_free_tree_node_valid(map, links, index, &block) ||
        links->parent != expected_parent ||
        (lower_bound && rin_user_free_tree_compare(lower_bound, block) >= 0) ||
        (upper_bound && rin_user_free_tree_compare(block, upper_bound) >= 0) ||
        !rin_user_free_tree_validate_node(
            map, links->left, links, index, lower_bound, block, depth + 1u,
            &count, &left_height))
        return 0;
    *count_out = count;
    if (!rin_user_free_tree_validate_node(
            map, links->right, links, index, block, upper_bound, depth + 1u,
            &count, &right_height))
        return 0;
    if (count == SIZE_MAX) return 0;
    *count_out += count + 1u;
    expected_height = left_height > right_height ? left_height : right_height;
    if (expected_height >= RIN_USER_FREE_TREE_MAX_HEIGHT ||
        (left_height > right_height + 1u) ||
        (right_height > left_height + 1u) ||
        links->height != expected_height + 1u)
        return 0;
    *height_out = expected_height + 1u;
    return 1;
}
#endif

static int rin_user_map_free_lists_valid(RinUserAllocatorMap* map)
{
    uint64_t pending_class_depth = 0u;
    uint64_t depth;
    size_t maximum_nodes;
    RinUserAllocationHeader* head;
    unsigned pending_class;
    int valid;
    if (!rin_user_map_shape_valid(map) ||
        __atomic_load_n(&map->allocator_corrupt, __ATOMIC_ACQUIRE) != 0u)
        return 0;
    if (map->kind != RIN_USER_ARENA_KIND) {
        rin_user_allocator_lock((volatile unsigned*)&map->remote_free_lock);
        valid = __atomic_load_n(&map->remote_corrupt, __ATOMIC_RELAXED) == 0u;
        rin_user_allocator_unlock((volatile unsigned*)&map->remote_free_lock);
        if (!valid) rin_user_map_mark_corrupt(map);
        return valid;
    }

    maximum_nodes = (map->data_end - map->data_offset) /
                    rin_user_min_allocated_block_size() + 1u;
    /* The remote-free counters are published together under this lock.  A
     * map lock alone does not exclude a free from another thread, so reading
     * the per-class counters before taking it could observe a half-published
     * enqueue and falsely quarantine a healthy arena. */
    rin_user_allocator_lock((volatile unsigned*)&map->remote_free_lock);
    for (pending_class = 0u;
         pending_class < RIN_USER_ARENA_CLASS_COUNT; ++pending_class) {
        uint32_t class_depth = map->remote_free_class_depth[pending_class];
        if (UINT64_MAX - pending_class_depth < class_depth) {
            pending_class_depth = UINT64_MAX;
            break;
        }
        pending_class_depth += class_depth;
    }
    depth = __atomic_load_n(&map->remote_free_depth, __ATOMIC_RELAXED);
    head = __atomic_load_n(&map->remote_free_head, __ATOMIC_RELAXED);
    valid = __atomic_load_n(&map->remote_corrupt, __ATOMIC_RELAXED) == 0u &&
            pending_class_depth == depth && depth <= maximum_nodes &&
            ((depth == 0u) == (head == NULL));
    rin_user_allocator_unlock((volatile unsigned*)&map->remote_free_lock);
    if (!valid) {
        rin_user_map_mark_corrupt(map);
        return 0;
    }
#if RIN_USER_ALLOCATOR_DEBUG_GRAPH_CHECK
    unsigned index;
    size_t free_counts[RIN_USER_ARENA_CLASS_COUNT];
    int graph_valid;
    rin_user_allocator_lock((volatile unsigned*)&map->remote_free_lock);
    graph_valid =
        __atomic_load_n(&map->remote_corrupt, __ATOMIC_RELAXED) == 0u &&
        rin_user_map_block_graph_valid(map, free_counts) &&
        rin_user_map_remote_queue_valid_locked(map);
    rin_user_allocator_unlock((volatile unsigned*)&map->remote_free_lock);
    if (!graph_valid) {
        rin_user_map_mark_corrupt(map);
        return 0;
    }
    for (index = 0u; index < RIN_USER_ARENA_CLASS_COUNT; ++index) {
        RinUserFreeLinks* root = map->free_tree_roots[index];
        size_t tree_count = 0u;
        uint32_t tree_height = 0u;
        if (!rin_user_free_tree_validate_node(
                map, root, NULL, index, NULL, NULL, 1u, &tree_count,
                &tree_height) || tree_count != free_counts[index]) {
            rin_user_map_mark_corrupt(map);
            return 0;
        }
        (void)tree_height;
    }
    return 1;
#else
    return 1;
#endif
}

static RinUserAllocationHeader* rin_user_find_block_locked(
    const RinUserAllocatorMap* map, const void* pointer)
{
    uintptr_t target;
    RinUserAllocationHeader* block;
    if (!pointer || !rin_user_map_shape_valid(map)) return NULL;
    target = (uintptr_t)pointer;
    if (target < sizeof(RinUserAllocationHeader) ||
        !rin_user_map_range_valid(map, target, 1u))
        return NULL;
    block = (RinUserAllocationHeader*)(uintptr_t)(
        target - sizeof(RinUserAllocationHeader));
    if ((const void*)rin_user_block_payload(block) != pointer ||
        !rin_user_header_is_exact(map, block))
        return NULL;
    return block;
}

static int rin_user_remove_free_block(RinUserAllocatorMap* map,
                                      RinUserAllocationHeader* block)
{
    if (!map || !block || block->magic != RIN_USER_ARENA_MAGIC_FREE ||
        block->bin_index >= RIN_USER_ARENA_CLASS_COUNT ||
        !rin_user_header_is_exact(map, block) ||
        block->flags != RIN_USER_BLOCK_FLAG_FREE ||
        block->requested_size != 0u ||
        block->bin_index != rin_user_bin_for_size(
            block->total_size - sizeof(*block) -
                RIN_USER_ARENA_TAIL_GUARD_SIZE) ||
        !rin_user_block_tail_valid(block))
        goto corrupt;
    if (!rin_user_free_tree_remove(map, block, block->bin_index))
        goto corrupt;
    return 1;
corrupt:
    rin_user_map_mark_corrupt(map);
    return 0;
}

static int rin_user_insert_free_block(RinUserAllocatorMap* map,
                                      RinUserAllocationHeader* block)
{
    size_t payload_size;
    unsigned index;
    unsigned trace_index;
    RinUserFreeLinks* links;
    if (!map || !block || !rin_user_header_is_exact(map, block) ||
        block->magic != RIN_USER_ARENA_MAGIC_FREE ||
        block->flags != RIN_USER_BLOCK_FLAG_FREE ||
        block->total_size < rin_user_min_block_size())
        goto corrupt;
    payload_size = block->total_size - sizeof(*block) -
                          RIN_USER_ARENA_TAIL_GUARD_SIZE;
    index = rin_user_bin_for_size(payload_size);
    /* A block may have been poisoned while it was allocated, and the poison
     * helper below writes the whole payload before the links are restored. */
    if (payload_size < sizeof(RinUserFreeLinks)) goto corrupt;
    {
        unsigned char* payload = rin_user_block_payload(block);
        rin_user_asan_unpoison(payload, payload_size);
        rin_user_block_poison_free(block);
        block->magic = RIN_USER_ARENA_MAGIC_FREE;
        block->flags = RIN_USER_BLOCK_FLAG_FREE;
        block->requested_size = 0u;
        block->bin_index = (uint16_t)index;
        block->reserved = 0u;
        block->backtrace_count = 0u;
        block->reserved2 = 0u;
        block->reserved3 = 0u;
        block->owner_token = 0u;
        block->owner_generation = 0u;
        block->reserved4 = 0u;
        __atomic_store_n(&block->remote_next, NULL, __ATOMIC_RELAXED);
        block->reserved5 = 0u;
        for (trace_index = 0u;
             trace_index < RIN_USER_ALLOCATOR_BACKTRACE_DEPTH; ++trace_index)
            block->backtrace[trace_index] = 0u;
        links = (RinUserFreeLinks*)payload;
        links->left = NULL;
        links->right = NULL;
        links->parent = NULL;
        links->height = 1u;
        rin_user_block_store_tail(block);
        if (payload_size > sizeof(RinUserFreeLinks))
            rin_user_asan_poison(payload + sizeof(RinUserFreeLinks),
                                 payload_size - sizeof(RinUserFreeLinks));
    }
    if (!rin_user_free_tree_insert(map, block, index)) goto corrupt;
    return 1;
corrupt:
    rin_user_map_mark_corrupt(map);
    return 0;
}

static void rin_user_invalidate_block(RinUserAllocationHeader* block)
{
    unsigned index;
    block->magic = 0u;
    block->flags = 0u;
    block->total_size = 0u;
    block->previous_size = 0u;
    block->requested_size = 0u;
    block->map = 0u;
    block->bin_index = 0u;
    block->reserved = 0u;
    block->backtrace_count = 0u;
    block->reserved2 = 0u;
    block->reserved3 = 0u;
    block->owner_token = 0u;
    block->owner_generation = 0u;
    block->reserved4 = 0u;
    __atomic_store_n(&block->remote_next, NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&block->remote_state, 0u, __ATOMIC_RELAXED);
    block->reserved5 = 0u;
    for (index = 0u; index < RIN_USER_ALLOCATOR_BACKTRACE_DEPTH; ++index)
        block->backtrace[index] = 0u;
}

static void rin_user_mark_allocated(RinUserAllocationHeader* block,
                                    size_t requested_size, uint16_t flags,
                                    const uintptr_t* backtrace,
                                    uint64_t owner_token,
                                    uint32_t owner_generation)
{
    size_t payload_size = block->total_size - sizeof(*block) -
                          RIN_USER_ARENA_TAIL_GUARD_SIZE;
    unsigned index;
    block->magic = RIN_USER_ARENA_MAGIC_ALLOCATED;
    block->flags = flags;
    block->requested_size = requested_size;
    block->bin_index = flags == RIN_USER_BLOCK_FLAG_ALLOCATED
        ? (uint16_t)rin_user_bin_for_size(requested_size)
        : RIN_USER_ARENA_LARGE_CLASS;
    block->reserved = 0u;
    block->backtrace_count = 0u;
    block->reserved2 = 0u;
    block->reserved3 = 0u;
    block->owner_token = owner_token;
    block->owner_generation = owner_generation;
    block->reserved4 = 0u;
    __atomic_store_n(&block->remote_next, NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&block->remote_state, 0u, __ATOMIC_RELAXED);
    block->reserved5 = 0u;
    for (index = 0u; index < RIN_USER_ALLOCATOR_BACKTRACE_DEPTH; ++index) {
        block->backtrace[index] = backtrace ? backtrace[index] : 0u;
        if (block->backtrace[index] != 0u)
            block->backtrace_count = index + 1u;
    }
    rin_user_block_store_tail(block);
    rin_user_asan_unpoison(rin_user_block_payload(block), payload_size);
}

static void rin_user_mark_cached(RinUserAllocationHeader* block,
                                 unsigned class_index)
{
    size_t payload_size = block->total_size - sizeof(*block) -
                          RIN_USER_ARENA_TAIL_GUARD_SIZE;
    unsigned index;
    rin_user_block_poison_free(block);
    block->magic = RIN_USER_ARENA_MAGIC_CACHED;
    block->flags = RIN_USER_BLOCK_FLAG_CACHED;
    block->requested_size = 0u;
    block->bin_index = (uint16_t)class_index;
    block->reserved = 0u;
    block->backtrace_count = 0u;
    block->reserved2 = 0u;
    block->reserved3 = 0u;
    block->reserved4 = 0u;
    __atomic_store_n(&block->remote_next, NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&block->remote_state, 2u, __ATOMIC_RELAXED);
    block->reserved5 = 0u;
    for (index = 0u; index < RIN_USER_ALLOCATOR_BACKTRACE_DEPTH; ++index)
        block->backtrace[index] = 0u;
    rin_user_block_store_tail(block);
    rin_user_asan_poison(rin_user_block_payload(block), payload_size);
}

static int rin_user_split_allocated_tail(RinUserAllocatorMap* map,
                                         RinUserAllocationHeader* block,
                                         size_t requested_total)
{
    size_t remainder_size;
    RinUserAllocationHeader* remainder;
    RinUserAllocationHeader* following;
    if (requested_total > block->total_size) return 0;
    remainder_size = block->total_size - requested_total;
    if (remainder_size < rin_user_min_block_size()) return 1;
    following = rin_user_next_block(map, block);
    block->total_size = requested_total;
    remainder = (RinUserAllocationHeader*)((unsigned char*)block +
                                           requested_total);
    /* A free block's payload is poisoned except for its link prefix.  Once
     * split, this address becomes allocator metadata again, so make the new
     * header accessible before initializing it. */
    rin_user_asan_unpoison(remainder, sizeof(*remainder));
    remainder->total_size = remainder_size;
    remainder->previous_size = requested_total;
    remainder->requested_size = 0u;
    remainder->map = (uintptr_t)map;
    remainder->magic = RIN_USER_ARENA_MAGIC_FREE;
    remainder->flags = RIN_USER_BLOCK_FLAG_FREE;
    remainder->bin_index = 0u;
    remainder->reserved = 0u;
    remainder->backtrace_count = 0u;
    remainder->reserved2 = 0u;
    remainder->reserved3 = 0u;
    remainder->owner_token = 0u;
    remainder->owner_generation = 0u;
    remainder->reserved4 = 0u;
    __atomic_store_n(&remainder->remote_next, NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&remainder->remote_state, 0u, __ATOMIC_RELAXED);
    remainder->reserved5 = 0u;
    for (unsigned trace_index = 0u;
         trace_index < RIN_USER_ALLOCATOR_BACKTRACE_DEPTH; ++trace_index)
        remainder->backtrace[trace_index] = 0u;
    if (!rin_user_block_boundary_update(map, remainder, 1)) return 0;
    if (following) following->previous_size = remainder_size;
    if (following && following->magic == RIN_USER_ARENA_MAGIC_FREE) {
        if (!rin_user_remove_free_block(map, following) ||
            remainder_size > (size_t)-1 - following->total_size)
            return 0;
        remainder->total_size += following->total_size;
        following = rin_user_next_block(map, remainder);
        if (following) following->previous_size = remainder->total_size;
        if (!rin_user_block_boundary_update(
                map, (RinUserAllocationHeader*)((unsigned char*)remainder +
                                               remainder_size),
                0))
            return 0;
        rin_user_invalidate_block((RinUserAllocationHeader*)
                                  ((unsigned char*)remainder +
                                   remainder_size));
    }
    if (!rin_user_insert_free_block(map, remainder)) return 0;
    /* The new guard can land inside the old free block's poisoned payload.
     * Keep it addressable for allocator validation; the allocator's explicit
     * tail pattern remains the overrun check for this boundary. */
    rin_user_asan_unpoison(rin_user_block_tail(block),
                           RIN_USER_ARENA_TAIL_GUARD_SIZE);
    rin_user_block_store_tail(block);
    return 1;
}

static void* rin_user_take_free_block(RinUserAllocatorMap* map,
                                      RinUserAllocationHeader* block,
                                      size_t requested_size,
                                      size_t requested_total,
                                      const uintptr_t* backtrace,
                                      uint64_t owner_token,
                                      uint32_t owner_generation)
{
    if (!rin_user_remove_free_block(map, block)) return NULL;
    /* Split validation walks back through the preceding block.  Mark the
     * selected block allocated before publishing a smaller remainder so the
     * boundary checker applies the allocated minimum size. */
    rin_user_mark_allocated(block, requested_size,
                            RIN_USER_BLOCK_FLAG_ALLOCATED, backtrace,
                            owner_token, owner_generation);
    if (rin_user_split_allocated_tail(map, block, requested_total) == 0)
        return NULL;
    /* Splitting poisons the remainder after the selected block was marked;
     * publish the final payload range after that transition. */
    rin_user_mark_allocated(block, requested_size,
                            RIN_USER_BLOCK_FLAG_ALLOCATED, backtrace,
                            owner_token, owner_generation);
    if (!rin_user_allocator_candidate_refresh_locked(map)) {
        rin_user_map_mark_corrupt(map);
        return NULL;
    }
    return rin_user_block_payload(block);
}

static RinUserAllocationHeader* rin_user_find_free_block(
    RinUserAllocatorMap* map, size_t requested_size, int* corrupt)
{
    size_t requested_total =
        rin_user_block_total_for_request(requested_size);
    unsigned index = rin_user_bin_for_size(requested_size);
    if (!map || requested_total == 0u) return NULL;
    for (; index < RIN_USER_ARENA_CLASS_COUNT; ++index) {
        RinUserFreeLinks* links = map->free_tree_roots[index];
        RinUserFreeLinks* parent = NULL;
        RinUserAllocationHeader* best_fit = NULL;
        unsigned depth = 0u;
        while (links) {
            RinUserAllocationHeader* block;
            uint32_t left_height;
            uint32_t right_height;
            uint32_t expected_height;
            if (++depth > RIN_USER_FREE_TREE_MAX_HEIGHT ||
                !rin_user_free_tree_node_valid(map, links, index, &block) ||
                links->parent != parent ||
                !rin_user_free_tree_height(map, links->left, index,
                                           &left_height) ||
                !rin_user_free_tree_height(map, links->right, index,
                                           &right_height) ||
                (links->left && links->left->parent != links) ||
                (links->right && links->right->parent != links))
                goto corrupt;
            expected_height = left_height > right_height
                ? left_height : right_height;
            if (expected_height >= RIN_USER_FREE_TREE_MAX_HEIGHT ||
                (left_height > right_height + 1u) ||
                (right_height > left_height + 1u) ||
                links->height != expected_height + 1u)
                goto corrupt;
            if (block->total_size >= requested_total) {
                best_fit = block;
                parent = links;
                links = links->left;
            } else {
                parent = links;
                links = links->right;
            }
        }
        if (best_fit) return best_fit;
    }
    return NULL;
corrupt:
    rin_user_map_mark_corrupt(map);
    if (corrupt) *corrupt = 1;
    return NULL;
}

static void rin_user_map_metadata_clear(RinUserAllocatorMap* map,
                                        size_t map_size, uint16_t kind)
{
    unsigned index;
    map->magic = RIN_USER_ARENA_MAP_MAGIC;
    map->kind = kind;
    map->reserved = 0u;
    map->map_size = map_size;
    map->data_offset = rin_user_align_up(sizeof(*map));
    map->data_end = map_size;
    map->next = NULL;
    map->list_previous = NULL;
    map->tree_left = NULL;
    map->tree_right = NULL;
    map->tree_parent = NULL;
    map->tree_height = 0u;
    map->candidate_mask = 0u;
    map->reserved_candidate = 0u;
    map->lock = 0u;
    map->reserved2 = 0u;
    map->first = (RinUserAllocationHeader*)((unsigned char*)map +
                                            map->data_offset);
    for (index = 0u; index < RIN_USER_ARENA_BOUNDARY_WORDS; ++index)
        map->block_boundary_index[index] = 0u;
    for (index = 0u; index < RIN_USER_ARENA_CLASS_COUNT; ++index) {
        map->free_tree_roots[index] = NULL;
        map->class_previous[index] = NULL;
        map->class_next[index] = NULL;
        map->remote_free_class_depth[index] = 0u;
    }
    map->remote_free_head = NULL;
    map->remote_free_lock = 0u;
    map->remote_free_depth = 0u;
    map->remote_free_peak_depth = 0u;
    map->remote_free_enqueues = 0u;
    map->remote_free_drains = 0u;
    map->remote_corrupt = 0u;
    map->allocator_corrupt = 0u;
}

static RinUserAllocatorMap* rin_user_create_arena(void)
{
    RinUserAllocatorMap* map = (RinUserAllocatorMap*)
        rin_user_allocator_backend_map(RIN_USER_ARENA_CHUNK_SIZE);
    size_t total;
    if (!map || ((uintptr_t)map & (RIN_USER_PAGE_SIZE - 1u)) != 0u) {
        if (map) (void)rin_user_allocator_backend_unmap(
            map, RIN_USER_ARENA_CHUNK_SIZE);
        return NULL;
    }
    rin_user_map_metadata_clear(map, RIN_USER_ARENA_CHUNK_SIZE,
                                RIN_USER_ARENA_KIND);
    total = map->map_size - map->data_offset;
    if (total < rin_user_min_block_size() * RIN_USER_ARENA_MIN_BLOCKS) {
        (void)rin_user_allocator_backend_unmap(map,
                                                RIN_USER_ARENA_CHUNK_SIZE);
        return NULL;
    }
    map->first->total_size = total;
    map->first->previous_size = 0u;
    map->first->requested_size = 0u;
    map->first->map = (uintptr_t)map;
    map->first->magic = RIN_USER_ARENA_MAGIC_FREE;
    map->first->flags = RIN_USER_BLOCK_FLAG_FREE;
    map->first->bin_index = 0u;
    map->first->reserved = 0u;
    map->first->backtrace_count = 0u;
    map->first->reserved2 = 0u;
    map->first->reserved3 = 0u;
    map->first->owner_token = 0u;
    map->first->owner_generation = 0u;
    map->first->reserved4 = 0u;
    __atomic_store_n(&map->first->remote_next, NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&map->first->remote_state, 0u, __ATOMIC_RELAXED);
    map->first->reserved5 = 0u;
    for (unsigned trace_index = 0u;
         trace_index < RIN_USER_ALLOCATOR_BACKTRACE_DEPTH; ++trace_index)
        map->first->backtrace[trace_index] = 0u;
    if (!rin_user_block_boundary_update(map, map->first, 1)) {
        (void)rin_user_allocator_backend_unmap(
            map, RIN_USER_ARENA_CHUNK_SIZE);
        return NULL;
    }
    if (!rin_user_insert_free_block(map, map->first)) {
        (void)rin_user_allocator_backend_unmap(
            map, RIN_USER_ARENA_CHUNK_SIZE);
        return NULL;
    }
    return map;
}

static RinUserAllocatorMap* rin_user_create_large(size_t requested_size,
                                                   size_t requested_total,
                                                   const uintptr_t* backtrace,
                                                   uint64_t owner_token,
                                                   uint32_t owner_generation)
{
    size_t minimum_offset = rin_user_align_up(sizeof(RinUserAllocatorMap));
    size_t required;
    size_t data_end;
    size_t map_size;
    RinUserAllocatorMap* map;
    if (minimum_offset == 0u || requested_total == 0u ||
        minimum_offset > (size_t)-1 - requested_total)
        return NULL;
    required = minimum_offset + requested_total;
    data_end = rin_user_page_align_up(required);
    if (data_end == 0u) return NULL;
#if RIN_USER_ALLOCATOR_DEBUG_GUARD
    if (data_end > (size_t)-1 - RIN_USER_PAGE_SIZE) return NULL;
    map_size = data_end + RIN_USER_PAGE_SIZE;
#else
    map_size = data_end;
#endif
    map = (RinUserAllocatorMap*)rin_user_allocator_backend_map(map_size);
    if (!map || ((uintptr_t)map & (RIN_USER_PAGE_SIZE - 1u)) != 0u) {
        if (map) (void)rin_user_allocator_backend_unmap(map, map_size);
        return NULL;
    }
    rin_user_map_metadata_clear(map, map_size, RIN_USER_LARGE_KIND);
    map->data_end = data_end;
    map->first->total_size = data_end - map->data_offset;
    map->first->previous_size = 0u;
    map->first->map = (uintptr_t)map;
    rin_user_mark_allocated(map->first, requested_size,
                            RIN_USER_BLOCK_FLAG_LARGE, backtrace,
                            owner_token, owner_generation);
#if RIN_USER_ALLOCATOR_DEBUG_GUARD
    if (rin_user_allocator_backend_protect(
            (unsigned char*)map + data_end, RIN_USER_PAGE_SIZE,
            RIN_USER_PROT_NONE) != 0) {
        (void)rin_user_allocator_backend_unmap(map, map_size);
        return NULL;
    }
#endif
    return map;
}

static uint32_t rin_user_map_tree_height(
    const RinUserAllocatorMap* map)
{
    return map ? map->tree_height : 0u;
}

static int rin_user_map_tree_node_valid(
    const RinUserAllocatorMap* map, const RinUserAllocatorMap* parent,
    int require_balanced)
{
    uint32_t left_height;
    uint32_t right_height;
    uint32_t expected_height;
    uintptr_t base;
    uintptr_t end;
    if (!map || !rin_user_map_shape_valid(map) ||
        map->tree_parent != parent || map->tree_height == 0u ||
        map->tree_height > RIN_USER_MAP_TREE_MAX_HEIGHT ||
        (parent && parent->tree_left != map && parent->tree_right != map))
        return 0;
    left_height = rin_user_map_tree_height(map->tree_left);
    right_height = rin_user_map_tree_height(map->tree_right);
    if (left_height > RIN_USER_MAP_TREE_MAX_HEIGHT ||
        right_height > RIN_USER_MAP_TREE_MAX_HEIGHT)
        return 0;
    if ((map->tree_left &&
         (!rin_user_map_shape_valid(map->tree_left) ||
          map->tree_left->tree_parent != map)) ||
        (map->tree_right &&
         (!rin_user_map_shape_valid(map->tree_right) ||
          map->tree_right->tree_parent != map)))
        return 0;
    if (require_balanced &&
        (left_height > right_height + 1u ||
         right_height > left_height + 1u))
        return 0;
    expected_height = left_height > right_height ? left_height : right_height;
    if (map->tree_height != expected_height + 1u) return 0;

    base = (uintptr_t)map;
    end = base + map->map_size;
    if (map->tree_left) {
        uintptr_t left_base = (uintptr_t)map->tree_left;
        if (left_base >= base ||
            left_base + map->tree_left->map_size > base)
            return 0;
    }
    if (map->tree_right) {
        uintptr_t right_base = (uintptr_t)map->tree_right;
        if (right_base < end) return 0;
    }
    return 1;
}

static int rin_user_map_tree_replace(RinUserAllocatorMap* old_node,
                                     RinUserAllocatorMap* new_node)
{
    RinUserAllocatorMap* parent;
    if (!old_node) return 0;
    parent = old_node->tree_parent;
    if (!parent) {
        if (rin_user_allocator_map_tree_root != old_node) return 0;
        rin_user_allocator_map_tree_root = new_node;
    } else if (parent->tree_left == old_node) {
        parent->tree_left = new_node;
    } else if (parent->tree_right == old_node) {
        parent->tree_right = new_node;
    } else {
        return 0;
    }
    if (new_node) new_node->tree_parent = parent;
    return 1;
}

static void rin_user_map_tree_update_height(RinUserAllocatorMap* map)
{
    uint32_t left_height = rin_user_map_tree_height(map->tree_left);
    uint32_t right_height = rin_user_map_tree_height(map->tree_right);
    map->tree_height = (left_height > right_height ? left_height :
                        right_height) + 1u;
}

static RinUserAllocatorMap* rin_user_map_tree_rotate_left(
    RinUserAllocatorMap* node)
{
    RinUserAllocatorMap* pivot = node ? node->tree_right : NULL;
    RinUserAllocatorMap* middle;
    if (!pivot || pivot->tree_parent != node) return NULL;
    middle = pivot->tree_left;
    if (!rin_user_map_tree_replace(node, pivot)) return NULL;
    pivot->tree_left = node;
    node->tree_parent = pivot;
    node->tree_right = middle;
    if (middle) middle->tree_parent = node;
    rin_user_map_tree_update_height(node);
    rin_user_map_tree_update_height(pivot);
    return pivot;
}

static RinUserAllocatorMap* rin_user_map_tree_rotate_right(
    RinUserAllocatorMap* node)
{
    RinUserAllocatorMap* pivot = node ? node->tree_left : NULL;
    RinUserAllocatorMap* middle;
    if (!pivot || pivot->tree_parent != node) return NULL;
    middle = pivot->tree_right;
    if (!rin_user_map_tree_replace(node, pivot)) return NULL;
    pivot->tree_right = node;
    node->tree_parent = pivot;
    node->tree_left = middle;
    if (middle) middle->tree_parent = node;
    rin_user_map_tree_update_height(node);
    rin_user_map_tree_update_height(pivot);
    return pivot;
}

static int rin_user_map_tree_rebalance(RinUserAllocatorMap* node)
{
    unsigned steps;
    for (steps = 0u; node && steps < RIN_USER_MAP_TREE_MAX_HEIGHT; ++steps) {
        RinUserAllocatorMap* parent;
        uint32_t left_height;
        uint32_t right_height;
        int balance;
        if (!rin_user_map_shape_valid(node) ||
            (node->tree_parent &&
             node->tree_parent->tree_left != node &&
             node->tree_parent->tree_right != node) ||
            (node->tree_left && node->tree_left->tree_parent != node) ||
            (node->tree_right && node->tree_right->tree_parent != node))
            return 0;
        left_height = rin_user_map_tree_height(node->tree_left);
        right_height = rin_user_map_tree_height(node->tree_right);
        if (left_height > RIN_USER_MAP_TREE_MAX_HEIGHT ||
            right_height > RIN_USER_MAP_TREE_MAX_HEIGHT ||
            left_height > right_height + 2u ||
            right_height > left_height + 2u)
            return 0;
        rin_user_map_tree_update_height(node);
        if (!rin_user_map_tree_node_valid(node, node->tree_parent, 0))
            return 0;
        balance = (int)left_height - (int)right_height;
        if (balance > 1) {
            RinUserAllocatorMap* left = node->tree_left;
            if (!left || left->tree_parent != node) return 0;
            if (rin_user_map_tree_height(left->tree_right) >
                rin_user_map_tree_height(left->tree_left)) {
                if (!rin_user_map_tree_rotate_left(left)) return 0;
            }
            node = rin_user_map_tree_rotate_right(node);
            if (!node) return 0;
        } else if (balance < -1) {
            RinUserAllocatorMap* right = node->tree_right;
            if (!right || right->tree_parent != node) return 0;
            if (rin_user_map_tree_height(right->tree_left) >
                rin_user_map_tree_height(right->tree_right)) {
                if (!rin_user_map_tree_rotate_right(right)) return 0;
            }
            node = rin_user_map_tree_rotate_left(node);
            if (!node) return 0;
        }
        parent = node->tree_parent;
        node = parent;
    }
    if (node || (rin_user_allocator_map_tree_root &&
                 rin_user_allocator_map_tree_root->tree_parent))
        return 0;
    return 1;
}

static int rin_user_map_tree_insert(RinUserAllocatorMap* map,
                                    uint32_t* failure_reason)
{
    RinUserAllocatorMap* parent = NULL;
    RinUserAllocatorMap* node = rin_user_allocator_map_tree_root;
    uintptr_t base;
    uintptr_t end;
    uintptr_t lower_end = 0u;
    uintptr_t upper_base = UINTPTR_MAX;
    int has_lower = 0;
    int has_upper = 0;
    unsigned steps = 0u;
    if (failure_reason) *failure_reason = 0u;
    if (!map || !rin_user_map_shape_valid(map) || map->tree_left ||
        map->tree_right || map->tree_parent || map->tree_height != 0u) {
        if (failure_reason) *failure_reason = 1u;
        return 0;
    }
    base = (uintptr_t)map;
    end = base + map->map_size;
    if (!node) {
        map->tree_height = 1u;
        rin_user_allocator_map_tree_root = map;
        return 1;
    }
    while (node) {
        uintptr_t node_base;
        uintptr_t node_end;
        if (++steps > RIN_USER_MAP_TREE_MAX_HEIGHT) {
            if (failure_reason) *failure_reason = 2u;
            return 0;
        }
        if (!rin_user_map_tree_node_valid(node, parent, 1)) {
            if (failure_reason) *failure_reason = 3u;
            return 0;
        }
        node_base = (uintptr_t)node;
        node_end = node_base + node->map_size;
        if ((has_lower && node_base < lower_end) ||
            (has_upper && node_end > upper_base)) {
            if (failure_reason) *failure_reason = 4u;
            return 0;
        }
        parent = node;
        if (end <= node_base) {
            upper_base = node_base;
            has_upper = 1;
            node = node->tree_left;
        } else if (base >= node_end) {
            lower_end = node_end;
            has_lower = 1;
            node = node->tree_right;
        } else {
            if (failure_reason) *failure_reason = 5u;
            return 0;
        }
    }
    map->tree_parent = parent;
    map->tree_height = 1u;
    if (base < (uintptr_t)parent) parent->tree_left = map;
    else parent->tree_right = map;
    if (!rin_user_map_tree_rebalance(parent)) {
        if (failure_reason) *failure_reason = 6u;
        return 0;
    }
    return 1;
}

static int rin_user_map_tree_remove(RinUserAllocatorMap* target)
{
    RinUserAllocatorMap* node;
    RinUserAllocatorMap* start;
    uintptr_t target_base;
    uintptr_t lower_end = 0u;
    uintptr_t upper_base = UINTPTR_MAX;
    int has_lower = 0;
    int has_upper = 0;
    unsigned steps = 0u;
    if (!target || !rin_user_map_shape_valid(target)) return 0;
    target_base = (uintptr_t)target;
    node = rin_user_allocator_map_tree_root;
    while (node && node != target) {
        uintptr_t node_base;
        uintptr_t node_end;
        RinUserAllocatorMap* parent = node->tree_parent;
        if (++steps > RIN_USER_MAP_TREE_MAX_HEIGHT ||
            !rin_user_map_tree_node_valid(node, parent, 1))
            return 0;
        node_base = (uintptr_t)node;
        node_end = node_base + node->map_size;
        if ((has_lower && node_base < lower_end) ||
            (has_upper && node_end > upper_base))
            return 0;
        if (target_base < node_base) {
            upper_base = node_base;
            has_upper = 1;
            node = node->tree_left;
        } else if (target_base >= node_end) {
            lower_end = node_end;
            has_lower = 1;
            node = node->tree_right;
        } else {
            node = NULL;
        }
        if (node == NULL && target_base != node_base &&
            target_base >= node_base && target_base < node_end)
            return 0;
    }
    if (node != target ||
        !rin_user_map_tree_node_valid(target, target->tree_parent, 1))
        return 0;
    if (!target->tree_left || !target->tree_right) {
        RinUserAllocatorMap* child = target->tree_left
            ? target->tree_left : target->tree_right;
        start = target->tree_parent ? target->tree_parent : child;
        if (!rin_user_map_tree_replace(target, child)) return 0;
    } else {
        RinUserAllocatorMap* successor = target->tree_right;
        unsigned successor_steps = 0u;
        while (successor->tree_left) {
            if (++successor_steps > RIN_USER_MAP_TREE_MAX_HEIGHT ||
                !rin_user_map_tree_node_valid(
                    successor, successor->tree_parent, 1) ||
                successor->tree_left->tree_parent != successor)
                return 0;
            successor = successor->tree_left;
        }
        if (!rin_user_map_tree_node_valid(
                successor, successor->tree_parent, 1))
            return 0;
        if (successor->tree_parent != target) {
            RinUserAllocatorMap* successor_parent = successor->tree_parent;
            if (!rin_user_map_tree_replace(successor, successor->tree_right))
                return 0;
            successor->tree_right = target->tree_right;
            successor->tree_right->tree_parent = successor;
            start = successor_parent;
        } else {
            start = successor;
        }
        if (!rin_user_map_tree_replace(target, successor)) return 0;
        successor->tree_left = target->tree_left;
        successor->tree_left->tree_parent = successor;
        successor->tree_height = target->tree_height;
    }
    target->tree_left = NULL;
    target->tree_right = NULL;
    target->tree_parent = NULL;
    target->tree_height = 0u;
    if (start && !rin_user_map_tree_rebalance(start)) return 0;
    return !rin_user_allocator_map_tree_root ||
           (rin_user_allocator_map_tree_root->tree_parent == NULL &&
            rin_user_allocator_map_tree_root->tree_height <=
                RIN_USER_MAP_TREE_MAX_HEIGHT);
}

/* Called with the directory lock held. A candidate is present in a request
 * class when it has any free-tree block in that or a larger size class. */
static int rin_user_allocator_candidate_set_locked(
    RinUserAllocatorMap* map, uint16_t candidate_mask)
{
    uint16_t old_mask;
    unsigned index;
    if (!map || (candidate_mask &
                 ~((1u << RIN_USER_ARENA_CLASS_COUNT) - 1u)) != 0u)
        return 0;
    old_mask = map->candidate_mask;
    if ((old_mask &
         ~((1u << RIN_USER_ARENA_CLASS_COUNT) - 1u)) != 0u)
        return 0;
    for (index = 0u; index < RIN_USER_ARENA_CLASS_COUNT; ++index) {
        uint16_t bit = (uint16_t)(1u << index);
        RinUserAllocatorMap* previous;
        RinUserAllocatorMap* next;
        if ((old_mask & bit) == 0u) {
            if (map->class_previous[index] || map->class_next[index])
                return 0;
            continue;
        }
        previous = map->class_previous[index];
        next = map->class_next[index];
        if ((previous && previous->class_next[index] != map) ||
            (!previous &&
             rin_user_allocator_class_candidates[index] != map) ||
            (next && next->class_previous[index] != map))
            return 0;
    }
    for (index = 0u; index < RIN_USER_ARENA_CLASS_COUNT; ++index) {
        uint16_t bit = (uint16_t)(1u << index);
        RinUserAllocatorMap* previous;
        RinUserAllocatorMap* next;
        if ((old_mask & bit) == 0u || (candidate_mask & bit) != 0u)
            continue;
        previous = map->class_previous[index];
        next = map->class_next[index];
        if ((previous && previous->class_next[index] != map) ||
            (!previous &&
             rin_user_allocator_class_candidates[index] != map) ||
            (next && next->class_previous[index] != map))
            return 0;
        if (previous) previous->class_next[index] = next;
        else rin_user_allocator_class_candidates[index] = next;
        if (next) next->class_previous[index] = previous;
        map->class_previous[index] = NULL;
        map->class_next[index] = NULL;
    }
    for (index = 0u; index < RIN_USER_ARENA_CLASS_COUNT; ++index) {
        uint16_t bit = (uint16_t)(1u << index);
        RinUserAllocatorMap* head;
        if ((old_mask & bit) != 0u || (candidate_mask & bit) == 0u)
            continue;
        head = rin_user_allocator_class_candidates[index];
        if (map->class_previous[index] || map->class_next[index] ||
            (head && head->class_previous[index] != NULL))
            return 0;
        map->class_previous[index] = NULL;
        map->class_next[index] = head;
        if (head) head->class_previous[index] = map;
        rin_user_allocator_class_candidates[index] = map;
    }
    map->candidate_mask = candidate_mask;
    return 1;
}

static int rin_user_allocator_candidate_refresh_locked(
    RinUserAllocatorMap* map)
{
    uint16_t candidate_mask = 0u;
    unsigned request_class;
    if (map && map->kind == RIN_USER_ARENA_KIND) {
        rin_user_allocator_lock(&map->remote_free_lock);
        for (request_class = 0u;
             request_class < RIN_USER_ARENA_CLASS_COUNT; ++request_class) {
            unsigned free_class;
            for (free_class = request_class;
                 free_class < RIN_USER_ARENA_CLASS_COUNT; ++free_class) {
                if (map->free_tree_roots[free_class] ||
                    map->remote_free_class_depth[free_class] != 0u) {
                    candidate_mask |= (uint16_t)(1u << request_class);
                    break;
                }
            }
        }
        rin_user_allocator_unlock(&map->remote_free_lock);
    }
    return rin_user_allocator_candidate_set_locked(map, candidate_mask);
}

static int rin_user_allocator_map_has_candidate_above_class_locked(
    RinUserAllocatorMap* map, unsigned request_class)
{
    unsigned free_class;
    int found = 0;
    if (!map || map->kind != RIN_USER_ARENA_KIND ||
        request_class + 1u >= RIN_USER_ARENA_CLASS_COUNT)
        return 0;
    rin_user_allocator_lock(&map->remote_free_lock);
    for (free_class = request_class + 1u;
         free_class < RIN_USER_ARENA_CLASS_COUNT; ++free_class) {
        if (map->free_tree_roots[free_class] ||
            map->remote_free_class_depth[free_class] != 0u) {
            found = 1;
            break;
        }
    }
    rin_user_allocator_unlock(&map->remote_free_lock);
    return found;
}

static int rin_user_map_insert(RinUserAllocatorMap* map)
{
    RinUserAllocatorMap* previous = NULL;
    uint32_t failure_reason = 0u;
    uint32_t tree_failure_reason = 0u;
    if (__atomic_load_n(&rin_user_allocator_directory_corrupt,
                        __ATOMIC_ACQUIRE) != 0u ||
        !map || map->next || map->list_previous) {
        failure_reason = 1u;
        goto failed;
    }
    if (rin_user_allocator_maps) {
        if (rin_user_allocator_maps->list_previous != NULL) {
            failure_reason = 2u;
            goto failed;
        }
        previous = rin_user_allocator_maps;
    }
    if (!rin_user_map_tree_insert(map, &tree_failure_reason)) {
        failure_reason = 0x100u + tree_failure_reason;
        goto failed;
    }
    map->next = previous;
    map->list_previous = NULL;
    if (previous) previous->list_previous = map;
    rin_user_allocator_maps = map;
    if (!rin_user_allocator_candidate_refresh_locked(map)) {
        failure_reason = 3u;
        goto failed;
    }
    if (!rin_user_allocator_reap_map_cursor)
        rin_user_allocator_reap_map_cursor = map;
    return 1;

failed:
    __atomic_store_n(&rin_user_allocator_directory_corrupt, 1u,
                     __ATOMIC_RELEASE);
    if (rin_runtime_allocator_map_insert_failure) {
        rin_runtime_allocator_map_insert_failure(
            failure_reason, (uintptr_t)map,
            (uintptr_t)rin_user_allocator_map_tree_root,
            map ? (uintptr_t)map->map_size : 0u,
            map ? (uintptr_t)map->data_offset : 0u,
            map ? (uintptr_t)map->data_end : 0u);
    }
    return 0;
}

static RinUserAllocatorMap* rin_user_find_map(const void* pointer)
{
    RinUserAllocatorMap* node = rin_user_allocator_map_tree_root;
    RinUserAllocatorMap* parent = NULL;
    uintptr_t address = (uintptr_t)pointer;
    uintptr_t lower_end = 0u;
    uintptr_t upper_base = UINTPTR_MAX;
    int has_lower = 0;
    int has_upper = 0;
    unsigned steps = 0u;
    if (__atomic_load_n(&rin_user_allocator_directory_corrupt,
                        __ATOMIC_ACQUIRE) != 0u)
        return NULL;
    while (node) {
        uintptr_t base;
        uintptr_t end;
        if (++steps > RIN_USER_MAP_TREE_MAX_HEIGHT ||
            !rin_user_map_tree_node_valid(node, parent, 1))
            goto corrupt;
        base = (uintptr_t)node;
        end = base + node->map_size;
        if ((has_lower && base < lower_end) ||
            (has_upper && end > upper_base))
            goto corrupt;
        if (address < base) {
            upper_base = base;
            has_upper = 1;
            parent = node;
            node = node->tree_left;
        } else if (address >= end) {
            lower_end = end;
            has_lower = 1;
            parent = node;
            node = node->tree_right;
        } else {
            if (rin_user_map_range_valid(node, address, 1u)) return node;
            goto corrupt;
        }
    }
    return NULL;
corrupt:
    __atomic_store_n(&rin_user_allocator_directory_corrupt, 1u,
                     __ATOMIC_RELEASE);
    return NULL;
}

static int rin_user_unlink_map(RinUserAllocatorMap* target)
{
    RinUserAllocatorMap* previous;
    RinUserAllocatorMap* next;
    if (!target ||
        __atomic_load_n(&rin_user_allocator_directory_corrupt,
                        __ATOMIC_ACQUIRE) != 0u)
        return 0;
    if (!rin_user_allocator_candidate_set_locked(target, 0u)) {
        __atomic_store_n(&rin_user_allocator_directory_corrupt, 1u,
                         __ATOMIC_RELEASE);
        return 0;
    }
    previous = target->list_previous;
    next = target->next;
    if ((previous && previous->next != target) ||
        (!previous && rin_user_allocator_maps != target) ||
        (next && next->list_previous != target) ||
        !rin_user_map_tree_remove(target)) {
        __atomic_store_n(&rin_user_allocator_directory_corrupt, 1u,
                         __ATOMIC_RELEASE);
        return 0;
    }
    if (previous) previous->next = next;
    else rin_user_allocator_maps = next;
    if (next) next->list_previous = previous;
    if (rin_user_allocator_reap_map_cursor == target)
        rin_user_allocator_reap_map_cursor = next ? next
                                                  : rin_user_allocator_maps;
    target->next = NULL;
    target->list_previous = NULL;
    return 1;
}

static int rin_user_release_block(RinUserAllocatorMap* map,
                                  RinUserAllocationHeader* block)
{
    RinUserAllocationHeader* next;
    RinUserAllocationHeader* previous;
    uint32_t remote_state;
    if (!map || !block ||
        !((block->flags == RIN_USER_BLOCK_FLAG_ALLOCATED &&
           block->magic == RIN_USER_ARENA_MAGIC_ALLOCATED) ||
          (block->flags == RIN_USER_BLOCK_FLAG_CACHED &&
           block->magic == RIN_USER_ARENA_MAGIC_CACHED)))
        return 0;
    remote_state = __atomic_load_n(&block->remote_state, __ATOMIC_ACQUIRE);
    while (remote_state != 2u) {
        if ((remote_state != 0u && remote_state != 1u && remote_state != 3u) ||
            !__atomic_compare_exchange_n(&block->remote_state, &remote_state,
                                         2u, 0, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE)) {
            if (remote_state != 0u && remote_state != 1u &&
                remote_state != 3u)
                return 0;
            continue;
        }
        break;
    }
    block->magic = RIN_USER_ARENA_MAGIC_FREE;
    block->flags = RIN_USER_BLOCK_FLAG_FREE;
    block->requested_size = 0u;
    block->bin_index = 0u;
    block->owner_token = 0u;
    block->owner_generation = 0u;
    __atomic_store_n(&block->remote_next, NULL, __ATOMIC_RELAXED);
    next = rin_user_next_block(map, block);
    if (next && next->magic == RIN_USER_ARENA_MAGIC_FREE) {
        if (!rin_user_remove_free_block(map, next) ||
            block->total_size > (size_t)-1 - next->total_size)
            return 0;
        block->total_size += next->total_size;
        if (!rin_user_block_boundary_update(map, next, 0)) return 0;
        rin_user_invalidate_block(next);
        next = rin_user_next_block(map, block);
        if (next) next->previous_size = block->total_size;
    }
    previous = rin_user_previous_block(map, block);
    if (previous && previous->magic == RIN_USER_ARENA_MAGIC_FREE) {
        if (!rin_user_remove_free_block(map, previous) ||
            previous->total_size > (size_t)-1 - block->total_size)
            return 0;
        previous->total_size += block->total_size;
        if (!rin_user_block_boundary_update(map, block, 0)) return 0;
        rin_user_invalidate_block(block);
        block = previous;
        next = rin_user_next_block(map, block);
        if (next) next->previous_size = block->total_size;
    }
    if (!rin_user_insert_free_block(map, block)) return 0;
    if (!rin_user_allocator_candidate_refresh_locked(map)) {
        rin_user_map_mark_corrupt(map);
        return 0;
    }
    return 1;
}

static void rin_user_allocator_remote_queue_record_peak(
    RinUserAllocatorMap* map, uint64_t depth)
{
    uint64_t peak = __atomic_load_n(&map->remote_free_peak_depth,
                                    __ATOMIC_RELAXED);
    while (peak < depth &&
           !__atomic_compare_exchange_n(&map->remote_free_peak_depth, &peak,
                                        depth, 1, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED)) {
    }
}

static int rin_user_allocator_remote_enqueue(
    RinUserAllocatorMap* map, RinUserAllocationHeader* block)
{
    uint64_t depth;
    size_t capacity;
    unsigned free_class;
    if (!map || !block || map->kind != RIN_USER_ARENA_KIND) return 0;
    if (block->total_size <
        sizeof(*block) + RIN_USER_ARENA_TAIL_GUARD_SIZE)
        return 0;
    capacity = block->total_size - sizeof(*block) -
               RIN_USER_ARENA_TAIL_GUARD_SIZE;
    free_class = rin_user_bin_for_size(capacity);
    if (free_class >= RIN_USER_ARENA_CLASS_COUNT) return 0;
    rin_user_allocator_lock(&map->remote_free_lock);
    if (__atomic_load_n(&map->remote_corrupt, __ATOMIC_RELAXED) != 0u ||
        __atomic_load_n(&map->allocator_corrupt, __ATOMIC_ACQUIRE) != 0u) {
        rin_user_allocator_unlock(&map->remote_free_lock);
        return 0;
    }
    if (__atomic_load_n(&block->remote_state, __ATOMIC_ACQUIRE) != 5u ||
        map->remote_free_class_depth[free_class] == UINT32_MAX) {
        rin_user_allocator_unlock(&map->remote_free_lock);
        return 0;
    }
    __atomic_store_n(&block->remote_next,
                     __atomic_load_n(&map->remote_free_head,
                                     __ATOMIC_RELAXED),
                     __ATOMIC_RELAXED);
    __atomic_store_n(&map->remote_free_head, block, __ATOMIC_RELAXED);
    __atomic_store_n(&block->remote_state, 1u, __ATOMIC_RELEASE);
    depth = __atomic_add_fetch(&map->remote_free_depth, 1u,
                               __ATOMIC_RELAXED);
    ++map->remote_free_class_depth[free_class];
    __atomic_add_fetch(&map->remote_free_enqueues, 1u, __ATOMIC_RELAXED);
    rin_user_allocator_remote_queue_record_peak(map, depth);
    rin_user_allocator_unlock(&map->remote_free_lock);
    return 1;
}

static int rin_user_allocator_remote_pending_consume_locked(
    RinUserAllocatorMap* map, RinUserAllocationHeader* block)
{
    size_t capacity;
    unsigned free_class;
    if (!map || !block || block->total_size <
            sizeof(*block) + RIN_USER_ARENA_TAIL_GUARD_SIZE)
        return 0;
    capacity = block->total_size - sizeof(*block) -
               RIN_USER_ARENA_TAIL_GUARD_SIZE;
    free_class = rin_user_bin_for_size(capacity);
    if (free_class >= RIN_USER_ARENA_CLASS_COUNT)
        return 0;
    rin_user_allocator_lock(&map->remote_free_lock);
    if (map->remote_free_class_depth[free_class] == 0u) {
        rin_user_allocator_unlock(&map->remote_free_lock);
        return 0;
    }
    --map->remote_free_class_depth[free_class];
    rin_user_allocator_unlock(&map->remote_free_lock);
    return 1;
}

static void rin_user_allocator_drain_remote_frees_locked(
    RinUserAllocatorMap* map)
{
    RinUserAllocationHeader* block;
    uint64_t detached_depth;
    size_t maximum_nodes;
    size_t nodes = 0u;
    int corrupt = 0;
    if (!map || map->kind != RIN_USER_ARENA_KIND ||
        __atomic_load_n(&map->remote_corrupt, __ATOMIC_RELAXED) != 0u)
        return;

    rin_user_allocator_lock(&map->remote_free_lock);
    block = __atomic_load_n(&map->remote_free_head, __ATOMIC_RELAXED);
    __atomic_store_n(&map->remote_free_head, NULL, __ATOMIC_RELAXED);
    detached_depth = __atomic_exchange_n(&map->remote_free_depth, 0u,
                                         __ATOMIC_RELAXED);
    rin_user_allocator_unlock(&map->remote_free_lock);
    if (!block) {
        uint64_t queued_class_depth = 0u;
        uint64_t queued_depth;
        size_t maximum_nodes = (map->data_end - map->data_offset) /
                               rin_user_min_allocated_block_size() + 1u;
        unsigned class_index;
        int queue_valid;
        if (detached_depth != 0u) corrupt = 1;
        rin_user_allocator_lock(&map->remote_free_lock);
        for (class_index = 0u;
             class_index < RIN_USER_ARENA_CLASS_COUNT; ++class_index)
            queued_class_depth += map->remote_free_class_depth[class_index];
        queued_depth = __atomic_load_n(&map->remote_free_depth,
                                       __ATOMIC_RELAXED);
        block = __atomic_load_n(&map->remote_free_head, __ATOMIC_RELAXED);
        queue_valid =
            __atomic_load_n(&map->remote_corrupt, __ATOMIC_RELAXED) == 0u &&
            queued_class_depth == queued_depth &&
            queued_depth <= maximum_nodes &&
            ((queued_depth == 0u) == (block == NULL));
        rin_user_allocator_unlock(&map->remote_free_lock);
        if (!queue_valid) corrupt = 1;
        if (!rin_user_allocator_candidate_refresh_locked(map)) corrupt = 1;
        if (corrupt)
            __atomic_store_n(&map->remote_corrupt, 1u, __ATOMIC_RELEASE);
        return;
    }

    maximum_nodes = (map->data_end - map->data_offset) /
                        rin_user_min_allocated_block_size() +
                    1u;
    while (block) {
        RinUserAllocationHeader* next;
        uintptr_t address = (uintptr_t)block;
        size_t offset;
        size_t capacity;
        if (++nodes > maximum_nodes ||
            !rin_user_map_range_valid(map, address, sizeof(*block)) ||
            address < (uintptr_t)map + map->data_offset ||
            !rin_user_block_boundary_test(map, block)) {
            corrupt = 1;
            break;
        }
        next = __atomic_load_n(&block->remote_next, __ATOMIC_RELAXED);
        __atomic_store_n(&block->remote_next, NULL, __ATOMIC_RELAXED);
        offset = (size_t)(address - ((uintptr_t)map + map->data_offset));
        if (block->total_size < rin_user_min_allocated_block_size() ||
            (block->total_size & (RIN_USER_BLOCK_ALIGNMENT - 1u)) != 0u ||
            offset > map->data_end - map->data_offset ||
            block->total_size > map->data_end - map->data_offset - offset) {
            corrupt = 1;
            break;
        }
        capacity = block->total_size - sizeof(*block) -
                   RIN_USER_ARENA_TAIL_GUARD_SIZE;
        if (block->map != (uintptr_t)map ||
            !((block->magic == RIN_USER_ARENA_MAGIC_ALLOCATED &&
               block->flags == RIN_USER_BLOCK_FLAG_ALLOCATED) ||
              (block->magic == RIN_USER_ARENA_MAGIC_CACHED &&
               block->flags == RIN_USER_BLOCK_FLAG_CACHED)) ||
            __atomic_load_n(&block->remote_state, __ATOMIC_ACQUIRE) != 1u ||
            block->requested_size == 0u ||
            block->requested_size > capacity ||
            block->bin_index >= RIN_USER_ARENA_CLASS_COUNT ||
            block->bin_index != rin_user_bin_for_size(block->requested_size) ||
            block->owner_token == 0u || block->owner_generation == 0u ||
            !rin_user_block_tail_valid(block) ||
            !rin_user_allocator_remote_pending_consume_locked(map, block) ||
            !rin_user_release_block(map, block)) {
            corrupt = 1;
        } else {
            __atomic_add_fetch(&map->remote_free_drains, 1u,
                               __ATOMIC_RELAXED);
        }
        block = next;
    }
    if (nodes != detached_depth || block != NULL) corrupt = 1;
    if (!rin_user_allocator_candidate_refresh_locked(map)) corrupt = 1;
    if (corrupt)
        __atomic_store_n(&map->remote_corrupt, 1u, __ATOMIC_RELEASE);
}

static int rin_user_allocator_release_remote_block_locked(
    RinUserAllocatorMap* map, RinUserAllocationHeader* block)
{
    uintptr_t address = (uintptr_t)block;
    size_t offset;
    size_t capacity;
    if (!map || !block ||
        !rin_user_map_range_valid(map, address, sizeof(*block)) ||
        (address & (RIN_USER_BLOCK_ALIGNMENT - 1u)) != 0u ||
        address < (uintptr_t)map + map->data_offset ||
        !rin_user_block_boundary_test(map, block))
        return 0;
    offset = (size_t)(address - ((uintptr_t)map + map->data_offset));
    if (block->total_size < rin_user_min_allocated_block_size() ||
        (block->total_size & (RIN_USER_BLOCK_ALIGNMENT - 1u)) != 0u ||
        offset > map->data_end - map->data_offset ||
        block->total_size > map->data_end - map->data_offset - offset)
        return 0;
    capacity = block->total_size - sizeof(*block) -
               RIN_USER_ARENA_TAIL_GUARD_SIZE;
    if (block->map != (uintptr_t)map ||
        !((block->magic == RIN_USER_ARENA_MAGIC_ALLOCATED &&
           block->flags == RIN_USER_BLOCK_FLAG_ALLOCATED) ||
          (block->magic == RIN_USER_ARENA_MAGIC_CACHED &&
           block->flags == RIN_USER_BLOCK_FLAG_CACHED)) ||
        __atomic_load_n(&block->remote_state, __ATOMIC_ACQUIRE) != 1u ||
        block->requested_size == 0u ||
        block->requested_size > capacity ||
        block->bin_index >= RIN_USER_ARENA_CLASS_COUNT ||
        block->bin_index != rin_user_bin_for_size(block->requested_size) ||
        block->owner_token == 0u || block->owner_generation == 0u ||
        !rin_user_block_tail_valid(block) ||
        !rin_user_allocator_remote_pending_consume_locked(map, block) ||
        !rin_user_release_block(map, block))
        return 0;
    __atomic_add_fetch(&map->remote_free_drains, 1u, __ATOMIC_RELAXED);
    return 1;
}

static void rin_user_allocator_drain_remote_frees_bounded_locked(
    RinUserAllocatorMap* map)
{
    RinUserAllocationHeader* batch[RIN_USER_REAPER_REMOTE_FREE_BATCH];
    size_t count = 0u;
    size_t index;
    uint64_t depth;
    int corrupt = 0;
    if (!map || map->kind != RIN_USER_ARENA_KIND ||
        __atomic_load_n(&map->remote_corrupt, __ATOMIC_RELAXED) != 0u)
        return;

    rin_user_allocator_lock(&map->remote_free_lock);
    depth = __atomic_load_n(&map->remote_free_depth, __ATOMIC_RELAXED);
    while (count < RIN_USER_REAPER_REMOTE_FREE_BATCH) {
        RinUserAllocationHeader* block = __atomic_load_n(
            &map->remote_free_head, __ATOMIC_RELAXED);
        RinUserAllocationHeader* next;
        size_t prior;
        if (!block) break;
        if (depth == 0u ||
            !rin_user_map_range_valid(map, (uintptr_t)block,
                                      sizeof(*block)) ||
            ((uintptr_t)block & (RIN_USER_BLOCK_ALIGNMENT - 1u)) != 0u ||
            (uintptr_t)block < (uintptr_t)map + map->data_offset) {
            corrupt = 1;
            break;
        }
        for (prior = 0u; prior < count; ++prior) {
            if (batch[prior] == block) {
                corrupt = 1;
                break;
            }
        }
        if (corrupt) break;
        next = __atomic_load_n(&block->remote_next, __ATOMIC_RELAXED);
        __atomic_store_n(&map->remote_free_head, next, __ATOMIC_RELAXED);
        __atomic_store_n(&block->remote_next, NULL, __ATOMIC_RELAXED);
        batch[count++] = block;
        --depth;
        __atomic_store_n(&map->remote_free_depth, depth, __ATOMIC_RELAXED);
    }
    {
        RinUserAllocationHeader* head = __atomic_load_n(
            &map->remote_free_head, __ATOMIC_RELAXED);
        if ((!head && depth != 0u) || (head && depth == 0u)) corrupt = 1;
        for (index = 0u; head && index < count; ++index) {
            if (batch[index] == head) corrupt = 1;
        }
    }
    rin_user_allocator_unlock(&map->remote_free_lock);

    for (index = 0u; index < count; ++index) {
        if (!rin_user_allocator_release_remote_block_locked(map, batch[index]))
            corrupt = 1;
    }
    if (!rin_user_allocator_candidate_refresh_locked(map)) corrupt = 1;
    if (corrupt)
        __atomic_store_n(&map->remote_corrupt, 1u, __ATOMIC_RELEASE);
}

static int rin_user_allocator_drain_all_remote_queues(void)
{
    RinUserAllocatorMap* map;
    int corrupt = 0;
    rin_user_allocator_lock(&rin_user_allocator_directory_lock);
    for (map = rin_user_allocator_maps; map; map = map->next) {
        rin_user_map_lock(map);
        if (__atomic_load_n(&map->remote_corrupt, __ATOMIC_RELAXED) != 0u)
            corrupt = 1;
        rin_user_allocator_unlock(&map->lock);
    }
    rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
    return !corrupt;
}

static uint32_t rin_user_allocator_current_generation(void)
{
    uint32_t generation = __atomic_load_n(
        &rin_user_allocator_fork_generation, __ATOMIC_ACQUIRE);
    return generation != 0u ? generation : 1u;
}

static uint64_t rin_user_allocator_next_owner(void)
{
    uint64_t token = __atomic_add_fetch(
        &rin_user_allocator_next_owner_token, 1u, __ATOMIC_RELAXED);
    if (token == 0u)
        token = __atomic_add_fetch(&rin_user_allocator_next_owner_token, 1u,
                                   __ATOMIC_RELAXED);
    return token;
}

static void rin_user_allocator_cache_unlink_locked(
    RinUserAllocatorTlsCache* target)
{
    RinUserAllocatorTlsCache** cursor = &rin_user_allocator_cache_registry;
    while (*cursor) {
        if (*cursor == target) {
            RinUserAllocatorTlsCache* next = target->registry_next;
            *cursor = target->registry_next;
            if (rin_user_allocator_reap_cache_cursor == target)
                rin_user_allocator_reap_cache_cursor = next ? next
                    : rin_user_allocator_cache_registry;
            target->registry_next = NULL;
            target->registered = 0u;
            return;
        }
        cursor = &(*cursor)->registry_next;
    }
    target->registered = 0u;
    target->registry_next = NULL;
}

static int rin_user_allocator_cache_flush_locked(
    RinUserAllocatorTlsCache* cache)
{
    unsigned class_index;
    int corrupt = 0;
    if (!cache) return 0;
    /* Keep the directory stable for the full drain and group blocks by arena
     * so one batch needs only one lock acquisition per affected arena. */
    rin_user_allocator_lock(&rin_user_allocator_directory_lock);
    for (class_index = 0u; class_index < RIN_USER_ARENA_CLASS_COUNT;
         ++class_index) {
        if (cache->magazine_count[class_index] > RIN_USER_MAGAZINE_CAPACITY) {
            cache->magazine_count[class_index] = RIN_USER_MAGAZINE_CAPACITY;
            corrupt = 1;
        }
    }
    for (;;) {
        RinUserAllocationHeader* first = NULL;
        RinUserAllocatorMap* map;
        unsigned first_class = 0u;
        uint32_t first_slot = 0u;

        for (class_index = 0u; class_index < RIN_USER_ARENA_CLASS_COUNT;
             ++class_index) {
            if (cache->magazine_count[class_index] != 0u) {
                first_class = class_index;
                first_slot = cache->magazine_count[class_index] - 1u;
                first = cache->magazine[class_index][first_slot];
                break;
            }
        }
        if (!first) {
            if (cache->magazine_count[first_class] != 0u) {
                cache->magazine_count[first_class]--;
                cache->magazine[first_class]
                               [cache->magazine_count[first_class]] = NULL;
                corrupt = 1;
                continue;
            }
            break;
        }
        map = rin_user_find_map(rin_user_block_payload(first));
        if (!map || !rin_user_map_range_valid(map, (uintptr_t)first,
                                               sizeof(*first)) ||
            first->map != (uintptr_t)map ||
            map->kind != RIN_USER_ARENA_KIND) {
            cache->magazine[first_class][first_slot] = NULL;
            cache->magazine_count[first_class]--;
            corrupt = 1;
            continue;
        }
        rin_user_map_lock(map);
        if (!rin_user_map_free_lists_valid(map)) {
            rin_user_allocator_unlock(&map->lock);
            cache->magazine[first_class][first_slot] = NULL;
            cache->magazine_count[first_class]--;
            corrupt = 1;
            continue;
        }
        for (class_index = 0u; class_index < RIN_USER_ARENA_CLASS_COUNT;
             ++class_index) {
            uint32_t slot = 0u;
            while (slot < cache->magazine_count[class_index]) {
                RinUserAllocationHeader* block =
                    cache->magazine[class_index][slot];
                RinUserAllocatorMap* block_map;
                size_t block_size;
                uint32_t last_slot;
                if (!block) {
                    last_slot = --cache->magazine_count[class_index];
                    cache->magazine[class_index][slot] =
                        cache->magazine[class_index][last_slot];
                    cache->magazine[class_index][last_slot] = NULL;
                    corrupt = 1;
                    continue;
                }
                block_map = rin_user_find_map(rin_user_block_payload(block));
                if (block_map != map) {
                    ++slot;
                    continue;
                }
                if (!rin_user_map_range_valid(map, (uintptr_t)block,
                                               sizeof(*block))) {
                    last_slot = --cache->magazine_count[class_index];
                    cache->magazine[class_index][slot] =
                        cache->magazine[class_index][last_slot];
                    cache->magazine[class_index][last_slot] = NULL;
                    corrupt = 1;
                    continue;
                }
                block_size = block->total_size;
                last_slot = --cache->magazine_count[class_index];
                cache->magazine[class_index][slot] =
                    cache->magazine[class_index][last_slot];
                cache->magazine[class_index][last_slot] = NULL;
                if (cache->cached_bytes >= block_size)
                    cache->cached_bytes -= block_size;
                else {
                    cache->cached_bytes = 0u;
                    corrupt = 1;
                }
                if (block->map != (uintptr_t)map ||
                    block->magic != RIN_USER_ARENA_MAGIC_CACHED ||
                    block->flags != RIN_USER_BLOCK_FLAG_CACHED ||
                    block->bin_index != class_index ||
                    __atomic_load_n(&block->remote_next,
                                    __ATOMIC_RELAXED) != NULL ||
                    __atomic_load_n(&block->remote_state,
                                    __ATOMIC_RELAXED) != 2u ||
                    block->owner_token != cache->owner_token ||
                    block->owner_generation != cache->owner_generation ||
                    !rin_user_block_tail_valid(block) ||
                    !rin_user_release_block(map, block)) {
                    corrupt = 1;
                } else {
                    cache->magazine_flushes++;
                }
            }
        }
        rin_user_allocator_unlock(&map->lock);
    }
    rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
    return corrupt;
}

static int rin_user_allocator_cache_reap_map_locked(
    RinUserAllocatorTlsCache* cache, RinUserAllocatorMap* map)
{
    unsigned class_index;
    int corrupt = 0;
    if (!cache || !map || map->kind != RIN_USER_ARENA_KIND) return 0;
    for (class_index = 0u; class_index < RIN_USER_ARENA_CLASS_COUNT;
         ++class_index) {
        uint32_t slot = 0u;
        if (cache->magazine_count[class_index] > RIN_USER_MAGAZINE_CAPACITY) {
            cache->magazine_count[class_index] = RIN_USER_MAGAZINE_CAPACITY;
            corrupt = 1;
        }
        while (slot < cache->magazine_count[class_index]) {
            RinUserAllocationHeader* block =
                cache->magazine[class_index][slot];
            uintptr_t address;
            uintptr_t data_begin = (uintptr_t)map + map->data_offset;
            uintptr_t data_end = (uintptr_t)map + map->data_end;
            size_t block_size;
            uint32_t last_slot;
            int valid_size;
            if (!block) {
                last_slot = --cache->magazine_count[class_index];
                cache->magazine[class_index][slot] =
                    cache->magazine[class_index][last_slot];
                cache->magazine[class_index][last_slot] = NULL;
                corrupt = 1;
                continue;
            }
            address = (uintptr_t)block;
            if (!rin_user_map_range_valid(map, address, sizeof(*block))) {
                ++slot;
                continue;
            }
            last_slot = --cache->magazine_count[class_index];
            cache->magazine[class_index][slot] =
                cache->magazine[class_index][last_slot];
            cache->magazine[class_index][last_slot] = NULL;
            if ((address & (RIN_USER_BLOCK_ALIGNMENT - 1u)) != 0u ||
                address < data_begin || address > data_end - sizeof(*block)) {
                corrupt = 1;
                continue;
            }
            block_size = block->total_size;
            valid_size = block_size >=
                rin_user_min_allocated_block_size() &&
                (block_size & (RIN_USER_BLOCK_ALIGNMENT - 1u)) == 0u &&
                block_size <= data_end - address;
            if (valid_size) {
                if (cache->cached_bytes >= block_size)
                    cache->cached_bytes -= block_size;
                else {
                    cache->cached_bytes = 0u;
                    corrupt = 1;
                }
            } else {
                corrupt = 1;
            }
            if (!valid_size || block->map != (uintptr_t)map ||
                block->magic != RIN_USER_ARENA_MAGIC_CACHED ||
                block->flags != RIN_USER_BLOCK_FLAG_CACHED ||
                block->bin_index != class_index ||
                __atomic_load_n(&block->remote_next, __ATOMIC_RELAXED) != NULL ||
                __atomic_load_n(&block->remote_state, __ATOMIC_RELAXED) != 2u ||
                block->owner_token != cache->owner_token ||
                block->owner_generation != cache->owner_generation ||
                !rin_user_block_tail_valid(block) ||
                !rin_user_release_block(map, block)) {
                corrupt = 1;
            } else {
                cache->magazine_flushes++;
            }
        }
    }
    return corrupt;
}

static void rin_user_allocator_reap_map_locked(
    RinUserAllocatorMap* map, RinUserAllocatorTlsCache* cache,
    int cache_idle, int* corrupt)
{
    if (!map) return;
    rin_user_allocator_lock(&map->lock);
    __atomic_add_fetch(
        &rin_user_allocator_tls_cache.arena_lock_acquisitions, 1u,
        __ATOMIC_RELAXED);
    rin_user_allocator_drain_remote_frees_bounded_locked(map);
    if (__atomic_load_n(&map->remote_corrupt, __ATOMIC_RELAXED) != 0u)
        *corrupt = 1;
    if (cache_idle && cache &&
        rin_user_allocator_cache_reap_map_locked(cache, map))
        *corrupt = 1;
    rin_user_allocator_unlock(&map->lock);
}

static void rin_user_allocator_cache_reap_idle(uint64_t epoch)
{
    RinUserAllocatorTlsCache* cache;
    RinUserAllocatorMap* map;
    int corrupt = 0;
    rin_user_allocator_lock(&rin_user_allocator_cache_registry_lock);
    cache = rin_user_allocator_reap_cache_cursor
        ? rin_user_allocator_reap_cache_cursor
        : rin_user_allocator_cache_registry;
    if (!cache) {
        rin_user_allocator_reap_cache_cursor = NULL;
        rin_user_allocator_lock(&rin_user_allocator_directory_lock);
        map = rin_user_allocator_reap_map_cursor
            ? rin_user_allocator_reap_map_cursor
            : rin_user_allocator_maps;
        if (map) {
            rin_user_allocator_reap_map_locked(map, NULL, 0, &corrupt);
            rin_user_allocator_reap_map_cursor = map->next;
        } else {
            rin_user_allocator_reap_map_cursor = NULL;
        }
        rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
        rin_user_allocator_unlock(&rin_user_allocator_cache_registry_lock);
        if (corrupt) rin_user_allocator_corruption();
        return;
    }

    rin_user_cache_lock(cache);
    rin_user_allocator_lock(&rin_user_allocator_directory_lock);
    map = rin_user_allocator_reap_map_cursor
        ? rin_user_allocator_reap_map_cursor
        : rin_user_allocator_maps;
    if (map) {
        uint64_t last_activity = __atomic_load_n(
            &cache->last_activity_epoch, __ATOMIC_RELAXED);
        int cache_idle = cache->cached_bytes != 0u && epoch >= last_activity &&
            epoch - last_activity >= RIN_USER_MAGAZINE_IDLE_EPOCHS;
        rin_user_allocator_reap_map_locked(map, cache, cache_idle, &corrupt);
        rin_user_allocator_reap_map_cursor = map->next;
        if (!rin_user_allocator_reap_map_cursor) {
            rin_user_allocator_reap_cache_cursor = cache->registry_next
                ? cache->registry_next : rin_user_allocator_cache_registry;
        } else {
            rin_user_allocator_reap_cache_cursor = cache;
        }
    } else {
        rin_user_allocator_reap_map_cursor = NULL;
        rin_user_allocator_reap_cache_cursor = cache->registry_next
            ? cache->registry_next : rin_user_allocator_cache_registry;
    }
    rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
    rin_user_cache_unlock(cache);
    rin_user_allocator_unlock(&rin_user_allocator_cache_registry_lock);
    if (corrupt) rin_user_allocator_corruption();
}

static void rin_user_allocator_cache_note_activity(
    RinUserAllocatorTlsCache* cache)
{
    uint64_t epoch;
    if (!cache) return;
    if (++cache->operations_since_epoch < RIN_USER_MAGAZINE_ACTIVITY_BATCH)
        return;
    cache->operations_since_epoch = 0u;
    epoch = __atomic_add_fetch(&rin_user_allocator_activity_epoch, 1u,
                               __ATOMIC_RELAXED);
    if (epoch == 0u)
        epoch = __atomic_add_fetch(&rin_user_allocator_activity_epoch, 1u,
                                   __ATOMIC_RELAXED);
    __atomic_store_n(&cache->last_activity_epoch, epoch, __ATOMIC_RELAXED);
    if ((epoch % RIN_USER_MAGAZINE_REAP_CADENCE) == 0u)
        rin_user_allocator_cache_reap_idle(epoch);
}

static void rin_user_allocator_cache_retire_metrics_locked(
    RinUserAllocatorTlsCache* cache)
{
    __atomic_add_fetch(&rin_user_allocator_retired_arena_lock_acquisitions,
                       __atomic_load_n(&cache->arena_lock_acquisitions,
                                       __ATOMIC_RELAXED),
                       __ATOMIC_RELAXED);
    __atomic_add_fetch(&rin_user_allocator_retired_magazine_hits,
                       cache->magazine_hits, __ATOMIC_RELAXED);
    __atomic_add_fetch(&rin_user_allocator_retired_magazine_refills,
                       cache->magazine_refills, __ATOMIC_RELAXED);
    __atomic_add_fetch(&rin_user_allocator_retired_magazine_flushes,
                       cache->magazine_flushes, __ATOMIC_RELAXED);
    cache->arena_lock_acquisitions = 0u;
    cache->magazine_hits = 0u;
    cache->magazine_refills = 0u;
    cache->magazine_flushes = 0u;
}

static void rin_user_allocator_thread_cache_destructor(void* value)
{
    RinUserAllocatorTlsCache* cache = (RinUserAllocatorTlsCache*)value;
    int corrupt;
    if (!cache) return;
    rin_user_allocator_lock(&rin_user_allocator_cache_registry_lock);
    rin_user_cache_lock(cache);
    corrupt = rin_user_allocator_cache_flush_locked(cache);
    rin_user_allocator_cache_retire_metrics_locked(cache);
    rin_user_allocator_cache_unlink_locked(cache);
    cache->owner_token = 0u;
    cache->owner_generation = 0u;
    rin_user_cache_unlock(cache);
    rin_user_allocator_unlock(&rin_user_allocator_cache_registry_lock);
    if (corrupt) rin_user_allocator_corruption();
}

static int rin_user_allocator_thread_cache_ensure(
    RinUserAllocatorTlsCache* cache)
{
    unsigned state;
    uint32_t generation;
    if (!cache) return 0;
#if !RIN_USER_THREAD_LOCAL_AVAILABLE
    return 0;
#endif
    state = __atomic_load_n(&rin_user_allocator_pthread_key_state,
                            __ATOMIC_ACQUIRE);
    if (state == 0u && __atomic_compare_exchange_n(
            &rin_user_allocator_pthread_key_state, &state, 1u, 0,
            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (!pthread_key_create || !pthread_setspecific ||
            pthread_key_create(&rin_user_allocator_pthread_key,
                               rin_user_allocator_thread_cache_destructor) != 0) {
            __atomic_store_n(&rin_user_allocator_pthread_key_state, 3u,
                             __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&rin_user_allocator_pthread_key_state, 2u,
                             __ATOMIC_RELEASE);
        }
        state = __atomic_load_n(&rin_user_allocator_pthread_key_state,
                                __ATOMIC_ACQUIRE);
    }
    while (state == 1u) {
#if defined(__i386__) || defined(__x86_64__)
        __asm__ volatile("pause");
#endif
        state = __atomic_load_n(&rin_user_allocator_pthread_key_state,
                                __ATOMIC_ACQUIRE);
    }
    if (state != 2u) return 0;
    generation = rin_user_allocator_current_generation();
    if (cache->owner_generation != 0u &&
        cache->owner_generation != generation)
        return 0;
    if (cache->owner_token == 0u) {
        cache->owner_token = rin_user_allocator_next_owner();
        cache->owner_generation = generation;
    }
    if (!cache->registered) {
        rin_user_allocator_lock(&rin_user_allocator_cache_registry_lock);
        if (!cache->registered) {
            cache->registry_next = rin_user_allocator_cache_registry;
            rin_user_allocator_cache_registry = cache;
            cache->registered = 1u;
            if (!rin_user_allocator_reap_cache_cursor)
                rin_user_allocator_reap_cache_cursor = cache;
            cache->operations_since_epoch = 0u;
            __atomic_store_n(
                &cache->last_activity_epoch,
                __atomic_load_n(&rin_user_allocator_activity_epoch,
                                __ATOMIC_RELAXED),
                __ATOMIC_RELAXED);
        }
        rin_user_allocator_unlock(&rin_user_allocator_cache_registry_lock);
        if (pthread_setspecific(rin_user_allocator_pthread_key, cache) != 0) {
            rin_user_allocator_lock(&rin_user_allocator_cache_registry_lock);
            rin_user_allocator_cache_unlink_locked(cache);
            rin_user_allocator_unlock(&rin_user_allocator_cache_registry_lock);
            cache->owner_token = 0u;
            cache->owner_generation = 0u;
            return 0;
        }
    }
    rin_user_allocator_cache_note_activity(cache);
    return 1;
}

void rin_user_allocator_trim(void)
{
    RinUserAllocatorTlsCache* cache;
    int corrupt = 0;
    if (__atomic_load_n(&rin_user_allocator_directory_corrupt,
                        __ATOMIC_ACQUIRE) != 0u) {
        rin_user_allocator_corruption();
        return;
    }
    rin_user_allocator_lock(&rin_user_allocator_cache_registry_lock);
    for (cache = rin_user_allocator_cache_registry; cache;
         cache = cache->registry_next) {
        rin_user_cache_lock(cache);
        if (rin_user_allocator_cache_flush_locked(cache)) corrupt = 1;
        rin_user_cache_unlock(cache);
    }
    rin_user_allocator_unlock(&rin_user_allocator_cache_registry_lock);
    if (!rin_user_allocator_drain_all_remote_queues()) corrupt = 1;
    if (corrupt) rin_user_allocator_corruption();
}

int rin_user_allocator_metrics_read(RinUserAllocatorMetricsV1* metrics)
{
    RinUserAllocatorTlsCache* cache;
    RinUserAllocatorMetricsV1 snapshot = {0};
    if (!metrics) return -1;
    snapshot.struct_size = sizeof(snapshot);
    snapshot.version = RIN_USER_ALLOCATOR_METRICS_VERSION;
    snapshot.arena_lock_acquisitions = __atomic_load_n(
        &rin_user_allocator_retired_arena_lock_acquisitions,
        __ATOMIC_RELAXED);
    snapshot.magazine_hits = __atomic_load_n(
        &rin_user_allocator_retired_magazine_hits, __ATOMIC_RELAXED);
    snapshot.magazine_refills = __atomic_load_n(
        &rin_user_allocator_retired_magazine_refills, __ATOMIC_RELAXED);
    snapshot.magazine_flushes = __atomic_load_n(
        &rin_user_allocator_retired_magazine_flushes, __ATOMIC_RELAXED);
    rin_user_allocator_lock(&rin_user_allocator_cache_registry_lock);
    for (cache = rin_user_allocator_cache_registry; cache;
         cache = cache->registry_next) {
        rin_user_cache_lock(cache);
        snapshot.arena_lock_acquisitions += __atomic_load_n(
            &cache->arena_lock_acquisitions, __ATOMIC_RELAXED);
        snapshot.magazine_hits += cache->magazine_hits;
        snapshot.magazine_refills += cache->magazine_refills;
        snapshot.magazine_flushes += cache->magazine_flushes;
        snapshot.cached_bytes += cache->cached_bytes;
        rin_user_cache_unlock(cache);
    }
    rin_user_allocator_lock(&rin_user_allocator_directory_lock);
    {
        RinUserAllocatorMap* map;
        for (map = rin_user_allocator_maps; map; map = map->next) {
            uint64_t peak;
            rin_user_allocator_lock(&map->remote_free_lock);
            snapshot.remote_free_enqueues += __atomic_load_n(
                &map->remote_free_enqueues, __ATOMIC_RELAXED);
            snapshot.remote_free_queue_depth += __atomic_load_n(
                &map->remote_free_depth, __ATOMIC_RELAXED);
            peak = __atomic_load_n(&map->remote_free_peak_depth,
                                   __ATOMIC_RELAXED);
            if (peak > snapshot.remote_free_queue_peak_depth)
                snapshot.remote_free_queue_peak_depth = peak;
            rin_user_allocator_unlock(&map->remote_free_lock);
            snapshot.remote_free_drains += __atomic_load_n(
                &map->remote_free_drains, __ATOMIC_RELAXED);
        }
    }
    rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
    rin_user_allocator_unlock(&rin_user_allocator_cache_registry_lock);
    *metrics = snapshot;
    return 0;
}

static void* rin_user_allocator_magazine_pop_locked(
    RinUserAllocatorTlsCache* cache, unsigned class_index, size_t size,
    const uintptr_t* backtrace, int* corrupt)
{
    uint32_t count;
    RinUserAllocationHeader* block;
    RinUserAllocatorMap* map;
    size_t block_size;
    if (cache->magazine_count[class_index] == 0u) return NULL;
    count = --cache->magazine_count[class_index];
    block = cache->magazine[class_index][count];
    cache->magazine[class_index][count] = NULL;
    if (!block) {
        *corrupt = 1;
        return NULL;
    }
    block_size = block->total_size;
    map = (RinUserAllocatorMap*)block->map;
    if (!map || !rin_user_map_shape_valid(map) ||
        !rin_user_map_range_valid(map, (uintptr_t)block, sizeof(*block)) ||
        map->kind != RIN_USER_ARENA_KIND ||
        block->magic != RIN_USER_ARENA_MAGIC_CACHED ||
        block->flags != RIN_USER_BLOCK_FLAG_CACHED ||
        block->bin_index != class_index || block->requested_size != 0u ||
        block_size < rin_user_block_total_for_request(size) ||
        __atomic_load_n(&block->remote_next, __ATOMIC_RELAXED) != NULL ||
        __atomic_load_n(&block->remote_state, __ATOMIC_RELAXED) != 2u ||
        block->owner_token != cache->owner_token ||
        block->owner_generation != cache->owner_generation ||
        !rin_user_block_tail_valid(block)) {
        *corrupt = 1;
        return NULL;
    }
    if (cache->cached_bytes < block_size) {
        cache->cached_bytes = 0u;
        *corrupt = 1;
        return NULL;
    }
    cache->cached_bytes -= block_size;
    {
        uint32_t expected_state = 2u;
        unsigned trace_index;
        if (!__atomic_compare_exchange_n(&block->remote_state, &expected_state,
                                         4u, 0, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE)) {
            *corrupt = 1;
            return NULL;
        }
        __atomic_store_n(&block->requested_size, size, __ATOMIC_RELAXED);
        __atomic_store_n(&block->backtrace_count, 0u, __ATOMIC_RELAXED);
        for (trace_index = 0u;
             trace_index < RIN_USER_ALLOCATOR_BACKTRACE_DEPTH;
             ++trace_index) {
            uintptr_t frame = backtrace ? backtrace[trace_index] : 0u;
            __atomic_store_n(&block->backtrace[trace_index], frame,
                             __ATOMIC_RELAXED);
            if (frame != 0u)
                __atomic_store_n(&block->backtrace_count, trace_index + 1u,
                                 __ATOMIC_RELAXED);
        }
        rin_user_block_store_tail(block);
        __atomic_store_n(&block->remote_state, 3u, __ATOMIC_RELEASE);
    }
    rin_user_asan_unpoison(
        rin_user_block_payload(block),
        block_size - sizeof(*block) - RIN_USER_ARENA_TAIL_GUARD_SIZE);
    cache->magazine_hits++;
    return rin_user_block_payload(block);
}

/* Caller holds the current thread cache and arena locks. The first block is
 * returned directly; a bounded batch of same-class blocks is reserved. */
static void* rin_user_allocator_allocate_from_arena_locked(
    RinUserAllocatorMap* map, RinUserAllocatorTlsCache* cache,
    unsigned class_index, size_t size, size_t requested_total,
    const uintptr_t* backtrace, int* corrupt)
{
    RinUserAllocationHeader* block;
    void* result;
    unsigned added = 0u;
    if (!rin_user_map_free_lists_valid(map)) {
        *corrupt = 1;
        return NULL;
    }
    block = rin_user_find_free_block(map, size, corrupt);
    if (*corrupt) return NULL;
    if (!block) {
        if (!rin_user_allocator_candidate_refresh_locked(map)) {
            rin_user_map_mark_corrupt(map);
            *corrupt = 1;
        } else if (rin_user_allocator_map_has_candidate_above_class_locked(
                       map, class_index)) {
            rin_user_map_mark_corrupt(map);
            *corrupt = 1;
        }
        return NULL;
    }
    result = rin_user_take_free_block(map, block, size, requested_total,
                                      backtrace, cache->owner_token,
                                      cache->owner_generation);
    if (!result) {
        *corrupt = 1;
        return NULL;
    }
    cache->arena_by_class[class_index] = map;
    while (cache->magazine_count[class_index] <
               RIN_USER_MAGAZINE_CAPACITY &&
           cache->magazine_count[class_index] <
               RIN_USER_MAGAZINE_REFILL_COUNT) {
        size_t class_size = (size_t)rin_user_size_classes[class_index];
        size_t class_total = rin_user_block_total_for_request(class_size);
        size_t remaining = RIN_USER_MAGAZINE_MAX_BYTES -
                           cache->cached_bytes;
        RinUserAllocationHeader* extra;
        void* extra_payload;
        if (class_total == 0u || class_total > remaining) break;
        extra = rin_user_find_free_block(map, class_size, corrupt);
        if (!extra || *corrupt) break;
        extra_payload = rin_user_take_free_block(
            map, extra, class_size, class_total, NULL, cache->owner_token,
            cache->owner_generation);
        if (!extra_payload) {
            *corrupt = 1;
            break;
        }
        extra = (RinUserAllocationHeader*)extra_payload - 1;
        rin_user_mark_cached(extra, class_index);
        cache->magazine[class_index][cache->magazine_count[class_index]++] =
            extra;
        cache->cached_bytes += extra->total_size;
        ++added;
    }
    if (added != 0u) cache->magazine_refills++;
    return result;
}

void* rin_user_allocator_malloc(size_t size)
{
    size_t requested_total;
    size_t captured_backtrace;
    uintptr_t allocation_backtrace[RIN_USER_ALLOCATOR_BACKTRACE_DEPTH] = {0};
    RinUserAllocatorTlsCache* cache = &rin_user_allocator_tls_cache;
    uint64_t owner_token = 0u;
    uint32_t owner_generation = 0u;
    int cache_enabled;
    unsigned attempt;

    if (size == 0u ||
        (requested_total = rin_user_block_total_for_request(size)) == 0u)
        return NULL;
    if (__atomic_load_n(&rin_user_allocator_directory_corrupt,
                        __ATOMIC_ACQUIRE) != 0u) {
        if (rin_runtime_allocator_failure_context)
            rin_runtime_allocator_failure_context(
                0x100u, 0u, size, 0u, 0u, 0u);
        rin_user_allocator_corruption();
        return NULL;
    }

    cache_enabled = rin_user_allocator_thread_cache_ensure(cache);
    if (cache_enabled) {
        owner_token = cache->owner_token;
        owner_generation = cache->owner_generation;
    }

    captured_backtrace = rin_user_allocator_capture_backtrace(
        allocation_backtrace, RIN_USER_ALLOCATOR_BACKTRACE_DEPTH);
    if (captured_backtrace > RIN_USER_ALLOCATOR_BACKTRACE_DEPTH)
        captured_backtrace = RIN_USER_ALLOCATOR_BACKTRACE_DEPTH;
    if (captured_backtrace == 0u) {
#if defined(__GNUC__) || defined(__clang__)
        allocation_backtrace[0] = (uintptr_t)__builtin_return_address(0);
#endif
    }

    for (attempt = 0u; attempt < 2u; ++attempt) {
        RinUserAllocatorMap* map = NULL;
        RinUserAllocationHeader* block;
        void* result = NULL;
        int corrupt = 0;
        uint32_t corruption_reason = 0u;
        int arena_request = size <= RIN_USER_ARENA_MAX_ALLOCATION;
        unsigned class_index = arena_request
            ? rin_user_bin_for_size(size) : 0u;

        if (cache_enabled && arena_request) {
            rin_user_cache_lock(cache);
            result = rin_user_allocator_magazine_pop_locked(
                cache, class_index, size, allocation_backtrace, &corrupt);
            if (result || corrupt) {
                rin_user_cache_unlock(cache);
                if (corrupt) {
                    if (rin_runtime_allocator_failure_context)
                        rin_runtime_allocator_failure_context(
                            0x101u, 0u, size, class_index, cache_enabled,
                            attempt);
                    rin_user_allocator_corruption();
                }
                return corrupt ? NULL : result;
            }

            rin_user_allocator_lock(&rin_user_allocator_directory_lock);
            map = cache->arena_by_class[class_index];
            if (map && map->kind == RIN_USER_ARENA_KIND) {
                rin_user_map_lock(map);
                result = rin_user_allocator_allocate_from_arena_locked(
                    map, cache, class_index, size, requested_total,
                    allocation_backtrace, &corrupt);
                if (corrupt) corruption_reason = 0x201u;
                rin_user_allocator_unlock(&map->lock);
            }
            if (!result && !corrupt) {
                RinUserAllocatorMap* candidate =
                    rin_user_allocator_class_candidates[class_index];
                while (candidate && !result && !corrupt) {
                    RinUserAllocatorMap* next_candidate =
                        candidate->class_next[class_index];
                    if (candidate != cache->arena_by_class[class_index]) {
                        map = candidate;
                        rin_user_map_lock(map);
                        result =
                            rin_user_allocator_allocate_from_arena_locked(
                                map, cache, class_index, size, requested_total,
                                allocation_backtrace, &corrupt);
                        if (corrupt) corruption_reason = 0x203u;
                        rin_user_allocator_unlock(&map->lock);
                    }
                    candidate = next_candidate;
                }
            }
            rin_user_allocator_unlock(&rin_user_allocator_directory_lock);

            /* Mapping can block in the kernel; keep it outside the global
             * directory critical section and publish only after it returns. */
            if (!result && !corrupt) {
                map = rin_user_create_arena();
                if (map) {
                    rin_user_allocator_lock(&rin_user_allocator_directory_lock);
                    if (!rin_user_map_insert(map)) {
                        corrupt = 1;
                        corruption_reason = 0x204u;
                    }
                    else {
                        rin_user_map_lock(map);
                        result = rin_user_allocator_allocate_from_arena_locked(
                            map, cache, class_index, size, requested_total,
                            allocation_backtrace, &corrupt);
                        if (corrupt) corruption_reason = 0x205u;
                        rin_user_allocator_unlock(&map->lock);
                    }
                    rin_user_allocator_unlock(
                        &rin_user_allocator_directory_lock);
                }
            }
            rin_user_cache_unlock(cache);
        } else if (arena_request) {
            rin_user_allocator_lock(&rin_user_allocator_directory_lock);
            {
                RinUserAllocatorMap* candidate =
                    rin_user_allocator_class_candidates[class_index];
                while (candidate && !result && !corrupt) {
                    RinUserAllocatorMap* next_candidate =
                        candidate->class_next[class_index];
                    map = candidate;
                    rin_user_map_lock(map);
                    if (!rin_user_map_free_lists_valid(map)) {
                        corrupt = 1;
                        corruption_reason = 0x301u;
                    } else {
                        block = rin_user_find_free_block(map, size, &corrupt);
                        if (corrupt) corruption_reason = 0x302u;
                        if (!corrupt && block) {
                            result = rin_user_take_free_block(
                                map, block, size, requested_total,
                                allocation_backtrace, owner_token,
                                owner_generation);
                            if (!result) {
                                corrupt = 1;
                                corruption_reason = 0x303u;
                            }
                        } else if (!corrupt &&
                                   !rin_user_allocator_candidate_refresh_locked(
                                       map)) {
                            rin_user_map_mark_corrupt(map);
                            corrupt = 1;
                            corruption_reason = 0x304u;
                        } else if (!corrupt &&
                                   rin_user_allocator_map_has_candidate_above_class_locked(
                                       map, class_index)) {
                            rin_user_map_mark_corrupt(map);
                            corrupt = 1;
                            corruption_reason = 0x304u;
                        }
                    }
                    rin_user_allocator_unlock(&map->lock);
                    candidate = next_candidate;
                }
            }
            rin_user_allocator_unlock(&rin_user_allocator_directory_lock);

            if (!result && !corrupt) {
                map = rin_user_create_arena();
                if (map) {
                    rin_user_allocator_lock(&rin_user_allocator_directory_lock);
                    if (!rin_user_map_insert(map)) {
                        corrupt = 1;
                        corruption_reason = 0x401u;
                    }
                    else {
                        rin_user_map_lock(map);
                        result = rin_user_take_free_block(
                            map, map->first, size, requested_total,
                            allocation_backtrace, owner_token,
                            owner_generation);
                        if (!result) {
                            corrupt = 1;
                            corruption_reason = 0x402u;
                        }
                        rin_user_allocator_unlock(&map->lock);
                        if (result && cache_enabled)
                            cache->arena_by_class[class_index] = map;
                    }
                    rin_user_allocator_unlock(
                        &rin_user_allocator_directory_lock);
                }
            }
        } else {
            /* Large mappings are complete before publication, so neither the
             * kernel map call nor its allocation latency holds the directory. */
            map = rin_user_create_large(size, requested_total,
                                        allocation_backtrace, owner_token,
                                        owner_generation);
            if (map) {
                rin_user_allocator_lock(&rin_user_allocator_directory_lock);
                if (!rin_user_map_insert(map)) {
                    corrupt = 1;
                    corruption_reason = 0x501u;
                }
                else result = rin_user_block_payload(map->first);
                rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
            }
        }
        if (corrupt) {
            if (rin_runtime_allocator_failure_context)
                rin_runtime_allocator_failure_context(
                    corruption_reason ? corruption_reason : 0x1FFu,
                    (uintptr_t)map, size, class_index, cache_enabled,
                    attempt);
            rin_user_allocator_corruption();
            return NULL;
        }
        if (result) return result;
        if (attempt == 0u) rin_user_allocator_trim();
        else if (rin_runtime_allocator_failure_context)
            rin_runtime_allocator_failure_context(
                0x600u, (uintptr_t)map, size, class_index, cache_enabled,
                attempt);
    }
    return NULL;
}

static int rin_user_allocator_cache_flush_maps_locked(
    RinUserAllocatorTlsCache* cache)
{
    unsigned class_index;
    int corrupt = 0;
    for (class_index = 0u; class_index < RIN_USER_ARENA_CLASS_COUNT;
         ++class_index) {
        while (cache->magazine_count[class_index] != 0u) {
            uint32_t slot = --cache->magazine_count[class_index];
            RinUserAllocationHeader* block =
                cache->magazine[class_index][slot];
            RinUserAllocatorMap* map;
            size_t block_size;
            cache->magazine[class_index][slot] = NULL;
            if (!block) {
                corrupt = 1;
                continue;
            }
            block_size = 0u;
            map = rin_user_find_map(rin_user_block_payload(block));
            if (map && rin_user_map_range_valid(map, (uintptr_t)block,
                                                 sizeof(*block)))
                block_size = block->total_size;
            if (!map || map->kind != RIN_USER_ARENA_KIND ||
                block_size == 0u ||
                block->magic != RIN_USER_ARENA_MAGIC_CACHED ||
                block->flags != RIN_USER_BLOCK_FLAG_CACHED ||
                block->bin_index != class_index ||
                __atomic_load_n(&block->remote_next,
                                __ATOMIC_RELAXED) != NULL ||
                __atomic_load_n(&block->remote_state,
                                __ATOMIC_RELAXED) != 2u ||
                block->owner_token != cache->owner_token ||
                block->owner_generation != cache->owner_generation ||
                !rin_user_block_tail_valid(block) ||
                !rin_user_release_block(map, block)) {
                corrupt = 1;
            } else {
                cache->magazine_flushes++;
            }
            if (cache->cached_bytes >= block_size)
                cache->cached_bytes -= block_size;
            else {
                cache->cached_bytes = 0u;
                corrupt = 1;
            }
        }
        cache->arena_by_class[class_index] = NULL;
    }
    return corrupt;
}

void rin_user_allocator_before_fork(void)
{
    RinUserAllocatorTlsCache* cache;
    RinUserAllocatorMap* map;
    if (__atomic_load_n(&rin_user_allocator_fork_prepared,
                        __ATOMIC_ACQUIRE) != 0u)
        return;
    (void)rin_user_allocator_thread_cache_ensure(
        &rin_user_allocator_tls_cache);
    rin_user_allocator_lock(&rin_user_allocator_cache_registry_lock);
    for (cache = rin_user_allocator_cache_registry; cache;
         cache = cache->registry_next)
        rin_user_cache_lock(cache);
    rin_user_allocator_lock(&rin_user_allocator_directory_lock);
    for (map = rin_user_allocator_maps; map; map = map->next)
        rin_user_map_lock(map);
    __atomic_store_n(&rin_user_allocator_fork_prepared, 1u,
                     __ATOMIC_RELEASE);
}

void rin_user_allocator_after_fork_parent(void)
{
    RinUserAllocatorTlsCache* cache;
    RinUserAllocatorMap* map;
    if (__atomic_exchange_n(&rin_user_allocator_fork_prepared, 0u,
                            __ATOMIC_ACQ_REL) == 0u)
        return;
    for (map = rin_user_allocator_maps; map; map = map->next)
        rin_user_allocator_unlock(&map->lock);
    rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
    for (cache = rin_user_allocator_cache_registry; cache;
         cache = cache->registry_next)
        rin_user_cache_unlock(cache);
    rin_user_allocator_unlock(&rin_user_allocator_cache_registry_lock);
}

void rin_user_allocator_after_fork_child(void)
{
    RinUserAllocatorTlsCache* cache = &rin_user_allocator_tls_cache;
    RinUserAllocatorTlsCache* current;
    RinUserAllocatorMap* map;
    uint32_t generation;
    int corrupt = 0;
    unsigned class_index;
    int prepared = __atomic_exchange_n(&rin_user_allocator_fork_prepared, 0u,
                                       __ATOMIC_ACQ_REL) != 0u;

    rin_user_allocator_reap_cache_cursor = NULL;
    rin_user_allocator_reap_map_cursor = NULL;

    if (prepared) {
        for (current = rin_user_allocator_cache_registry; current;
             current = current->registry_next) {
            if (rin_user_allocator_cache_flush_maps_locked(current))
                corrupt = 1;
            if (current != cache)
                rin_user_allocator_cache_retire_metrics_locked(current);
            for (class_index = 0u;
                 class_index < RIN_USER_ARENA_CLASS_COUNT; ++class_index)
                current->magazine_count[class_index] = 0u;
            current->cached_bytes = 0u;
        }
        generation = __atomic_add_fetch(
            &rin_user_allocator_fork_generation, 1u, __ATOMIC_ACQ_REL);
        if (generation == 0u) {
            generation = __atomic_add_fetch(
                &rin_user_allocator_fork_generation, 1u, __ATOMIC_ACQ_REL);
        }
        for (map = rin_user_allocator_maps; map; map = map->next) {
            map->lock = 0u;
            map->remote_free_lock = 0u;
        }
        rin_user_allocator_directory_lock = 0u;
        rin_user_allocator_cache_registry_lock = 0u;
        rin_user_allocator_cache_registry = NULL;
        cache->registry_next = NULL;
        cache->registered = 0u;
        cache->owner_generation = generation;
        cache->owner_token = rin_user_allocator_next_owner();
        cache->lock = 0u;
        cache->operations_since_epoch = 0u;
        __atomic_store_n(
            &cache->last_activity_epoch,
            __atomic_load_n(&rin_user_allocator_activity_epoch,
                            __ATOMIC_RELAXED),
            __ATOMIC_RELAXED);
        for (class_index = 0u;
             class_index < RIN_USER_ARENA_CLASS_COUNT; ++class_index) {
            cache->magazine_count[class_index] = 0u;
            cache->arena_by_class[class_index] = NULL;
        }
        cache->cached_bytes = 0u;
        if (rin_user_allocator_pthread_key_state == 2u &&
            pthread_setspecific &&
            pthread_setspecific(rin_user_allocator_pthread_key, cache) == 0) {
            cache->registered = 1u;
            rin_user_allocator_cache_registry = cache;
        }
    } else {
        /* Compatibility for a caller that bypasses the libc fork wrapper.
         * Product fork() takes the fully synchronized path above. */
        rin_user_allocator_directory_lock = 0u;
        rin_user_allocator_cache_registry_lock = 0u;
        for (map = rin_user_allocator_maps; map; map = map->next) {
            map->lock = 0u;
            map->remote_free_lock = 0u;
        }
        current = rin_user_allocator_cache_registry;
        while (current) {
            RinUserAllocatorTlsCache* next = current->registry_next;
            current->lock = 0u;
            rin_user_cache_lock(current);
            if (rin_user_allocator_cache_flush_locked(current))
                corrupt = 1;
            if (current != cache)
                rin_user_allocator_cache_retire_metrics_locked(current);
            if (current->cached_bytes != 0u) corrupt = 1;
            current->cached_bytes = 0u;
            current->owner_token = 0u;
            current->owner_generation = 0u;
            current->registered = 0u;
            current->registry_next = NULL;
            rin_user_cache_unlock(current);
            current = next;
        }
        rin_user_allocator_cache_registry = NULL;
        cache->lock = 0u;
        rin_user_cache_lock(cache);
        cache->owner_token = rin_user_allocator_next_owner();
        cache->owner_generation = rin_user_allocator_current_generation();
        cache->operations_since_epoch = 0u;
        __atomic_store_n(
            &cache->last_activity_epoch,
            __atomic_load_n(&rin_user_allocator_activity_epoch,
                            __ATOMIC_RELAXED),
            __ATOMIC_RELAXED);
        for (class_index = 0u;
             class_index < RIN_USER_ARENA_CLASS_COUNT; ++class_index)
            cache->arena_by_class[class_index] = NULL;
        if (cache->cached_bytes != 0u) corrupt = 1;
        cache->cached_bytes = 0u;
        rin_user_cache_unlock(cache);
        if (rin_user_allocator_pthread_key_state == 2u &&
            pthread_setspecific &&
            pthread_setspecific(rin_user_allocator_pthread_key, cache) == 0) {
            cache->registered = 1u;
            cache->registry_next = NULL;
            rin_user_allocator_cache_registry = cache;
        }
    }
    if (!prepared && !rin_user_allocator_drain_all_remote_queues())
        corrupt = 1;
    if (corrupt) rin_user_allocator_corruption();
}

void rin_user_allocator_free(void* pointer)
{
    RinUserAllocatorTlsCache* cache = &rin_user_allocator_tls_cache;
    RinUserAllocatorMap* map;
    RinUserAllocationHeader* block;
    size_t map_size;
    int large = 0;
    int corrupt = 0;
    int cache_enabled;

    if (!pointer) return;
    cache_enabled = rin_user_allocator_thread_cache_ensure(cache);
    if (cache_enabled) rin_user_cache_lock(cache);
    rin_user_allocator_lock(&rin_user_allocator_directory_lock);
    map = rin_user_find_map(pointer);
    if (!map) {
        rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
        if (cache_enabled) rin_user_cache_unlock(cache);
        rin_user_allocator_corruption();
        return;
    }
    if (cache_enabled && map->kind == RIN_USER_ARENA_KIND &&
        (uintptr_t)pointer >= sizeof(RinUserAllocationHeader)) {
        uintptr_t block_address =
            (uintptr_t)pointer - sizeof(RinUserAllocationHeader);
        RinUserAllocationHeader* remote =
            (RinUserAllocationHeader*)(uintptr_t)block_address;
        uintptr_t data_begin = (uintptr_t)map + map->data_offset;
        uintptr_t data_end = (uintptr_t)map + map->data_end;
        int remote_candidate =
            rin_user_map_range_valid(map, block_address, sizeof(*remote)) &&
            rin_user_block_boundary_test(map, remote) &&
            block_address >= data_begin && block_address < data_end;
        uint32_t remote_state = 0u;
        if (remote_candidate) {
            remote_state = __atomic_load_n(&remote->remote_state,
                                           __ATOMIC_ACQUIRE);
            remote_candidate =
                rin_user_block_payload(remote) == (unsigned char*)pointer &&
                remote->map == (uintptr_t)map &&
                ((remote->magic == RIN_USER_ARENA_MAGIC_ALLOCATED &&
                  remote->flags == RIN_USER_BLOCK_FLAG_ALLOCATED &&
                  remote_state == 0u) ||
                 (remote->magic == RIN_USER_ARENA_MAGIC_CACHED &&
                  remote->flags == RIN_USER_BLOCK_FLAG_CACHED &&
                  remote_state == 3u)) &&
                remote->owner_token != 0u &&
                (remote->owner_token != cache->owner_token ||
                 remote->owner_generation != cache->owner_generation);
        }
        if (remote_candidate) {
            size_t capacity = 0u;
            size_t offset = (size_t)(block_address - data_begin);
            uint32_t expected_state = remote_state;
            size_t requested_size = __atomic_load_n(
                &remote->requested_size, __ATOMIC_ACQUIRE);
            int valid = remote->total_size >=
                            rin_user_min_allocated_block_size() &&
                        (remote->total_size &
                         (RIN_USER_BLOCK_ALIGNMENT - 1u)) == 0u &&
                        offset <= map->data_end - map->data_offset &&
                        remote->total_size <=
                            map->data_end - map->data_offset - offset;
            if (valid) {
                capacity = remote->total_size - sizeof(*remote) -
                           RIN_USER_ARENA_TAIL_GUARD_SIZE;
                valid = requested_size != 0u &&
                        requested_size <= capacity &&
                        remote->bin_index < RIN_USER_ARENA_CLASS_COUNT &&
                        remote->bin_index ==
                            rin_user_bin_for_size(requested_size) &&
                        remote->owner_generation != 0u &&
                        rin_user_block_tail_valid(remote) &&
                        __atomic_load_n(&map->remote_corrupt,
                                        __ATOMIC_RELAXED) == 0u;
            }
            if (!valid || !__atomic_compare_exchange_n(
                              &remote->remote_state, &expected_state, 5u, 0,
                              __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                rin_user_allocator_unlock(
                    &rin_user_allocator_directory_lock);
                rin_user_cache_unlock(cache);
                rin_user_allocator_corruption();
                return;
            }
            rin_user_asan_poison(rin_user_block_payload(remote), capacity);
            if (!rin_user_allocator_remote_enqueue(map, remote) ||
                !rin_user_allocator_candidate_refresh_locked(map)) {
                __atomic_store_n(&map->remote_corrupt, 1u, __ATOMIC_RELEASE);
                rin_user_allocator_unlock(
                    &rin_user_allocator_directory_lock);
                rin_user_cache_unlock(cache);
                rin_user_allocator_corruption();
                return;
            }
            rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
            rin_user_cache_unlock(cache);
            return;
        }
    }
    rin_user_map_lock(map);
    if (!rin_user_map_free_lists_valid(map) ||
        (block = rin_user_find_block_locked(map, pointer)) == NULL ||
        !rin_user_block_is_live(block) ||
        !rin_user_block_tail_valid(block)) {
        rin_user_allocator_unlock(&map->lock);
        rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
        if (cache_enabled) rin_user_cache_unlock(cache);
        rin_user_allocator_corruption();
        return;
    }
    if (map->kind == RIN_USER_LARGE_KIND) {
        if (block != map->first || block->flags != RIN_USER_BLOCK_FLAG_LARGE) {
            rin_user_allocator_unlock(&map->lock);
            rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
            if (cache_enabled) rin_user_cache_unlock(cache);
            rin_user_allocator_corruption();
            return;
        }
        if (!rin_user_unlink_map(map)) {
            corrupt = 1;
        } else {
            map_size = map->map_size;
            large = 1;
            rin_user_asan_poison(
                rin_user_block_payload(block),
                block->total_size - sizeof(*block) -
                    RIN_USER_ARENA_TAIL_GUARD_SIZE);
        }
    } else if (cache_enabled && block->owner_token == cache->owner_token &&
               block->owner_generation == cache->owner_generation &&
               block->bin_index < RIN_USER_ARENA_CLASS_COUNT &&
               cache->magazine_count[block->bin_index] <
                   RIN_USER_MAGAZINE_CAPACITY &&
               block->total_size >= rin_user_block_total_for_request(
                   rin_user_size_classes[block->bin_index]) &&
               block->total_size <= RIN_USER_MAGAZINE_MAX_BYTES -
                                        cache->cached_bytes) {
        unsigned class_index = block->bin_index;
        size_t block_size = block->total_size;
        uint32_t expected_state =
            block->magic == RIN_USER_ARENA_MAGIC_CACHED ? 3u : 0u;
        if (class_index != rin_user_bin_for_size(block->requested_size) ||
            !__atomic_compare_exchange_n(&block->remote_state, &expected_state,
                                         2u, 0, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE)) {
            corrupt = 1;
        } else {
            rin_user_mark_cached(block, class_index);
            cache->magazine[class_index]
                            [cache->magazine_count[class_index]++] = block;
            cache->cached_bytes += block_size;
        }
    } else if (!rin_user_release_block(map, block)) {
        corrupt = 1;
    }
    rin_user_allocator_unlock(&map->lock);
    rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
    if (cache_enabled) rin_user_cache_unlock(cache);
    if (corrupt) {
        rin_user_allocator_corruption();
        return;
    }
    if (large && rin_user_allocator_backend_unmap(map, map_size) != 0) {
        /* A failed unmap must not leave the allocator believing ownership was
         * released.  Re-publish the still-valid mapping and fail closed. */
        rin_user_allocator_lock(&rin_user_allocator_directory_lock);
        (void)rin_user_map_insert(map);
        rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
        rin_user_allocator_corruption();
    }
}

size_t rin_user_allocator_usable_size(const void* pointer)
{
    RinUserAllocatorMap* map;
    RinUserAllocationHeader* block;
    size_t result;
    if (!pointer) return 0u;
    rin_user_allocator_lock(&rin_user_allocator_directory_lock);
    map = rin_user_find_map(pointer);
    if (!map) {
        rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
        rin_user_allocator_corruption();
        return 0u;
    }
    rin_user_map_lock(map);
    block = rin_user_find_block_locked(map, pointer);
    if (!rin_user_map_free_lists_valid(map) || !block ||
        !rin_user_block_is_live(block) ||
        !rin_user_block_tail_valid(block)) {
        rin_user_allocator_unlock(&map->lock);
        rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
        rin_user_allocator_corruption();
        return 0u;
    }
    result = map->kind == RIN_USER_LARGE_KIND
        ? block->requested_size
        : block->total_size - sizeof(*block) -
              RIN_USER_ARENA_TAIL_GUARD_SIZE;
    rin_user_allocator_unlock(&map->lock);
    rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
    return result;
}

size_t rin_user_allocator_get_backtrace(const void* pointer,
                                        uintptr_t* frames,
                                        size_t capacity)
{
    RinUserAllocatorMap* map;
    RinUserAllocationHeader* block;
    size_t total;
    size_t copy_count;
    size_t index;

    if (!pointer || (capacity != 0u && !frames)) {
        if (pointer) rin_user_allocator_corruption();
        return 0u;
    }
    rin_user_allocator_lock(&rin_user_allocator_directory_lock);
    map = rin_user_find_map(pointer);
    if (!map) {
        rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
        rin_user_allocator_corruption();
        return 0u;
    }
    rin_user_map_lock(map);
    block = rin_user_find_block_locked(map, pointer);
    if (!rin_user_map_free_lists_valid(map) || !block ||
        !rin_user_block_is_live(block) ||
        !rin_user_block_tail_valid(block) ||
        __atomic_load_n(&block->backtrace_count, __ATOMIC_ACQUIRE) >
            RIN_USER_ALLOCATOR_BACKTRACE_DEPTH) {
        rin_user_allocator_unlock(&map->lock);
        rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
        rin_user_allocator_corruption();
        return 0u;
    }
    total = __atomic_load_n(&block->backtrace_count, __ATOMIC_ACQUIRE);
    copy_count = total < capacity ? total : capacity;
    for (index = 0u; index < copy_count; ++index)
        frames[index] = __atomic_load_n(&block->backtrace[index],
                                        __ATOMIC_RELAXED);
    rin_user_allocator_unlock(&map->lock);
    rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
    return total;
}

void* rin_user_allocator_realloc(void* pointer, size_t size)
{
    RinUserAllocatorMap* map;
    RinUserAllocationHeader* block;
    RinUserAllocationHeader* next;
    size_t requested_total;
    size_t old_size;
    size_t copy_size;
    unsigned char* replacement;
    const unsigned char* source;
    size_t index;

    if (!pointer) return rin_user_allocator_malloc(size);
    if (size == 0u) {
        rin_user_allocator_free(pointer);
        return NULL;
    }
    requested_total = rin_user_block_total_for_request(size);
    if (requested_total == 0u) return NULL;

    rin_user_allocator_lock(&rin_user_allocator_directory_lock);
    map = rin_user_find_map(pointer);
    if (!map) {
        rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
        rin_user_allocator_corruption();
        return NULL;
    }
    rin_user_map_lock(map);
    block = rin_user_find_block_locked(map, pointer);
    if (!rin_user_map_free_lists_valid(map) || !block ||
        !rin_user_block_is_live(block) ||
        !rin_user_block_tail_valid(block)) {
        rin_user_allocator_unlock(&map->lock);
        rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
        rin_user_allocator_corruption();
        return NULL;
    }
    old_size = block->requested_size;
    /* A magazine block becomes an ordinary allocation as soon as realloc
     * mutates its extent.  Keeping the cached tag after an in-place grow can
     * violate the class-capacity invariant when the exact requested size is
     * smaller than the magazine class maximum. */
    if (map->kind == RIN_USER_ARENA_KIND &&
        block->magic == RIN_USER_ARENA_MAGIC_CACHED &&
        __atomic_load_n(&block->remote_state, __ATOMIC_ACQUIRE) == 3u) {
        block->magic = RIN_USER_ARENA_MAGIC_ALLOCATED;
        block->flags = RIN_USER_BLOCK_FLAG_ALLOCATED;
        __atomic_store_n(&block->remote_state, 0u, __ATOMIC_RELEASE);
    }
    if (requested_total <= block->total_size) {
        if (map->kind == RIN_USER_ARENA_KIND &&
            block->magic == RIN_USER_ARENA_MAGIC_ALLOCATED &&
            !rin_user_split_allocated_tail(map, block, requested_total)) {
            rin_user_allocator_unlock(&map->lock);
            rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
            rin_user_allocator_corruption();
            return NULL;
        }
        block->requested_size = size;
        if (map->kind == RIN_USER_ARENA_KIND)
            block->bin_index = (uint16_t)rin_user_bin_for_size(size);
        rin_user_block_store_tail(block);
        rin_user_asan_unpoison(
            rin_user_block_payload(block),
            block->total_size - sizeof(*block) -
                RIN_USER_ARENA_TAIL_GUARD_SIZE);
        if (map->kind == RIN_USER_ARENA_KIND &&
            !rin_user_allocator_candidate_refresh_locked(map)) {
            rin_user_map_mark_corrupt(map);
            rin_user_allocator_unlock(&map->lock);
            rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
            rin_user_allocator_corruption();
            return NULL;
        }
        rin_user_allocator_unlock(&map->lock);
        rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
        return pointer;
    }
    next = rin_user_next_block(map, block);
    if (map->kind == RIN_USER_ARENA_KIND && next &&
        next->magic == RIN_USER_ARENA_MAGIC_FREE &&
        block->total_size <= (size_t)-1 - next->total_size &&
        block->total_size + next->total_size >= requested_total) {
        if (!rin_user_remove_free_block(map, next)) {
            rin_user_allocator_unlock(&map->lock);
            rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
            rin_user_allocator_corruption();
            return NULL;
        }
        block->total_size += next->total_size;
        if (!rin_user_block_boundary_update(map, next, 0)) {
            rin_user_allocator_unlock(&map->lock);
            rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
            rin_user_allocator_corruption();
            return NULL;
        }
        rin_user_invalidate_block(next);
        next = rin_user_next_block(map, block);
        if (next) next->previous_size = block->total_size;
        if (!rin_user_split_allocated_tail(map, block, requested_total)) {
            rin_user_allocator_unlock(&map->lock);
            rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
            rin_user_allocator_corruption();
            return NULL;
        }
        block->requested_size = size;
        block->bin_index = (uint16_t)rin_user_bin_for_size(size);
        rin_user_block_store_tail(block);
        rin_user_asan_unpoison(
            rin_user_block_payload(block),
            block->total_size - sizeof(*block) -
                RIN_USER_ARENA_TAIL_GUARD_SIZE);
        if (!rin_user_allocator_candidate_refresh_locked(map)) {
            rin_user_map_mark_corrupt(map);
            rin_user_allocator_unlock(&map->lock);
            rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
            rin_user_allocator_corruption();
            return NULL;
        }
        rin_user_allocator_unlock(&map->lock);
        rin_user_allocator_unlock(&rin_user_allocator_directory_lock);
        return pointer;
    }
    rin_user_allocator_unlock(&map->lock);
    rin_user_allocator_unlock(&rin_user_allocator_directory_lock);

    replacement = (unsigned char*)rin_user_allocator_malloc(size);
    if (!replacement) return NULL;
    copy_size = old_size < size ? old_size : size;
    source = (const unsigned char*)pointer;
    for (index = 0u; index < copy_size; ++index)
        replacement[index] = source[index];
    rin_user_allocator_free(pointer);
    return replacement;
}
