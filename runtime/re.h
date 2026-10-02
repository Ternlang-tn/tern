// Tern runtime: the re module (TERN_STD_RE): regular expressions that run in linear time.
//
// Syntax is RE2's (the common subset of Go, Rust, Python and JavaScript): literals, `.`,
// classes `[a-z]` `[^0-9]` `[[:alpha:]]`, `\d \w \s \D \W \S`, anchors `^ $ \A \z \b \B`,
// groups `( )` `(?: )` `(?P<name> )` `(?<name> )`, alternation `|`, quantifiers `* + ? {n}
// {n,} {n,m}` and their lazy forms (`*?`), flags `(?i) (?m) (?s) (?x)` and `(?i: )`.
// Text is UTF-8: `.` and classes match whole characters. No backreferences or lookaround:
// they need backtracking, which can take exponential time.
//
// The engine is a Pike VM: every possible match advances together, one character at a
// time, so the time is linear in the text (times the pattern's size) whatever the pattern.
// Before a match can start, a literal prefix (memmem), a few literal alternatives (Teddy) or
// the set of possible first bytes skips ahead. Compiled programs are kept per pattern for the
// program's life and shared read-only by every thread; each thread has its own scratch space.

#include <ctype.h>

enum { RE_CHAR, RE_ANY, RE_ANYNL, RE_CLASS, RE_SPLIT, RE_JMP, RE_SAVE, RE_MATCH, RE_ASSERT };
enum { RE_A_BOT, RE_A_EOT, RE_A_BOL, RE_A_EOL, RE_A_WORD, RE_A_NWORD };

typedef struct { uint8_t op, fold; int32_t x, y; } re_inst;   // x: char / class / target / slot / kind
typedef struct { int32_t lo, hi; } re_range;
typedef struct { re_range *r; int n; bool neg; uint8_t ascii[16]; } re_class;   // ascii: bitmap for < 128

typedef struct {
    re_inst *code; int ncode;
    re_class *cls; int ncls;
    int ngroups;                   // group 0 (the whole match) included
    char **names;                  // per group: its name, or NULL
    char *prefix; int nprefix;     // a literal every match starts with (case-sensitive)
    int rare;                      // the index of its rarest byte (what memchr looks for)
    bool literal;                  // the whole pattern is that literal, no groups
    uint8_t firstmap[256];         // first, as a byte map
    bool skip;                     // the prefilter is worth using (a literal, or a few rare first bytes)
    uint8_t rlo[6], rhi[6]; int nr;              // first as up to 6 byte ranges, for the vector scan (0: too many)
    uint8_t vlo[6][16] __attribute__((aligned(16))), vspan[6][16] __attribute__((aligned(16)));  // ... as vectors
    bool anchored;                 // starts with \A (or ^ without m): only at the start
    bool has_first; uint8_t first[32];   // bytes a match can start with
    // the lazy DFA's programs: the same pattern over bytes (UTF-8 spelled out as byte ranges)
    struct re_binst *bcode; int nbcode, bstart;    // forward, starting with a lazy (?s:.)*? (bstart: without it)
    struct re_binst *rcode; int nrcode;            // reversed, for finding where a match starts
    uint8_t bcls[256]; int nbcls;                  // bytes that behave alike share a class
    bool dfa;                                      // the DFA can be used
    // an inner literal: the pattern is P L S, where L is a literal P can never contain (like the
    // @ in an email pattern): find L with memchr, P backwards from it, then the match forwards
    bool inner; char lit[16]; int nlit, lrare;
    struct re_binst *icode; int nicode;            // P, reversed
    bool nullable;                                 // it can match the empty string
    bool fffd;                                     // the pattern can match U+FFFD (so invalid UTF-8
                                                   // must go to the VM, which reads a bad byte as one)
    // literal alternatives: every match starts with one of a few strings (like (?i)error|warning,
    // with ASCII letters in either case); Teddy (see re_teddy) finds where one may start
    struct re_lit *lits; int nlits, tk;            // tk: how many of their first bytes Teddy compares (1-3)
    bool teddy;                                    // skip ahead with it in the DFA
    bool lits_exact;                               // the pattern is exactly those strings, in priority
                                                   // order, no groups: matches need no automaton
    uint8_t tlo[3][16] __attribute__((aligned(16))), thi[3][16] __attribute__((aligned(16)));  // per byte: low / high nibble -> buckets
    uint8_t tb[3][256];                            // per byte: byte -> buckets (the scalar scan)
    uint8_t (*onepass)[33];                        // per SPLIT: the next bytes that take its first branch
                                                   // (bit 256: the match ends here); NULL: not one-pass
    int *fixoff; int fixlen;                       // no SPLITs and only ASCII: each group slot is this
                                                   // far into a match, which is fixlen long (NULL: no)
} re_prog;

TERN_TLS(char tern_re_err[200];)
static Str_t *tern_re_error(void) { return str_from(tern_re_err, (int64_t)strlen(tern_re_err)); }

// ---- UTF-8
// one character; a byte that doesn't start a valid UTF-8 sequence (overlong forms, surrogates
// and past U+10FFFF included) reads as U+FFFD, one byte wide, as in Go
static inline int re_dec(const uint8_t *p, const uint8_t *e, int32_t *cp) {
    uint8_t c = p[0];
    if (c < 0x80) { *cp = c; return 1; }
    int n; uint8_t lo = 0x80, hi = 0xBF;                    // the second byte's valid range
    if (c >= 0xC2 && c <= 0xDF) n = 2;
    else if (c >= 0xE0 && c <= 0xEF) { n = 3; if (c == 0xE0) lo = 0xA0; else if (c == 0xED) hi = 0x9F; }
    else if (c >= 0xF0 && c <= 0xF4) { n = 4; if (c == 0xF0) lo = 0x90; else if (c == 0xF4) hi = 0x8F; }
    else { *cp = 0xFFFD; return 1; }
    if (p + n > e || p[1] < lo || p[1] > hi) { *cp = 0xFFFD; return 1; }
    int32_t v = c & (0x3F >> (n - 1));
    for (int i = 1; i < n; i++) {
        if (i > 1 && (p[i] & 0xC0) != 0x80) { *cp = 0xFFFD; return 1; }
        v = (v << 6) | (p[i] & 0x3F);
    }
    *cp = v;
    return n;
}
static int re_enc(int32_t cp, char *out) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) { out[0] = (char)(0xC0 | cp >> 6); out[1] = (char)(0x80 | (cp & 63)); return 2; }
    if (cp < 0x10000) { out[0] = (char)(0xE0 | cp >> 12); out[1] = (char)(0x80 | (cp >> 6 & 63)); out[2] = (char)(0x80 | (cp & 63)); return 3; }
    out[0] = (char)(0xF0 | cp >> 18); out[1] = (char)(0x80 | (cp >> 12 & 63)); out[2] = (char)(0x80 | (cp >> 6 & 63)); out[3] = (char)(0x80 | (cp & 63));
    return 4;
}
// simple case folding: ASCII, Latin-1, Greek, Cyrillic
static int32_t re_lower(int32_t c) {
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (c < 0xC0) return c;
    if ((c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x391 && c <= 0x3A9 && c != 0x3A2) || (c >= 0x410 && c <= 0x42F)) return c + 32;
    if (c >= 0x400 && c <= 0x40F) return c + 80;
    return c;
}
static int32_t re_upper(int32_t c) {
    if (c >= 'a' && c <= 'z') return c - 32;
    if (c < 0xE0) return c;
    if ((c >= 0xE0 && c <= 0xFE && c != 0xF7) || (c >= 0x3B1 && c <= 0x3C9 && c != 0x3C2) || (c >= 0x430 && c <= 0x44F)) return c - 32;
    if (c >= 0x450 && c <= 0x45F) return c - 80;
    return c;
}
static inline bool re_word(int32_t c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }

// ---- parsing: pattern -> tree
enum { N_EMPTY, N_CHAR, N_ANY, N_CLASS, N_CAT, N_ALT, N_REP, N_GROUP, N_ASSERT };
typedef struct re_node {
    int type;
    int32_t c; bool fold, dotnl;           // N_CHAR (fold: case-insensitive); N_ANY
    int cls;                               // N_CLASS
    int min, max; bool greedy;             // N_REP (max -1: no limit)
    int group;                             // N_GROUP: its index, or -1 (non-capturing)
    int kind;                              // N_ASSERT
    struct re_node **kids; int nkids, capk;
} re_node;

typedef struct {
    const uint8_t *p, *s, *e;             // position, start, end of the pattern
    bool fi, fm, fs, fx;                  // flags: case-insensitive, multi-line, dot-all, verbose
    int ngroups, depth;
    char **names; int capnames;
    re_class *cls; int ncls, capcls;
    re_node **all; int nall, capall;      // every node, to free them
    bool bad;
} re_parser;

static bool re_fail(re_parser *ps, const char *msg) {
    if (!ps->bad) snprintf(tern_re_err, sizeof tern_re_err, "re: %s (at byte %d of the pattern)", msg, (int)(ps->p - ps->s));
    ps->bad = true;
    return false;
}
static void *re_grow(void *p, int *cap, int need, size_t sz) {
    if (need <= *cap) return p;
    int c = *cap ? *cap * 2 : 8;
    while (c < need) c *= 2;
    void *q = realloc(p, (size_t)c * sz);
    if (!q) tern_oom();
    *cap = c;
    return q;
}
static re_node *re_new(re_parser *ps, int type) {
    re_node *n = (re_node *)calloc(1, sizeof(re_node));
    if (!n) tern_oom();
    n->type = type;
    ps->all = (re_node **)re_grow(ps->all, &ps->capall, ps->nall + 1, sizeof(re_node *));
    ps->all[ps->nall++] = n;
    return n;
}
static void re_add(re_node *n, re_node *k) {
    n->kids = (re_node **)re_grow(n->kids, &n->capk, n->nkids + 1, sizeof(re_node *));
    n->kids[n->nkids++] = k;
}

