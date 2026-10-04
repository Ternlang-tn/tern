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
static void pr_v(tern_b16 v, bool nested) {
    (void)nested;
    fputs("bytes16[", stdout);
    for (int k = 0; k < 16; k++) printf(k ? ", %u" : "%u", (unsigned)v[k]);
    putchar(']');
}
