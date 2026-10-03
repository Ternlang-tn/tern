// Tern runtime: import toml. TOML 1.0 (https://toml.io/en/v1.0.0) parsed in one pass into a
// tree in an arena (tables keep their keys in order, with a hash index once they grow), then
// written out as JSON text, which library/std/toml turns into a json.Value or a struct with
// the json machinery. And back: JSON text (from json.encode) written as TOML.
//
// toml._json(text, tagged): the JSON, or "\x01" + the error ("line 3: ..."). tagged writes
// values as toml-test wants them ({"type": "integer", "value": "1"}).
// toml._from_json(text): TOML for a JSON object, or "\x01" + the error.

#include <stddef.h>
#if !defined(__wasm__)
#include <sys/mman.h>
#endif

enum { TT_STR = 1, TT_INT, TT_FLOAT, TT_BOOL, TT_ODT, TT_LDT, TT_LD, TT_LT, TT_ARR, TT_TAB };
enum { TF_EXPLICIT = 1, TF_DOTTED = 2, TF_INLINE = 4, TF_AOT = 8 };

typedef struct tt_node tt_node;
typedef struct { const char *k; uint32_t kn; tt_node *v; } tt_kv;
struct tt_node {
    uint8_t kind, flags;
    uint16_t _pad;
    uint32_t n;                 // table: keys; array: items; scalar: its text's length
    union { tt_kv *kv; tt_node **it; const char *s; } u;   // scalar: its JSON-ready text (a string: decoded)
    // (tables and arrays only: a scalar's node stops here, at 16 bytes)
    uint32_t cap;
    uint32_t ixcap;             // table: hash index slots (0: none yet, scan)
    uint32_t *ix;               // slot -> kv index + 1
};

typedef struct tt_chunk { struct tt_chunk *next; size_t used, cap; char data[]; } tt_chunk;
#define TT_FIRST 8192
typedef struct {
    const char *src, *p, *e;
    const char *err, *errat;
    char errbuf[160];
    tt_chunk *arena;
    tt_node *root, *cur;
    int depth;
    _Alignas(16) char first[sizeof(tt_chunk) + TT_FIRST];   // (a small document's arena: no malloc)
} tt_ctx;

// Chunks past the first are mapped and unmapped (free() keeps big blocks resident on macOS)
static void *tt_map(size_t bytes) {
#if defined(__wasm__)
    void *p = malloc(bytes);
#else
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) p = NULL;
#endif
    if (!p) tern_oom();
    return p;
}
static void tt_unmap(void *p, size_t bytes) {
#if defined(__wasm__)
    (void)bytes; free(p);
#else
    munmap(p, bytes);
#endif
}
static void *tt_alloc(tt_ctx *c, size_t n) {
    n = (n + 7) & ~(size_t)7;
    tt_chunk *k = c->arena;
    if (k->used + n > k->cap) {
        size_t cap = k->cap < (1u << 22) ? k->cap * 4 : k->cap;   // 8KB (on the stack), 32KB, 128KB ... 4MB
        if (cap < 65536) cap = 65536 - sizeof(tt_chunk);
        if (n > cap) cap = n;
        tt_chunk *m = (tt_chunk *)tt_map(sizeof(tt_chunk) + cap);
        m->next = k; m->used = 0; m->cap = cap;
        c->arena = m; k = m;
    }
    void *r = k->data + k->used;
    k->used += n;
    return r;
}
static void tt_free_all(tt_ctx *c) {
    for (tt_chunk *k = c->arena, *nx; k && k != (tt_chunk *)c->first; k = nx) { nx = k->next; tt_unmap(k, sizeof(tt_chunk) + k->cap); }
}
static void tt_init(tt_ctx *c, Str_t *text) {
    c->src = c->p = text->data;
    c->e = text->data + text->len;
    c->arena = (tt_chunk *)c->first;
    c->arena->next = NULL;
    c->arena->used = 0;
    c->arena->cap = TT_FIRST;
}

// errors: the first is kept, and every function returns as soon as c->err is set
static void tt_fail(tt_ctx *c, const char *at, const char *msg) {
    if (!c->err) { c->err = msg; c->errat = at; }
}

static inline int tt_hexval(unsigned char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if ((ch | 32) >= 'a' && (ch | 32) <= 'f') return (ch | 32) - 'a' + 10;
    return -1;
}

static tt_node *tt_new(tt_ctx *c, int kind) {
    size_t sz = kind == TT_TAB || kind == TT_ARR ? sizeof(tt_node) : offsetof(tt_node, cap);
    tt_node *n = (tt_node *)tt_alloc(c, sz);
    memset(n, 0, sz);
    n->kind = (uint8_t)kind;
    return n;
}

// ---------------------------------------------------------------- tables

static inline uint64_t tt_hash(const char *k, uint32_t n) {
    uint64_t h = 0xcbf29ce484222325ull ^ n;
    for (uint32_t i = 0; i < n; i++) h = (h ^ (unsigned char)k[i]) * 0x100000001b3ull;
    return h ^ (h >> 29);
}
static void tt_index(tt_ctx *c, tt_node *t, uint32_t cap) {
    t->ix = (uint32_t *)tt_alloc(c, cap * sizeof(uint32_t));
    memset(t->ix, 0, cap * sizeof(uint32_t));
    t->ixcap = cap;
    for (uint32_t i = 0; i < t->n; i++) {
        uint32_t s = (uint32_t)tt_hash(t->u.kv[i].k, t->u.kv[i].kn) & (cap - 1);
        while (t->ix[s]) s = (s + 1) & (cap - 1);
        t->ix[s] = i + 1;
    }
}
static tt_node *tt_get(tt_node *t, const char *k, uint32_t kn) {
    if (!t->ixcap) {
        for (uint32_t i = 0; i < t->n; i++)
            if (t->u.kv[i].kn == kn && memcmp(t->u.kv[i].k, k, kn) == 0) return t->u.kv[i].v;
        return NULL;
    }
    uint32_t s = (uint32_t)tt_hash(k, kn) & (t->ixcap - 1);
    for (; t->ix[s]; s = (s + 1) & (t->ixcap - 1)) {
        tt_kv *e = &t->u.kv[t->ix[s] - 1];
        if (e->kn == kn && memcmp(e->k, k, kn) == 0) return e->v;
    }
    return NULL;
}
static void tt_put(tt_ctx *c, tt_node *t, const char *k, uint32_t kn, tt_node *v) {
    if (t->n == t->cap) {
        uint32_t cap = t->cap ? t->cap * 2 : 4;
        tt_kv *kv = (tt_kv *)tt_alloc(c, cap * sizeof(tt_kv));
        if (t->n) memcpy(kv, t->u.kv, t->n * sizeof(tt_kv));
        t->u.kv = kv; t->cap = cap;
    }
    t->u.kv[t->n++] = (tt_kv){k, kn, v};
    if (t->ixcap) {
        if (t->n * 2 > t->ixcap) tt_index(c, t, t->ixcap * 2);
        else {
            uint32_t s = (uint32_t)tt_hash(k, kn) & (t->ixcap - 1);
            while (t->ix[s]) s = (s + 1) & (t->ixcap - 1);
            t->ix[s] = t->n;
        }
    } else if (t->n > 8) tt_index(c, t, 32);
}
static void tt_push(tt_ctx *c, tt_node *a, tt_node *v) {
    if (a->n == a->cap) {
        uint32_t cap = a->cap ? a->cap * 2 : 4;
        tt_node **it = (tt_node **)tt_alloc(c, cap * sizeof(tt_node *));
        if (a->n) memcpy(it, a->u.it, a->n * sizeof(tt_node *));
        a->u.it = it; a->cap = cap;
    }
    a->u.it[a->n++] = v;
}

