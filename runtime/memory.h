// Tern runtime: the heap region, compressed references, and the per-thread allocator.
// ---------------------------------------------------------------- memory
// Small blocks (<= 512 bytes, in 8-byte size classes): each thread keeps a LIFO free
// list per class (the fast path: a pop or a push, no locks, no atomics). Every 32KB of
// frees, the list is sealed into a batch; batches stack up per thread, and once a
// thread holds more than 8MB of free batches in a class, the older half moves to a
// global pool in O(1) chunks. So memory one thread frees is reused by any other
// thread, and peak memory stays at the program's real peak. A stack of stacks keeps
// exact LIFO order, so freed structures are rebuilt in the same memory layout.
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

#define TERN_SMALL 512
#define TERN_CLASSES (TERN_SMALL / 8)
#define TERN_SLAB ((size_t)64 << 10)
#define TERN_BATCH 4096                            // blocks per batch
#define TERN_LOCAL_BYTES ((size_t)4 << 20)       // free memory a thread keeps per class
typedef struct tern_block {
    struct tern_block *next;                       // next free block
    struct tern_block *batch;                      // (first block of a batch) next batch
} tern_block;                                      // blocks are >= 16 bytes, so both fit
typedef struct {
    tern_block *hot;                               // current free list (same cache line as its count)
    uint32_t nhot, ncold;
    tern_block *cold;                              // stack of sealed batches
} tern_class;
typedef struct tern_heap { tern_class cls[TERN_CLASSES + 1]; } tern_heap;

// Finding the current thread's heap: all Tern code runs on stacks Tern allocates,
// each aligned to TERN_STACK, with the thread's heap at the bottom. Masking the frame
// pointer gives the heap in two instructions: no thread-local storage lookup and no
// heap pointer occupying a register across calls. A guard page sits between them.
// Portable builds (TERN_PORTABLE) keep the heap pointer in thread-local storage
// instead, so Tern code can also run on threads Tern didn't create (a host app's
// threads, when Tern is a library) and on platforms with no control over stacks.
#define TERN_STACK ((size_t)64 << 20)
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
// Every array lives in one reserved 32GB address range, so an array reference stored
// inside a struct or another array can be a 32-bit offset in 8-byte units ("compressed
// pointers", as in the JVM and V8). Locals keep full pointers. Offset 0 holds the one
// immortal empty array shared by every type, so zeroed memory reads as `[]`.
// The region sits at a fixed address, so decoding is one add with a constant and the
// compiler knows decoded pointers are never null.
#ifndef TERN_PORTABLE
#define TERN_REGION_SIZE ((size_t)32 << 30)
#define TERN_SLAB_AREA ((size_t)16 << 30)       // slabs below 16GB, big blocks above
#define tern_base ((char *)0x200000000000ull)
#else
// Portable builds place the region wherever the OS allows (iOS and Android limit
// address space, so it shrinks until a reservation succeeds). On wasm32 all memory
// is below 4GB anyway: the region simply grows with the linear memory.
static char *tern_base_v;
static size_t tern_region_size_v, tern_slab_area_v;
#define tern_base tern_base_v
#define TERN_REGION_SIZE tern_region_size_v
#define TERN_SLAB_AREA tern_slab_area_v
#endif
static size_t tern_region_top;
static size_t tern_slab_top = TERN_SLAB;

static inline void *tern_dec(uint32_t r) { return tern_base + ((uint64_t)r << 3); }
static inline uint32_t tern_enc(const void *p) { return (uint32_t)((uint64_t)((const char *)p - tern_base) >> 3); }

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
static char *tern_slab_take(void) { return (char *)tern_grow(TERN_SLAB); }
static void tern_region_init(void) {
    tern_base = (char *)tern_grow(16);
    tern_region_size_v = tern_slab_area_v = (size_t)4 << 30;
    ((int32_t *)tern_base)[0] = -1;     // universal empty array: rc = immortal, len = 0
    ((uint32_t *)tern_base)[1] = 0;
}
#else
static void *tern_region_take(size_t bytes) {
    size_t off = __atomic_fetch_add(&tern_region_top, bytes, __ATOMIC_RELAXED);
    if (TERN_UNLIKELY(off + bytes > TERN_REGION_SIZE)) tern_oom();
    return tern_base + off;
}

