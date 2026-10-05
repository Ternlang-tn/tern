// Tern runtime: JSON encoding helpers and the scanner used by generated decoders.
// ---- JSON: encoding helpers and a small scanner used by the generated decoders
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
static void str_append_json_float(Str_t **o, double v) {
    if (isfinite(v)) str_append_float(o, v); else str_append_raw(o, "null", 4);
}
static void str_append_json_f32(Str_t **o, float v) {
    if (isfinite(v)) str_append_f32(o, v); else str_append_raw(o, "null", 4);
}

// Does text (a JSON string, a database label) name the enum variant `name`? Exactly, or
// ignoring case and _ - and spaces: "in_progress", "IN-PROGRESS", "in progress" all name
// InProgress. (Generated decoders try every variant exactly before any loosely.)
static bool tern_name_loose(const char *s, int64_t n, const char *name) {
    const char *e = s + n;
    for (;;) {
        while (s < e && (*s == '_' || *s == '-' || *s == ' ')) s++;
        while (*name == '_') name++;
        if (s == e || !*name) return s == e && !*name;
        char a = *s >= 'A' && *s <= 'Z' ? (char)(*s + 32) : *s, b = *name >= 'A' && *name <= 'Z' ? (char)(*name + 32) : *name;
        if (a != b) return false;
        s++; name++;
    }
}
static inline bool tern_name_exact(const char *s, int64_t n, const char *name) {
    return (int64_t)strlen(name) == n && memcmp(s, name, (size_t)n) == 0;
}