// 1: a bare key's byte; 2: a byte a basic string takes as it is; 4: the same for a literal one
static const uint8_t tt_cls[256] = {
#define TT_R4(x) x, x, x, x
#define TT_R16(x) TT_R4(x), TT_R4(x), TT_R4(x), TT_R4(x)
    TT_R16(0),                                          // 0x00-0x0f (tab below)
    TT_R16(0),                                          // 0x10-0x1f
    6, 6, 4, 6, 6, 6, 6, 2, 6, 6, 6, 6, 6, 7, 6, 6,     // space ! " # $ % & ' ( ) * + , - . /
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 6, 6, 6, 6, 6, 6,     // 0-9 : ; < = > ?
    6, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,     // @ A-O
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 6, 4, 6, 6, 7,     // P-Z [ \ ] ^ _
    6, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,     // ` a-o
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 6, 6, 6, 6, 0,     // p-z { | } ~ DEL
    TT_R16(6), TT_R16(6), TT_R16(6), TT_R16(6), TT_R16(6), TT_R16(6), TT_R16(6), TT_R16(6),
};
static inline bool tt_bare(unsigned char ch) { return tt_cls[ch] & 1; }
// Does any of these 8 bytes need a look: a control byte or DEL, a quote q, or a backslash?
static inline bool tt_odd8(uint64_t x, char q) {
    const uint64_t ones = 0x0101010101010101ull, high = 0x8080808080808080ull;
    uint64_t a = x ^ (ones * (uint8_t)q), b = x ^ (ones * '\\'), d = x ^ (ones * 0x7f);
    return (((x - ones * 0x20) & ~x) | ((a - ones) & ~a) | ((b - ones) & ~b) | ((d - ones) & ~d)) & high;
}

// ---------------------------------------------------------------- text

// TOML text must be UTF-8 (no overlong forms, surrogates or code points past U+10FFFF)
static const char *tt_bad_utf8(const unsigned char *p, const unsigned char *e) {
    while (p < e) {
        if (e - p >= 8) {
            uint64_t x; memcpy(&x, p, 8);
            if (!(x & 0x8080808080808080ull)) { p += 8; continue; }
        }
        if (*p < 0x80) { p++; continue; }
        unsigned char b = *p;
        int n = b >= 0xf0 ? 3 : b >= 0xe0 ? 2 : b >= 0xc2 ? 1 : -1;
        if (n < 0 || b > 0xf4 || e - p <= n) return (const char *)p;
        uint32_t cp = b & (0x3f >> n);
        for (int i = 1; i <= n; i++) {
            if ((p[i] & 0xc0) != 0x80) return (const char *)p;
            cp = cp << 6 | (p[i] & 0x3f);
        }
        if ((n == 2 && cp < 0x800) || (n == 3 && (cp < 0x10000 || cp > 0x10ffff)) || (cp >= 0xd800 && cp <= 0xdfff))
            return (const char *)p;
        p += n + 1;
    }
    return NULL;
}

static inline void tt_ws(tt_ctx *c) { while (c->p < c->e && (*c->p == ' ' || *c->p == '\t')) c->p++; }

// a comment: "#" to the end of the line, with no control characters but tab
static void tt_comment(tt_ctx *c) {
    if (c->p < c->e && *c->p == '#') {
        for (c->p++; c->p < c->e && *c->p != '\n'; c->p++) {
            unsigned char ch = (unsigned char)*c->p;
            if ((ch < 0x20 && ch != '\t' && !(ch == '\r' && c->p + 1 < c->e && c->p[1] == '\n')) || ch == 0x7f)
                { tt_fail(c, c->p, "control character in a comment"); return; }
        }
    }
}
// the end of a line (or of the text); false if something else is there
static bool tt_eol(tt_ctx *c) {
    if (c->p >= c->e) return true;
    if (*c->p == '\n') { c->p++; return true; }
    if (*c->p == '\r' && c->p + 1 < c->e && c->p[1] == '\n') { c->p += 2; return true; }
    return false;
}
// blank lines and comments inside an array
static void tt_ws_nl(tt_ctx *c) {
    for (;;) {
        tt_ws(c);
        tt_comment(c);
        if (c->err) return;
        if (c->p < c->e && (*c->p == '\n' || *c->p == '\r')) {
            if (!tt_eol(c)) { tt_fail(c, c->p, "a carriage return must be followed by a newline"); return; }
            continue;
        }
        return;
    }
}

static char *tt_utf8(char *w, uint32_t cp) {
    if (cp < 0x80) *w++ = (char)cp;
    else if (cp < 0x800) { *w++ = (char)(0xc0 | cp >> 6); *w++ = (char)(0x80 | (cp & 0x3f)); }
    else if (cp < 0x10000) { *w++ = (char)(0xe0 | cp >> 12); *w++ = (char)(0x80 | ((cp >> 6) & 0x3f)); *w++ = (char)(0x80 | (cp & 0x3f)); }
    else { *w++ = (char)(0xf0 | cp >> 18); *w++ = (char)(0x80 | ((cp >> 12) & 0x3f)); *w++ = (char)(0x80 | ((cp >> 6) & 0x3f)); *w++ = (char)(0x80 | (cp & 0x3f)); }
    return w;
}

