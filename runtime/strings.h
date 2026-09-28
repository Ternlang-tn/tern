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
    return c ? (int64_t)c * 8 - (int64_t)sizeof(Str_t) : tern_block_big_cap(s);
}
static inline Str_t *str_new(int64_t cap) {
    if (cap < 1) return TERN_EMPTY_STR;
    return (Str_t *)tern_block_new(str_bytes(cap), cap);
}
static inline void rt_s(Str_t *s) { if (s && s->rc >= 0) tern_retain(&s->rc); }
static inline void rl_s(Str_t *s) { if (s && tern_release(&s->rc)) tern_block_free(s); }

static Str_t *str_from(const char *p, int64_t n) {
    if (n <= 0) return TERN_EMPTY_STR;
    if (n == 1) return tern_chars[(unsigned char)p[0]];
    Str_t *s = str_new(n);
    memcpy(s->data, p, (size_t)n);
    s->len = (uint32_t)n;
    return s;
}
static Str_t *str_literal(const char *p, int64_t n) {    // immortal
    if (n == 0) return TERN_EMPTY_STR;
    Str_t *s = (Str_t *)tern_block_new(str_bytes(n + 1), n + 1);   // + a NUL, so C can read it in place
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
    int64_t cap = str_cap(s) * 2;
    if (s->rc < 0 || cap < need) cap = need;
    if (cap < 16) cap = 16;
    if (cap > (int64_t)UINT32_MAX) cap = UINT32_MAX;
    Str_t *t = str_new(cap);
    memcpy(t->data, s->data, s->len);
    t->len = s->len;
    if (tern_is_unique(&s->rc)) tern_block_free(s); else rl_s(s);
    *p = t;
    return t;
}
static inline void str_append_raw(Str_t **p, const char *d, int64_t n) {
    if (n <= 0) return;
    Str_t *s = str_reserve(p, n);
    memcpy(s->data + s->len, d, (size_t)n);
    s->len += (uint32_t)n;
}
static inline void str_append(Str_t **p, const Str_t *x) { str_append_raw(p, x->data, x->len); }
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
// the shortest digits that read back as v (15 to 17 for normal numbers; subnormals have
// fewer significant bits, so fewer digits may do: 2.5e-310, not 2.50000000000002e-310)
static int tern_fmt_float(char *b, size_t cap, double v) {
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
    return a == b || (a->len == b->len && memcmp(a->data, b->data, a->len) == 0);
}
static inline int str_cmp(const Str_t *a, const Str_t *b) {
    uint32_t n = a->len < b->len ? a->len : b->len;
    int c = memcmp(a->data, b->data, n);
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
static Str_t *str_repeat(const Str_t *s, int64_t n) {
    Str_t *out = TERN_EMPTY_STR;
    for (int64_t i = 0; i < n; i++) str_append(&out, s);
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
    uint64_t w = 0; memcpy(&w, s->data + i, s->len - i);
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

// split and join build/read [str] arrays: { header; uint32 refs[] } (see As_t)
typedef struct { int32_t rc; uint32_t len; uint32_t data[]; } StrArr_t;
static StrArr_t *strarr_push(StrArr_t *a, Str_t *s) {     // takes ownership of s
    int64_t cap = tern_block_class(a) ? ((int64_t)tern_block_class(a) * 8 - 8) / 4 : (a->rc < 0 ? 0 : tern_block_big_cap(a));
    if ((char *)a == tern_base || (int64_t)a->len == cap) {
        int64_t nc = a->len < 4 ? 8 : (int64_t)a->len * 2;
        StrArr_t *b = (StrArr_t *)tern_block_new(8 + 4 * (size_t)nc, nc);
        memcpy(b->data, a->data, 4 * (size_t)a->len);
        b->len = a->len;
        if ((char *)a != tern_base) tern_block_free(a);
        a = b;
    }
    a->data[a->len++] = tern_enc(s);
    return a;
}
static StrArr_t *str_split(const Str_t *s, const Str_t *sep) {
    StrArr_t *out = (StrArr_t *)tern_base;
    if (sep->len == 0) {
        for (uint32_t i = 0; i < s->len; i++) out = strarr_push(out, tern_chars[(unsigned char)s->data[i]]);
        return out;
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
static Str_t *str_join(const Str_t *sep, const StrArr_t *xs) {
    if (xs->len == 1) { Str_t *r = (Str_t *)tern_dec(xs->data[0]); rt_s(r); return r; }
    int64_t n = xs->len ? (int64_t)sep->len * (xs->len - 1) : 0;
    for (uint32_t i = 0; i < xs->len; i++) n += ((Str_t *)tern_dec(xs->data[i]))->len;
    if (n == 0) return TERN_EMPTY_STR;
    if (TERN_UNLIKELY(n > (int64_t)UINT32_MAX)) tern_panic(0, "string too long (over 4GB)");
    Str_t *out = str_new(n);          // one allocation of exactly the result's size
    for (uint32_t i = 0; i < xs->len; i++) {
        if (i) str_append(&out, sep);
        str_append(&out, (Str_t *)tern_dec(xs->data[i]));
    }
    return out;
}
