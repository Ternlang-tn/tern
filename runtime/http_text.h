// Tern runtime: the text lookups behind http.Request / http.Response (header, query, form,
// cookie and path-parameter lookups, url_encode, a constant-time compare). They work on
// strings only, so a program that just reads requests (tests, the one-line http.serve)
// gets them without the engine (web.h, which needs tasks).

static inline bool web_ieqn(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x |= 32;
        if (y >= 'A' && y <= 'Z') y |= 32;
        if (x != y) return false;
    }
    return true;
}

// ---- lookups library/std/http.tn calls (all on raw text, no allocation until the result)
// the value of header `name` (case-insensitive) in "Name: value\r\n" lines; "" if absent
static Str_t *web_header_get(const Str_t *head, const Str_t *name) {
    const char *p = head->data, *end = p + head->len;
    size_t n = name->len;
    while (p < end) {
        const char *e = (const char *)memchr(p, '\n', (size_t)(end - p));
        const char *le = e ? e : end;
        if ((size_t)(le - p) > n && p[n] == ':' && web_ieqn(p, name->data, n)) {
            const char *v = p + n + 1, *ve = le;
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            while (ve > v && (ve[-1] == '\r' || ve[-1] == ' ' || ve[-1] == '\t')) ve--;
            return str_from(v, ve - v);
        }
        if (!e) break;
        p = e + 1;
    }
    return TERN_EMPTY_STR;
}
static int web_hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
// %XX and (when plus) '+' decoding into a new str
static Str_t *web_decode(const char *p, size_t n, bool plus) {
    bool plain = true;
    for (size_t i = 0; i < n; i++) if (p[i] == '%' || (plus && p[i] == '+')) { plain = false; break; }
    if (plain) return str_from(p, (int64_t)n);
    Str_t *s = str_new((int64_t)n);
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        char c = p[i];
        if (c == '+' && plus) c = ' ';
        else if (c == '%' && i + 2 < n && web_hexval(p[i + 1]) >= 0 && web_hexval(p[i + 2]) >= 0) {
            c = (char)(web_hexval(p[i + 1]) * 16 + web_hexval(p[i + 2]));
            i += 2;
        }
        s->data[o++] = c;
    }
    s->len = (uint32_t)o;
    return s;
}
// the value for key `name` in "a=1&b=2" (url-decoded); "" if absent
static Str_t *web_form_get(const Str_t *q, const Str_t *name) {
    const char *p = q->data, *end = p + q->len;
    while (p < end) {
        const char *e = (const char *)memchr(p, '&', (size_t)(end - p));
        if (!e) e = end;
        const char *eq = (const char *)memchr(p, '=', (size_t)(e - p));
        const char *ke = eq ? eq : e;
        bool match;
        if (memchr(p, '%', (size_t)(ke - p)) || memchr(p, '+', (size_t)(ke - p))) {
            Str_t *k = web_decode(p, (size_t)(ke - p), true);
            match = str_eq(k, name);
            rl_s(k);
        } else {
            match = (size_t)(ke - p) == name->len && memcmp(p, name->data, name->len) == 0;
        }
        if (match) return eq ? web_decode(eq + 1, (size_t)(e - eq - 1), true) : TERN_EMPTY_STR;
        p = e + 1;
    }
    return TERN_EMPTY_STR;
}
// the pairs of "a=1&b=2" as "key\0value\0..." is overkill for Tern; instead the Tern side
// asks for pair i (key when want_value is false) until it gets the empty marker count
static int64_t web_form_count(const Str_t *q) {
    if (q->len == 0) return 0;
    int64_t n = 1;
    for (uint32_t i = 0; i < q->len; i++) if (q->data[i] == '&') n++;
    return n;
}
static Str_t *web_form_part(const Str_t *q, int64_t idx, bool want_value) {
    const char *p = q->data, *end = p + q->len;
    for (int64_t i = 0; p <= end; i++) {
        const char *e = (const char *)memchr(p, '&', (size_t)(end - p));
        if (!e) e = end;
        if (i == idx) {
            const char *eq = (const char *)memchr(p, '=', (size_t)(e - p));
            if (want_value) return eq ? web_decode(eq + 1, (size_t)(e - eq - 1), true) : TERN_EMPTY_STR;
            return web_decode(p, (size_t)((eq ? eq : e) - p), true);
        }
        if (e == end) break;
        p = e + 1;
    }
    return TERN_EMPTY_STR;
}
// a cookie's value in a Cookie header ("a=1; b=2")
static Str_t *web_cookie_get(const Str_t *h, const Str_t *name) {
    const char *p = h->data, *end = p + h->len;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == ';')) p++;
        const char *e = (const char *)memchr(p, ';', (size_t)(end - p));
        if (!e) e = end;
        const char *eq = (const char *)memchr(p, '=', (size_t)(e - p));
        if (eq && (size_t)(eq - p) == name->len && memcmp(p, name->data, name->len) == 0) {
            const char *v = eq + 1, *ve = e;
            while (ve > v && ve[-1] == ' ') ve--;
            if (ve - v >= 2 && *v == '"' && ve[-1] == '"') { v++; ve--; }
            return str_from(v, ve - v);
        }
        p = e;
    }
    return TERN_EMPTY_STR;
}
// Path parameters are packed into one str: per parameter, a 1-byte name length, the
// name, a 4-byte value length, the (decoded) value.
static Str_t *web_param_get(const Str_t *packed, const Str_t *name) {
    const char *p = packed->data, *end = p + packed->len;
    while (p < end) {
        uint32_t nl = (uint8_t)*p++, vl;
        const char *nm = p;
        p += nl;
        memcpy(&vl, p, 4);
        p += 4;
        if (nl == name->len && memcmp(nm, name->data, nl) == 0) return str_from(p, vl);
        p += vl;
    }
    return TERN_EMPTY_STR;
}
static Str_t *web_param_at(const Str_t *packed, int64_t idx, bool want_value) {
    const char *p = packed->data, *end = p + packed->len;
    for (int64_t i = 0; p < end; i++) {
        uint32_t nl = (uint8_t)*p++, vl;
        const char *nm = p;
        p += nl;
        memcpy(&vl, p, 4);
        p += 4;
        if (i == idx) return want_value ? str_from(p, vl) : str_from(nm, nl);
        p += vl;
    }
    return TERN_EMPTY_STR;
}
static int64_t web_param_count(const Str_t *packed) {
    const char *p = packed->data, *end = p + packed->len;
    int64_t n = 0;
    while (p < end) { uint32_t nl = (uint8_t)*p++, vl; p += nl; memcpy(&vl, p, 4); p += 4 + vl; n++; }
    return n;
}
static Str_t *web_url_encode(const Str_t *s) {
    static const char hex[] = "0123456789ABCDEF";
    Str_t *out = TERN_EMPTY_STR;
    for (uint32_t i = 0; i < s->len; i++) {
        unsigned char c = (unsigned char)s->data[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            str_append_raw(&out, (const char *)&c, 1);
        } else {
            char b[3] = { '%', hex[c >> 4], hex[c & 15] };
            str_append_raw(&out, b, 3);
        }
    }
    return out;
}
// true when a and b are equal, in time that doesn't depend on where they differ
static bool web_ct_eq(const Str_t *a, const Str_t *b) {
    if (a->len != b->len) return false;
    unsigned char d = 0;
    for (uint32_t i = 0; i < a->len; i++) d |= (unsigned char)(a->data[i] ^ b->data[i]);
    return d == 0;
}

// s.find(sub) from byte start on (-1: not there); multipart parsing in http.tn uses it
static int64_t web_find_from(const Str_t *s, const Str_t *sub, int64_t start) {
    if (start < 0) start = 0;
    if (start > (int64_t)s->len || sub->len > s->len - start) return -1;
    const char *f = sub->len ? (const char *)memmem(s->data + start, s->len - start, sub->data, sub->len) : s->data + start;
    return f ? f - s->data : -1;
}
