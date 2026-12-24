// Tern runtime: the heap region, compressed references, and the per-thread allocator.
// ---------------------------------------------------------------- memory
// Small blocks (<= 512 bytes, in 8-byte size classes): each thread keeps a LIFO free
// list per class (the fast path: a pop or a push, no locks, no atomics). Every 16KB of
// frees, the list is sealed into a batch; batches stack up per thread, and once a
// thread holds more than TERN_LOCAL_BYTES of them, each class hands its older half to a
// global pool in O(1) chunks. So memory one thread frees is reused by any other thread,
// and peak memory stays at the program's real peak. (The limit is small and counts all
// classes: a server's workers each end up holding about as much as they may, and 14 of
// them at 8MB per class was 100MB of RSS.) A stack of stacks keeps exact LIFO order, so
// freed structures are rebuilt in the same memory layout.
// Any thread may free any block; there is no owner to notify.
// Memory counters exist only in builds made with TERN_STATS set (zero cost otherwise).
#ifdef TERN_WITH_STATS
static int tern_stats_on = 1;
#define TERN_COUNT(x) __atomic_fetch_add(&(x), 1, __ATOMIC_RELAXED)
#else
static int tern_stats_on = 0;
#define TERN_COUNT(x) ((void)0)
#endif
static int64_t tern_n_alloc, tern_n_free, tern_n_cow, tern_n_immortal;

// Small blocks come in size classes TERN_GRAN bytes apart. Blocks whose contents need 8-byte
// alignment are asked for in multiples of 8 (tern_block_new rounds up), so they stay aligned;
// strings, and arrays of elements aligned to 4 or less, take the classes in between
// (tern_block_new4): a 12-byte string is a 20-byte block, not 24.
// wasm's compact refs count in 8-byte units (TERN_COMPACT_REFS below), so a block there must
// start 8-aligned: a 4-byte class would put every other block where no ref can point.
#ifdef __wasm__
#define TERN_GRAN 8
#else
#define TERN_GRAN 4
#endif
#define TERN_SMALL (127 * TERN_GRAN < 512 ? 127 * TERN_GRAN : 512)   // (the class is 7 bits of the header)
#define TERN_CLASSES (TERN_SMALL / TERN_GRAN)
#define TERN_MIN_CLASS (16 / TERN_GRAN)               // a free block holds two pointers
static inline size_t tern_class_bytes(uint32_t c) { return (size_t)c * TERN_GRAN; }
#define TERN_SLAB ((size_t)64 << 10)
#define TERN_CARVE ((size_t)4 << 10)             // a slab is carved this much at a time (tern_alloc_slow)
// Small batches and a small local limit: when one thread frees what others allocate (a
// queue's consumer, sqlite's exec_later committer), what it holds and what each producer
// holds of a batch it took is memory nobody uses; 64KB batches and a 1MB limit kept 2-3MB of
// an 8-thread server's heap that way (256KB and 16KB: 1.2MB), at the same speed.
#define TERN_BATCH ((uint32_t)16 << 10)           // bytes per batch (rounded up to whole blocks)
#define TERN_LOCAL_BYTES ((size_t)256 << 10)     // free batches a thread keeps, all classes
typedef struct tern_block {
    struct tern_block *next;                       // next free block
    struct tern_block *batch;                      // (first block of a batch) next batch
} tern_block;                                      // blocks are >= 16 bytes, so both fit
typedef struct {
    tern_block *hot;                               // current free list (same cache line as its count)
    int32_t room;                                  // frees until the hot list is a full batch
    uint32_t ncold;
    tern_block *cold;                              // stack of sealed batches
} tern_class;
// Big blocks under 64KB that this thread freed wait on its own lists first (up to
// TERN_LOCAL_BIG bytes in all), so a server building a few-KB string per record (a JSON
// line, growing 1KB -> 2KB -> 4KB) reuses them with no lock. Every thread going through the
// shared buckets' one lock for each of those was 7-25% of strata's ingest CPU, mostly spinning.
#define TERN_TBIG_LO 40                            // buckets 40..63: 1KB up to 56KB
#define TERN_TBIG_N 24
#define TERN_LOCAL_BIG ((size_t)256 << 10)
typedef struct tern_heap {
    tern_class cls[TERN_CLASSES + 1];
    size_t cold_bytes;                             // in sealed batches, all classes
    void *big[TERN_TBIG_N];                        // free big blocks, a LIFO list per bucket
    size_t big_bytes;                              // in those lists
    char *fresh[TERN_CLASSES + 1];                 // each class's newest slab: where its blocks
    char *fresh_end[TERN_CLASSES + 1];             //   not handed out yet start, and its end
    char *mini, *mini_end;                         // a slab shared by classes' first 4KB each
} tern_heap;
_Static_assert(sizeof(tern_heap) <= ((size_t)8 << 10), "a thread's heap sits below its thread block (TERN_TB_AT)");

// Finding the current thread's heap: all Tern code runs on stacks Tern allocates,
// each aligned to TERN_STACK, with the thread's heap at the bottom. Masking the frame
// pointer gives the heap in two instructions: no thread-local storage lookup and no
// heap pointer occupying a register across calls. A guard page sits between them.
// Portable builds (TERN_PORTABLE) keep the heap pointer in thread-local storage
// instead, so Tern code can also run on threads Tern didn't create (a host app's
// threads, when Tern is a library) and on platforms with no control over stacks.
#define TERN_STACK_GUARD ((size_t)32 << 10)       // heap + guard page at the bottom
#ifdef TERN_PORTABLE
static __thread tern_heap *tern_heap_tls;
__attribute__((noinline)) static tern_heap *tern_heap_attach(void);
static inline tern_heap *tern_me(void) {
    tern_heap *h = tern_heap_tls;
    return TERN_LIKELY(h != NULL) ? h : tern_heap_attach();
}
#else
static inline tern_heap *tern_me(void) {
    return (tern_heap *)((uintptr_t)__builtin_frame_address(0) & ~(uintptr_t)(TERN_STACK - 1));
}
#endif