// grow the block ending at `end` in place, if it is the last block taken from the region
static bool tern_region_extend(char *end, size_t extra) {
    size_t off = (size_t)(end - tern_base);
    if (off + extra > TERN_REGION_SIZE) return false;
    return __atomic_compare_exchange_n(&tern_region_top, &off, off + extra, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

static char *tern_slab_take(void) {
    size_t off = __atomic_fetch_add(&tern_slab_top, TERN_SLAB, __ATOMIC_RELAXED);
    if (TERN_UNLIKELY(off + TERN_SLAB > TERN_SLAB_AREA)) tern_oom();
    return tern_base + off;
}

static void tern_region_init(void) {
#ifdef TERN_PORTABLE
    void *p = MAP_FAILED;
    for (size_t sz = (size_t)32 << 30; sz >= ((size_t)256 << 20) && p == MAP_FAILED; sz /= 2) {
        p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (p != MAP_FAILED) { tern_region_size_v = sz; tern_slab_area_v = sz / 2; }
    }
    if (p == MAP_FAILED) {
        fprintf(stderr, "tern: couldn't reserve a heap region\n");
        exit(3);
    }
    tern_base_v = (char *)p;
#else
    void *p = mmap(tern_base, TERN_REGION_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p != (void *)tern_base) {
        fprintf(stderr, "tern: couldn't reserve the heap region at %p\n", (void *)tern_base);
        exit(3);
    }
#endif
    tern_region_top = TERN_SLAB_AREA;
    ((int32_t *)tern_base)[0] = -1;     // universal empty array: rc = immortal, len = 0
    ((uint32_t *)tern_base)[1] = 0;
}
#endif

// Big blocks (> 512 bytes) come from buckets shared by all threads, four sizes per
// power of two (1, 1.25, 1.5, and 1.75 times it), so at most a fifth of a block is
// slack rather than up to half. Freed big blocks give their pages back to the OS and
// are reused by later requests.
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

static void *tern_big_alloc(size_t bytes, uint32_t *bucket, bool *fresh) {
    uint32_t b = tern_bucket_for(bytes);
    if (b >= TERN_BUCKETS) tern_oom();
    *bucket = b;
    tern_lock(&tern_big_lock);
    void *p = tern_big_free[b];
    if (p) tern_big_free[b] = *(void **)p;
    tern_unlock(&tern_big_lock);
    *fresh = p == NULL;              // never-used region memory is already zero
    return p ? p : tern_region_take(tern_bucket_size(b));
}

static void tern_big_release(void *p, uint32_t b) {
    size_t sz = tern_bucket_size(b);
#if defined(MADV_FREE) && !defined(__wasm__)
    if (sz >= 65536) {               // whole pages past the first 16KB (blocks aren't page-aligned)
        uintptr_t lo = ((uintptr_t)p + 16384 + 16383) & ~(uintptr_t)16383, hi = ((uintptr_t)p + sz) & ~(uintptr_t)16383;
        // MADV_FREE lets the OS take the pages back only under memory pressure; until
        // then (always, on macOS) they count as resident. So an array that grew by
        // doubling would keep every size it outgrew. From 1MB up, map fresh zero pages
        // over them instead: they're gone at once (about 40us per MB; such frees are rare).
        if (hi > lo && sz >= ((size_t)1 << 20))
            mmap((void *)lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED | MAP_NORESERVE, -1, 0);
        else if (hi > lo)
            madvise((void *)lo, hi - lo, MADV_FREE);
    }
#endif
    tern_lock(&tern_big_lock);
    *(void **)p = tern_big_free[b];
    tern_big_free[b] = p;
    tern_unlock(&tern_big_lock);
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

// the hot list just reached a full batch: seal it, and spill old batches if we hoard
__attribute__((noinline)) static void tern_seal(tern_class *k, size_t c) {
    tern_block *b = k->hot;
    b->batch = k->cold;
    k->cold = b;
    k->hot = NULL;
    k->nhot = 0;
    uint32_t keep = (uint32_t)(TERN_LOCAL_BYTES / (TERN_BATCH * c * 8));
    if (keep < 2) keep = 2;
    if (++k->ncold < 2 * keep) return;
    // keep the newest half (best locality), hand the older half to the global pool
    tern_block *keep_tail = k->cold;
    for (uint32_t i = 1; i < keep; i++) keep_tail = keep_tail->batch;
    tern_block *give = keep_tail->batch, *give_tail = give;
    while (give_tail->batch) give_tail = give_tail->batch;
    keep_tail->batch = NULL;
    k->ncold = keep;
    tern_give(c, give, give_tail);
}

// give every sealed batch to the global pool (a worker about to sleep)
static void tern_heap_flush(tern_heap *h) {
    for (size_t c = 2; c <= TERN_CLASSES; c++) {
        tern_class *k = &h->cls[c];
        if (!k->cold) continue;
        tern_block *tail = k->cold;
        while (tail->batch) tail = tail->batch;
        tern_give(c, k->cold, tail);
        k->cold = NULL;
        k->ncold = 0;
    }
}

__attribute__((noinline)) static void *tern_alloc_slow(tern_heap *h, size_t c) {
    tern_class *k = &h->cls[c];
    tern_block *b = k->cold;
    if (b) {
        k->cold = b->batch;
        k->ncold--;
    } else {
        if (__atomic_load_n(&tern_global[c], __ATOMIC_RELAXED)) {
            tern_lock(&tern_global_lock[c]);
            b = tern_global[c];
            if (b) tern_global[c] = b->batch;
            tern_unlock(&tern_global_lock[c]);
        }
        if (!b) {   // carve a fresh 64KB slab: its blocks become the hot list, in address order
            size_t sz = c * 8, n = TERN_SLAB / sz;
            char *mem = tern_slab_take();
            tern_block *head = NULL;
            for (size_t i = n; i-- > 1;) {
                tern_block *x = (tern_block *)(mem + i * sz);
                x->next = head;
                head = x;
            }
            k->hot = head;
            k->nhot = (uint32_t)(n - 1);   // may exceed a batch; the next free seals it
            return mem;
        }
    }
    k->hot = b->next;
    k->nhot = TERN_BATCH - 1;
    return b;
}

static inline void *tern_alloc_class(size_t c) {
    TERN_COUNT(tern_n_alloc);
    tern_heap *h = tern_me();
    tern_class *k = &h->cls[c];
    tern_block *b = k->hot;
    if (TERN_LIKELY(b != NULL)) { k->hot = b->next; k->nhot--; return b; }
    return tern_alloc_slow(h, c);
}

static inline void tern_free_class(void *p, size_t c) {
    TERN_COUNT(tern_n_free);
    tern_class *k = &tern_me()->cls[c];
    tern_block *b = (tern_block *)p;
    b->next = k->hot;
    k->hot = b;
    if (TERN_UNLIKELY(++k->nhot >= TERN_BATCH)) tern_seal(k, c);
}

#ifdef TERN_PORTABLE
// A thread's first allocation creates its heap. When the thread ends, its free blocks
// go to the global pool so other threads reuse them.
#ifndef TERN_NO_THREADS
static pthread_key_t tern_heap_key;
static void tern_heap_detach(void *arg) {
    tern_heap *h = (tern_heap *)arg;
    for (size_t c = 2; c <= TERN_CLASSES; c++) {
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
