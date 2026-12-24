// Tern runtime: the crypto module (included when a program imports crypto; TERN_STD_CRYPTO).
// Self-contained C, written for Tern (no third-party code): SHA-256 (ARMv8 SHA instructions
// when the CPU has them), SHA-512, HMAC, PBKDF2, BLAKE2b (RFC 7693) and Argon2id (RFC 9106),
// the OS's secure random numbers, constant-time comparison, hex, base64 and UUIDs.
#ifndef TERN_CRYPTO_H
#define TERN_CRYPTO_H
#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/random.h>
#endif
// the ARMv8 SHA-256 and SHA-512 instructions: built with clang on every arm64 target and used
// when the CPU has them (every Apple arm64 chip has SHA-256; the rest is asked at run time,
// so builds without -mcpu=native, like Linux's generic armv8.2-a, get them too)
#if defined(__aarch64__) && (defined(__ARM_FEATURE_SHA2) || defined(__ARM_FEATURE_CRYPTO) || defined(__clang__))
#include <arm_neon.h>
#define TERN_SHA2_ARM 1
#if defined(__clang__)
#define TERN_SHA512_ARM 1
#endif
#if defined(__linux__)
#include <sys/auxv.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#endif
// the instructions as asm: older clangs' arm_neon.h (Debian's 14) declares the intrinsics only
// when the whole build targets them, not inside a target("sha2") function
#define TC_SHA2 __attribute__((always_inline, target("sha2"))) static inline
#define TC_SHA3 __attribute__((always_inline, target("sha3"))) static inline
TC_SHA2 uint32x4_t tc_sha256su0(uint32x4_t a, uint32x4_t b) { __asm__("sha256su0 %0.4s, %1.4s" : "+w"(a) : "w"(b)); return a; }
TC_SHA2 uint32x4_t tc_sha256su1(uint32x4_t a, uint32x4_t b, uint32x4_t c) { __asm__("sha256su1 %0.4s, %1.4s, %2.4s" : "+w"(a) : "w"(b), "w"(c)); return a; }
#ifdef TERN_SHA512_ARM
TC_SHA3 uint64x2_t tc_sha512h(uint64x2_t a, uint64x2_t b, uint64x2_t c) { __asm__("sha512h %q0, %q1, %2.2d" : "+w"(a) : "w"(b), "w"(c)); return a; }
TC_SHA3 uint64x2_t tc_sha512h2(uint64x2_t a, uint64x2_t b, uint64x2_t c) { __asm__("sha512h2 %q0, %q1, %2.2d" : "+w"(a) : "w"(b), "w"(c)); return a; }
TC_SHA3 uint64x2_t tc_sha512su0(uint64x2_t a, uint64x2_t b) { __asm__("sha512su0 %0.2d, %1.2d" : "+w"(a) : "w"(b)); return a; }
TC_SHA3 uint64x2_t tc_sha512su1(uint64x2_t a, uint64x2_t b, uint64x2_t c) { __asm__("sha512su1 %0.2d, %1.2d, %2.2d" : "+w"(a) : "w"(b), "w"(c)); return a; }
#endif
#endif

TERN_TLS(char tern_crypto_err[160];)
static void tern_crypto_fail(const char *msg) { snprintf(tern_crypto_err, sizeof tern_crypto_err, "%s", msg); }
static Str_t *tern_crypto_error(void) { return str_from(tern_crypto_err, (int64_t)strlen(tern_crypto_err)); }

static inline uint32_t tc_ror32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static inline uint64_t tc_ror64(uint64_t x, int n) { return (x >> n) | (x << (64 - n)); }
static inline uint32_t tc_be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline uint64_t tc_be64(const uint8_t *p) { return (uint64_t)tc_be32(p) << 32 | tc_be32(p + 4); }
static inline uint64_t tc_le64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }   // (every target is little-endian)
static inline void tc_put_be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static inline void tc_put_be64(uint8_t *p, uint64_t v) { tc_put_be32(p, v >> 32); tc_put_be32(p + 4, (uint32_t)v); }
static inline void tc_put_le32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void tc_wipe(void *p, size_t n) { memset(p, 0, n); __asm__ volatile("" : : "r"(p) : "memory"); }   // not optimized away

// ---- SHA-256 (FIPS 180-4)
static const uint32_t tc_k256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

typedef struct { uint32_t h[8]; uint8_t buf[64]; uint64_t n; } tc_sha256;

#ifdef TERN_SHA2_ARM
__attribute__((target("sha2"))) static void tc_sha256_blocks_arm(uint32_t *h, const uint8_t *p, size_t nb) {
    uint32x4_t s0 = vld1q_u32(h), s1 = vld1q_u32(h + 4);
    uint32x4_t k[16];
    for (int i = 0; i < 16; i++) k[i] = vld1q_u32(tc_k256 + 4 * i);
    for (; nb; nb--, p += 64) {
        uint32x4_t a0 = s0, a1 = s1, x, t;
        uint32x4_t m0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p))), m1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16)));
        uint32x4_t m2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 32))), m3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 48)));
// four rounds. sha256h overwrites s0 and sha256h2 needs the old value, so one of them gets a
// copy: copying for sha256h2 (Go's order) keeps the move off the s0 -> sha256h -> s0 chain.
// Written as asm because clang copies for sha256h, which put the move on that chain (-15%).
#define TC_R4(m, i) do { t = vaddq_u32(m, k[i]); \
    __asm__("mov %0.16b, %1.16b\n\tsha256h %q1, %q2, %3.4s\n\tsha256h2 %q2, %q0, %3.4s" : "=&w"(x), "+w"(s0), "+w"(s1) : "w"(t)); } while (0)
#define TC_S4(a, b, c, d) (a = tc_sha256su1(tc_sha256su0(a, b), c, d))
        TC_R4(m0, 0); TC_S4(m0, m1, m2, m3); TC_R4(m1, 1); TC_S4(m1, m2, m3, m0);
        TC_R4(m2, 2); TC_S4(m2, m3, m0, m1); TC_R4(m3, 3); TC_S4(m3, m0, m1, m2);
        TC_R4(m0, 4); TC_S4(m0, m1, m2, m3); TC_R4(m1, 5); TC_S4(m1, m2, m3, m0);
        TC_R4(m2, 6); TC_S4(m2, m3, m0, m1); TC_R4(m3, 7); TC_S4(m3, m0, m1, m2);
        TC_R4(m0, 8); TC_S4(m0, m1, m2, m3); TC_R4(m1, 9); TC_S4(m1, m2, m3, m0);
        TC_R4(m2, 10); TC_S4(m2, m3, m0, m1); TC_R4(m3, 11); TC_S4(m3, m0, m1, m2);
        TC_R4(m0, 12); TC_R4(m1, 13); TC_R4(m2, 14); TC_R4(m3, 15);
#undef TC_R4
#undef TC_S4
        s0 = vaddq_u32(s0, a0);
        s1 = vaddq_u32(s1, a1);
    }
    vst1q_u32(h, s0);
    vst1q_u32(h + 4, s1);
}
// a CPU feature, asked once (a benign race: every thread computes the same answer)
static bool tc_cpu_has(int *cache, int hwcap_bit, const char *apple_name) {
    int v = __atomic_load_n(cache, __ATOMIC_RELAXED);
    if (v < 0) {
        v = 0;
#if defined(__linux__)
        v = (int)((getauxval(AT_HWCAP) >> hwcap_bit) & 1);
#elif defined(__APPLE__)
        int x = 0;
        size_t n = sizeof x;
        v = sysctlbyname(apple_name, &x, &n, NULL, 0) == 0 && x;
#endif
        (void)hwcap_bit; (void)apple_name;
        __atomic_store_n(cache, v, __ATOMIC_RELAXED);
    }
    return v;
}
static bool tc_have_sha2(void) {
#if defined(__ARM_FEATURE_SHA2) || defined(__ARM_FEATURE_CRYPTO) || defined(__APPLE__)
    return true;
#else
    static int have = -1;
    return tc_cpu_has(&have, 6, "");             // HWCAP_SHA2
#endif
}
#endif
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
// the x86 SHA extensions (Intel since Goldmont / Ice Lake, AMD since Zen), asked at run time
#include <immintrin.h>
#include <cpuid.h>
#define TERN_SHA2_X86 1
// x86 SHA extensions: two rounds per sha256rnds2; the state lives as ABEF / CDGH
__attribute__((target("sha,sse4.1"))) static void tc_sha256_blocks_x86(uint32_t *h, const uint8_t *p, size_t nb) {
    const __m128i bswap = _mm_set_epi64x(0x0c0d0e0f08090a0bULL, 0x0405060700010203ULL);
    __m128i t = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i *)h), 0xB1);          // CDAB
    __m128i s1 = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i *)(h + 4)), 0x1B);    // EFGH
    __m128i s0 = _mm_alignr_epi8(t, s1, 8);                                            // ABEF
    s1 = _mm_blend_epi16(s1, t, 0xF0);                                                 // CDGH
    for (; nb; nb--, p += 64) {
        __m128i a0 = s0, a1 = s1, m[4], k;
        for (int i = 0; i < 4; i++) m[i] = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(p + 16 * i)), bswap);
