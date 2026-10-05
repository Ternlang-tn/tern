// Tern runtime: std binary (import binary): fixed-width numbers in either byte order, and
// varints (LEB128, as protobuf and Go's encoding/binary write them), read from a str and
// written by a Writer. The library's wrappers pass `k`, a constant: the width (1, 2, 4, 8)
// plus TERN_BIN_BE / TERN_BIN_SIGNED, so each call inlines to a load or a store and a byte
// swap. Every Tern target is little-endian (arm64, x86-64, wasm32).
#define TERN_BIN_BE 16
#define TERN_BIN_SIGNED 32

// Words are stored as a uint64_t, not copied as chars: a char store may change any memory,
// so the compiler would reload everything it holds in registers after each one.
typedef uint64_t tern_bin_u64 __attribute__((aligned(1)));

static inline uint64_t tern_bin_ld(const char *p, int k) {
    switch (k & 15) {
    case 1: { uint8_t v = (uint8_t)p[0]; return (k & TERN_BIN_SIGNED) ? (uint64_t)(int64_t)(int8_t)v : v; }
    case 2: { uint16_t v; memcpy(&v, p, 2); if (k & TERN_BIN_BE) v = __builtin_bswap16(v);
              return (k & TERN_BIN_SIGNED) ? (uint64_t)(int64_t)(int16_t)v : v; }
    case 4: { uint32_t v; memcpy(&v, p, 4); if (k & TERN_BIN_BE) v = __builtin_bswap32(v);
              return (k & TERN_BIN_SIGNED) ? (uint64_t)(int64_t)(int32_t)v : v; }
    default: { uint64_t v; memcpy(&v, p, 8); if (k & TERN_BIN_BE) v = __builtin_bswap64(v); return v; }
    }
}
static inline double tern_bin_float(uint64_t v, int k) {
    if ((k & 15) == 4) { uint32_t x = (uint32_t)v; float f; memcpy(&f, &x, 4); return f; }
    double d; memcpy(&d, &v, 8); return d;
}
static inline uint64_t tern_bin_bits(double d, int k) {
    if ((k & 15) == 4) { float f = (float)d; uint32_t x; memcpy(&x, &f, 4); return x; }
    uint64_t v; memcpy(&v, &d, 8); return v;
}
// v's n low bytes, in the order k asks for, as the low bytes of a little-endian word
static inline uint64_t tern_bin_order(uint64_t v, int k) {
    int n = k & 15;
    if ((k & TERN_BIN_BE) && n > 1) v = __builtin_bswap64(v) >> (64 - 8 * n);
    return v;
}
// is s[i..i+n] inside s? In signed form, so the compiler can prove it from an earlier check
// (`if r.left() >= 22:` before a 22-byte record drops the reads' own checks), and fuses it
// into one branch otherwise (len - n is the same for every read of a loop).
static inline bool tern_bin_fits(int64_t len, int64_t i, int64_t n) {
    return n >= 0 && i >= 0 && i <= len - n;
}
// (at an offset: two unsigned compares, which the compiler fuses with the index arithmetic)
static inline bool tern_bin_fits_at(int64_t len, int64_t i, int64_t n) {
    return n >= 0 && (uint64_t)i <= (uint64_t)len && (uint64_t)i + (uint64_t)n <= (uint64_t)len;
}
__attribute__((noreturn, cold, noinline)) static void tern_bin_short(int64_t i, int64_t n, int64_t len, int line) {
    char m[160];
    snprintf(m, sizeof m, "binary: %lld byte%s at %lld %s past the end of a %lld-byte string",
             (long long)n, n == 1 ? "" : "s", (long long)i, n == 1 ? "is" : "are", (long long)len);
    tern_panic(line, m);
}