// classes
static int re_new_class(re_parser *ps) {
    ps->cls = (re_class *)re_grow(ps->cls, &ps->capcls, ps->ncls + 1, sizeof(re_class));
    memset(&ps->cls[ps->ncls], 0, sizeof(re_class));
    return ps->ncls++;
}
static int re_cap_ranges(re_class *c) { int cap = 8; while (cap < c->n) cap *= 2; return cap; }
static void re_class_add(re_class *c, int32_t lo, int32_t hi) {
    int cap = c->n ? re_cap_ranges(c) : 0;
    c->r = (re_range *)re_grow(c->r, &cap, c->n + 1, sizeof(re_range));
    c->r[c->n].lo = lo; c->r[c->n].hi = hi; c->n++;
}
static void re_class_add_fold(re_class *c, int32_t lo, int32_t hi, bool fold) {
    re_class_add(c, lo, hi);
    if (!fold) return;
    for (int32_t x = lo; x <= hi && x < 0x460; x++) {    // the cased letters re_lower knows
        int32_t l = re_lower(x), u = re_upper(x);
        if (l != x) re_class_add(c, l, l);
        if (u != x) re_class_add(c, u, u);
    }
}
static int re_cmp_range(const void *a, const void *b) { return ((const re_range *)a)->lo - ((const re_range *)b)->lo; }
static void re_class_done(re_class *c) {
    if (c->n > 1) {                     // sort and merge
        qsort(c->r, (size_t)c->n, sizeof(re_range), re_cmp_range);
        int w = 0;
        for (int i = 1; i < c->n; i++) {
            if (c->r[i].lo <= c->r[w].hi + 1) { if (c->r[i].hi > c->r[w].hi) c->r[w].hi = c->r[i].hi; }
            else c->r[++w] = c->r[i];
        }
        c->n = w + 1;
    }
    for (int i = 0; i < c->n; i++)
        for (int32_t x = c->r[i].lo; x <= c->r[i].hi && x < 128; x++) c->ascii[x >> 3] |= (uint8_t)(1 << (x & 7));
}
static inline bool re_class_has(const re_class *c, int32_t x) {
    bool in;
    if (x < 128) in = (c->ascii[x >> 3] >> (x & 7)) & 1;
    else {
        in = false;
        int lo = 0, hi = c->n - 1;
        while (lo <= hi) {
            int m = (lo + hi) / 2;
            if (x < c->r[m].lo) hi = m - 1; else if (x > c->r[m].hi) lo = m + 1; else { in = true; break; }
        }
    }
    return in != c->neg;
}
// \d \w \s (and their negations, as ranges of the complement)
static void re_perl(re_class *c, char k) {
    static const int32_t d[] = { '0', '9' }, w[] = { '0', '9', 'A', 'Z', '_', '_', 'a', 'z' }, s[] = { '\t', '\r', ' ', ' ' };
    const int32_t *r = k == 'd' || k == 'D' ? d : k == 'w' || k == 'W' ? w : s;
    int n = k == 'd' || k == 'D' ? 1 : k == 'w' || k == 'W' ? 4 : 2;
    if (k >= 'a') { for (int i = 0; i < n; i++) re_class_add(c, r[2 * i], r[2 * i + 1]); return; }
    int32_t lo = 0;                   // complement
    for (int i = 0; i < n; i++) { if (r[2 * i] > lo) re_class_add(c, lo, r[2 * i] - 1); lo = r[2 * i + 1] + 1; }
    re_class_add(c, lo, 0x10FFFF);
}
static bool re_posix(re_class *c, const char *name, size_t n, bool fold) {
    struct { const char *nm; const char *r; } t[] = {
        { "alpha", "AZaz" }, { "digit", "09" }, { "alnum", "09AZaz" }, { "upper", "AZ" }, { "lower", "az" },
        { "space", "\t\r  " }, { "xdigit", "09AFaf" }, { "punct", "!/:@[`{~" }, { "word", "09AZ__az" },
        { "blank", "\t\t  " }, { "cntrl", "\x01\x1f\x7f\x7f" }, { "print", " ~" }, { "graph", "!~" },
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
        if (strlen(t[i].nm) == n && !memcmp(t[i].nm, name, n)) {
            for (const char *r = t[i].r; *r; r += 2) re_class_add_fold(c, (uint8_t)r[0], (uint8_t)r[1], fold);
            if (!strcmp(t[i].nm, "cntrl")) re_class_add(c, 0, 0);
            return true;
        }
    return false;
}

static bool re_hex(re_parser *ps, int32_t *out) {        // after \x: HH or {H..}
    int32_t v = 0; int n = 0;
    if (ps->p < ps->e && *ps->p == '{') {
        ps->p++;
        while (ps->p < ps->e && *ps->p != '}') {
            int d = isxdigit(*ps->p) ? (isdigit(*ps->p) ? *ps->p - '0' : (tolower(*ps->p) - 'a' + 10)) : -1;
            if (d < 0 || ++n > 6) return re_fail(ps, "bad \\x{...}: write 1 to 6 hex digits");
            v = v * 16 + d; ps->p++;
        }
        if (ps->p >= ps->e || n == 0) return re_fail(ps, "bad \\x{...}: write 1 to 6 hex digits");
        ps->p++;
    } else {
        for (; n < 2; n++) {
            if (ps->p >= ps->e || !isxdigit(*ps->p)) return re_fail(ps, "bad \\x: write two hex digits (\\x41) or \\x{263a}");
            v = v * 16 + (isdigit(*ps->p) ? *ps->p - '0' : (tolower(*ps->p) - 'a' + 10)); ps->p++;
        }
    }
    if (v > 0x10FFFF) return re_fail(ps, "\\x{...} is past the last Unicode character");
    *out = v;
    return true;
}

// an escape after `\`: a character (*c), or a class (*cls >= 0), or an assertion (*as >= 0)
static bool re_escape(re_parser *ps, int32_t *c, int *cls, int *as, bool in_class) {
    *cls = -1; *as = -1;
    if (ps->p >= ps->e) return re_fail(ps, "the pattern ends with a lone \\");
    uint8_t k = *ps->p++;
    switch (k) {
    case 'n': *c = '\n'; return true;
    case 't': *c = '\t'; return true;
    case 'r': *c = '\r'; return true;
    case 'f': *c = '\f'; return true;
    case 'v': *c = '\v'; return true;
    case 'a': *c = 7; return true;
    case 'x': return re_hex(ps, c);
    case 'd': case 'D': case 'w': case 'W': case 's': case 'S': {
        int i = re_new_class(ps);
        re_perl(&ps->cls[i], (char)k);
        re_class_done(&ps->cls[i]);
        *cls = i;
        return true;
    }
    case 'b': if (!in_class) { *as = RE_A_WORD; return true; } break;
    case 'B': if (!in_class) { *as = RE_A_NWORD; return true; } break;
    case 'A': if (!in_class) { *as = RE_A_BOT; return true; } break;
    case 'z': if (!in_class) { *as = RE_A_EOT; return true; } break;
    case 'p': case 'P': return re_fail(ps, "\\p{...} Unicode classes aren't supported: use a class like [a-zA-Z\\x{c0}-\\x{24f}]");
    case 'Z': return re_fail(ps, "\\Z isn't supported: use \\z (the end of the text)");
    default:
        if (k >= '1' && k <= '9') return re_fail(ps, "backreferences (\\1) aren't supported: they need backtracking, which can take exponential time");
        if (k < 128 && !isalnum(k)) { *c = k; return true; }       // \. \* \\ \( ...
    }
    char m[64];
    snprintf(m, sizeof m, "unknown escape \\%c", k);
    return re_fail(ps, m);
}

static re_node *re_alt(re_parser *ps);

static re_node *re_class_node(re_parser *ps) {            // after `[`
    int i = re_new_class(ps);
    re_class *c;
    bool neg = false;
    if (ps->p < ps->e && *ps->p == '^') { neg = true; ps->p++; }
    bool first = true;
    while (ps->p < ps->e && (*ps->p != ']' || first)) {
        first = false;
        int32_t lo;
        if (*ps->p == '[' && ps->p + 1 < ps->e && ps->p[1] == ':') {           // [:alpha:]
            const uint8_t *nm = ps->p + 2, *end = nm;
            while (end + 1 < ps->e && !(end[0] == ':' && end[1] == ']')) end++;
            c = &ps->cls[i];
            if (end + 1 >= ps->e || !re_posix(c, (const char *)nm, (size_t)(end - nm), ps->fi)) { re_fail(ps, "unknown [:class:] (alpha, digit, alnum, upper, lower, space, xdigit, punct, word, blank, cntrl, print, graph)"); return NULL; }
            ps->p = end + 2;
            continue;
        }
        if (*ps->p == '\\') {
            ps->p++;
            int sub, as;
            if (!re_escape(ps, &lo, &sub, &as, true)) return NULL;
            if (sub >= 0) {                     // \d inside a class: its ranges
                re_class tmp = ps->cls[sub];
                c = &ps->cls[i];
                for (int k = 0; k < tmp.n; k++) re_class_add(c, tmp.r[k].lo, tmp.r[k].hi);
                continue;
            }
        } else {
            ps->p += re_dec(ps->p, ps->e, &lo);
        }
        int32_t hi = lo;
        if (ps->p + 1 < ps->e && *ps->p == '-' && ps->p[1] != ']') {
            ps->p++;
            if (*ps->p == '\\') {
                ps->p++;
                int sub, as;
                if (!re_escape(ps, &hi, &sub, &as, true)) return NULL;
                if (sub >= 0) { re_fail(ps, "a class can't be the end of a range"); return NULL; }
            } else {
                ps->p += re_dec(ps->p, ps->e, &hi);
            }
            if (hi < lo) { re_fail(ps, "a range's end comes before its start (like z-a)"); return NULL; }
        }
        c = &ps->cls[i];
        re_class_add_fold(c, lo, hi, ps->fi);
    }
    if (ps->p >= ps->e) { re_fail(ps, "missing ] to close a [class]"); return NULL; }
    ps->p++;
    c = &ps->cls[i];
    c->neg = neg;
    re_class_done(c);
    re_node *n = re_new(ps, N_CLASS);
    n->cls = i;
    return n;
}

static void re_skip_x(re_parser *ps) {                    // (?x): spaces and # comments
    if (!ps->fx) return;
    while (ps->p < ps->e) {
        if (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\n' || *ps->p == '\r') ps->p++;
        else if (*ps->p == '#') { while (ps->p < ps->e && *ps->p != '\n') ps->p++; }
        else break;
    }
}

// (?flags) or (?flags:  -- returns 1 for a scoped group (sets *scoped), 0 for flags alone
static bool re_flags(re_parser *ps, bool *scoped) {
    bool on = true;
    while (ps->p < ps->e && *ps->p != ')' && *ps->p != ':') {
        switch (*ps->p) {
        case '-': on = false; break;
        case 'i': ps->fi = on; break;
        case 'm': ps->fm = on; break;
        case 's': ps->fs = on; break;
        case 'x': ps->fx = on; break;
        case 'U': return re_fail(ps, "the U flag isn't supported: write lazy quantifiers (*?) where you want them");
        default: return re_fail(ps, "unknown flag in (?...): use i, m, s or x");
        }
        ps->p++;
    }
    if (ps->p >= ps->e) return re_fail(ps, "missing ) after (?flags");
    *scoped = *ps->p == ':';
    ps->p++;
    return true;
}

static re_node *re_atom(re_parser *ps) {
    uint8_t c = *ps->p;
    if (c == '(') {
        ps->p++;
        if (++ps->depth > 500) { re_fail(ps, "groups nested too deeply"); return NULL; }
        int group = -1;
        bool fi = ps->fi, fm = ps->fm, fs = ps->fs, fx = ps->fx;
        if (ps->p < ps->e && *ps->p == '?') {
            ps->p++;
            if (ps->p < ps->e && (*ps->p == '=' || *ps->p == '!')) { re_fail(ps, "lookahead (?= ...) isn't supported (it needs backtracking)"); return NULL; }
            if (ps->p + 1 < ps->e && *ps->p == '<' && (ps->p[1] == '=' || ps->p[1] == '!')) { re_fail(ps, "lookbehind (?<= ...) isn't supported (it needs backtracking)"); return NULL; }
            if (ps->p < ps->e && (*ps->p == 'P' || *ps->p == '<')) {          // a named group
                if (*ps->p == 'P') ps->p++;
                if (ps->p >= ps->e || *ps->p != '<') { re_fail(ps, "a named group is (?P<name>...) or (?<name>...)"); return NULL; }
                const uint8_t *nm = ++ps->p;
                while (ps->p < ps->e && (isalnum(*ps->p) || *ps->p == '_')) ps->p++;
                if (ps->p >= ps->e || *ps->p != '>' || ps->p == nm) { re_fail(ps, "a group name is letters, digits and _, then >"); return NULL; }
                size_t len = (size_t)(ps->p - nm);
                for (int g = 1; g < ps->ngroups; g++)
                    if (ps->names[g] && strlen(ps->names[g]) == len && !memcmp(ps->names[g], nm, len)) { re_fail(ps, "two groups have the same name"); return NULL; }
                ps->p++;
                group = ps->ngroups++;
                ps->names = (char **)re_grow(ps->names, &ps->capnames, ps->ngroups, sizeof(char *));
                ps->names[group] = (char *)malloc(len + 1);
                if (!ps->names[group]) tern_oom();
                memcpy(ps->names[group], nm, len); ps->names[group][len] = 0;
            } else {
                bool scoped = false;
                if (!re_flags(ps, &scoped)) return NULL;
                if (!scoped) { ps->depth--; return re_new(ps, N_EMPTY); }   // (?i): the rest of this group
            }
        } else {
            group = ps->ngroups++;
            ps->names = (char **)re_grow(ps->names, &ps->capnames, ps->ngroups, sizeof(char *));
            ps->names[group] = NULL;
        }
        re_node *sub = re_alt(ps);
        if (!sub) return NULL;
        if (ps->p >= ps->e || *ps->p != ')') { re_fail(ps, "missing ) to close a group"); return NULL; }
        ps->p++;
        ps->depth--;
        if (group < 0) { ps->fi = fi; ps->fm = fm; ps->fs = fs; ps->fx = fx; }    // (?i:...) ends here
        else { ps->fi = fi; ps->fm = fm; ps->fs = fs; ps->fx = fx; }
        re_node *g = re_new(ps, N_GROUP);
        g->group = group;
        re_add(g, sub);
        return g;
    }
    if (c == '[') { ps->p++; return re_class_node(ps); }
    if (c == '.') { ps->p++; re_node *n = re_new(ps, N_ANY); n->dotnl = ps->fs; return n; }
    if (c == '^') { ps->p++; re_node *n = re_new(ps, N_ASSERT); n->kind = ps->fm ? RE_A_BOL : RE_A_BOT; return n; }
    if (c == '$') { ps->p++; re_node *n = re_new(ps, N_ASSERT); n->kind = ps->fm ? RE_A_EOL : RE_A_EOT; return n; }
    if (c == '*' || c == '+' || c == '?') { re_fail(ps, "a quantifier (* + ?) with nothing before it: write \\* for the character"); return NULL; }
    if (c == '\\') {
        ps->p++;
        int32_t ch; int cls, as;
        if (!re_escape(ps, &ch, &cls, &as, false)) return NULL;
        if (cls >= 0) { re_node *n = re_new(ps, N_CLASS); n->cls = cls; return n; }
        if (as >= 0) { re_node *n = re_new(ps, N_ASSERT); n->kind = as; return n; }
        re_node *n = re_new(ps, N_CHAR);
        n->c = ch; n->fold = ps->fi && re_lower(ch) != re_upper(ch);
        return n;
    }
    int32_t ch;
    ps->p += re_dec(ps->p, ps->e, &ch);
    re_node *n = re_new(ps, N_CHAR);
    n->c = ch; n->fold = ps->fi && re_lower(ch) != re_upper(ch);
    return n;
}

static bool re_count(re_parser *ps, int *out) {
    int v = 0, n = 0;
    while (ps->p < ps->e && isdigit(*ps->p)) { v = v * 10 + (*ps->p++ - '0'); if (++n > 4) return false; }
    *out = v;
    return n > 0;
}

static re_node *re_repeat(re_parser *ps) {
    re_node *a = re_atom(ps);
    if (!a) return NULL;
    for (;;) {
        re_skip_x(ps);
        if (ps->p >= ps->e) return a;
        int min, max;
        uint8_t c = *ps->p;
        if (c == '*') { min = 0; max = -1; ps->p++; }
        else if (c == '+') { min = 1; max = -1; ps->p++; }
        else if (c == '?') { min = 0; max = 1; ps->p++; }
        else if (c == '{') {
            const uint8_t *save = ps->p++;
            if (!re_count(ps, &min)) { ps->p = save; return a; }         // a literal {
            max = min;
            if (ps->p < ps->e && *ps->p == ',') {
                ps->p++;
                if (ps->p < ps->e && *ps->p == '}') max = -1;
                else if (!re_count(ps, &max)) { re_fail(ps, "bad {n,m}"); return NULL; }
            }
            if (ps->p >= ps->e || *ps->p != '}') { re_fail(ps, "missing } in {n,m}"); return NULL; }
            ps->p++;
            if (min > 1000 || max > 1000) { re_fail(ps, "a count in {n,m} is over 1000"); return NULL; }
            if (max >= 0 && max < min) { re_fail(ps, "{n,m} with m smaller than n"); return NULL; }
        } else return a;
        if (a->type == N_ASSERT || a->type == N_EMPTY) { re_fail(ps, "nothing to repeat before a quantifier"); return NULL; }
        if (a->type == N_REP) { re_fail(ps, "two quantifiers in a row (like a**): group the first one, (a*)*"); return NULL; }
        re_node *r = re_new(ps, N_REP);
        r->min = min; r->max = max; r->greedy = true;
        if (ps->p < ps->e && *ps->p == '?') { r->greedy = false; ps->p++; }
        re_add(r, a);
        a = r;
    }
}

static re_node *re_concat(re_parser *ps) {
    re_node *cat = re_new(ps, N_CAT);
    for (;;) {
        re_skip_x(ps);
        if (ps->p >= ps->e || *ps->p == '|' || *ps->p == ')') return cat;
        re_node *k = re_repeat(ps);
        if (!k) return NULL;
        re_add(cat, k);
    }
}

static re_node *re_alt(re_parser *ps) {
    re_node *first = re_concat(ps);
    if (!first) return NULL;
    if (ps->p >= ps->e || *ps->p != '|') return first;
    re_node *alt = re_new(ps, N_ALT);
    re_add(alt, first);
    while (ps->p < ps->e && *ps->p == '|') {
        ps->p++;
        re_node *k = re_concat(ps);
        if (!k) return NULL;
        re_add(alt, k);
    }
    return alt;
}

// ---- compiling: tree -> program
typedef struct { re_inst *code; int n, cap; bool bad; } re_emit;
enum { RE_MAX_CODE = 200000 };

static int re_op(re_emit *m, int op, int32_t x, int32_t y) {
    if (m->n >= RE_MAX_CODE) { m->bad = true; return m->n; }
    m->code = (re_inst *)re_grow(m->code, &m->cap, m->n + 1, sizeof(re_inst));
    m->code[m->n] = (re_inst){ (uint8_t)op, 0, x, y };
    return m->n++;
}

static void re_gen(re_emit *m, re_node *n);
// can n match the empty string
static bool re_nullable(re_node *n) {
    switch (n->type) {
    case N_EMPTY: case N_ASSERT: return true;
    case N_CAT: for (int i = 0; i < n->nkids; i++) if (!re_nullable(n->kids[i])) return false; return true;
    case N_ALT: for (int i = 0; i < n->nkids; i++) if (re_nullable(n->kids[i])) return true; return false;
    case N_REP: return n->min == 0 || re_nullable(n->kids[0]);
    case N_GROUP: return re_nullable(n->kids[0]);
    default: return false;
    }
}
static void re_prefer(re_emit *m, int l, int body, int out, bool greedy) {
    if (m->bad) return;
    if (greedy) { m->code[l].x = body; m->code[l].y = out; } else { m->code[l].x = out; m->code[l].y = body; }
}
// Loops are compiled the way Go's regexp does: k+ is `L: k; split L, out`, reusing k's code,
// so an iteration that matched nothing can't start again at the same place (it reaches
// instructions already visited there); a k* whose k can match empty is (k+)?. This gives
// Perl's order of preference for empty iterations (golang.org/issue/46123).
static void re_plus(re_emit *m, re_node *k, bool greedy) {
    int body = m->n;
    re_gen(m, k);
    int l = re_op(m, RE_SPLIT, 0, 0);
    re_prefer(m, l, body, l + 1, greedy);
}
static void re_star(re_emit *m, re_node *k, bool greedy) {
    if (re_nullable(k)) {                                   // (k+)?
        int q = re_op(m, RE_SPLIT, 0, 0);
        re_plus(m, k, greedy);
        re_prefer(m, q, q + 1, m->n, greedy);
        return;
    }
    int l = re_op(m, RE_SPLIT, 0, 0);
    re_gen(m, k);
    re_op(m, RE_JMP, l, 0);
    re_prefer(m, l, l + 1, m->n, greedy);
}
static void re_gen_rep(re_emit *m, re_node *n) {
    re_node *k = n->kids[0];
    if (n->max < 0) {                                       // k{min,}: k^(min-1) k+, or k*
        for (int i = 0; i + 1 < n->min && !m->bad; i++) re_gen(m, k);
        if (n->min == 0) re_star(m, k, n->greedy);
        else re_plus(m, k, n->greedy);
        return;
    }
    for (int i = 0; i < n->min && !m->bad; i++) re_gen(m, k);
    int opt = n->max - n->min;                              // then up to opt more, nested: (k(k)?)?
    int *splits = opt ? (int *)malloc(sizeof(int) * (size_t)opt) : NULL;
    if (opt && !splits) tern_oom();
    for (int i = 0; i < opt && !m->bad; i++) {
        splits[i] = re_op(m, RE_SPLIT, 0, 0);
        re_gen(m, k);
    }
    if (!m->bad)
        for (int i = 0; i < opt; i++) re_prefer(m, splits[i], splits[i] + 1, m->n, n->greedy);
    free(splits);
}
static void re_gen(re_emit *m, re_node *n) {
    if (m->bad) return;
    switch (n->type) {
    case N_EMPTY: break;
    case N_CHAR: { int i = re_op(m, RE_CHAR, n->fold ? re_lower(n->c) : n->c, 0); if (!m->bad) m->code[i].fold = n->fold; break; }
    case N_ANY: re_op(m, n->dotnl ? RE_ANYNL : RE_ANY, 0, 0); break;
    case N_CLASS: re_op(m, RE_CLASS, n->cls, 0); break;
    case N_ASSERT: re_op(m, RE_ASSERT, n->kind, 0); break;
    case N_CAT: for (int i = 0; i < n->nkids; i++) re_gen(m, n->kids[i]); break;
    case N_GROUP:
        if (n->group >= 0) re_op(m, RE_SAVE, 2 * n->group, 0);
        re_gen(m, n->kids[0]);
        if (n->group >= 0) re_op(m, RE_SAVE, 2 * n->group + 1, 0);
        break;
    case N_REP: re_gen_rep(m, n); break;
    case N_ALT: {
        int *jmps = (int *)malloc(sizeof(int) * (size_t)n->nkids);
        if (!jmps) tern_oom();
        for (int i = 0; i < n->nkids; i++) {
            int s = -1;
            if (i < n->nkids - 1) s = re_op(m, RE_SPLIT, 0, 0);
            if (s >= 0 && !m->bad) m->code[s].x = m->n;
            re_gen(m, n->kids[i]);
            jmps[i] = i < n->nkids - 1 ? re_op(m, RE_JMP, 0, 0) : -1;
            if (s >= 0 && !m->bad) m->code[s].y = m->n;
        }
        if (!m->bad) for (int i = 0; i < n->nkids - 1; i++) m->code[jmps[i]].x = m->n;
        free(jmps);
        break;
    }
    }
}

// roughly how often a byte occurs in typical text, per thousand bytes (English prose, code and
// logs): to pick a literal's rarest byte for memchr, and to judge whether stopping at every
// possible first byte of a match is worth it
static int re_rank(uint8_t b) {
    static const char freq[] = "etaoinshrdlcumwfgypbvkjxqz";
    static const short lower[] = { 100, 70, 65, 60, 57, 57, 50, 50, 48, 34, 32, 22, 22, 20, 19, 18, 16, 16, 15, 12, 8, 6, 2, 2, 1, 1 };
    if (b == ' ') return 150;
    if (b == '\n') return 20;
    if (b >= 'a' && b <= 'z') return lower[strchr(freq, b) - freq];
    if (b >= 'A' && b <= 'Z') return 1 + lower[strchr(freq, b - 'A' + 'a') - freq] / 12;
    if (b >= '0' && b <= '9') return 4;
    if (b == '.' || b == ',' || b == '"' || b == '-' || b == '_' || b == '/' || b == ':' || b == '=' || b == '\t') return 8;
    if (b >= 0x80) return 3;
    return 1;
}

// the literal every match starts with, from the tree (case-sensitive characters only)
static void re_prefix(re_node *n, char *buf, int *len, bool *open) {
    if (!*open) return;
    switch (n->type) {
    case N_CHAR:
        if (n->fold || *len + 4 > 64) { *open = false; return; }
        *len += re_enc(n->c, buf + *len);
        return;
    case N_CAT: for (int i = 0; i < n->nkids && *open; i++) re_prefix(n->kids[i], buf, len, open); return;
    case N_GROUP: re_prefix(n->kids[0], buf, len, open); return;
    case N_EMPTY: return;
    case N_REP:
        if (n->min >= 1) re_prefix(n->kids[0], buf, len, open);      // (its first copy)
        *open = false;
        return;
    default: *open = false;
    }
}

// the bytes a match can start with: follow the program from pc to the first characters
static bool re_first(re_prog *p, int pc, uint8_t *set, uint8_t *seen) {
    for (;;) {
        if (seen[pc]) return true;
        seen[pc] = 1;
        re_inst *in = &p->code[pc];
        switch (in->op) {
        case RE_JMP: pc = in->x; continue;
        case RE_SAVE: pc++; continue;
        case RE_ASSERT: pc++; continue;                 // (it only narrows where a match starts)
        case RE_SPLIT: if (!re_first(p, in->x, set, seen)) return false; pc = in->y; continue;
        case RE_CHAR: {
            char b[4];
            if (in->x == 0xFFFD) return false;          // (any invalid byte reads as U+FFFD)
            re_enc(in->x, b);
            set[(uint8_t)b[0] >> 3] |= (uint8_t)(1 << ((uint8_t)b[0] & 7));
            if (in->fold) { re_enc(re_upper(in->x), b); set[(uint8_t)b[0] >> 3] |= (uint8_t)(1 << ((uint8_t)b[0] & 7)); }
            return true;
        }
        case RE_CLASS: {
            re_class *c = &p->cls[in->x];
            if (c->neg) return false;
            for (int x = 0; x < 128; x++) if ((c->ascii[x >> 3] >> (x & 7)) & 1) set[x >> 3] |= (uint8_t)(1 << (x & 7));
            // a character past ASCII starts with a byte >= 0xC2; U+FFFD also stands for any
            // invalid byte, 0x80 and up
            int from = re_class_has(c, 0xFFFD) ? 0x80 : 0xC2;
            if (c->n && c->r[c->n - 1].hi >= 128) for (int x = from; x < 256; x++) set[x >> 3] |= (uint8_t)(1 << (x & 7));
            return true;
        }
        default: return false;          // . or an empty match: any start
        }
    }
}

// ---- literal alternatives, from the tree
// A string with a mask per byte (0x20: an ASCII letter in either case, so text byte t matches
// b when (t | m) == b), and whether it is all of what matched it (exact) or just how it starts.
enum { RE_LIT_LEN = 32, RE_LIT_MAX = 16 };
typedef struct re_lit { uint8_t b[RE_LIT_LEN], m[RE_LIT_LEN]; int n; bool exact; } re_lit;
typedef struct { re_lit v[RE_LIT_MAX]; int n; } re_litset;

static bool re_lits_push(re_litset *o, const re_lit *l) {
    for (int i = 0; i < o->n; i++)              // (a repeat can never win: the first one would)
        if (o->v[i].n == l->n && o->v[i].exact == l->exact && !memcmp(o->v[i].b, l->b, (size_t)l->n) && !memcmp(o->v[i].m, l->m, (size_t)l->n)) return true;
    if (o->n == RE_LIT_MAX) return false;
    o->v[o->n++] = *l;
    return true;
}
// the strings n's matches start with, in priority order (false: too many, or n can start with
// something that isn't a string, like a class). zw: an assertion was passed (the strings still
// start every match, but aren't all of it)
static bool re_lits(re_node *n, re_litset *o, bool *zw) {
    o->n = 0;
    re_lit l;
    memset(&l, 0, sizeof l);
    l.exact = true;
    switch (n->type) {
    case N_EMPTY: o->v[o->n++] = l; return true;
    case N_ASSERT: *zw = true; o->v[o->n++] = l; return true;
    case N_GROUP: return re_lits(n->kids[0], o, zw);
    case N_CHAR: {
        if (n->c == 0xFFFD) return false;       // (it also stands for any invalid byte)
        char u[4];
        if (!n->fold || n->c < 0x80) {          // (an ASCII letter folds with the mask)
            l.n = re_enc(n->fold ? re_lower(n->c) : n->c, u);
            memcpy(l.b, u, (size_t)l.n);
            if (n->fold) l.m[0] = 0x20;
            o->v[o->n++] = l;
            return true;
        }
        int32_t cs[2] = { re_lower(n->c), re_upper(re_lower(n->c)) };   // what re_lower takes to one
        for (int i = 0; i < 2; i++) {
            if (i && cs[1] == cs[0]) break;
            l.n = re_enc(cs[i], u);
            memcpy(l.b, u, (size_t)l.n);
            o->v[o->n++] = l;
        }
        return true;
    }
    case N_REP: {
        if (n->min == 0 || !re_lits(n->kids[0], o, zw)) return false;
        if (n->min != 1 || n->max != 1) for (int i = 0; i < o->n; i++) o->v[i].exact = false;
        return true;
    }
    case N_ALT: {
        re_litset *k = (re_litset *)malloc(sizeof(re_litset));
        if (!k) tern_oom();
        bool ok = true;
        for (int i = 0; i < n->nkids && ok; i++) {
            ok = re_lits(n->kids[i], k, zw);
            for (int j = 0; j < k->n && ok; j++) ok = re_lits_push(o, &k->v[j]);
        }
        free(k);
        return ok;
    }
    case N_CAT: {
        // the cross product, left to right, in priority order (the order a backtracker tries
        // them); where it can't go on, what it has so far starts every match
        o->v[o->n++] = l;
        re_litset *k = (re_litset *)malloc(sizeof(re_litset)), *x = (re_litset *)malloc(sizeof(re_litset));
        if (!k || !x) tern_oom();
        for (int i = 0; i < n->nkids; i++) {
            bool open = false;
            for (int j = 0; j < o->n; j++) open |= o->v[j].exact;
            if (!open) break;
            bool ok = re_lits(n->kids[i], k, zw);
            x->n = 0;
            for (int j = 0; j < o->n && ok; j++) {
                re_lit *a = &o->v[j];
                if (!a->exact) { ok = re_lits_push(x, a); continue; }
                for (int q = 0; q < k->n && ok; q++) {
                    re_lit c = *a, *b = &k->v[q];
                    int take = b->n < RE_LIT_LEN - c.n ? b->n : RE_LIT_LEN - c.n;
                    memcpy(c.b + c.n, b->b, (size_t)take); memcpy(c.m + c.n, b->m, (size_t)take);
                    c.n += take;
                    c.exact = b->exact && take == b->n;
                    ok = re_lits_push(x, &c);
                }
            }
            if (!ok) { for (int j = 0; j < o->n; j++) o->v[j].exact = false; break; }
            memcpy(o, x, sizeof(re_litset));
        }
        free(k); free(x);
        return true;
    }
    default: return false;
    }
}

// the literal alternatives and their Teddy tables, if the pattern has a few that are rare
// enough to be worth looking for
static void re_teddy_build(re_prog *p, re_node *root) {
    if (p->anchored || p->nprefix > 0 || p->literal) return;
    re_litset *o = (re_litset *)malloc(sizeof(re_litset));
    if (!o) tern_oom();
    bool zw = false;
    if (!re_lits(root, o, &zw) || o->n == 0) { free(o); return; }
    int k = 3;
    bool exact = !zw && p->ngroups == 1;
    for (int i = 0; i < o->n; i++) { if (o->v[i].n < k) k = o->v[i].n; exact &= o->v[i].exact; }
    // how often a place in the text starts one of them (per thousand bytes, roughly)
    double often = 0;
    for (int i = 0; i < o->n && k > 0; i++) {
        double f = 1;
        for (int j = 0; j < k; j++) {
            uint8_t b = o->v[i].b[j];
            f *= (re_rank(b) + (o->v[i].m[j] ? re_rank((uint8_t)(b & ~0x20)) : 0)) / 1000.0;
        }
        often += f * 1000;
    }
    // with no automaton to run instead, even a common one pays; before the DFA, only a rare one
    // (a lone first byte is what the first-byte prefilter already does)
    if (k == 0 || (exact ? often > 300 : (k < 2 || often > 20))) { free(o); return; }
    p->lits = (re_lit *)malloc(sizeof(re_lit) * (size_t)o->n);
    if (!p->lits) tern_oom();
    memcpy(p->lits, o->v, sizeof(re_lit) * (size_t)o->n);
    p->nlits = o->n; p->tk = k;
    free(o);
    for (int i = 0; i < p->nlits; i++) {
        uint8_t bucket = (uint8_t)(1 << (i & 7));
        for (int j = 0; j < k; j++) {
            uint8_t b = p->lits[i].b[j], alt = (uint8_t)(b & ~p->lits[i].m[j]);
            p->tb[j][b] |= bucket; p->tb[j][alt] |= bucket;
            p->tlo[j][b & 15] |= bucket; p->thi[j][b >> 4] |= bucket;
            p->tlo[j][alt & 15] |= bucket; p->thi[j][alt >> 4] |= bucket;
        }
    }
    if (exact) p->lits_exact = true;
    else { p->teddy = true; p->skip = true; p->nr = 0; }       // (instead of the first-byte scan)
}

// ---- one-pass programs
// A program is one-pass if at every SPLIT the next byte (or the end of the match) says which
// branch to take: then the groups of a match already known to span s[st..e) come from one walk
// down the program, with no list of threads or backtracking (like the date pattern
// (\d{4})-(\d{2})-(\d{2}), or (\w+)@(\w+)).
static void re_set_bit(uint8_t *set, int b) { set[b >> 3] |= (uint8_t)(1 << (b & 7)); }
// the bytes that can be read next from pc, following jumps, splits, saves and assertions
// (bit 256: the match can end); a character past ASCII counts as all its possible lead bytes
static void re_next_bytes(re_prog *p, int pc0, uint8_t *set, uint32_t *seen, uint32_t stamp, int *stack) {
    int top = 0;
    stack[top++] = pc0;
    while (top > 0) {
        int pc = stack[--top];
        if (seen[pc] == stamp) continue;
        seen[pc] = stamp;
        re_inst *in = &p->code[pc];
        switch (in->op) {
        case RE_JMP: stack[top++] = in->x; break;
        case RE_SPLIT: stack[top++] = in->y; stack[top++] = in->x; break;
        case RE_SAVE: case RE_ASSERT: stack[top++] = pc + 1; break;
        case RE_MATCH: re_set_bit(set, 256); break;
        case RE_ANY: case RE_ANYNL: for (int b = 0; b < 256; b++) if (b != '\n' || in->op == RE_ANYNL) re_set_bit(set, b); break;
        case RE_CHAR:
            if (in->x < 0x80) { re_set_bit(set, in->x); if (in->fold) re_set_bit(set, re_upper(in->x)); }
            else for (int b = 0x80; b < 256; b++) re_set_bit(set, b);   // (U+FFFD: any invalid byte)
            break;
        case RE_CLASS: {
            re_class *c = &p->cls[in->x];
            for (int b = 0; b < 128; b++) if (re_class_has(c, b)) re_set_bit(set, b);
            if (c->neg || (c->n && c->r[c->n - 1].hi >= 128)) for (int b = 0x80; b < 256; b++) re_set_bit(set, b);
            break;
        }
        }
    }
}
static void re_onepass_build(re_prog *p) {
    if (p->ngroups == 1 || p->ncode > 2000) return;         // (only groups need it)
    // straight through, one byte per step (like (\d{4})-(\d{2})): the slots are at fixed offsets
    int *fix = (int *)malloc(sizeof(int) * (size_t)(2 * p->ngroups)), len = 0;
    if (!fix) tern_oom();
    for (int i = 0; i < 2 * p->ngroups; i++) fix[i] = -1;   // (a group repeated {0} times: never set)
    for (int pc = 0; pc < p->ncode && fix; pc++) {
        re_inst *in = &p->code[pc];
        if (in->op == RE_SAVE) fix[in->x] = len;
        else if (in->op == RE_ASSERT) continue;               // (the match is known: it held)
        else if (in->op == RE_MATCH) break;
        else if ((in->op == RE_CHAR && in->x < 0x80) || (in->op == RE_CLASS && !p->cls[in->x].neg && (!p->cls[in->x].n || p->cls[in->x].r[p->cls[in->x].n - 1].hi < 0x80))) len++;
        else { free(fix); fix = NULL; }
    }
    if (fix) { p->fixoff = fix; p->fixlen = len; }
    uint8_t (*op)[33] = (uint8_t (*)[33])calloc((size_t)p->ncode, 33);
    uint32_t *seen = (uint32_t *)calloc((size_t)p->ncode, sizeof(uint32_t));
    int *stack = (int *)malloc(sizeof(int) * (size_t)(2 * p->ncode + 2));
    if (!op || !seen || !stack) tern_oom();
    bool ok = true;
    uint32_t stamp = 0;
    for (int pc = 0; pc < p->ncode && ok; pc++) {
        if (p->code[pc].op != RE_SPLIT) continue;
        uint8_t y[33] = { 0 };
        re_next_bytes(p, p->code[pc].x, op[pc], seen, ++stamp, stack);
        re_next_bytes(p, p->code[pc].y, y, seen, ++stamp, stack);
        for (int i = 0; i < 33; i++) if (op[pc][i] & y[i]) ok = false;
    }
    free(seen); free(stack);
    if (ok) p->onepass = op; else free(op);
}

// ---- byte programs for the lazy DFA
enum { B_BYTE, B_SPLIT, B_JMP, B_MATCH, B_ASSERT };
typedef struct re_binst { uint8_t op, lo, hi; int32_t x, y; } re_binst;
typedef struct { re_binst *code; int n, cap; bool bad, rev; } re_bemit;
typedef struct { uint8_t lo[4], hi[4]; int n; } re_seq;
typedef struct { re_seq *s; int n, cap; } re_seqs;

static int re_bop(re_bemit *m, int op, int lo, int hi, int x, int y) {
    if (m->n >= RE_MAX_CODE) { m->bad = true; return m->n; }
    m->code = (re_binst *)re_grow(m->code, &m->cap, m->n + 1, sizeof(re_binst));
    m->code[m->n] = (re_binst){ (uint8_t)op, (uint8_t)lo, (uint8_t)hi, x, y };
    return m->n++;
}
static void re_seq_add(re_seqs *q, int32_t lo, int32_t hi, int len) {
    char a[4], b[4];
    re_enc(lo, a); re_enc(hi, b);
    q->s = (re_seq *)re_grow(q->s, &q->cap, q->n + 1, sizeof(re_seq));
    re_seq *x = &q->s[q->n++];
    x->n = len;
    for (int j = 0; j < len; j++) { x->lo[j] = (uint8_t)a[j]; x->hi[j] = (uint8_t)b[j]; }
}
// the code points lo..hi as UTF-8 byte-range sequences (the RE2 / Go algorithm)
static void re_u8(re_seqs *q, int32_t lo, int32_t hi) {
    if (lo > hi) return;
    if (lo <= 0xDFFF && hi >= 0xD800) {                     // no surrogates
        if (lo < 0xD800) re_u8(q, lo, 0xD7FF);
        if (hi > 0xDFFF) re_u8(q, 0xE000, hi);
        return;
    }
    static const int32_t maxv[] = { 0x7F, 0x7FF, 0xFFFF };
    for (int k = 0; k < 3; k++)
        if (lo <= maxv[k] && hi > maxv[k]) { re_u8(q, lo, maxv[k]); re_u8(q, maxv[k] + 1, hi); return; }
    if (hi <= 0x7F) { re_seq_add(q, lo, hi, 1); return; }
    int len = hi <= 0x7FF ? 2 : hi <= 0xFFFF ? 3 : 4;
    for (int i = 1; i < len; i++) {
        int32_t m = (1 << (6 * i)) - 1;
        if ((lo & ~m) != (hi & ~m)) {
            if ((lo & m) != 0) { re_u8(q, lo, lo | m); re_u8(q, (lo | m) + 1, hi); return; }
            if ((hi & m) != m) { re_u8(q, lo, (hi & ~m) - 1); re_u8(q, hi & ~m, hi); return; }
        }
    }
    re_seq_add(q, lo, hi, len);
}
// any one of the sequences (in reverse byte order for the reverse program)
static void re_bseqs(re_bemit *m, re_seqs *q) {
    if (q->n == 0) { re_bop(m, B_BYTE, 1, 0, 0, 0); return; }      // matches nothing (lo > hi)
    int *jmps = (int *)malloc(sizeof(int) * (size_t)q->n);
    if (!jmps) tern_oom();
    for (int i = 0; i < q->n; i++) {
        int sp = -1;
        if (i < q->n - 1) sp = re_bop(m, B_SPLIT, 0, 0, 0, 0);
        if (sp >= 0 && !m->bad) m->code[sp].x = m->n;
        re_seq *x = &q->s[i];
        for (int j = 0; j < x->n; j++) {
            int k = m->rev ? x->n - 1 - j : j;
            re_bop(m, B_BYTE, x->lo[k], x->hi[k], 0, 0);
        }
        jmps[i] = i < q->n - 1 ? re_bop(m, B_JMP, 0, 0, 0, 0) : -1;
        if (sp >= 0 && !m->bad) m->code[sp].y = m->n;
    }
    if (!m->bad) for (int i = 0; i < q->n - 1; i++) m->code[jmps[i]].x = m->n;
    free(jmps);
}
static void re_bclass(re_bemit *m, const re_class *c) {
    re_seqs q = { 0 };
    if (!c->neg) for (int i = 0; i < c->n; i++) re_u8(&q, c->r[i].lo, c->r[i].hi);
    else {
        int32_t lo = 0;
        for (int i = 0; i < c->n; i++) { if (c->r[i].lo > lo) re_u8(&q, lo, c->r[i].lo - 1); lo = c->r[i].hi + 1; }
        re_u8(&q, lo, 0x10FFFF);
    }
    re_bseqs(m, &q);
    free(q.s);
}
static void re_bgen(re_bemit *m, re_node *n, re_class *cls);
static void re_bprefer(re_bemit *m, int l, int body, int out, bool greedy) {
    if (m->bad) return;
    if (greedy) { m->code[l].x = body; m->code[l].y = out; } else { m->code[l].x = out; m->code[l].y = body; }
}
static void re_bplus(re_bemit *m, re_node *k, re_class *cls, bool greedy) {
    int body = m->n;
    re_bgen(m, k, cls);
    int l = re_bop(m, B_SPLIT, 0, 0, 0, 0);
    re_bprefer(m, l, body, l + 1, greedy);
}
static void re_bstar(re_bemit *m, re_node *k, re_class *cls, bool greedy) {
    if (re_nullable(k)) {
        int q = re_bop(m, B_SPLIT, 0, 0, 0, 0);
        re_bplus(m, k, cls, greedy);
        re_bprefer(m, q, q + 1, m->n, greedy);
        return;
    }
    int l = re_bop(m, B_SPLIT, 0, 0, 0, 0);
    re_bgen(m, k, cls);
    re_bop(m, B_JMP, 0, 0, l, 0);
    re_bprefer(m, l, l + 1, m->n, greedy);
}
static void re_bgen(re_bemit *m, re_node *n, re_class *cls) {
    if (m->bad) return;
    switch (n->type) {
    case N_EMPTY: break;
    case N_CHAR: {
        re_seqs q = { 0 };
        int32_t cs[3] = { n->c, n->fold ? re_lower(n->c) : n->c, n->fold ? re_upper(n->c) : n->c };
        for (int i = 0; i < 3; i++) {
            bool dup = false;
            for (int j = 0; j < i; j++) if (cs[j] == cs[i]) dup = true;
            if (!dup) re_u8(&q, cs[i], cs[i]);
        }
        re_bseqs(m, &q);
        free(q.s);
        break;
    }
    case N_ANY: {
        re_seqs q = { 0 };
        if (n->dotnl) re_u8(&q, 0, 0x10FFFF); else { re_u8(&q, 0, 9); re_u8(&q, 11, 0x10FFFF); }
        re_bseqs(m, &q);
        free(q.s);
        break;
    }
    case N_CLASS: re_bclass(m, &cls[n->cls]); break;
    case N_ASSERT: {
        int k = n->kind;
        if (m->rev) k = k == RE_A_BOT ? RE_A_EOT : k == RE_A_EOT ? RE_A_BOT : k == RE_A_BOL ? RE_A_EOL : k == RE_A_EOL ? RE_A_BOL : k;
        re_bop(m, B_ASSERT, 0, 0, k, 0);
        break;
    }
    case N_CAT:
        for (int i = 0; i < n->nkids; i++) re_bgen(m, n->kids[m->rev ? n->nkids - 1 - i : i], cls);
        break;
    case N_GROUP: re_bgen(m, n->kids[0], cls); break;
    case N_REP: {
        re_node *k = n->kids[0];
        if (n->max < 0) {
            for (int i = 0; i + 1 < n->min && !m->bad; i++) re_bgen(m, k, cls);
            if (n->min == 0) re_bstar(m, k, cls, n->greedy); else re_bplus(m, k, cls, n->greedy);
            break;
        }
        for (int i = 0; i < n->min && !m->bad; i++) re_bgen(m, k, cls);
        int opt = n->max - n->min;
        int *splits = opt ? (int *)malloc(sizeof(int) * (size_t)opt) : NULL;
        if (opt && !splits) tern_oom();
        for (int i = 0; i < opt && !m->bad; i++) { splits[i] = re_bop(m, B_SPLIT, 0, 0, 0, 0); re_bgen(m, k, cls); }
        if (!m->bad) for (int i = 0; i < opt; i++) re_bprefer(m, splits[i], splits[i] + 1, m->n, n->greedy);
        free(splits);
        break;
    }
    case N_ALT: {
        int *jmps = (int *)malloc(sizeof(int) * (size_t)n->nkids);
        if (!jmps) tern_oom();
        for (int i = 0; i < n->nkids; i++) {
            int sp = -1;
            if (i < n->nkids - 1) sp = re_bop(m, B_SPLIT, 0, 0, 0, 0);
            if (sp >= 0 && !m->bad) m->code[sp].x = m->n;
            re_bgen(m, n->kids[i], cls);
            jmps[i] = i < n->nkids - 1 ? re_bop(m, B_JMP, 0, 0, 0, 0) : -1;
            if (sp >= 0 && !m->bad) m->code[sp].y = m->n;
        }
        if (!m->bad) for (int i = 0; i < n->nkids - 1; i++) m->code[jmps[i]].x = m->n;
        free(jmps);
        break;
    }
    }
}
// can the pattern match U+FFFD (what the VM reads an invalid byte as)
static bool re_fffd(re_prog *p) {
    for (int i = 0; i < p->ncode; i++) {
        re_inst *in = &p->code[i];
        if (in->op == RE_ANY || in->op == RE_ANYNL) return true;
        if (in->op == RE_CLASS && re_class_has(&p->cls[in->x], 0xFFFD)) return true;
        if (in->op == RE_CHAR && in->x == 0xFFFD) return true;
    }
    return false;
}
// P L S (see re_prog.inner): only where the ordinary prefilter doesn't apply
static void re_inner(re_prog *p, re_node *root) {
    if (p->anchored || p->nprefix > 0 || root->type != N_CAT) return;
    int k = 1;
    while (k < root->nkids && !(root->kids[k]->type == N_CHAR && !root->kids[k]->fold)) k++;
    if (k >= root->nkids) return;
    int nlit = 0, j = k;
    while (j < root->nkids && root->kids[j]->type == N_CHAR && !root->kids[j]->fold && nlit + 4 <= 16) nlit += re_enc(root->kids[j]->c, p->lit + nlit), j++;
    re_bemit f = { 0 };                               // the bytes P can read: L's first mustn't be one
    for (int i = 0; i < k; i++) re_bgen(&f, root->kids[i], p->cls);
    bool clash = f.bad;
    for (int i = 0; i < f.n && !clash; i++)
        if (f.code[i].op == B_BYTE && (uint8_t)p->lit[0] >= f.code[i].lo && (uint8_t)p->lit[0] <= f.code[i].hi) clash = true;
    free(f.code);
    if (clash) return;
    if (p->skip) {              // a first-byte prefilter too: the literal only if it's much rarer
        int often = 0, lr = 0;  // (dates: `-` beats stopping at every digit)
        for (int b = 0; b < 256; b++) if (p->firstmap[b]) often += re_rank((uint8_t)b);
        for (int i = 1; i < nlit; i++) if (re_rank((uint8_t)p->lit[i]) < re_rank((uint8_t)p->lit[lr])) lr = i;
        if (re_rank((uint8_t)p->lit[lr]) * 2 >= often) return;
    }
    re_bemit r = { 0 };
    r.rev = true;
    for (int i = k - 1; i >= 0; i--) re_bgen(&r, root->kids[i], p->cls);
    re_bop(&r, B_MATCH, 0, 0, 0, 0);
    if (r.bad) { free(r.code); return; }
    p->icode = r.code; p->nicode = r.n; p->nlit = nlit; p->inner = true;
    for (int i = 0; i < nlit; i++) if (re_rank((uint8_t)p->lit[i]) < re_rank((uint8_t)p->lit[p->lrare])) p->lrare = i;
}

static void re_bytes(re_prog *p, re_node *root) {
    re_bemit f = { 0 }, r = { 0 };
    int l0 = re_bop(&f, B_SPLIT, 0, 0, 0, 0);               // (?s:.)*? over bytes, then the pattern
    re_bop(&f, B_BYTE, 0, 255, 0, 0);
    re_bop(&f, B_JMP, 0, 0, l0, 0);
    f.code[l0].x = f.n; f.code[l0].y = l0 + 1;
    p->bstart = f.n;
    re_bgen(&f, root, p->cls);
    re_bop(&f, B_MATCH, 0, 0, 0, 0);
    r.rev = true;
    re_bgen(&r, root, p->cls);
    re_bop(&r, B_MATCH, 0, 0, 0, 0);
    if (f.bad || r.bad) { free(f.code); free(r.code); return; }
    p->bcode = f.code; p->nbcode = f.n; p->rcode = r.code; p->nrcode = r.n;
    // byte classes: split 0..255 wherever an instruction's range starts or ends, and around
    // the bytes assertions look at (word characters, \n)
    bool cut[257] = { false };
    bool words = false, lines = false;
    for (int k = 0; k < 2; k++) {
        re_binst *c = k ? r.code : f.code; int n = k ? r.n : f.n;
        for (int i = 0; i < n; i++) {
            if (c[i].op == B_BYTE && c[i].lo <= c[i].hi) { cut[c[i].lo] = true; cut[c[i].hi + 1] = true; }
            if (c[i].op == B_ASSERT) { if (c[i].x == RE_A_WORD || c[i].x == RE_A_NWORD) words = true; if (c[i].x == RE_A_BOL || c[i].x == RE_A_EOL) lines = true; }
        }
    }
    if (words) {
        const char *w = "09AZ__az";
        for (int i = 0; i < 8; i += 2) { cut[(uint8_t)w[i]] = true; cut[(uint8_t)w[i + 1] + 1] = true; }
        cut[0x80] = true; cut[0xC0] = true;                  // (continuation bytes, for \B)
    }
    if (lines) { cut['\n'] = true; cut['\n' + 1] = true; }
    int c = 0;
    for (int b = 0; b < 256; b++) { if (b > 0 && cut[b]) c++; p->bcls[b] = (uint8_t)c; }
    p->nbcls = c + 1;
    p->fffd = re_fffd(p);
    re_inner(p, root);
    for (int i = 0; i < f.n; i++) if (f.code[i].op == B_ASSERT && f.code[i].x == RE_A_NWORD) p->fffd = true;   // \B's rule needs valid UTF-8
    p->dfa = true;
}

static void re_free_prog(re_prog *p) {
    if (!p) return;
    for (int i = 0; i < p->ncls; i++) free(p->cls[i].r);
    for (int i = 0; i < p->ngroups; i++) free(p->names ? p->names[i] : NULL);
    free(p->cls); free(p->names); free(p->code); free(p->prefix); free(p->bcode); free(p->rcode); free(p->icode);
    free(p->lits); free(p->onepass); free(p->fixoff); free(p);
}

static re_prog *re_build(const char *pat, size_t n) {
    re_parser ps;
    memset(&ps, 0, sizeof ps);
    ps.p = ps.s = (const uint8_t *)pat; ps.e = ps.s + n;
    ps.ngroups = 1;
    ps.names = (char **)re_grow(NULL, &ps.capnames, 1, sizeof(char *));
    ps.names[0] = NULL;
    tern_re_err[0] = 0;
    re_node *root = re_alt(&ps);
    if (root && ps.p < ps.e) re_fail(&ps, "unmatched ) (write \\) for the character)");
    re_prog *p = (re_prog *)calloc(1, sizeof(re_prog));
    if (!p) tern_oom();
    p->cls = ps.cls; p->ncls = ps.ncls; p->names = ps.names; p->ngroups = ps.ngroups;
    if (!ps.bad && root) {
        re_emit m = { 0 };
        re_op(&m, RE_SAVE, 0, 0);
        re_gen(&m, root);
        re_op(&m, RE_SAVE, 1, 0);
        re_op(&m, RE_MATCH, 0, 0);
        p->code = m.code; p->ncode = m.n;
        if (m.bad) { snprintf(tern_re_err, sizeof tern_re_err, "re: the pattern is too big (over %d steps once repetitions are expanded)", RE_MAX_CODE); ps.bad = true; }
        else {
            char buf[68]; int len = 0; bool open = true;
            re_prefix(root, buf, &len, &open);
            if (len > 0) { p->prefix = (char *)malloc((size_t)len); if (!p->prefix) tern_oom(); memcpy(p->prefix, buf, (size_t)len); p->nprefix = len; }
            p->literal = open && len > 0 && p->ngroups == 1;
            p->nullable = re_nullable(root);
            for (int i = 0; i < len; i++) if (re_rank((uint8_t)buf[i]) < re_rank((uint8_t)buf[p->rare])) p->rare = i;
            uint8_t *seen = (uint8_t *)calloc((size_t)p->ncode, 1);
            if (!seen) tern_oom();
            p->has_first = re_first(p, 0, p->first, seen);
            free(seen);
            for (int b = 0; b < 256; b++) p->firstmap[b] = (p->first[b >> 3] >> (b & 7)) & 1;
            // the prefilter pays when what it stops at is rare: a literal's rarest byte, or first
            // bytes under ~8% of text (digits: yes; e, w, f or any letter: no, the DFA leaving
            // its loop at every one costs more than reading on)
            int often = 0;
            for (int b = 0; b < 256; b++) if (p->firstmap[b]) often += re_rank((uint8_t)b);
            if (p->nprefix > 1) p->skip = true;
            else if (p->nprefix == 1) p->skip = re_rank((uint8_t)p->prefix[0]) < 80;
            else p->skip = p->has_first && often < 80;
            for (int b = 0; b < 256 && p->has_first; b++) {
                if (!p->firstmap[b] || (b > 0 && p->firstmap[b - 1])) continue;
                int e = b;
                while (e < 255 && p->firstmap[e + 1]) e++;
                if (p->nr == 6) { p->nr = 0; break; }
                p->rlo[p->nr] = (uint8_t)b; p->rhi[p->nr] = (uint8_t)e;
                memset(p->vlo[p->nr], b, 16); memset(p->vspan[p->nr], e - b, 16);
                p->nr++;
                if (e == 255) break;
            }
            // anchored: the first thing that can happen is \A
            int pc = 0;
            while (pc < p->ncode && p->code[pc].op == RE_SAVE) pc++;
            p->anchored = pc < p->ncode && p->code[pc].op == RE_ASSERT && p->code[pc].x == RE_A_BOT;
            re_bytes(p, root);
            re_teddy_build(p, root);
            re_onepass_build(p);
        }
    }
    for (int i = 0; i < ps.nall; i++) { free(ps.all[i]->kids); free(ps.all[i]); }
    free(ps.all);
    if (ps.bad || !root) { re_free_prog(p); return NULL; }
    return p;
}

// ---- the program table: a handle is an index + 1; a pattern compiles once
static re_prog **re_progs; static char **re_pats; static size_t *re_patn; static int re_nprogs, re_capprogs;
static int *re_hash; static int re_nhash;                  // open addressing: pattern -> index + 1
static int re_lock;

static uint64_t re_fnv(const char *s, size_t n) { uint64_t h = 1469598103934665603ULL; for (size_t i = 0; i < n; i++) h = (h ^ (uint8_t)s[i]) * 1099511628211ULL; return h; }
static int re_find_pat(const char *s, size_t n) {
    if (!re_nhash) return 0;
    for (uint64_t i = re_fnv(s, n) & (uint64_t)(re_nhash - 1);; i = (i + 1) & (uint64_t)(re_nhash - 1)) {
        int v = re_hash[i];
        if (!v) return 0;
        if (re_patn[v - 1] == n && !memcmp(re_pats[v - 1], s, n)) return v;
    }
}
static void re_put_pat(int v) {
    if ((re_nprogs + 1) * 2 > re_nhash) {
        int nh = re_nhash ? re_nhash * 2 : 64;
        int *h = (int *)calloc((size_t)nh, sizeof(int));
        if (!h) tern_oom();
        for (int k = 0; k < re_nprogs; k++) {
            if (k + 1 == v) continue;
            uint64_t i = re_fnv(re_pats[k], re_patn[k]) & (uint64_t)(nh - 1);
            while (h[i]) i = (i + 1) & (uint64_t)(nh - 1);
            h[i] = k + 1;
        }
        free(re_hash); re_hash = h; re_nhash = nh;
    }
    uint64_t i = re_fnv(re_pats[v - 1], re_patn[v - 1]) & (uint64_t)(re_nhash - 1);
    while (re_hash[i]) i = (i + 1) & (uint64_t)(re_nhash - 1);
    re_hash[i] = v;
}

static int64_t tern_re_compile(const Str_t *pat) {
    tern_lock(&re_lock);
    int v = re_find_pat(pat->data, (size_t)pat->len);
    tern_unlock(&re_lock);
    if (v) { tern_re_err[0] = 0; return v; }
    re_prog *p = re_build(pat->data, (size_t)pat->len);
    if (!p) return 0;
    tern_lock(&re_lock);
    v = re_find_pat(pat->data, (size_t)pat->len);          // another thread may have got here first
    if (v) { tern_unlock(&re_lock); re_free_prog(p); return v; }
    re_progs = (re_prog **)re_grow(re_progs, &re_capprogs, re_nprogs + 1, sizeof(re_prog *));
    int cap2 = re_capprogs;                                 // (the three arrays grow together)
    re_pats = (char **)realloc(re_pats, sizeof(char *) * (size_t)cap2);
    re_patn = (size_t *)realloc(re_patn, sizeof(size_t) * (size_t)cap2);
    if (!re_pats || !re_patn) tern_oom();
    char *copy = (char *)malloc((size_t)pat->len + 1);
    if (!copy) tern_oom();
    memcpy(copy, pat->data, (size_t)pat->len);
    re_progs[re_nprogs] = p; re_pats[re_nprogs] = copy; re_patn[re_nprogs] = (size_t)pat->len;
    re_nprogs++;
    re_put_pat(re_nprogs);
    v = re_nprogs;
    tern_unlock(&re_lock);
    return v;
}
static re_prog *re_get(int64_t h) {
    tern_lock(&re_lock);
    re_prog *p = h >= 1 && h <= re_nprogs ? re_progs[h - 1] : NULL;
    tern_unlock(&re_lock);
    if (!p) tern_panic(0, "re: not a compiled pattern (use re.compile)");
    return p;
}

// ---- running: the Pike VM
typedef struct { int n; int *pc; int64_t *caps; } re_list;
typedef struct {
    int cap_code, cap_save;
    re_list a, b;
    uint32_t *seen; uint32_t stamp;
    int64_t *stack; int capstack;
    int64_t *best;                        // the match found (2 * ngroups slots)
    int64_t *tmp;
    int slots_hw;                         // the most slots (tern_re_slots) the last call used
} re_scratch;
TERN_TLS(re_scratch re_sc;)
#ifdef TERN_SLOT_TLS
_Static_assert(sizeof(re_scratch) <= 128, "re_scratch must fit its space in the thread block (base.h)");
#endif
TERN_TLS(int64_t *tern_re_slots;) TERN_TLS(int tern_re_nslots;)

static void re_scratch_fit(re_prog *p) {
    int nsave = 2 * p->ngroups;
    if (p->ncode <= re_sc.cap_code && nsave <= re_sc.cap_save) return;
    int cc = p->ncode > re_sc.cap_code ? p->ncode : re_sc.cap_code, cs = nsave > re_sc.cap_save ? nsave : re_sc.cap_save;
    free(re_sc.a.pc); free(re_sc.a.caps); free(re_sc.b.pc); free(re_sc.b.caps); free(re_sc.seen); free(re_sc.best); free(re_sc.tmp);
    re_sc.a.pc = (int *)malloc(sizeof(int) * (size_t)cc); re_sc.b.pc = (int *)malloc(sizeof(int) * (size_t)cc);
    re_sc.a.caps = (int64_t *)malloc(sizeof(int64_t) * (size_t)cc * (size_t)cs); re_sc.b.caps = (int64_t *)malloc(sizeof(int64_t) * (size_t)cc * (size_t)cs);
    re_sc.seen = (uint32_t *)calloc((size_t)cc, sizeof(uint32_t)); re_sc.stamp = 0;
    re_sc.best = (int64_t *)malloc(sizeof(int64_t) * (size_t)cs); re_sc.tmp = (int64_t *)malloc(sizeof(int64_t) * (size_t)cs);
    if (!re_sc.a.pc || !re_sc.b.pc || !re_sc.a.caps || !re_sc.b.caps || !re_sc.seen || !re_sc.best || !re_sc.tmp) tern_oom();
    re_sc.cap_code = cc; re_sc.cap_save = cs;
}

static inline bool re_assert(int kind, const uint8_t *s, int64_t n, int64_t pos) {
    switch (kind) {
    case RE_A_BOT: return pos == 0;
    case RE_A_EOT: return pos == n;
    case RE_A_BOL: return pos == 0 || s[pos - 1] == '\n';
    case RE_A_EOL: return pos == n || s[pos] == '\n';
    default: {
        bool a = pos > 0 && re_word(s[pos - 1]), b = pos < n && re_word(s[pos]);
        return kind == RE_A_WORD ? a != b : a == b;
    }
    }
}

// add the thread at pc (and everything it reaches without reading a character) to l
static void re_addthread(re_prog *p, re_list *l, int pc0, int64_t *caps, int nsave, const uint8_t *s, int64_t n, int64_t pos) {
    int64_t *st = re_sc.stack;
    int top = 0;
    #define RE_PUSH(a, b) do { if (top + 2 > re_sc.capstack) { re_sc.capstack = re_sc.capstack ? re_sc.capstack * 2 : 256; re_sc.stack = (int64_t *)realloc(re_sc.stack, sizeof(int64_t) * (size_t)re_sc.capstack); if (!re_sc.stack) tern_oom(); st = re_sc.stack; } st[top++] = (a); st[top++] = (b); } while (0)
    RE_PUSH(pc0, -1);
    while (top > 0) {
        int64_t b = st[--top], a = st[--top];
        if (b >= 0) { caps[a] = b; continue; }          // restore a capture slot
        if (b == -2) { caps[a] = -1; continue; }         // (restore to "unset")
        int pc = (int)a;
        if (re_sc.seen[pc] == re_sc.stamp) continue;
        re_sc.seen[pc] = re_sc.stamp;
        re_inst *in = &p->code[pc];
        switch (in->op) {
        case RE_JMP: RE_PUSH(in->x, -1); break;
        case RE_SPLIT: RE_PUSH(in->y, -1); RE_PUSH(in->x, -1); break;
        case RE_SAVE:
            if (in->x < nsave) { int64_t old = caps[in->x]; RE_PUSH(in->x, old >= 0 ? old : -2); caps[in->x] = pos; }
            RE_PUSH(pc + 1, -1);
            break;
        case RE_ASSERT: if (re_assert(in->x, s, n, pos)) RE_PUSH(pc + 1, -1); break;
        default:
            l->pc[l->n] = pc;
            if (nsave) memcpy(l->caps + (size_t)l->n * (size_t)nsave, caps, sizeof(int64_t) * (size_t)nsave);
            l->n++;
        }
    }
    #undef RE_PUSH
}

// mode 0: the leftmost-first match at or after `at` (captures in best); 1: the same but only
// a match that ends at the end of the text, starting at `at` (full); 2: just whether one exists
static bool re_run(re_prog *p, const uint8_t *s, int64_t n, int64_t at, int mode, int nsave) {
    re_scratch_fit(p);
    re_list *cl = &re_sc.a, *nl = &re_sc.b;
    cl->n = 0;
    bool matched = false;
    bool only_start = mode == 1 || mode == 3 || p->anchored;
    int64_t *seed = re_sc.tmp;
    if (++re_sc.stamp == 0) { memset(re_sc.seen, 0, sizeof(uint32_t) * (size_t)re_sc.cap_code); re_sc.stamp = 1; }
    for (int64_t pos = at;;) {
        if (!matched && (pos == at || !only_start)) {
            if (cl->n == 0 && !only_start) {                 // nothing running: skip to a possible start
                if (p->nprefix > 1) {
                    const void *f = pos < n ? memmem(s + pos, (size_t)(n - pos), p->prefix, (size_t)p->nprefix) : NULL;
                    if (!f) return false;
                    pos = (const uint8_t *)f - s;
                } else if (p->has_first) {
                    if (p->nprefix == 1) {
                        const void *f = pos < n ? memchr(s + pos, (uint8_t)p->prefix[0], (size_t)(n - pos)) : NULL;
                        if (!f) return false;
                        pos = (const uint8_t *)f - s;
                    } else {
                        while (pos < n && !((p->first[s[pos] >> 3] >> (s[pos] & 7)) & 1)) pos++;
                        if (pos >= n) return false;
                    }
                }
            }
            if (cl->n == 0 && ++re_sc.stamp == 0) { memset(re_sc.seen, 0, sizeof(uint32_t) * (size_t)re_sc.cap_code); re_sc.stamp = 1; }
            for (int i = 0; i < nsave; i++) seed[i] = -1;
            re_addthread(p, cl, 0, seed, nsave, s, n, pos);
        }
        if (cl->n == 0) {                     // nothing can match from here: try the next start
            if (matched || only_start || pos >= n) break;
            int32_t skip;
            pos += re_dec(s + pos, s + n, &skip);
            continue;
        }
        int32_t cp = -1; int w = 0;
        if (pos < n) w = re_dec(s + pos, s + n, &cp);
        if (++re_sc.stamp == 0) { memset(re_sc.seen, 0, sizeof(uint32_t) * (size_t)re_sc.cap_code); re_sc.stamp = 1; }
        nl->n = 0;
        for (int i = 0; i < cl->n; i++) {
            int pc = cl->pc[i];
            re_inst *in = &p->code[pc];
            int64_t *caps = cl->caps + (size_t)i * (size_t)nsave;
            bool ok = false;
            switch (in->op) {
            case RE_MATCH:
                if (mode == 1 && pos != n) continue;
                if (mode == 2) return true;
                memcpy(re_sc.best, caps, sizeof(int64_t) * (size_t)nsave);
                matched = true;
                i = cl->n;                                    // lower-priority threads lose
                continue;
            case RE_CHAR: ok = cp >= 0 && (in->fold ? re_lower(cp) == in->x : cp == in->x); break;
            case RE_ANY: ok = cp >= 0 && cp != '\n'; break;
            case RE_ANYNL: ok = cp >= 0; break;
            case RE_CLASS: ok = cp >= 0 && re_class_has(&p->cls[in->x], cp); break;
            }
            if (ok) re_addthread(p, nl, pc + 1, caps, nsave, s, n, pos + w);
        }
        re_list *t = cl; cl = nl; nl = t;
        if (pos >= n) break;                  // (MATCHes at the end were seen in this round)
        pos += w;
        if (cl->n == 0 && (matched || only_start)) break;
    }
    return matched;
}

// ---- the bounded backtracker: groups for a match already known to span s[st..e]
// Depth first in priority order, never visiting an (instruction, position) twice, so linear;
// used when that visited set is small (a short match), else the VM.
TERN_TLS(uint64_t *re_bt_seen;) TERN_TLS(size_t re_bt_capseen;)
TERN_TLS(int64_t *re_bt_jobs;) TERN_TLS(size_t re_bt_capjobs;)
enum { RE_BT_MAX_BITS = 256 * 1024 };
static bool re_backtrack(re_prog *p, const uint8_t *s, int64_t n, int64_t st, int64_t e, int nsave, int64_t *out) {
    size_t width = (size_t)(e - st + 1), bits = (size_t)p->ncode * width, words = (bits + 63) / 64;
    if (words > re_bt_capseen) { free(re_bt_seen); re_bt_capseen = words; re_bt_seen = (uint64_t *)malloc(sizeof(uint64_t) * words); if (!re_bt_seen) tern_oom(); }
    memset(re_bt_seen, 0, sizeof(uint64_t) * words);
    int64_t *caps = re_sc.tmp;                              // (sized by re_scratch_fit)
    for (int i = 0; i < nsave; i++) caps[i] = -1;
    size_t top = 0;
    #define RE_BT_PUSH(a, b, c) do { if (top + 3 > re_bt_capjobs) { re_bt_capjobs = re_bt_capjobs ? re_bt_capjobs * 2 : 768; re_bt_jobs = (int64_t *)realloc(re_bt_jobs, sizeof(int64_t) * re_bt_capjobs); if (!re_bt_jobs) tern_oom(); } re_bt_jobs[top++] = (a); re_bt_jobs[top++] = (b); re_bt_jobs[top++] = (c); } while (0)
    RE_BT_PUSH(0, st, -1);                                   // (pc, pos, -1): explore; (slot, value, -2): restore
    while (top > 0) {
        int64_t kind = re_bt_jobs[--top], b = re_bt_jobs[--top], a = re_bt_jobs[--top];
        if (kind == -2) { caps[a] = b; continue; }
        int pc = (int)a;
        int64_t pos = b;
        for (;;) {
            size_t bit = (size_t)pc * width + (size_t)(pos - st);
            if (re_bt_seen[bit >> 6] & (1ULL << (bit & 63))) break;
            re_bt_seen[bit >> 6] |= 1ULL << (bit & 63);
            re_inst *in = &p->code[pc];
            if (in->op == RE_CHAR || in->op == RE_ANY || in->op == RE_ANYNL || in->op == RE_CLASS) {
                if (pos >= e) break;
                int32_t cp;
                int w = re_dec(s + pos, s + n, &cp);
                if (pos + w > e) break;
                bool ok = in->op == RE_CHAR ? (in->fold ? re_lower(cp) == in->x : cp == in->x)
                        : in->op == RE_ANY ? cp != '\n' : in->op == RE_ANYNL ? true : re_class_has(&p->cls[in->x], cp);
                if (!ok) break;
                pc++; pos += w;
                continue;
            }
            if (in->op == RE_SPLIT) { RE_BT_PUSH(in->y, pos, -1); pc = in->x; continue; }
            if (in->op == RE_JMP) { pc = in->x; continue; }
            if (in->op == RE_SAVE) {
                if (in->x < nsave) { RE_BT_PUSH(in->x, caps[in->x], -2); caps[in->x] = pos; }
                pc++;
                continue;
            }
            if (in->op == RE_ASSERT) { if (!re_assert(in->x, s, n, pos)) break; pc++; continue; }
            // RE_MATCH: the first one reached is the highest priority
            memcpy(out, caps, sizeof(int64_t) * (size_t)nsave);
            return true;
        }
    }
    #undef RE_BT_PUSH
    return false;
}

// ---- the one-pass walk: groups for a match already known to span s[st..e), when the program
// is one-pass (see re_onepass_build): each SPLIT takes the branch the next byte belongs to (at
// e: the one that can end), so the only way through is the match's. false: it didn't get
// there (the caller falls back to the backtracker)
static bool re_onepass(re_prog *p, const uint8_t *s, int64_t n, int64_t st, int64_t e, int nsave, int64_t *out) {
    if (p->fixoff) {
        if (e - st != p->fixlen) return false;
        for (int i = 0; i < nsave; i++) out[i] = p->fixoff[i] < 0 ? -1 : st + p->fixoff[i];
        return true;
    }
    for (int i = 0; i < nsave; i++) out[i] = -1;
    int pc = 0, idle = 0;                                    // idle: steps since the last character
    int64_t pos = st;
    for (;;) {
        re_inst *in = &p->code[pc];
        switch (in->op) {
        case RE_SAVE: if (in->x < nsave) out[in->x] = pos; pc++; break;
        case RE_JMP: pc = in->x; break;
        case RE_SPLIT: {
            int b = pos < e ? s[pos] : 256;
            pc = (p->onepass[pc][b >> 3] >> (b & 7)) & 1 ? in->x : in->y;
            break;
        }
        case RE_ASSERT: if (!re_assert(in->x, s, n, pos)) return false; pc++; break;
        case RE_MATCH: return pos == e;
        default: {
            if (pos >= e) return false;
            int32_t cp; int w;
            if (s[pos] < 0x80) { cp = s[pos]; w = 1; } else w = re_dec(s + pos, s + n, &cp);
            if (pos + w > e) return false;
            bool ok = in->op == RE_CHAR ? (in->fold ? re_lower(cp) == in->x : cp == in->x)
                    : in->op == RE_ANY ? cp != '\n' : in->op == RE_ANYNL ? true : re_class_has(&p->cls[in->x], cp);
            if (!ok) return false;
            pc++; pos += w; idle = -1;
        }
        }
        if (++idle > p->ncode) return false;                // (a loop that reads nothing)
    }
}

// ---- the lazy DFA
// A state is an ordered list of byte-program instructions waiting for the next byte, plus
// what the last byte was (a word character, a newline, or none: the edge of the text).
// Following a byte first expands the list (jumps, splits and assertions, which can see the
// previous and next byte) in priority order, then keeps the instructions that accept the
// byte. A MATCH reached while expanding means a match ends before that byte; in
// leftmost-first mode everything of lower priority is dropped there. Transitions are
// computed the first time they're used and cached per thread; a cache that grows past its
// limit is cleared, and a search that clears it too often finishes in the VM.
enum { RE_CTX_WORD = 1, RE_CTX_NL = 2, RE_CTX_EDGE = 4, RE_CTX_CONT = 8 };   // CONT: a UTF-8 continuation byte
// a transition: the next state's id times the row width (so the hot loop just adds the byte's
// class), RE_MBIT if a match ends before the byte, RE_SBIT if the next state needs a look
// (dead, or idle: where the prefilter can jump ahead)
enum { RE_DEAD = 0, RE_MBIT = 1 << 30, RE_SBIT = 1 << 29, RE_IDMASK = (1 << 29) - 1, RE_MAX_STATES = 4096 };
typedef struct { int off, n; uint8_t ctx; } re_dstate;
typedef struct {
    re_binst *code; int ncode; bool cut, rev, mark_idle;   // mark_idle: flag entering the idle state
    int stride;                            // classes + 1 (end of text)
    re_dstate *st; int nst, capst;
    int *pool; int npool, cappool;
    int32_t *trans; int captrans;          // nst * stride; -1 = not computed
    int *ht; int nht;                      // state lookup: open addressing, id + 1
    int starts[16];                        // the start state for each context (0: not made)
    int start_pc[16];                      // ... and the pc each was made for (see re_dfa_start)
    int clears;
} re_dfa;
typedef struct { re_dfa f, l, r, i; bool made; } re_dfas;   // forward first, forward longest (full), reverse, inner prefix
TERN_TLS(re_dfas **re_tl;) TERN_TLS(int re_ntl;)
TERN_TLS(int *re_dstack;) TERN_TLS(int re_capdstack;)
TERN_TLS(uint32_t *re_dseen;) TERN_TLS(uint32_t re_dstamp;) TERN_TLS(int re_capdseen;)
TERN_TLS(int *re_dnext;) TERN_TLS(int re_capdnext;)

static uint64_t re_state_hash(uint8_t ctx, const int *pcs, int n) {
    uint64_t h = 1469598103934665603ULL ^ ctx;
    for (int i = 0; i < n; i++) h = (h ^ (uint64_t)(uint32_t)pcs[i]) * 1099511628211ULL;
    return h;
}
static void re_dfa_reset(re_dfa *d) {
    d->nst = 0; d->npool = 0;
    memset(d->ht, 0, sizeof(int) * (size_t)d->nht);
    memset(d->starts, 0, sizeof d->starts);
    // state 0: dead (no instructions)
    d->st = (re_dstate *)re_grow(d->st, &d->capst, 1, sizeof(re_dstate));
    d->st[0] = (re_dstate){ 0, 0, 0 };
    d->trans = (int32_t *)re_grow(d->trans, &d->captrans, d->stride, sizeof(int32_t));
    for (int k = 0; k < d->stride; k++) d->trans[k] = RE_DEAD;
    d->nst = 1;
}
static void re_dfa_init(re_dfa *d, re_binst *code, int ncode, int nclass, bool cut, bool rev) {
    memset(d, 0, sizeof *d);
    d->code = code; d->ncode = ncode; d->cut = cut; d->rev = rev; d->stride = nclass + 1;
    d->nht = 1024;
    d->ht = (int *)calloc((size_t)d->nht, sizeof(int));
    if (!d->ht) tern_oom();
    re_dfa_reset(d);
}
static int re_dfa_state(re_dfa *d, uint8_t ctx, const int *pcs, int n) {
    uint64_t h = re_state_hash(ctx, pcs, n);
    for (uint64_t i = h & (uint64_t)(d->nht - 1);; i = (i + 1) & (uint64_t)(d->nht - 1)) {
        int v = d->ht[i];
        if (!v) break;
        re_dstate *x = &d->st[v - 1];
        if (x->ctx == ctx && x->n == n && !memcmp(d->pool + x->off, pcs, sizeof(int) * (size_t)n)) return v - 1;
    }
    if (n == 0) return RE_DEAD;
    int id = d->nst++;
    d->st = (re_dstate *)re_grow(d->st, &d->capst, d->nst, sizeof(re_dstate));
    d->pool = (int *)re_grow(d->pool, &d->cappool, d->npool + n, sizeof(int));
    memcpy(d->pool + d->npool, pcs, sizeof(int) * (size_t)n);
    d->st[id] = (re_dstate){ d->npool, n, ctx };
    d->npool += n;
    d->trans = (int32_t *)re_grow(d->trans, &d->captrans, d->nst * d->stride, sizeof(int32_t));
    for (int k = 0; k < d->stride; k++) d->trans[id * d->stride + k] = -1;
    if (d->nst * 2 > d->nht) {                                // grow the lookup table
        int nh = d->nht * 2;
        int *ht = (int *)calloc((size_t)nh, sizeof(int));
        if (!ht) tern_oom();
        for (int k = 1; k < d->nst; k++) {
            re_dstate *x = &d->st[k];
            uint64_t j = re_state_hash(x->ctx, d->pool + x->off, x->n) & (uint64_t)(nh - 1);
            while (ht[j]) j = (j + 1) & (uint64_t)(nh - 1);
            ht[j] = k + 1;
        }
        free(d->ht); d->ht = ht; d->nht = nh;
    } else {
        uint64_t j = h & (uint64_t)(d->nht - 1);
        while (d->ht[j]) j = (j + 1) & (uint64_t)(d->nht - 1);
        d->ht[j] = id + 1;
    }
    return id;
}
static inline uint8_t re_ctx_of(int b) { return b < 0 ? RE_CTX_EDGE : (uint8_t)((re_word(b) ? RE_CTX_WORD : 0) | (b == '\n' ? RE_CTX_NL : 0) | (b >= 0x80 && b < 0xC0 ? RE_CTX_CONT : 0)); }
// (rev: scanning backwards, so ctx is the byte after the position and next the one before)
static inline bool re_bassert(int kind, uint8_t ctx, int next, bool rev) {
    switch (kind) {
    case RE_A_BOT: return ctx & RE_CTX_EDGE;
    case RE_A_EOT: return next < 0;
    case RE_A_BOL: return (ctx & (RE_CTX_EDGE | RE_CTX_NL)) != 0;
    case RE_A_EOL: return next < 0 || next == '\n';
    default: {
        bool a = ctx & RE_CTX_WORD, b = next >= 0 && re_word(next);
        if (kind == RE_A_WORD) return a != b;
        // \B holds between two non-word bytes, which includes the middle of a character: the
        // VM only stops at character boundaries, so neither may this
        if (rev ? (ctx & RE_CTX_CONT) != 0 : (next >= 0x80 && next < 0xC0)) return false;
        return a == b;
    }
    }
}
// the transition from state id on byte b (-1: the end of the text): next id | RE_MBIT if a
// match ends before b
static int32_t re_dfa_step(re_dfa *d, int id, int b) {
    re_dstate st = d->st[id];
    if (re_capdseen < d->ncode) {
        free(re_dseen);
        re_capdseen = d->ncode;
        re_dseen = (uint32_t *)calloc((size_t)re_capdseen, sizeof(uint32_t)); re_dstamp = 0;
        if (!re_dseen) tern_oom();
    }
    if (++re_dstamp == 0) { memset(re_dseen, 0, sizeof(uint32_t) * (size_t)re_capdseen); re_dstamp = 1; }
    if (re_capdnext < d->ncode + 1) { re_capdnext = d->ncode + 1; re_dnext = (int *)realloc(re_dnext, sizeof(int) * (size_t)re_capdnext); if (!re_dnext) tern_oom(); }
    int nn = 0;
    bool matched = false;
    int top = 0;
    for (int e = 0; e < st.n && !(matched && d->cut); e++) {
        if (top + 2 > re_capdstack) { re_capdstack = re_capdstack ? re_capdstack * 2 : 256; re_dstack = (int *)realloc(re_dstack, sizeof(int) * (size_t)re_capdstack); if (!re_dstack) tern_oom(); }
        re_dstack[top++] = d->pool[st.off + e];
        while (top > 0) {
            int pc = re_dstack[--top];
            if (re_dseen[pc] == re_dstamp) continue;
            re_dseen[pc] = re_dstamp;
            re_binst *in = &d->code[pc];
            switch (in->op) {
            case B_JMP: re_dstack[top++] = in->x; break;
            case B_SPLIT:
                if (top + 2 > re_capdstack) { re_capdstack *= 2; re_dstack = (int *)realloc(re_dstack, sizeof(int) * (size_t)re_capdstack); if (!re_dstack) tern_oom(); }
                re_dstack[top++] = in->y; re_dstack[top++] = in->x;
                break;
            case B_ASSERT: if (re_bassert(in->x, st.ctx, b, d->rev)) re_dstack[top++] = pc + 1; break;
            case B_MATCH:
                matched = true;
                if (d->cut) top = 0;                  // lower priority threads lose
                break;
            case B_BYTE: if (b >= in->lo && b <= in->hi) re_dnext[nn++] = pc + 1; break;
            }
            if (top + 1 > re_capdstack) { re_capdstack *= 2; re_dstack = (int *)realloc(re_dstack, sizeof(int) * (size_t)re_capdstack); if (!re_dstack) tern_oom(); }
        }
    }
    int next = b < 0 ? RE_DEAD : re_dfa_state(d, re_ctx_of(b), re_dnext, nn);
    bool special = next == RE_DEAD || (d->mark_idle && nn == 1 && re_dnext[0] == 2);
    return next | (matched ? RE_MBIT : 0) | (special ? RE_SBIT : 0);
}
__attribute__((noinline)) static int32_t re_dfa_fill(re_dfa *d, int id, int b, int k) {
    int32_t t = re_dfa_step(d, id, b);
    t = (int32_t)(((t & RE_IDMASK) * d->stride) | (t & (RE_MBIT | RE_SBIT)));
    d->trans[id * d->stride + k] = t;           // (d->trans may have moved: index it again)
    return t;
}
static inline int32_t re_dfa_trans(re_dfa *d, const re_prog *p, int id, int b) {
    int k = b < 0 ? d->stride - 1 : p->bcls[b];
    int32_t t = d->trans[id * d->stride + k];
    return t >= 0 ? t : re_dfa_fill(d, id, b, k);
}
static re_dfas *re_dfas_of(int64_t h, re_prog *p) {
    if (re_ntl < h) {
        int n = (int)h + 16;
        re_tl = (re_dfas **)realloc(re_tl, sizeof(re_dfas *) * (size_t)n);
        if (!re_tl) tern_oom();
        for (int i = re_ntl; i < n; i++) re_tl[i] = NULL;
        re_ntl = n;
    }
    re_dfas *x = re_tl[h - 1];
    if (!x) {
        x = (re_dfas *)calloc(1, sizeof(re_dfas));
        if (!x) tern_oom();
        re_dfa_init(&x->f, p->bcode, p->nbcode, p->nbcls, true, false);
        x->f.mark_idle = !p->anchored && p->skip;         // (only worth a look with a prefilter)
        re_dfa_init(&x->l, p->bcode, p->nbcode, p->nbcls, false, false);
        re_dfa_init(&x->r, p->rcode, p->nrcode, p->nbcls, false, true);
        if (p->inner) re_dfa_init(&x->i, p->icode, p->nicode, p->nbcls, false, true);
        re_tl[h - 1] = x;
    }
    return x;
}
// (the forward DFA starts both unanchored searches, at pc 2, and anchored ones, at bstart: a
// start state is kept with the pc it was made for, or one would be taken for the other)
static int re_dfa_start(re_dfa *d, int pc, uint8_t ctx) {
    int slot = ctx & 15;
    if (d->starts[slot] && d->start_pc[slot] == pc) return d->starts[slot];
    int id = re_dfa_state(d, ctx, &pc, 1);
    d->starts[slot] = id;
    d->start_pc[slot] = pc;
    return id;
}
// clear a cache that has grown too big; false if this search has cleared it too often
static bool re_dfa_clear(re_dfa *d, int *id);
static inline bool re_dfa_room(re_dfa *d, int *id) { return d->nst < RE_MAX_STATES || re_dfa_clear(d, id); }
__attribute__((noinline)) static bool re_dfa_clear(re_dfa *d, int *id) {
    if (++d->clears > 3) return false;
    re_dstate keep = d->st[*id];
    int n = keep.n;
    int *pcs = (int *)malloc(sizeof(int) * (size_t)(n ? n : 1));
    if (!pcs) tern_oom();
    memcpy(pcs, d->pool + keep.off, sizeof(int) * (size_t)n);
    re_dfa_reset(d);
    *id = re_dfa_state(d, keep.ctx, pcs, n);
    free(pcs);
    return true;
}

// where needle occurs in hay[0..n), looking for its rarest byte with memchr (SIMD in libc)
static const uint8_t *re_memmem(const uint8_t *hay, int64_t n, const char *needle, int m, int rare) {
    if (m == 0) return hay;
    const uint8_t *end = hay + n, *p = hay + rare;
    uint8_t r = (uint8_t)needle[rare];
    while (p < end) {
        const uint8_t *q = (const uint8_t *)memchr(p, r, (size_t)(end - p));
        if (!q) return NULL;
        const uint8_t *c = q - rare;
        if (c + m <= end && !memcmp(c, needle, (size_t)m)) return c;
        p = q + 1;
    }
    return NULL;
}

// ---- Teddy: where one of a few strings may start, 16 bytes at a time
// Each string is in one of 8 buckets (a bit). For each of the first tk bytes of the strings,
// two 16-entry tables map a byte's low and high nibble to the buckets that allow that nibble
// there; a vector table lookup (a shuffle) of each nibble of 16 text bytes, ANDed over the tk
// positions, leaves the buckets whose strings may start at each byte. That over-approximates
// (nibbles are checked apart), so each hit is then checked, or handed on as a place to look.
#if defined(__ARM_NEON)
#include <arm_neon.h>
typedef uint8x16_t re_v;
#define RE_VLOAD(p) vld1q_u8(p)
#define RE_VLOOK(t, v) vandq_u8(vqtbl1q_u8(t##lo, vandq_u8(v, vdupq_n_u8(15))), vqtbl1q_u8(t##hi, vshrq_n_u8(v, 4)))
#define RE_VAND(a, b) vandq_u8(a, b)
#define RE_VBITS(m) vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(vtstq_u8(m, m)), 4)), 0)
#define RE_VSTORE(p, m) vst1q_u8(p, m)
#define RE_VSHIFT 2                                       // (4 mask bits per byte)
#elif defined(__SSSE3__)
#include <tmmintrin.h>
typedef __m128i re_v;
#define RE_VLOAD(p) _mm_loadu_si128((const __m128i *)(p))
#define RE_VLOOK(t, v) _mm_and_si128(_mm_shuffle_epi8(t##lo, _mm_and_si128(v, _mm_set1_epi8(15))), _mm_shuffle_epi8(t##hi, _mm_and_si128(_mm_srli_epi16(v, 4), _mm_set1_epi8(15))))
#define RE_VAND(a, b) _mm_and_si128(a, b)
#define RE_VBITS(m) (uint64_t)(_mm_movemask_epi8(_mm_cmpeq_epi8(m, _mm_setzero_si128())) ^ 0xFFFF)
#define RE_VSTORE(p, m) _mm_storeu_si128((__m128i *)(p), m)
#define RE_VSHIFT 0
#elif defined(__wasm_simd128__)
#include <wasm_simd128.h>
typedef v128_t re_v;
#define RE_VLOAD(p) wasm_v128_load(p)
#define RE_VLOOK(t, v) wasm_v128_and(wasm_i8x16_swizzle(t##lo, wasm_v128_and(v, wasm_i8x16_splat(15))), wasm_i8x16_swizzle(t##hi, wasm_u8x16_shr(v, 4)))
#define RE_VAND(a, b) wasm_v128_and(a, b)
#define RE_VBITS(m) (uint64_t)wasm_i8x16_bitmask(wasm_i8x16_ne(m, wasm_i8x16_splat(0)))
#define RE_VSTORE(p, m) wasm_v128_store(p, m)
#define RE_VSHIFT 0
#endif

// is string l at s[j..n): its end, or -1
static inline int64_t re_lit_at(const re_lit *l, const uint8_t *s, int64_t n, int64_t j) {
    if (l->n > n - j) return -1;
    int k = 0;
    for (; k + 8 <= l->n; k += 8) {
        uint64_t t, m, b;
        memcpy(&t, s + j + k, 8); memcpy(&m, l->m + k, 8); memcpy(&b, l->b + k, 8);
        if ((t | m) != b) return -1;
    }
    for (; k < l->n; k++) if ((s[j + k] | l->m[k]) != l->b[k]) return -1;
    return j + l->n;
}
// the first string (in priority order) of the buckets in `bits` at s[j..): its end, or -1
static inline int64_t re_lits_at(const re_prog *p, const uint8_t *s, int64_t n, int64_t j, unsigned bits) {
    for (int i = 0; i < p->nlits; i++) {
        if (!((bits >> (i & 7)) & 1)) continue;
        int64_t e = re_lit_at(&p->lits[i], s, n, j);
        if (e >= 0) return e;
    }
    return -1;
}
// from i: the first place one of the strings may start (verify: the first where one does, its
// end in *end; the leftmost-first match, as the strings are tried in priority order). n: none
__attribute__((always_inline)) static inline int64_t re_teddy_k(const re_prog *p, const uint8_t *s, int64_t n, int64_t i, bool verify, int64_t *end, const int k) {
#ifdef RE_VSHIFT
    re_v t0lo = RE_VLOAD(p->tlo[0]), t0hi = RE_VLOAD(p->thi[0]), t1lo = RE_VLOAD(p->tlo[1]), t1hi = RE_VLOAD(p->thi[1]);
    re_v t2lo = RE_VLOAD(p->tlo[2]), t2hi = RE_VLOAD(p->thi[2]);
    while (i + 16 + k - 1 <= n) {
        re_v m = RE_VLOOK(t0, RE_VLOAD(s + i));
        if (k > 1) m = RE_VAND(m, RE_VLOOK(t1, RE_VLOAD(s + i + 1)));
        if (k > 2) m = RE_VAND(m, RE_VLOOK(t2, RE_VLOAD(s + i + 2)));
        uint64_t bits = RE_VBITS(m);
        if (__builtin_expect(bits != 0, 0)) {
            uint8_t mv[16];
            RE_VSTORE(mv, m);
            do {
                int lane = __builtin_ctzll(bits) >> RE_VSHIFT;
                if (!verify) return i + lane;
                int64_t e = re_lits_at(p, s, n, i + lane, mv[lane]);
                if (e >= 0) { *end = e; return i + lane; }
                bits &= ~((((uint64_t)1 << (1 << RE_VSHIFT)) - 1) << (lane << RE_VSHIFT));
            } while (bits);
        }
        i += 16;
    }
#endif
    for (; i + k <= n; i++) {                              // (the tail, or no vectors)
        unsigned b = p->tb[0][s[i]];
        if (k > 1) b &= p->tb[1][s[i + 1]];
        if (k > 2) b &= p->tb[2][s[i + 2]];
        if (!b) continue;
        if (!verify) return i;
        int64_t e = re_lits_at(p, s, n, i, b);
        if (e >= 0) { *end = e; return i; }
    }
    return n;
}
__attribute__((noinline)) static int64_t re_teddy(const re_prog *p, const uint8_t *s, int64_t n, int64_t i, bool verify, int64_t *end) {
    switch (p->tk) {
    case 1: return re_teddy_k(p, s, n, i, verify, end, 1);
    case 2: return re_teddy_k(p, s, n, i, verify, end, 2);
    default: return re_teddy_k(p, s, n, i, verify, end, 3);
    }
}
// the pattern is a few strings (lits_exact): the first match at or after `at`
__attribute__((noinline)) static bool re_lits_find(const re_prog *p, const uint8_t *s, int64_t n, int64_t at, int64_t *out) {
    int64_t e = -1, st = at < n ? re_teddy(p, s, n, at, true, &e) : n;
    if (st >= n) return false;
    out[0] = st; out[1] = e;
    return true;
}
// where a match could begin at or after i (n: nowhere)
static int64_t re_prefilter(re_prog *p, const uint8_t *s, int64_t n, int64_t i) {
    if (p->nprefix > 1) {
        const uint8_t *f = re_memmem(s + i, n - i, p->prefix, p->nprefix, p->rare);
        return f ? f - s : n;
    }
    if (p->nprefix == 1) {
        const void *f = memchr(s + i, (uint8_t)p->prefix[0], (size_t)(n - i));
        return f ? (const uint8_t *)f - s : n;
    }
    if (p->nr > 0) {                                        // 16 bytes at a time
        typedef uint8_t v16 __attribute__((vector_size(16)));
        const v16 *lo = (const v16 *)p->vlo, *span = (const v16 *)p->vspan;
        int nr = p->nr;
        while (i + 16 <= n) {
            v16 x, hit = { 0 };
            memcpy(&x, s + i, 16);
            for (int k = 0; k < nr; k++) hit |= (v16)((v16)(x - lo[k]) <= span[k]);
            uint64_t a, b;
            memcpy(&a, &hit, 8); memcpy(&b, (char *)&hit + 8, 8);
            if (a) return i + __builtin_ctzll(a) / 8;
            if (b) return i + 8 + __builtin_ctzll(b) / 8;
            i += 16;
        }
    }
    if (p->teddy) return re_teddy(p, s, n, i, false, NULL);
    while (i < n && !p->firstmap[s[i]]) i++;
    return i;
}
static inline bool re_idle(re_dfa *d, int id) { return d->st[id].n == 1 && d->pool[d->st[id].off] == 2; }

// forward, leftmost-first: where the first match at or after `at` ends (-1: none; -2: the
// DFA gave up). quick: stop at the first match of any kind (for test)
static int64_t re_dfa_scan(re_prog *p, re_dfas *x, const uint8_t *s, int64_t n, int64_t at, bool quick, bool anchored);
static int64_t re_dfa_end(re_prog *p, re_dfas *x, const uint8_t *s, int64_t n, int64_t at, bool quick) {
    if (p->anchored && at > 0) return -1;
    return re_dfa_scan(p, x, s, n, at, quick, p->anchored);
}
// (anchored: only a match starting at `at`)
static int64_t re_dfa_scan(re_prog *p, re_dfas *x, const uint8_t *s, int64_t n, int64_t at, bool quick, bool anchored) {
    re_dfa *d = &x->f;
    d->clears = 0;
    // unanchored: start at the JMP that closes the (?s:.)*? loop (pc 2), which is also the
    // state the loop returns to after a byte where nothing started: "idle"
    int pc = anchored ? p->bstart : 2;
    int id = re_dfa_start(d, pc, at == 0 ? RE_CTX_EDGE : re_ctx_of(s[at - 1]));
    int64_t last = -1, i = at;
    const uint8_t *cls = p->bcls;
    const int stride = d->stride;
    bool skip = !anchored && p->skip;
    for (;;) {
        if (skip && i < n && re_idle(d, id)) {                // jump to where a match could begin
            int64_t j = re_prefilter(p, s, n, i);
            if (j >= n) return last;                           // (a match needs one of those bytes)
            if (j > i) { i = j; id = re_dfa_start(d, pc, re_ctx_of(s[i - 1])); }
        }
        const int32_t *T = d->trans;
        int32_t off = id * stride;
        while (i < n) {                                        // the hot loop: known transitions
            int32_t t = T[off + cls[s[i]]];
            if (t < 0 || (t & (RE_MBIT | RE_SBIT))) {         // (one test on the common path)
                if (t < 0 || (t & RE_SBIT) || quick) break;
                last = i;                                      // a match ends here: note it, go on
                t &= RE_IDMASK;                                // (in a repeated tail, like an
            }                                                  // email's domain, every byte)
            off = t;
            i++;
        }
        id = off / stride;
        int b = i < n ? s[i] : -1;
        int32_t t = re_dfa_trans(d, p, id, b);
        if (t & RE_MBIT) { last = i; if (quick) return i; }
        id = (t & RE_IDMASK) / stride;
        if (id == RE_DEAD || b < 0) return last;
        i++;
        if (!re_dfa_room(d, &id)) return -2;
    }
}
// anchored at `at`, longest: does the whole of s[at..] match (1), not (0), or gave up (-2)
static int re_dfa_full(re_prog *p, re_dfas *x, const uint8_t *s, int64_t n, int64_t at) {
    re_dfa *d = &x->l;
    d->clears = 0;
    int id = re_dfa_start(d, p->bstart, at == 0 ? RE_CTX_EDGE : re_ctx_of(s[at - 1]));
    int64_t i = at;
    const uint8_t *cls = p->bcls;
    const int stride = d->stride;
    for (;;) {
        const int32_t *T = d->trans;
        int32_t off = id * stride;
        while (i < n) {
            int32_t t = T[off + cls[s[i]]];
            if (t < 0 || (t & RE_SBIT)) break;
            off = t & RE_IDMASK;
            i++;
        }
        id = off / stride;
        int b = i < n ? s[i] : -1;
        int32_t t = re_dfa_trans(d, p, id, b);
        if (b < 0) return (t & RE_MBIT) ? 1 : 0;
        id = (t & RE_IDMASK) / stride;
        if (id == RE_DEAD) return 0;
        i++;
        if (!re_dfa_room(d, &id)) return -2;
    }
}
// reverse from `end`, longest: the smallest start >= at of a match ending at end (-2: gave up)
static int64_t re_dfa_back(re_prog *p, re_dfa *d, const uint8_t *s, int64_t n, int64_t at, int64_t end);
static int64_t re_dfa_start_of(re_prog *p, re_dfas *x, const uint8_t *s, int64_t n, int64_t at, int64_t end) {
    return re_dfa_back(p, &x->r, s, n, at, end);
}
static int64_t re_dfa_back(re_prog *p, re_dfa *d, const uint8_t *s, int64_t n, int64_t at, int64_t end) {
    d->clears = 0;
    int id = re_dfa_start(d, 0, end == n ? RE_CTX_EDGE : re_ctx_of(s[end]));
    int64_t best = -1, i = end;
    const uint8_t *cls = p->bcls;
    const int stride = d->stride;
    for (;;) {
        const int32_t *T = d->trans;
        int32_t off = id * stride;
        while (i > at) {
            int32_t t = T[off + cls[s[i - 1]]];
            if (t < 0 || (t & (RE_MBIT | RE_SBIT))) {         // (one test on the common path)
                if (t < 0 || (t & RE_SBIT)) break;
                best = i;                                      // a match starts here: note it, go on
                t &= RE_IDMASK;
            }
            off = t;
            i--;
        }
        id = off / stride;
        int b = i > 0 ? s[i - 1] : -1;
        int32_t t = re_dfa_trans(d, p, id, b);
        if (t & RE_MBIT) best = i;
        if (i <= at || b < 0) return best;
        id = (t & RE_IDMASK) / stride;
        if (id == RE_DEAD) return best;
        i--;
        if (!re_dfa_room(d, &id)) return -2;
    }
}
// is s valid UTF-8 (8 ASCII bytes at a time)
static bool re_utf8_ok(const uint8_t *s, int64_t n) {
    int64_t i = 0;
    while (i < n) {
        if (i + 8 <= n) {
            uint64_t w;
            memcpy(&w, s + i, 8);
            if (!(w & 0x8080808080808080ULL)) { i += 8; continue; }
        }
        if (s[i] < 0x80) { i++; continue; }
        int32_t cp;
        int w = re_dec(s + i, s + n, &cp);
        if (cp == 0xFFFD && w == 1) return false;
        i += w;
    }
    return true;
}

// can the DFA run on s: it only reads valid UTF-8 the way the VM does, so a pattern that
// could match U+FFFD (the VM's reading of a bad byte) needs valid text
static bool re_dfa_ok(re_prog *p, const Str_t *s) {
    return p->dfa && (!p->fffd || re_utf8_ok((const uint8_t *)s->data, s->len));
}
static void re_slots_fit(int n) {
    if (n > re_sc.slots_hw) re_sc.slots_hw = n;
    if (tern_re_nslots < n) {
        int c = tern_re_nslots ? tern_re_nslots : 16;
        while (c < n) c *= 2;
        tern_re_slots = (int64_t *)realloc(tern_re_slots, sizeof(int64_t) * (size_t)c);
        if (!tern_re_slots) tern_oom();
        tern_re_nslots = c;
    }
}
// at the start of a call that fills the slots: a big find_all's slots were read by now, so
// they're freed, unless the last call used a good part of them (then the next one likely will
// too: find_all on big texts, over and over)
static void re_slots_begin(int n) {
    if (tern_re_nslots > 65536 && re_sc.slots_hw * 4 < tern_re_nslots) {
        free(tern_re_slots);
        tern_re_slots = NULL;
        tern_re_nslots = 0;
    }
    re_sc.slots_hw = 0;
    re_slots_fit(n);
}
// the groups of a match known to span s[st..e): one walk if the program is one-pass, else the
// backtracker if the match is short, else the VM
__attribute__((noinline)) static bool re_groups(re_prog *p, const uint8_t *s, int64_t n, int64_t st, int64_t e, int nsave, int64_t *out) {
    if (p->onepass && re_onepass(p, s, n, st, e, nsave, out)) return true;
    if ((size_t)p->ncode * (size_t)(e - st + 1) <= RE_BT_MAX_BITS) {
        re_scratch_fit(p);
        if (re_backtrack(p, s, n, st, e, nsave, out)) return true;
    }
    if (re_run(p, s, n, st, 3, nsave)) { memcpy(out, re_sc.best, sizeof(int64_t) * (size_t)nsave); return true; }
    return false;
}
// the first match at or after `at` into out[0..2*ngroups): the DFA finds where it ends, the
// reverse DFA where it starts, and re_groups fills in groups (only if asked, from that start)
// (bounds: only out[1], the end, is needed when the match can't be empty; out[0] may be -1)
static bool re_find_x(re_dfas *x, re_prog *p, const uint8_t *s, int64_t n, int64_t at, bool groups, bool dfa, bool end_only, int64_t *out) {
    int nsave = 2 * p->ngroups;
    if (p->literal) {                                     // just a string: no automaton
        const uint8_t *f = re_memmem(s + at, n - at, p->prefix, p->nprefix, p->rare);
        if (!f) return false;
        out[0] = f - s; out[1] = out[0] + p->nprefix;
        return true;
    }
    if (p->lits_exact) return re_lits_find(p, s, n, at, out);   // a few strings: no automaton
    if (dfa && p->inner) {
        for (int64_t pos = at; pos < n;) {
            const uint8_t *f = re_memmem(s + pos, n - pos, p->lit, p->nlit, p->lrare);
            if (!f) return false;
            int64_t q = f - s;
            int64_t st = re_dfa_back(p, &x->i, s, n, at, q);          // the earliest start of P before L
            if (st == -2) break;                                       // (gave up: the general way)
            int64_t e = st >= 0 ? re_dfa_scan(p, x, s, n, st, false, true) : -1;
            if (e == -2) break;
            if (e >= 0) {
                if (!groups || p->ngroups == 1) {
                    out[0] = st; out[1] = e;
                    for (int i = 2; i < nsave; i++) out[i] = -1;
                    return true;
                }
                if (re_groups(p, s, n, st, e, nsave, out)) return true;
                break;
            }
            pos = q + 1;                                               // P or S failed around this L: the next one
        }
        if (at >= n) return false;
    }
    if (dfa) {
        int64_t e = re_dfa_end(p, x, s, n, at, false);
        if (e == -1) return false;
        if (e >= 0 && end_only && !p->nullable) {
            out[0] = -1; out[1] = e;
            return true;
        }
        if (e >= 0) {
            int64_t st = re_dfa_start_of(p, x, s, n, at, e);
            if (st >= 0) {
                if (!groups || p->ngroups == 1) {
                    out[0] = st; out[1] = e;
                    for (int i = 2; i < nsave; i++) out[i] = -1;
                    return true;
                }
                if (re_groups(p, s, n, st, e, nsave, out)) return true;
            }
        }
    }
    if (!re_run(p, s, n, at, 0, nsave)) return false;
    memcpy(out, re_sc.best, sizeof(int64_t) * (size_t)nsave);
    return true;
}

static bool re_find(int64_t h, re_prog *p, const uint8_t *s, int64_t n, int64_t at, bool groups, bool dfa, int64_t *out) {
    return re_find_x(p->dfa ? re_dfas_of(h, p) : NULL, p, s, n, at, groups, dfa, false, out);
}

// a match at or after `at` (mode 0), or of the whole text from `at` (mode 1): true and the
// capture slots (tern_re_slot) set (mode 0), or false
static bool tern_re_exec(int64_t h, const Str_t *s, int64_t at, int64_t mode) {
    re_prog *p = re_get(h);
    if (at < 0 || at > s->len) return false;
    bool dfa = re_dfa_ok(p, s);
    if (mode == 1) {
        if (dfa) {
            int r = re_dfa_full(p, re_dfas_of(h, p), (const uint8_t *)s->data, s->len, at);
            if (r >= 0) return r == 1;
        }
        return re_run(p, (const uint8_t *)s->data, s->len, at, 1, 2 * p->ngroups);
    }
    re_slots_begin(2 * p->ngroups);
    return re_find(h, p, (const uint8_t *)s->data, s->len, at, true, dfa, tern_re_slots);
}
static int64_t tern_re_slot(int64_t i) { return i >= 0 && i < tern_re_nslots ? tern_re_slots[i] : -1; }
static bool tern_re_test(int64_t h, const Str_t *s) {
    re_prog *p = re_get(h);
    if (re_dfa_ok(p, s)) {
        int64_t e = re_dfa_end(p, re_dfas_of(h, p), (const uint8_t *)s->data, s->len, 0, true);
        if (e != -2) return e >= 0;
    }
    return re_run(p, (const uint8_t *)s->data, s->len, 0, 2, 0);
}
static int re_width(const uint8_t *s, int64_t n, int64_t i) { int32_t c; return i < n ? re_dec(s + i, s + n, &c) : 1; }

static void re_expand(Str_t **o, re_prog *p, const Str_t *s, const Str_t *repl, const int64_t *m);
// what re_all does with each match when it isn't kept: replace it (o: the text so far, up to `last`)
typedef struct { Str_t *o; const Str_t *repl; int64_t last; bool plain; } re_sink;

// every match, left to right: an empty match right after the previous match is skipped,
// and after an empty match the search moves on one character. keep: store each match's
// slots (groups: with its groups) in tern_re_slots, match i at i * 2 * ngroups. resume
// (tern_re_next): {where to search from, the last match's end, whether the DFA may run (-1:
// not decided yet)}, read at the start and updated at the end
static int64_t re_all(int64_t h, const Str_t *str, bool keep, bool groups, int64_t limit, re_sink *out, int64_t *resume) {
    re_prog *p = re_get(h);
    re_dfas *x = p->dfa ? re_dfas_of(h, p) : NULL;
    const uint8_t *s = (const uint8_t *)str->data;
    int64_t n = str->len;
    bool dfa = resume && resume[2] >= 0 ? resume[2] != 0 : re_dfa_ok(p, str);
    if (resume) resume[2] = dfa;
    int nsave = 2 * p->ngroups;
    re_slots_begin(nsave);
    int64_t buf[16], *one = nsave <= 16 ? buf : (int64_t *)malloc(sizeof(int64_t) * (size_t)nsave);
    if (!one) tern_oom();
    int64_t at = resume ? resume[0] : 0, last_end = resume ? resume[1] : -1, count = 0;
    while (at <= n && (limit < 0 || count < limit)) {
        if (!re_find_x(x, p, s, n, at, groups, dfa, !keep && !out, one)) break;
        int64_t st = one[0], e = one[1];
        if (st < 0) {                                   // (counting a match that can't be empty)
            at = e; last_end = e; count++;
            continue;
        }
        if (e == st && st == last_end) {
            if (st >= n) break;
            at = st + re_width(s, n, st);
            continue;
        }
        at = e;
        if (e == st) at = e + re_width(s, n, e);
        last_end = e;
        if (keep) {
            re_slots_fit((int)((count + 1) * nsave));
            memcpy(tern_re_slots + count * nsave, one, sizeof(int64_t) * (size_t)nsave);
        } else if (out) {
            // the first match: room for the whole text (Rust's regex does the same), so a
            // long result isn't grown by doubling into a block up to twice its size
            if (out->o == TERN_EMPTY_STR) out->o = str_new(n);
            str_append_raw(&out->o, str->data + out->last, st - out->last);
            if (out->plain) str_append_raw(&out->o, out->repl->data, out->repl->len);
            else re_expand(&out->o, p, str, out->repl, one);
            out->last = e;
        }
        count++;
    }
    if (one != buf) free(one);
    if (resume) { resume[0] = count ? at : n + 1; resume[1] = last_end; }
    return count;
}
static int64_t tern_re_find_all(int64_t h, const Str_t *s) { return re_all(h, s, true, true, -1, NULL, NULL); }
// `for m in r.find_all(s)` (cgen.tn find_all_foreach): the next match, its slots left in
// tern_re_slots for re._match; st starts {0, -1, -1} (see re_all's resume)
static bool tern_re_next(int64_t h, const Str_t *s, int64_t *st) { return re_all(h, s, true, true, 1, NULL, st) == 1; }
static int64_t tern_re_count(int64_t h, const Str_t *s) { return re_all(h, s, false, false, -1, NULL, NULL); }

// repl with $1 ${name} $0 $$ filled in from the match at slots m
static void re_expand(Str_t **o, re_prog *p, const Str_t *s, const Str_t *repl, const int64_t *m) {
    const char *r = repl->data, *e = r + repl->len, *run = r;
    for (const char *c = r; c < e; c++) {
        if (*c != '$' || c + 1 >= e) continue;
        str_append_raw(o, run, c - run);
        int g = -1;
        const char *next = c + 1;
        if (c[1] == '$') { str_append_raw(o, "$", 1); run = c + 2; c++; continue; }
        if (c[1] >= '0' && c[1] <= '9') { g = c[1] - '0'; next = c + 2; }
        else if (c[1] == '{') {
            const char *close = memchr(c + 2, '}', (size_t)(e - c - 2));
            if (!close) { run = c; break; }
            size_t len = (size_t)(close - c - 2);
            bool digits = len > 0;
            for (size_t k = 0; k < len; k++) if (c[2 + k] < '0' || c[2 + k] > '9') digits = false;
            if (digits) { g = 0; for (size_t k = 0; k < len && g < 100000; k++) g = g * 10 + (c[2 + k] - '0'); }
            else for (int k = 1; k < p->ngroups; k++) if (p->names[k] && strlen(p->names[k]) == len && !memcmp(p->names[k], c + 2, len)) g = k;
            if (g < 0) g = 1 << 30;                      // an unknown name: nothing
            next = close + 1;
        } else { str_append_raw(o, "$", 1); run = c + 1; continue; }
        if (g < p->ngroups && m[2 * g] >= 0 && m[2 * g + 1] >= m[2 * g]) str_append_raw(o, s->data + m[2 * g], m[2 * g + 1] - m[2 * g]);
        run = next;
        c = next - 1;
    }
    str_append_raw(o, run, e - run);
}
// s with its matches (the first `limit`, or all if limit < 0) replaced by repl, built as
// the matches are found
static Str_t *tern_re_replace(int64_t h, const Str_t *s, const Str_t *repl, int64_t limit) {
    bool groups = false;                                // $1 or ${...} need the VM's groups
    for (int64_t i = 0; i + 1 < repl->len; i++)
        if (repl->data[i] == '$' && ((repl->data[i + 1] >= '1' && repl->data[i + 1] <= '9') || repl->data[i + 1] == '{')) groups = true;
    re_sink out = { TERN_EMPTY_STR, repl, 0, memchr(repl->data, '$', (size_t)repl->len) == NULL };
    if (re_all(h, s, false, groups, limit, &out, NULL) == 0) { rl_s(out.o); rt_s((Str_t *)s); return (Str_t *)s; }   // no match: s itself
    str_append_raw(&out.o, s->data + out.last, s->len - out.last);
    return out.o;
}
static int64_t tern_re_groups(int64_t h) { return re_get(h)->ngroups; }
static Str_t *tern_re_name(int64_t h, int64_t i) {
    re_prog *p = re_get(h);
    if (i < 0 || i >= p->ngroups || !p->names[i]) return TERN_EMPTY_STR;
    return str_from(p->names[i], (int64_t)strlen(p->names[i]));
}
