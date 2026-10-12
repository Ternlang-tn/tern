// Tern runtime: strings: UTF-8 values, copy-on-write, and the string library.
// ---------------------------------------------------------------- strings
// A str is an array of UTF-8 bytes with the same 8-byte header: refcounted,
// copy-on-write, stored as a compressed reference inside structs and arrays, and
// zeroed memory reads as "". Literals are immortal (rc -1) blocks in the program's data:
// nothing to create at startup, nothing ever freed (references reach any address).
typedef struct { int32_t rc; uint32_t len; char data[]; } Str_t;
#define TERN_EMPTY_STR ((Str_t *)tern_base)
static Str_t *tern_chars[256];            // every one-byte string, so s[i] never allocates
#ifndef __wasm__                          // (wasm: made at startup, see cgen.tn's string literals)
typedef struct __attribute__((aligned(8))) { int32_t rc; uint32_t len; char data[8]; } tern_char_block;
#define TERN_C1(i) { -1, 1, { (char)(i) } }
#define TERN_C8(i) TERN_C1(i), TERN_C1(i + 1), TERN_C1(i + 2), TERN_C1(i + 3), TERN_C1(i + 4), TERN_C1(i + 5), TERN_C1(i + 6), TERN_C1(i + 7)
#define TERN_C64(i) TERN_C8(i), TERN_C8(i + 8), TERN_C8(i + 16), TERN_C8(i + 24), TERN_C8(i + 32), TERN_C8(i + 40), TERN_C8(i + 48), TERN_C8(i + 56)
static tern_char_block tern_char_blocks[256] = { TERN_C64(0), TERN_C64(64), TERN_C64(128), TERN_C64(192) };
#endif

static inline size_t str_bytes(int64_t cap) { return sizeof(Str_t) + (size_t)cap; }
static inline int64_t str_cap(const Str_t *s) {
    uint32_t c = tern_block_class(s);
    return c ? (int64_t)tern_class_bytes(c) - (int64_t)sizeof(Str_t) : tern_block_big_cap(s);
}
static inline Str_t *str_new(int64_t cap) {
    if (cap < 1) return TERN_EMPTY_STR;
    return (Str_t *)tern_block_new4(str_bytes(cap), cap);
}
static inline void rt_s(Str_t *s) { if (s && s->rc >= 0) tern_retain(&s->rc); }
static inline void rl_s(Str_t *s) { if (s && tern_release(&s->rc)) tern_block_free(s); }
// s.to_bytes() and bs.to_str(): a str and a [byte] are the same block (header, then bytes),
// so converting shares it (copy-on-write keeps each side's value its own)
static inline Str_t *str_share(Str_t *s) { rt_s(s); return s; }

// Copying and comparing the short strings that text work is full of (words, keys, fields):
// up to 16 bytes as two overlapping loads and stores, no call to memcpy/memcmp.
static inline void tern_cpy(char *d, const char *s, size_t n) {
    if (n > 16) { memcpy(d, s, n); return; }
    if (n >= 8) { uint64_t a, b; memcpy(&a, s, 8); memcpy(&b, s + n - 8, 8); memcpy(d, &a, 8); memcpy(d + n - 8, &b, 8); }
    else if (n >= 4) { uint32_t a, b; memcpy(&a, s, 4); memcpy(&b, s + n - 4, 4); memcpy(d, &a, 4); memcpy(d + n - 4, &b, 4); }
    else if (n) { char a = s[0], b = s[n / 2], c = s[n - 1]; d[0] = a; d[n / 2] = b; d[n - 1] = c; }
}
static inline bool tern_eqb(const char *x, const char *y, size_t n) {
    if (n > 16) return memcmp(x, y, n) == 0;
    if (n >= 8) {
        uint64_t a, b, c, d; memcpy(&a, x, 8); memcpy(&b, y, 8); memcpy(&c, x + n - 8, 8); memcpy(&d, y + n - 8, 8);
        return ((a ^ b) | (c ^ d)) == 0;
    }
    if (n >= 4) {
        uint32_t a, b, c, d; memcpy(&a, x, 4); memcpy(&b, y, 4); memcpy(&c, x + n - 4, 4); memcpy(&d, y + n - 4, 4);
        return ((a ^ b) | (c ^ d)) == 0;
    }
    return n == 0 || (x[0] == y[0] && x[n / 2] == y[n / 2] && x[n - 1] == y[n - 1]);
}

static Str_t *str_from(const char *p, int64_t n) {
    if (n <= 0) return TERN_EMPTY_STR;
    if (n == 1) return tern_chars[(unsigned char)p[0]];
    Str_t *s = str_new(n);
    tern_cpy(s->data, p, (size_t)n);
    s->len = (uint32_t)n;
    return s;
}
// k, about to be kept as a map key (a new reference): one with 8 or more bytes of room to
// spare (a split loop's reused buffer, a string built by +=) is copied to its own size, so
// the map doesn't keep the slack (20,000 words of 3-10 bytes held 32-byte blocks)
static inline Str_t *str_key_keep(Str_t *k) {
    if (k->rc >= 0 && k->len <= 256 && str_cap(k) - (int64_t)k->len >= 8) return str_from(k->data, k->len);
    rt_s(k);
    return k;
}
// the same for a key the map takes ownership of
static inline Str_t *str_key_own(Str_t *k) {
    if (k->rc >= 0 && k->len <= 256 && str_cap(k) - (int64_t)k->len >= 8) { Str_t *c = str_from(k->data, k->len); rl_s(k); return c; }
    return k;
}
static Str_t *str_literal(const char *p, int64_t n) {    // immortal
    if (n == 0) return TERN_EMPTY_STR;
    Str_t *s = (Str_t *)tern_block_new4(str_bytes(n + 1), n + 1);   // + a NUL, so C can read it in place
    memcpy(s->data, p, (size_t)n);
    s->data[n] = 0;
    s->len = (uint32_t)n;
    s->rc = -1;
    TERN_COUNT(tern_n_immortal);     // literals live forever; not a leak
    return s;
}
static void tern_init_chars(void) {
#ifndef __wasm__
    for (int i = 0; i < 256; i++) tern_chars[i] = (Str_t *)&tern_char_blocks[i];
#else
    for (int i = 0; i < 256; i++) { char c = (char)i; tern_chars[i] = str_literal(&c, 1); }
#endif
}