// ---------------------------------------------------------------- at an offset
// binary.u32be(s, i) and co: the number at s[i..i+n]; past the end is a runtime error
static inline int64_t tern_bin_get(const Str_t *s, int64_t i, int k, int line) {
    if (TERN_UNLIKELY(!tern_bin_fits_at(s->len, i, k & 15))) tern_bin_short(i, k & 15, s->len, line);
    return (int64_t)tern_bin_ld(s->data + i, k);
}
static inline double tern_bin_getf(const Str_t *s, int64_t i, int k, int line) {
    return tern_bin_float((uint64_t)tern_bin_get(s, i, k, line), k);
}
// binary.set_u32be(&s, i, v) and co: overwrite s[i..i+n] (a length written after the body)
static inline void tern_bin_set(Str_t **p, int64_t i, int64_t v, int k, int line) {
    Str_t *s = *p;
    int n = k & 15;
    if (TERN_UNLIKELY(!tern_bin_fits_at(s->len, i, n))) tern_bin_short(i, n, s->len, line);
    if (TERN_UNLIKELY(!tern_is_unique(&s->rc))) { Str_t *t = str_from(s->data, s->len); rl_s(s); *p = s = t; }
    uint64_t x = tern_bin_order((uint64_t)v, k);
    switch (n) {
    case 1: s->data[i] = (char)x; break;
    case 2: { uint16_t y = (uint16_t)x; memcpy(s->data + i, &y, 2); break; }
    case 4: { uint32_t y = (uint32_t)x; memcpy(s->data + i, &y, 4); break; }
    default: memcpy(s->data + i, &x, 8);
    }
}
static inline void tern_bin_setf(Str_t **p, int64_t i, double d, int k, int line) {
    tern_bin_set(p, i, (int64_t)tern_bin_bits(d, k), k, line);
}

// ---------------------------------------------------------------- Reader
// a Reader's next n bytes: their position, or -1 when they aren't there. *pos moves n
// either way (past the end, where every later read fails too): then the position after a
// read is p + n on both paths, and the compiler adds up a run of fixed-width reads from one
// position instead of chaining an add through each. (A count only known at run time moves
// to just past the end on failure, so no sum of huge counts can wrap back.)
static inline int64_t tern_bin_take(int64_t *pos, int64_t len, int64_t n) {
    int64_t p = *pos;
    bool ok = tern_bin_fits(len, p, n);
    if (__builtin_constant_p(n)) *pos = (int64_t)((uint64_t)p + (uint64_t)n);
    else *pos = ok ? p + n : len + 1;
    if (TERN_LIKELY(ok)) { __builtin_assume(p >= 0); return p; }
    return -1;
}
// (its position was just checked)
static inline int64_t tern_bin_load(const Str_t *s, int64_t i, int k) { return (int64_t)tern_bin_ld(s->data + i, k); }
static inline double tern_bin_loadf(const Str_t *s, int64_t i, int k) { return tern_bin_float(tern_bin_ld(s->data + i, k), k); }
// r.error(): what the first failed read was, from the code the Reader kept (binary.tn)
static Str_t *tern_bin_fail_msg(int64_t len, int64_t code, int64_t at) {
    char m[160];
    if (code >= 1) snprintf(m, sizeof m, "binary: %lld byte%s at %lld %s past the end of %lld", (long long)(code - 1),
                            code == 2 ? "" : "s", (long long)at, code == 2 ? "is" : "are", (long long)len);
    else if (code == -3) snprintf(m, sizeof m, "binary: a negative number of bytes at %lld", (long long)at);
    else snprintf(m, sizeof m, "binary: the varint at %lld is %s", (long long)at, code == -1 ? "cut short" : "longer than 64 bits");
    return str_from(m, (int64_t)strlen(m));
}

