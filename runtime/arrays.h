// Tern runtime: array block headers: refcounts, size classes, and capacities.
// ---------------------------------------------------------------- array blocks
// Every array starts with an 8-byte header: { int32 rc; uint32 len }.
// The rc word packs three things so no capacity field is needed:
//   bit 31      immortal (never freed): the shared empty array, or a saturated count
//   bits 24-30  size class: the block is class*8 bytes, which implies the capacity;
//               0 means a big block whose capacity is stored in the 8 bytes before it
//   bits 0-23   reference count (at 16M sharers the array just becomes immortal)
#define TERN_RC_MASK 0x00FFFFFF
typedef struct { int32_t rc; uint32_t len; } tern_hdr;

// (step: 8 keeps the contents 8-byte aligned; 4 for strings and arrays of 4-aligned elements)
static inline __attribute__((always_inline)) void *tern_block_new_s(size_t bytes, int64_t cap, bool zero, size_t step) {
    tern_hdr *a;
    // (the rounded size decides: 508 bytes in 8-byte steps is 512, past the last class, whose
    // number would spill into the header's immortal bit; [f32] of 125 asks for 508)
    size_t rounded = (bytes + step - 1) & ~(step - 1);
    if (TERN_LIKELY(rounded <= TERN_SMALL)) {
        size_t c = rounded / TERN_GRAN;
        if (c < TERN_MIN_CLASS) c = TERN_MIN_CLASS;
        a = (tern_hdr *)tern_alloc_class(c);
        a->rc = (int32_t)((c << 24) | 1);
        if (zero) memset(a + 1, 0, bytes - sizeof(tern_hdr));
    } else {
        if (TERN_UNLIKELY(cap > (int64_t)UINT32_MAX)) tern_panic(0, "array too large (over 4 billion elements)");
        TERN_COUNT(tern_n_alloc);
        uint32_t bucket;
        bool fresh;
        uint32_t *pre = (uint32_t *)tern_big_alloc(bytes + 8, &bucket, &fresh);
        pre[0] = (uint32_t)cap;         // capacity and bucket live in the 8 bytes before the header
        pre[1] = bucket;
        a = (tern_hdr *)(pre + 2);
        a->rc = 1;
        if (zero && !fresh) memset(a + 1, 0, bytes - sizeof(tern_hdr));
    }
    a->len = 0;
    return a;
}
static inline void *tern_block_new_z(size_t bytes, int64_t cap, bool zero) { return tern_block_new_s(bytes, cap, zero, 8); }
static inline void *tern_block_new(size_t bytes, int64_t cap) { return tern_block_new_s(bytes, cap, false, 8); }
static inline void *tern_block_new4(size_t bytes, int64_t cap) { return tern_block_new_s(bytes, cap, false, TERN_GRAN); }

static inline uint32_t tern_block_class(const void *p) { return ((uint32_t)((const tern_hdr *)p)->rc >> 24) & 0x7f; }
static inline int64_t tern_block_big_cap(const void *p) { return ((const uint32_t *)p)[-2]; }

// Growing a big block (a long array or string) in place: when it is the last block taken
// from the heap region, the region just extends past it. No copy, and no old block left
// behind, which is how one array being built up by push stays cheap however long it gets.
static bool tern_block_extend(void *p, size_t bytes, int64_t cap) {
    if (tern_block_class(p) != 0 || ((int32_t *)p)[0] < 0) return false;
    uint32_t *pre = (uint32_t *)p - 2;
    uint32_t b = pre[1], nb = tern_bucket_for(bytes + 8);
    if (nb >= TERN_BUCKETS || nb <= b) return false;
    // A freed block of the new size is waiting: take it (the caller copies) and free this
    // one, so the next array that grows through this size reuses it. Extending here
    // instead would leave that block unused and take fresh memory every time a program
    // builds an array this size again (a server's per-request arrays): memory would only grow.
    if (tern_big_waiting(nb)) return false;
    tern_warm_big_drop();
    if (!tern_region_extend((char *)pre + tern_bucket_size(b), tern_bucket_size(nb) - tern_bucket_size(b))) return false;
    pre[0] = (uint32_t)cap;
    pre[1] = nb;
    return true;
}

// --small (TERN_OPT_SIZE): freeing stays one shared function instead of being inlined into every
// release site (the release itself still inlines), and literals are made by one shared call.
// ternts.wasm: 2.26 -> 1.66 MB with the lower inline threshold, same speed; allocation-heavy
// code (binary-trees) runs ~10% slower, so it isn't the default.
#if defined(TERN_OPT_SIZE)
#define TERN_SIZE_NOINLINE __attribute__((noinline))
#define TERN_SIZE_COLD __attribute__((cold, noinline))
#else
#define TERN_SIZE_NOINLINE
#define TERN_SIZE_COLD
#endif
static inline TERN_SIZE_NOINLINE void tern_block_free(void *p) {
    uint32_t c = tern_block_class(p);
    if (TERN_LIKELY(c != 0)) { tern_free_class(p, c); return; }
    TERN_COUNT(tern_n_free);
    tern_big_release((uint32_t *)p - 2, ((uint32_t *)p)[-1]);
}
// the old block of a string, array, or map that just moved to a bigger one (memory.h)
static inline void tern_block_free_grown(void *p) {
    uint32_t c = tern_block_class(p);
    if (TERN_LIKELY(c != 0)) { tern_free_class(p, c); return; }
    TERN_COUNT(tern_n_free);
    tern_big_release_ex((uint32_t *)p - 2, ((uint32_t *)p)[-1], false);
}