#pragma clang loop unroll(full)
        for (int g = 0; g < 16; g++) {
            __m128i cur = m[g & 3];
            k = _mm_add_epi32(cur, _mm_loadu_si128((const __m128i *)(tc_k256 + 4 * g)));
            s1 = _mm_sha256rnds2_epu32(s1, s0, k);
            if (g >= 3 && g <= 14) {
                __m128i nx = _mm_add_epi32(m[(g + 1) & 3], _mm_alignr_epi8(cur, m[(g - 1) & 3], 4));
                m[(g + 1) & 3] = _mm_sha256msg2_epu32(nx, cur);
            }
            s0 = _mm_sha256rnds2_epu32(s0, s1, _mm_shuffle_epi32(k, 0x0E));
            if (g >= 1 && g <= 12) m[(g - 1) & 3] = _mm_sha256msg1_epu32(m[(g - 1) & 3], cur);
        }
        s0 = _mm_add_epi32(s0, a0);
        s1 = _mm_add_epi32(s1, a1);
    }
    t = _mm_shuffle_epi32(s0, 0x1B);                // FEBA
    s1 = _mm_shuffle_epi32(s1, 0xB1);               // DCHG
    _mm_storeu_si128((__m128i *)h, _mm_blend_epi16(t, s1, 0xF0));          // DCBA
    _mm_storeu_si128((__m128i *)(h + 4), _mm_alignr_epi8(s1, t, 8));       // HGFE
}
static bool tc_have_shani(void) {
    static int have = -1;           // (a benign race: every thread computes the same answer)
    int v = __atomic_load_n(&have, __ATOMIC_RELAXED);
    if (v < 0) {
        unsigned a, b, c, d;
        v = __get_cpuid(1, &a, &b, &c, &d) && (c & bit_SSE4_1) && (c & bit_SSSE3) &&
            __get_cpuid_count(7, 0, &a, &b, &c, &d) && ((b >> 29) & 1);
        __atomic_store_n(&have, v, __ATOMIC_RELAXED);
    }
    return v;
}
#endif
static void tc_sha256_blocks(uint32_t *h, const uint8_t *p, size_t nb) {
#ifdef TERN_SHA2_ARM
    if (tc_have_sha2()) { tc_sha256_blocks_arm(h, p, nb); return; }
#endif
#ifdef TERN_SHA2_X86
    if (tc_have_shani()) { tc_sha256_blocks_x86(h, p, nb); return; }
#endif
    for (; nb; nb--, p += 64) {
        uint32_t w[64], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
        for (int i = 0; i < 16; i++) w[i] = tc_be32(p + 4 * i);
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = tc_ror32(w[i - 15], 7) ^ tc_ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = tc_ror32(w[i - 2], 17) ^ tc_ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        for (int i = 0; i < 64; i++) {
            uint32_t t1 = k + (tc_ror32(e, 6) ^ tc_ror32(e, 11) ^ tc_ror32(e, 25)) + ((e & f) ^ (~e & g)) + tc_k256[i] + w[i];
            uint32_t t2 = (tc_ror32(a, 2) ^ tc_ror32(a, 13) ^ tc_ror32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            k = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += k;
    }
}
static void tc_sha256_init(tc_sha256 *c) {
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(c->h, iv, sizeof iv);
    c->n = 0;
}
static void tc_sha256_update(tc_sha256 *c, const void *data, size_t n) {
    const uint8_t *p = data;
    size_t used = c->n % 64;
    c->n += n;
    if (used) {
        size_t take = 64 - used < n ? 64 - used : n;
        memcpy(c->buf + used, p, take);
        p += take; n -= take;
        if (used + take < 64) return;
        tc_sha256_blocks(c->h, c->buf, 1);
    }
    if (n >= 64) { tc_sha256_blocks(c->h, p, n / 64); p += n / 64 * 64; n %= 64; }
    memcpy(c->buf, p, n);
}
static void tc_sha256_final(tc_sha256 *c, uint8_t out[32]) {
    uint64_t bits = c->n * 8;
    size_t used = c->n % 64;
    c->buf[used++] = 0x80;
    if (used > 56) { memset(c->buf + used, 0, 64 - used); tc_sha256_blocks(c->h, c->buf, 1); used = 0; }
    memset(c->buf + used, 0, 56 - used);
    tc_put_be64(c->buf + 56, bits);
    tc_sha256_blocks(c->h, c->buf, 1);
    for (int i = 0; i < 8; i++) tc_put_be32(out + 4 * i, c->h[i]);
}

// ---- SHA-512
static const uint64_t tc_k512[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL, 0x3956c25bf348b538ULL,
    0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL, 0xd807aa98a3030242ULL, 0x12835b0145706fbeULL,
    0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL, 0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL,
    0xc19bf174cf692694ULL, 0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL, 0x983e5152ee66dfabULL,
    0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL, 0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
    0x06ca6351e003826fULL, 0x142929670a0e6e70ULL, 0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL,
    0x53380d139d95b3dfULL, 0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL, 0xd192e819d6ef5218ULL,
    0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL, 0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL,
    0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL, 0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL,
    0x682e6ff3d6b2b8a3ULL, 0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL, 0xca273eceea26619cULL,
    0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL, 0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL,
    0x113f9804bef90daeULL, 0x1b710b35131c471bULL, 0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL,
    0x431d67c49c100d4cULL, 0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL};

typedef struct { uint64_t h[8]; uint8_t buf[128]; uint64_t n; } tc_sha512;

#ifdef TERN_SHA512_ARM
// two rounds a step; the state's four pairs rotate roles each step (ab cd ef gh -> gh ab cd ef)
__attribute__((target("sha3"))) static void tc_sha512_blocks_arm(uint64_t *h, const uint8_t *p, size_t nb) {
    uint64x2_t s0 = vld1q_u64(h), s1 = vld1q_u64(h + 2), s2 = vld1q_u64(h + 4), s3 = vld1q_u64(h + 6);
    for (; nb; nb--, p += 128) {
        uint64x2_t a0 = s0, a1 = s1, a2 = s2, a3 = s3, m[8], t;
        for (int i = 0; i < 8; i++) m[i] = vreinterpretq_u64_u8(vrev64q_u8(vld1q_u8(p + 16 * i)));
#define TC_R2(j, a, b, c, d) (t = vaddq_u64(m[(j) & 7], vld1q_u64(tc_k512 + 2 * (j))), \
        t = vaddq_u64(vextq_u64(t, t, 1), d), \
        t = tc_sha512h(t, vextq_u64(c, d, 1), vextq_u64(b, c, 1)), \
        d = tc_sha512h2(t, b, a), b = vaddq_u64(b, t))
#define TC_U2(j) (m[(j) & 7] = tc_sha512su1(tc_sha512su0(m[(j) & 7], m[((j) + 1) & 7]), m[((j) + 7) & 7], \
                                               vextq_u64(m[((j) + 4) & 7], m[((j) + 5) & 7], 1)))
#pragma clang loop unroll(full)
        for (int j = 0; j < 40; j += 4) {
            TC_R2(j, s0, s1, s2, s3); if (j < 32) TC_U2(j);
            TC_R2(j + 1, s3, s0, s1, s2); if (j < 32) TC_U2(j + 1);
            TC_R2(j + 2, s2, s3, s0, s1); if (j < 32) TC_U2(j + 2);
            TC_R2(j + 3, s1, s2, s3, s0); if (j < 32) TC_U2(j + 3);
        }
#undef TC_R2
#undef TC_U2
        s0 = vaddq_u64(s0, a0); s1 = vaddq_u64(s1, a1); s2 = vaddq_u64(s2, a2); s3 = vaddq_u64(s3, a3);
    }
    vst1q_u64(h, s0); vst1q_u64(h + 2, s1); vst1q_u64(h + 4, s2); vst1q_u64(h + 6, s3);
}
static bool tc_have_sha512(void) {
#if defined(__ARM_FEATURE_SHA512)
    return true;
#else
    static int have = -1;
    return tc_cpu_has(&have, 21, "hw.optional.armv8_2_sha512");   // HWCAP_SHA512
#endif
}
#endif
static void tc_sha512_blocks(uint64_t *h, const uint8_t *p, size_t nb) {
#ifdef TERN_SHA512_ARM
    if (tc_have_sha512()) { tc_sha512_blocks_arm(h, p, nb); return; }
#endif
    for (; nb; nb--, p += 128) {
        uint64_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
        for (int i = 0; i < 16; i++) w[i] = tc_be64(p + 8 * i);
        for (int i = 16; i < 80; i++) {
            uint64_t s0 = tc_ror64(w[i - 15], 1) ^ tc_ror64(w[i - 15], 8) ^ (w[i - 15] >> 7);
            uint64_t s1 = tc_ror64(w[i - 2], 19) ^ tc_ror64(w[i - 2], 61) ^ (w[i - 2] >> 6);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        for (int i = 0; i < 80; i++) {
            uint64_t t1 = k + (tc_ror64(e, 14) ^ tc_ror64(e, 18) ^ tc_ror64(e, 41)) + ((e & f) ^ (~e & g)) + tc_k512[i] + w[i];
            uint64_t t2 = (tc_ror64(a, 28) ^ tc_ror64(a, 34) ^ tc_ror64(a, 39)) + ((a & b) ^ (a & c) ^ (b & c));
            k = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += k;
    }
}
static void tc_sha512_init(tc_sha512 *c) {
    static const uint64_t iv[8] = {0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
                                   0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL};
    memcpy(c->h, iv, sizeof iv);
    c->n = 0;
}
static void tc_sha512_update(tc_sha512 *c, const void *data, size_t n) {
    const uint8_t *p = data;
    size_t used = c->n % 128;
    c->n += n;
    if (used) {
        size_t take = 128 - used < n ? 128 - used : n;
        memcpy(c->buf + used, p, take);
        p += take; n -= take;
        if (used + take < 128) return;
        tc_sha512_blocks(c->h, c->buf, 1);
    }
    if (n >= 128) { tc_sha512_blocks(c->h, p, n / 128); p += n / 128 * 128; n %= 128; }
    memcpy(c->buf, p, n);
}
static void tc_sha512_final(tc_sha512 *c, uint8_t out[64]) {
    uint64_t bits = c->n * 8;
    size_t used = c->n % 128;
    c->buf[used++] = 0x80;
    if (used > 112) { memset(c->buf + used, 0, 128 - used); tc_sha512_blocks(c->h, c->buf, 1); used = 0; }
    memset(c->buf + used, 0, 120 - used);
    tc_put_be64(c->buf + 120, bits);            // (the high 64 bits of the 128-bit length are zero)
    tc_sha512_blocks(c->h, c->buf, 1);
    for (int i = 0; i < 8; i++) tc_put_be64(out + 8 * i, c->h[i]);
}

// ---- HMAC (RFC 2104), PBKDF2 (RFC 8018)
typedef struct { tc_sha256 in, out; } tc_hmac256_ctx;
static void tc_hmac256_init(tc_hmac256_ctx *m, const uint8_t *key, size_t kn) {
    uint8_t k[64] = {0}, pad[64];
    if (kn > 64) { tc_sha256 c; tc_sha256_init(&c); tc_sha256_update(&c, key, kn); tc_sha256_final(&c, k); }
    else memcpy(k, key, kn);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36;
    tc_sha256_init(&m->in); tc_sha256_update(&m->in, pad, 64);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5c;
    tc_sha256_init(&m->out); tc_sha256_update(&m->out, pad, 64);
    tc_wipe(k, sizeof k);
}
static void tc_hmac256_final(tc_hmac256_ctx *m, uint8_t out[32]) {
    uint8_t d[32];
    tc_sha256_final(&m->in, d);
    tc_sha256_update(&m->out, d, 32);
    tc_sha256_final(&m->out, out);
}
static void tc_hmac256(const uint8_t *key, size_t kn, const uint8_t *msg, size_t n, uint8_t out[32]) {
    tc_hmac256_ctx m;
    tc_hmac256_init(&m, key, kn);
    tc_sha256_update(&m.in, msg, n);
    tc_hmac256_final(&m, out);
}
static void tc_hmac512(const uint8_t *key, size_t kn, const uint8_t *msg, size_t n, uint8_t out[64]) {
    uint8_t k[128] = {0}, pad[128], d[64];
    tc_sha512 c;
    if (kn > 128) { tc_sha512_init(&c); tc_sha512_update(&c, key, kn); tc_sha512_final(&c, k); }
    else memcpy(k, key, kn);
    for (int i = 0; i < 128; i++) pad[i] = k[i] ^ 0x36;
    tc_sha512_init(&c); tc_sha512_update(&c, pad, 128); tc_sha512_update(&c, msg, n); tc_sha512_final(&c, d);
    for (int i = 0; i < 128; i++) pad[i] = k[i] ^ 0x5c;
    tc_sha512_init(&c); tc_sha512_update(&c, pad, 128); tc_sha512_update(&c, d, 64); tc_sha512_final(&c, out);
    tc_wipe(k, sizeof k);
}
static void tc_pbkdf2_sha256(const uint8_t *pw, size_t pn, const uint8_t *salt, size_t sn, uint64_t iters,
                             uint8_t *out, size_t len) {
    tc_hmac256_ctx base;
    tc_hmac256_init(&base, pw, pn);          // the keyed inner / outer states, reused for every iteration
    uint8_t blk[64] = {0};                   // a 32-byte message after a 64-byte key block, padded
    blk[32] = 0x80;
    tc_put_be64(blk + 56, (64 + 32) * 8);
    for (uint32_t block = 1; len > 0; block++) {
        uint8_t u[32], t[32], be[4];
        tc_hmac256_ctx m = base;
        tc_sha256_update(&m.in, salt, sn);
        tc_put_be32(be, block);
        tc_sha256_update(&m.in, be, 4);
        tc_hmac256_final(&m, u);
        memcpy(t, u, 32);
        for (uint64_t i = 1; i < iters; i++) {
            uint32_t h[8];
            memcpy(blk, u, 32);
            memcpy(h, base.in.h, 32);
            tc_sha256_blocks(h, blk, 1);
            for (int j = 0; j < 8; j++) tc_put_be32(blk + 4 * j, h[j]);
            memcpy(h, base.out.h, 32);
            tc_sha256_blocks(h, blk, 1);
            for (int j = 0; j < 8; j++) tc_put_be32(u + 4 * j, h[j]);
            for (int j = 0; j < 32; j++) t[j] ^= u[j];
        }
        size_t take = len < 32 ? len : 32;
        memcpy(out, t, take);
        out += take; len -= take;
    }
}

// ---- BLAKE2b (RFC 7693), for Argon2
typedef struct { uint64_t h[8], t; uint8_t buf[128]; size_t used, outlen; } tc_b2b;
static const uint64_t tc_b2b_iv[8] = {0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
                                      0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL};
static const uint8_t tc_b2b_sigma[12][16] = {
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}, {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
    {11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4}, {7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
    {9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13}, {2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
    {12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11}, {13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
    {6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5}, {10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0},
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}, {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3}};
#define TC_B2G(a, b, c, d, x, y) do { a = a + b + (x); d = tc_ror64(d ^ a, 32); c = c + d; b = tc_ror64(b ^ c, 24); \
    a = a + b + (y); d = tc_ror64(d ^ a, 16); c = c + d; b = tc_ror64(b ^ c, 63); } while (0)
static void tc_b2b_compress(tc_b2b *s, bool last) {
    uint64_t v[16], m[16];
    for (int i = 0; i < 8; i++) { v[i] = s->h[i]; v[i + 8] = tc_b2b_iv[i]; }
    v[12] ^= s->t;
    if (last) v[14] = ~v[14];
    for (int i = 0; i < 16; i++) m[i] = tc_le64(s->buf + 8 * i);
    for (int r = 0; r < 12; r++) {
        const uint8_t *z = tc_b2b_sigma[r];
        TC_B2G(v[0], v[4], v[8], v[12], m[z[0]], m[z[1]]);
        TC_B2G(v[1], v[5], v[9], v[13], m[z[2]], m[z[3]]);
        TC_B2G(v[2], v[6], v[10], v[14], m[z[4]], m[z[5]]);
        TC_B2G(v[3], v[7], v[11], v[15], m[z[6]], m[z[7]]);
        TC_B2G(v[0], v[5], v[10], v[15], m[z[8]], m[z[9]]);
        TC_B2G(v[1], v[6], v[11], v[12], m[z[10]], m[z[11]]);
        TC_B2G(v[2], v[7], v[8], v[13], m[z[12]], m[z[13]]);
        TC_B2G(v[3], v[4], v[9], v[14], m[z[14]], m[z[15]]);
    }
    for (int i = 0; i < 8; i++) s->h[i] ^= v[i] ^ v[i + 8];
}
static void tc_b2b_init(tc_b2b *s, size_t outlen) {      // unkeyed, 1..64 bytes out
    memcpy(s->h, tc_b2b_iv, sizeof s->h);
    s->h[0] ^= 0x01010000 ^ (uint64_t)outlen;
    s->t = 0; s->used = 0; s->outlen = outlen;
}
static void tc_b2b_update(tc_b2b *s, const void *data, size_t n) {
    const uint8_t *p = data;
    while (n > 0) {
        if (s->used == 128) { s->t += 128; tc_b2b_compress(s, false); s->used = 0; }
        size_t take = 128 - s->used < n ? 128 - s->used : n;
        memcpy(s->buf + s->used, p, take);
        s->used += take; p += take; n -= take;
    }
}
static void tc_b2b_final(tc_b2b *s, uint8_t *out) {
    s->t += s->used;
    memset(s->buf + s->used, 0, 128 - s->used);
    tc_b2b_compress(s, true);
    uint8_t full[64];
    memcpy(full, s->h, 64);
    memcpy(out, full, s->outlen);
}
static void tc_b2b_u32(tc_b2b *s, uint32_t v) { uint8_t b[4]; tc_put_le32(b, v); tc_b2b_update(s, b, 4); }

// ---- Argon2id (RFC 9106, version 0x13)
typedef struct { uint64_t v[128]; } tc_ablock;

static void tc_argon_hprime(uint8_t *out, size_t outlen, const uint8_t *in, size_t n) {   // H' (variable length)
    tc_b2b s;
    if (outlen <= 64) {
        tc_b2b_init(&s, outlen); tc_b2b_u32(&s, (uint32_t)outlen); tc_b2b_update(&s, in, n); tc_b2b_final(&s, out);
        return;
    }
    uint8_t v[64];
    tc_b2b_init(&s, 64); tc_b2b_u32(&s, (uint32_t)outlen); tc_b2b_update(&s, in, n); tc_b2b_final(&s, v);
    memcpy(out, v, 32); out += 32; outlen -= 32;
    while (outlen > 64) {
        tc_b2b_init(&s, 64); tc_b2b_update(&s, v, 64); tc_b2b_final(&s, v);
        memcpy(out, v, 32); out += 32; outlen -= 32;
    }
    tc_b2b_init(&s, outlen); tc_b2b_update(&s, v, 64); tc_b2b_final(&s, out);
}
static inline uint64_t tc_blamka(uint64_t x, uint64_t y) { return x + y + 2 * (uint64_t)(uint32_t)x * (uint32_t)y; }
#define TC_AG(a, b, c, d) do { a = tc_blamka(a, b); d = tc_ror64(d ^ a, 32); c = tc_blamka(c, d); b = tc_ror64(b ^ c, 24); \
    a = tc_blamka(a, b); d = tc_ror64(d ^ a, 16); c = tc_blamka(c, d); b = tc_ror64(b ^ c, 63); } while (0)
#define TC_AROUND(v0, v1, v2, v3, v4, v5, v6, v7, v8, v9, v10, v11, v12, v13, v14, v15) do { \
    TC_AG(v0, v4, v8, v12); TC_AG(v1, v5, v9, v13); TC_AG(v2, v6, v10, v14); TC_AG(v3, v7, v11, v15); \
    TC_AG(v0, v5, v10, v15); TC_AG(v1, v6, v11, v12); TC_AG(v2, v7, v8, v13); TC_AG(v3, v4, v9, v14); } while (0)

// next = G(prev, ref) (xor: next ^= G(prev, ref), passes after the first)
static void tc_argon_fill(const tc_ablock *prev, const tc_ablock *ref, tc_ablock *next, bool xor) {
    tc_ablock r;
    for (int i = 0; i < 128; i++) r.v[i] = prev->v[i] ^ ref->v[i];
    if (xor) for (int i = 0; i < 128; i++) next->v[i] ^= r.v[i];
    else *next = r;
    uint64_t *v = r.v;
    for (int i = 0; i < 8; i++) {
        uint64_t *q = v + 16 * i;
        TC_AROUND(q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7], q[8], q[9], q[10], q[11], q[12], q[13], q[14], q[15]);
    }
    for (int i = 0; i < 8; i++) {
        uint64_t *q = v + 2 * i;
        TC_AROUND(q[0], q[1], q[16], q[17], q[32], q[33], q[48], q[49], q[64], q[65], q[80], q[81], q[96], q[97], q[112], q[113]);
    }
    for (int i = 0; i < 128; i++) next->v[i] ^= r.v[i];
}