// ---------------------------------------------------------------- Writer
// A Writer is its buffer, how much of it is written (n), and the buffer's capacity (end). The
// buffer's own length is kept equal to n: a put checks it, and that check is what catches a
// copied Writer (`w2 = w` shares the buffer; whichever writes first moves the length, and the
// other's next put finds it different and copies the buffer first). Consecutive puts know the
// length they just wrote, so the compiler drops their checks: a put is a compare, a store and
// an add, with n and end in registers.
// _wroom(&w._buf, w._n, &w._end, need), when a put finds no room (or a copied Writer): a buffer
// holding the first n bytes with room for `need` more. That is the same block when the Writer
// is its only holder (grown in place if it is the last block taken from the heap region), else
// a new one: 2x while small, 8x from 64KB (few copies of a big buffer), and the outgrown block
// goes back to the allocator warm, so a program that builds a buffer this size again takes it
// back without new pages or a system call. The call takes and returns values and doesn't
// unwind, so nothing in a put loop can see the Writer's fields: the compiler keeps them in
// registers. (Past 4GB is a runtime error that skips the caller's cleanups: a leak, as the
// program stops.)
__attribute__((noinline, nothrow)) static Str_t *tern_bin_grow(Str_t *b, int64_t n, int64_t need) {
    if (n + need > (int64_t)UINT32_MAX) tern_panic(0, "binary: a Writer's bytes are over 4GB");
    bool ours = b != TERN_EMPTY_STR && tern_is_unique(&b->rc);
    if (ours) {
        b->len = (uint32_t)n;                      // (a copy that wrote past n and is gone)
        if (str_cap(b) >= n + need) return b;
    }
    int64_t old = ours ? str_cap(b) : n;
    int64_t cap = old < 65536 ? old * 2 : old * 8;
    if (cap < n + need) cap = n + need;
    if (cap < 64) cap = 64;
    if (cap > (int64_t)UINT32_MAX) cap = UINT32_MAX;
    if (ours && tern_block_extend(b, str_bytes(cap), cap)) return b;
    Str_t *t = str_new(cap);
    memcpy(t->data, b->data, (size_t)n);
    t->len = (uint32_t)n;
    if (ours) tern_block_free(b); else rl_s(b);
    return t;
}
static inline void tern_bin_wroom(Str_t **bp, int64_t n, int64_t *ep, int64_t need) {
    Str_t *b = tern_bin_grow(*bp, n, need);
    *bp = b;
    *ep = str_cap(b);
}
// w.put_u32be(v) and co: tern_bin_wfits checks for room (and that the buffer's length is n),
// tern_bin_wroom makes it when there isn't, then the store. The check borrows the buffer
// (nothing written back), and the store comes after both paths meet: so the compiler sees one
// pointer and the length it just stored, and drops the next put's length check.
static inline bool tern_bin_wfits(const Str_t *b, int64_t n, int64_t end, int64_t need) {
    return TERN_LIKELY(n + need <= end && b->len == (uint32_t)n);
}
static inline void tern_bin_wput(Str_t *b, int64_t *np, int64_t v, int k) {
    int64_t n = *np;
    *(tern_bin_u64 *)(b->data + n) = tern_bin_order((uint64_t)v, k);
    n += k & 15;
    b->len = (uint32_t)n;
    *np = n;
}
static inline void tern_bin_wputf(Str_t *b, int64_t *np, double d, int k) {
    tern_bin_wput(b, np, (int64_t)tern_bin_bits(d, k), k);
}
static inline void tern_bin_wbytes(Str_t *b, int64_t *np, const Str_t *s) {
    int64_t n = *np;
    memcpy(b->data + n, s->data, s->len);
    n += s->len;
    b->len = (uint32_t)n;
    *np = n;
}
// w.bytes(): what was written. Shared, not copied, when the Writer is its buffer's only
// holder; its next put then finds end 0 and copies (or, if the bytes are gone by then,
// carries on in the same buffer).
static inline Str_t *tern_bin_wdone(Str_t **bp, int64_t *np, int64_t *ep) {
    Str_t *b = *bp;
    if (b->len == (uint32_t)*np && b != TERN_EMPTY_STR && tern_is_unique(&b->rc)) {
        *ep = 0;
        rt_s(b);
        return b;
    }
    return str_from(b->data, *np);
}

