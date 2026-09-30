// Tern runtime: strings: UTF-8 values, copy-on-write, and the string library.
// ---------------------------------------------------------------- strings
// A str is an array of UTF-8 bytes with the same 8-byte header: refcounted,
// copy-on-write, stored as a compressed reference inside structs and arrays, and
// zeroed memory reads as "". Literals are created once at startup and never freed.
typedef struct { int32_t rc; uint32_t len; char data[]; } Str_t;
#define TERN_EMPTY_STR ((Str_t *)tern_base)
static Str_t *tern_chars[256];            // every one-byte string, so s[i] never allocates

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
    for (int i = 0; i < 256; i++) { char c = (char)i; tern_chars[i] = str_literal(&c, 1); }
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
    if (cap < 16) cap = 16;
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
static Str_t *str_concat_n(int n, const Str_t *const *xs) {
    int64_t total = 0;
    for (int i = 0; i < n; i++) total += xs[i]->len;
    if (total == 0) return TERN_EMPTY_STR;
    if (TERN_UNLIKELY(total > (int64_t)UINT32_MAX)) tern_panic(0, "string too long (over 4GB)");
    Str_t *s = str_new(total);
    char *q = s->data;
    for (int i = 0; i < n; i++) { memcpy(q, xs[i]->data, xs[i]->len); q += xs[i]->len; }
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
static int tern_fmt_short(char *b, double v) {
    static const double p10[16] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
    double a = fabs(v);
    if (!(a >= 1e-4 && a < 1e15)) return 0;
    for (int k = 0; k < 16; k++) {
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
// fewer significant bits, so fewer digits may do: 2.5e-310, not 2.50000000000002e-310)
static int tern_fmt_float(char *b, size_t cap, double v) {
    int n = tern_fmt_short(b, v);
    if (n) return n;
    int from = v != 0 && fabs(v) < 2.2250738585072014e-308 ? 1 : 15;
    for (int prec = from; prec <= 17; prec++) { snprintf(b, cap, "%.*g", prec, v); if (strtod(b, 0) == v) break; }
    if (!strpbrk(b, ".eni")) strcat(b, ".0");
    return (int)strlen(b);
}
static void str_append_float(Str_t **p, double v) { char b[40]; str_append_raw(p, b, tern_fmt_float(b, sizeof b, v)); }
static void str_append_bool(Str_t **p, bool v) { if (v) str_append_raw(p, "true", 4); else str_append_raw(p, "false", 5); }

static Str_t *str_of_int(int64_t v) { Str_t *s = TERN_EMPTY_STR; str_append_int(&s, v); return s; }
static Str_t *str_of_float(double v) { Str_t *s = TERN_EMPTY_STR; str_append_float(&s, v); return s; }
static Str_t *str_of_bool(bool v) { return str_from(v ? "true" : "false", v ? 4 : 5); }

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
static void tern_range(int64_t *lo, int64_t *hi, int64_t n, int line) {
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
// s += x[lo..hi], without building the substring
static void str_append_slice(Str_t **p, const Str_t *x, int64_t lo, int64_t hi, int line) {
    tern_range(&lo, &hi, x->len, line);
    str_append_raw(p, x->data + lo, hi - lo);
}
static int64_t str_find(const Str_t *s, const Str_t *sub) {
    if (sub->len == 0) return 0;
    if (sub->len > s->len) return -1;
    const char *p = (const char *)memmem(s->data, s->len, sub->data, sub->len);
    return p ? (int64_t)(p - s->data) : -1;
}
// s[lo..hi].find(sub), .starts_with(p), .ends_with(p), without building the substring
static int64_t str_find_in(const Str_t *s, int64_t lo, int64_t hi, const Str_t *sub, int line) {
    tern_range(&lo, &hi, s->len, line);
    if (sub->len == 0) return 0;
    if (sub->len > hi - lo) return -1;
    const char *p = (const char *)memmem(s->data + lo, (size_t)(hi - lo), sub->data, sub->len);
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
    const char *p = (const char *)memmem(s->data + start, s->len - start, sub->data, sub->len);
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
static Str_t *str_json_quote(const Str_t *s) {       // "...", escaped for JSON
    Str_t *out = str_new(s->len + 2);
    str_append_raw(&out, "\"", 1);
    uint32_t start = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        unsigned char c = (unsigned char)s->data[i];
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

static StrArr_t *str_split(const Str_t *s, const Str_t *sep) {
    StrArr_t *out = (StrArr_t *)tern_base;
    if (sep->len == 0) {
        for (uint32_t i = 0; i < s->len; i++) out = strarr_push(out, tern_chars[(unsigned char)s->data[i]]);
        return out;
    }
    if (sep->len == 1) {             // (the usual case: a space, comma, tab, or newline)
        char c = sep->data[0];
        const char *d = s->data, *e = d + s->len;
        uint32_t n = 1;              // pieces: one more than separators; the array is sized once
        for (uint32_t i = 0; i < s->len; i++) n += d[i] == c;          // (vectorized)
        StrArr_t *a = (StrArr_t *)tern_block_new(8 + sizeof(tern_ref) * (size_t)n, n);
        a->len = n;
        uint32_t k = 0;
        const char *q = d;
        for (const char *p = d; p < e; p++) {    // pieces are short: a byte loop beats a memchr call each
            if (*p != c) continue;
            a->data[k++] = tern_enc(str_from(q, p - q));
            q = p + 1;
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
static inline void str_set_piece(Str_t **w, const char *p, int64_t n) {
    Str_t *s = *w;
    if (TERN_LIKELY(n > 1 && tern_is_unique(&s->rc) && str_cap(s) >= n)) {
        tern_cpy(s->data, p, (size_t)n);
        s->len = (uint32_t)n;
        return;
    }
    rl_s(s);
    if (n > 1) {
        s = str_new(n < 24 ? 24 : n);
        tern_cpy(s->data, p, (size_t)n);
        s->len = (uint32_t)n;
        *w = s;
        return;
    }
    *w = str_from(p, n);             // "" and one-byte strings are shared, immortal ones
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
    if (!p) { *at = -1; str_set_piece(w, d, e - d); return; }
    *at = (p - s->data) + sep->len;
    str_set_piece(w, d, p - d);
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
