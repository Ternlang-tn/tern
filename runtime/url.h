// Tern runtime: import url. Escaping and unescaping, by the rules of Go's net/url (RFC 3986):
// which bytes each part of a URL must escape. A table per mode, made once; a string with
// nothing to change comes back without a copy.
//
// modes (library/std/url): 1 path, 2 path segment, 3 host, 4 zone, 5 user/password,
// 6 query component (space is "+"), 7 fragment

static bool tern_url_should_escape(unsigned char c, int mode) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return false;
    if (mode == 3 || mode == 4) {
        switch (c) {
        case '!': case '$': case '&': case '\'': case '(': case ')': case '*': case '+': case ',':
        case ';': case '=': case ':': case '[': case ']': case '<': case '>': case '"': return false;
        }
    }
    switch (c) {
    case '-': case '_': case '.': case '~': return false;
    case '$': case '&': case '+': case ',': case '/': case ':': case ';': case '=': case '?': case '@':
        switch (mode) {
        case 1: return c == '?';
        case 2: return c == '/' || c == ';' || c == ',' || c == '?';
        case 5: return c == '@' || c == '/' || c == '?' || c == ':';
        case 6: return true;
        case 7: return false;
        }
    }
    if (mode == 7 && (c == '!' || c == '(' || c == ')' || c == '*')) return false;
    return true;
}

static uint8_t tern_url_esc_tab[8][256];      // 1: escape the byte
static int tern_url_ready;                     // (filling twice at once is harmless: same bytes)
static inline const uint8_t *tern_url_tab(int64_t mode) {
    if (TERN_UNLIKELY(!__atomic_load_n(&tern_url_ready, __ATOMIC_ACQUIRE))) {
        for (int m = 1; m < 8; m++)
            for (int c = 0; c < 256; c++) {
                tern_url_esc_tab[m][c] = tern_url_should_escape((unsigned char)c, m);
            }
        __atomic_store_n(&tern_url_ready, 1, __ATOMIC_RELEASE);
    }
    return tern_url_esc_tab[mode >= 1 && mode <= 7 ? mode : 1];
}

static Str_t *tern_url_escape(Str_t *s, int64_t mode) {
    const uint8_t *t = tern_url_tab(mode);
    const unsigned char *p = (const unsigned char *)s->data;
    uint32_t n = s->len, extra = 0;
    // most parts need nothing escaped: find out without a branch per byte
    uint8_t any = 0;
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8)
        any |= t[p[i]] | t[p[i + 1]] | t[p[i + 2]] | t[p[i + 3]] | t[p[i + 4]] | t[p[i + 5]] | t[p[i + 6]] | t[p[i + 7]];
    for (; i < n; i++) any |= t[p[i]];
    if (!any) return str_share(s);
    bool plus = false;
    for (i = 0; i < n; i++)
        if (t[p[i]]) { if (p[i] == ' ' && mode == 6) plus = true; else extra += 2; }
    if (!extra && !plus) return str_share(s);
    static const char hex[] = "0123456789ABCDEF";
    Str_t *o = str_new((int64_t)n + extra);
    char *w = o->data;
    for (uint32_t i = 0; i < n; i++) {
        unsigned char c = p[i];
        if (!t[c]) *w++ = (char)c;
        else if (c == ' ' && mode == 6) *w++ = '+';
        else { *w++ = '%'; *w++ = hex[c >> 4]; *w++ = hex[c & 15]; }
    }
    o->len = (uint32_t)(w - o->data);
    return o;
}

static inline int tern_url_unhex(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if ((c | 32) >= 'a' && (c | 32) <= 'f') return (c | 32) - 'a' + 10;
    return -1;
}

// Where s stops being a valid escaping for mode: -1 if it is valid, else the index of the
// bad "%" (a bad escape) or, for a host or zone, of a byte that can't be there.
static int64_t tern_url_bad(const Str_t *s, int64_t mode) {
    const unsigned char *p = (const unsigned char *)s->data;
    int64_t n = s->len;
    if (mode != 3 && mode != 4 && !memchr(p, '%', (size_t)n)) return -1;
    const uint8_t *t = tern_url_tab(mode);
    for (int64_t i = 0; i < n; i++) {
        unsigned char c = p[i];
        if (c == '%') {
            if (i + 2 >= n || tern_url_unhex(p[i + 1]) < 0 || tern_url_unhex(p[i + 2]) < 0) return i;
            bool pct25 = p[i + 1] == '2' && p[i + 2] == '5';
            if (mode == 3 && tern_url_unhex(p[i + 1]) < 8 && !pct25) return i;
            if (mode == 4) {
                unsigned char v = (unsigned char)(tern_url_unhex(p[i + 1]) << 4 | tern_url_unhex(p[i + 2]));
                if (!pct25 && v != ' ' && tern_url_tab(3)[v]) return i;
            }
            i += 2;
        } else if ((mode == 3 || mode == 4) && c < 0x80 && t[c]) {
            return i;
        }
    }
    return -1;
}