// ---------------------------------------------------------------- varints
// 7 bits a byte, low first, the top bit set on every byte but the last. Up to 8 bytes
// (56 bits) are spread and gathered in a register (the bit moves of x86's pdep/pext, done
// with three shift-and-mask steps that any target has): no loop, and no branch on the
// length, which is what a byte loop mispredicts when lengths vary.
static inline int64_t tern_bin_uvarint_len(uint64_t x) {
    int bits = 64 - __builtin_clzll(x | 1);
    return (bits + 6) / 7;
}
static inline uint64_t tern_bin_zigzag(int64_t v) { return ((uint64_t)v << 1) ^ (uint64_t)(v >> 63); }
// (3 to 10 bytes are out of line: the 1- and 2-byte cases inline into a put's loop)
__attribute__((noinline)) static int64_t tern_bin_uvarint_long(char *d, uint64_t x) {
    if (TERN_LIKELY(x < (1ull << 56))) {
        uint64_t y = (x & 0xfffffffull) | ((x & 0xfffffff0000000ull) << 4);
        y = (y & 0x00003fff00003fffull) | ((y & 0x0fffc0000fffc000ull) << 2);
        y = (y & 0x007f007f007f007full) | ((y & 0x3f803f803f803f80ull) << 1);
        int z = __builtin_clzll(y) & ~7;               // the bytes above the top one, in bits
        y |= ((~0ull >> z) >> 8) & 0x8080808080808080ull;   // a continuation bit on every byte below it
        *(tern_bin_u64 *)d = y;
        return 8 - (z >> 3);
    }
    int k = 0;
    while (x >= 128) { d[k++] = (char)(x | 128); x >>= 7; }
    d[k++] = (char)x;
    return k;
}
static inline void tern_bin_wuvarint(Str_t *b, int64_t *np, uint64_t x) {
    int64_t n = *np;
    char *d = b->data + n;
    if (x < 128) {
        d[0] = (char)x;
        n += 1;
    } else if (x < 16384) {
        uint16_t y = (uint16_t)((x & 0x7f) | 0x80 | ((x << 1) & 0x7f00));
        memcpy(d, &y, 2);
        n += 2;
    } else {
        n += tern_bin_uvarint_long(d, x);
    }
    b->len = (uint32_t)n;
    *np = n;
}
// the varint at s[*pos..]; *pos moves past it. A varint cut short leaves *pos = -1, one
// longer than 64 bits *pos = -2 (both return 0). Any 10 bytes whose last is 0 or 1 are
// read, as Go's binary.Uvarint reads them. One and two bytes (tags, lengths, small numbers)
// are a test each; up to 8 are gathered from one load without a loop; 9 and 10, and the
// last 7 bytes of s, go byte by byte. (The slow path returns the position rather than
// writing through pos, so a Reader's fields stay in registers.)
typedef struct { uint64_t v; int64_t pos; } tern_bin_vr;
__attribute__((noinline)) static tern_bin_vr tern_bin_uvarint_slow(const Str_t *s, int64_t i) {
    if ((uint64_t)i > (uint64_t)s->len) return (tern_bin_vr){ 0, -1 };
    uint64_t x = 0;
    for (int k = 0;; k++) {                        // (Go's order: the end of s first, then an 11th byte)
        if (i >= (int64_t)s->len) return (tern_bin_vr){ 0, -1 };
        if (k == 10) return (tern_bin_vr){ 0, -2 };
        uint8_t b = (uint8_t)s->data[i++];
        if (b < 128) {
            if (k == 9 && b > 1) return (tern_bin_vr){ 0, -2 };
            return (tern_bin_vr){ x | (uint64_t)b << (7 * k), i };
        }
        x |= (uint64_t)(b & 127) << (7 * k);
    }
}
static inline int64_t tern_bin_uvarint(const Str_t *s, int64_t *pos) {
    int64_t i = *pos;
    if (TERN_LIKELY(tern_bin_fits(s->len, i, 8))) {
        uint64_t w;
        memcpy(&w, s->data + i, 8);
        if ((w & 0x80) == 0) { *pos = i + 1; return (int64_t)(w & 0x7f); }
        if ((w & 0x8000) == 0) { *pos = i + 2; return (int64_t)((w & 0x7f) | ((w >> 1) & 0x3f80)); }
        uint64_t stop = ~w & 0x8080808080808080ull;
        if (TERN_LIKELY(stop != 0)) {
            int t = __builtin_ctzll(stop);
            w &= ~0ull >> (63 - t);
            w &= 0x7f7f7f7f7f7f7f7full;
            w = (w & 0x007f007f007f007full) | ((w & 0x7f007f007f007f00ull) >> 1);
            w = (w & 0x00003fff00003fffull) | ((w & 0x3fff00003fff0000ull) >> 2);
            w = (w & 0x000000000fffffffull) | ((w & 0x0fffffff00000000ull) >> 4);
            *pos = i + (t >> 3) + 1;
            return (int64_t)w;
        }
    }
    tern_bin_vr r = tern_bin_uvarint_slow(s, i);
    *pos = r.pos;
    return (int64_t)r.v;
}
static inline int64_t tern_bin_varint(const Str_t *s, int64_t *pos) {
    uint64_t u = (uint64_t)tern_bin_uvarint(s, pos);
    return (int64_t)((u >> 1) ^ (0 - (u & 1)));
}