// The 19 MB or more a password hash works in, straight from the system and back to it: freed with free(),
// it stays with the process for good, and a server that hashed one password would idle at 20 MB.
static tc_ablock *tc_argon_blocks(size_t bytes) {
#if defined(_WIN32) || defined(__wasm__)
    return malloc(bytes);
#else
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? NULL : p;
#endif
}

static void tc_argon_release(tc_ablock *B, size_t bytes) {
#if defined(_WIN32) || defined(__wasm__)
    tc_wipe(B, bytes);
    free(B);
#else
    munmap(B, bytes);                                   // (the system clears pages before anyone gets them)
#endif
}

// false: bad parameters or out of memory (tern_crypto_err says which)
static bool tc_argon2id(const uint8_t *pw, size_t pn, const uint8_t *salt, size_t sn, const uint8_t *secret, size_t kn,
                        const uint8_t *ad, size_t an, uint32_t t, uint32_t m, uint32_t p, uint8_t *out, size_t outlen) {
    if (p < 1 || p > 255 || t < 1 || outlen < 4 || sn < 8 || m < 8 * p || m > (1u << 22)) {
        tern_crypto_fail(sn < 8 ? "argon2id: the salt must be at least 8 bytes" :
                         "argon2id: bad parameters (need t >= 1, 1 <= p <= 255, 8*p <= m_kib <= 4194304, length >= 4)");
        return false;
    }
    uint32_t seg = m / (4 * p), q = seg * 4, total = q * p;
    tc_ablock *B = tc_argon_blocks((size_t)total * sizeof(tc_ablock));
    if (!B) { tern_crypto_fail("argon2id: out of memory"); return false; }
    uint8_t h0[72];
    tc_b2b s;
    tc_b2b_init(&s, 64);
    tc_b2b_u32(&s, p); tc_b2b_u32(&s, (uint32_t)outlen); tc_b2b_u32(&s, m); tc_b2b_u32(&s, t);
    tc_b2b_u32(&s, 0x13); tc_b2b_u32(&s, 2);
    tc_b2b_u32(&s, (uint32_t)pn); tc_b2b_update(&s, pw, pn);
    tc_b2b_u32(&s, (uint32_t)sn); tc_b2b_update(&s, salt, sn);
    tc_b2b_u32(&s, (uint32_t)kn); tc_b2b_update(&s, secret, kn);
    tc_b2b_u32(&s, (uint32_t)an); tc_b2b_update(&s, ad, an);
    tc_b2b_final(&s, h0);
    for (uint32_t l = 0; l < p; l++)
        for (uint32_t j = 0; j < 2; j++) {
            tc_put_le32(h0 + 64, j); tc_put_le32(h0 + 68, l);
            tc_argon_hprime((uint8_t *)&B[l * q + j], 1024, h0, 72);
        }
    tc_ablock zero, input, addr;
    memset(&zero, 0, sizeof zero);
    for (uint32_t pass = 0; pass < t; pass++)
        for (uint32_t sl = 0; sl < 4; sl++)
            for (uint32_t l = 0; l < p; l++) {
                bool indep = pass == 0 && sl < 2;       // Argon2id: data-independent for the first half pass
                uint32_t start = pass == 0 && sl == 0 ? 2 : 0;
                if (indep) {
                    memset(&input, 0, sizeof input);
                    input.v[0] = pass; input.v[1] = l; input.v[2] = sl; input.v[3] = total; input.v[4] = t; input.v[5] = 2;
                    if (start == 2) { input.v[6]++; tc_argon_fill(&zero, &input, &addr, false); tc_argon_fill(&zero, &addr, &addr, false); }
                }
                for (uint32_t i = start; i < seg; i++) {
                    uint32_t col = sl * seg + i, prev = col == 0 ? q - 1 : col - 1;
                    uint64_t rnd;
                    if (indep) {
                        if (i % 128 == 0) { input.v[6]++; tc_argon_fill(&zero, &input, &addr, false); tc_argon_fill(&zero, &addr, &addr, false); }
                        rnd = addr.v[i % 128];
                    } else {
                        rnd = B[l * q + prev].v[0];
                    }
                    uint32_t rl = pass == 0 && sl == 0 ? l : (uint32_t)((rnd >> 32) % p);
                    bool same = rl == l;
                    uint64_t area;
                    if (pass == 0) area = same ? (uint64_t)sl * seg + i - 1 : (uint64_t)sl * seg - (i == 0 ? 1 : 0);
                    else area = same ? (uint64_t)q - seg + i - 1 : (uint64_t)q - seg - (i == 0 ? 1 : 0);
                    uint64_t x = (uint32_t)rnd;
                    x = (x * x) >> 32;
                    uint64_t rel = area - 1 - ((area * x) >> 32);
                    uint64_t sp = pass == 0 || sl == 3 ? 0 : (uint64_t)(sl + 1) * seg;
                    uint32_t ref = (uint32_t)((sp + rel) % q);
                    tc_argon_fill(&B[l * q + prev], &B[rl * q + ref], &B[l * q + col], pass > 0);
                }
            }
    tc_ablock c = B[q - 1];
    for (uint32_t l = 1; l < p; l++)
        for (int i = 0; i < 128; i++) c.v[i] ^= B[l * q + q - 1].v[i];
    tc_argon_hprime(out, outlen, (const uint8_t *)&c, 1024);
    tc_argon_release(B, (size_t)total * sizeof(tc_ablock));
    tc_wipe(&c, sizeof c);
    return true;
}