// A string at c->p (its opening quote), decoded into *s, *sn. Basic strings ("...", """...""")
// take escapes; literal ones ('...', '''...''') don't. Multi-line ones can't be keys.
static void tt_string(tt_ctx *c, const char **s, uint32_t *sn, bool key) {
    const char *p = c->p, *e = c->e;
    char q = *p;
    bool multi = e - p >= 3 && p[1] == q && p[2] == q;
    if (multi && key) { tt_fail(c, p, "a multi-line string can't be a key"); return; }
    p += multi ? 3 : 1;
    if (multi) {                                    // a newline right after the quotes isn't part of it
        if (p < e && *p == '\n') p++;
        else if (e - p >= 2 && p[0] == '\r' && p[1] == '\n') p += 2;
    }
    const char *start = p;
    char *buf = NULL, *w = NULL;                    // only once an escape or folded line needs it
    const uint8_t plain = q == '"' ? 2 : 4;
    for (;;) {
        if (!w) {
            for (uint64_t x; e - p >= 8 && (memcpy(&x, p, 8), !tt_odd8(x, q)); p += 8) {}
            while (p < e && (tt_cls[(unsigned char)*p] & plain)) p++;
        } else {
            for (uint64_t x; e - p >= 8 && (memcpy(&x, p, 8), !tt_odd8(x, q)); p += 8, w += 8) memcpy(w, &x, 8);
            while (p < e && (tt_cls[(unsigned char)*p] & plain)) *w++ = *p++;
        }
        if (p >= e) { tt_fail(c, c->p, multi ? "unterminated multi-line string" : "unterminated string"); return; }
        unsigned char ch = (unsigned char)*p;
        if (ch == (unsigned char)q) {
            if (!multi) { break; }
            if (e - p >= 3 && p[1] == q && p[2] == q) {
                // up to two more quotes belong to the string
                int extra = 0;
                while (extra < 3 && p + 3 + extra < e && p[3 + extra] == q) extra++;
                if (extra > 2) { tt_fail(c, p, "too many quotes at the end of a multi-line string"); return; }
                if (w) { for (int i = 0; i < extra; i++) *w++ = q; }
                p += extra;
                break;
            }
            if (w) *w++ = (char)ch;
            p++;
            continue;
        }
        if (ch == '\\' && q == '"') {
            if (!w) {
                buf = (char *)tt_alloc(c, (size_t)(e - start) + 4);
                memcpy(buf, start, (size_t)(p - start));
                w = buf + (p - start);
            }
            p++;
            if (p >= e) { tt_fail(c, p, "unterminated string"); return; }
            char x = *p++;
            switch (x) {
            case 'b': *w++ = '\b'; break;
            case 't': *w++ = '\t'; break;
            case 'n': *w++ = '\n'; break;
            case 'f': *w++ = '\f'; break;
            case 'r': *w++ = '\r'; break;
            case '"': *w++ = '"'; break;
            case '\\': *w++ = '\\'; break;
            case 'u': case 'U': {
                int nd = x == 'u' ? 4 : 8;
                if (e - p < nd) { tt_fail(c, p - 2, "bad \\u escape"); return; }
                uint32_t cp = 0;
                for (int i = 0; i < nd; i++) {
                    int h = tt_hexval((unsigned char)p[i]);
                    if (h < 0) { tt_fail(c, p - 2, "bad \\u escape"); return; }
                    cp = cp << 4 | (uint32_t)h;
                }
                if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) { tt_fail(c, p - 2, "\\u escape isn't a Unicode scalar value"); return; }
                p += nd;
                w = tt_utf8(w, cp);
                break;
            }
            default:
                if (multi && (x == ' ' || x == '\t' || x == '\n' || x == '\r')) {
                    // a line ending backslash: the newline and the whitespace after it go
                    const char *b = p - 1;
                    while (b < e && (*b == ' ' || *b == '\t')) b++;
                    if (b < e && *b == '\r' && b + 1 < e && b[1] == '\n') b++;
                    if (b >= e || *b != '\n') { tt_fail(c, p - 2, "a \\ before spaces must end the line"); return; }
                    while (b < e && (*b == ' ' || *b == '\t' || *b == '\n' || (*b == '\r' && b + 1 < e && b[1] == '\n'))) b++;
                    p = b;
                } else { tt_fail(c, p - 2, "unknown escape"); return; }
            }
            continue;
        }
        if (ch == '\n' || ch == '\r') {
            if (!multi) { tt_fail(c, p, "newline in a single-line string"); return; }
            if (ch == '\r' && !(p + 1 < e && p[1] == '\n')) { tt_fail(c, p, "a carriage return must be followed by a newline"); return; }
        } else if ((ch < 0x20 && ch != '\t') || ch == 0x7f) { tt_fail(c, p, "control character in a string"); return; }
        if (w) *w++ = (char)ch;
        p++;
    }
    if (w) { *s = buf; *sn = (uint32_t)(w - buf); }
    else { *s = start; *sn = (uint32_t)(p - start); }
    c->p = p + (multi ? 3 : 1);
}

// ---------------------------------------------------------------- keys

#define TT_MAXKEYS 128
typedef struct { const char *k[TT_MAXKEYS]; uint32_t kn[TT_MAXKEYS]; int n; const char *at; } tt_keys;

static void tt_key(tt_ctx *c, tt_keys *ks) {
    ks->n = 0;
    ks->at = c->p;
    for (;;) {
        if (ks->n == TT_MAXKEYS) { tt_fail(c, c->p, "key has too many parts"); return; }
        if (c->p < c->e && (*c->p == '"' || *c->p == '\'')) {
            tt_string(c, &ks->k[ks->n], &ks->kn[ks->n], true);
            if (c->err) return;
        } else {
            const char *s = c->p;
            while (c->p < c->e && tt_bare((unsigned char)*c->p)) c->p++;
            if (c->p == s) { tt_fail(c, s, "expected a key"); return; }
            ks->k[ks->n] = s; ks->kn[ks->n] = (uint32_t)(c->p - s);
        }
        ks->n++;
        tt_ws(c);
        if (c->p < c->e && *c->p == '.') { c->p++; tt_ws(c); continue; }
        return;
    }
}

// ---------------------------------------------------------------- values

static void tt_value(tt_ctx *c, tt_node **out);

static inline bool tt_digit(char ch) { return ch >= '0' && ch <= '9'; }
static int tt_num2(tt_ctx *c, const char *p) {
    if (!tt_digit(p[0]) || !tt_digit(p[1])) { tt_fail(c, p, "bad date or time"); return 0; }
    return (p[0] - '0') * 10 + (p[1] - '0');
}
// HH:MM:SS(.frac)? at p; returns its end
static const char *tt_time(tt_ctx *c, const char *p) {
    if (c->e - p < 8 || p[2] != ':' || p[5] != ':') { tt_fail(c, p, "bad time (HH:MM:SS)"); return c->e; }
    int h = tt_num2(c, p), m = tt_num2(c, p + 3), s = tt_num2(c, p + 6);
    if (c->err) return c->e;
    if (h > 23 || m > 59 || s > 60) { tt_fail(c, p, "time out of range"); return c->e; }
    p += 8;
    if (p < c->e && *p == '.') {
        p++;
        if (p >= c->e || !tt_digit(*p)) { tt_fail(c, p, "bad fraction of a second"); return c->e; }
        while (p < c->e && tt_digit(*p)) p++;
    }
    return p;
}
static bool tt_leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