__attribute__((noreturn, cold)) static void tern_oom(void) { fprintf(stderr, "out of memory\n"); exit(3); }

// ---------------------------------------------------------------- the heap region
// Every heap block lives in one reserved address range, and a reference stored inside a
// struct or an array is an offset into it (a tern_ref). Locals keep full pointers. Offset
// 0 holds the one immortal empty array shared by every type, so zeroed memory reads as `[]`.
// The region sits at a fixed address, so decoding is one add with a constant and the
// compiler knows decoded pointers are never null. It is reserved as big as the OS allows
// (up to 16TB: pages cost nothing until they're used).
#ifdef __wasm__
#define TERN_COMPACT_REFS 1           // (wasm32: all of memory is below 4GB)
#endif
#ifndef TERN_PORTABLE
static size_t tern_region_size_v;
#define TERN_REGION_SIZE tern_region_size_v
#define tern_base ((char *)0x200000000000ull)
#elif defined(__wasm__)
// On wasm32 all memory is below 4GB anyway: the region simply grows with the linear
// memory. The base is a static object, the empty array itself: its address is a link-time
// constant, so decoding needs no load (a base held in a variable had to be reloaded after
// every store, which might have changed it). Decoding adds integers (tern_dec): blocks
// below it (string literals in the data section) get offsets that wrap around, and decode
// back correctly, since wasm32 addresses are computed modulo 2^32.
// (16 bytes: the empty string is this object too, and C reads its bytes after the
// header as a NUL-terminated string)
__attribute__((aligned(16))) static int32_t tern_wasm_base[4] = { -1, 0, 0, 0 };   // rc immortal, len 0
static size_t tern_region_size_v, tern_slab_area_v;
#define tern_base ((char *)tern_wasm_base)
#define TERN_REGION_SIZE tern_region_size_v
#define TERN_SLAB_AREA tern_slab_area_v
#else
// Portable builds place the region wherever the OS allows (iOS and Android limit
// address space, so it shrinks until a reservation succeeds).
static char *tern_base_v;
static size_t tern_region_size_v, tern_slab_area_v;
#define tern_base tern_base_v
#define TERN_REGION_SIZE tern_region_size_v
#define TERN_SLAB_AREA tern_slab_area_v
#endif
// Big blocks are taken upward from the bottom (the last one can grow in place: tern_region_extend),
// slabs of small blocks downward from the top, so either kind can use the whole region.
static size_t tern_region_top = TERN_SLAB;
static size_t tern_slab_low;

// A stored reference: a 64-bit byte offset, so the heap grows as far as the machine lets
// it, as in Go and Rust. (TERN_COMPACT_REFS, wasm's: 32 bits in 8-byte units, which reach
// 32GB and save 4 bytes per stored reference.)
#ifndef TERN_COMPACT_REFS
typedef uint64_t tern_ref;
static inline void *tern_dec(tern_ref r) { return tern_base + r; }
static inline tern_ref tern_enc(const void *p) { return (tern_ref)((const char *)p - tern_base); }
#else
typedef uint32_t tern_ref;
// (integer arithmetic, not `tern_base + off`: on wasm tern_base is a 16-byte static object,
// and C pointer arithmetic past an object is undefined. clang marks such an add `inbounds`,
// and LLVM then takes every decoded offset to be at most 16: ConstraintElimination folded
// live bounds checks to "always out of bounds" (a 600-byte struct in an array, std re).)
static inline void *tern_dec(tern_ref r) { return (void *)((uintptr_t)tern_base + (uintptr_t)((uint64_t)r << 3)); }
static inline tern_ref tern_enc(const void *p) { return (tern_ref)((uint64_t)((uintptr_t)p - (uintptr_t)tern_base) >> 3); }
#endif
// a reference as an integer, whatever its width (a key for tables of blocks: locals.h)
static inline uint64_t tern_ref_bits(tern_ref r) { uint64_t v = 0; memcpy(&v, &r, sizeof r); return v; }

