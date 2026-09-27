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

static inline void *tern_block_new_z(size_t bytes, int64_t cap, bool zero) {
    tern_hdr *a;
    if (TERN_LIKELY(bytes <= TERN_SMALL)) {
        size_t c = (bytes + 7) >> 3;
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
static inline void *tern_block_new(size_t bytes, int64_t cap) { return tern_block_new_z(bytes, cap, false); }

static inline uint32_t tern_block_class(const void *p) { return ((uint32_t)((const tern_hdr *)p)->rc >> 24) & 0x7f; }
static inline int64_t tern_block_big_cap(const void *p) { return ((const uint32_t *)p)[-2]; }

// Growing a big block (a long array or string) in place: when it is the last block taken
// from the heap region, the region just extends past it. No copy, and no old block left
// behind, which is how one array being built up by push stays cheap however long it gets.
static bool tern_block_extend(void *p, size_t bytes, int64_t cap) {
    if (tern_block_class(p) != 0 || ((int32_t *)p)[0] < 0) return false;
    uint32_t *pre = (uint32_t *)p - 2;
    uint32_t b = pre[1], nb = b;
    while (((size_t)1 << nb) < bytes + 8) nb++;
    if (nb >= TERN_BUCKETS || nb == b) return false;
    if (!tern_region_extend((char *)pre + ((size_t)1 << b), ((size_t)1 << nb) - ((size_t)1 << b))) return false;
    pre[0] = (uint32_t)cap;
    pre[1] = nb;
    return true;
}

static inline void tern_block_free(void *p) {
    uint32_t c = tern_block_class(p);
    if (TERN_LIKELY(c != 0)) { tern_free_class(p, c); return; }
    TERN_COUNT(tern_n_free);
    tern_big_release((uint32_t *)p - 2, ((uint32_t *)p)[-1]);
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