// s unescaped for mode (s must be valid: tern_url_bad(s, mode) < 0)
static Str_t *tern_url_unescape(Str_t *s, int64_t mode) {
    const char *p = s->data;
    uint32_t n = s->len;
    bool plus = mode == 6 && memchr(p, '+', n);
    if (!memchr(p, '%', n) && !plus) return str_share(s);
    Str_t *o = str_new(n);
    char *w = o->data;
    for (uint32_t i = 0; i < n; i++) {
        char c = p[i];
        if (c == '%' && i + 2 < n) {
            *w++ = (char)(tern_url_unhex((unsigned char)p[i + 1]) << 4 | tern_url_unhex((unsigned char)p[i + 2]));
            i += 2;
        } else if (c == '+' && mode == 6) *w++ = ' ';
        else *w++ = c;
    }
    o->len = (uint32_t)(w - o->data);
    return o;
}

// url._resolve_path(base, ref): RFC 3986 5.2's merge and remove_dot_segments, step for step
// as Go's resolvePath (where the slashes go is part of the answer), in one pass.
static Str_t *tern_url_resolve_path(const Str_t *base, const Str_t *ref) {
    const char *full, *pre = NULL;
    uint32_t fn, pn = 0;
    if (ref->len == 0) { full = base->data; fn = base->len; }
    else if (ref->data[0] != '/') {
        int64_t i = (int64_t)base->len - 1;
        while (i >= 0 && base->data[i] != '/') i--;
        pre = base->data; pn = (uint32_t)(i + 1);
        full = ref->data; fn = ref->len;
    } else { full = ref->data; fn = ref->len; }
    if (pn + fn == 0) return TERN_EMPTY_STR;
    Str_t *o = str_new((int64_t)pn + fn + 2);
    char *d = o->data;
    int64_t w = 0;
    d[w++] = '/';
    bool first = true;
    // the elements of pre + full (base's directory, then ref), split at "/"
    uint32_t total = pn + fn, start = 0;
    for (uint32_t k = 0; k <= total; k++) {
        char c = k < total ? (k < pn ? pre[k] : full[k - pn]) : '/';
        if (c != '/') continue;
        uint32_t el = k - start;            // the element is [start, k), maybe across pre and full
        bool dot = el == 1 && (start < pn ? pre[start] : full[start - pn]) == '.';
        bool dotdot = el == 2 && (start < pn ? pre[start] : full[start - pn]) == '.' &&
                      (start + 1 < pn ? pre[start + 1] : full[start + 1 - pn]) == '.';
        if (dot) { first = false; }
        else if (dotdot) {
            int64_t j = w - 1;
            while (j >= 1 && d[j] != '/') j--;
            if (j < 1) { w = 1; first = true; }
            else w = j;
        } else {
            if (!first) d[w++] = '/';
            for (uint32_t q = start; q < k; q++) d[w++] = q < pn ? pre[q] : full[q - pn];
            first = false;
        }
        if (k == total && (dot || dotdot)) d[w++] = '/';
        start = k + 1;
    }
    if (w > 1 && d[1] == '/') { memmove(d, d + 1, (size_t)(w - 1)); w--; }
    o->len = (uint32_t)w;
    return o;
}

// url._scan(raw): one pass over a URL, 8 bytes at a time: -1 if it has a control byte (or
// DEL), else (h + 1) * 2 + pct, where h is the first "#" (len when none) and pct is 1 when a
// "%" comes before it (without one, the parts need no unescaping).
static int64_t tern_url_scan(const Str_t *s) {
    const unsigned char *p = (const unsigned char *)s->data;
    int64_t n = s->len, h = -1;
    bool pct = false;
    const uint64_t lo = 0x0101010101010101ull, hi = 0x8080808080808080ull;
    int64_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t x; memcpy(&x, p + i, 8);
        uint64_t ctl = (x - lo * 0x20) & ~x & hi;                 // a byte < 0x20
        uint64_t d = x ^ (lo * 0x7f), del = (d - lo) & ~d & hi;   // DEL
        uint64_t a = x ^ (lo * '#'), hash = (a - lo) & ~a & hi;
        uint64_t b = x ^ (lo * '%'), per = (b - lo) & ~b & hi;
        if (ctl | del | hash | per) break;
    }
    for (; i < n; i++) {
        unsigned char c = p[i];
        if (c < 0x20 || c == 0x7f) return -1;
        if (c == '#' && h < 0) h = i;
        else if (c == '%' && h < 0) pct = true;
    }
    if (h < 0) h = n;
    return (h + 1) * 2 + (pct ? 1 : 0);
}
