// Tern runtime: the compress module (included when a program imports compress;
// TERN_STD_COMPRESS). zstd itself is runtime/vendor/zstd/zstd.c, built once per target into
// the build cache and linked in (compiler/main.tn compress_object), so this file only adds
// the str <-> zstd glue.
#ifndef TERN_COMPRESS_H
#define TERN_COMPRESS_H
#include <zstd.h>

TERN_TLS(char tern_compress_err[160];)
static void tern_compress_fail(const char *msg) { snprintf(tern_compress_err, sizeof tern_compress_err, "%s", msg); }
static Str_t *tern_compress_error(void) { return str_from(tern_compress_err, (int64_t)strlen(tern_compress_err)); }

// a str of n bytes with s's first n bytes: the one-byte and empty strings are shared ones
static Str_t *tern_compress_done(Str_t *s, size_t n) {
    if (n == 0) { rl_s(s); return TERN_EMPTY_STR; }
    if (n == 1) { Str_t *c = tern_chars[(unsigned char)s->data[0]]; rl_s(s); return c; }
    s->len = (uint32_t)n;
    return s;
}

static int64_t tern_zstd_bound(int64_t n) { return n < 0 ? 0 : (int64_t)ZSTD_compressBound((size_t)n); }

// one zstd frame holding x (its size in the header), at level (clamped to zstd's range)
static Str_t *tern_zstd_s(const Str_t *x, int64_t level, int line) {
    tern_compress_err[0] = 0;
    if (level < ZSTD_minCLevel()) level = ZSTD_minCLevel();
    if (level > ZSTD_maxCLevel()) level = ZSTD_maxCLevel();
    size_t cap = ZSTD_compressBound(x->len);
    if (cap > UINT32_MAX) tern_panic(line, "compress.zstd: the result would be over 4GB");
    Str_t *s = str_new((int64_t)cap);
    size_t r = ZSTD_compress(s->data, cap, x->data, x->len, (int)level);
    if (ZSTD_isError(r)) { rl_s(s); tern_panic(line, "compress.zstd: zstd failed (out of memory?)"); }
    return tern_compress_done(s, r);
}

// the bytes of the zstd frames in x, all of them (frames with or without their size, as a
// streaming encoder writes them); "" and compress.error() set when x isn't whole zstd frames
// or holds more than max_out bytes (max_out < 0: up to 4GB, the most a str holds)
static Str_t *tern_unzstd_s(const Str_t *x, int64_t max_out) {
    tern_compress_err[0] = 0;
    size_t limit = max_out < 0 || max_out > (int64_t)UINT32_MAX ? (size_t)UINT32_MAX : (size_t)max_out;
    if (x->len == 0) { tern_compress_fail("compress.unzstd: not zstd data (empty)"); return TERN_EMPTY_STR; }
    unsigned long long hint = ZSTD_getFrameContentSize(x->data, x->len);
    if (hint == ZSTD_CONTENTSIZE_ERROR) { tern_compress_fail("compress.unzstd: not zstd data"); return TERN_EMPTY_STR; }
    size_t cap = hint != ZSTD_CONTENTSIZE_UNKNOWN && hint <= limit ? (size_t)hint : (size_t)x->len * 4;
    if (cap < 256) cap = 256;
    if (cap > limit) cap = limit;
    ZSTD_DCtx *d = ZSTD_createDCtx();
    if (!d) tern_panic(0, "compress.unzstd: out of memory");
    Str_t *s = str_new((int64_t)cap);
    ZSTD_inBuffer in = {x->data, x->len, 0};
    size_t got = 0, r = 0;
    for (;;) {
        ZSTD_outBuffer out = {s->data + got, cap - got, 0};
        r = ZSTD_decompressStream(d, &out, &in);
        got += out.pos;
        if (ZSTD_isError(r)) {
            ZSTD_freeDCtx(d); rl_s(s);
            tern_compress_fail(ZSTD_getErrorCode(r) == ZSTD_error_prefix_unknown ? "compress.unzstd: not zstd data" : "compress.unzstd: corrupt zstd data");
            return TERN_EMPTY_STR;
        }
        if (in.pos == in.size && r == 0) break;                 // every frame read, the last one whole
        if (got < cap) {                                        // output room left: more input needed
            if (in.pos == in.size) {
                ZSTD_freeDCtx(d); rl_s(s);
                tern_compress_fail("compress.unzstd: truncated zstd data");
                return TERN_EMPTY_STR;
            }
            continue;
        }
        if (cap >= limit) {                                     // full, and the frame wants more
            ZSTD_freeDCtx(d); rl_s(s);
            tern_compress_fail("compress.unzstd: too large");
            return TERN_EMPTY_STR;
        }
        size_t ncap = cap * 2 > limit ? limit : cap * 2;
        Str_t *t = str_new((int64_t)ncap);
        memcpy(t->data, s->data, got);
        rl_s(s);
        s = t;
        cap = ncap;
    }
    ZSTD_freeDCtx(d);
    return tern_compress_done(s, got);
}
#endif