// a date, a time, or a date and time (with an offset or without), at c->p
static void tt_datetime(tt_ctx *c, tt_node *v) {
    const char *p = c->p, *s = p;
    char *buf;
    if (c->e - p >= 3 && p[2] == ':') {
        p = tt_time(c, p);
        if (c->err) return;
        v->kind = TT_LT;
        v->u.s = s; v->n = (uint32_t)(p - s);
        c->p = p;
        return;
    }
    if (c->e - p < 10 || p[4] != '-' || p[7] != '-') { tt_fail(c, p, "bad date (YYYY-MM-DD)"); return; }
    for (int i = 0; i < 4; i++) if (!tt_digit(p[i])) { tt_fail(c, p, "bad date (YYYY-MM-DD)"); return; }
    int y = (p[0] - '0') * 1000 + (p[1] - '0') * 100 + (p[2] - '0') * 10 + (p[3] - '0');
    int mo = tt_num2(c, p + 5), d = tt_num2(c, p + 8);
    if (c->err) return;
    static const int mdays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (mo < 1 || mo > 12 || d < 1 || d > mdays[mo - 1] + (mo == 2 && tt_leap(y))) { tt_fail(c, p, "date out of range"); return; }
    p += 10;
    bool sep = p < c->e && (*p == 'T' || *p == 't' || (*p == ' ' && p + 1 < c->e && tt_digit(p[1])));
    if (!sep) {
        v->kind = TT_LD;
        v->u.s = s; v->n = 10;
        c->p = p;
        return;
    }
    p = tt_time(c, p + 1);
    if (c->err) return;
    v->kind = TT_LDT;
    if (p < c->e && (*p == 'Z' || *p == 'z')) { p++; v->kind = TT_ODT; }
    else if (p < c->e && (*p == '+' || *p == '-')) {
        if (c->e - p < 6 || p[3] != ':') { tt_fail(c, p, "bad offset (+HH:MM)"); return; }
        int oh = tt_num2(c, p + 1), om = tt_num2(c, p + 4);
        if (c->err) return;
        if (oh > 23 || om > 59) { tt_fail(c, p, "offset out of range"); return; }
        p += 6;
        v->kind = TT_ODT;
    }
    // written as RFC 3339: "T" and "Z" in upper case
    uint32_t n = (uint32_t)(p - s);
    buf = (char *)tt_alloc(c, n);
    memcpy(buf, s, n);
    buf[10] = 'T';
    if (buf[n - 1] == 'z') buf[n - 1] = 'Z';
    v->u.s = buf; v->n = n;
    c->p = p;
}

// digits of a base with "_" only between digits; returns the end
static const char *tt_digits(tt_ctx *c, const char *p, int base, bool *any) {
    const char *s = p;
    *any = false;
    for (; p < c->e; p++) {
        char ch = *p;
        int d = tt_hexval((unsigned char)ch);
        if (d >= 0 && d < base && (base == 16 || tt_digit(ch))) { *any = true; continue; }
        if (ch == '_') {
            if (p == s || !(p[-1] != '_') || p + 1 >= c->e || tt_hexval((unsigned char)p[1]) < 0 || tt_hexval((unsigned char)p[1]) >= base || (base != 16 && !tt_digit(p[1])))
                { tt_fail(c, p, "\"_\" must be between digits"); return c->e; }
            continue;
        }
        break;
    }
    return p;
}

static void tt_number(tt_ctx *c, tt_node *v) {
    const char *p = c->p, *s = p, *e = c->e;
    bool neg = false, sign = false, any;
    if (*p == '+' || *p == '-') { neg = *p == '-'; sign = true; p++; }
    if (e - p >= 3 && (memcmp(p, "inf", 3) == 0 || memcmp(p, "nan", 3) == 0)) {
        v->kind = TT_FLOAT;
        v->u.s = p[0] == 'n' ? "nan" : neg ? "-inf" : "inf";
        v->n = (uint32_t)strlen(v->u.s);
        c->p = p + 3;
        return;
    }
    if (!sign && e - p >= 2 && p[0] == '0' && (p[1] == 'x' || p[1] == 'o' || p[1] == 'b')) {
        int base = p[1] == 'x' ? 16 : p[1] == 'o' ? 8 : 2;
        const char *d0 = p + 2, *d1 = tt_digits(c, d0, base, &any);
        if (c->err) return;
        if (!any || *d0 == '_') { tt_fail(c, s, "expected digits after 0x, 0o or 0b"); return; }
        uint64_t x = 0;
        for (const char *q = d0; q < d1; q++) {
            if (*q == '_') continue;
            uint64_t dv = (uint64_t)tt_hexval((unsigned char)*q);
            if (x > (UINT64_C(0x7fffffffffffffff) - dv) / (uint64_t)base) { tt_fail(c, s, "integer too big for 64 bits"); return; }
            x = x * (uint64_t)base + dv;
        }
        char *buf = (char *)tt_alloc(c, 24);
        v->kind = TT_INT; v->u.s = buf; v->n = (uint32_t)snprintf(buf, 24, "%llu", (unsigned long long)x);
        c->p = d1;
        return;
    }
    if (p >= e || !tt_digit(*p)) { tt_fail(c, s, "expected a value"); return; }
    const char *i0 = p, *i1 = tt_digits(c, p, 10, &any);
    if (c->err) return;
    if (*i0 == '0' && i1 - i0 > 1) { tt_fail(c, s, "leading zeros aren't allowed"); return; }
    p = i1;
    bool flt = false;
    if (p < e && *p == '.') {
        flt = true;
        const char *f0 = p + 1;
        if (f0 >= e || !tt_digit(*f0)) { tt_fail(c, p, "expected digits after \".\""); return; }
        p = tt_digits(c, f0, 10, &any);
        if (c->err) return;
    }
    if (p < e && (*p == 'e' || *p == 'E')) {
        flt = true;
        p++;
        if (p < e && (*p == '+' || *p == '-')) p++;
        if (p >= e || !tt_digit(*p)) { tt_fail(c, p, "expected digits in the exponent"); return; }
        p = tt_digits(c, p, 10, &any);
        if (c->err) return;
    }
    // the text without "_" and a leading "+"
    uint32_t n = (uint32_t)(p - s);
    char *buf = (char *)tt_alloc(c, n + 1);
    char *w = buf;
    for (const char *q = sign && !neg ? s + 1 : s; q < p; q++) if (*q != '_') *w++ = *q;
    v->u.s = buf; v->n = (uint32_t)(w - buf);
    if (flt) { v->kind = TT_FLOAT; c->p = p; return; }
    // an integer must fit in 64 bits
    uint64_t x = 0;
    for (const char *q = i0; q < i1; q++) {
        if (*q == '_') continue;
        if (x > (UINT64_C(0x8000000000000000) - (uint64_t)(*q - '0')) / 10) { tt_fail(c, s, "integer too big for 64 bits"); return; }
        x = x * 10 + (uint64_t)(*q - '0');
    }
    if (!neg && x > UINT64_C(0x7fffffffffffffff)) { tt_fail(c, s, "integer too big for 64 bits"); return; }
    if (x == 0) { v->u.s = "0"; v->n = 1; }       // "-0" and "+0" are 0
    v->kind = TT_INT;
    c->p = p;
}

static void tt_freeze(tt_node *t) {
    t->flags |= TF_INLINE;
    for (uint32_t i = 0; i < t->n; i++)
        if (t->u.kv[i].v->kind == TT_TAB) tt_freeze(t->u.kv[i].v);
}

