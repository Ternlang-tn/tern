// Tern runtime: what the time and log modules (library/std/time.tn, log.tn) need from the
// system (TERN_STD_TIME / TERN_STD_LOG): the monotonic clock, the local time zone (fields,
// name, mktime), time.error()'s per-thread message, and one write(2) of a log line.
TERN_TLS(char tern_time_err[200];)
static Str_t *tern_time_error(void) { return str_from(tern_time_err, (int64_t)strlen(tern_time_err)); }
static void tern_time_set_error(const Str_t *s) {
    size_t n = s->len < sizeof tern_time_err - 1 ? s->len : sizeof tern_time_err - 1;
    memcpy(tern_time_err, s->data, n);
    tern_time_err[n] = 0;
}
static int64_t tern_mono_now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }

// split t (seconds since 1970, may be fractional or negative) into whole seconds + nanoseconds
// (as time.tn's _split does)
static void tern_time_split(double t, time_t *sec, long *nsec) {
    double f = floor(t);
    *sec = (time_t)f;
    *nsec = (long)((t - f) * 1e9 + 0.5);
    if (*nsec >= 1000000000) { *sec += 1; *nsec -= 1000000000; }
}
#ifdef _WIN32
#define TERN_GMTOFF(t, tm) tern_w_utcoff(t, &(tm))
#else
#define TERN_GMTOFF(t, tm) (tm).tm_gmtoff
#endif
typedef struct { int64_t year, month, day, hour, minute, second, nano, weekday, yday, offset; } tern_date;
static tern_date tern_time_fields(double t, bool local) {
    struct tm tm;
    time_t s;
    long ns;
    tern_time_split(t, &s, &ns);
    if (local) localtime_r(&s, &tm); else gmtime_r(&s, &tm);
    tern_date d = { tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, ns, tm.tm_wday, tm.tm_yday + 1, local ? TERN_GMTOFF(s, tm) : 0 };
    return d;
}
// the local zone's name at t ("CEST")
static Str_t *tern_time_zone(double t) {
    struct tm tm;
    time_t s;
    long ns;
    tern_time_split(t, &s, &ns);
#ifdef _WIN32
    char z[32];
    (void)tm;
    tern_w_zone(s, z, sizeof z);
#else
    localtime_r(&s, &tm);
    const char *z = tm.tm_zone ? tm.tm_zone : "";
#endif
    return str_from(z, (int64_t)strlen(z));
}
// local fields -> seconds since 1970 (the zone's rules decide daylight saving time)
static double tern_time_mktime(int64_t y, int64_t mo, int64_t d, int64_t h, int64_t mi, int64_t s) {
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_year = (int)(y - 1900); tm.tm_mon = (int)(mo - 1); tm.tm_mday = (int)d;
    tm.tm_hour = (int)h; tm.tm_min = (int)mi; tm.tm_sec = (int)s;
    tm.tm_isdst = -1;
    return (double)mktime(&tm);
}
// a log line on stderr in one write (lines from threads don't mix), after what stdout holds
static void tern_log_out(const Str_t *o) {
    fflush(stdout);
    const char *p = o->data;
    size_t n = o->len;
    while (n > 0) { ssize_t w = write(2, p, n); if (w <= 0) { if (w < 0 && errno == EINTR) continue; break; } p += w; n -= (size_t)w; }
}