// binary.f32s_le / f16s_le (s, i, n): n floats from byte i as an [f32]; f32s_le_bytes /
// f16s_le_bytes: the reverse. k is 4 (f32) or 2 (IEEE half: rounded to nearest even, inf
// past 65504). Halves convert in one instruction per 4 lanes on arm64 (__fp16 vectorizes).
static inline float tern_h2f(uint16_t h) {
#if defined(__aarch64__)
    __fp16 x; memcpy(&x, &h, 2); return (float)x;
#else
    uint32_t s = (uint32_t)(h & 0x8000u) << 16, e = (h >> 10) & 0x1f, m = h & 0x3ff, f;
    if (e == 0) {
        float v = (float)m * 0x1p-24f;         // zero or subnormal
        memcpy(&f, &v, 4); f |= s;
    } else if (e == 31) f = s | 0x7f800000u | (m << 13);
    else f = s | ((e + 112) << 23) | (m << 13);
    float r; memcpy(&r, &f, 4); return r;
#endif
}
static inline uint16_t tern_f2h(float v) {
#if defined(__aarch64__)
    __fp16 x = (__fp16)v; uint16_t h; memcpy(&h, &x, 2); return h;
#else
    uint32_t x; memcpy(&x, &v, 4);
    uint32_t s = (x >> 16) & 0x8000; x &= 0x7fffffff;
    if (x >= 0x7f800000) return (uint16_t)(s | 0x7c00 | (x > 0x7f800000 ? 0x200 : 0));   // inf, NaN
    if (x >= 0x477ff000) return (uint16_t)(s | 0x7c00);                                  // rounds past 65504
    if (x < 0x38800000) {                                                                  // below 2^-14: subnormal
        float a; memcpy(&a, &x, 4);
        return (uint16_t)(s | (uint32_t)lrintf(a * 0x1p24f));
    }
    return (uint16_t)(s | ((x + 0xc8000fffu + ((x >> 13) & 1)) >> 13));                  // rebias, round to even
#endif
}
static void *tern_bin_f32s(const Str_t *s, int64_t i, int64_t n, int k, int line) {
    if (TERN_UNLIKELY(n < 0 || n > (INT64_MAX >> 3) || !tern_bin_fits_at(s->len, i, n * k))) tern_bin_short(i, n * k, s->len, line);
    if (TERN_UNLIKELY(n > (int64_t)UINT32_MAX)) tern_panic(line, "array too large (over 4 billion elements)");
    if (n == 0) return tern_base;
    F32Arr_t *a = (F32Arr_t *)tern_block_new(sizeof(F32Arr_t) + 4 * (size_t)n, n);
    a->len = (uint32_t)n;
    const char *p = s->data + i;
    if (k == 4) memcpy(a->data, p, 4 * (size_t)n);
    else for (int64_t j = 0; j < n; j++) { uint16_t h; memcpy(&h, p + 2 * j, 2); a->data[j] = tern_h2f(h); }
    return a;
}
static Str_t *tern_bin_f32s_bytes(const void *xs, int k) {
    const F32Arr_t *a = (const F32Arr_t *)xs;
    int64_t n = (int64_t)a->len * k;
    Str_t *s = str_new(n);
    if (n == 0) return s;
    s->len = n;
    if (k == 4) memcpy(s->data, a->data, (size_t)n);
    else for (uint32_t j = 0; j < a->len; j++) { uint16_t h = tern_f2h(a->data[j]); memcpy(s->data + 2 * j, &h, 2); }
    return s;
}