static void tt_keyval(tt_ctx *c, tt_node *t);

static void tt_value(tt_ctx *c, tt_node **out) {
    const char *p = c->p, *e = c->e;
    if (p >= e) { tt_fail(c, p, "expected a value"); return; }
    if (++c->depth > 1000) { tt_fail(c, p, "nested too deeply"); return; }
    tt_node *v;
    char ch = *p;
    if (ch == '"' || ch == '\'') {
        v = tt_new(c, TT_STR);
        tt_string(c, &v->u.s, &v->n, false);
        if (c->err) return;
    } else if (ch == 't' && e - p >= 4 && memcmp(p, "true", 4) == 0) {
        v = tt_new(c, TT_BOOL); v->u.s = "true"; v->n = 4; c->p += 4;
    } else if (ch == 'f' && e - p >= 5 && memcmp(p, "false", 5) == 0) {
        v = tt_new(c, TT_BOOL); v->u.s = "false"; v->n = 5; c->p += 5;
    } else if (ch == '[') {
        v = tt_new(c, TT_ARR);
        c->p++;
        for (;;) {
            tt_ws_nl(c);
            if (c->err) return;
            if (c->p < e && *c->p == ']') { c->p++; break; }
            tt_node *x;
            tt_value(c, &x);
            if (c->err) return;
            tt_push(c, v, x);
            tt_ws_nl(c);
            if (c->err) return;
            if (c->p < e && *c->p == ',') { c->p++; continue; }
            if (c->p < e && *c->p == ']') { c->p++; break; }
            { tt_fail(c, c->p, "expected \",\" or \"]\" in an array"); return; }
        }
    } else if (ch == '{') {
        v = tt_new(c, TT_TAB);
        c->p++;
        tt_ws(c);
        if (c->p < e && *c->p == '}') c->p++;
        else for (;;) {
            if (c->p < e && (*c->p == '\n' || *c->p == '\r')) { tt_fail(c, c->p, "an inline table must be on one line"); return; }
            tt_keyval(c, v);
            if (c->err) return;
            tt_ws(c);
            if (c->p < e && *c->p == ',') {
                c->p++;
                tt_ws(c);
                if (c->p < e && *c->p == '}') { tt_fail(c, c->p, "no \",\" after an inline table's last pair"); return; }
                continue;
            }
            if (c->p < e && *c->p == '}') { c->p++; break; }
            { tt_fail(c, c->p, "expected \",\" or \"}\" in an inline table (all on one line)"); return; }
        }
        tt_freeze(v);
    } else if (tt_digit(ch) || ch == '+' || ch == '-' || ch == 'i' || ch == 'n') {
        v = tt_new(c, TT_INT);
        // a date (YYYY-) or a time (HH:)
        if (e - p >= 5 && tt_digit(p[0]) && tt_digit(p[1]) && ((tt_digit(p[2]) && tt_digit(p[3]) && p[4] == '-') || p[2] == ':'))
            tt_datetime(c, v);
        else tt_number(c, v);
        if (c->err) return;
    } else {
        { tt_fail(c, p, "expected a value"); return; }
    }
    c->depth--;
    *out = v;
}

// key = value into table t (dotted keys make tables on the way)
static void tt_keyval(tt_ctx *c, tt_node *t) {
    tt_keys ks;
    tt_key(c, &ks);
    if (c->err) return;
    if (c->p >= c->e || *c->p != '=') { tt_fail(c, c->p, "expected \"=\" after a key"); return; }
    c->p++;
    tt_ws(c);
    for (int i = 0; i < ks.n - 1; i++) {
        tt_node *x = tt_get(t, ks.k[i], ks.kn[i]);
        if (!x) {
            x = tt_new(c, TT_TAB);
            x->flags = TF_DOTTED;
            tt_put(c, t, ks.k[i], ks.kn[i], x);
        } else if (x->kind != TT_TAB || (x->flags & (TF_INLINE | TF_EXPLICIT))) {
            { tt_fail(c, ks.at, x->kind != TT_TAB ? "key already has a value that isn't a table" : (x->flags & TF_INLINE) ? "an inline table can't be added to" : "a [table] can't be added to with dotted keys"); return; }
        }
        t = x;
    }
    if (tt_get(t, ks.k[ks.n - 1], ks.kn[ks.n - 1])) { tt_fail(c, ks.at, "key defined twice"); return; }
    tt_node *v;
    tt_value(c, &v);
    if (c->err) return;
    tt_put(c, t, ks.k[ks.n - 1], ks.kn[ks.n - 1], v);
}

// [a.b.c] and [[a.b.c]]
static void tt_header(tt_ctx *c) {
    bool aot = c->e - c->p >= 2 && c->p[1] == '[';
    c->p += aot ? 2 : 1;
    tt_ws(c);
    tt_keys ks;
    tt_key(c, &ks);
    if (c->err) return;
    if (aot) {
        if (c->e - c->p < 2 || c->p[0] != ']' || c->p[1] != ']') { tt_fail(c, c->p, "expected \"]]\""); return; }
        c->p += 2;
    } else {
        if (c->p >= c->e || *c->p != ']') { tt_fail(c, c->p, "expected \"]\""); return; }
        c->p++;
    }
    tt_node *t = c->root;
    for (int i = 0; i < ks.n - 1; i++) {
        tt_node *x = tt_get(t, ks.k[i], ks.kn[i]);
        if (!x) {
            x = tt_new(c, TT_TAB);
            tt_put(c, t, ks.k[i], ks.kn[i], x);
        } else if (x->kind == TT_ARR && (x->flags & TF_AOT)) {
            x = x->u.it[x->n - 1];
        } else if (x->kind != TT_TAB || (x->flags & TF_INLINE)) {
            { tt_fail(c, ks.at, "key already has a value that isn't a table"); return; }
        }
        t = x;
    }
    const char *k = ks.k[ks.n - 1];
    uint32_t kn = ks.kn[ks.n - 1];
    tt_node *x = tt_get(t, k, kn);
    if (aot) {
        if (!x) {
            x = tt_new(c, TT_ARR);
            x->flags = TF_AOT;
            tt_put(c, t, k, kn, x);
        } else if (x->kind != TT_ARR || !(x->flags & TF_AOT)) {
            { tt_fail(c, ks.at, "key already has a value that isn't an array of tables"); return; }
        }
        tt_node *n = tt_new(c, TT_TAB);
        n->flags = TF_EXPLICIT;
        tt_push(c, x, n);
        c->cur = n;
        return;
    }
    if (!x) {
        x = tt_new(c, TT_TAB);
        tt_put(c, t, k, kn, x);
    } else if (x->kind != TT_TAB || (x->flags & (TF_EXPLICIT | TF_DOTTED | TF_INLINE))) {
        { tt_fail(c, ks.at, x->kind != TT_TAB ? "key already has a value that isn't a table" : (x->flags & TF_DOTTED) ? "table already made by dotted keys" : (x->flags & TF_INLINE) ? "an inline table can't be added to" : "table defined twice"); return; }
    }
    x->flags |= TF_EXPLICIT;
    c->cur = x;
}

