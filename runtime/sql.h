// Tern runtime: what the row decoders the compiler writes for sql.decode_rows call
// (TERN_STD_SQL). A database driver (a package: pg, sqlite, ...) hands over its rows in the
// format library/std/sql.tn describes: a header naming the columns and how their values are
// written, then the rows, each field length-prefixed. These read one field into a struct
// field's type.
// Does text (a database label) name the enum variant `name`? Exactly, or
// ignoring case and _ - and spaces: "in_progress", "IN-PROGRESS", "in progress" all name
// InProgress. (The generated tern_ev_<enum> tries every variant exactly before any loosely; the json
// module has its own, json._loose.)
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

// why a decoder refused a row (tern_sqld_misfit): per thread, read right away by the driver
TERN_TLS(char tern_sql_err[512];)

// how a column's values are written (sql.TEXT ...); TAGGED: each value's first byte says
enum { TERN_SQL_TEXT, TERN_SQL_INT, TERN_SQL_FLOAT, TERN_SQL_BOOL, TERN_SQL_UINT, TERN_SQL_TAGGED };

static inline uint32_t tern_sql_be32(const char *p) {
    return (uint32_t)(uint8_t)p[0] << 24 | (uint32_t)(uint8_t)p[1] << 16 | (uint32_t)(uint8_t)p[2] << 8 | (uint8_t)p[3];
}
static inline int tern_sql_be16(const char *p) { return (int)((uint32_t)(uint8_t)p[0] << 8 | (uint8_t)p[1]); }
static inline uint64_t tern_sql_be64(const char *p) { return (uint64_t)tern_sql_be32(p) << 32 | tern_sql_be32(p + 4); }

