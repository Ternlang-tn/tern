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
#define TERN_FN_STACK 0xFFFFFFFFu             // len of a closure block that lives in a stack frame (not freed)
static inline void rl_fn(tern_fnv *f) {
    if (f && tern_release(&f->rc)) {
        if (f->drop) f->drop(f);
        if (f->len != TERN_FN_STACK) tern_block_free(f);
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
static inline uint64_t tern_key_f32(float f) { return tern_key_float((double)f); }   // (exact: same order)
// sort scratch memory goes straight back to the OS when freed (the C allocator may keep
// large freed blocks around, which would count against the program's memory)
static void *tern_tmp_alloc(size_t bytes) {
#if !defined(__wasm__) && !defined(_WIN32)
    if (bytes >= ((size_t)1 << 20)) {
        tern_warm_big_drop();            // fresh pages (memory.h tern_warm_big)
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
#if !defined(__wasm__) && !defined(_WIN32)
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

// Sorts n keys in place (sort_by(fn(x) x) on [int]: cgen.tn hof, where no index is needed):
// one in-place (American flag) pass on the highest byte that differs, then LSD passes
// within each bucket, whose scratch is only as big as the largest bucket (a copy of the
// whole array otherwise). Buckets are a fraction of the input, so they sort in cache.
static void tern_sort_keys(uint64_t *k, int64_t n) {
    if (n < 2) return;
    uint64_t same = ~(uint64_t)0, first = k[0];
    for (int64_t i = 1; i < n; i++) same &= ~(k[i] ^ first);
    uint64_t diff = ~same;
    if (!diff) return;
    int top = (63 - __builtin_clzll(diff)) & ~7;
    size_t count[256] = {0}, next[256], end[256];
    for (int64_t i = 0; i < n; i++) count[(k[i] >> top) & 0xff]++;
    size_t at = 0, most = 0;
    for (int b = 0; b < 256; b++) { next[b] = at; at += count[b]; end[b] = at; if (count[b] > most) most = count[b]; }
    for (int b = 0; b < 256; b++) {
        while (next[b] < end[b]) {
            uint64_t v = k[next[b]];
            int vb = (int)((v >> top) & 0xff);
            while (vb != b) {                    // carry v to its bucket, pick up what was there
                uint64_t t = k[next[vb]];
                k[next[vb]++] = v;
                v = t;
                vb = (int)((v >> top) & 0xff);
            }
            k[next[b]++] = v;
        }
    }
    if (top == 0 || most < 2) return;
    uint64_t *scratch = tern_tmp_alloc(sizeof(uint64_t) * most);
    size_t lo = 0;
    for (int b = 0; b < 256; b++) {
        size_t c = count[b];
        if (c > 1) {
            uint64_t *kk = k + lo, *ss = scratch;
            tern_radix_passes(&kk, &ss, NULL, NULL, (int64_t)c, same, 0, top);
            if (kk != k + lo) memcpy(k + lo, kk, sizeof(uint64_t) * c);
        }
        lo += c;
    }
    tern_tmp_free(scratch, sizeof(uint64_t) * most);
}
static void tern_sort_ints(int64_t *v, int64_t n) {
    uint64_t *k = (uint64_t *)v;
    for (int64_t i = 0; i < n; i++) k[i] ^= 0x8000000000000000ull;
    tern_sort_keys(k, n);
    for (int64_t i = 0; i < n; i++) k[i] ^= 0x8000000000000000ull;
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

// sort_by into an array whose elements take 16 bytes or more (cgen.tn hof): the result's own
// storage, `bytes` long, is the sort's work space before any element is written. keys (8
// bytes each, already filled at its start) and the radix scratch (the next 8 each) fit in it,
// and the order goes to its last quarter, which filling the result front to back never
// overwrites before reading. So the sort needs no memory of its own. *own is false then;
// keys too wide to pack (they need an index array too) take the allocating path (*own true).
static uint32_t *tern_sort_order_in(uint64_t *keys, int64_t n, char *space, size_t bytes, bool *own) {
    uint64_t same = ~(uint64_t)0, first = n ? keys[0] : 0;
    for (int64_t i = 1; i < n; i++) same &= ~(keys[i] ^ first);
    uint64_t diff = ~same;
    int lo = diff ? __builtin_ctzll(diff) : 0, hi = diff ? 63 - __builtin_clzll(diff) : 0;
    if (hi - lo >= 32) {
        uint64_t *k = tern_tmp_alloc(sizeof(uint64_t) * (size_t)(n + 1));
        memcpy(k, keys, sizeof(uint64_t) * (size_t)n);
        *own = true;
        return tern_sort_order(k, n);
    }
    *own = false;
    uint64_t *scratch = keys + n;
    for (int64_t i = 0; i < n; i++) keys[i] = (((keys[i] >> lo) & 0xffffffffull) << 32) | (uint64_t)i;
    uint64_t packed_same = ~(((diff >> lo) & 0xffffffffull) << 32);
    uint64_t *res = keys;
    tern_radix_passes(&res, &scratch, NULL, NULL, n, packed_same, 32, 64);
    uint32_t *order = (uint32_t *)(space + bytes - sizeof(uint32_t) * (size_t)n);
    // back to front: the order's last quarter can overlap the upper half the words are in,
    // but only words already read
    for (int64_t i = n - 1; i >= 0; i--) { uint32_t v = (uint32_t)res[i]; memcpy(&order[i], &v, 4); }
    return order;
}

// sort_by of an array nothing else holds (a sort_by's, map's or filter's result): its n
// elements of esz bytes put in the sorted order in place, each cycle of the permutation
// followed once (out[j] = in[order[j]]). No second array, and no element is retained or
// released: they only move.
static void tern_permute(char *data, size_t esz, const uint32_t *order, int64_t n) {
    size_t wb = ((size_t)n + 63) / 64 * 8;
    uint64_t *seen = tern_tmp_alloc(wb);
    memset(seen, 0, wb);
    char buf[64], *tmp = esz <= sizeof buf ? buf : malloc(esz);
    if (!tmp) tern_oom();
    for (int64_t i = 0; i < n; i++) {
        if ((seen[i >> 6] >> (i & 63)) & 1) continue;
        seen[i >> 6] |= (uint64_t)1 << (i & 63);
        if (order[i] == (uint32_t)i) continue;
        memcpy(tmp, data + (size_t)i * esz, esz);
        int64_t j = i;
        for (;;) {
            int64_t k = order[j];
            if (k == i) { memcpy(data + (size_t)j * esz, tmp, esz); break; }
            memcpy(data + (size_t)j * esz, data + (size_t)k * esz, esz);
            seen[k >> 6] |= (uint64_t)1 << (k & 63);
            j = k;
        }
    }
    if (tmp != buf) free(tmp);
    tern_tmp_free(seen, wb);
}

// sort_by with a str key, stable: a radix sort on each key's first 8 bytes (big-endian, so
// the number's order is the bytes' order), then each run of keys whose first 8 bytes are
// equal sorted by the whole key. Most runs are one key long, so most keys are never
// compared at all (an index merge sort compared each one 18 times for 200k keys, each
// time through two pointers into memory all over the heap).
static inline uint64_t tern_str_prefix(const Str_t *s) {
    if (s->len >= 8) { uint64_t v; memcpy(&v, s->data, 8); return __builtin_bswap64(v); }
    uint64_t v = 0;
    for (uint32_t i = 0; i < s->len; i++) v |= (uint64_t)(unsigned char)s->data[i] << (56 - 8 * i);
    return v;
}
static void tern_sort_run_str(uint32_t *o, Str_t **ks, int64_t n, uint32_t *tmp) {
    if (n <= 24) {                                   // insertion sort: stable
        for (int64_t i = 1; i < n; i++) {
            uint32_t x = o[i];
            int64_t j = i;
            while (j > 0 && str_cmp(ks[o[j - 1]], ks[x]) > 0) { o[j] = o[j - 1]; j--; }
            o[j] = x;
        }
        return;
    }
    int64_t h = n / 2, a = 0, b = h, k = 0;
    tern_sort_run_str(o, ks, h, tmp);
    tern_sort_run_str(o + h, ks, n - h, tmp);
    while (a < h && b < n) tmp[k++] = str_cmp(ks[o[b]], ks[o[a]]) < 0 ? o[b++] : o[a++];
    while (a < h) tmp[k++] = o[a++];
    while (b < n) tmp[k++] = o[b++];
    memcpy(o, tmp, sizeof(uint32_t) * (size_t)n);
}
static uint32_t *tern_sort_order_str(Str_t **ks, int64_t n) {
    size_t kb = sizeof(uint64_t) * (size_t)(n + 1), ib = sizeof(uint32_t) * (size_t)(n + 1);
    uint64_t *pk = tern_tmp_alloc(kb), *keep = tern_tmp_alloc(kb);
    for (int64_t i = 0; i < n; i++) keep[i] = pk[i] = tern_str_prefix(ks[i]);
    uint32_t *o = tern_sort_order(pk, n), *tmp = NULL;   // (frees pk)
    for (int64_t i = 0; i < n;) {
        int64_t j = i + 1;
        while (j < n && keep[o[j]] == keep[o[i]]) j++;
        if (j - i > 1) {
            if (!tmp && j - i > 24) tmp = tern_tmp_alloc(ib);
            tern_sort_run_str(o + i, ks, j - i, tmp);
        }
        i = j;
    }
    if (tmp) tern_tmp_free(tmp, ib);
    tern_tmp_free(keep, kb);
    return o;
}
