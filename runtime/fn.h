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
static uint32_t *tern_radix_order(uint64_t *keys, int64_t n) {
    uint32_t *idx = malloc(sizeof(uint32_t) * (size_t)(n + 1)), *idx2 = malloc(sizeof(uint32_t) * (size_t)(n + 1));
    uint64_t *keys2 = malloc(sizeof(uint64_t) * (size_t)(n + 1)), *scratch = keys2;
    if (!idx || !idx2 || !keys2) tern_oom();
    for (int64_t i = 0; i < n; i++) idx[i] = (uint32_t)i;
    uint64_t same = ~(uint64_t)0, first = n ? keys[0] : 0;
    for (int64_t i = 1; i < n; i++) same &= ~(keys[i] ^ first);    // bits equal in every key
    for (int shift = 0; shift < 64; shift += 8) {
        if (((same >> shift) & 0xff) == 0xff) continue;               // this byte never differs
        size_t count[257] = {0};
        for (int64_t i = 0; i < n; i++) count[((keys[i] >> shift) & 0xff) + 1]++;
        for (int b = 0; b < 256; b++) count[b + 1] += count[b];
        for (int64_t i = 0; i < n; i++) {
            size_t at = count[(keys[i] >> shift) & 0xff]++;
            keys2[at] = keys[i];
            idx2[at] = idx[i];
        }
        uint64_t *tk = keys; keys = keys2; keys2 = tk;
        uint32_t *ti = idx; idx = idx2; idx2 = ti;
    }
    free(scratch);       // the caller frees the keys array it passed in
    free(idx2);
    return idx;
}