static void tt_document(tt_ctx *c) {
    while (c->p < c->e) {
        tt_ws(c);
        if (c->p >= c->e) break;
        char ch = *c->p;
        if (ch == '[') tt_header(c);
        else if (ch != '#' && ch != '\n' && ch != '\r') tt_keyval(c, c->cur);
        if (c->err) return;
        tt_ws(c);
        tt_comment(c);
        if (c->err) return;
        if (!tt_eol(c)) { tt_fail(c, c->p, "expected the end of the line"); return; }
    }
}

// ---------------------------------------------------------------- JSON out

// Output is written twice: once counting (d NULL), then into a string of exactly that size.
typedef struct { char *d; size_t n, cap; } tt_buf;
static void tt_grow(tt_buf *b, size_t more) {     // (only buffers of our own grow: the path)
    if (b->n + more <= b->cap) return;
    size_t cap = b->cap ? b->cap * 2 : 256;
    while (cap < b->n + more) cap *= 2;
    char *d = (char *)realloc(b->d, cap);
    if (!d) tern_oom();
    b->d = d; b->cap = cap;
}
static inline void tt_out(tt_buf *b, const char *s, size_t n) { if (b->cap) tt_grow(b, n); if (b->d) memcpy(b->d + b->n, s, n); b->n += n; }
static inline void tt_ch(tt_buf *b, char ch) { if (b->cap) tt_grow(b, 1); if (b->d) b->d[b->n] = ch; b->n++; }
static void tt_jstr(tt_buf *b, const char *s, uint32_t n) {
    static const char hex[] = "0123456789abcdef";
    char *w = b->d ? b->d + b->n : NULL;            // (NULL: counting)
    size_t k = 2;
    if (w) *w++ = '"';
    uint32_t i = 0;
    for (;;) {
        // clean runs 8 bytes at a time
        uint32_t i0 = i;
        for (uint64_t x; i + 8 <= n && (memcpy(&x, s + i, 8), !tt_odd8(x, '"')); i += 8) if (w) { memcpy(w, &x, 8); w += 8; }
        while (i < n) {
            unsigned char ch = (unsigned char)s[i];
            if (ch < 0x20 || ch == '"' || ch == '\\') break;
            if (w) *w++ = (char)ch;
            i++;
        }
        k += i - i0;
        if (i >= n) break;
        unsigned char ch = (unsigned char)s[i++];
        int m = ch == '"' || ch == '\\' || ch == '\n' || ch == '\t' || ch == '\r' || ch == '\b' || ch == '\f' ? 2 : 6;
        k += (size_t)m;
        if (!w) continue;
        *w++ = '\\';
        switch (ch) {
        case '"': *w++ = '"'; break;
        case '\\': *w++ = '\\'; break;
        case '\n': *w++ = 'n'; break;
        case '\t': *w++ = 't'; break;
        case '\r': *w++ = 'r'; break;
        case '\b': *w++ = 'b'; break;
        case '\f': *w++ = 'f'; break;
        default: *w++ = 'u'; *w++ = '0'; *w++ = '0'; *w++ = hex[ch >> 4]; *w++ = hex[ch & 15];
        }
    }
    if (w) *w++ = '"';
    b->n += k;
}
static void tt_emit(tt_buf *b, const tt_node *v, bool tagged) {
    switch (v->kind) {
    case TT_TAB:
        tt_ch(b, '{');
        for (uint32_t i = 0; i < v->n; i++) {
            if (i) tt_ch(b, ',');
            tt_jstr(b, v->u.kv[i].k, v->u.kv[i].kn);
            tt_ch(b, ':');
            tt_emit(b, v->u.kv[i].v, tagged);
        }
        tt_ch(b, '}');
        return;
    case TT_ARR:
        tt_ch(b, '[');
        for (uint32_t i = 0; i < v->n; i++) {
            if (i) tt_ch(b, ',');
            tt_emit(b, v->u.it[i], tagged);
        }
        tt_ch(b, ']');
        return;
    default: break;
    }
    if (tagged) {
        static const char *const types[] = {"", "string", "integer", "float", "bool", "datetime", "datetime-local", "date-local", "time-local"};
        tt_out(b, "{\"type\":\"", 9);
        tt_out(b, types[v->kind], strlen(types[v->kind]));
        tt_out(b, "\",\"value\":", 10);
        tt_jstr(b, v->u.s, v->n);
        tt_ch(b, '}');
        return;
    }
    switch (v->kind) {
    case TT_INT: case TT_BOOL: tt_out(b, v->u.s, v->n); return;
    case TT_FLOAT:
        // JSON has no inf or nan: inf as a number too big for a double, nan as null
        if (v->u.s[0] == 'n') tt_out(b, "null", 4);
        else if (v->u.s[0] == 'i') tt_out(b, "1e999", 5);
        else if (v->u.s[0] == '-' && v->u.s[1] == 'i') tt_out(b, "-1e999", 6);
        else tt_out(b, v->u.s, v->n);
        return;
    default: tt_jstr(b, v->u.s, v->n);
    }
}

static Str_t *tt_error(const char *src, const char *at, const char *msg) {
    int line = 1;
    for (const char *q = src; q < at; q++) line += *q == '\n';
    char buf[256];
    int n = snprintf(buf + 1, sizeof buf - 1, "line %d: %s", line, msg);
    buf[0] = 1;
    Str_t *o = str_new(n + 1);
    memcpy(o->data, buf, (size_t)n + 1);
    o->len = (uint32_t)n + 1;
    return o;
}

static Str_t *tern_toml_json(Str_t *text, bool tagged) {
    tt_ctx cx;
    memset(&cx, 0, offsetof(tt_ctx, first));
    tt_ctx *c = &cx;
    tt_init(c, text);
    const char *bad = tt_bad_utf8((const unsigned char *)c->src, (const unsigned char *)c->e);
    if (bad) return tt_error(c->src, bad, "not valid UTF-8");
    if (c->e - c->p >= 3 && memcmp(c->p, "\xef\xbb\xbf", 3) == 0) c->p += 3;   // a byte order mark
    c->root = c->cur = tt_new(c, TT_TAB);
    c->root->flags = TF_EXPLICIT;
    tt_document(c);
    if (c->err) {
        Str_t *r = tt_error(c->src, c->errat, c->err);
        tt_free_all(c);
        return r;
    }
    tt_buf b = {0};
    tt_emit(&b, c->root, tagged);                   // the length
    Str_t *o = str_new((int64_t)b.n);
    b.d = o->data; b.n = 0;
    tt_emit(&b, c->root, tagged);
    o->len = (uint32_t)b.n;
    tt_free_all(c);
    return o;
}

// ---------------------------------------------------------------- JSON in, TOML out

