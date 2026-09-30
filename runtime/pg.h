// Tern runtime: what the decoders the compiler writes for pg.fetch call (TERN_STD_PG, in
// programs that import pg). The PostgreSQL client itself is Tern: library/pg (wire.tn has
// the protocol). Rows reach a decoder as whole DataRow messages; a field is text, or for
// numbers and booleans of a prepared statement binary; these read it into the field's type.

// why a decoder refused a row (tern_pgd_misfit): per thread, read right away by pg.fetch
TERN_TLS(char tern_pg_err[512];)

static inline uint32_t tern_pg_be32(const char *p) {
    return (uint32_t)(uint8_t)p[0] << 24 | (uint32_t)(uint8_t)p[1] << 16 | (uint32_t)(uint8_t)p[2] << 8 | (uint8_t)p[3];
}
static inline int tern_pg_be16(const char *p) { return (int)((uint32_t)(uint8_t)p[0] << 8 | (uint8_t)p[1]); }
static inline uint64_t tern_pg_be64(const char *p) { return (uint64_t)tern_pg_be32(p) << 32 | tern_pg_be32(p + 4); }

// a binary field (by its type) -> a number, a bool, text; false: its type doesn't give one
static bool tern_pgd_bin_int(const char *p, int32_t n, uint32_t oid, int64_t *out) {
    if (oid == 20 && n == 8) *out = (int64_t)tern_pg_be64(p);
    else if (oid == 23 && n == 4) *out = (int32_t)tern_pg_be32(p);
    else if (oid == 26 && n == 4) *out = tern_pg_be32(p);
    else if (oid == 21 && n == 2) *out = (int16_t)tern_pg_be16(p);
    else if (oid == 16 && n == 1) *out = p[0] != 0;
    else return false;
    return true;
}
static bool tern_pgd_bin_float(const char *p, int32_t n, uint32_t oid, double *out) {
    if (oid == 701 && n == 8) { uint64_t u = tern_pg_be64(p); memcpy(out, &u, 8); return true; }
    if (oid == 700 && n == 4) { uint32_t u = tern_pg_be32(p); float f; memcpy(&f, &u, 4); *out = f; return true; }
    int64_t i;
    if (oid != 16 && tern_pgd_bin_int(p, n, oid, &i)) { *out = (double)i; return true; }
    return false;
}
static Str_t *tern_pgd_bin_text(const char *p, int32_t n, uint32_t oid) {     // as PostgreSQL writes it
    char b[48];
    int64_t i;
    double d;
    if (oid == 16 && n == 1) return tern_chars[p[0] ? 't' : 'f'];
    if (tern_pgd_bin_int(p, n, oid, &i)) return str_from(b, tern_itoa(b, i));
    if (tern_pgd_bin_float(p, n, oid, &d)) {
        if (isnan(d)) return str_from("NaN", 3);
        if (isinf(d)) return d > 0 ? str_from("Infinity", 8) : str_from("-Infinity", 9);
        return str_from(b, tern_fmt_float(b, sizeof b, d));
    }
    return str_from(p, n);
}
// text fields -> numbers, for the decoders (false: not one)
static bool tern_pgd_int(const char *p, int32_t n, int64_t *out) {
    if (n <= 0 || n > 20) return false;
    int i = p[0] == '-';
    if (i == n) return false;
    uint64_t v = 0;
    for (; i < n; i++) { unsigned d = (unsigned)(p[i] - '0'); if (d > 9) return false; v = v * 10 + d; }
    *out = p[0] == '-' ? -(int64_t)v : (int64_t)v;
    return true;
}
// a timestamp / timestamptz / date as PostgreSQL writes it (2026-09-28 20:10:30.123456+00,
// ...-06:30, no zone = UTC, infinity) -> seconds since 1970 (UTC), like time.now()
static bool tern_pgd_time(const char *p, int32_t n, double *out) {
    const char *e = p + n;
    if (n == 8 && !memcmp(p, "infinity", 8)) { *out = INFINITY; return true; }
    if (n == 9 && !memcmp(p, "-infinity", 9)) { *out = -INFINITY; return true; }
    int v[6] = { 0, 1, 1, 0, 0, 0 };
    static const char seps[] = "x-- ::";                // (the one before field k)
    for (int k = 0; k < 6; k++) {
        if (k > 0) {
            if (p >= e) { if (k == 3) break; return false; }
            if (*p != seps[k] && !(k == 3 && *p == 'T')) return false;
            p++;
        }
        int digits = 0, x = 0;
        while (p < e && *p >= '0' && *p <= '9' && digits < (k ? 2 : 6)) { x = x * 10 + (*p++ - '0'); digits++; }
        if (digits < (k ? 2 : 4)) return false;
        v[k] = x;
    }
    double frac = 0, scale = 0.1;
    if (p < e && *p == '.') for (p++; p < e && *p >= '0' && *p <= '9'; p++, scale /= 10) frac += (*p - '0') * scale;
    long off = 0;
    if (p < e && (*p == '+' || *p == '-')) {
        int sign = *p++ == '-' ? -1 : 1, part[3] = { 0, 0, 0 };
        for (int k = 0; k < 3 && p < e; k++) {
            if (k > 0) { if (*p != ':') break; p++; }
            if (e - p < 2 || p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9') return false;
            part[k] = (p[0] - '0') * 10 + (p[1] - '0');
            p += 2;
        }
        off = sign * (part[0] * 3600L + part[1] * 60L + part[2]);
    }
    if (p != e || v[1] < 1 || v[1] > 12 || v[2] < 1 || v[2] > 31) return false;
    // days since 1970-01-01 (H. Hinnant's days_from_civil)
    long y = v[0] - (v[1] <= 2);
    long era = (y >= 0 ? y : y - 399) / 400;
    long yoe = y - era * 400, mp = (v[1] + 9) % 12;
    long doy = (153 * mp + 2) / 5 + v[2] - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long days = era * 146097 + doe - 719468;
    *out = (double)days * 86400.0 + v[3] * 3600.0 + v[4] * 60.0 + v[5] + frac - (double)off;
    return true;
}
static bool tern_pgd_float(const char *p, int32_t n, double *out) {
    char buf[64];
    if (n <= 0 || n >= (int32_t)sizeof buf) return false;
    memcpy(buf, p, (size_t)n);
    buf[n] = 0;
    char *end;
    *out = strtod(buf, &end);
    if (end == buf + n) return true;
    return n >= 8 && tern_pgd_time(p, n, out);          // a timestamp into a float field
}
static bool tern_pgd_bool(const char *p, int32_t n, bool *out) {
    if (n <= 0) return false;
    *out = p[0] == 't' || p[0] == '1';
    return true;
}
// A one-dimensional array in PostgreSQL's text form ({1,2}, {a,"b c","d\"e"}) -> its
// elements as [str] in *out. 1: done; 0: not such an array (nested, malformed); -1: it has
// a NULL element. (A field of type [int] etc. reads the elements from these.)
static int tern_pg_array_split(const char *p, int32_t n, StrArr_t **out) {
    StrArr_t *a = (StrArr_t *)tern_base;
    const char *e = p + n;
    if (n < 2 || p[0] != '{' || e[-1] != '}') return 0;
    p++; e--;
    int rc = 1;
    char *buf = NULL; size_t cap = 0;
    while (p < e) {
        size_t len = 0;
        if (*p == '"') {                               // quoted: \x is x
            p++;
            while (p < e && *p != '"') {
                if (*p == '\\' && p + 1 < e) p++;
                if (len == cap) { cap = cap ? cap * 2 : 64; char *nb = (char *)realloc(buf, cap); if (!nb) tern_oom(); buf = nb; }
                buf[len++] = *p++;
            }
            if (p >= e) { rc = 0; break; }
            p++;
            a = strarr_push(a, str_from(buf, (int64_t)len));
        } else {
            const char *s = p;
            while (p < e && *p != ',') p++;
            if (s == p || *s == '{') { rc = 0; break; }             // empty or nested
            if (p - s == 4 && !memcmp(s, "NULL", 4)) { rc = -1; break; }
            a = strarr_push(a, str_from(s, p - s));
        }
        if (p < e) {
            if (*p != ',') { rc = 0; break; }
            p++;
        }
    }
    free(buf);
    if (rc != 1) {
        for (uint32_t i = 0; i < a->len; i++) rl_s((Str_t *)tern_dec(a->data[i]));
        if ((char *)a != tern_base) tern_block_free(a);
        return rc;
    }
    *out = a;
    return 1;
}
// a field in either format, into the field types that read numbers, booleans and text
static inline bool tern_pgd_int_f(const char *p, int32_t n, int bin, uint32_t oid, int64_t *out) {
    return bin ? oid != 16 && tern_pgd_bin_int(p, n, oid, out) : tern_pgd_int(p, n, out);
}
static inline bool tern_pgd_float_f(const char *p, int32_t n, int bin, uint32_t oid, double *out) {
    return bin ? tern_pgd_bin_float(p, n, oid, out) : tern_pgd_float(p, n, out);
}
static inline bool tern_pgd_bool_f(const char *p, int32_t n, int bin, uint32_t oid, bool *out) {
    int64_t i;
    if (!bin) return tern_pgd_bool(p, n, out);
    if (!tern_pgd_bin_int(p, n, oid, &i)) return false;
    *out = i != 0;
    return true;
}
static inline Str_t *tern_pgd_text_f(const char *p, int32_t n, int bin, uint32_t oid) {
    return bin ? tern_pgd_bin_text(p, n, oid) : str_from(p, n);
}
static void tern_pgd_misfit(const char *field, const char *p, int32_t n);
// ... and a value that doesn't fit, shown as text
static void tern_pgd_misfit_f(const char *field, const char *p, int32_t n, int bin, uint32_t oid) {
    if (!bin || n < 0) { tern_pgd_misfit(field, p, n); return; }
    Str_t *t = tern_pgd_bin_text(p, n, oid);
    tern_pgd_misfit(field, t->data, (int32_t)t->len);
    rl_s(t);
}
// a value that doesn't fit its field -> pg.error(): the value "seven" doesn't fit n: int
static void tern_pgd_misfit(const char *field, const char *p, int32_t n) {
    snprintf(tern_pg_err, sizeof tern_pg_err, "the value \"%.*s%s\" doesn't fit %s", n > 60 ? 60 : (int)n, p, n > 60 ? "..." : "", field);
}

// pg._decode_error: why the decoder just refused a row (tern_pgd_misfit), for pg.fetch's Err;
// cleared by reading
static Str_t *tern_pgd_take_error(void) {
    Str_t *s = str_from(tern_pg_err, (int64_t)strlen(tern_pg_err));
    tern_pg_err[0] = 0;
    return s;
}