// ---- secure random bytes from the OS
static void tc_random(void *buf, size_t n) {
#if defined(__APPLE__) || defined(__ANDROID__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    arc4random_buf(buf, n);
#elif defined(__linux__)
    uint8_t *p = buf;
    while (n > 0) {
        ssize_t r = getrandom(p, n, 0);
        if (r < 0) { if (errno == EINTR) continue; tern_panic(0, "crypto: the OS random number generator failed"); }
        p += r; n -= (size_t)r;
    }
#else
    uint8_t *p = buf;                 // wasm (WASI random_get), other POSIX systems
    while (n > 0) {
        size_t take = n < 256 ? n : 256;
        if (getentropy(p, take) != 0) tern_panic(0, "crypto: the OS random number generator failed");
        p += take; n -= take;
    }
#endif
}

// ---- hex and base64
static const char tc_hexd[] = "0123456789abcdef";
static void tc_hex(char *out, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) { out[2 * i] = tc_hexd[p[i] >> 4]; out[2 * i + 1] = tc_hexd[p[i] & 15]; }
}
static int tc_hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static const char tc_b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char tc_b64u[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
static size_t tc_b64_enc(char *out, const uint8_t *p, size_t n, bool url, bool pad) {
    const char *a = url ? tc_b64u : tc_b64;
    size_t o = 0, i = 0;
    for (; i + 3 <= n; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16 | (uint32_t)p[i + 1] << 8 | p[i + 2];
        out[o++] = a[v >> 18]; out[o++] = a[(v >> 12) & 63]; out[o++] = a[(v >> 6) & 63]; out[o++] = a[v & 63];
    }
    if (n - i == 1) {
        uint32_t v = (uint32_t)p[i] << 16;
        out[o++] = a[v >> 18]; out[o++] = a[(v >> 12) & 63];
        if (pad) { out[o++] = '='; out[o++] = '='; }
    } else if (n - i == 2) {
        uint32_t v = (uint32_t)p[i] << 16 | (uint32_t)p[i + 1] << 8;
        out[o++] = a[v >> 18]; out[o++] = a[(v >> 12) & 63]; out[o++] = a[(v >> 6) & 63];
        if (pad) out[o++] = '=';
    }
    return o;
}
// each character's 6-bit value, or -1 (not base64: whitespace, '=', anything else)
static int8_t tc_b64_rev[2][256];
static const int8_t *tc_b64_table(bool url) {
    static int ready;
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) {     // (racing threads write the same values)
        for (int u = 0; u < 2; u++) {
            memset(tc_b64_rev[u], -1, 256);
            const char *a = u ? tc_b64u : tc_b64;
            for (int i = 0; i < 64; i++) tc_b64_rev[u][(unsigned char)a[i]] = (int8_t)i;
        }
        __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
    }
    return tc_b64_rev[url];
}
// hex and base64 decoding 16 characters at a time, in portable vector C (NEON, SSE2, wasm SIMD;
// wasm without SIMD keeps the scalar loops, which are 2-8x faster than vectors split into lanes)
#if defined(__wasm__) && !defined(__wasm_simd128__)
#define TC_DEC16 0
#else
#define TC_DEC16 1
#endif
typedef uint8_t tc_u8x16 __attribute__((vector_size(16)));
typedef uint8_t tc_u8x8 __attribute__((vector_size(8)));
typedef uint32_t tc_u32x4 __attribute__((vector_size(16)));
static inline bool tc_all_set(tc_u8x16 m) {
    uint64_t w[2];
    memcpy(w, &m, 16);
    return (w[0] & w[1]) == UINT64_MAX;
}
// 16 hex digits -> 8 bytes; false if any isn't a hex digit
static inline bool tc_unhex16(uint8_t *o, const char *s) {
    tc_u8x16 c;
    memcpy(&c, s, 16);
    tc_u8x16 d = c - '0', l = (c | 0x20) - 'a';
    tc_u8x16 isd = (tc_u8x16)(d <= 9), isl = (tc_u8x16)(l <= 5);
    tc_u8x16 v = (d & isd) | ((l + 10) & isl);
    tc_u8x8 hi = __builtin_shufflevector(v, v, 0, 2, 4, 6, 8, 10, 12, 14), lo = __builtin_shufflevector(v, v, 1, 3, 5, 7, 9, 11, 13, 15);
    tc_u8x8 r = (hi << 4) | lo;
    memcpy(o, &r, 8);
    return tc_all_set(isd | isl);
}
// 16 base64 characters -> 12 bytes, but it stores 16; false if any isn't a plain base64
// character (padding, whitespace, junk: those go to the caller's slower loops)
static inline bool tc_b64_dec16(uint8_t *o, const char *s, bool url) {
    tc_u8x16 c;
    memcpy(&c, s, 16);
    tc_u8x16 up = (tc_u8x16)((tc_u8x16)(c - 'A') <= 25), lo = (tc_u8x16)((tc_u8x16)(c - 'a') <= 25),
             dg = (tc_u8x16)((tc_u8x16)(c - '0') <= 9), p62 = (tc_u8x16)(c == (uint8_t)(url ? '-' : '+')),
             p63 = (tc_u8x16)(c == (uint8_t)(url ? '_' : '/'));
    if (!tc_all_set(up | lo | dg | p62 | p63)) return false;
    tc_u8x16 v = ((c - 'A') & up) | ((c - ('a' - 26)) & lo) | ((c + (52 - '0')) & dg) | (62 & p62) | (63 & p63);
    tc_u32x4 w = (tc_u32x4)v;     // a lane holds characters a b c d in bytes 0..3
    w = (w & 0x3f) << 18 | (w >> 8 & 0x3f) << 12 | (w >> 16 & 0x3f) << 6 | w >> 24;
    tc_u8x16 b = (tc_u8x16)w;     // the 24 bits, little-endian: the output is bytes 2 1 0 of each lane
    tc_u8x16 r = __builtin_shufflevector(b, b, 2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, 0, 0, 0, 0);
    memcpy(o, &r, 16);
    return true;
}
// -> bytes written, or -1 (bad input). Whitespace is skipped; padding is optional.
static int64_t tc_b64_dec(uint8_t *out, const char *s, size_t n, bool url) {
    uint32_t acc = 0;
    int bits = 0;
    int64_t o = 0;
    bool padded = false;
    size_t i = 0;
    // 16 plain characters at a time while 24 remain: the 16-byte stores then end before 3n/4 - 2,
    // inside any buffer sized for the output
    for (; TC_DEC16 && i + 24 <= n; i += 16, o += 12)
        if (!tc_b64_dec16(out + o, s + i, url)) break;
    // four plain characters at a time (3 bytes); padding, whitespace, and errors fall to the loop
    const int8_t *t = tc_b64_table(url);
    for (; i + 4 <= n; i += 4) {
        int32_t a = t[(unsigned char)s[i]], b = t[(unsigned char)s[i + 1]], c = t[(unsigned char)s[i + 2]], d = t[(unsigned char)s[i + 3]];
        if ((a | b | c | d) < 0) break;
        uint32_t v = (uint32_t)a << 18 | (uint32_t)b << 12 | (uint32_t)c << 6 | (uint32_t)d;
        out[o] = (uint8_t)(v >> 16); out[o + 1] = (uint8_t)(v >> 8); out[o + 2] = (uint8_t)v;
        o += 3;
    }
    for (; i < n; i++) {
        int c = (unsigned char)s[i], v;
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
        if (c == '=') { padded = true; continue; }
        if (padded) return -1;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == (url ? '-' : '+')) v = 62;
        else if (c == (url ? '_' : '/')) v = 63;
        else return -1;
        acc = acc << 6 | (uint32_t)v;
        bits += 6;
        if (bits >= 8) { bits -= 8; out[o++] = (uint8_t)(acc >> bits); }
    }
    if (bits >= 6 || (acc & ((1u << bits) - 1)) != 0) return -1;     // a lone char, or stray low bits
    return o;
}