// make *p uniquely owned with room for `extra` more bytes (amortized growth)
static Str_t *str_reserve(Str_t **p, int64_t extra) {
    Str_t *s = *p;
    int64_t need = (int64_t)s->len + extra;
    if (TERN_UNLIKELY(need > (int64_t)UINT32_MAX)) tern_panic(0, "string too long (over 4GB)");
    if (tern_is_unique(&s->rc) && str_cap(s) >= need) return s;
    // a shared string's copy is sized by what it holds, not by the block it came in (a
    // literal, or a block another holder grew)
    int64_t cap = tern_is_unique(&s->rc) ? str_cap(s) * 2 : need + need / 2;
    if (cap < need) cap = need;
    // (8 at least: a 16-byte block, the smallest. A word built a character at a time fits
    // in it 3 times in 4; 16 put 20,000 3-10 letter words in 24-byte blocks, 160KB more.)
    if (cap < 8) cap = 8;
    if (cap > (int64_t)UINT32_MAX) cap = UINT32_MAX;
    // ours, and the last block taken from the heap region: grow in place (no copy, no old block)
    if (tern_is_unique(&s->rc) && tern_block_extend(s, str_bytes(cap), cap)) return s;
    Str_t *t = str_new(cap);
    memcpy(t->data, s->data, s->len);
    t->len = s->len;
    if (tern_is_unique(&s->rc)) tern_block_free_grown(s); else rl_s(s);
    *p = t;
    return t;
}
// s.reserve(n): room for n more bytes, so appending them doesn't grow (and copy) the string
static void str_reserve_room(Str_t **p, int64_t n) {
    Str_t *s = *p;
    if (n <= 0 || (tern_is_unique(&s->rc) && str_cap(s) - (int64_t)s->len >= n)) return;
    if (s->len == 0 && n <= (int64_t)UINT32_MAX) {     // nothing to keep: a block of n, not 1.5n
        Str_t *t = str_new(n);
        t->len = 0;
        rl_s(s);
        *p = t;
        return;
    }
    str_reserve(p, n);
}
__attribute__((noinline)) static void str_append_grow(Str_t **p, const char *d, int64_t n) {
    const char *od = (*p)->data, *oe = od + (*p)->len;   // (before str_reserve, which may free it)
    Str_t *s = str_reserve(p, n);
    // appending (part of) the string to itself (s += s, s += s[1..3]): if it just moved, so did d
    if (TERN_UNLIKELY(s->data != od && d >= od && d < oe)) d = s->data + (d - od);
    memcpy(s->data + s->len, d, (size_t)n);
    s->len += (uint32_t)n;
}
// Appending to a string that is ours and has room is the common case (JSON, f-strings, HTML
// builders append many short pieces): copy in place, no call. Otherwise grow (or copy a
// shared string) first. d may point into the string itself: in place, nothing moves.
static inline void str_append_raw(Str_t **p, const char *d, int64_t n) {
    Str_t *s = *p;
    if (TERN_LIKELY(n > 0 && tern_is_unique(&s->rc) && str_cap(s) - (int64_t)s->len >= n)) {
        tern_cpy(s->data + s->len, d, (size_t)n);
        s->len += (uint32_t)n;
        return;
    }
    if (n > 0) str_append_grow(p, d, n);
}
static inline void str_append(Str_t **p, const Str_t *x) { str_append_raw(p, x->data, x->len); }
// a + b + c + ...: one string of the right size, each piece copied once
// n bytes from p to q when n is small: overlapping 8- or 4-byte moves instead of a memcpy call
// (a concatenation's pieces are mostly a few bytes: ":", "//", a word)
static inline void tern_copy_small(char *q, const char *p, uint32_t n) {
    if (n >= 8) {
        uint64_t a, b; memcpy(&a, p, 8); memcpy(&b, p + n - 8, 8);
        memcpy(q, &a, 8); memcpy(q + n - 8, &b, 8);
    } else if (n >= 4) {
        uint32_t a, b; memcpy(&a, p, 4); memcpy(&b, p + n - 4, 4);
        memcpy(q, &a, 4); memcpy(q + n - 4, &b, 4);
    } else if (n) {
        q[0] = p[0]; q[n / 2] = p[n / 2]; q[n - 1] = p[n - 1];
    }
}
static Str_t *str_concat_n(int n, const Str_t *const *xs) {
    int64_t total = 0;
    for (int i = 0; i < n; i++) total += xs[i]->len;
    if (total == 0) return TERN_EMPTY_STR;
    if (TERN_UNLIKELY(total > (int64_t)UINT32_MAX)) tern_panic(0, "string too long (over 4GB)");
    Str_t *s = str_new(total);
    char *q = s->data;
    for (int i = 0; i < n; i++) {
        uint32_t l = xs[i]->len;
        if (l <= 16) tern_copy_small(q, xs[i]->data, l);
        else memcpy(q, xs[i]->data, l);
        q += l;
    }
    s->len = (uint32_t)total;
    return s;
}
static int tern_itoa(char *out, int64_t v) {        // decimal, no snprintf
    char b[24]; int n = 0;
    uint64_t u = v < 0 ? 0 - (uint64_t)v : (uint64_t)v;
    do { b[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    int len = 0;
    if (v < 0) out[len++] = '-';
    while (n) out[len++] = b[--n];
    return len;
}
static void str_append_int(Str_t **p, int64_t v) { char b[24]; str_append_raw(p, b, tern_itoa(b, v)); }
// A short decimal (v == n / 10^k exactly, n under 15 digits, 1e-4 <= |v| < 1e15), which
// is most floats a program prints: its digits directly. That decimal reads back as v, and
// %.15g prints exactly it (DBL_DIG), so the result is the snprintf loop's below, 12x faster.
// Returns 0 for any other v. (bench/float/fmt_check.c compares the two on 40M values.)
static int tern_fmt_short(char *b, double v, int places) {
    static const double p10[16] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
    double a = fabs(v);
    if (!(a >= 1e-4 && a < 1e15)) return 0;
    for (int k = 0; k <= places; k++) {
        double m = a * p10[k];
        if (m >= 1e15) return 0;
        int64_t n = (int64_t)m;
        if ((double)n != m || (double)n / p10[k] != a) continue;
        while (k > 0 && n % 10 == 0) { n /= 10; k--; }   // (a later k can leave zeros: the same decimal)
        char d[24];
        int nd = tern_itoa(d, n), len = 0;
        if (signbit(v)) b[len++] = '-';
        if (k == 0) {
            memcpy(b + len, d, nd); len += nd;
            memcpy(b + len, ".0", 2); len += 2;
        } else if (nd > k) {
            memcpy(b + len, d, nd - k); len += nd - k;
            b[len++] = '.';
            memcpy(b + len, d + nd - k, k); len += k;
        } else {
            b[len++] = '0'; b[len++] = '.';
            for (int z = 0; z < k - nd; z++) b[len++] = '0';
            memcpy(b + len, d, nd); len += nd;
        }
        b[len] = 0;
        return len;
    }
    return 0;
}
// the shortest digits that read back as v (15 to 17 for normal numbers; subnormals have
// fewer significant bits, so fewer digits may do: 2.5e-310, not 2.50000000000002e-310):
// %.{15,16,17}g, each read back with strtod, for what Ryu below doesn't take
static int tern_fmt_float_slow(char *b, size_t cap, double v) {
    int from = v != 0 && fabs(v) < 2.2250738585072014e-308 ? 1 : 15;
    for (int prec = from; prec <= 17; prec++) { snprintf(b, cap, "%.*g", prec, v); if (strtod(b, 0) == v) break; }
    if (!strpbrk(b, ".eni")) strcat(b, ".0");
    return (int)strlen(b);
}
#ifdef __SIZEOF_INT128__
// ---- Ryu (Ulf Adams, PLDI 2018): the fewest digits that read back as v, 15-25x faster than
// the loop above. Its tables are generated: 125-bit powers of 5 and their inverses, one every
// 26, the rest made from 5^0..5^25 plus a 2-bit correction (exact for every entry).
// The output is the loop's, character for character: with n <= 15 digits, %.15g prints
// exactly those (DBL_DIG); with 16 or 17, the correctly rounded n digits are the shortest
// whenever v's rounding interval is symmetric, which leaves out only powers of two (their
// lower neighbour is nearer), so those, zero, inf and nan take the loop. Checked against it
// on 27M values (random bits, decimals, powers of 2 and 10 and their neighbours, subnormals)
// with macOS's and glibc's printf.
typedef unsigned __int128 ry_u128;
static const uint64_t RY_POW5[26] = {1u, 5u, 25u, 125u, 625u, 3125u, 15625u, 78125u, 390625u, 1953125u, 9765625u, 48828125u, 244140625u, 1220703125u, 6103515625u, 30517578125u, 152587890625u, 762939453125u, 3814697265625u, 19073486328125u, 95367431640625u, 476837158203125u, 2384185791015625u, 11920928955078125u, 59604644775390625u, 298023223876953125u};
static const uint64_t RY_POW5_BASE[13][2] = {
  {0u, 1152921504606846976u},
  {0u, 1490116119384765625u},
  {1032610780636961552u, 1925929944387235853u},
  {7910200175544436838u, 1244603055572228341u},
  {16941905809032713930u, 1608611746708759036u},
  {13024893955298202172u, 2079081953128979843u},
  {6607496772837067824u, 1343575221513417750u},
  {17332926989895652603u, 1736530273035216783u},
  {13037379183483547984u, 2244412773384604712u},
  {1605989338741628675u, 1450417759929778918u},
  {9630225068416591280u, 1874621017369538693u},
  {665883850346957067u, 1211445438634777304u},
  {14931890668723713708u, 1565756531257009982u},
};
static const uint64_t RY_INV_BASE[15][2] = {
  {1u, 2305843009213693952u},
  {5955668970331000884u, 1784059615882449851u},
  {8982663654677661702u, 1380349269358112757u},
  {7286864317269821294u, 2135987035920910082u},
  {7005857020398200553u, 1652639921975621497u},
  {17965325103354776697u, 1278668206209430417u},
  {8928596168509315048u, 1978643211784836272u},
  {10075671573058298858u, 1530901034580419511u},
  {597001226353042382u, 1184477304306571148u},
  {1527430471115325346u, 1832889850782397517u},
  {12533209867169019542u, 1418129833677084982u},
  {5577825024675947042u, 2194449627517475473u},
  {11006974540203867551u, 1697873161311732311u},
  {10313493231639821582u, 1313665730009899186u},
  {12701016819766672773u, 2032799256770390445u},
};
static const uint32_t RY_POW5_FIX[21] = {0u, 0u, 0u, 0u, 1073741824u, 1500076437u, 1431590229u, 1448432917u, 1091896580u, 1079333904u, 1146442053u, 1146111296u, 1163220304u, 1073758208u, 2521039936u, 1431721317u, 1413824581u, 1075134801u, 1431671125u, 1363170645u, 261u};
static const uint32_t RY_INV_FIX[22] = {1414808916u, 67458373u, 268701696u, 4195348u, 1073807360u, 1091917141u, 1108u, 65604u, 1073741824u, 1140850753u, 1346716752u, 1431634004u, 1365595476u, 1073758208u, 16777217u, 66816u, 1364284433u, 89478484u, 1346442496u, 1074003968u, 84148496u, 0u};
static inline uint32_t ry_pow5bits(int32_t e) { return (uint32_t)(((e * 1217359) >> 19) + 1); }
static inline uint32_t ry_log10p2(int32_t e) { return (uint32_t)((e * 78913) >> 18); }
static inline uint32_t ry_log10p5(int32_t e) { return (uint32_t)((e * 732923) >> 20); }
// 5^i (or 2^k / 5^i) to 125 bits, as Ryu's full tables have it: a stored power every 26, times
// 5^offset, plus a stored 2-bit correction (generated so the result is exact)
static inline void ry_pow5(uint32_t i, uint64_t r[2]) {
    uint32_t b = i / 26, off = i - b * 26;
    const uint64_t *mul = RY_POW5_BASE[b];
    if (off == 0) { r[0] = mul[0]; r[1] = mul[1]; return; }
    uint64_t m = RY_POW5[off];
    ry_u128 b0 = (ry_u128)m * mul[0], b2 = (ry_u128)m * mul[1];
    uint32_t d = ry_pow5bits((int32_t)i) - ry_pow5bits((int32_t)(b * 26));
    ry_u128 s = (b0 >> d) + (b2 << (64 - d)) + ((RY_POW5_FIX[i / 16] >> ((i % 16) * 2)) & 3);
    r[0] = (uint64_t)s; r[1] = (uint64_t)(s >> 64);
}
static inline void ry_inv5(uint32_t i, uint64_t r[2]) {
    uint32_t b = (i + 25) / 26, off = b * 26 - i;
    const uint64_t *mul = RY_INV_BASE[b];
    if (off == 0) { r[0] = mul[0]; r[1] = mul[1]; return; }
    uint64_t m = RY_POW5[off];
    ry_u128 b0 = (ry_u128)m * (mul[0] - 1), b2 = (ry_u128)m * mul[1];
    uint32_t d = ry_pow5bits((int32_t)(b * 26)) - ry_pow5bits((int32_t)i);
    ry_u128 s = (b0 >> d) + (b2 << (64 - d)) + 1 + ((RY_INV_FIX[i / 16] >> ((i % 16) * 2)) & 3);
    r[0] = (uint64_t)s; r[1] = (uint64_t)(s >> 64);
}
static inline uint32_t ry_pow5factor(uint64_t v) { uint32_t n = 0; while (v % 5 == 0) { v /= 5; n++; } return n; }
static inline uint64_t ry_mulshift(uint64_t m, const uint64_t *mul, int32_t j) {
    ry_u128 b0 = (ry_u128)m * mul[0], b2 = (ry_u128)m * mul[1];
    return (uint64_t)(((b0 >> 64) + b2) >> (j - 64));
}
// v = *digits * 10^*e10, *digits the fewest digits; mantissa and exponent are v's IEEE fields
// (finite, nonzero)
static void ry_d2d(uint64_t mant, uint32_t expo, uint64_t *digits, int32_t *e10out) {
    int32_t e2;
    uint64_t m2;
    if (expo == 0) { e2 = 1 - 1023 - 52 - 2; m2 = mant; }
    else { e2 = (int32_t)expo - 1023 - 52 - 2; m2 = (1ull << 52) | mant; }
    bool even = (m2 & 1) == 0, accept = even;
    uint64_t mv = 4 * m2;
    uint32_t mmshift = mant != 0 || expo <= 1;
    uint64_t vr, vp, vm;
    int32_t e10;
    bool vm0 = false, vr0 = false;     // vm / vr have only zeros below the digits kept
    if (e2 >= 0) {
        uint32_t q = ry_log10p2(e2) - (e2 > 3);
        e10 = (int32_t)q;
        int32_t k = 125 + (int32_t)ry_pow5bits((int32_t)q) - 1, i = -e2 + (int32_t)q + k;
        uint64_t pw[2];
        ry_inv5(q, pw);
        vr = ry_mulshift(4 * m2, pw, i);
        vp = ry_mulshift(4 * m2 + 2, pw, i);
        vm = ry_mulshift(4 * m2 - 1 - mmshift, pw, i);
        if (q <= 21) {
            if (mv % 5 == 0) vr0 = ry_pow5factor(mv) >= q;
            else if (accept) vm0 = ry_pow5factor(mv - 1 - mmshift) >= q;
            else vp -= ry_pow5factor(mv + 2) >= q;
        }
    } else {
        uint32_t q = ry_log10p5(-e2) - (-e2 > 1);
        e10 = (int32_t)q + e2;
        int32_t i = -e2 - (int32_t)q, k = (int32_t)ry_pow5bits(i) - 125, j = (int32_t)q - k;
        uint64_t pw[2];
        ry_pow5((uint32_t)i, pw);
        vr = ry_mulshift(4 * m2, pw, j);
        vp = ry_mulshift(4 * m2 + 2, pw, j);
        vm = ry_mulshift(4 * m2 - 1 - mmshift, pw, j);
        if (q <= 1) {
            vr0 = true;
            if (accept) vm0 = mmshift == 1;
            else --vp;
        } else if (q < 63) {
            vr0 = (mv & ((1ull << q) - 1)) == 0;
        }
    }
    int32_t removed = 0;
    uint8_t last = 0;
    uint64_t out;
    if (vm0 || vr0) {
        for (;;) {
            uint64_t vpd = vp / 10, vmd = vm / 10;
            if (vpd <= vmd) break;
            uint32_t vmm = (uint32_t)(vm - 10 * vmd);
            uint64_t vrd = vr / 10;
            uint32_t vrm = (uint32_t)(vr - 10 * vrd);
            vm0 &= vmm == 0;
            vr0 &= last == 0;
            last = (uint8_t)vrm;
            vr = vrd; vp = vpd; vm = vmd;
            removed++;
        }
        if (vm0) {
            for (;;) {
                uint64_t vmd = vm / 10;
                uint32_t vmm = (uint32_t)(vm - 10 * vmd);
                if (vmm != 0) break;
                uint64_t vpd = vp / 10, vrd = vr / 10;
                uint32_t vrm = (uint32_t)(vr - 10 * vrd);
                vr0 &= last == 0;
                last = (uint8_t)vrm;
                vr = vrd; vp = vpd; vm = vmd;
                removed++;
            }
        }
        if (vr0 && last == 5 && vr % 2 == 0) last = 4;     // a tie: round half to even
        out = vr + ((vr == vm && (!accept || !vm0)) || last >= 5);
    } else {
        bool up = false;
        uint64_t vpd = vp / 100, vmd = vm / 100;
        if (vpd > vmd) {
            uint64_t vrd = vr / 100;
            uint32_t vrm = (uint32_t)(vr - 100 * vrd);
            up = vrm >= 50;
            vr = vrd; vp = vpd; vm = vmd;
            removed += 2;
        }
        for (;;) {
            vpd = vp / 10; vmd = vm / 10;
            if (vpd <= vmd) break;
            uint64_t vrd = vr / 10;
            uint32_t vrm = (uint32_t)(vr - 10 * vrd);
            up = vrm >= 5;
            vr = vrd; vp = vpd; vm = vmd;
            removed++;
        }
        out = vr + (vr == vm || up);
    }
    *digits = out;
    *e10out = e10 + removed;
}
static const char ry_d2[201] =
    "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
    "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";
static inline int ry_ndigits(uint64_t v) {      // 1..17 (Ryu's output has at most 17)
    static const uint64_t p10[17] = {10ull, 100ull, 1000ull, 10000ull, 100000ull, 1000000ull, 10000000ull,
        100000000ull, 1000000000ull, 10000000000ull, 100000000000ull, 1000000000000ull, 10000000000000ull,
        100000000000000ull, 1000000000000000ull, 10000000000000000ull, 100000000000000000ull};
    int n = 1;
    while (n < 17 && v >= p10[n - 1]) n++;
    return n;
}
static inline void ry_digits(char *d, uint64_t v, int n) {    // exactly n digits, d[0] the first
    char *p = d + n;
    while (v >= 100) { uint64_t q = v / 100; uint32_t r = (uint32_t)(v - q * 100); p -= 2; memcpy(p, ry_d2 + 2 * r, 2); v = q; }
    if (v >= 10) { p -= 2; memcpy(p, ry_d2 + 2 * v, 2); }
    else *--p = (char)('0' + v);
}
// printf's %.{P}g of digits * 10^e10, plus ".0" when it shows no '.' or exponent: what the
// snprintf loop prints. P is 15, or the digit count when more (or for a subnormal: sub)
static int ry_format(char *b, bool neg, uint64_t digits, int32_t e10, bool sub) {
    int n = ry_ndigits(digits);
    int P = sub ? n : n > 15 ? n : 15;          // (%g's precision)
    int X = e10 + n - 1, len = 0;               // v = d.ddd * 10^X
    if (neg) b[len++] = '-';
    if (X < -4 || X >= P) {
        char d[20];
        ry_digits(d, digits, n);
        b[len++] = d[0];
        if (n > 1) { b[len++] = '.'; memcpy(b + len, d + 1, n - 1); len += n - 1; }
        b[len++] = 'e';
        b[len++] = X < 0 ? '-' : '+';
        int ax = X < 0 ? -X : X;
        if (ax >= 100) { b[len++] = (char)('0' + ax / 100); ax %= 100; }
        memcpy(b + len, ry_d2 + 2 * ax, 2); len += 2;
    } else if (X < 0) {
        b[len++] = '0'; b[len++] = '.';
        for (int z = 0; z < -X - 1; z++) b[len++] = '0';
        ry_digits(b + len, digits, n); len += n;
    } else if (n > X + 1) {
        ry_digits(b + len, digits, n);           // then open a gap for the point
        memmove(b + len + X + 2, b + len + X + 1, n - X - 1);
        b[len + X + 1] = '.';
        len += n + 1;
    } else {
        ry_digits(b + len, digits, n); len += n;
        for (int z = 0; z < X + 1 - n; z++) b[len++] = '0';
        b[len++] = '.'; b[len++] = '0';
    }
    b[len] = 0;
    return len;
}
#endif
static int tern_fmt_float(char *b, size_t cap, double v) {
#ifdef __SIZEOF_INT128__
    if (fabs(v) < 1e15 && v == (double)(int64_t)v && !(v == 0 && signbit(v))) {   // whole: n.0 (range first: inf -> int traps on wasm)
        int64_t w = (int64_t)v;
        int len = 0;
        if (w < 0) { b[len++] = '-'; w = -w; }
        int n = w ? ry_ndigits((uint64_t)w) : 1;
        ry_digits(b + len, (uint64_t)w, n); len += n;
        b[len++] = '.'; b[len++] = '0'; b[len] = 0;
        return len;
    }
    int n = tern_fmt_short(b, v, 4);       // up to 4 decimal places (prices, readings): cheaper than Ryu
    if (n) return n;
    uint64_t bits;
    memcpy(&bits, &v, 8);
    uint64_t mant = bits & ((1ull << 52) - 1);
    uint32_t expo = (uint32_t)(bits >> 52) & 0x7ff;
    if (expo != 0x7ff && (mant != 0 || expo == 1)) {
        uint64_t digits;
        int32_t e10;
        ry_d2d(mant, expo, &digits, &e10);
        return ry_format(b, bits >> 63, digits, e10, expo == 0);
    }
#endif
    int m = tern_fmt_short(b, v, 15);      // (powers of two like 0.5 and 1024.0 have short decimals)
    if (m) return m;
    return tern_fmt_float_slow(b, cap, v);
}
static void str_append_float(Str_t **p, double v) { char b[40]; str_append_raw(p, b, tern_fmt_float(b, sizeof b, v)); }
static void str_append_bool(Str_t **p, bool v) { if (v) str_append_raw(p, "true", 4); else str_append_raw(p, "false", 5); }

static Str_t *str_of_int(int64_t v) { Str_t *s = TERN_EMPTY_STR; str_append_int(&s, v); return s; }
static Str_t *str_of_float(double v) { Str_t *s = TERN_EMPTY_STR; str_append_float(&s, v); return s; }
static Str_t *str_of_bool(bool v) { return str_from(v ? "true" : "false", v ? 4 : 5); }
// an f32 as the shortest decimal that reads back as the same f32 (0.1, not 0.100000001),
// written the way a float is
static int tern_fmt_f32(char *b, size_t cap, float f) {
    if (!isfinite(f) || f == 0) return tern_fmt_float(b, cap, (double)f);
    char t[32];
    for (int p = 1; p <= 9; p++) {
        snprintf(t, sizeof t, "%.*g", p, (double)f);
        if (strtof(t, NULL) == f) break;
    }
    return tern_fmt_float(b, cap, strtod(t, NULL));
}
static void str_append_f32(Str_t **p, float v) { char b[40]; str_append_raw(p, b, tern_fmt_f32(b, sizeof b, v)); }
static Str_t *str_of_f32(float v) { Str_t *s = TERN_EMPTY_STR; str_append_f32(&s, v); return s; }

static Str_t *str_concat(const Str_t *a, const Str_t *b) {
    if (a->len == 0) { Str_t *r = (Str_t *)b; rt_s(r); return r; }
    if (b->len == 0) { Str_t *r = (Str_t *)a; rt_s(r); return r; }
    int64_t n = (int64_t)a->len + b->len;
    if (TERN_UNLIKELY(n > (int64_t)UINT32_MAX)) tern_panic(0, "string too long (over 4GB)");
    Str_t *s = str_new(n);
    memcpy(s->data, a->data, a->len);
    memcpy(s->data + a->len, b->data, b->len);
    s->len = (uint32_t)n;
    return s;
}
static inline bool str_eq(const Str_t *a, const Str_t *b) {
    return a == b || (a->len == b->len && tern_eqb(a->data, b->data, a->len));
}
static inline bool str_eq_byte(const Str_t *a, unsigned char c) { return a->len == 1 && (unsigned char)a->data[0] == c; }
static inline int str_cmp(const Str_t *a, const Str_t *b) {
    uint32_t n = a->len < b->len ? a->len : b->len, i = 0;
    // (sorting compares many short keys: 8 bytes at a time, big-endian so that integer order
    // is byte order, and a byte loop for the rest, instead of a memcmp call each time)
    for (; i + 8 <= n && i < 64; i += 8) {
        uint64_t x, y; memcpy(&x, a->data + i, 8); memcpy(&y, b->data + i, 8);
        if (x != y) { x = __builtin_bswap64(x); y = __builtin_bswap64(y); return x < y ? -1 : 1; }
    }
    int c = 0;
    if (n - i > 8) c = memcmp(a->data + i, b->data + i, n - i);
    else for (; i < n; i++) if (a->data[i] != b->data[i]) { c = (unsigned char)a->data[i] < (unsigned char)b->data[i] ? -1 : 1; break; }
    return c ? c : (a->len < b->len ? -1 : a->len > b->len);
}
static inline bool str_eq_lit(const Str_t *a, const char *p, uint32_t n) { return a->len == n && memcmp(a->data, p, n) == 0; }

static Str_t *str_at(const Str_t *s, int64_t i, int line) {
    if (TERN_UNLIKELY((uint64_t)i >= (uint64_t)s->len)) tern_oob(i, s->len, line);
    return tern_chars[(unsigned char)s->data[i]];
}
static int64_t str_byte(const Str_t *s, int64_t i, int line) {
    if (TERN_UNLIKELY((uint64_t)i >= (uint64_t)s->len)) tern_oob(i, s->len, line);
    return (unsigned char)s->data[i];
}
static inline void tern_range(int64_t *lo, int64_t *hi, int64_t n, int line) {
    if (*lo < 0) *lo = 0;
    if (*hi > n) *hi = n;
    if (TERN_UNLIKELY(*lo > *hi && *lo > n)) tern_oob(*lo, n, line);
    if (*hi < *lo) *hi = *lo;
}
static Str_t *str_slice(const Str_t *s, int64_t lo, int64_t hi, int line) {
    tern_range(&lo, &hi, s->len, line);
    if (lo == 0 && hi == s->len) { Str_t *r = (Str_t *)s; rt_s(r); return r; }
    return str_from(s->data + lo, hi - lo);
}
// s[lo..hi] == b, without building the substring (the same range errors as s[lo..hi])
static inline bool str_slice_eq(const Str_t *s, int64_t lo, int64_t hi, const Str_t *b, int line) {
    tern_range(&lo, &hi, s->len, line);
    return hi - lo == (int64_t)b->len && memcmp(s->data + lo, b->data, (size_t)b->len) == 0;
}
// s += x[lo..hi], without building the substring
static inline __attribute__((always_inline)) void str_append_slice(Str_t **p, const Str_t *x, int64_t lo, int64_t hi, int line) {
    tern_range(&lo, &hi, x->len, line);
    str_append_raw(p, x->data + lo, hi - lo);
}
static inline Str_t *tern_chr(int64_t n, int line);         // (panic.h)
// s += chr(n) and s += t[i]: the byte appended (no 1-byte string, no length branches)
static inline void str_append_chr(Str_t **p, int64_t n, int line) {
    if (TERN_UNLIKELY((uint64_t)n > 255)) (void)tern_chr(n, line);       // (its range error)
    char c = (char)n;
    str_append_raw(p, &c, 1);
}
static inline void str_append_at(Str_t **p, const Str_t *x, int64_t i, int line) {
    if (TERN_UNLIKELY((uint64_t)i >= (uint64_t)x->len)) tern_oob(i, x->len, line);
    char c = x->data[i];
    str_append_raw(p, &c, 1);
}
// s += a + b + ...: the pieces (slices, literals, single bytes, strings) appended with one
// capacity check. No piece is part of s (the compiler only does this when none reads s).
typedef struct { const char *p; int64_t n; } tern_piece;
static inline tern_piece tern_piece_slice(const Str_t *x, int64_t lo, int64_t hi, int line) {
    tern_range(&lo, &hi, x->len, line);
    return (tern_piece){x->data + lo, hi - lo};
}
static inline tern_piece tern_piece_at(const Str_t *x, int64_t i, int line) {
    if (TERN_UNLIKELY((uint64_t)i >= (uint64_t)x->len)) tern_oob(i, x->len, line);
    return (tern_piece){x->data + i, 1};
}
static inline tern_piece tern_piece_str(const Str_t *x) { return (tern_piece){x->data, x->len}; }
static inline int64_t tern_chr_byte(int64_t n, int line) {
    if (TERN_UNLIKELY((uint64_t)n > 255)) (void)tern_chr(n, line);      // (its range error)
    return n;
}
static inline __attribute__((always_inline)) void str_append_pieces(Str_t **p, const tern_piece *ps, int k) {
    int64_t tot = 0;
    for (int i = 0; i < k; i++) tot += ps[i].n;
    Str_t *s = *p;
    if (TERN_UNLIKELY(!(tern_is_unique(&s->rc) && str_cap(s) - (int64_t)s->len >= tot))) {
        if (tot == 0) return;
        s = str_reserve(p, tot);
    }
    char *w = s->data + s->len;
    for (int i = 0; i < k; i++) { tern_cpy(w, ps[i].p, (size_t)ps[i].n); w += ps[i].n; }
    s->len += (uint32_t)tot;
}
// A string a loop only appends to (codegen string builders): its write position and the end
// of its room, kept in locals while the loop runs; the length goes back at tern_sb_close.
// A string that isn't ours (or a literal) has no room: the first append copies it.
typedef struct { char *w, *e; } tern_sb;
static inline tern_sb tern_sb_open(Str_t **p) {
    Str_t *s = *p;
    tern_sb b;
    b.w = s->data + s->len;
    b.e = tern_is_unique(&s->rc) ? s->data + str_cap(s) : b.w;
    return b;
}
// (exact: s.reserve(n), room for n and no more when s must be copied anyway)
__attribute__((noinline)) static Str_t *tern_sb_grow(Str_t *s, char *w, int64_t n, bool exact) {
    if (w != s->data + s->len) s->len = (uint32_t)(w - s->data);   // (written to: s is ours)
    Str_t *t = s;
    if (exact) str_reserve_room(&t, n);
    else str_reserve(&t, n);
    return t;
}
static inline __attribute__((always_inline)) void tern_sb_pieces(tern_sb *b, Str_t **p, const tern_piece *ps, int k) {
    int64_t tot = 0;
    for (int i = 0; i < k; i++) tot += ps[i].n;
    if (TERN_UNLIKELY(b->e - b->w < tot)) {
        Str_t *s = tern_sb_grow(*p, b->w, tot, false);
        *p = s;
        b->w = s->data + s->len;
        b->e = s->data + str_cap(s);
    }
    for (int i = 0; i < k; i++) { tern_cpy(b->w, ps[i].p, (size_t)ps[i].n); b->w += ps[i].n; }
}
static inline void tern_sb_reserve(tern_sb *b, Str_t **p, int64_t n) {
    if (n > 0 && b->e - b->w < n) {
        Str_t *s = tern_sb_grow(*p, b->w, n, true);
        *p = s;
        b->w = s->data + s->len;
        b->e = s->data + str_cap(s);
    }
}
static inline void tern_sb_close(tern_sb *b, Str_t **p) {
    Str_t *s = *p;
    if (b->w != s->data + s->len) s->len = (uint32_t)(b->w - s->data);
}
// s = s[..hi]: shortened in place when s is ours (the bytes past hi are no one's), else a copy
static inline void str_truncate(Str_t **p, int64_t hi, int line) {
    Str_t *s = *p;
    int64_t lo = 0;
    tern_range(&lo, &hi, s->len, line);
    if (hi == (int64_t)s->len) return;
    if (tern_is_unique(&s->rc)) { s->len = (uint32_t)hi; return; }
    Str_t *t = str_from(s->data, hi);
    rl_s(s);
    *p = t;
}
static inline const char *tern_find_byte(const char *p, const char *e, char c);
// sub in p[0..n): a one-byte sub in a short string with tern_find_byte (8-byte loads from p, no
// call). glibc's memchr starts with an aligned 16-byte load, and a string's bytes start 8 into
// its block, so on a string just written (a split piece: `k = line.find(",")` per line) the load
// straddled the store and waited for it to reach the cache.
static inline const char *tern_find_sub(const char *p, size_t n, const Str_t *sub) {
    if (sub->len == 1) return n <= 32 ? tern_find_byte(p, p + n, sub->data[0]) : (const char *)memchr(p, sub->data[0], n);
    return (const char *)memmem(p, n, sub->data, sub->len);
}
static int64_t str_find(const Str_t *s, const Str_t *sub) {
    if (sub->len == 0) return 0;
    if (sub->len > s->len) return -1;
    const char *p = tern_find_sub(s->data, s->len, sub);
    return p ? (int64_t)(p - s->data) : -1;
}
// s[lo..hi].find(sub), .starts_with(p), .ends_with(p), without building the substring
static int64_t str_find_in(const Str_t *s, int64_t lo, int64_t hi, const Str_t *sub, int line) {
    tern_range(&lo, &hi, s->len, line);
    if (sub->len == 0) return 0;
    if (sub->len > hi - lo) return -1;
    const char *p = tern_find_sub(s->data + lo, (size_t)(hi - lo), sub);
    return p ? (int64_t)(p - (s->data + lo)) : -1;
}
static bool str_starts_in(const Str_t *s, int64_t lo, int64_t hi, const Str_t *p, int line) {
    tern_range(&lo, &hi, s->len, line);
    return p->len <= hi - lo && memcmp(s->data + lo, p->data, p->len) == 0;
}
static bool str_ends_in(const Str_t *s, int64_t lo, int64_t hi, const Str_t *p, int line) {
    tern_range(&lo, &hi, s->len, line);
    return p->len <= hi - lo && memcmp(s->data + hi - p->len, p->data, p->len) == 0;
}
// s.find_from(sub, start): the first match at or after start (-1 if none or start is out of range)
static int64_t str_find_from(const Str_t *s, const Str_t *sub, int64_t start) {
    if (start < 0 || start > (int64_t)s->len) return -1;
    if (sub->len == 0) return start;
    if (sub->len > s->len - start) return -1;
    const char *p = tern_find_sub(s->data + start, s->len - start, sub);
    return p ? (int64_t)(p - s->data) : -1;
}
static inline bool str_contains(const Str_t *s, const Str_t *sub) { return str_find(s, sub) >= 0; }
static inline bool str_starts_with(const Str_t *s, const Str_t *p) { return p->len <= s->len && memcmp(s->data, p->data, p->len) == 0; }
static inline bool str_ends_with(const Str_t *s, const Str_t *p) {
    return p->len <= s->len && memcmp(s->data + s->len - p->len, p->data, p->len) == 0;
}
static Str_t *str_trim(const Str_t *s) {
    uint32_t a = 0, b = s->len;
    while (a < b && (s->data[a] == ' ' || s->data[a] == '\t' || s->data[a] == '\n' || s->data[a] == '\r')) a++;
    while (b > a && (s->data[b - 1] == ' ' || s->data[b - 1] == '\t' || s->data[b - 1] == '\n' || s->data[b - 1] == '\r')) b--;
    return str_slice(s, a, b, 0);
}
static Str_t *str_case(const Str_t *s, bool upper) {
    Str_t *t = str_new(s->len);
    for (uint32_t i = 0; i < s->len; i++) {
        char c = s->data[i];
        t->data[i] = upper ? (c >= 'a' && c <= 'z' ? c - 32 : c) : (c >= 'A' && c <= 'Z' ? c + 32 : c);
    }
    t->len = s->len;
    if (t->len == 1) { Str_t *one = tern_chars[(unsigned char)t->data[0]]; tern_block_free(t); return one; }
    return t;
}
static Str_t *str_replace(const Str_t *s, const Str_t *a, const Str_t *b) {
    if (a->len == 0) { Str_t *r = (Str_t *)s; rt_s(r); return r; }
    Str_t *out = TERN_EMPTY_STR;
    uint32_t i = 0;
    while (i < s->len) {
        const char *p = a->len <= s->len - i ? (const char *)memmem(s->data + i, s->len - i, a->data, a->len) : NULL;
        if (!p) break;
        uint32_t at = (uint32_t)(p - s->data);
        str_append_raw(&out, s->data + i, at - i);
        str_append(&out, b);
        i = at + a->len;
    }
    if (i == 0) { rl_s(out); Str_t *r = (Str_t *)s; rt_s(r); return r; }
    str_append_raw(&out, s->data + i, s->len - i);
    return out;
}
// s * n: one block of the final size, filled by doubling what is already there
static Str_t *str_repeat(const Str_t *s, int64_t n) {
    if (n <= 0 || s->len == 0) return TERN_EMPTY_STR;
    if (TERN_UNLIKELY(n > (int64_t)UINT32_MAX / s->len)) tern_panic(0, "string too long (over 4GB)");
    int64_t total = n * s->len, done = s->len;
    Str_t *out = str_new(total);
    memcpy(out->data, s->data, s->len);
    while (done < total) {
        int64_t k = done < total - done ? done : total - done;
        memcpy(out->data + done, out->data, (size_t)k);
        done += k;
    }
    out->len = (uint32_t)total;
    return out;
}
static int64_t str_to_int(const Str_t *s, int64_t dflt) {
    uint32_t i = 0; bool neg = false;
    if (i < s->len && (s->data[i] == '-' || s->data[i] == '+')) neg = s->data[i++] == '-';
    if (i == s->len) return dflt;
    uint64_t limit = neg ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX, u = 0;
    for (; i < s->len; i++) {
        char c = s->data[i];
        if (c < '0' || c > '9') return dflt;
        if (u > (limit - (uint64_t)(c - '0')) / 10) return dflt;      // doesn't fit in an int
        u = u * 10 + (uint64_t)(c - '0');
    }
    return neg ? (int64_t)(0 - u) : (int64_t)u;
}
static double str_to_float(const Str_t *s, double dflt) {
    char b[64];
    if (s->len == 0 || s->len >= sizeof b) return dflt;
    memcpy(b, s->data, s->len); b[s->len] = 0;
    char *end; double v = strtod(b, &end);
    return *end ? dflt : v;
}
static uint64_t str_hash(const Str_t *s) {         // FNV-1a over 8-byte words, then mixed
    uint64_t h = 0x9E3779B97F4A7C15ull ^ s->len;
    uint32_t i = 0;
    for (; i + 8 <= s->len; i += 8) { uint64_t w; memcpy(&w, s->data + i, 8); h = (h ^ w) * 0x100000001B3ull; h ^= h >> 29; }
    // the last 0-7 bytes: two overlapping loads (or three bytes), not a memcpy call; the
    // length is already in h, so every byte still counts
    const char *p = s->data + i;
    uint32_t r = s->len - i;
    uint64_t w = 0;
    if (r >= 4) { uint32_t x, y; memcpy(&x, p, 4); memcpy(&y, p + r - 4, 4); w = (uint64_t)x | (uint64_t)y << 32; }
    else if (r) w = (uint64_t)(unsigned char)p[0] | (uint64_t)(unsigned char)p[r / 2] << 8 | (uint64_t)(unsigned char)p[r - 1] << 16;
    h = (h ^ w) * 0xBF58476D1CE4E5B9ull;
    h ^= h >> 31; h *= 0x94D049BB133111EBull; h ^= h >> 29;
    return h;
}
static void pr_s(Str_t *s, bool nested) {
    if (nested) putchar('"');
    fwrite(s->data, 1, s->len, stdout);
    if (nested) putchar('"');
}


static Str_t *str_url_decode(const Str_t *s) {
    if (!memchr(s->data, '%', s->len) && !memchr(s->data, '+', s->len)) { Str_t *r = (Str_t *)s; rt_s(r); return r; }
    Str_t *out = str_new(s->len);
    uint32_t n = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        char c = s->data[i];
        if (c == '+') c = ' ';
        else if (c == '%' && i + 2 < s->len) {
            int hi = s->data[i + 1], lo = s->data[i + 2];
            hi = hi <= '9' ? hi - '0' : (hi | 32) - 'a' + 10;
            lo = lo <= '9' ? lo - '0' : (lo | 32) - 'a' + 10;
            if (hi >= 0 && hi < 16 && lo >= 0 && lo < 16) { c = (char)(hi * 16 + lo); i += 2; }
        }
        out->data[n++] = c;
    }
    out->len = n;
    return out;
}
// The length of the well-formed UTF-8 sequence at p (1-4), or 0 if it isn't one: no
// overlong forms, surrogates or code points past U+10FFFF (RFC 3629). p[0] >= 0x80.
static inline uint32_t tern_utf8_seq(const unsigned char *p, uint32_t n) {
    unsigned char c = p[0];
    if (c >= 0xC2 && c <= 0xDF) return n >= 2 && (p[1] & 0xC0) == 0x80 ? 2 : 0;
    if (c >= 0xE0 && c <= 0xEF) {
        if (n < 3 || (p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) return 0;
        if (c == 0xE0 && p[1] < 0xA0) return 0;              // overlong
        if (c == 0xED && p[1] > 0x9F) return 0;              // a surrogate
        return 3;
    }
    if (c >= 0xF0 && c <= 0xF4) {
        if (n < 4 || (p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80 || (p[3] & 0xC0) != 0x80) return 0;
        if (c == 0xF0 && p[1] < 0x90) return 0;              // overlong
        if (c == 0xF4 && p[1] > 0x8F) return 0;              // past U+10FFFF
        return 4;
    }
    return 0;
}
// s appended as a JSON string (log lines, database text); the json module escapes in Tern
// Does any of these 8 bytes need escaping (a control byte, '"' or '\\')? Exact as a yes/no:
// the borrow tricks only go wrong in bytes above one that really matches.
static inline bool tern_json_esc8(uint64_t x) {
    const uint64_t ones = 0x0101010101010101ull, high = 0x8080808080808080ull;
    uint64_t q = x ^ (ones * '"'), b = x ^ (ones * '\\');
    return (((x - ones * 0x20) & ~x) | ((q - ones) & ~q) | ((b - ones) & ~b)) & high;
}
static void str_append_json(Str_t **o, const Str_t *s) {
    uint32_t n = s->len;
    const char *d = s->data;
    // room for all of it up front (escapes are rare): one growth at most, not one per piece
    Str_t *t = *o;
    if (!(tern_is_unique(&t->rc) && str_cap(t) - (int64_t)t->len >= (int64_t)n + 2)) str_reserve(o, (int64_t)n + 2);
    str_append_raw(o, "\"", 1);
    uint32_t start = 0, i = 0;
    for (;;) {
        while (i + 8 <= n) {                     // 8 ASCII bytes at a time to the next byte to
            uint64_t x; memcpy(&x, d + i, 8);    // escape or check (non-ASCII)
            if (tern_json_esc8(x) || (x & 0x8080808080808080ull)) break;
            i += 8;
        }
        if (i >= n) break;
        unsigned char c = (unsigned char)d[i];
        if (c >= 0x80) {                         // a run of non-ASCII characters in one go
            const unsigned char *p = (const unsigned char *)d + i, *e = (const unsigned char *)d + n;
            uint32_t k = 1;
            while (p < e && *p >= 0x80 && (k = tern_utf8_seq(p, (uint32_t)(e - p)))) p += k;
            i = (uint32_t)(p - (const unsigned char *)d);
            if (p == e || *p < 0x80) continue;
            str_append_raw(o, d + start, i - start);      // not well-formed UTF-8: U+FFFD, as
            str_append_raw(o, "\xEF\xBF\xBD", 3);           // Go's encoder does, so the output is
            start = ++i;                                   // always valid JSON (RFC 8259)
            continue;
        }
        if (c >= 0x20 && c != '"' && c != '\\') { i++; continue; }
        str_append_raw(o, d + start, i - start);
        char esc[8]; int k = 2;
        if (c == '"') memcpy(esc, "\\\"", 2);
        else if (c == '\\') memcpy(esc, "\\\\", 2);
        else if (c == '\n') memcpy(esc, "\\n", 2);
        else if (c == '\r') memcpy(esc, "\\r", 2);
        else if (c == '\t') memcpy(esc, "\\t", 2);
        else {
            static const char hex[] = "0123456789abcdef";
            memcpy(esc, "\\u00", 4); esc[4] = hex[c >> 4]; esc[5] = hex[c & 15]; k = 6;
        }
        str_append_raw(o, esc, k);
        start = ++i;
    }
    str_append_raw(o, d + start, n - start);
    str_append_raw(o, "\"", 1);
}
static Str_t *str_json_quote(const Str_t *s) {       // "...", escaped for JSON
    Str_t *out = str_new(s->len + 2);
    str_append_raw(&out, "\"", 1);
    uint32_t start = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        unsigned char c = (unsigned char)s->data[i];
        if (c >= 0x80) {                    // valid UTF-8 as is; a stray byte becomes U+FFFD
            uint32_t k = tern_utf8_seq((const unsigned char *)s->data + i, s->len - i);
            if (k) { i += k - 1; continue; }
            str_append_raw(&out, s->data + start, i - start);
            str_append_raw(&out, "\xEF\xBF\xBD", 3);
            start = i + 1;
            continue;
        }
        if (c >= 0x20 && c != '"' && c != '\\') continue;
        str_append_raw(&out, s->data + start, i - start);
        char esc[8]; int n;
        switch (c) {
        case '"': n = 2; memcpy(esc, "\\\"", 2); break;
        case '\\': n = 2; memcpy(esc, "\\\\", 2); break;
        case '\n': n = 2; memcpy(esc, "\\n", 2); break;
        case '\r': n = 2; memcpy(esc, "\\r", 2); break;
        case '\t': n = 2; memcpy(esc, "\\t", 2); break;
        default: n = snprintf(esc, sizeof esc, "\\u%04x", c);
        }
        str_append_raw(&out, esc, n);
        start = i + 1;
    }
    str_append_raw(&out, s->data + start, s->len - start);
    str_append_raw(&out, "\"", 1);
    return out;
}

// split and join build/read [str] arrays: { header; tern_ref refs[] } (see As_t)
typedef struct { int32_t rc; uint32_t len; tern_ref data[]; } StrArr_t;
static StrArr_t *strarr_push(StrArr_t *a, Str_t *s) {     // takes ownership of s
    int64_t cap = tern_block_class(a) ? ((int64_t)tern_class_bytes(tern_block_class(a)) - 8) / (int64_t)sizeof(tern_ref) : (a->rc < 0 ? 0 : tern_block_big_cap(a));
    if ((char *)a == tern_base || (int64_t)a->len == cap) {
        int64_t nc = a->len < 4 ? 8 : (int64_t)a->len * 2;
        StrArr_t *b = (StrArr_t *)tern_block_new(8 + sizeof(tern_ref) * (size_t)nc, nc);
        memcpy(b->data, a->data, sizeof(tern_ref) * (size_t)a->len);
        b->len = a->len;
        if ((char *)a != tern_base) tern_block_free_grown(a);
        a = b;
    }
    a->data[a->len++] = tern_enc(s);
    return a;
}
// `for w in s.split(sep)`: the piece starting at *at, and *at moved past it (-1 after the
// last one). The same pieces as str_split, one at a time, so the loop never holds them all.
static inline int64_t str_split_first(const Str_t *s, const Str_t *sep) {
    return s->len == 0 && sep->len == 0 ? -1 : 0;
}

// how many bytes in [p, e) are c. The plain loop's vectorization widens each compare to
// 32-bit lanes (16 instructions per 16 bytes); this subtracts the compare's -1s in 8-bit
// lanes (2 per 16 bytes) and adds them up every 255 rounds.
static inline uint32_t tern_count_byte(const char *p, const char *e, char c) {
    uint32_t n = 0;
#ifdef TERN_MEMMEM_PAIR
    tern_v16 cv = TERN_V16_SPLAT((uint8_t)c);
    while (e - p >= 16) {
        const char *stop = e - p >= 16 * 255 ? p + 16 * 255 : p + ((e - p) & ~(int64_t)15);
#if defined(__aarch64__)
        uint8x16_t acc = vdupq_n_u8(0);
        for (; p < stop; p += 16) acc = vsubq_u8(acc, TERN_V16_EQ(p, cv));
        n += vaddlvq_u8(acc);
#elif defined(__x86_64__)
        __m128i acc = _mm_setzero_si128();
        for (; p < stop; p += 16) acc = _mm_sub_epi8(acc, TERN_V16_EQ(p, cv));
        acc = _mm_sad_epu8(acc, _mm_setzero_si128());
        n += (uint32_t)(_mm_cvtsi128_si64(acc) + _mm_extract_epi16(acc, 4));
#else
        v128_t acc = wasm_i8x16_splat(0);
        for (; p < stop; p += 16) acc = wasm_i8x16_sub(acc, TERN_V16_EQ(p, cv));
        acc = wasm_u32x4_extadd_pairwise_u16x8(wasm_u16x8_extadd_pairwise_u8x16(acc));
        n += (uint32_t)(wasm_i32x4_extract_lane(acc, 0) + wasm_i32x4_extract_lane(acc, 1) + wasm_i32x4_extract_lane(acc, 2) + wasm_i32x4_extract_lane(acc, 3));
#endif
    }
#endif
    for (; p < e; p++) n += *p == c;
    return n;
}

#ifdef TERN_MEMMEM_PAIR
static inline uint64_t tern_mask64(const char *p, int c) {
    tern_v16 cv = TERN_V16_SPLAT((uint8_t)c);
#if defined(__aarch64__)
    static const uint8_t bw[16] = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    uint8x16_t w = vld1q_u8(bw);
    uint8x16_t a = vandq_u8(TERN_V16_EQ(p, cv), w), b = vandq_u8(TERN_V16_EQ(p + 16, cv), w);
    uint8x16_t x = vandq_u8(TERN_V16_EQ(p + 32, cv), w), y = vandq_u8(TERN_V16_EQ(p + 48, cv), w);
    uint8x16_t m = vpaddq_u8(vpaddq_u8(a, b), vpaddq_u8(x, y));
    m = vpaddq_u8(m, m);
    return vgetq_lane_u64(vreinterpretq_u64_u8(m), 0);
#else
    uint64_t a = TERN_V16_BITS(TERN_V16_EQ(p, cv)), b = TERN_V16_BITS(TERN_V16_EQ(p + 16, cv));
    uint64_t x = TERN_V16_BITS(TERN_V16_EQ(p + 32, cv)), y = TERN_V16_BITS(TERN_V16_EQ(p + 48, cv));
    return a | b << 16 | x << 32 | y << 48;
#endif
}
#endif

// a piece of 17-128 bytes as eight 16-byte copies at offsets clamped to len-16: they
// overlap, but never pass the end, and no branch depends on the length (memcpy's size
// dispatch mispredicts on pieces of random lengths)
static inline Str_t *str_from_cut(const char *q, int64_t n) {
    if (n <= 16 || n > 128) return str_from(q, n);
    Str_t *s = (Str_t *)tern_block_new4(str_bytes(n), n);
    char *o = s->data;
    int64_t l = n - 16;
#define TERN_CUT16(off) { int64_t x = (off) < l ? (off) : l; memcpy(o + x, q + x, 16); }
    TERN_CUT16(0) TERN_CUT16(16) TERN_CUT16(32) TERN_CUT16(48) TERN_CUT16(64) TERN_CUT16(80) TERN_CUT16(96) TERN_CUT16(112)
#undef TERN_CUT16
    s->len = (uint32_t)n;
    return s;
}

static inline const char *tern_find_byte(const char *p, const char *e, char c);
// true when the first 8 pieces are all one length (fixed-width records): the one-pass loop's
// branches repeat with them, and it is faster there than two passes (8,350 vs 8,000 MB/s)
static inline bool tern_fixed_pieces(const char *d, const char *e, char c) {
    const char *p = tern_find_byte(d, e, c);
    if (!p) return false;
    int64_t w = p - d;
    for (int i = 0; i < 7; i++) {
        const char *q = tern_find_byte(p + 1, e, c);
        if (!q || q - p - 1 != w) return false;
        p = q;
    }
    return true;
}

static StrArr_t *str_split(const Str_t *s, const Str_t *sep) {
    StrArr_t *out = (StrArr_t *)tern_base;
    if (sep->len == 0) {
        for (uint32_t i = 0; i < s->len; i++) out = strarr_push(out, tern_chars[(unsigned char)s->data[i]]);
        return out;
    }
    if (sep->len == 1) {             // (the usual case: a space, comma, tab, or newline)
        char c = sep->data[0];
        const char *d = s->data, *e = d + s->len;
        uint32_t n = 1 + tern_count_byte(d, e, c);     // pieces: one more than separators; the array is sized once
#ifdef TERN_MEMMEM_PAIR
        if (s->len >= 64 && !tern_fixed_pieces(d, e, c)) {
            // Two passes. First the separators' offsets go into the array's own slots, 64 bytes
            // at a time: two written whether or not there are two (the array has 2 spare
            // slots), the rest in a loop, so lines of random lengths don't mispredict a branch
            // per piece. Then each offset becomes its piece (str_from_cut). Random 0-140 byte
            // lines 3,400 -> 6,000 MB/s (Go 5,200), words +8%, 72-byte lines the same.
            StrArr_t *a = (StrArr_t *)tern_block_new(8 + sizeof(tern_ref) * ((size_t)n + 2), n + 2);
            tern_ref *pos = a->data;
            uint32_t k = 0;
            int64_t off = 0, len = s->len;
            for (; len - off >= 64; off += 64) {
                uint64_t m = tern_mask64(d + off, c);
                uint32_t cnt = (uint32_t)__builtin_popcountll(m);
                tern_ref *o = pos + k;
                for (int j = 0; j < 2; j++) { o[j] = (tern_ref)(off + __builtin_ctzll(m | 1ull << 63)); m &= m - 1; }
                for (uint32_t j = 2; j < cnt; j++) { o[j] = (tern_ref)(off + __builtin_ctzll(m)); m &= m - 1; }
                k += cnt;
            }
            for (; off < len; off++) if (d[off] == c) pos[k++] = (tern_ref)off;
            const char *q = d;
            for (uint32_t i = 0; i + 1 < n; i++) {
                const char *at = d + pos[i];
                a->data[i] = tern_enc(str_from_cut(q, at - q));
                q = at + 1;
            }
            a->data[n - 1] = tern_enc(str_from(q, e - q));
            a->len = n;
            return a;
        }
#endif
        // one pass (short strings, or no vectors): a piece as each separator is found
        StrArr_t *a = (StrArr_t *)tern_block_new(8 + sizeof(tern_ref) * (size_t)n, n);
        a->len = n;
        uint32_t k = 0;
        const char *q = d, *p = d;
#ifdef TERN_MEMMEM_PAIR
        tern_v16 cv = TERN_V16_SPLAT((uint8_t)c);
        for (; e - p >= 16; p += 16) {
            uint64_t bits = TERN_V16_BITS(TERN_V16_EQ(p, cv)) & TERN_V16_ONE;
            for (; bits; bits &= bits - 1) {
                const char *at = p + (__builtin_ctzll(bits) >> TERN_V16_SHIFT);
                a->data[k++] = tern_enc(str_from(q, at - q));
                q = at + 1;
            }
        }
#endif
        while ((p = tern_find_byte(p, e, c))) {     // (the last bytes, or all of them without vectors: 8 at a time)
            a->data[k++] = tern_enc(str_from(q, p - q));
            q = ++p;
        }
        a->data[k] = tern_enc(str_from(q, e - q));
        return a;
    }
    uint32_t i = 0;
    for (;;) {
        const char *p = sep->len <= s->len - i ? (const char *)memmem(s->data + i, s->len - i, sep->data, sep->len) : NULL;
        uint32_t at = p ? (uint32_t)(p - s->data) : s->len;
        out = strarr_push(out, str_from(s->data + i, at - i));
        if (!p) break;
        i = at + sep->len;
    }
    return out;
}
// `for w in s.split(sep)` (cgen.tn split_foreach): each piece is copied into the loop's own
// string, whose block is reused while nothing else holds it (copy-on-write: once the body
// keeps w, the next piece gets a new block). No allocation per piece in the usual loop.
// the first c in [p, e), or NULL: 8 bytes at a time (a zero byte in x ^ cccccccc marks it),
// then the last few one by one; never reads past e
static inline const char *tern_find_byte(const char *p, const char *e, char c) {
    uint64_t rep = 0x0101010101010101ull * (unsigned char)c;
    for (; e - p >= 8; p += 8) {
        uint64_t x; memcpy(&x, p, 8);
        x ^= rep;
        uint64_t z = (x - 0x0101010101010101ull) & ~x & 0x8080808080808080ull;
        if (z) return p + (__builtin_ctzll(z) >> 3);     // (little-endian: the lowest byte first)
    }
    for (; p < e; p++) if (*p == c) return p;
    return NULL;
}
// p[0..n) into a piece's string, where p..e is readable. A piece of up to 16 bytes goes in as
// ONE 16-byte copy when the source has 16 bytes there (the bytes past n are spare room).
// tern_cpy's two overlapping stores make the hash's first load straddle both, which the store
// buffer can't forward, so every piece waited for its stores to reach the cache: the loop
// `for w in text.split(" "): counts[w] += 1` went 137 -> 55 ms in a Linux VM, 68 -> 58 on macOS.
static inline void str_piece_cpy(char *d, const char *p, int64_t n, const char *e) {
    if (n <= 16 && e - p >= 16) memcpy(d, p, 16);
    else tern_cpy(d, p, (size_t)n);
}
static inline void str_set_piece(Str_t **w, const char *p, int64_t n, const char *e) {
    Str_t *s = *w;
    if (TERN_LIKELY(n > 1 && tern_is_unique(&s->rc) && str_cap(s) >= (n < 16 ? 16 : n))) {
        str_piece_cpy(s->data, p, n, e);
        s->len = (uint32_t)n;
        return;
    }
    rl_s(s);
    if (n > 1) {
        s = str_new(n < 24 ? 24 : n);
        str_piece_cpy(s->data, p, n, e);
        s->len = (uint32_t)n;
        *w = s;
        return;
    }
    *w = str_from(p, n);             // "" and one-byte strings are shared, immortal ones
}

// A [str] slot about to hold p[0..n), where p..e is readable: its own string reused when nothing
// else holds it and it has room (a row read record after record allocates nothing), else a new
// one of n bytes. (str_piece_cpy's one 16-byte copy: fields used as map keys, -25% in a Linux VM)
static inline void str_put_piece(Str_t **w, const char *p, int64_t n, const char *e) {
    Str_t *s = *w;
    int64_t cap;
    if (TERN_LIKELY(n > 1 && tern_is_unique(&s->rc) && (cap = str_cap(s)) >= n)) {
        if (cap >= 16) str_piece_cpy(s->data, p, n, e);
        else tern_cpy(s->data, p, (size_t)n);
        s->len = (uint32_t)n;
        return;
    }
    rl_s(s);
    *w = str_from(p, n);
}
// xs[i] = s[lo..hi] on a [str] (cgen.tn assign_in): into the slot's string, as str_put_piece
static void str_set_slice(tern_ref *slot, const Str_t *s, int64_t lo, int64_t hi, int line) {
    tern_range(&lo, &hi, s->len, line);
    Str_t *w = (Str_t *)tern_dec(*slot);
    if (w == s) {                    // its own string: copying into it would overwrite what's read
        *slot = tern_enc(str_from(s->data + lo, hi - lo));
        rl_s(w);
        return;
    }
    str_put_piece(&w, s->data + lo, hi - lo, s->data + s->len);
    *slot = tern_enc(w);
}
// xs = s[lo..hi].split(sep) on a [str] variable (cgen.tn assign_in): when nothing else holds
// xs, its array and strings take the pieces (a separator of one byte), so splitting line
// after line into the same array allocates only when a piece outgrows its string.
static void str_split_into(StrArr_t **dst, Str_t *s, int64_t lo, int64_t hi, const Str_t *sep, int line) {
    tern_range(&lo, &hi, s->len, line);
    StrArr_t *a = *dst;
    rt_s(s);                         // (s may be one of a's strings)
    if (sep->len != 1 || !tern_is_unique(&a->rc)) {
        StrArr_t *b;
        if (sep->len == 1) {         // a new array, sized once, each piece a new string
            char c = sep->data[0];
            const char *q = s->data + lo, *e = s->data + hi, *p;
            uint32_t n = 1 + tern_count_byte(q, e, c);
            b = (StrArr_t *)tern_block_new(8 + sizeof(tern_ref) * (size_t)n, n);
            b->len = n;
            for (uint32_t k = 0; k + 1 < n; k++) {
                p = tern_find_byte(q, e, c);
                b->data[k] = tern_enc(str_from(q, p - q));
                q = p + 1;
            }
            b->data[n - 1] = tern_enc(str_from(q, e - q));
        } else {
            Str_t *t = str_from(s->data + lo, hi - lo);
            b = str_split(t, sep);
            rl_s(t);
        }
        if (tern_release(&a->rc)) {
            for (int64_t i = (int64_t)a->len - 1; i >= 0; i--) rl_s((Str_t *)tern_dec(a->data[i]));
            tern_block_free(a);
        }
        *dst = b;
        rl_s(s);
        return;
    }
    char c = sep->data[0];
    const char *d = s->data + lo, *e = s->data + hi, *q = d, *p;
    // readable to the end of s's block (spare room included), so a short line's pieces still
    // get str_piece_cpy's one 16-byte copy; a literal (rc < 0) has no block around it
    const char *re = s->data + (s->rc >= 0 ? str_cap(s) : (int64_t)s->len);
    uint32_t k = 0;
    for (;;) {
        p = tern_find_byte(q, e, c);
        const char *end = p ? p : e;
        if (k < a->len) {
            Str_t *w = (Str_t *)tern_dec(a->data[k]);   // (never s itself: it's held twice now)
            str_put_piece(&w, q, end - q, re);
            a->data[k] = tern_enc(w);
        } else {
            a = strarr_push(a, str_from(q, end - q));
        }
        k++;
        if (!p) break;
        q = p + 1;
    }
    while (a->len > k) rl_s((Str_t *)tern_dec(a->data[--a->len]));
    *dst = a;
    rl_s(s);
}

// The first of bytes a, b, c in [p, e), or e: 8 bytes at a time, like tern_find_byte
static inline const char *tern_find3(const char *p, const char *e, char a, char b, char c) {
    const uint64_t one = 0x0101010101010101ull, high = 0x8080808080808080ull;
    uint64_t ra = one * (unsigned char)a, rb = one * (unsigned char)b, rc = one * (unsigned char)c;
    for (; e - p >= 8; p += 8) {
        uint64_t x; memcpy(&x, p, 8);
        uint64_t xa = x ^ ra, xb = x ^ rb, xc = x ^ rc;
        uint64_t z = ((xa - one) & ~xa) | ((xb - one) & ~xb) | ((xc - one) & ~xc);
        if (z & high) return p + (__builtin_ctzll(z & high) >> 3);   // (the lowest is exact)
    }
    for (; p < e; p++) if (*p == a || *p == b || *p == c) return p;
    return e;
}
#ifdef TERN_MEMMEM_PAIR
// the bits of the 64 bytes at p that are a, b or c (tern_mask64 for three bytes)
static inline uint64_t tern_mask64_3(const char *p, int a, int b, int c) {
    tern_v16 va = TERN_V16_SPLAT((uint8_t)a), vb = TERN_V16_SPLAT((uint8_t)b), vc = TERN_V16_SPLAT((uint8_t)c);
#define TERN_EQ3(q) TERN_V16_OR(TERN_V16_OR(TERN_V16_EQ(q, va), TERN_V16_EQ(q, vb)), TERN_V16_EQ(q, vc))
#if defined(__aarch64__)
    static const uint8_t bw[16] = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    uint8x16_t w = vld1q_u8(bw);
    uint8x16_t x0 = vandq_u8(TERN_EQ3(p), w), x1 = vandq_u8(TERN_EQ3(p + 16), w);
    uint8x16_t x2 = vandq_u8(TERN_EQ3(p + 32), w), x3 = vandq_u8(TERN_EQ3(p + 48), w);
    uint8x16_t m = vpaddq_u8(vpaddq_u8(x0, x1), vpaddq_u8(x2, x3));
    m = vpaddq_u8(m, m);
    return vgetq_lane_u64(vreinterpretq_u64_u8(m), 0);
#else
    uint64_t x0 = TERN_V16_BITS(TERN_EQ3(p)), x1 = TERN_V16_BITS(TERN_EQ3(p + 16));
    uint64_t x2 = TERN_V16_BITS(TERN_EQ3(p + 32)), x3 = TERN_V16_BITS(TERN_EQ3(p + 48));
    return x0 | x1 << 16 | x2 << 32 | x3 << 48;
#endif
#undef TERN_EQ3
}
#endif
// csv: the first separator, quote or \n at or after p (e if none). The 64 bytes at *mb have
// their bits in *mm, so the fields of a line come from one vector pass, not a scan each.
static inline const char *tern_csv_scan(const char *p, const char *e, const char **mb, uint64_t *mm, char c) {
#ifdef TERN_MEMMEM_PAIR
    for (;;) {
        if (p >= e) return e;
        if (p >= *mb && p < *mb + 64) {
            uint64_t bits = *mm & (~0ull << (p - *mb));
            if (bits) return *mb + __builtin_ctzll(bits);
            p = *mb + 64;
            continue;
        }
        if (e - p < 64) break;
        *mb = p;
        *mm = tern_mask64_3(p, c, '"', '\n');
    }
#else
    (void)mb; (void)mm;
#endif
    return tern_find3(p, e, c, '"', '\n');
}
// csv's field k of *a set to p[0..n), into the string already there when it can
static inline void tern_csv_set(StrArr_t **a, uint32_t k, const char *p, int64_t n, const char *e) {
    if (k < (*a)->len) {
        Str_t *w = (Str_t *)tern_dec((*a)->data[k]);
        str_put_piece(&w, p, n, e);
        (*a)->data[k] = tern_enc(w);
    } else {
        *a = strarr_push(*a, str_from(p, n));
    }
}
// a piece of a quoted field: set (first) or added to field k, with \r\n read as \n
static inline void tern_csv_piece(StrArr_t **a, uint32_t k, const char *p, int64_t n, bool first) {
    const char *e = p + n, *r = memchr(p, '\r', (size_t)n);
    if (!r && first) { tern_csv_set(a, k, p, n, e); return; }
    if (first) tern_csv_set(a, k, p, 0, e);
    Str_t *w = (Str_t *)tern_dec((*a)->data[k]);
    for (; r; r = memchr(r + 1, '\r', (size_t)(e - r - 1))) {
        if (r + 1 < e && r[1] == '\n') {
            str_append_raw(&w, p, r - p);
            p = r + 1;
        }
        if (r + 1 >= e) break;
    }
    str_append_raw(&w, p, e - p);
    (*a)->data[k] = tern_enc(w);
}
// csv.next with the usual options (csv.tn _record): the record at pos into *row, its array and
// strings reused when nothing else holds them; the position after it, and *line moved past its
// line breaks. -1 (nothing changed but *row) for anything else, a quote where one can't be or
// a quoted field never closed: csv.tn reads the record again and says where.
// flag._ref(t, a, lo, hi): the field named by a[lo..hi] ("-" matching "_") in flag's table of
// fields (records [size: 2 bytes][n][name][n][kind]...: flag._layout, compiler/codegen/cgen_glue.tn): the
// index of its kind letter, or -1. In place: no slice of the argument per flag, and a record
// whose name has another length is skipped by its size.
static int64_t tern_flag_ref(const Str_t *t, const Str_t *a, int64_t lo, int64_t hi) {
    if (lo < 0) lo = 0;
    if (hi > (int64_t)a->len) hi = a->len;
    int64_t n = hi - lo, len = t->len;
    if (n <= 0 || n > 255) return -1;
    const uint8_t *p = (const uint8_t *)t->data;
    const char *x = a->data + lo;
    for (int64_t r = 0; r + 3 <= len; ) {
        int64_t size = p[r] * 256 + p[r + 1];
        if (size < 4) return -1;
        if (p[r + 2] == n && r + 4 + n <= len) {
            int64_t k = 0;
            for (; k < n; k++) { char c = x[k] == '-' ? '_' : x[k]; if (c != (char)p[r + 3 + k]) break; }
            if (k == n) return r + 4 + n;
        }
        r += size;
    }
    return -1;
}
// path._clean(p, n): path.clean of p's first n bytes (Go's path.Clean). A clean prefix comes back
// without a copy when it is all of p; others are rebuilt in one pass, names copied with memmove.
static bool tern_path_is_clean(const char *s, int64_t n) {
    if (n <= 1) return n == 1;
    if (s[n - 1] == '/') return false;
    // one pass: clean unless a name starts with "." or is empty (then decide name by name)
    bool odd = s[0] == '.';
    int64_t i0 = 0;
    // 8 bytes at a time: a "/" whose next byte is "/" or "." (a stray hit only means the slow check)
    for (; !odd && i0 + 9 <= n; i0 += 8) {
        uint64_t x, y;
        memcpy(&x, s + i0, 8); memcpy(&y, s + i0 + 1, 8);
        const uint64_t lo = 0x0101010101010101ull, hi = 0x8080808080808080ull;
        uint64_t a = x ^ (lo * '/'), b = y ^ (lo * '/'), c = y ^ (lo * '.');
        uint64_t za = (a - lo) & ~a & hi, zb = (b - lo) & ~b & hi, zc = (c - lo) & ~c & hi;
        if (za & (zb | zc)) odd = true;
    }
    for (int64_t i = i0; !odd && i + 1 < n; i++)
        if (s[i] == '/' && (s[i + 1] == '/' || s[i + 1] == '.')) odd = true;
    if (!odd) return true;
    int64_t i = s[0] == '/';
    bool rooted = i == 1, real = false;
    while (i < n) {
        int64_t j = i;
        while (j < n && s[j] != '/') j++;
        int64_t w = j - i;
        if (w == 0) return false;
        if (s[i] == '.') {
            if (w == 1) return false;
            if (w == 2 && s[i + 1] == '.') { if (real || rooted) return false; }
            else real = true;
        } else real = true;
        i = j + 1;
    }
    return true;
}
static Str_t *tern_path_clean(Str_t *p, int64_t n) {
    if (n > (int64_t)p->len) n = p->len;
    if (n <= 0) return tern_chars['.'];
    const char *s = p->data;
    if (tern_path_is_clean(s, n)) {
        if (n == (int64_t)p->len) return str_share(p);
        return str_from(s, n);
    }
    Str_t *o = str_new(n + 1);
    char *b = o->data;
    bool rooted = s[0] == '/';
    int64_t r = 0, w = 0, dotdot = 0;
    if (rooted) { b[w++] = '/'; r = 1; dotdot = 1; }
    while (r < n) {
        if (s[r] == '/') r++;
        else if (s[r] == '.' && (r + 1 == n || s[r + 1] == '/')) r++;
        else if (s[r] == '.' && s[r + 1] == '.' && (r + 2 == n || s[r + 2] == '/')) {
            r += 2;
            if (w > dotdot) {
                w--;
                while (w > dotdot && b[w] != '/') w--;
            } else if (!rooted) {
                if (w > 0) b[w++] = '/';
                b[w++] = '.'; b[w++] = '.';
                dotdot = w;
            }
        } else {
            if ((rooted && w != 1) || (!rooted && w != 0)) b[w++] = '/';
            const char *e = memchr(s + r, '/', (size_t)(n - r));
            int64_t j = e ? e - s : n;
            memmove(b + w, s + r, (size_t)(j - r));
            w += j - r;
            r = j;
        }
    }
    if (w == 0) { rl_s(o); return tern_chars['.']; }
    if (w == 1) { Str_t *c = tern_chars[(unsigned char)b[0]]; rl_s(o); return c; }
    o->len = (uint32_t)w;
    return o;
}
// path.dir: everything before the last "/", cleaned ("." without one, "/" for "/x")
static Str_t *tern_path_dir(Str_t *p) {
    int64_t i = (int64_t)p->len - 1;
    while (i >= 0 && p->data[i] != '/') i--;
    if (i < 0) return tern_chars['.'];
    if (i == 0) return tern_chars['/'];
    return tern_path_clean(p, i);
}
// path.base / path.stem: the last name (trailing "/" ignored), and that name without its extension
static Str_t *tern_path_name(Str_t *p, bool stem) {
    int64_t e = p->len;
    if (e == 0) return tern_chars['.'];
    const char *s = p->data;
    while (e > 0 && s[e - 1] == '/') e--;
    if (e == 0) return tern_chars['/'];
    int64_t i = e - 1, dot = -1;
    for (; i >= 0 && s[i] != '/'; i--)
        if (stem && dot < 0 && s[i] == '.') dot = i;
    int64_t end = stem && dot > i + 1 ? dot : e;
    if (i < 0 && end == (int64_t)p->len) return str_share(p);
    return str_from(s + i + 1, end - i - 1);
}
static int64_t tern_csv_record(const Str_t *s, int64_t pos, int64_t sep, StrArr_t **row, int64_t *line) {
    const char *d = s->data, *e = d + s->len, *p = d + pos;
    char c = (char)sep;
    StrArr_t *a = *row;
    if (!tern_is_unique(&a->rc)) {
        if (tern_release(&a->rc)) {
            for (int64_t i = (int64_t)a->len - 1; i >= 0; i--) rl_s((Str_t *)tern_dec(a->data[i]));
            tern_block_free(a);
        }
        a = (StrArr_t *)tern_base;
    }
    uint32_t k = 0;
    int64_t lines = 1;
    const char *mb = e;              // (tern_csv_scan's 64 bytes: none yet)
    uint64_t mm = 0;
    for (;;) {
        if (p < e && *p == '"') {
            const char *start = ++p, *open = p;
            bool first = true;
            for (;;) {
                const char *q = memchr(p, '"', (size_t)(e - p));
                if (!q) { *row = a; return -1; }
                if (q + 1 < e && q[1] == '"') {          // "" is "
                    tern_csv_piece(&a, k, start, q + 1 - start, first);
                    first = false;
                    p = start = q + 2;
                    continue;
                }
                tern_csv_piece(&a, k, start, q - start, first);
                p = q + 1;
                if (p < e && *p != c && *p != '\n' && !(*p == '\r' && (p + 1 == e || p[1] == '\n'))) { *row = a; return -1; }
                break;
            }
            for (const char *x = open; (x = memchr(x, '\n', (size_t)(p - x))); x++) lines++;
            if (p < e && *p == '\r') p++;
        } else {
            const char *f = tern_csv_scan(p, e, &mb, &mm, c);
            if (f < e && *f == '"') { *row = a; return -1; }
            const char *end = f;
            if (end > p && end[-1] == '\r' && (f == e || *f == '\n')) end--;
            tern_csv_set(&a, k, p, end - p, e);
            p = f;
        }
        k++;
        if (p >= e) { lines--; break; }
        if (*p == c) { p++; continue; }
        p++;                         // past the \n
        break;
    }
    while (a->len > k) rl_s((Str_t *)tern_dec(a->data[--a->len]));
    *row = a;
    *line += lines;
    return p - d;
}

static inline void str_split_next_into(Str_t **w, const Str_t *s, const Str_t *sep, int64_t *at) {
    int64_t i = *at;
    const char *d = s->data + i, *e = s->data + s->len;
    if (sep->len == 0) {
        *at = i + 1 < (int64_t)s->len ? i + 1 : -1;
        rl_s(*w);
        *w = tern_chars[(unsigned char)*d];
        return;
    }
    const char *p = sep->len == 1 ? tern_find_byte(d, e, sep->data[0])
                  : sep->len <= (size_t)(e - d) ? (const char *)memmem(d, e - d, sep->data, sep->len) : NULL;
    if (!p) { *at = -1; str_set_piece(w, d, e - d, e); return; }
    *at = (p - s->data) + sep->len;
    str_set_piece(w, d, p - d, e);
}

// `for w in s.split(sep)` where c is sep's one byte, or -1 for any other sep (a literal's
// byte is a constant). The loop keeps a bit per byte for two 64-byte chunks: lo, the
// separators not used yet in the chunk holding byte at-1 (the last one found), and hi, all
// of the next chunk. A piece is then one count-trailing-zeros, and a chunk's compares are
// done a chunk ahead, so the branch that runs out of lo resolves at once instead of after a
// load and compare (the mispredicts that random line lengths cause cost less). The chunk is
// found from at, not kept: with a busy body the loop's state lives on the stack, and every
// extra word of it costs each piece. Lines: 12,600 -> 17,600 MB/s (Rust 15,400), random
// lines +13%, random words +47%; bench/tern/words (a map update per word) ties.
// the separator bits of the 64 bytes at k (only those before n)
__attribute__((noinline)) static uint64_t tern_mask64_end(const char *d, int64_t n, int64_t k, int c) {
    uint64_t m = 0;
    for (int64_t j = k; j < n && j < k + 64; j++) m |= (uint64_t)(d[j] == (char)c) << (j - k);
    return m;
}
static inline uint64_t tern_mask_at(const char *d, int64_t n, int64_t k, int c) {
#ifdef TERN_MEMMEM_PAIR
    if (TERN_LIKELY(k + 64 <= n)) return tern_mask64(d + k, c);
#endif
    return tern_mask64_end(d, n, k, c);
}
// hi before the first piece (lo starts at 0)
static inline uint64_t str_split_hi0(const Str_t *s, int c) {
#ifdef TERN_MEMMEM_PAIR
    if (c >= 0) return tern_mask_at(s->data, s->len, 0, c);
#endif
    return 0;
}
static inline void str_split_next_m(Str_t **w, const Str_t *s, const Str_t *sep, int c, int64_t *at, uint64_t *lop, uint64_t *hip) {
    if (c < 0) { str_split_next_into(w, s, sep, at); return; }
    const char *d = s->data;
    int64_t i = *at;
#ifdef TERN_MEMMEM_PAIR
    int64_t k = (i - 1) & ~(int64_t)63;
    uint64_t lo = *lop;
    if (TERN_UNLIKELY(!lo)) {
        int64_t n = s->len;
        uint64_t hi = *hip;
        for (;;) {
            k += 64;
            lo = hi;
            hi = tern_mask_at(d, n, k + 64, c);
            if (lo) break;
            if (k + 64 >= n) { *hip = hi; *at = -1; str_set_piece(w, d + i, n - i, d + n); return; }
        }
        *hip = hi;
    }
    int64_t p = k + __builtin_ctzll(lo);
    *lop = lo & (lo - 1);
    *at = p + 1;
    str_set_piece(w, d + i, p - i, d + s->len);
#else
    (void)lop; (void)hip;           // (no vectors, e.g. wasm: a search per piece)
    const char *e = d + s->len, *p = tern_find_byte(d + i, e, (char)c);
    if (!p) { *at = -1; str_set_piece(w, d + i, e - d - i, e); return; }
    *at = (p - d) + 1;
    str_set_piece(w, d + i, p - d - i, e);
#endif
}

// (what compilers before str_split_next_m call)
static inline void str_split_next_c(Str_t **w, const Str_t *s, const Str_t *sep, int c, int64_t *at) {
    if (c < 0) { str_split_next_into(w, s, sep, at); return; }
    const char *d = s->data + *at, *e = s->data + s->len;
    const char *p = tern_find_byte(d, e, (char)c);
    if (!p) { *at = -1; str_set_piece(w, d, e - d, e); return; }
    *at = (p - s->data) + 1;
    str_set_piece(w, d, p - d, e);
}

static Str_t *str_join(const Str_t *sep, const StrArr_t *xs) {
    if (xs->len == 1) { Str_t *r = (Str_t *)tern_dec(xs->data[0]); rt_s(r); return r; }
    int64_t n = xs->len ? (int64_t)sep->len * (xs->len - 1) : 0;
    for (uint32_t i = 0; i < xs->len; i++) n += ((Str_t *)tern_dec(xs->data[i]))->len;
    if (n == 0) return TERN_EMPTY_STR;
    if (TERN_UNLIKELY(n > (int64_t)UINT32_MAX)) tern_panic(0, "string too long (over 4GB)");
    Str_t *out = str_new(n);          // one allocation of exactly the result's size
    char *o = out->data;
    for (uint32_t i = 0; i < xs->len; i++) {
        if (i) { tern_cpy(o, sep->data, sep->len); o += sep->len; }
        const Str_t *x = (Str_t *)tern_dec(xs->data[i]);
        tern_cpy(o, x->data, x->len);
        o += x->len;
    }
    out->len = (uint32_t)n;
    return out;
}
