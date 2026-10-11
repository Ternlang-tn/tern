// Tern runtime: bytes16, 16 bytes worked on at once (std simd). A clang vector, so & | ^ + -
// and shifts are single instructions on NEON, SSE2 and wasm SIMD (and plain code without
// them); simd.lookup (a 16-entry table lookup per lane: tbl / pshufb / swizzle) and simd.bits
// (one bit per lane) use each target's own instructions where there are some.
typedef uint8_t tern_b16 __attribute__((vector_size(16), aligned(1)));
typedef int8_t tern_b16s __attribute__((vector_size(16), aligned(1)));
#if defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__SSSE3__) || defined(__SSE2__)
#include <emmintrin.h>
#if defined(__SSSE3__)
#include <tmmintrin.h>
#endif
#elif defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif
#if defined(__FMA__) && !defined(__ARM_NEON)
#include <immintrin.h>
#endif

static inline bool tern_b16_same(tern_b16 a, tern_b16 b) { return memcmp(&a, &b, 16) == 0; }
static inline uint64_t tern_b16_hash(tern_b16 v) {
    uint64_t x, y;
    memcpy(&x, &v, 8); memcpy(&y, (char *)&v + 8, 8);
    return (x * 0x9E3779B97F4A7C15ull) ^ (y + 0x632BE59BD9B4E019ull) ^ (x >> 29);
}
// (out of line: a message buffer inlined into the caller would turn on its stack protector)
__attribute__((noinline, cold, noreturn)) static void tern_b16_oob(int64_t i, int64_t len, int line) {
    char m[120];
    snprintf(m, sizeof m, "simd.load at %lld needs 16 bytes, but the string has %lld", (long long)i, (long long)len);
    tern_panic(line, m);
}
// simd.load(s, i): s[i..i+16]
static inline tern_b16 tern_b16_load(const Str_t *s, int64_t i, int line) {
    if (TERN_UNLIKELY((uint64_t)i + 16 > (uint64_t)s->len)) tern_b16_oob(i, s->len, line);   // (i < 0: huge)
    tern_b16 v;
    memcpy(&v, s->data + i, 16);
    return v;
}
// simd.load_upto(s, i): s[i..i+16] with zeros past the end of s, for a string's last few
// bytes or a short string (i up to len(s)). Fewer than 16: overlapping 8-, 4- or 1-byte
// loads put together in two words (no byte loop, nothing through memory).
static inline tern_b16 tern_b16_load_upto(const Str_t *s, int64_t i, int line) {
    tern_b16 v;
    if (TERN_LIKELY((uint64_t)i + 16 <= (uint64_t)s->len)) { memcpy(&v, s->data + i, 16); return v; }
    if (TERN_UNLIKELY((uint64_t)i > (uint64_t)s->len)) tern_b16_oob(i, s->len, line);
    const unsigned char *p = (const unsigned char *)s->data + i;
    uint64_t n = s->len - (uint64_t)i, lo = 0, hi = 0;
    if (n >= 8) {
        uint64_t b;
        memcpy(&lo, p, 8);
        memcpy(&b, p + n - 8, 8);
        if (n > 8) hi = b >> (8 * (16 - n));
    } else if (n >= 4) {
        uint32_t x, y;
        memcpy(&x, p, 4);
        memcpy(&y, p + n - 4, 4);
        lo = (uint64_t)x | (uint64_t)y << (8 * (n - 4));
    } else if (n > 0) {
        lo = (uint64_t)p[0] | (uint64_t)p[n / 2] << (8 * (n / 2)) | (uint64_t)p[n - 1] << (8 * (n - 1));
    }
    uint64_t w[2] = {lo, hi};
    memcpy(&v, w, 16);
    return v;
}
// simd.of(s): a 16-byte string as a bytes16 (a table for simd.lookup)
static inline tern_b16 tern_b16_of(const Str_t *s, int line) {
    if (TERN_UNLIKELY(s->len != 16)) {
        char m[100];
        snprintf(m, sizeof m, "simd.of needs a string of 16 bytes, not %lld", (long long)s->len);
        tern_panic(line, m);
    }
    tern_b16 v;
    memcpy(&v, s->data, 16);
    return v;
}
static inline Str_t *tern_b16_str(tern_b16 v) { return str_from((const char *)&v, 16); }
static inline tern_b16 tern_b16_splat(int64_t b) { return (tern_b16){0} + (uint8_t)b; }
static inline tern_b16 tern_b16_eq(tern_b16 a, tern_b16 b) { return (tern_b16)(a == b); }
static inline tern_b16 tern_b16_lt(tern_b16 a, tern_b16 b) { return (tern_b16)(a < b); }
static inline tern_b16 tern_b16_le(tern_b16 a, tern_b16 b) { return (tern_b16)(a <= b); }
static inline tern_b16 tern_b16_min(tern_b16 a, tern_b16 b) { tern_b16 m = (tern_b16)(a < b); return (a & m) | (b & ~m); }
static inline tern_b16 tern_b16_max(tern_b16 a, tern_b16 b) { tern_b16 m = (tern_b16)(a > b); return (a & m) | (b & ~m); }
static inline tern_b16 tern_b16_shl(tern_b16 a, int64_t n, int line) {
    if (TERN_UNLIKELY(n < 0 || n > 7)) tern_panic(line, "can't shift a bytes16 by that: the count must be 0 to 7");
#if defined(__SSE2__) && !defined(__ARM_NEON)
    return (tern_b16)(_mm_slli_epi16((__m128i)a, (int)n) & (__m128i)((tern_b16){0} + (uint8_t)(0xFF << n)));
#else
    return a << (uint8_t)n;
#endif
}
static inline tern_b16 tern_b16_shr(tern_b16 a, int64_t n, int line) {
    if (TERN_UNLIKELY(n < 0 || n > 7)) tern_panic(line, "can't shift a bytes16 by that: the count must be 0 to 7");
#if defined(__SSE2__) && !defined(__ARM_NEON)
    return (tern_b16)(_mm_srli_epi16((__m128i)a, (int)n) & (__m128i)((tern_b16){0} + (uint8_t)(0xFF >> n)));
#else
    return a >> (uint8_t)n;
#endif
}
// simd.lookup(t, i): lane k is t[i[k]] when i[k] < 16, else 0
static inline tern_b16 tern_b16_lookup(tern_b16 t, tern_b16 i) {
#if defined(__ARM_NEON)
    return (tern_b16)vqtbl1q_u8((uint8x16_t)t, (uint8x16_t)i);
#elif defined(__SSSE3__)
    __m128i over = (__m128i)(i > (uint8_t)15);                     // 0xFF where i >= 16
    return (tern_b16)_mm_shuffle_epi8((__m128i)t, _mm_or_si128((__m128i)i, over));
#elif defined(__wasm_simd128__)
    return (tern_b16)wasm_i8x16_swizzle((v128_t)t, (v128_t)i);
#else
    tern_b16 r;
    for (int k = 0; k < 16; k++) r[k] = i[k] < 16 ? t[i[k]] : 0;
    return r;
#endif
}
// simd.bits(v): bit k set when lane k isn't 0
static inline int64_t tern_b16_bits(tern_b16 v) {
#if defined(__ARM_NEON)
    static const uint8_t w[16] = { 1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128 };
    uint8x16_t m = vandq_u8(vtstq_u8((uint8x16_t)v, (uint8x16_t)v), vld1q_u8(w));
    return (int64_t)vaddv_u8(vget_low_u8(m)) | ((int64_t)vaddv_u8(vget_high_u8(m)) << 8);
#elif defined(__SSE2__)
    return (int64_t)(_mm_movemask_epi8(_mm_cmpeq_epi8((__m128i)v, _mm_setzero_si128())) ^ 0xFFFF);
#elif defined(__wasm_simd128__)
    return (int64_t)wasm_i8x16_bitmask(wasm_i8x16_ne((v128_t)v, wasm_i8x16_splat(0)));
#else
    int64_t b = 0;
    for (int k = 0; k < 16; k++) if (v[k]) b |= (int64_t)1 << k;
    return b;
#endif
}
// simd.first_lane(v): the first lane that isn't 0 (16 if none)
static inline int64_t tern_b16_first(tern_b16 v) {
#if defined(__ARM_NEON)
    uint64_t m = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(vtstq_u8((uint8x16_t)v, (uint8x16_t)v)), 4)), 0);
    return m ? (int64_t)(__builtin_ctzll(m) >> 2) : 16;