static inline void tern_retain(int32_t *rc) {
    int32_t old = __atomic_fetch_add(rc, 1, __ATOMIC_RELAXED);
    if (TERN_UNLIKELY((old & TERN_RC_MASK) >= TERN_RC_MASK - 1))
        __atomic_fetch_or(rc, (int32_t)0x80000000, __ATOMIC_RELAXED);
}

// true when the caller held the last reference (the array must now be destroyed)
static inline bool tern_release(int32_t *rc) {
    int32_t v = __atomic_load_n(rc, __ATOMIC_ACQUIRE);
    if (v < 0) return false;
    return (v & TERN_RC_MASK) == 1 || (__atomic_fetch_sub(rc, 1, __ATOMIC_ACQ_REL) & TERN_RC_MASK) == 1;
}

static inline bool tern_is_unique(int32_t *rc) {
    int32_t v = __atomic_load_n(rc, __ATOMIC_ACQUIRE);
    return v >= 0 && (v & TERN_RC_MASK) == 1;
}

// Map lookups (cgen_types.tn _find): of the 8 index slots at ix, the first that is empty or
// carries tag tg (slot ^ tg <= mask), or 8 if none is. One vector compare instead of a probe
// loop: a loop's exit branch waits on the index load (a cache miss in a big map), and each
// mispredict flushed the lookups the core had in flight behind it (intmap lookups 64 -> 48ms).
// The index keeps TERN_IX_PAD slots past its end that mirror its first ones, for the load.
#define TERN_IX_PAD 8
static inline uint32_t tern_ix_first(const uint32_t *ix, uint32_t tg, uint32_t mask) {
#if defined(__wasm__) && !defined(__wasm_simd128__)
    for (uint32_t j = 0; j < 8; j++)
        if (ix[j] == 0 || (ix[j] ^ tg) <= mask) return j;
    return 8;
#else
    typedef uint32_t u32x8 __attribute__((vector_size(32)));
    typedef int32_t i32x8 __attribute__((vector_size(32)));
    typedef int8_t i8x8 __attribute__((vector_size(8)));
    u32x8 v;
    memcpy(&v, ix, 32);
    i32x8 hit = (i32x8)((v ^ tg) <= mask) | (i32x8)(v == 0);
    i8x8 b = __builtin_convertvector(hit, i8x8);
    uint64_t bits;
    memcpy(&bits, &b, 8);
    return bits ? (uint32_t)__builtin_ctzll(bits) >> 3 : 8;
#endif
}
// the first empty slot of the 8 at ix, or 8 (where _link puts a new key)
static inline uint32_t tern_ix_empty(const uint32_t *ix) {
#if defined(__wasm__) && !defined(__wasm_simd128__)
    for (uint32_t j = 0; j < 8; j++)
        if (ix[j] == 0) return j;
    return 8;
#else
    typedef uint32_t u32x8 __attribute__((vector_size(32)));
    typedef int32_t i32x8 __attribute__((vector_size(32)));
    typedef int8_t i8x8 __attribute__((vector_size(8)));
    u32x8 v;
    memcpy(&v, ix, 32);
    i8x8 b = __builtin_convertvector((i32x8)(v == 0), i8x8);
    uint64_t bits;
    memcpy(&bits, &b, 8);
    return bits ? (uint32_t)__builtin_ctzll(bits) >> 3 : 8;
#endif
}

// max(xs) / min(xs) of a [float] (cgen.tn builtin_call): NaNs are skipped, as by fmax. Four
// explicit vector accumulators: clang turns a plain fmax loop into a NaN-checking
// reduction that costs three times the instructions.
typedef double tern_v2d __attribute__((ext_vector_type(2)));
#define TERN_FMINMAX(NAME, OP, SCALAR)                                                       \
    static double NAME(const double *a, int64_t n) {                                          \
        double s = a[0];                                                                      \
        int64_t i = 0;                                                                        \
        if (n >= 8) {                                                                         \
            tern_v2d m0 = {s, s}, m1 = m0, m2 = m0, m3 = m0, x;                               \
            for (; i + 8 <= n; i += 8) {                                                      \
                memcpy(&x, a + i, 16); m0 = OP(m0, x);                                        \
                memcpy(&x, a + i + 2, 16); m1 = OP(m1, x);                                    \
                memcpy(&x, a + i + 4, 16); m2 = OP(m2, x);                                    \
                memcpy(&x, a + i + 6, 16); m3 = OP(m3, x);                                    \
            }                                                                                 \
            m0 = OP(OP(m0, m1), OP(m2, m3));                                                  \
            s = SCALAR(m0.x, m0.y);                                                           \
        }                                                                                     \
        for (; i < n; i++) s = SCALAR(s, a[i]);                                               \
        return s;                                                                             \
    }
TERN_FMINMAX(tern_max_f64s, __builtin_elementwise_max, fmax)
TERN_FMINMAX(tern_min_f64s, __builtin_elementwise_min, fmin)