// ---- SHA-1 (RFC 3174): broken for collision resistance, still what HMAC-SHA1 in TOTP
// (RFC 6238, every authenticator app) and some older protocols need
static void tc_sha1_block(uint32_t h[5], const uint8_t *p) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 80; i++) { uint32_t x = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]; w[i] = x << 1 | x >> 31; }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
        else { f = b ^ c ^ d; k = 0xCA62C1D6; }
        uint32_t t = (a << 5 | a >> 27) + f + e + k + w[i];
        e = d; d = c; c = b << 30 | b >> 2; b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}
static void tc_sha1(const uint8_t *data, size_t n, uint8_t out[20]) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    size_t i = 0;
    for (; i + 64 <= n; i += 64) tc_sha1_block(h, data + i);
    uint8_t tail[128] = {0};
    size_t r = n - i;
    memcpy(tail, data + i, r);
    tail[r] = 0x80;
    size_t tl = r + 9 <= 64 ? 64 : 128;
    uint64_t bits = (uint64_t)n * 8;
    for (int j = 0; j < 8; j++) tail[tl - 1 - j] = (uint8_t)(bits >> (8 * j));
    tc_sha1_block(h, tail);
    if (tl == 128) tc_sha1_block(h, tail + 64);
    for (int j = 0; j < 5; j++) { out[4 * j] = (uint8_t)(h[j] >> 24); out[4 * j + 1] = (uint8_t)(h[j] >> 16); out[4 * j + 2] = (uint8_t)(h[j] >> 8); out[4 * j + 3] = (uint8_t)h[j]; }
}
static void tc_hmac1(const uint8_t *k, size_t kn, const uint8_t *m, size_t mn, uint8_t out[20]) {
    uint8_t key[64] = {0}, ipad[64], opad[64], inner[20];
    if (kn > 64) tc_sha1(k, kn, key); else memcpy(key, k, kn);
    for (int i = 0; i < 64; i++) { ipad[i] = key[i] ^ 0x36; opad[i] = key[i] ^ 0x5c; }
    uint8_t *buf = malloc(64 + mn + 1);
    memcpy(buf, ipad, 64); memcpy(buf + 64, m, mn);
    tc_sha1(buf, 64 + mn, inner);
    free(buf);
    uint8_t ob[84];
    memcpy(ob, opad, 64); memcpy(ob + 64, inner, 20);
    tc_sha1(ob, 84, out);
}

// ---- ChaCha20-Poly1305 (RFC 8439): authenticated encryption
static inline uint32_t tc_rotl(uint32_t v, int c) { return (v << c) | (v >> (32 - c)); }
static inline uint32_t tc_le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline void tc_put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
#define TC_QR(a, b, c, d) a += b; d ^= a; d = TC_ROT(d, 16); c += d; b ^= c; b = TC_ROT(b, 12); a += b; d ^= a; d = TC_ROT(d, 8); c += d; b ^= c; b = TC_ROT(b, 7);
#define TC_ROUNDS(x) for (int i_ = 0; i_ < 10; i_++) { \
        TC_QR(x[0], x[4], x[8], x[12]) TC_QR(x[1], x[5], x[9], x[13]) TC_QR(x[2], x[6], x[10], x[14]) TC_QR(x[3], x[7], x[11], x[15]) \
        TC_QR(x[0], x[5], x[10], x[15]) TC_QR(x[1], x[6], x[11], x[12]) TC_QR(x[2], x[7], x[8], x[13]) TC_QR(x[3], x[4], x[9], x[14]) }