#else
    uint64_t x, y;
    memcpy(&x, &v, 8); memcpy(&y, (char *)&v + 8, 8);
    if (x) return (int64_t)(__builtin_ctzll(x) >> 3);
    if (y) return 8 + (int64_t)(__builtin_ctzll(y) >> 3);
    return 16;
#endif
}
static inline bool tern_b16_any(tern_b16 v) {
    uint64_t x, y;
    memcpy(&x, &v, 8); memcpy(&y, (char *)&v + 8, 8);
    return (x | y) != 0;
}
static inline int64_t tern_b16_lane(tern_b16 v, int64_t k, int line) {
    if (TERN_UNLIKELY(k < 0 || k > 15)) tern_panic(line, "simd.lane: the lane is 0 to 15");
    return v[k];
}
// simd.popcount(v): lane k is the number of bits set in lane k (0 to 8)
static inline tern_b16 tern_b16_popcount(tern_b16 v) {
#if defined(__ARM_NEON)
    return (tern_b16)vcntq_u8((uint8x16_t)v);
#elif defined(__wasm_simd128__)
    return (tern_b16)wasm_i8x16_popcnt((v128_t)v);
#else
    static const uint8_t nib[16] = { 0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4 };
    tern_b16 t;
    memcpy(&t, nib, 16);
    return tern_b16_lookup(t, v & (uint8_t)15) + tern_b16_lookup(t, v >> (uint8_t)4);
#endif
}
// simd.sum(v): the 16 lanes added up (0 to 4080)
static inline int64_t tern_b16_sum(tern_b16 v) {
#if defined(__aarch64__)
    return (int64_t)vaddlvq_u8((uint8x16_t)v);
#elif defined(__SSE2__)
    __m128i s = _mm_sad_epu8((__m128i)v, _mm_setzero_si128());
    return (int64_t)(_mm_cvtsi128_si64(s) + _mm_extract_epi16(s, 4));
#else
    int64_t n = 0;
    for (int k = 0; k < 16; k++) n += v[k];
    return n;
#endif
}
static void pr_v(tern_b16 v, bool nested) {
    (void)nested;
    fputs("bytes16[", stdout);
    for (int k = 0; k < 16; k++) printf(k ? ", %u" : "%u", (unsigned)v[k]);
    putchar(']');
}

