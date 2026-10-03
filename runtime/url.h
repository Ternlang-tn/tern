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
    uint32_t total = pn + fn;
    if (total == 0) return TERN_EMPTY_STR;
    Str_t *o = str_new((int64_t)total + 2);
    char *d = o->data;
    int64_t w = 0;
    d[w++] = '/';
    bool first = true;
    // the elements of base's directory (pre ends with "/", so no element spans the two),
    // then of ref; each is written where it would go ("/" first unless it is the first)
    // while finding its end, and "." and ".." then don't move w
    const char *in = pn ? pre : full;
    uint32_t n = pn ? pn - 1 : fn, start = 0;
    bool last = !pn;
    for (;;) {
        int64_t at = w + (first ? 0 : 1);
        d[w] = '/';
        uint32_t k = start;
        while (k < n && in[k] != '/') { d[at + (k - start)] = in[k]; k++; }
        uint32_t el = k - start;
        bool dot = el == 1 && in[start] == '.';
        bool dotdot = el == 2 && in[start] == '.' && in[start + 1] == '.';
        if (dot) first = false;
        else if (dotdot) {
            int64_t j = w - 1;
            while (j >= 1 && d[j] != '/') j--;
            if (j < 1) { w = 1; first = true; }
            else w = j;
        } else { w = at + el; first = false; }
        if (k == n) {
            if (!last) { in = full; n = fn; start = 0; last = true; continue; }
            if (dot || dotdot) d[w++] = '/';
            break;
        }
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

// url._split(raw, end): where the parts of raw[..end] (end: the "#" or the length) are, for
// the URLs parse sees most, in one pass: 12 bits each of the scheme's ":" (0: none), the
// host's start and end, the path's start (past the authority) and end (the "?" or end); bit
// 60: user info before an "@"; bit 61: a path with nothing to unescape that format writes as
// it is; bit 62: raw is already the URL as format writes it (scheme in lower case, nothing
// format would escape or drop, the fragment too), so a Url can keep raw itself as its text.
// -1 for anything else (an IP literal, a "%" in the authority, an opaque URL, anything over
// 4 KB, any error): parse then takes its general path.
static bool tern_url_canon_part(const unsigned char *p, int64_t a, int64_t b, const uint8_t *t, int *bad) {
    bool ok = true;
    for (int64_t i = a; i < b; i++) {
        unsigned char c = p[i];
        if (c == '%') {
            if (i + 2 >= b || tern_url_unhex(p[i + 1]) < 0 || tern_url_unhex(p[i + 2]) < 0) { *bad = 1; return false; }
            i += 2;
        } else if (t[c]) {
            // format keeps these as written (url.tn _valid_encoded)
            switch (c) {
            case '!': case '$': case '&': case '\'': case '(': case ')': case '*': case '+': case ',':
            case ';': case '=': case ':': case '@': case '[': case ']': break;
            default: ok = false;
            }
        }
    }
    return ok;
}
static int64_t tern_url_split(const Str_t *s, int64_t end) {
    const unsigned char *p = (const unsigned char *)s->data;
    int64_t len = s->len;
    if (len >= 4096 || end > len) return -1;
    int64_t se = 0, pos = 0;
    bool canon = true;
    for (int64_t i = 0; i < end; i++) {
        unsigned char c = p[i], l = c | 32;
        if (l >= 'a' && l <= 'z') { if (c != l) canon = false; continue; }
        if ((c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.') { if (i == 0) break; continue; }
        if (c == ':') { if (i == 0) return -1; se = i; pos = i + 1; }
        break;
    }
    if (!se) canon = true;                                  // (no scheme: nothing was lowered)
    const unsigned char *qm = memchr(p + pos, '?', (size_t)(end - pos));
    int64_t pend = qm ? qm - p : end;
    bool slash = pos < pend && p[pos] == '/';
    if (!slash) {
        if (se) return -1;                                  // opaque
        for (int64_t i = pos; i < pend && p[i] != '/'; i++)
            if (p[i] == ':') return -1;                     // (an error)
    }
    int64_t h0 = 0, h1 = 0, p0 = pos, user = 0;
    bool two = slash && pos + 1 < pend && p[pos + 1] == '/';
    if (two && (se || !(pos + 2 < pend && p[pos + 2] == '/'))) {
        int64_t a0 = pos + 2, a1 = a0;
        while (a1 < pend && p[a1] != '/') a1++;
        int64_t at = a1 - 1;
        while (at >= a0 && p[at] != '@') at--;
        h0 = a0;
        bool has_user = false;
        if (at >= a0) {
            static const char ok[] = "-._:~!$&'()*+,;=@";
            const uint8_t *tu = tern_url_tab(5);
            int64_t colon = -1;
            for (int64_t i = a0; i < at; i++) {
                unsigned char c = p[i], l = c | 32;
                if ((l >= 'a' && l <= 'z') || (c >= '0' && c <= '9')) continue;
                if (!c || !strchr(ok, c)) return -1;
                if (c == ':' && colon < 0) colon = i;
                else if (tu[c]) canon = false;              // ("@", or a second ":")
            }
            // an empty user and password, or an empty password, are dropped
            int64_t ue = colon >= 0 ? colon : at;
            has_user = ue > a0 || (colon >= 0 && at > colon + 1);
            if (!has_user || (colon >= 0 && at == colon + 1)) canon = false;
            user = 1;
            h0 = at + 1;
        }
        const uint8_t *th = tern_url_tab(3);
        int64_t colon = -1;
        for (int64_t i = h0; i < a1; i++) {
            unsigned char c = p[i];
            if (c == ':') { if (colon >= 0) return -1; colon = i; }
            else if (c == '%' || c == '[' || (c < 0x80 && th[c])) return -1;
            else if (c >= 0x80) canon = false;
        }
        h1 = a1;
        int64_t port = 0;
        if (colon >= 0) {
            for (int64_t i = colon + 1; i < a1; i++) {
                if (p[i] < '0' || p[i] > '9') return -1;
                port = port * 10 + (p[i] - '0');
                if (port > 65535) return -1;
            }
            if (port == 0 || p[colon + 1] == '0') canon = false;   // dropped, or written without its 0s
            h1 = colon;
        }
        if (h1 == h0 && port == 0 && !has_user && a1 == pend) canon = false;   // "x://": no "//" back
        p0 = a1;
    }
    const uint8_t *tp = tern_url_tab(1);
    int64_t plain = 1;
    for (int64_t i = p0; i < pend; i++)
        if (tp[p[i]]) { plain = 0; break; }                  // ("%" escapes too)
    int bad = 0;
    if (!plain && !tern_url_canon_part(p, p0, pend, tp, &bad)) canon = false;
    if (end < len) {
        if (end + 1 == len || !tern_url_canon_part(p, end + 1, len, tern_url_tab(7), &bad)) canon = false;
    }
    if (bad) return -1;
    return se | h0 << 12 | h1 << 24 | p0 << 36 | pend << 48 | user << 60 | plain << 61 | (int64_t)canon << 62;
}