#define TC_ROT(v, c) tc_rotl(v, c)
static void tc_chacha_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t out[64]) {
    uint32_t s[16] = { 0x61707865, 0x3320646e, 0x79622d32, 0x6b206574 }, x[16];
    for (int i = 0; i < 8; i++) s[4 + i] = tc_le32(key + 4 * i);
    s[12] = counter;
    for (int i = 0; i < 3; i++) s[13 + i] = tc_le32(nonce + 4 * i);
    memcpy(x, s, sizeof x);
    TC_ROUNDS(x)
    for (int i = 0; i < 16; i++) tc_put32(out + 4 * i, x[i] + s[i]);
}
#undef TC_ROT
// Four blocks at once, one per vector lane (NEON, SSE2 or wasm SIMD; plain C lanes elsewhere):
// the scalar loop above was a quarter of the speed of the same rounds done 4 wide.
typedef uint32_t tc_u32x8 __attribute__((vector_size(32)));
#define TC_ROT(v, c) (((v) << (c)) | ((v) >> (32 - (c))))
static void tc_chacha_xor(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], const uint8_t *in, uint8_t *out, size_t n) {
    uint32_t s[16] = { 0x61707865, 0x3320646e, 0x79622d32, 0x6b206574 };
    for (int i = 0; i < 8; i++) s[4 + i] = tc_le32(key + 4 * i);
    for (int i = 0; i < 3; i++) s[13 + i] = tc_le32(nonce + 4 * i);
    size_t off = 0;
    while (n - off >= 512) {
        tc_u32x8 x[16], y[16];
        for (int i = 0; i < 16; i++) x[i] = (tc_u32x8){ s[i], s[i], s[i], s[i], s[i], s[i], s[i], s[i] };
        x[12] = (tc_u32x8){ counter, counter + 1, counter + 2, counter + 3, counter + 4, counter + 5, counter + 6, counter + 7 };
        memcpy(y, x, sizeof y);
        TC_ROUNDS(x)
        for (int i = 0; i < 16; i++) x[i] += y[i];
        for (int h = 0; h < 2; h++)
        for (int i = 0; i < 16; i += 4) {
            tc_u32x4 a0 = h ? __builtin_shufflevector(x[i], x[i], 4, 5, 6, 7) : __builtin_shufflevector(x[i], x[i], 0, 1, 2, 3);
            tc_u32x4 a1 = h ? __builtin_shufflevector(x[i + 1], x[i + 1], 4, 5, 6, 7) : __builtin_shufflevector(x[i + 1], x[i + 1], 0, 1, 2, 3);
            tc_u32x4 a2 = h ? __builtin_shufflevector(x[i + 2], x[i + 2], 4, 5, 6, 7) : __builtin_shufflevector(x[i + 2], x[i + 2], 0, 1, 2, 3);
            tc_u32x4 a3 = h ? __builtin_shufflevector(x[i + 3], x[i + 3], 4, 5, 6, 7) : __builtin_shufflevector(x[i + 3], x[i + 3], 0, 1, 2, 3);
            tc_u32x4 t0 = __builtin_shufflevector(a0, a1, 0, 4, 1, 5), t1 = __builtin_shufflevector(a0, a1, 2, 6, 3, 7);
            tc_u32x4 t2 = __builtin_shufflevector(a2, a3, 0, 4, 1, 5), t3 = __builtin_shufflevector(a2, a3, 2, 6, 3, 7);
            tc_u32x4 r[4] = { __builtin_shufflevector(t0, t2, 0, 1, 4, 5), __builtin_shufflevector(t0, t2, 2, 3, 6, 7),
                              __builtin_shufflevector(t1, t3, 0, 1, 4, 5), __builtin_shufflevector(t1, t3, 2, 3, 6, 7) };
            for (int j = 0; j < 4; j++) {
                tc_u32x4 v;
                memcpy(&v, in + off + 256 * h + 64 * j + 4 * i, 16);
                v ^= r[j];
                memcpy(out + off + 256 * h + 64 * j + 4 * i, &v, 16);
            }
        }
        off += 512; counter += 8;
    }
    while (n - off >= 256) {
        tc_u32x4 x[16], y[16];
        for (int i = 0; i < 16; i++) x[i] = (tc_u32x4){ s[i], s[i], s[i], s[i] };
        x[12] = (tc_u32x4){ counter, counter + 1, counter + 2, counter + 3 };
        memcpy(y, x, sizeof y);
        TC_ROUNDS(x)
        for (int i = 0; i < 16; i++) x[i] += y[i];
#if defined(__clang__) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        for (int i = 0; i < 16; i += 4) {        // words i..i+3 of all 4 blocks, transposed to one vector per block
            tc_u32x4 t0 = __builtin_shufflevector(x[i], x[i + 1], 0, 4, 1, 5), t1 = __builtin_shufflevector(x[i], x[i + 1], 2, 6, 3, 7);
            tc_u32x4 t2 = __builtin_shufflevector(x[i + 2], x[i + 3], 0, 4, 1, 5), t3 = __builtin_shufflevector(x[i + 2], x[i + 3], 2, 6, 3, 7);
            tc_u32x4 r[4] = { __builtin_shufflevector(t0, t2, 0, 1, 4, 5), __builtin_shufflevector(t0, t2, 2, 3, 6, 7),
                              __builtin_shufflevector(t1, t3, 0, 1, 4, 5), __builtin_shufflevector(t1, t3, 2, 3, 6, 7) };
            for (int j = 0; j < 4; j++) {
                tc_u32x4 v;
                memcpy(&v, in + off + 64 * j + 4 * i, 16);
                v ^= r[j];
                memcpy(out + off + 64 * j + 4 * i, &v, 16);
            }
        }
#else
        for (int j = 0; j < 4; j++)              // block j is lane j of every word
            for (int i = 0; i < 16; i++) tc_put32(out + off + 64 * j + 4 * i, tc_le32(in + off + 64 * j + 4 * i) ^ x[i][j]);
#endif
        off += 256; counter += 4;
    }
    uint8_t ks[64];
    for (; off < n; off += 64, counter++) {
        tc_chacha_block(key, counter, nonce, ks);
        size_t m = n - off < 64 ? n - off : 64;
        for (size_t i = 0; i < m; i++) out[off + i] = in[off + i] ^ ks[i];
    }
}
#undef TC_ROT
#undef TC_ROUNDS
#undef TC_QR
#if defined(__SIZEOF_INT128__) && !defined(__wasm__)
// Poly1305 with 44-bit limbs and 128-bit products (poly1305-donna-64): a third of the
// multiplies of the 26-bit form below (kept for wasm32, where 128-bit products are calls)
typedef struct { uint64_t r[3], h[3], pad[2]; } tc_poly;
static void tc_poly_init(tc_poly *p, const uint8_t key[32]) {
    uint64_t t0 = tc_le64(key), t1 = tc_le64(key + 8);
    p->r[0] = t0 & 0xffc0fffffffull;
    p->r[1] = ((t0 >> 44) | (t1 << 20)) & 0xfffffc0ffffull;
    p->r[2] = (t1 >> 24) & 0x00ffffffc0full;
    p->h[0] = p->h[1] = p->h[2] = 0;
    p->pad[0] = tc_le64(key + 16); p->pad[1] = tc_le64(key + 24);
}
// full 16-byte blocks (each with its 2^128 bit, as the AEAD pads every block)
static void tc_poly_blocks(tc_poly *p, const uint8_t *m, size_t n) {
    const uint64_t M44 = 0xfffffffffffull, M42 = 0x3ffffffffffull;
    uint64_t r0 = p->r[0], r1 = p->r[1], r2 = p->r[2], s1 = r1 * 20, s2 = r2 * 20;
    uint64_t h0 = p->h[0], h1 = p->h[1], h2 = p->h[2];
    for (; n >= 16; m += 16, n -= 16) {
        uint64_t t0 = tc_le64(m), t1 = tc_le64(m + 8);
        h0 += t0 & M44;
        h1 += ((t0 >> 44) | (t1 << 20)) & M44;
        h2 += ((t1 >> 24) & M42) | ((uint64_t)1 << 40);
        unsigned __int128 d0 = (unsigned __int128)h0 * r0 + (unsigned __int128)h1 * s2 + (unsigned __int128)h2 * s1;
        unsigned __int128 d1 = (unsigned __int128)h0 * r1 + (unsigned __int128)h1 * r0 + (unsigned __int128)h2 * s2;
        unsigned __int128 d2 = (unsigned __int128)h0 * r2 + (unsigned __int128)h1 * r1 + (unsigned __int128)h2 * r0;
        uint64_t c = (uint64_t)(d0 >> 44); h0 = (uint64_t)d0 & M44;
        d1 += c; c = (uint64_t)(d1 >> 44); h1 = (uint64_t)d1 & M44;
        d2 += c; c = (uint64_t)(d2 >> 42); h2 = (uint64_t)d2 & M42;
        h0 += c * 5; c = h0 >> 44; h0 &= M44;
        h1 += c;
    }
    p->h[0] = h0; p->h[1] = h1; p->h[2] = h2;
}
static void tc_poly_finish(tc_poly *p, uint8_t tag[16]) {
    const uint64_t M44 = 0xfffffffffffull, M42 = 0x3ffffffffffull;
    uint64_t h0 = p->h[0], h1 = p->h[1], h2 = p->h[2], c;
    c = h1 >> 44; h1 &= M44; h2 += c; c = h2 >> 42; h2 &= M42;
    h0 += c * 5; c = h0 >> 44; h0 &= M44; h1 += c; c = h1 >> 44; h1 &= M44;
    h2 += c; c = h2 >> 42; h2 &= M42; h0 += c * 5; c = h0 >> 44; h0 &= M44; h1 += c;
    uint64_t g0 = h0 + 5; c = g0 >> 44; g0 &= M44;
    uint64_t g1 = h1 + c; c = g1 >> 44; g1 &= M44;
    uint64_t g2 = h2 + c - ((uint64_t)1 << 42);
    c = (g2 >> 63) - 1;                              // all ones if h >= p: take g
    g0 &= c; g1 &= c; g2 &= c; c = ~c;
    h0 = (h0 & c) | g0; h1 = (h1 & c) | g1; h2 = (h2 & c) | g2;
    uint64_t t0 = p->pad[0], t1 = p->pad[1];
    h0 += t0 & M44; c = h0 >> 44; h0 &= M44;
    h1 += (((t0 >> 44) | (t1 << 20)) & M44) + c; c = h1 >> 44; h1 &= M44;
    h2 += ((t1 >> 24) & M42) + c; h2 &= M42;
    uint64_t lo = h0 | (h1 << 44), hi = (h1 >> 20) | (h2 << 24);
    tc_put32(tag, (uint32_t)lo); tc_put32(tag + 4, (uint32_t)(lo >> 32));
    tc_put32(tag + 8, (uint32_t)hi); tc_put32(tag + 12, (uint32_t)(hi >> 32));
}
#else
// Poly1305 with 26-bit limbs (poly1305-donna)
typedef struct { uint32_t r[5], h[5], pad[4]; } tc_poly;
static void tc_poly_init(tc_poly *p, const uint8_t key[32]) {
    p->r[0] = tc_le32(key) & 0x3ffffff;
    p->r[1] = (tc_le32(key + 3) >> 2) & 0x3ffff03;
    p->r[2] = (tc_le32(key + 6) >> 4) & 0x3ffc0ff;
    p->r[3] = (tc_le32(key + 9) >> 6) & 0x3f03fff;
    p->r[4] = (tc_le32(key + 12) >> 8) & 0x00fffff;
    memset(p->h, 0, sizeof p->h);
    for (int i = 0; i < 4; i++) p->pad[i] = tc_le32(key + 16 + 4 * i);
}
// one 16-byte block (final: a short last block, already padded with its 0x01)
static void tc_poly_block(tc_poly *p, const uint8_t m[16], uint32_t hibit) {
    uint32_t r0 = p->r[0], r1 = p->r[1], r2 = p->r[2], r3 = p->r[3], r4 = p->r[4];
    uint32_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
    uint32_t h0 = p->h[0], h1 = p->h[1], h2 = p->h[2], h3 = p->h[3], h4 = p->h[4];
    h0 += tc_le32(m) & 0x3ffffff;
    h1 += (tc_le32(m + 3) >> 2) & 0x3ffffff;
    h2 += (tc_le32(m + 6) >> 4) & 0x3ffffff;
    h3 += (tc_le32(m + 9) >> 6) & 0x3ffffff;
    h4 += (tc_le32(m + 12) >> 8) | hibit;
    uint64_t d0 = (uint64_t)h0 * r0 + (uint64_t)h1 * s4 + (uint64_t)h2 * s3 + (uint64_t)h3 * s2 + (uint64_t)h4 * s1;
    uint64_t d1 = (uint64_t)h0 * r1 + (uint64_t)h1 * r0 + (uint64_t)h2 * s4 + (uint64_t)h3 * s3 + (uint64_t)h4 * s2;
    uint64_t d2 = (uint64_t)h0 * r2 + (uint64_t)h1 * r1 + (uint64_t)h2 * r0 + (uint64_t)h3 * s4 + (uint64_t)h4 * s3;
    uint64_t d3 = (uint64_t)h0 * r3 + (uint64_t)h1 * r2 + (uint64_t)h2 * r1 + (uint64_t)h3 * r0 + (uint64_t)h4 * s4;
    uint64_t d4 = (uint64_t)h0 * r4 + (uint64_t)h1 * r3 + (uint64_t)h2 * r2 + (uint64_t)h3 * r1 + (uint64_t)h4 * r0;
    uint32_t c = (uint32_t)(d0 >> 26); h0 = (uint32_t)d0 & 0x3ffffff;
    d1 += c; c = (uint32_t)(d1 >> 26); h1 = (uint32_t)d1 & 0x3ffffff;
    d2 += c; c = (uint32_t)(d2 >> 26); h2 = (uint32_t)d2 & 0x3ffffff;
    d3 += c; c = (uint32_t)(d3 >> 26); h3 = (uint32_t)d3 & 0x3ffffff;
    d4 += c; c = (uint32_t)(d4 >> 26); h4 = (uint32_t)d4 & 0x3ffffff;
    h0 += c * 5; c = h0 >> 26; h0 &= 0x3ffffff; h1 += c;
    p->h[0] = h0; p->h[1] = h1; p->h[2] = h2; p->h[3] = h3; p->h[4] = h4;
}
static void tc_poly_blocks(tc_poly *p, const uint8_t *m, size_t n) {   // full 16-byte blocks
    uint8_t blk[16];
    for (size_t off = 0; off < n; off += 16) {
        size_t k = n - off < 16 ? n - off : 16;
        memset(blk, 0, 16);
        memcpy(blk, m + off, k);
        tc_poly_block(p, blk, 1u << 24);
    }
}
static void tc_poly_finish(tc_poly *p, uint8_t tag[16]) {
    uint32_t h0 = p->h[0], h1 = p->h[1], h2 = p->h[2], h3 = p->h[3], h4 = p->h[4], c;
    c = h1 >> 26; h1 &= 0x3ffffff; h2 += c; c = h2 >> 26; h2 &= 0x3ffffff;
    h3 += c; c = h3 >> 26; h3 &= 0x3ffffff; h4 += c; c = h4 >> 26; h4 &= 0x3ffffff;
    h0 += c * 5; c = h0 >> 26; h0 &= 0x3ffffff; h1 += c;
    uint32_t g0 = h0 + 5; c = g0 >> 26; g0 &= 0x3ffffff;
    uint32_t g1 = h1 + c; c = g1 >> 26; g1 &= 0x3ffffff;
    uint32_t g2 = h2 + c; c = g2 >> 26; g2 &= 0x3ffffff;
    uint32_t g3 = h3 + c; c = g3 >> 26; g3 &= 0x3ffffff;
    uint32_t g4 = h4 + c - (1u << 26);
    uint32_t mask = (g4 >> 31) - 1;                  // all ones if h >= p: take g
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask; mask = ~mask;
    h0 = (h0 & mask) | g0; h1 = (h1 & mask) | g1; h2 = (h2 & mask) | g2; h3 = (h3 & mask) | g3; h4 = (h4 & mask) | g4;
    h0 = (h0 | (h1 << 26)); h1 = ((h1 >> 6) | (h2 << 20)); h2 = ((h2 >> 12) | (h3 << 14)); h3 = ((h3 >> 18) | (h4 << 8));
    uint64_t f = (uint64_t)h0 + p->pad[0]; h0 = (uint32_t)f;
    f = (uint64_t)h1 + p->pad[1] + (f >> 32); h1 = (uint32_t)f;
    f = (uint64_t)h2 + p->pad[2] + (f >> 32); h2 = (uint32_t)f;
    f = (uint64_t)h3 + p->pad[3] + (f >> 32); h3 = (uint32_t)f;
    tc_put32(tag, h0); tc_put32(tag + 4, h1); tc_put32(tag + 8, h2); tc_put32(tag + 12, h3);
}
#endif
static void tc_poly_update(tc_poly *p, const uint8_t *m, size_t n) {   // (zero-padded to 16 bytes, as the AEAD wants)
    size_t full = n & ~(size_t)15;
    tc_poly_blocks(p, m, full);
    if (n > full) {
        uint8_t blk[16] = { 0 };
        memcpy(blk, m + full, n - full);
        tc_poly_blocks(p, blk, 16);
    }
}
static void tc_aead_tag(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t an, const uint8_t *ct, size_t cn, uint8_t tag[16]) {
    uint8_t otk[64], lens[16];
    tc_chacha_block(key, 0, nonce, otk);
    tc_poly p;
    tc_poly_init(&p, otk);
    tc_poly_update(&p, aad, an);
    tc_poly_update(&p, ct, cn);
    for (int i = 0; i < 8; i++) { lens[i] = (uint8_t)((uint64_t)an >> (8 * i)); lens[8 + i] = (uint8_t)((uint64_t)cn >> (8 * i)); }
    tc_poly_blocks(&p, lens, 16);
    tc_poly_finish(&p, tag);
}