typedef struct { const char *p, *end; int depth; } tern_jp;
static inline void jp_ws(tern_jp *j) { while (j->p < j->end && (*j->p == ' ' || *j->p == '\n' || *j->p == '\r' || *j->p == '\t')) j->p++; }
static inline bool jp_peek(tern_jp *j, char c) { jp_ws(j); return j->p < j->end && *j->p == c; }
static inline bool jp_eat(tern_jp *j, char c) { if (jp_peek(j, c)) { j->p++; return true; } return false; }
static bool jp_word(tern_jp *j, const char *w) {
    size_t n = strlen(w);
    jp_ws(j);
    if ((size_t)(j->end - j->p) >= n && memcmp(j->p, w, n) == 0) { j->p += n; return true; }
    return false;
}
static bool jp_null(tern_jp *j) { return jp_word(j, "null"); }
static bool jp_number(tern_jp *j, double *out, bool *integral) {
    jp_ws(j);
    const char *s = j->p;
    if (s < j->end && (*s == '-' || *s == '+')) s++;
    const char *digits = s;
    bool frac = false;
    while (s < j->end && ((*s >= '0' && *s <= '9') || *s == '.' || *s == 'e' || *s == 'E' || *s == '-' || *s == '+')) {
        if (*s == '.' || *s == 'e' || *s == 'E') frac = true;
        s++;
    }
    if (s == digits || s - j->p > 60) return false;
    char b[64];
    memcpy(b, j->p, (size_t)(s - j->p)); b[s - j->p] = 0;
    char *e; double v = strtod(b, &e);
    if (*e) return false;
    *out = v; *integral = !frac; j->p = s;
    return true;
}
static bool jp_int(tern_jp *j, int64_t *out) {
    double v; bool integral;
    jp_ws(j);
    const char *start = j->p;
    if (!jp_number(j, &v, &integral)) return false;
    if (integral) {                                 // exactly, every digit (not through a double)
        char *e; errno = 0;
        long long x = strtoll(start, &e, 10);
        if (errno == ERANGE) return false;          // past int64
        if (e == j->p) { *out = x; return true; }
    }
    if (!(v > -9.2e18 && v < 9.2e18) || v != (double)(int64_t)v) return false;   // 3.0 is fine, 3.5 is not an int
    *out = (int64_t)v;
    return true;
}
static bool jp_float(tern_jp *j, double *out) { bool integral; return jp_number(j, out, &integral); }
static bool jp_bool(tern_jp *j, bool *out) {
    if (jp_word(j, "true")) { *out = true; return true; }
    if (jp_word(j, "false")) { *out = false; return true; }
    return false;
}
static int jp_hex4(const char *p) {
    int v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= c - '0';
        else if ((c | 32) >= 'a' && (c | 32) <= 'f') v |= (c | 32) - 'a' + 10;
        else return -1;
    }
    return v;
}
static void jp_utf8(Str_t **o, uint32_t cp) {
    char b[4]; int n;
    if (cp < 0x80) { b[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { b[0] = (char)(0xC0 | cp >> 6); b[1] = (char)(0x80 | (cp & 63)); n = 2; }
    else if (cp < 0x10000) { b[0] = (char)(0xE0 | cp >> 12); b[1] = (char)(0x80 | (cp >> 6 & 63)); b[2] = (char)(0x80 | (cp & 63)); n = 3; }
    else { b[0] = (char)(0xF0 | cp >> 18); b[1] = (char)(0x80 | (cp >> 12 & 63)); b[2] = (char)(0x80 | (cp >> 6 & 63)); b[3] = (char)(0x80 | (cp & 63)); n = 4; }
    str_append_raw(o, b, n);
}
// a JSON string -> *out (owned); false if malformed
static bool jp_str(tern_jp *j, Str_t **out) {
    if (!jp_eat(j, '"')) return false;
    const char *s = j->p;
    while (s < j->end && *s != '"' && *s != '\\') s++;
    if (s < j->end && *s == '"') {                  // no escapes: one copy
        *out = str_from(j->p, s - j->p);
        j->p = s + 1;
        return true;
    }
    Str_t *o = str_from(j->p, s - j->p);
    while (s < j->end) {
        char c = *s;
        if (c == '"') { j->p = s + 1; *out = o; return true; }
        if (c != '\\') { const char *t = s; while (t < j->end && *t != '"' && *t != '\\') t++; str_append_raw(&o, s, t - s); s = t; continue; }
        if (++s >= j->end) break;
        char e = *s++;
        char one = e == 'n' ? '\n' : e == 't' ? '\t' : e == 'r' ? '\r' : e == 'b' ? '\b' : e == 'f' ? '\f' : e;
        if (e == 'u') {
            if (j->end - s < 4) break;
            int cp = jp_hex4(s); s += 4;
            if (cp < 0) break;
            if (cp >= 0xD800 && cp < 0xDC00 && j->end - s >= 6 && s[0] == '\\' && s[1] == 'u') {
                int lo = jp_hex4(s + 2);
                if (lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); s += 6; }
            }
            jp_utf8(&o, (uint32_t)cp);
        } else str_append_raw(&o, &one, 1);
    }
    rl_s(o);
    return false;
}
static bool jp_skip(tern_jp *j) {                 // skip any JSON value
    jp_ws(j);
    if (j->p >= j->end || ++j->depth > 256) return false;
    bool ok = true;
    char c = *j->p;
    if (c == '"') { Str_t *s; ok = jp_str(j, &s); if (ok) rl_s(s); }
    else if (c == '{' || c == '[') {
        char close = c == '{' ? '}' : ']';
        j->p++;
        if (!jp_eat(j, close)) {
            do {
                if (c == '{') { Str_t *k; if (!jp_str(j, &k)) { ok = false; break; } rl_s(k); if (!jp_eat(j, ':')) { ok = false; break; } }
                if (!jp_skip(j)) { ok = false; break; }
            } while (jp_eat(j, ','));
            ok = ok && jp_eat(j, close);
        }
    } else if (c == 't' || c == 'f') { bool b; ok = jp_bool(j, &b); }
    else if (c == 'n') ok = jp_null(j);
    else { double d; bool i; ok = jp_number(j, &d, &i); }
    j->depth--;
    return ok;
}