// JSON text (as json.encode and json.dump write it) straight to TOML, with no tree: a table's
// plain keys first, then, in a second walk over its members, its tables and arrays of tables
// under [headers]. null is left out (TOML has none). One pass first finds where each "{" and
// "[" closes, so skipping a value is a lookup, not a scan.
typedef struct {
    const char *s, *e;
    uint32_t *open, *close;          // the offsets of every "{" / "[" in order, and of its match
    uint8_t *aot;                    // per bracket: 0 not known yet, 1 an array of tables, 2 not
    uint32_t n;
    char *out; size_t on, ocap;      // the TOML, in mapped memory that grows
    char *path; size_t pn, pcap;
    const char **later; size_t ln, lcap;   // a table's members that go under headers: key, value pairs
} tj_ctx;

static void tj_grow_(tj_ctx *j, size_t more) {
    size_t cap = j->ocap ? j->ocap * 2 : 65536;
    while (cap < j->on + more) cap *= 2;
    char *d = (char *)tt_map(cap);
    if (j->on) memcpy(d, j->out, j->on);
    if (j->out) tt_unmap(j->out, j->ocap);
    j->out = d; j->ocap = cap;
}
static inline void tj_out(tj_ctx *j, const char *p, size_t n) {
    if (TERN_UNLIKELY(j->on + n + 16 > j->ocap)) tj_grow_(j, n + 16);
    char *w = j->out + j->on;
    if (n <= 16) {                                  // (the short pieces TOML is made of: no call)
        if (n >= 8) { uint64_t a, b; memcpy(&a, p, 8); memcpy(&b, p + n - 8, 8); memcpy(w, &a, 8); memcpy(w + n - 8, &b, 8); }
        else if (n >= 4) { uint32_t a, b; memcpy(&a, p, 4); memcpy(&b, p + n - 4, 4); memcpy(w, &a, 4); memcpy(w + n - 4, &b, 4); }
        else if (n) { w[0] = p[0]; w[n / 2] = p[n / 2]; w[n - 1] = p[n - 1]; }
    } else memcpy(w, p, n);
    j->on += n;
}
static inline void tj_ch(tj_ctx *j, char ch) {
    if (TERN_UNLIKELY(j->on + 16 > j->ocap)) tj_grow_(j, 16);
    j->out[j->on++] = ch;
}
static void tj_pout(tj_ctx *j, const char *p, size_t n) {
    if (j->pn + n > j->pcap) {
        while (j->pn + n > j->pcap) j->pcap = j->pcap ? j->pcap * 2 : 256;
        j->path = (char *)realloc(j->path, j->pcap);
        if (!j->path) tern_oom();
    }
    memcpy(j->path + j->pn, p, n);
    j->pn += n;
}