// a binary field (by its format) -> a number, a bool, text; false: its format doesn't give one
static bool tern_sqld_bin_int(const char *p, int32_t n, int fmt, int64_t *out) {
    if (fmt == TERN_SQL_INT) {
        if (n == 8) *out = (int64_t)tern_sql_be64(p);
        else if (n == 4) *out = (int32_t)tern_sql_be32(p);
        else if (n == 2) *out = (int16_t)tern_sql_be16(p);
        else if (n == 1) *out = (int8_t)p[0];
        else return false;
    } else if (fmt == TERN_SQL_UINT) {
        if (n == 4) *out = tern_sql_be32(p);
        else if (n == 2) *out = tern_sql_be16(p);
        else if (n == 1) *out = (uint8_t)p[0];
        else if (n == 8 && !(p[0] & 0x80)) *out = (int64_t)tern_sql_be64(p);
        else return false;
    } else if (fmt == TERN_SQL_BOOL && n == 1) *out = p[0] != 0;
    else return false;
    return true;
}
static bool tern_sqld_bin_float(const char *p, int32_t n, int fmt, double *out) {
    if (fmt == TERN_SQL_FLOAT && n == 8) { uint64_t u = tern_sql_be64(p); memcpy(out, &u, 8); return true; }
    if (fmt == TERN_SQL_FLOAT && n == 4) { uint32_t u = tern_sql_be32(p); float f; memcpy(&f, &u, 4); *out = f; return true; }
    int64_t i;
    if (fmt != TERN_SQL_BOOL && tern_sqld_bin_int(p, n, fmt, &i)) { *out = (double)i; return true; }
    return false;
}
static Str_t *tern_sqld_bin_text(const char *p, int32_t n, int fmt) {     // as a database writes it
    char b[48];
    int64_t i;
    double d;
    if (fmt == TERN_SQL_BOOL && n == 1) return tern_chars[p[0] ? 't' : 'f'];
    if (tern_sqld_bin_int(p, n, fmt, &i)) return str_from(b, tern_itoa(b, i));
    if (tern_sqld_bin_float(p, n, fmt, &d)) {
        if (isnan(d)) return str_from("NaN", 3);
        if (isinf(d)) return d > 0 ? str_from("Infinity", 8) : str_from("-Infinity", 9);
        return str_from(b, tern_fmt_float(b, sizeof b, d));
    }
    return str_from(p, n);
}
// text fields -> numbers, for the decoders (false: not one)
static bool tern_sqld_int(const char *p, int32_t n, int64_t *out) {
    if (n <= 0 || n > 20) return false;
    int i = p[0] == '-';
    if (i == n) return false;
    uint64_t v = 0;
    for (; i < n; i++) { unsigned d = (unsigned)(p[i] - '0'); if (d > 9) return false; v = v * 10 + d; }
    *out = p[0] == '-' ? -(int64_t)v : (int64_t)v;
    return true;
}
// a timestamp / date as databases write it (2026-09-28 20:10:30.123456+00, ...-06:30,
// 2026-09-28T20:10:30Z, no zone = UTC, infinity) -> seconds since 1970 (UTC), like time.now()
static bool tern_sqld_time(const char *p, int32_t n, double *out) {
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
    if (p < e && *p == 'Z') p++;
    else if (p < e && (*p == '+' || *p == '-')) {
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
static bool tern_sqld_float(const char *p, int32_t n, double *out) {
    char buf[64];
    if (n <= 0 || n >= (int32_t)sizeof buf) return false;
    memcpy(buf, p, (size_t)n);
    buf[n] = 0;
    char *end;
    *out = strtod(buf, &end);
    if (end == buf + n) return true;
    return n >= 8 && tern_sqld_time(p, n, out);          // a timestamp into a float field
}
static bool tern_sqld_bool(const char *p, int32_t n, bool *out) {
    if (n <= 0) return false;
    *out = p[0] == 't' || p[0] == '1';
    return true;
}
// A one-dimensional array in PostgreSQL's text form ({1,2}, {a,"b c","d\"e"}) -> its
// elements as [str] in *out. 1: done; 0: not such an array (nested, malformed); -1: it has
// a NULL element. (A field of type [int] etc. reads the elements from these.)
static int tern_sql_array_split(const char *p, int32_t n, StrArr_t **out) {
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
// a field in any format, into the field types that read numbers, booleans and text
static inline bool tern_sqld_int_f(const char *p, int32_t n, int fmt, int64_t *out) {
    return fmt ? fmt != TERN_SQL_BOOL && tern_sqld_bin_int(p, n, fmt, out) : tern_sqld_int(p, n, out);
}
static inline bool tern_sqld_float_f(const char *p, int32_t n, int fmt, double *out) {
    return fmt ? tern_sqld_bin_float(p, n, fmt, out) : tern_sqld_float(p, n, out);
}
static inline bool tern_sqld_bool_f(const char *p, int32_t n, int fmt, bool *out) {
    int64_t i;
    if (!fmt) return tern_sqld_bool(p, n, out);
    if (!tern_sqld_bin_int(p, n, fmt, &i)) return false;
    *out = i != 0;
    return true;
}
static inline Str_t *tern_sqld_text_f(const char *p, int32_t n, int fmt) {
    return fmt ? tern_sqld_bin_text(p, n, fmt) : str_from(p, n);
}
// a value that doesn't fit its field -> sql.decode_error(): the value "seven" doesn't fit n: int
static void tern_sqld_misfit(const char *field, const char *p, int32_t n) {
    snprintf(tern_sql_err, sizeof tern_sql_err, "the value \"%.*s%s\" doesn't fit %s", n > 60 ? 60 : (int)n, p, n > 60 ? "..." : "", field);
}
// ... shown as text
static void tern_sqld_misfit_f(const char *field, const char *p, int32_t n, int fmt) {
    if (!fmt || n < 0) { tern_sqld_misfit(field, p, n); return; }
    Str_t *t = tern_sqld_bin_text(p, n, fmt);
    tern_sqld_misfit(field, t->data, (int32_t)t->len);
    rl_s(t);
}
// The header: per column its format and name; map[c] gets the field it fills (-1: none,
// via match) and map[nc + c] its format. NULL: malformed. *pp moves past it.
static int *tern_sqld_header(const char **pp, const char *e, uint32_t *ncp, int *map_s, int (*match)(const char *, uint32_t, bool *), bool *seen) {
    const char *p = *pp;
    uint32_t nc;
    if (e - p < 4) return NULL;
    memcpy(&nc, p, 4); p += 4;
    if (nc > 65535) return NULL;
    int *map = nc <= 64 ? map_s : (int *)malloc(sizeof(int) * 2 * nc);
    if (!map) tern_oom();
    for (uint32_t c = 0; c < nc; c++) {
        uint32_t fmt, len;
        if (e - p < 8) { if (map != map_s) free(map); return NULL; }
        memcpy(&fmt, p, 4); memcpy(&len, p + 4, 4); p += 8;
        if ((uint32_t)(e - p) < len || fmt > TERN_SQL_TAGGED) { if (map != map_s) free(map); return NULL; }
        map[nc + c] = (int)fmt;
        map[c] = match(p, len, seen);
        p += len;
    }
    *pp = p;
    *ncp = nc;
    return map;
}

// past one row (into a single struct, the rows after the first are only counted)
static bool tern_sqld_skip(const char **pp, const char *e) {
    const char *p = *pp;
    if (e - p < 7 || *p != 'D') return false;
    uint32_t m = tern_sql_be32(p + 1);
    if (m < 6 || m > (uint64_t)(e - p - 1)) return false;
    *pp = p + 1 + m;
    return true;
}

// sql.decode_error: why the decoder just refused a row (tern_sqld_misfit); cleared by reading
static Str_t *tern_sqld_take_error(void) {
    Str_t *s = str_from(tern_sql_err, (int64_t)strlen(tern_sql_err));
    tern_sql_err[0] = 0;
    return s;
}