// f32x4: four f32 lanes (std simd). A clang vector: + - * / are one instruction each on
// NEON, SSE and wasm SIMD; simd.fma is a fused multiply-add where the target has one.
typedef float tern_f4 __attribute__((vector_size(16), aligned(4)));
typedef int32_t tern_i4 __attribute__((vector_size(16), aligned(4)));
// [f32] as the runtime sees it (the generated Ag_t has the same layout)
typedef struct { int32_t rc; uint32_t len; float data[]; } F32Arr_t;
static inline bool tern_f4_same(tern_f4 a, tern_f4 b) {     // every lane == (so -0.0 == 0.0, NaN != NaN)
    tern_i4 m = (tern_i4)(a == b);
    return (m[0] & m[1] & m[2] & m[3]) != 0;
}
static inline tern_f4 tern_f4_splat(float x) { return (tern_f4){ x, x, x, x }; }
static inline tern_f4 tern_f4_of(float a, float b, float c, float d) { return (tern_f4){ a, b, c, d }; }
__attribute__((noinline, cold, noreturn)) static void tern_f4_oob(int64_t i, int64_t len, int line) {
    char m[120];
    snprintf(m, sizeof m, "simd f32 load/store at %lld needs 4 elements, but the array has %lld", (long long)i, (long long)len);
    tern_panic(line, m);
}
// simd.load_f32(xs, i): xs[i..i+4]
static inline tern_f4 tern_f4_load(const void *a, int64_t i, int line) {
    const F32Arr_t *x = (const F32Arr_t *)a;
    if (TERN_UNLIKELY((uint64_t)i + 4 > (uint64_t)x->len)) tern_f4_oob(i, x->len, line);
    tern_f4 v;
    memcpy(&v, x->data + i, 16);
    return v;
}
// ... in a loop that checked every index up front (cgen_vload.tn)
static inline tern_f4 tern_f4_load_nc(const void *a, int64_t i, int line) {
    (void)line;
    tern_f4 v;
    memcpy(&v, ((const F32Arr_t *)a)->data + i, 16);
    return v;
}
static inline tern_b16 tern_b16_load_nc(const Str_t *s, int64_t i, int line) {
    (void)line;
    tern_b16 v;
    memcpy(&v, s->data + i, 16);
    return v;
}
// simd.store_f32(&xs, i, v): xs[i..i+4] = v (a is already unique)
static inline void tern_f4_store(void *a, int64_t i, tern_f4 v, int line) {
    F32Arr_t *x = (F32Arr_t *)a;
    if (TERN_UNLIKELY((uint64_t)i + 4 > (uint64_t)x->len)) tern_f4_oob(i, x->len, line);
    memcpy(x->data + i, &v, 16);
}
static inline tern_f4 tern_f4_fma(tern_f4 a, tern_f4 b, tern_f4 c) {
#if defined(__ARM_NEON)
    return (tern_f4)vfmaq_f32((float32x4_t)c, (float32x4_t)a, (float32x4_t)b);
#elif defined(__FMA__)
    return (tern_f4)_mm_fmadd_ps((__m128)a, (__m128)b, (__m128)c);
#else
    return a * b + c;
#endif
}
static inline float tern_f4_sum(tern_f4 v) {
#if defined(__aarch64__)
    return vaddvq_f32((float32x4_t)v);
#else
    return (v[0] + v[1]) + (v[2] + v[3]);
#endif
}
static inline tern_f4 tern_f4_min(tern_f4 a, tern_f4 b) { tern_i4 m = (tern_i4)(a < b); return (tern_f4)(((tern_i4)a & m) | ((tern_i4)b & ~m)); }
static inline tern_f4 tern_f4_max(tern_f4 a, tern_f4 b) { tern_i4 m = (tern_i4)(a > b); return (tern_f4)(((tern_i4)a & m) | ((tern_i4)b & ~m)); }
static inline tern_f4 tern_f4_abs(tern_f4 a) { return (tern_f4)((tern_i4)a & (tern_i4){ 0x7fffffff, 0x7fffffff, 0x7fffffff, 0x7fffffff }); }
static inline tern_f4 tern_f4_sqrt(tern_f4 a) {
#if defined(__ARM_NEON) && defined(__aarch64__)
    return (tern_f4)vsqrtq_f32((float32x4_t)a);
#elif defined(__SSE2__)
    return (tern_f4)_mm_sqrt_ps((__m128)a);
#elif defined(__wasm_simd128__)
    return (tern_f4)wasm_f32x4_sqrt((v128_t)a);
#else
    return (tern_f4){ sqrtf(a[0]), sqrtf(a[1]), sqrtf(a[2]), sqrtf(a[3]) };
#endif
}
static inline float tern_f4_lane(tern_f4 v, int64_t k, int line) {
    if (TERN_UNLIKELY(k < 0 || k > 3)) tern_panic(line, "simd.lane_f32: the lane is 0 to 3");
    return v[k];
}
static void pr_w(tern_f4 v, bool nested) {
    (void)nested;
    char b[40];
    fputs("f32x4[", stdout);
    for (int k = 0; k < 4; k++) { if (k) fputs(", ", stdout); tern_fmt_f32(b, sizeof b, v[k]); fputs(b, stdout); }
    putchar(']');
}