#ifdef __wasm__
// wasm: slabs and big blocks share one bump pointer in memory Tern grows itself
// (memory.grow, in chunks of at least 1MB). Memory only grows, so every block lies
// above tern_base (32-bit offsets always fit), and fresh pages are zero, like fresh
// mmap pages. malloc grows memory too; a chunk simply starts wherever memory ends.
static char *tern_wcur, *tern_wend;
static int tern_wlock;                   // wasm threads share the linear memory
static inline void tern_lock(int *l);
static inline void tern_unlock(int *l);
static void *tern_grow_locked(size_t bytes);
static void *tern_grow(size_t bytes) {
    tern_lock(&tern_wlock);
    void *p = tern_grow_locked(bytes);
    tern_unlock(&tern_wlock);
    return p;
}
static void *tern_grow_locked(size_t bytes) {
    bytes = (bytes + 15) & ~(size_t)15;
    if ((size_t)(tern_wend - tern_wcur) < bytes) {
        size_t pages = (bytes + 65535) >> 16;
        if (pages < 16) pages = 16;
        size_t old = __builtin_wasm_memory_grow(0, pages);
        if (old == (size_t)-1) tern_oom();
        char *start = (char *)(old << 16);
        if (start != tern_wend) tern_wcur = start;
        tern_wend = start + (pages << 16);
    }
    void *p = tern_wcur;
    tern_wcur += bytes;
    return p;
}
static void *tern_region_take(size_t bytes) { return tern_grow(bytes); }
// grow the block ending at `end` in place, if nothing was allocated after it
static bool tern_region_extend(char *end, size_t extra) {
    tern_lock(&tern_wlock);
    bool ok = end == tern_wcur;
    if (ok && (size_t)(tern_wend - tern_wcur) < extra) {
        size_t pages = (extra - (size_t)(tern_wend - tern_wcur) + 65535) >> 16;
        ok = (char *)(__builtin_wasm_memory_size(0) << 16) == tern_wend &&       // nothing grew memory since
             __builtin_wasm_memory_grow(0, pages) != (size_t)-1;
        if (ok) tern_wend += pages << 16;
    }
    if (ok) tern_wcur += extra;
    tern_unlock(&tern_wlock);
    return ok;
}
static void tern_warm_big_drop(void);
static char *tern_slab_take(void) { tern_warm_big_drop(); return (char *)tern_grow(TERN_SLAB); }
static void tern_region_init(void) {
    tern_region_size_v = tern_slab_area_v = (size_t)4 << 30;
}
#else
// Once the region is full (big blocks from below have met slabs from above), 64-bit
// references go on in arenas mapped anywhere: a reference is an offset from the region's
// base, and any address has one. (The region stays small, as reserving terabytes up front
// cost every program ~10ms of kernel work at start and exit, and 32GB still ~40us of a 1.4ms
// run.) With 32-bit references, full
// is out of memory.
#ifdef _WIN32
// Windows: the region is only reserved; memory is committed 1MB at a time as either side grows
// into it (committing costs a call, and what's committed counts against the machine's limit).
#define TERN_COMMIT_STEP ((size_t)1 << 20)
static size_t tern_com_top, tern_com_low;
static int tern_com_lock;
static inline void tern_lock(int *l);
static inline void tern_unlock(int *l);
__attribute__((noinline)) static void tern_commit_slow(size_t off, bool up) {
    tern_lock(&tern_com_lock);
    if (up && off > tern_com_top) {
        size_t to = (off + TERN_COMMIT_STEP - 1) & ~(TERN_COMMIT_STEP - 1);
        if (to > TERN_REGION_SIZE) to = TERN_REGION_SIZE;
        tern_w_commit(tern_base + tern_com_top, tern_base + to);
        __atomic_store_n(&tern_com_top, to, __ATOMIC_RELEASE);
    } else if (!up && off < tern_com_low) {
        size_t to = off & ~(TERN_COMMIT_STEP - 1);
        tern_w_commit(tern_base + to, tern_base + tern_com_low);
        __atomic_store_n(&tern_com_low, to, __ATOMIC_RELEASE);
    }
    tern_unlock(&tern_com_lock);
}
#define TERN_COMMIT_UP(end) ((end) > __atomic_load_n(&tern_com_top, __ATOMIC_ACQUIRE) ? tern_commit_slow(end, true) : (void)0)
#define TERN_COMMIT_DOWN(at) ((at) < __atomic_load_n(&tern_com_low, __ATOMIC_ACQUIRE) ? tern_commit_slow(at, false) : (void)0)
#else
#define TERN_COMMIT_UP(end) ((void)0)
#define TERN_COMMIT_DOWN(at) ((void)0)
#endif
#ifndef TERN_COMPACT_REFS
#define TERN_ARENA ((size_t)64 << 30)
static char *tern_arena_cur, *tern_arena_end;
#ifdef _WIN32
static char *tern_arena_com;             // committed up to here
#endif
static int tern_arena_lock;
static inline void tern_lock(int *l);
static inline void tern_unlock(int *l);
static void *tern_arena_take(size_t bytes) {
    tern_lock(&tern_arena_lock);
    if ((size_t)(tern_arena_end - tern_arena_cur) < bytes) {
        size_t sz = bytes > TERN_ARENA ? (bytes + 16383) & ~(size_t)16383 : TERN_ARENA;
#ifdef _WIN32
        char *p = (char *)tern_w_reserve(sz);
        if (!p) tern_oom();
        tern_arena_com = p;
#else
        char *p = (char *)mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (p == (char *)MAP_FAILED) tern_oom();
#endif
        tern_arena_cur = p; tern_arena_end = p + sz;      // (a rest too small for this stays unused)
    }
    void *r = tern_arena_cur;
    tern_arena_cur += (bytes + 15) & ~(size_t)15;
#ifdef _WIN32
    if (tern_arena_cur > tern_arena_com) {
        char *to = tern_arena_cur + TERN_COMMIT_STEP < tern_arena_end ? tern_arena_cur + TERN_COMMIT_STEP : tern_arena_end;
        tern_w_commit(tern_arena_com, to);
        tern_arena_com = to;
    }
#endif
    tern_unlock(&tern_arena_lock);
    return r;
}
#define TERN_REGION_FULL(bytes) return tern_arena_take(bytes)
#else
#define TERN_REGION_FULL(bytes) tern_oom()
#endif
// (Each side moves its end, then looks at the other one's: sequentially consistent, so of two
// takes that cross, at least one sees it, and leaves what it took for an arena.)
static void *tern_region_take(size_t bytes) {
    size_t off = __atomic_fetch_add(&tern_region_top, bytes, __ATOMIC_SEQ_CST);
    if (TERN_UNLIKELY(off + bytes > __atomic_load_n(&tern_slab_low, __ATOMIC_SEQ_CST))) TERN_REGION_FULL(bytes);
    TERN_COMMIT_UP(off + bytes);
    return tern_base + off;
}