static inline const char *tj_ws(const char *p, const char *e) {
    while (p < e && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++;
    return p;
}
// past a string's closing quote (p at its opening one), 8 bytes at a time
static const char *tj_strend(const char *p, const char *e) {
    const uint64_t ones = 0x0101010101010101ull, high = 0x8080808080808080ull;
    for (p++; p < e;) {
        if (e - p >= 8) {
            uint64_t x; memcpy(&x, p, 8);
            uint64_t a = x ^ (ones * '"'), b = x ^ (ones * '\\');
            if (!((((a - ones) & ~a) | ((b - ones) & ~b)) & high)) { p += 8; continue; }
        }
        if (*p == '"') return p + 1;
        p += *p == '\\' ? 2 : 1;
    }
    return e;
}
// the matching close of the bracket at p
static const char *tj_close(tj_ctx *j, const char *p, uint32_t *ord) {
    uint32_t off = (uint32_t)(p - j->s), lo = 0, hi = j->n;
    while (lo < hi) { uint32_t m = (lo + hi) / 2; if (j->open[m] < off) lo = m + 1; else hi = m; }
    if (ord) *ord = lo;
    return lo < j->n && j->open[lo] == off ? j->s + j->close[lo] : j->e - 1;
}
static const char *tj_skip(tj_ctx *j, const char *p) {
    const char *e = j->e;
    p = tj_ws(p, e);
    if (p >= e) return e;
    if (*p == '"') return tj_strend(p, e);
    if (*p == '{' || *p == '[') return tj_close(j, p, NULL) + 1;
    while (p < e && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\n' && *p != '\r' && *p != '\t') p++;
    return p;
}
static inline const char *tj_next(const char *p, const char *e) {
    p = tj_ws(p, e);
    if (p < e && *p == ',') p++;
    return tj_ws(p, e);
}
static inline bool tj_null(const char *p, const char *e) { return e - p >= 4 && memcmp(p, "null", 4) == 0; }

// the JSON string at p (its opening quote) as a TOML basic string (or a bare key); returns
// the end of the JSON string
static const char *tj_str(tj_ctx *j, const char *p, bool key, bool to_path) {
    const char *e = j->e;
    void (*out)(tj_ctx *, const char *, size_t) = to_path ? tj_pout : tj_out;
    p++;
    if (key) {
        const char *r = p;
        while (r < e && tt_bare((unsigned char)*r)) r++;
        if (r > p && r < e && *r == '"') { out(j, p, (size_t)(r - p)); return r + 1; }
    }
    static const char hex[] = "0123456789ABCDEF";
    const uint64_t ones = 0x0101010101010101ull, high = 0x8080808080808080ull;
    out(j, "\"", 1);
    for (;;) {
        const char *r = p;
        for (uint64_t x; e - r >= 8; r += 8) {      // to the next quote, backslash or DEL
            memcpy(&x, r, 8);
            uint64_t a = x ^ (ones * '"'), b = x ^ (ones * '\\'), d = x ^ (ones * 0x7f);
            if ((((a - ones) & ~a) | ((b - ones) & ~b) | ((d - ones) & ~d)) & high) break;
        }
        while (r < e && *r != '"' && *r != '\\' && (unsigned char)*r != 0x7f) r++;
        out(j, p, (size_t)(r - p));
        if (r >= e) { out(j, "\"", 1); return e; }
        if (*r == '"') { out(j, "\"", 1); return r + 1; }
        if (*r == 0x7f) { out(j, "\\u007F", 6); p = r + 1; continue; }
        char x = r + 1 < e ? r[1] : '\\';
        if (x == '/') { out(j, "/", 1); p = r + 2; continue; }
        if (x == 'u' && e - r >= 6) {
            uint32_t cp = 0;
            for (int k = 0; k < 4; k++) { int h = tt_hexval((unsigned char)r[2 + k]); cp = cp << 4 | (uint32_t)(h < 0 ? 0 : h); }
            p = r + 6;
            if (cp >= 0xd800 && cp < 0xdc00 && e - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                uint32_t lo = 0;
                for (int k = 0; k < 4; k++) { int h = tt_hexval((unsigned char)p[2 + k]); lo = lo << 4 | (uint32_t)(h < 0 ? 0 : h); }
                if (lo >= 0xdc00 && lo < 0xe000) { cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00); p += 6; }
            }
            if (cp >= 0xd800 && cp < 0xe000) cp = 0xfffd;
            char u[10] = {'\\', cp > 0xffff ? 'U' : 'u'};
            int nd = cp > 0xffff ? 8 : 4;
            for (int k = 0; k < nd; k++) u[2 + k] = hex[(cp >> (4 * (nd - 1 - k))) & 15];
            out(j, u, (size_t)(2 + nd));
            continue;
        }
        char esc[2] = {'\\', x};                    // \" \\ \b \f \n \r \t are TOML's too
        out(j, esc, 2);
        p = r + 2;
    }
}

// a non-empty array of nothing but objects (null aside): an array of tables
static bool tj_aot(tj_ctx *j, const char *p) {
    uint32_t ord;
    tj_close(j, p, &ord);
    if (ord < j->n && j->aot[ord]) return j->aot[ord] == 1;
    const char *e = j->e;
    p = tj_ws(p + 1, e);
    bool any = false, ok = true;
    while (p < e && *p != ']') {
        if (*p == '{') any = true;
        else if (!tj_null(p, e)) { ok = false; break; }
        p = tj_next(tj_skip(j, p), e);
    }
    ok = ok && any;
    if (ord < j->n) j->aot[ord] = ok ? 1 : 2;
    return ok;
}

static const char *tj_inline(tj_ctx *j, const char *p, int depth) {
    const char *e = j->e;
    p = tj_ws(p, e);
    if (p >= e || depth > 1000) return e;
    if (*p == '"') return tj_str(j, p, false, false);
    if (*p == '[' || *p == '{') {
        bool obj = *p == '{';
        tj_out(j, obj ? "{ " : "[", obj ? 2 : 1);
        p = tj_ws(p + 1, e);
        bool first = true;
        while (p < e && *p != (obj ? '}' : ']')) {
            const char *k = p;
            if (obj) { p = tj_ws(tj_strend(p, e), e); if (p < e && *p == ':') p = tj_ws(p + 1, e); }
            if (tj_null(p, e)) { p = tj_next(p + 4, e); continue; }
            if (!first) tj_out(j, ", ", 2);
            first = false;
            if (obj) { tj_str(j, k, true, false); tj_out(j, " = ", 3); }
            p = tj_next(tj_inline(j, p, depth + 1), e);
        }
        if (obj) tj_out(j, first ? "}" : " }", first ? 1 : 2);
        else tj_ch(j, ']');
        return p < e ? p + 1 : e;
    }
    const char *s = p;
    p = tj_skip(j, p);
    tj_out(j, s, (size_t)(p - s));
    return p;
}

// the object at obj: its plain keys, then its tables and arrays of tables
static void tj_table(tj_ctx *j, const char *obj, int depth) {
    const char *e = j->e;
    if (depth > 1000) return;
    size_t base = j->ln;
    const char *p = tj_ws(obj + 1, e);
    while (p < e && *p != '}') {
        const char *k = p;
        p = tj_ws(tj_strend(p, e), e);
        if (p < e && *p == ':') p = tj_ws(p + 1, e);
        const char *v = p;
        if (v >= e) break;
        if (tj_null(v, e)) { p = tj_next(v + 4, e); continue; }
        if (*v == '{' || (*v == '[' && tj_aot(j, v))) {
            if (j->ln + 2 > j->lcap) {
                j->lcap = j->lcap ? j->lcap * 2 : 64;
                j->later = (const char **)realloc(j->later, j->lcap * sizeof(char *));
                if (!j->later) tern_oom();
            }
            j->later[j->ln++] = k;
            j->later[j->ln++] = v;
            p = tj_next(tj_close(j, v, NULL) + 1, e);
            continue;
        }
        tj_str(j, k, true, false);
        tj_out(j, " = ", 3);
        p = tj_next(tj_inline(j, v, depth + 1), e);
        tj_ch(j, '\n');
    }
    size_t top = j->ln;
    for (size_t i = base; i < top; i += 2) {
        const char *k = j->later[i], *v = j->later[i + 1];
        size_t mark = j->pn;
        if (mark) tj_pout(j, ".", 1);
        tj_str(j, k, true, true);
        if (*v == '{') {
            if (j->on) tj_ch(j, '\n');
            tj_ch(j, '['); tj_out(j, j->path, j->pn); tj_out(j, "]\n", 2);
            tj_table(j, v, depth + 1);
        } else {
            const char *q = tj_ws(v + 1, e);
            while (q < e && *q != ']') {
                if (*q == '{') {
                    if (j->on) tj_ch(j, '\n');
                    tj_out(j, "[[", 2); tj_out(j, j->path, j->pn); tj_out(j, "]]\n", 3);
                    tj_table(j, q, depth + 1);
                    q = tj_next(tj_close(j, q, NULL) + 1, e);
                } else q = tj_next(tj_skip(j, q), e);
            }
        }
        j->pn = mark;
    }
    j->ln = base;
}

static Str_t *tern_toml_from_json(Str_t *json) {
    tj_ctx j = {0};
    j.s = json->data; j.e = json->data + json->len;
    const char *p = tj_ws(j.s, j.e);
    if (p >= j.e || *p != '{') return tt_error(p, p, "only a struct or a map can be a TOML document");
    // where each bracket closes
    uint32_t nb = 0;
    for (const char *q = p; q < j.e; q++) {
        if (*q == '"') { q = tj_strend(q, j.e) - 1; continue; }
        nb += *q == '{' || *q == '[';
    }
    size_t mapsz = (size_t)nb * 9 + 64;
    char *m = (char *)tt_map(mapsz);
    j.open = (uint32_t *)m; j.close = j.open + nb; j.aot = (uint8_t *)(j.close + nb);
    memset(j.aot, 0, nb);
    uint32_t *stack = (uint32_t *)malloc(1024 * sizeof(uint32_t)), sp = 0, scap = 1024;
    if (!stack) tern_oom();
    for (const char *q = p; q < j.e; q++) {
        char ch = *q;
        if (ch == '"') { q = tj_strend(q, j.e) - 1; continue; }
        if (ch == '{' || ch == '[') {
            if (sp == scap) { scap *= 2; stack = (uint32_t *)realloc(stack, scap * sizeof(uint32_t)); if (!stack) tern_oom(); }
            j.open[j.n] = (uint32_t)(q - j.s);
            j.close[j.n] = (uint32_t)(j.e - j.s - 1);     // (unclosed: the end)
            stack[sp++] = j.n++;
        } else if ((ch == '}' || ch == ']') && sp) {
            j.close[stack[--sp]] = (uint32_t)(q - j.s);
        }
    }
    free(stack);
    tj_grow_(&j, json->len + json->len / 4 + 4096);  // (about as long as the JSON: no regrowing)
    tj_table(&j, p, 0);
    tt_unmap(m, mapsz);
    free(j.path);
    free(j.later);
    Str_t *o = str_new((int64_t)j.on);
    if (j.on) memcpy(o->data, j.out, j.on);
    o->len = (uint32_t)j.on;
    if (j.out) tt_unmap(j.out, j.ocap);
    return o;
}