// ---- the functions Tern calls (std/crypto.tn)
static Str_t *tc_str_n(int64_t n) { Str_t *s = str_new(n); if (n > 0) s->len = (uint32_t)n; return s; }
static Str_t *tern_sha256_s(const Str_t *x) {
    uint8_t d[32]; tc_sha256 c;
    tc_sha256_init(&c); tc_sha256_update(&c, x->data, x->len); tc_sha256_final(&c, d);
    return str_from((char *)d, 32);
}
static Str_t *tern_sha512_s(const Str_t *x) {
    uint8_t d[64]; tc_sha512 c;
    tc_sha512_init(&c); tc_sha512_update(&c, x->data, x->len); tc_sha512_final(&c, d);
    return str_from((char *)d, 64);
}
static Str_t *tern_sha1_s(const Str_t *x) {
    uint8_t d[20];
    tc_sha1((const uint8_t *)x->data, x->len, d);
    return str_from((char *)d, 20);
}
static Str_t *tern_hmac_sha1_s(const Str_t *k, const Str_t *m) {
    uint8_t d[20];
    tc_hmac1((const uint8_t *)k->data, k->len, (const uint8_t *)m->data, m->len, d);
    return str_from((char *)d, 20);
}
static Str_t *tern_hmac_sha256_s(const Str_t *k, const Str_t *m) {
    uint8_t d[32];
    tc_hmac256((const uint8_t *)k->data, k->len, (const uint8_t *)m->data, m->len, d);
    return str_from((char *)d, 32);
}
static Str_t *tern_hmac_sha512_s(const Str_t *k, const Str_t *m) {
    uint8_t d[64];
    tc_hmac512((const uint8_t *)k->data, k->len, (const uint8_t *)m->data, m->len, d);
    return str_from((char *)d, 64);
}

// ChaCha20-Poly1305: plaintext -> ciphertext + 16-byte tag; "" and crypto.error() on bad sizes
static Str_t *tern_aead_seal_s(const Str_t *key, const Str_t *nonce, const Str_t *aad, const Str_t *pt) {
    tern_crypto_err[0] = 0;
    if (key->len != 32 || nonce->len != 12) { tern_crypto_fail("crypto: chacha20_poly1305: the key is 32 bytes and the nonce 12"); return TERN_EMPTY_STR; }
    Str_t *o = tc_str_n(pt->len + 16);
    tc_chacha_xor((const uint8_t *)key->data, 1, (const uint8_t *)nonce->data, (const uint8_t *)pt->data, (uint8_t *)o->data, pt->len);
    tc_aead_tag((const uint8_t *)key->data, (const uint8_t *)nonce->data, (const uint8_t *)aad->data, aad->len, (const uint8_t *)o->data, pt->len, (uint8_t *)o->data + pt->len);
    return o;
}
static Str_t *tern_aead_open_s(const Str_t *key, const Str_t *nonce, const Str_t *aad, const Str_t *ct) {
    tern_crypto_err[0] = 0;
    if (key->len != 32 || nonce->len != 12) { tern_crypto_fail("crypto: chacha20_poly1305_open: the key is 32 bytes and the nonce 12"); return TERN_EMPTY_STR; }
    if (ct->len < 16) { tern_crypto_fail("crypto: open: too short to be sealed data"); return TERN_EMPTY_STR; }
    size_t n = (size_t)ct->len - 16;
    uint8_t tag[16], diff = 0;
    tc_aead_tag((const uint8_t *)key->data, (const uint8_t *)nonce->data, (const uint8_t *)aad->data, aad->len, (const uint8_t *)ct->data, n, tag);
    for (int i = 0; i < 16; i++) diff |= tag[i] ^ (uint8_t)ct->data[n + i];
    if (diff) { tern_crypto_fail("crypto: open: the data was changed, or the key is wrong"); return TERN_EMPTY_STR; }
    Str_t *o = tc_str_n((int64_t)n);
    tc_chacha_xor((const uint8_t *)key->data, 1, (const uint8_t *)nonce->data, (const uint8_t *)ct->data, (uint8_t *)o->data, n);
    return o;
}
// Slow work (password hashing, KDFs with many iterations) runs on the blocking-thread pool
// when called from a task (task.blocking), so the other tasks on this core keep running.
// Jobs live on the heap: a waiting task's stack frames are copied aside.
typedef struct {
    const uint8_t *pw, *salt;
    size_t pn, sn, outlen;
    uint32_t t, m, p;            // the Argon2id cost
    uint64_t iters;              // > 0: PBKDF2-HMAC-SHA256 instead of Argon2id
    uint8_t *out;
    bool ok;
    char err[160];
} tc_kdf;
static void tc_kdf_do(tc_kdf *j) {
    if (j->iters) { tc_pbkdf2_sha256(j->pw, j->pn, j->salt, j->sn, j->iters, j->out, j->outlen); j->ok = true; return; }
    j->ok = tc_argon2id(j->pw, j->pn, j->salt, j->sn, NULL, 0, NULL, 0, j->t, j->m, j->p, j->out, j->outlen);
    if (!j->ok) memcpy(j->err, tern_crypto_err, sizeof j->err);
}
#ifdef TERN_WITH_ASYNC
static void tc_kdf_run(tern_fnv *f, void *out) { (void)out; tc_kdf_do((tc_kdf *)(void *)f); }
#endif
static void tc_kdf_go(tc_kdf *j, bool slow) {
#ifdef TERN_WITH_ASYNC
    if (slow && tern_cur()) { tern_blocking((tern_fnv *)(void *)j, tc_kdf_run, NULL, 0, 0); return; }
#endif
    (void)slow;
    tc_kdf_do(j);
}
static Str_t *tern_pbkdf2_sha256_s(const Str_t *pw, const Str_t *salt, int64_t iters, int64_t len, int line) {
    if (iters < 1) tern_panic(line, "crypto.pbkdf2_sha256: iterations must be at least 1");
    if (len < 1 || len > (1 << 20)) tern_panic(line, "crypto.pbkdf2_sha256: length must be 1..1048576");
    Str_t *s = tc_str_n(len);
    tc_kdf *j = calloc(1, sizeof *j);
    j->pw = (const uint8_t *)pw->data; j->pn = pw->len; j->salt = (const uint8_t *)salt->data; j->sn = salt->len;
    j->iters = (uint64_t)iters; j->out = (uint8_t *)s->data; j->outlen = (size_t)len;
    tc_kdf_go(j, iters * ((len + 31) / 32) >= 20000);
    free(j);
    return len == 1 ? (rl_s(s), tern_chars[(unsigned char)s->data[0]]) : s;
}
static Str_t *tern_argon2id_s(const Str_t *pw, const Str_t *salt, int64_t t, int64_t m, int64_t p, int64_t len, int line) {
    if (len < 4 || len > (1 << 20)) tern_panic(line, "crypto.argon2id: length must be 4..1048576");
    if (t < 1 || t > 1000000 || m < 1 || m > (1 << 22) || p < 1 || p > 255)
        tern_panic(line, "crypto.argon2id: bad parameters (need t >= 1, 1 <= p <= 255, 8*p <= m_kib <= 4194304)");
    tc_kdf *j = calloc(1, sizeof *j);
    j->pw = (const uint8_t *)pw->data; j->pn = pw->len; j->salt = (const uint8_t *)salt->data; j->sn = salt->len;
    j->t = (uint32_t)t; j->m = (uint32_t)m; j->p = (uint32_t)p; j->outlen = (size_t)len;
    j->out = malloc((size_t)len);
    tc_kdf_go(j, true);
    if (!j->ok) {
        snprintf(tern_crypto_err, sizeof tern_crypto_err, "%s", j->err);
        free(j->out); free(j);
        tern_panic(line, tern_crypto_err);
    }
    Str_t *s = str_from((char *)j->out, len);
    free(j->out); free(j);
    return s;
}