// The same, starting on a page (16KB, the largest pages we meet): what is skipped to get there comes before the
// block, so it can still grow in place at its end.
static void *tern_region_take_paged(size_t bytes) {
    size_t was = __atomic_load_n(&tern_region_top, __ATOMIC_SEQ_CST), off;
    do off = (was + 16383) & ~(size_t)16383;
    while (!__atomic_compare_exchange_n(&tern_region_top, &was, off + bytes, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    if (TERN_UNLIKELY(off + bytes > __atomic_load_n(&tern_slab_low, __ATOMIC_SEQ_CST))) TERN_REGION_FULL(bytes);
    TERN_COMMIT_UP(off + bytes);
    return tern_base + off;
}

// grow the block ending at `end` in place, if it is the last block taken from the region
static bool tern_region_extend(char *end, size_t extra) {
    size_t off = (size_t)(end - tern_base);
    if (off + extra > __atomic_load_n(&tern_slab_low, __ATOMIC_SEQ_CST)) return false;
    if (!__atomic_compare_exchange_n(&tern_region_top, &off, off + extra, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return false;
    // (crossed the slabs: refuse. What it took is left unused; the region is full now, and
    // what comes next comes from an arena)
    if (off + extra > __atomic_load_n(&tern_slab_low, __ATOMIC_SEQ_CST)) return false;
    TERN_COMMIT_UP(off + extra);
    return true;
}

static void tern_warm_big_drop(void);
static char *tern_slab_take(void) {
    tern_warm_big_drop();                // fresh memory: see tern_warm_big
    size_t off = __atomic_sub_fetch(&tern_slab_low, TERN_SLAB, __ATOMIC_SEQ_CST);
    if (TERN_UNLIKELY((int64_t)off < (int64_t)__atomic_load_n(&tern_region_top, __ATOMIC_SEQ_CST))) TERN_REGION_FULL(TERN_SLAB);
    TERN_COMMIT_DOWN(off);
    return tern_base + off;
}

static void tern_region_init(void) {
#ifdef _WIN32
    char *p = NULL;
    for (size_t sz = (size_t)32 << 30; sz >= ((size_t)256 << 20) && !p; sz /= 2)
        if ((p = (char *)tern_w_reserve(sz))) tern_region_size_v = sz;
    if (!p) {
        fprintf(stderr, "tern: couldn't reserve a heap region\n");
        exit(3);
    }
    tern_base_v = p;
    tern_com_low = tern_region_size_v;
    TERN_COMMIT_UP(TERN_SLAB);
#elif defined(TERN_PORTABLE)
    void *p = MAP_FAILED;
    for (size_t sz = (size_t)32 << 30; sz >= ((size_t)256 << 20) && p == MAP_FAILED; sz /= 2) {
        p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (p != MAP_FAILED) tern_region_size_v = sz;
    }
    if (p == MAP_FAILED) {
        fprintf(stderr, "tern: couldn't reserve a heap region\n");
        exit(3);
    }
    tern_base_v = (char *)p;
#else
    void *p = MAP_FAILED;
    size_t sz = (size_t)8 << 30;           // (a bigger reservation costs every run at exit: 32GB ~40us)
#ifndef TERN_COMPACT_REFS
    const char *rm = getenv("TERN_HEAP_REGION_MB");   // (smaller, to test the arenas that follow it)
    if (rm && atoi(rm) >= 4) sz = (size_t)atoi(rm) << 20;
#endif
    for (size_t first = sz; sz >= ((size_t)8 << 30) || sz == first; sz /= 2) {
        p = mmap(tern_base, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (p == (void *)tern_base) break;
        if (p != MAP_FAILED) munmap(p, sz);        // (placed elsewhere: try smaller)
        p = MAP_FAILED;
    }
    if (p == MAP_FAILED) {
        fprintf(stderr, "tern: couldn't reserve the heap region at %p\n", (void *)tern_base);
        exit(3);
    }
    tern_region_size_v = sz;
#endif
    tern_slab_low = TERN_REGION_SIZE;
    ((int32_t *)tern_base)[0] = -1;     // universal empty array: rc = immortal, len = 0
    ((uint32_t *)tern_base)[1] = 0;
}
#endif

// Big blocks (> 512 bytes) come from buckets shared by all threads, four sizes per
// power of two (1, 1.25, 1.5, and 1.75 times it), so at most a fifth of a block is
// slack rather than up to half. Freed big blocks give their pages back to the OS (after a
// spell on the warm list, below) and are reused by later requests.
#define TERN_BUCKETS (36 * 4)
static void *tern_big_free[TERN_BUCKETS];
static int tern_big_lock;
static inline void tern_lock(int *l);
static inline void tern_unlock(int *l);

static inline size_t tern_bucket_size(uint32_t b) { return (size_t)(4 + (b & 3)) << ((b >> 2) - 2); }
// the smallest bucket holding `bytes`
static inline uint32_t tern_bucket_for(size_t bytes) {
    if (bytes <= 1024) return 40;
    uint32_t e = 63 - (uint32_t)__builtin_clzll(bytes - 1);     // 2^e < bytes <= 2^(e+1)
    return e * 4 + (uint32_t)(((bytes - 1) >> (e - 2)) & 3) + 1;
}

// The last few freed big blocks stay warm (pages kept, up to TERN_WARM_BYTES in all) so a
// program that frees and reallocates the same size over and over (a copy-on-write snapshot
// per step, a buffer per request) reuses resident memory instead of faulting in fresh
// pages each time. A block leaving the warm list gives its pages back (tern_big_cool).
#define TERN_WARM 8
#define TERN_WARM_BYTES ((size_t)64 << 20)
static void *tern_warm[TERN_WARM];
static uint32_t tern_warm_b[TERN_WARM];
static uint32_t tern_nwarm;
static size_t tern_warm_bytes;
// One block over TERN_WARM_BYTES may stay warm too, for a program that makes and drops a
// 100MB array per step (Rust's and Go's allocators keep such blocks too). It cools as soon as
// the program needs other memory whose pages aren't resident (a fresh block or slab, or a
// cooled block from a free list), so it never raises the peak.
static void *tern_warm_big;
static uint32_t tern_warm_big_b;
static void tern_big_cool(void *p, size_t sz, bool now);
// fresh big memory is about to be taken: the oversized warm block gives its pages back first
static void tern_warm_big_drop(void) {
    if (!__atomic_load_n(&tern_warm_big, __ATOMIC_RELAXED)) return;
    tern_lock(&tern_big_lock);
    void *p = tern_warm_big;
    uint32_t b = tern_warm_big_b;
    tern_warm_big = NULL;
    tern_unlock(&tern_big_lock);
    if (!p) return;
    tern_big_cool(p, tern_bucket_size(b), false);
    tern_lock(&tern_big_lock);
    *(void **)p = tern_big_free[b];
    tern_big_free[b] = p;
    tern_unlock(&tern_big_lock);
}

// is a freed block of bucket b waiting (free list or warm list)? A growing array or string
// takes it instead of extending into fresh memory (arrays.h tern_block_extend). A racy read:
// a wrong answer only costs one copy or one fresh block.
static inline bool tern_big_waiting(uint32_t b) {
    if (b - TERN_TBIG_LO < TERN_TBIG_N && tern_me()->big[b - TERN_TBIG_LO]) return true;
    if (__atomic_load_n(&tern_big_free[b], __ATOMIC_RELAXED)) return true;
    if (__atomic_load_n(&tern_warm_big, __ATOMIC_RELAXED) && __atomic_load_n(&tern_warm_big_b, __ATOMIC_RELAXED) == b) return true;
    uint32_t n = __atomic_load_n(&tern_nwarm, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < n && i < TERN_WARM; i++)
        if (__atomic_load_n(&tern_warm_b[i], __ATOMIC_RELAXED) == b) return true;
    return false;
}

static void *tern_big_alloc(size_t bytes, uint32_t *bucket, bool *fresh) {
    uint32_t b = tern_bucket_for(bytes);
    if (b >= TERN_BUCKETS) tern_oom();
    *bucket = b;
    tern_heap *h = NULL;
    uint32_t li = b - TERN_TBIG_LO;
    if (li < TERN_TBIG_N) {                            // this thread's own list: no lock
        h = tern_me();
        void *q = h->big[li];
        if (TERN_LIKELY(q != NULL)) {
            h->big[li] = *(void **)q;
            h->big_bytes -= tern_bucket_size(b);
            *fresh = false;
            return q;
        }
    }
    tern_lock(&tern_big_lock);
    void *p = NULL;
    if (tern_warm_big && tern_warm_big_b == b) {
        p = tern_warm_big;
        tern_warm_big = NULL;
    }
    for (uint32_t i = tern_nwarm; !p && i-- > 0;) {     // newest first
        if (tern_warm_b[i] != b) continue;
        p = tern_warm[i];
        tern_warm_bytes -= tern_bucket_size(b);
        tern_nwarm--;
        for (uint32_t j = i; j < tern_nwarm; j++) { tern_warm[j] = tern_warm[j + 1]; tern_warm_b[j] = tern_warm_b[j + 1]; }
        break;
    }
    bool cold = false;
    if (!p) {
        p = tern_big_free[b];
        if (p) tern_big_free[b] = *(void **)p;
        cold = p != NULL;
        // take a few more for this thread's list while we hold the lock (room permitting)
        for (int k = 0; p && h && k < 3 && tern_big_free[b] && h->big_bytes + tern_bucket_size(b) <= TERN_LOCAL_BIG; k++) {
            void *q = tern_big_free[b];
            tern_big_free[b] = *(void **)q;
            *(void **)q = h->big[li];
            h->big[li] = q;
            h->big_bytes += tern_bucket_size(b);
        }
    }
    tern_unlock(&tern_big_lock);
    if (cold && tern_bucket_size(b) >= 65536) tern_warm_big_drop();     // (its pages were given back)
    *fresh = p == NULL;              // never-used region memory is already zero
    if (p) return p;
    size_t sz = tern_bucket_size(b);
    if (sz < 4096) return tern_region_take(sz);
    tern_warm_big_drop();
#ifndef __wasm__
    // From 1MB on, blocks start on a page: C code can map a file over such an array's pages, and nearly all of a
    // free one goes back to the OS. (Few enough of these are in use at once that the coloring below isn't missed.)
    if (sz >= ((size_t)1 << 20)) return tern_region_take_paged(sz);
#endif
    // Cache coloring: blocks of one bucket are a power-of-two-ish size apart, so their
    // first bytes (the header and refcount) would all map to the same few cache sets and
    // evict one another (an array of rows copied or freed touches every row's count).
    // Start each fresh block a few cache lines further on, round robin: up to 15 lines,
    // and at most a sixteenth of the block (4 colors at 4KB, 8 at 8KB, 16 from 16KB).
    static uint32_t color;
    size_t ncolors = sz >= 16384 ? 16 : sz / 1024;
    size_t pad = (size_t)(__atomic_fetch_add(&color, 1, __ATOMIC_RELAXED) % ncolors) * 64;
    return (char *)tern_region_take(sz + pad) + pad;
}

// give a free big block's pages back to the OS (called without the lock). now: a block its
// contents outgrew (that size won't be wanted again soon): its pages go at once.
static void tern_big_cool(void *p, size_t sz, bool now) {
#ifdef _WIN32
    if (sz >= 65536) {               // (as below: 4KB pages, and the block stays committed)
        char *lo = (char *)(((uintptr_t)p + 16384 + 4095) & ~(uintptr_t)4095), *hi = (char *)(((uintptr_t)p + sz) & ~(uintptr_t)4095);
        if (hi > lo && (now || sz >= ((size_t)1 << 20))) {
            VirtualFree(lo, (size_t)(hi - lo), MEM_DECOMMIT);
            tern_w_commit(lo, hi);
        } else if (hi > lo) VirtualAlloc(lo, (size_t)(hi - lo), MEM_RESET, PAGE_READWRITE);
    }
#elif defined(MADV_FREE) && !defined(__wasm__)
    if (sz >= 65536) {               // whole pages past the first 16KB (most blocks aren't page-aligned)
        uintptr_t lo = ((uintptr_t)p + 16384 + 16383) & ~(uintptr_t)16383, hi = ((uintptr_t)p + sz) & ~(uintptr_t)16383;
        // MADV_FREE lets the OS take the pages back only under memory pressure; until
        // then (always, on macOS) they count as resident. So an array that grew by
        // doubling would keep every size it outgrew. From 1MB up, and for every block
        // something outgrew, map fresh zero pages over them instead: they're gone at once
        // (about 40us per MB). (A map growing to 20,000 entries left ~2MB of its outgrown
        // 64KB-640KB tables resident: bench/tern/words' peak was 41MB to Rust's 40.)
        if (hi > lo && (now || sz >= ((size_t)1 << 20)))
            mmap((void *)lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED | MAP_NORESERVE, -1, 0);
        else if (hi > lo)
            madvise((void *)lo, hi - lo, MADV_FREE);
    }
#else
    (void)p; (void)sz; (void)now;
#endif
}

// Zero a reused big block. Writing zeros over a huge one makes all of it resident, though a
// program that asks for so much often uses little of it, or its pages were given back already.
// So from 64MB up, look at 16 of its pages: when most aren't resident, map fresh zero pages
// over it instead. (3GB, reused but hardly used: 300-430ms and all of it resident; now 0.1ms
// and nothing.) One that is resident gets the zeros: faulting it in again costs 2-3 times that.
static void tern_zero_big(void *p, size_t n) {
#if !defined(_WIN32) && !defined(__wasm__)
    if (TERN_UNLIKELY(n >= ((size_t)1 << 26))) {
        char *lo = (char *)(((uintptr_t)p + 16383) & ~(uintptr_t)16383), *hi = (char *)(((uintptr_t)p + n) & ~(uintptr_t)16383);
        size_t step = (size_t)(hi - lo) / 16 & ~(size_t)16383;
        int in = 0;
        for (int i = 0; i < 16; i++) {
            unsigned char v[4] = {1, 1, 1, 1};           // (one page, or four of 4KB; if it can't tell: resident)
            if (mincore(lo + (size_t)i * step, 16384, (void *)v) != 0 || v[0] & 1) in++;
        }
        if (in < 8 && mmap(lo, (size_t)(hi - lo), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED | MAP_NORESERVE, -1, 0) == (void *)lo) {
            memset(p, 0, (size_t)(lo - (char *)p));
            memset(hi, 0, (size_t)((char *)p + n - hi));
            return;
        }
    }
#endif
    memset(p, 0, n);
}

// warm = false: a block its contents outgrew (a string or array that moved to a bigger
// block). It skips the warm list: that size won't be wanted again, and a doubling string
// would otherwise keep every size it outgrew resident (words.tn: 103MB, Rust 42MB).
static void tern_big_release_ex(void *p, uint32_t b, bool warm) {
    size_t sz = tern_bucket_size(b);
    if (sz < 65536) {                // (no pages to give back: straight to a free list)
        if (b - TERN_TBIG_LO < TERN_TBIG_N) {
            tern_heap *h = tern_me();
            if (h->big_bytes + sz <= TERN_LOCAL_BIG) {
                *(void **)p = h->big[b - TERN_TBIG_LO];
                h->big[b - TERN_TBIG_LO] = p;
                h->big_bytes += sz;
                return;
            }
        }
        tern_lock(&tern_big_lock);
        *(void **)p = tern_big_free[b];
        tern_big_free[b] = p;
        tern_unlock(&tern_big_lock);
        return;
    }
    void *cold[TERN_WARM + 1];
    uint32_t cold_b[TERN_WARM + 1], ncold = 0;
    tern_lock(&tern_big_lock);
    if (!warm) {
        cold[ncold] = p; cold_b[ncold++] = b;
    } else if (sz > TERN_WARM_BYTES) {
        if (tern_warm_big) { cold[ncold] = tern_warm_big; cold_b[ncold++] = tern_warm_big_b; }
        tern_warm_big = p;
        tern_warm_big_b = b;
    } else {
        tern_warm[tern_nwarm] = p; tern_warm_b[tern_nwarm++] = b;   // (room: evictions keep nwarm < TERN_WARM)
        tern_warm_bytes += sz;
        while (tern_nwarm == TERN_WARM || tern_warm_bytes > TERN_WARM_BYTES) {   // the oldest cool off
            cold[ncold] = tern_warm[0]; cold_b[ncold++] = tern_warm_b[0];
            tern_warm_bytes -= tern_bucket_size(tern_warm_b[0]);
            tern_nwarm--;
            for (uint32_t j = 0; j < tern_nwarm; j++) { tern_warm[j] = tern_warm[j + 1]; tern_warm_b[j] = tern_warm_b[j + 1]; }
        }
    }
    tern_unlock(&tern_big_lock);
    for (uint32_t i = 0; i < ncold; i++) tern_big_cool(cold[i], tern_bucket_size(cold_b[i]), !warm);   // (!warm: just p)
    if (ncold == 0) return;
    tern_lock(&tern_big_lock);
    for (uint32_t i = 0; i < ncold; i++) { *(void **)cold[i] = tern_big_free[cold_b[i]]; tern_big_free[cold_b[i]] = cold[i]; }
    tern_unlock(&tern_big_lock);
}
static void tern_big_release(void *p, uint32_t b) { tern_big_release_ex(p, b, true); }

// os.release_memory(): the program has come to rest. What the warm list keeps for the next step goes back to
// the OS, and so do the free blocks whose pages it was only allowed to take (MADV_FREE, which macOS counts as ours).
static void tern_release_memory(void) {
    tern_warm_big_drop();
    void *l[TERN_WARM];
    uint32_t lb[TERN_WARM], n;
    tern_lock(&tern_big_lock);
    n = tern_nwarm;
    for (uint32_t i = 0; i < n; i++) { l[i] = tern_warm[i]; lb[i] = tern_warm_b[i]; }
    tern_nwarm = 0;
    tern_warm_bytes = 0;
    for (uint32_t i = 0; i < n; i++) { *(void **)l[i] = tern_big_free[lb[i]]; tern_big_free[lb[i]] = l[i]; }
    tern_unlock(&tern_big_lock);
    for (uint32_t b = tern_bucket_for(65536); b < TERN_BUCKETS; b++) {
        size_t sz = tern_bucket_size(b);
        tern_lock(&tern_big_lock);                          // (nobody can take one while its pages are swapped)
        void *all = tern_big_free[b];
        tern_big_free[b] = NULL;
        tern_unlock(&tern_big_lock);
        if (!all) continue;
        void *last = all;
        for (void *p = all; p; p = *(void **)p) { tern_big_cool(p, sz, true); last = p; }    // (its first 16KB stay)
        tern_lock(&tern_big_lock);
        *(void **)last = tern_big_free[b];
        tern_big_free[b] = all;
        tern_unlock(&tern_big_lock);
    }
}

static tern_block *tern_global[TERN_CLASSES + 1];  // batches any thread can take
static int tern_global_lock[TERN_CLASSES + 1];

static void tern_batch_init(void) {}

static void tern_give(size_t c, tern_block *head, tern_block *tail) {
    tern_lock(&tern_global_lock[c]);
    tail->batch = tern_global[c];
    tern_global[c] = head;
    tern_unlock(&tern_global_lock[c]);
}

static inline uint32_t tern_batch_n(size_t c) { return (uint32_t)((TERN_BATCH + tern_class_bytes(c) - 1) / tern_class_bytes(c)); }
static inline size_t tern_batch_bytes(size_t c) { return tern_batch_n(c) * tern_class_bytes(c); }

// keep the newest `keep` sealed batches of class c (best locality), give the rest to the global pool
static void tern_spill(tern_heap *h, size_t c, uint32_t keep) {
    tern_class *k = &h->cls[c];
    if (k->ncold <= keep) return;
    tern_block **link = &k->cold;
    for (uint32_t i = 0; i < keep; i++) link = &(*link)->batch;
    tern_block *give = *link, *give_tail = give;
    while (give_tail->batch) give_tail = give_tail->batch;
    *link = NULL;
    h->cold_bytes -= (k->ncold - keep) * tern_batch_bytes(c);
    k->ncold = keep;
    tern_give(c, give, give_tail);
}

// the hot list just reached a full batch: seal it, and spill old batches if we hoard
__attribute__((noinline)) static void tern_seal(tern_class *k, size_t c) {
    tern_heap *h = (tern_heap *)(k - c);           // (cls is the heap's first field)
    if (k->room < 0) {                             // a new heap (zeroed): the first free of this class
        k->room = (int32_t)tern_batch_n(c) - 1;
        return;
    }
    tern_block *b = k->hot;
    b->batch = k->cold;
    k->cold = b;
    k->hot = NULL;
    k->room = (int32_t)tern_batch_n(c);
    k->ncold++;
    h->cold_bytes += tern_batch_bytes(c);
    if (h->cold_bytes <= TERN_LOCAL_BYTES) return;
    for (size_t i = TERN_MIN_CLASS; i <= TERN_CLASSES; i++)     // every class keeps its newest half
        tern_spill(h, i, i == c ? (k->ncold + 1) / 2 : h->cls[i].ncold / 2);
}

// give every sealed batch to the global pool (a worker about to sleep)
static void tern_heap_flush(tern_heap *h) {
    for (size_t c = TERN_MIN_CLASS; c <= TERN_CLASSES; c++) {
        tern_class *k = &h->cls[c];
        if (!k->cold) continue;
        tern_block *tail = k->cold;
        while (tail->batch) tail = tail->batch;
        tern_give(c, k->cold, tail);
        k->cold = NULL;
        k->ncold = 0;
    }
    h->cold_bytes = 0;
    if (!h->big_bytes) return;
    tern_lock(&tern_big_lock);
    for (uint32_t i = 0; i < TERN_TBIG_N; i++)
        while (h->big[i]) {
            void *p = h->big[i];
            h->big[i] = *(void **)p;
            *(void **)p = tern_big_free[TERN_TBIG_LO + i];
            tern_big_free[TERN_TBIG_LO + i] = p;
        }
    tern_unlock(&tern_big_lock);
    h->big_bytes = 0;
}

__attribute__((noinline)) static void *tern_alloc_slow(tern_heap *h, size_t c) {
    tern_class *k = &h->cls[c];
    tern_block *b = k->cold;
    if (b) {
        k->cold = b->batch;
        k->ncold--;
        h->cold_bytes -= tern_batch_bytes(c);
    } else {
        if (__atomic_load_n(&tern_global[c], __ATOMIC_RELAXED)) {
            tern_lock(&tern_global_lock[c]);
            b = tern_global[c];
            if (b) tern_global[c] = b->batch;
            tern_unlock(&tern_global_lock[c]);
        }
        if (!b) {
            // Carve the class's newest 64KB slab 4KB at a time: those blocks become the hot
            // list, in address order. Linking a whole slab at once wrote to every page of it,
            // so a thread that used a size class for a few blocks kept 64KB of it resident:
            // a web server's 9 threads held 18MB of slabs for 0.1MB of live small blocks.
            size_t sz = tern_class_bytes(c);
            char *mem = h->fresh[c];
            if (!mem || mem + sz > h->fresh_end[c]) {
                // The class's next 4KB, from a slab the thread's classes share: a program using
                // a few blocks each of many sizes (literals at start-up: ten classes in
                // bench/tern/words) touched a 16KB page per class with a slab per class. The
                // first such slab is the region's first 64KB (big blocks start above it), on the
                // page the empty value already occupies: a small program touches one end of the
                // region, not both (each end cost pages and page-table pages).
                if (!h->mini || h->mini + sz > h->mini_end) {
#ifndef __wasm__                                   // (wasm: tern_base is memory's start, C's data)
                    static int first_taken;
                    if (!__atomic_exchange_n(&first_taken, 1, __ATOMIC_ACQ_REL)) {
                        h->mini = tern_base + 64;
                        h->mini_end = tern_base + TERN_SLAB;
                    } else
#endif
                    {
                        h->mini = tern_slab_take();
                        h->mini_end = h->mini + TERN_SLAB;
                    }
                }
                // The piece runs to the next 4KB boundary (or the slab's end). wasm's slabs are
                // only 16-byte aligned (tern_grow), so a slab's first piece may be shorter than
                // one block: then the block runs past the boundary, and the next piece starts
                // after it. (Ending the piece at the boundary anyway handed that block's tail to
                // another class too: two live blocks overlapped, and wasm programs crashed.)
                // A class's first piece is only 1KB: most classes a program touches at start-up
                // hold a few blocks (a flag parser's: nine classes, 3 pages at 4KB each).
                mem = h->mini;
                size_t carve = h->fresh[c] ? TERN_CARVE : TERN_CARVE / 4;
                char *cut = (char *)(((uintptr_t)mem + carve) & ~(uintptr_t)(carve - 1));
                if (cut > h->mini_end) cut = h->mini_end;
                if (cut < mem + sz) cut = mem + sz;
                h->mini = cut;
                h->fresh_end[c] = mem + (size_t)(cut - mem) / sz * sz;
            }
            char *end = (char *)(((uintptr_t)mem + TERN_CARVE) & ~(uintptr_t)(TERN_CARVE - 1));
            if (end > h->fresh_end[c]) end = h->fresh_end[c];
            size_t n = (size_t)(end - mem + sz - 1) / sz;      // blocks starting before end (at least 1)
            if (n == 0) n = 1;
            tern_block *head = NULL;
            for (size_t i = n; i-- > 1;) {
                tern_block *x = (tern_block *)(mem + i * sz);
                x->next = head;
                head = x;
            }
            h->fresh[c] = mem + n * sz;
            k->hot = head;
            k->room = (int32_t)(tern_batch_n(c) - (n - 1));
            return mem;
        }
    }
    k->hot = b->next;
    k->room = 1;
    return b;
}

static inline void *tern_alloc_class(size_t c) {
    TERN_COUNT(tern_n_alloc);
    tern_heap *h = tern_me();
    tern_class *k = &h->cls[c];
    tern_block *b = k->hot;
    if (TERN_LIKELY(b != NULL)) { k->hot = b->next; k->room++; return b; }
    return tern_alloc_slow(h, c);
}

static inline void tern_free_class(void *p, size_t c) {
    TERN_COUNT(tern_n_free);
    tern_class *k = &tern_me()->cls[c];
    tern_block *b = (tern_block *)p;
    b->next = k->hot;
    k->hot = b;
    if (TERN_UNLIKELY(--k->room <= 0)) tern_seal(k, c);
}

#ifdef TERN_PORTABLE
// A thread's first allocation creates its heap. When the thread ends, its free blocks
// go to the global pool so other threads reuse them.
#ifndef TERN_NO_THREADS
static pthread_key_t tern_heap_key;
static void tern_heap_detach(void *arg) {
    tern_heap *h = (tern_heap *)arg;
    for (size_t c = TERN_MIN_CLASS; c <= TERN_CLASSES; c++) {
        tern_class *k = &h->cls[c];
        if (k->hot) {                        // the partial hot list becomes one more batch
            tern_give(c, k->hot, k->hot);
            k->hot = NULL;
        }
    }
    tern_heap_flush(h);
    free(h);
}
static pthread_once_t tern_heap_once = PTHREAD_ONCE_INIT;
static void tern_heap_key_init(void) { pthread_key_create(&tern_heap_key, tern_heap_detach); }
#endif
__attribute__((noinline)) static tern_heap *tern_heap_attach(void) {
    tern_heap *h = (tern_heap *)calloc(1, sizeof(tern_heap));
    if (!h) tern_oom();
#ifndef TERN_NO_THREADS
    pthread_once(&tern_heap_once, tern_heap_key_init);
    pthread_setspecific(tern_heap_key, h);
#endif
    tern_heap_tls = h;
    return h;
}
#endif
