// Tern runtime: function values (closures).
// ---------------------------------------------------------------- function values
// A function value is a refcounted heap block like an array: the 8-byte header, the C
// function to run, how to release what it captured, then the captured values
// themselves (copies made when the closure was created). Captures are values, so a
// closure can't refer to itself or to anything that refers back to it: no cycles, and
// reference counting frees every closure. A named function used as a value is an
// immortal block created at startup.
typedef struct tern_fnv {
    int32_t rc; uint32_t len;
    void *code;                            // R code(tern_fnv *self, params...)
    void (*drop)(struct tern_fnv *);        // releases the captures (NULL: nothing to release)
} tern_fnv;

static inline void rt_fn(tern_fnv *f) { if (f && f->rc >= 0) tern_retain(&f->rc); }
static inline void rl_fn(tern_fnv *f) {
    if (f && tern_release(&f->rc)) {
        if (f->drop) f->drop(f);
        tern_block_free(f);
    }
}
static inline tern_fnv *tern_fn_new(size_t bytes, void *code, void (*drop)(tern_fnv *)) {
    tern_fnv *f = (tern_fnv *)tern_block_new(bytes, 0);
    f->code = code;
    f->drop = drop;
    return f;
}
static tern_fnv *tern_fn_literal(void *code) {
    tern_fnv *f = tern_fn_new(sizeof(tern_fnv), code, NULL);
    f->rc = -1;
    TERN_COUNT(tern_n_immortal);
    return f;
}
// Zeroed memory holding a function value (a struct made with zeroed fields) reads as
// the shared empty block, which isn't callable.
static inline void *tern_fn_code(const tern_fnv *f, int line) {
    if (TERN_UNLIKELY((const char *)f == tern_base)) tern_panic(line, "called a function value that was never set");
    return f->code;
}
static void pr_fn(tern_fnv *f, bool nested) { (void)f; (void)nested; fputs("<fn>", stdout); }

// ---------------------------------------------------------------- sort_by on numbers
// Keys are computed once into a flat array (as order-preserving unsigned integers) and
// sorted with a stable LSD radix sort, 8 bits per pass. Passes where every key has the
// same byte are skipped, so keys below a million cost 3 passes. The result is the order
// of the original indices.
static inline uint64_t tern_key_int(int64_t k) { return (uint64_t)k ^ 0x8000000000000000ull; }
static inline uint64_t tern_key_float(double d) {
    uint64_t b;
    memcpy(&b, &d, 8);
    if (d == 0) b = 0;                                   // -0.0 sorts with 0.0
    return (b >> 63) ? ~b : b | 0x8000000000000000ull;
}
// sort scratch memory goes straight back to the OS when freed (the C allocator may keep
// large freed blocks around, which would count against the program's memory)
static void *tern_tmp_alloc(size_t bytes) {
#ifndef __wasm__
    if (bytes >= ((size_t)1 << 20)) {
        void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) tern_oom();
        return p;
    }
#endif
    void *p = malloc(bytes ? bytes : 1);
    if (!p) tern_oom();
    return p;
}
static void tern_tmp_free(void *p, size_t bytes) {
#ifndef __wasm__
    if (bytes >= ((size_t)1 << 20)) { munmap(p, bytes); return; }
#endif
    free(p);
}

// LSD radix passes over bytes [lo, hi) of 64-bit words, carrying a parallel index array
// (idx may be NULL when the index is packed into the words themselves).
static void tern_radix_passes(uint64_t **keys, uint64_t **scratch, uint32_t **idx, uint32_t **idx2,
                              int64_t n, uint64_t same, int lo, int hi) {
    for (int shift = lo; shift < hi; shift += 8) {
        if (((same >> shift) & 0xff) == 0xff) continue;               // this byte never differs
        size_t count[257] = {0};
        uint64_t *k = *keys, *k2 = *scratch;
        for (int64_t i = 0; i < n; i++) count[((k[i] >> shift) & 0xff) + 1]++;
        for (int b = 0; b < 256; b++) count[b + 1] += count[b];
        if (idx) {
            uint32_t *x = *idx, *x2 = *idx2;
            for (int64_t i = 0; i < n; i++) { size_t at = count[(k[i] >> shift) & 0xff]++; k2[at] = k[i]; x2[at] = x[i]; }
            *idx = x2; *idx2 = x;
        } else {
            for (int64_t i = 0; i < n; i++) k2[count[(k[i] >> shift) & 0xff]++] = k[i];
        }
        *keys = k2; *scratch = k;
    }
}

// The stable sorted order of n keys; takes ownership of keys (a tern_tmp_alloc'd array).
// When every key differs from the others only within some 32 bits (the usual case:
// scores, ids, timestamps within a range), key and index share one word: half the memory.
static uint32_t *tern_sort_order(uint64_t *keys, int64_t n) {
    size_t kb = sizeof(uint64_t) * (size_t)(n + 1), ib = sizeof(uint32_t) * (size_t)(n + 1);
    uint64_t same = ~(uint64_t)0, first = n ? keys[0] : 0;
    for (int64_t i = 1; i < n; i++) same &= ~(keys[i] ^ first);    // bits equal in every key
    uint64_t diff = ~same;
    int lo = diff ? __builtin_ctzll(diff) : 0, hi = diff ? 63 - __builtin_clzll(diff) : 0;
    uint64_t *scratch = tern_tmp_alloc(kb), *k0 = keys, *s0 = scratch;
    uint32_t *order;
    if (hi - lo < 32) {
        for (int64_t i = 0; i < n; i++) keys[i] = (((keys[i] >> lo) & 0xffffffffull) << 32) | (uint64_t)i;
        uint64_t packed_same = ~(((diff >> lo) & 0xffffffffull) << 32);
        tern_radix_passes(&keys, &scratch, NULL, NULL, n, packed_same, 32, 64);
        order = tern_tmp_alloc(ib);
        for (int64_t i = 0; i < n; i++) order[i] = (uint32_t)keys[i];
    } else {
        uint32_t *idx = tern_tmp_alloc(ib), *idx2 = tern_tmp_alloc(ib), *i0 = idx;
        for (int64_t i = 0; i < n; i++) idx[i] = (uint32_t)i;
        tern_radix_passes(&keys, &scratch, &idx, &idx2, n, same, 0, 64);
        order = idx;
        tern_tmp_free(idx == i0 ? idx2 : i0, ib);
    }
    tern_tmp_free(k0, kb);
    tern_tmp_free(s0, kb);
    return order;
}
