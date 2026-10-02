// Tern runtime: the C side of the time and log modules' newer functions (TERN_STD_TIME /
// TERN_STD_LOG): formatting and parsing (RFC 3339, strftime layouts), calendar fields, time
// zones (the system's local zone), durations, the monotonic clock, and structured logging.
TERN_TLS(char tern_time_err[200];)
static Str_t *tern_time_error(void) { return str_from(tern_time_err, (int64_t)strlen(tern_time_err)); }
static int64_t tern_mono_now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }

// split t (seconds since 1970, may be fractional or negative) into whole seconds + nanoseconds
static void tern_time_split(double t, time_t *sec, long *nsec) {
    double f = floor(t);
    *sec = (time_t)f;
    *nsec = (long)((t - f) * 1e9 + 0.5);
    if (*nsec >= 1000000000) { *sec += 1; *nsec -= 1000000000; }
}
static void tern_time_tm(double t, bool local, struct tm *tm, long *nsec, long *off) {
    time_t s;
    tern_time_split(t, &s, nsec);
    if (local) localtime_r(&s, tm); else gmtime_r(&s, tm);
    *off = local ? tm->tm_gmtoff : 0;
}
// strftime, plus %L (milliseconds, 3 digits) and %f (microseconds, 6 digits)
static size_t tern_time_format_fast(char *out, size_t cap, double t, const char *lay, size_t lay_n, bool local);
static Str_t *tern_time_format_c(double t, const char *lay, size_t lay_n, bool local) {
    char quick[512];
    size_t qn = tern_time_format_fast(quick, sizeof quick, t, lay, lay_n, local);
    if (qn) return str_from(quick, (int64_t)qn);
    struct tm tm;
    long ns, off;
    tern_time_tm(t, local, &tm, &ns, &off);
    char fmt[512], out[1024];
    size_t o = 0;
    for (size_t i = 0; i < lay_n && o + 8 < sizeof fmt; i++) {
        char ch = lay[i];
        if (ch == '%' && i + 1 < lay_n && (lay[i + 1] == 'L' || lay[i + 1] == 'f')) {
            o += (size_t)snprintf(fmt + o, sizeof fmt - o, lay[i + 1] == 'L' ? "%03ld" : "%06ld",
                                  lay[i + 1] == 'L' ? ns / 1000000 : ns / 1000);
            i++;
        } else {
            fmt[o++] = ch;
        }
    }
    fmt[o] = 0;
    size_t n = strftime(out, sizeof out, fmt, &tm);
    return str_from(out, (int64_t)n);
}
static Str_t *tern_time_format(double t, const Str_t *layout, bool local) { return tern_time_format_c(t, layout->data, layout->len, local); }
// (years outside 0..9999)
static Str_t *tern_time_rfc3339_slow(double t, bool local, bool ms) {
    struct tm tm;
    long ns, off;
    tern_time_tm(t, local, &tm, &ns, &off);
    char out[64];
    int n = snprintf(out, sizeof out, "%04d-%02d-%02dT%02d:%02d:%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                     tm.tm_hour, tm.tm_min, tm.tm_sec);
    if (ms || ns / 1000000) n += snprintf(out + n, sizeof out - n, ".%03ld", ns / 1000000);
    if (!local || off == 0) n += snprintf(out + n, sizeof out - n, "Z");
    else n += snprintf(out + n, sizeof out - n, "%c%02ld:%02ld", off < 0 ? '-' : '+', labs(off) / 3600, labs(off) % 3600 / 60);
    return str_from(out, n);
}
// the proleptic Gregorian date of a day number (days since 1970-01-01): tern_days_from_civil's inverse
static void tern_civil_from_days(int64_t z, int64_t *y, int *m, int *d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    uint32_t doe = (uint32_t)(z - era * 146097);
    uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int64_t)yoe + era * 400 + (*m <= 2);
}
static inline char *tern_put2(char *o, int v) { o[0] = (char)('0' + v / 10); o[1] = (char)('0' + v % 10); return o + 2; }
// "2026-09-28T06:45:12Z", with milliseconds when t has them ("...12.345Z"); local: "+02:00".
// UTC from the day number, digits written directly: 15x faster than gmtime_r + snprintf.
static Str_t *tern_time_rfc3339_ex(double t, bool local, bool ms) {
    char out[64];
    time_t s;
    long ns, off = 0;
    tern_time_split(t, &s, &ns);
    int64_t y;
    int mo, d, h, mi, sec;
    if (!local) {
        int64_t days = (int64_t)s / 86400, sod = (int64_t)s % 86400;
        if (sod < 0) { sod += 86400; days--; }
        tern_civil_from_days(days, &y, &mo, &d);
        h = (int)(sod / 3600); mi = (int)(sod / 60 % 60); sec = (int)(sod % 60);
    } else {
        struct tm tm;
        localtime_r(&s, &tm);
        y = (int64_t)tm.tm_year + 1900; mo = tm.tm_mon + 1; d = tm.tm_mday; h = tm.tm_hour; mi = tm.tm_min; sec = tm.tm_sec;
        off = tm.tm_gmtoff;
    }
    if (y < 0 || y > 9999) return tern_time_rfc3339_slow(t, local, ms);     // (printf's widths, as before)
    char *o = out;
    o = tern_put2(o, (int)(y / 100)); o = tern_put2(o, (int)(y % 100)); *o++ = '-';
    o = tern_put2(o, mo); *o++ = '-'; o = tern_put2(o, d); *o++ = 'T';
    o = tern_put2(o, h); *o++ = ':'; o = tern_put2(o, mi); *o++ = ':'; o = tern_put2(o, sec);
    long msv = ns / 1000000;
    if (ms || msv) { *o++ = '.'; *o++ = (char)('0' + msv / 100); o = tern_put2(o, (int)(msv % 100)); }
    if (!local || off == 0) *o++ = 'Z';
    else { long a = labs(off); *o++ = off < 0 ? '-' : '+'; o = tern_put2(o, (int)(a / 3600)); *o++ = ':'; o = tern_put2(o, (int)(a % 3600 / 60)); }
    return str_from(out, o - out);
}
static Str_t *tern_time_rfc3339(double t, bool local) { return tern_time_rfc3339_ex(t, local, false); }
// the usual numeric layouts (%Y %m %d %H %M %S %L %f %%, %F %T, any other text) written
// directly: no strftime; 0 when the layout has anything else (names, %Z, %j...), the year is
// outside 1000..9999, or it doesn't fit
static size_t tern_time_format_fast(char *out, size_t cap, double t, const char *lay, size_t lay_n, bool local) {
    time_t s;
    long ns;
    tern_time_split(t, &s, &ns);
    int64_t y;
    int mo, d, h, mi, sec;
    if (!local) {
        int64_t days = (int64_t)s / 86400, sod = (int64_t)s % 86400;
        if (sod < 0) { sod += 86400; days--; }
        tern_civil_from_days(days, &y, &mo, &d);
        h = (int)(sod / 3600); mi = (int)(sod / 60 % 60); sec = (int)(sod % 60);
    } else {
        struct tm tm;
        localtime_r(&s, &tm);
        y = (int64_t)tm.tm_year + 1900; mo = tm.tm_mon + 1; d = tm.tm_mday; h = tm.tm_hour; mi = tm.tm_min; sec = tm.tm_sec;
    }
    if (y < 1000 || y > 9999) return 0;          // (strftime pads years under 1000 differently by libc)
    char *o = out, *e = out + cap - 32;
    for (size_t i = 0; i < lay_n; i++) {
        if (o >= e) return 0;
        char ch = lay[i];
        if (ch != '%') { *o++ = ch; continue; }
        if (++i >= lay_n) return 0;
        switch (lay[i]) {
        case 'Y': o = tern_put2(o, (int)(y / 100)); o = tern_put2(o, (int)(y % 100)); break;
        case 'm': o = tern_put2(o, mo); break;
        case 'd': o = tern_put2(o, d); break;
        case 'H': o = tern_put2(o, h); break;
        case 'M': o = tern_put2(o, mi); break;
        case 'S': o = tern_put2(o, sec); break;
        case 'F': o = tern_put2(o, (int)(y / 100)); o = tern_put2(o, (int)(y % 100)); *o++ = '-'; o = tern_put2(o, mo); *o++ = '-'; o = tern_put2(o, d); break;
        case 'T': o = tern_put2(o, h); *o++ = ':'; o = tern_put2(o, mi); *o++ = ':'; o = tern_put2(o, sec); break;
        case 'L': { long v = ns / 1000000; *o++ = (char)('0' + v / 100); o = tern_put2(o, (int)(v % 100)); break; }
        case 'f': { long v = ns / 1000; *o++ = (char)('0' + v / 100000); o = tern_put2(o, (int)(v / 1000 % 100)); o = tern_put2(o, (int)(v / 10 % 100)); *o++ = (char)('0' + v % 10); break; }
        case '%': *o++ = '%'; break;
        default: return 0;
        }
    }
    return (size_t)(o - out);
}
// days since 1970-01-01 of a proleptic Gregorian date (no time zone involved)
static int64_t tern_days_from_civil(int64_t y, int64_t m, int64_t d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}
static double tern_time_utc_from(int64_t y, int64_t mo, int64_t d, int64_t h, int64_t mi, double s) {
    // months outside 1..12 carry into the year, like timegm
    int64_t m0 = mo - 1;
    y += m0 >= 0 ? m0 / 12 : -((11 - m0) / 12);
    m0 = ((m0 % 12) + 12) % 12;
    return (double)(tern_days_from_civil(y, m0 + 1, 1) + d - 1) * 86400.0 + (double)(h * 3600 + mi * 60) + s;
}
static double tern_time_date(int64_t y, int64_t mo, int64_t d, int64_t h, int64_t mi, int64_t s) {
    return tern_time_utc_from(y, mo, d, h, mi, (double)s);
}
static int tern_digits(const char **p, const char *e, int n, int *out) {
    int v = 0;
    for (int i = 0; i < n; i++, (*p)++) { if (*p >= e || **p < '0' || **p > '9') return 0; v = v * 10 + (**p - '0'); }
    *out = v;
    return 1;
}
// RFC 3339 / ISO 8601: "2026-09-28T06:45:12Z", "...12.345+02:00", "2026-09-28 06:45:12Z";
// 0.0 and time.error() set if s isn't one
static double tern_time_parse_rfc3339(const Str_t *s) {
    const char *p = s->data, *e = p + s->len;
    int y, mo, d, h, mi, sec;
    tern_time_err[0] = 0;
    if (!(tern_digits(&p, e, 4, &y) && p < e && *p++ == '-' && tern_digits(&p, e, 2, &mo) && p < e && *p++ == '-' &&
          tern_digits(&p, e, 2, &d) && p < e && (*p == 'T' || *p == 't' || *p == ' ') && ++p &&
          tern_digits(&p, e, 2, &h) && p < e && *p++ == ':' && tern_digits(&p, e, 2, &mi) && p < e && *p++ == ':' &&
          tern_digits(&p, e, 2, &sec)) || mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || sec > 60) {
        snprintf(tern_time_err, sizeof tern_time_err, "not an RFC 3339 time: %.*s", (int)(s->len > 60 ? 60 : s->len), s->data);
        return 0.0;
    }
    double frac = 0.0, scale = 0.1;
    if (p < e && (*p == '.' || *p == ',')) {
        p++;
        if (p >= e || *p < '0' || *p > '9') { snprintf(tern_time_err, sizeof tern_time_err, "not an RFC 3339 time: bad fraction"); return 0.0; }
        for (; p < e && *p >= '0' && *p <= '9'; p++, scale /= 10) frac += (*p - '0') * scale;
    }
    long off = 0;
    if (p < e && (*p == 'Z' || *p == 'z')) p++;
    else if (p < e && (*p == '+' || *p == '-')) {
        int sign = *p++ == '-' ? -1 : 1, oh, om;
        if (!tern_digits(&p, e, 2, &oh) || p >= e || *p++ != ':' || !tern_digits(&p, e, 2, &om)) {
            snprintf(tern_time_err, sizeof tern_time_err, "not an RFC 3339 time: bad offset");
            return 0.0;
        }
        off = sign * (oh * 3600 + om * 60);
    } else {
        snprintf(tern_time_err, sizeof tern_time_err, "not an RFC 3339 time: no time zone (Z or +hh:mm)");
        return 0.0;
    }
    if (p != e) { snprintf(tern_time_err, sizeof tern_time_err, "not an RFC 3339 time: extra text"); return 0.0; }
    return tern_time_utc_from(y, mo, d, h, mi, (double)sec + frac) - (double)off;
}
// strptime layout; the fields are read as UTC (local: in the local time zone)
static double tern_time_parse(const Str_t *s, const Str_t *layout, bool local) {
    char *str = tern_cstr(s), *fmt = tern_cstr(layout);
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_mday = 1;
    tm.tm_isdst = -1;
    const char *end = strptime(str, fmt, &tm);
    double r = 0.0;
    tern_time_err[0] = 0;
    if (!end || *end) {
        snprintf(tern_time_err, sizeof tern_time_err, "\"%.60s\" doesn't match the layout \"%.60s\"", str, fmt);
    } else if (local) {
        r = (double)mktime(&tm);
    } else {
        r = tern_time_utc_from(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    }
    free(str); free(fmt);
    return r;
}
static int64_t tern_time_offset(double t) {       // the local zone's offset from UTC at t, in seconds
    struct tm tm;
    long ns, off;
    tern_time_tm(t, true, &tm, &ns, &off);
    return off;
}
typedef struct { int64_t year, month, day, hour, minute, second, nano, weekday, yday, offset; } tern_date;
static tern_date tern_time_fields(double t, bool local) {
    struct tm tm;
    long ns, off;
    tern_time_tm(t, local, &tm, &ns, &off);
    tern_date d = { tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, ns, tm.tm_wday, tm.tm_yday + 1, off };
    return d;
}
// durations: "1h2m3.5s", "250ms", "12us", "0s" (Go's style)
static Str_t *tern_duration_str(double secs) {
    char out[64];
    int n = 0;
    if (secs < 0) { out[n++] = '-'; secs = -secs; }
    if (secs == 0) n += snprintf(out + n, sizeof out - n, "0s");
    else if (secs < 1e-6) n += snprintf(out + n, sizeof out - n, "%.0fns", secs * 1e9);
    else if (secs < 1e-3) n += snprintf(out + n, sizeof out - n, "%.4gus", secs * 1e6);
    else if (secs < 1) n += snprintf(out + n, sizeof out - n, "%.4gms", secs * 1e3);
    else {
        int64_t whole = (int64_t)secs, h = whole / 3600, m = whole % 3600 / 60;
        double s = secs - (double)(h * 3600 + m * 60);
        if (h) n += snprintf(out + n, sizeof out - n, "%lldh", (long long)h);
        if (h || m) n += snprintf(out + n, sizeof out - n, "%lldm", (long long)m);
        char sb[32];
        snprintf(sb, sizeof sb, "%.3f", s);
        size_t k = strlen(sb);
        while (k && sb[k - 1] == '0') sb[--k] = 0;           // 3.500 -> 3.5, 3.000 -> 3
        if (k && sb[k - 1] == '.') sb[--k] = 0;
        n += snprintf(out + n, sizeof out - n, "%ss", sb);
    }
    return str_from(out, n);
}
// "1h30m", "2.5s", "300ms", "-1m", "7d", "2w" -> seconds; 0.0 and time.error() set if s isn't one
static double tern_duration_parse(const Str_t *s) {
    const char *p = s->data, *e = p + s->len;
    tern_time_err[0] = 0;
    double sign = 1, total = 0;
    if (p < e && (*p == '-' || *p == '+')) sign = *p++ == '-' ? -1 : 1;
    if (p == e) goto bad;
    if (e - p == 1 && *p == '0') return 0.0;
    while (p < e) {
        const char *num = p;
        while (p < e && ((*p >= '0' && *p <= '9') || *p == '.')) p++;
        if (p == num) goto bad;
        double v = strtod(num, NULL);
        const char *u = p;
        while (p < e && !((*p >= '0' && *p <= '9') || *p == '.')) p++;
        size_t un = (size_t)(p - u);
        double mul;
        if (un == 1 && *u == 'w') mul = 604800; else if (un == 1 && *u == 'd') mul = 86400;
        else if (un == 1 && *u == 'h') mul = 3600; else if (un == 1 && *u == 'm') mul = 60; else if (un == 1 && *u == 's') mul = 1;
        else if (un == 2 && !memcmp(u, "ms", 2)) mul = -1e3; else if (un == 2 && !memcmp(u, "us", 2)) mul = -1e6;
        else if (un == 3 && !memcmp(u, "\xc2\xb5s", 3)) mul = -1e6; else if (un == 2 && !memcmp(u, "ns", 2)) mul = -1e9;
        else goto bad;
        total += mul < 0 ? v / -mul : v * mul;          // (divide for the small units: 45us is exactly 45/1e6)
    }
    return sign * total;
bad:
    snprintf(tern_time_err, sizeof tern_time_err, "not a duration: \"%.40s\" (write e.g. \"1h30m\", \"7d\", \"2.5s\", \"300ms\")", s->data);
    (void)s;
    return 0.0;
}

// ---- log: one line per call on stderr (a single write, so lines from threads don't mix)
enum { TERN_LOG_DEBUG, TERN_LOG_INFO, TERN_LOG_WARN, TERN_LOG_ERROR, TERN_LOG_OFF };
static int tern_log_level = -1, tern_log_format = -1;          // format: 0 logfmt, 1 json, 2 text
static int tern_log_keep_level = -1;                            // log.recent keeps these (warn)
static const char *tern_log_names[4] = { "debug", "info", "warn", "error" };
static int tern_log_level_of(const char *s) {
    for (int i = 0; i < 4; i++) if (!strcasecmp(s, tern_log_names[i])) return i;
    if (!strcasecmp(s, "warning")) return TERN_LOG_WARN;
    if (!strcasecmp(s, "off") || !strcasecmp(s, "none")) return TERN_LOG_OFF;
    return -1;
}
static void tern_log_init(void) {
    if (__atomic_load_n(&tern_log_level, __ATOMIC_RELAXED) >= 0) return;
    if (tern_log_keep_level < 0) tern_log_keep_level = TERN_LOG_WARN;
    const char *l = getenv("TERN_LOG_LEVEL"), *f = getenv("TERN_LOG_FORMAT");
    int lv = l ? tern_log_level_of(l) : -1;
    __atomic_store_n(&tern_log_format, f && !strcasecmp(f, "json") ? 1 : f && !strcasecmp(f, "text") ? 2 : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&tern_log_level, lv >= 0 ? lv : TERN_LOG_INFO, __ATOMIC_RELAXED);
}
// worth formatting: printed, or kept for log.recent
static bool tern_log_enabled(int64_t level) { tern_log_init(); return level >= tern_log_level || level >= tern_log_keep_level; }
static bool tern_log_set_level(const Str_t *name) {
    char b[16];
    snprintf(b, sizeof b, "%.*s", (int)(name->len < 15 ? name->len : 15), name->data);
    int lv = tern_log_level_of(b);
    tern_log_init();
    if (lv < 0) return false;
    __atomic_store_n(&tern_log_level, lv, __ATOMIC_RELAXED);
    return true;
}
static bool tern_log_set_format(const Str_t *name) {
    int f = str_eq_lit(name, "logfmt", 6) ? 0 : str_eq_lit(name, "json", 4) ? 1 : str_eq_lit(name, "text", 4) ? 2 : -1;
    tern_log_init();
    if (f < 0) return false;
    __atomic_store_n(&tern_log_format, f, __ATOMIC_RELAXED);
    return true;
}
static void tern_logfmt_val(Str_t **o, const char *p, int64_t n) {
    bool quote = n == 0;
    for (int64_t i = 0; i < n && !quote; i++) quote = p[i] <= ' ' || p[i] == '"' || p[i] == '=' || p[i] == '\\';
    if (!quote) { str_append_raw(o, p, n); return; }
    Str_t *tmp = str_from(p, n);
    str_append_json(o, tmp);                      // (JSON string escaping is what logfmt readers expect)
    rl_s(tmp);
}
// the most recent records at or above tern_log_keep_level (warn by default), for error
// reporters (Sentry breadcrumbs): log.recent(n) returns them as JSON, oldest first
#define TERN_LOG_RING 100
static char *tern_log_ring[TERN_LOG_RING];
static int tern_log_ring_next, tern_log_ring_lock;
static void tern_log_remember(int64_t level, const Str_t *msg, const StrArr_t *kv) {
    Str_t *j = TERN_EMPTY_STR;
    char t[40];
    int n = snprintf(t, sizeof t, "{\"time\":%.3f,\"level\":\"", tern_time_now());
    str_append_raw(&j, t, n);
    str_append_raw(&j, tern_log_names[level < 0 ? 0 : level > 3 ? 3 : level], (int64_t)strlen(tern_log_names[level < 0 ? 0 : level > 3 ? 3 : level]));
    str_append_raw(&j, "\",\"msg\":", 8);
    str_append_json(&j, msg);
    str_append_raw(&j, ",\"fields\":{", 11);
    for (uint32_t i = 0; i + 1 < kv->len; i += 2) {
        if (i) str_append_raw(&j, ",", 1);
        str_append_json(&j, (Str_t *)tern_dec(kv->data[i]));
        str_append_raw(&j, ":", 1);
        str_append_json(&j, (Str_t *)tern_dec(kv->data[i + 1]));
    }
    str_append_raw(&j, "}}", 2);
    char *copy = (char *)malloc(j->len + 1);
    if (!copy) tern_oom();
    memcpy(copy, j->data, j->len);
    copy[j->len] = 0;
    rl_s(j);
    tern_lock(&tern_log_ring_lock);
    free(tern_log_ring[tern_log_ring_next]);
    tern_log_ring[tern_log_ring_next] = copy;
    tern_log_ring_next = (tern_log_ring_next + 1) % TERN_LOG_RING;
    tern_unlock(&tern_log_ring_lock);
}
static Str_t *tern_log_recent(int64_t n) {
    if (n > TERN_LOG_RING) n = TERN_LOG_RING;
    Str_t *o = TERN_EMPTY_STR;
    str_append_raw(&o, "[", 1);
    bool first = true;
    tern_lock(&tern_log_ring_lock);
    for (int64_t k = n; k >= 1; k--) {
        char *r = tern_log_ring[(tern_log_ring_next - k + TERN_LOG_RING * 2) % TERN_LOG_RING];
        if (!r) continue;
        if (!first) str_append_raw(&o, ",", 1);
        first = false;
        str_append_raw(&o, r, (int64_t)strlen(r));
    }
    tern_unlock(&tern_log_ring_lock);
    str_append_raw(&o, "]", 1);
    return o;
}
static bool tern_log_keep(const Str_t *name) {
    char b[16];
    snprintf(b, sizeof b, "%.*s", (int)(name->len < 15 ? name->len : 15), name->data);
    int lv = tern_log_level_of(b);
    if (lv < 0) return false;
    tern_log_keep_level = lv;
    return true;
}
static void tern_log_write(int64_t level, const Str_t *msg, const StrArr_t *kv) {
    tern_log_init();
    if (level >= tern_log_keep_level && tern_log_keep_level < TERN_LOG_OFF) tern_log_remember(level, msg, kv);
    if (level < tern_log_level) return;
    double now = tern_time_now();
    Str_t *ts = tern_log_format == 2 ? tern_time_format_c(now, "%Y-%m-%d %H:%M:%S.%L", 20, false)
                                     : tern_time_rfc3339_ex(now, false, true);
    Str_t *o = TERN_EMPTY_STR;
    const char *lv = tern_log_names[level < 0 ? 0 : level > 3 ? 3 : level];
    if (tern_log_format == 1) {
        str_append_raw(&o, "{\"time\":\"", 9); str_append(&o, ts);
        str_append_raw(&o, "\",\"level\":\"", 11); str_append_raw(&o, lv, (int64_t)strlen(lv));
        str_append_raw(&o, "\",\"msg\":", 8); str_append_json(&o, msg);
        for (uint32_t i = 0; i + 1 < kv->len; i += 2) {
            str_append_raw(&o, ",", 1);
            str_append_json(&o, (Str_t *)tern_dec(kv->data[i]));
            str_append_raw(&o, ":", 1);
            str_append_json(&o, (Str_t *)tern_dec(kv->data[i + 1]));
        }
        str_append_raw(&o, "}\n", 2);
    } else if (tern_log_format == 2) {
        char up[8];
        int k = 0;
        for (; lv[k]; k++) up[k] = (char)(lv[k] - 32);
        for (; k < 5; k++) up[k] = ' ';
        str_append(&o, ts); str_append_raw(&o, " ", 1); str_append_raw(&o, up, 5); str_append_raw(&o, " ", 1);
        str_append(&o, msg);
        for (uint32_t i = 0; i + 1 < kv->len; i += 2) {
            Str_t *v = (Str_t *)tern_dec(kv->data[i + 1]);
            str_append_raw(&o, " ", 1); str_append(&o, (Str_t *)tern_dec(kv->data[i])); str_append_raw(&o, "=", 1);
            tern_logfmt_val(&o, v->data, v->len);
        }
        str_append_raw(&o, "\n", 1);
    } else {
        str_append_raw(&o, "time=", 5); str_append(&o, ts);
        str_append_raw(&o, " level=", 7); str_append_raw(&o, lv, (int64_t)strlen(lv));
        str_append_raw(&o, " msg=", 5); tern_logfmt_val(&o, msg->data, msg->len);
        for (uint32_t i = 0; i + 1 < kv->len; i += 2) {
            Str_t *v = (Str_t *)tern_dec(kv->data[i + 1]);
            str_append_raw(&o, " ", 1); str_append(&o, (Str_t *)tern_dec(kv->data[i])); str_append_raw(&o, "=", 1);
            tern_logfmt_val(&o, v->data, v->len);
        }
        str_append_raw(&o, "\n", 1);
    }
    fflush(stdout);
    const char *p = o->data;
    size_t n = o->len;
    while (n > 0) { ssize_t w = write(2, p, n); if (w <= 0) { if (w < 0 && errno == EINTR) continue; break; } p += w; n -= (size_t)w; }
    rl_s(o);
    rl_s(ts);
}