// Password hashes in the PHC string format argon2 libraries share:
//   $argon2id$v=19$m=19456,t=2,p=1$<salt, base64 without padding>$<hash>
// The default cost is OWASP's recommendation for Argon2id (19 MiB, 2 passes, 1 lane).
enum { TC_PW_M = 19456, TC_PW_T = 2, TC_PW_P = 1 };
static Str_t *tern_hash_password(const Str_t *pw) {
    uint8_t *mem = malloc(16 + 32);
    tc_random(mem, 16);
    tc_kdf *j = calloc(1, sizeof *j);
    j->pw = (const uint8_t *)pw->data; j->pn = pw->len; j->salt = mem; j->sn = 16;
    j->t = TC_PW_T; j->m = TC_PW_M; j->p = TC_PW_P; j->out = mem + 16; j->outlen = 32;
    tc_kdf_go(j, true);
    char out[160];
    int n = snprintf(out, sizeof out, "$argon2id$v=19$m=%d,t=%d,p=%d$", TC_PW_M, TC_PW_T, TC_PW_P);
    n += (int)tc_b64_enc(out + n, mem, 16, false, false);
    out[n++] = '$';
    n += (int)tc_b64_enc(out + n, mem + 16, 32, false, false);
    free(j); free(mem);
    return str_from(out, n);
}
static bool tern_verify_password(const Str_t *pw, const Str_t *phc) {
    char buf[256];
    if (phc->len >= sizeof buf) return false;
    memcpy(buf, phc->data, phc->len);
    buf[phc->len] = 0;
    unsigned m, t, p;
    int off = 0;
    if (sscanf(buf, "$argon2id$v=19$m=%u,t=%u,p=%u$%n", &m, &t, &p, &off) != 3 || off == 0) return false;
    char *salt64 = buf + off, *h64 = strchr(salt64, '$');
    if (!h64) return false;
    *h64++ = 0;
    if (strlen(salt64) > 84 || strlen(h64) > 168) return false;
    uint8_t *mem = malloc(64 + 128 + 128), *salt = mem, *want = mem + 64, *got = mem + 192;
    int64_t sn = tc_b64_dec(salt, salt64, strlen(salt64), false), hn = tc_b64_dec(want, h64, strlen(h64), false);
    if (sn < 8 || hn < 4 || m > (1u << 22) || t < 1 || t > 1000 || p < 1 || p > 255) { free(mem); return false; }
    tc_kdf *j = calloc(1, sizeof *j);
    j->pw = (const uint8_t *)pw->data; j->pn = pw->len; j->salt = salt; j->sn = (size_t)sn;
    j->t = t; j->m = m; j->p = p; j->out = got; j->outlen = (size_t)hn;
    tc_kdf_go(j, true);
    uint8_t diff = j->ok ? 0 : 1;
    for (int64_t i = 0; i < hn; i++) diff |= got[i] ^ want[i];
    free(j); free(mem);
    return diff == 0;
}

static Str_t *tern_random_bytes_s(int64_t n, int line) {
    if (n < 0 || n > (1 << 30)) tern_panic(line, "crypto.random_bytes: n must be 0..1073741824");
    Str_t *s = tc_str_n(n);
    if (n > 0) tc_random(s->data, (size_t)n);
    return s;
}
static int64_t tern_crypto_rand_int(int64_t lo, int64_t hi, int line) {
    if (hi < lo) tern_panic(line, "crypto.random_int: hi < lo");
    uint64_t span = (uint64_t)hi - (uint64_t)lo, r;
    if (span == UINT64_MAX) { tc_random(&r, 8); return (int64_t)r; }
    uint64_t n = span + 1, limit = UINT64_MAX - UINT64_MAX % n;   // reject the biased tail
    do tc_random(&r, 8); while (r >= limit);
    return (int64_t)((uint64_t)lo + r % n);
}
static bool tern_ct_equal(const Str_t *a, const Str_t *b) {     // time depends only on the lengths
    if (a->len != b->len) return false;
    uint8_t d = 0;
    for (uint32_t i = 0; i < a->len; i++) d |= (uint8_t)(a->data[i] ^ b->data[i]);
    return d == 0;
}
static Str_t *tern_hex_encode(const Str_t *x) {
    Str_t *s = tc_str_n((int64_t)x->len * 2);
    tc_hex(s->data, (const uint8_t *)x->data, x->len);
    return s;
}
static Str_t *tern_hex_decode(const Str_t *x) {
    tern_crypto_err[0] = 0;
    if (x->len % 2) { tern_crypto_fail("crypto.unhex: odd number of hex digits"); return TERN_EMPTY_STR; }
    Str_t *s = tc_str_n(x->len / 2);
    uint32_t i = 0;
    for (; TC_DEC16 && i + 8 <= x->len / 2; i += 8)
        if (!tc_unhex16((uint8_t *)s->data + i, x->data + 2 * i)) break;
    for (; i < x->len / 2; i++) {
        int hi = tc_hexval((unsigned char)x->data[2 * i]), lo = tc_hexval((unsigned char)x->data[2 * i + 1]);
        if (hi < 0 || lo < 0) { rl_s(s); tern_crypto_fail("crypto.unhex: not a hex digit"); return TERN_EMPTY_STR; }
        s->data[i] = (char)(hi << 4 | lo);
    }
    return s->len == 1 ? (rl_s(s), tern_chars[(unsigned char)s->data[0]]) : s;
}
static Str_t *tern_b64_encode(const Str_t *x, bool url) {
    Str_t *s = tc_str_n(((int64_t)x->len + 2) / 3 * 4);
    size_t n = tc_b64_enc(s->data, (const uint8_t *)x->data, x->len, url, !url);
    if (n == 0) { rl_s(s); return TERN_EMPTY_STR; }
    s->len = (uint32_t)n;
    return s;
}
static Str_t *tern_b64_decode(const Str_t *x, bool url) {
    tern_crypto_err[0] = 0;
    Str_t *s = tc_str_n((int64_t)x->len / 4 * 3 + 3);     // decoded in place: no copy
    int64_t n = tc_b64_dec((uint8_t *)s->data, x->data, x->len, url);
    if (n < 0) { rl_s(s); tern_crypto_fail(url ? "crypto.base64url_decode: not base64url" : "crypto.base64_decode: not base64"); return TERN_EMPTY_STR; }
    if (n <= 1) { Str_t *r = str_from(s->data, n); rl_s(s); return r; }
    s->len = (uint32_t)n;
    return s;
}
static Str_t *tc_uuid_str(uint8_t u[16]) {
    char out[36];
    int o = 0;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[o++] = '-';
        out[o++] = tc_hexd[u[i] >> 4]; out[o++] = tc_hexd[u[i] & 15];
    }
    return str_from(out, 36);
}
static Str_t *tern_uuid4(void) {
    uint8_t u[16];
    tc_random(u, 16);
    u[6] = (u[6] & 0x0f) | 0x40;
    u[8] = (u[8] & 0x3f) | 0x80;
    return tc_uuid_str(u);
}
// Version 7 (RFC 9562): 48-bit Unix milliseconds, then random bits. Within one millisecond
// a thread's UUIDs count up in the 12-bit rand_a field, so they sort in creation order.
TERN_TLS(uint64_t tern_uuid_last_ms;)
TERN_TLS(uint32_t tern_uuid_seq;)
static Str_t *tern_uuid7(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t ms = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
    uint8_t u[16];
    tc_random(u, 16);
    if (ms <= tern_uuid_last_ms && tern_uuid_seq < 0xfff) { ms = tern_uuid_last_ms; tern_uuid_seq++; }
    else { tern_uuid_last_ms = ms; tern_uuid_seq = ((uint32_t)u[6] << 8 | u[7]) & 0x7ff; }   // room to count up
    for (int i = 0; i < 6; i++) u[i] = (uint8_t)(ms >> (40 - 8 * i));
    u[6] = 0x70 | (uint8_t)(tern_uuid_seq >> 8);
    u[7] = (uint8_t)tern_uuid_seq;
    u[8] = (u[8] & 0x3f) | 0x80;
    return tc_uuid_str(u);
}
#endif
