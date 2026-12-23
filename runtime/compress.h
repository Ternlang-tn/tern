// Tern runtime: the compress module (included when a program imports compress;
// TERN_STD_COMPRESS). zstd itself is runtime/vendor/zstd/zstd.c, built once per target into
// the build cache and linked in (compiler/main.tn compress_object), so this file only adds
// the str <-> zstd glue.
#ifndef TERN_COMPRESS_H
#define TERN_COMPRESS_H
#include <zstd.h>
#include <libdeflate.h>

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

// ---- gzip, zlib and raw deflate (runtime/vendor/libdeflate). Each thread keeps one
// compressor (for the level it last used) and one decompressor: making one costs more than
// compressing a few KB with it. A call never waits, so a task can't move mid-call.
TERN_TLS(void *tern_ld_comp;)
TERN_TLS(void *tern_ld_decomp;)
TERN_TLS(int tern_ld_level;)

static struct libdeflate_compressor *tern_ld_compressor(int level) {
    if (tern_ld_comp && tern_ld_level == level) return (struct libdeflate_compressor *)tern_ld_comp;
    if (tern_ld_comp) libdeflate_free_compressor((struct libdeflate_compressor *)tern_ld_comp);
    tern_ld_comp = libdeflate_alloc_compressor(level);
    if (!tern_ld_comp) tern_panic(0, "compress: out of memory");
    tern_ld_level = level;
    return (struct libdeflate_compressor *)tern_ld_comp;
}
static struct libdeflate_decompressor *tern_ld_decompressor(void) {
    if (!tern_ld_decomp) tern_ld_decomp = libdeflate_alloc_decompressor();
    if (!tern_ld_decomp) tern_panic(0, "compress: out of memory");
    return (struct libdeflate_decompressor *)tern_ld_decomp;
}

// kind: 0 raw deflate, 1 zlib, 2 gzip (the data's name, and the function that reads it)
static const char *const tern_ld_names[3] = { "deflate", "zlib", "gzip" };
static const char *const tern_ld_readers[3] = { "inflate", "unzlib", "gunzip" };

// x compressed at level (clamped to 0..12; 0 stores it), as one deflate stream, zlib stream or
// gzip member
static Str_t *tern_deflate_s(const Str_t *x, int64_t level, int64_t kind, int line) {
    tern_compress_err[0] = 0;
    if (level < 0) level = 0;
    if (level > 12) level = 12;
    struct libdeflate_compressor *c = tern_ld_compressor((int)level);
    size_t cap = kind == 2 ? libdeflate_gzip_compress_bound(c, x->len)
               : kind == 1 ? libdeflate_zlib_compress_bound(c, x->len)
               : libdeflate_deflate_compress_bound(c, x->len);
    if (cap > UINT32_MAX) tern_panic(line, "compress: the result would be over 4GB");
    Str_t *s = str_new((int64_t)cap);
    size_t r = kind == 2 ? libdeflate_gzip_compress(c, x->data, x->len, s->data, cap)
             : kind == 1 ? libdeflate_zlib_compress(c, x->data, x->len, s->data, cap)
             : libdeflate_deflate_compress(c, x->data, x->len, s->data, cap);
    if (r == 0) { rl_s(s); tern_panic(line, "compress: deflate failed"); }
    return tern_compress_done(s, r);
}

// The bytes of x decompressed: every member of gzip (concatenated members, as `cat a.gz b.gz`
// makes), one zlib or raw deflate stream. "" and compress.error() set when x isn't that, is
// cut short, or holds more than max_out bytes (max_out < 0: up to 4GB).
static Str_t *tern_inflate_s(const Str_t *x, int64_t max_out, int64_t kind) {
    tern_compress_err[0] = 0;
    const char *name = tern_ld_names[kind >= 0 && kind <= 2 ? kind : 0], *fn = tern_ld_readers[kind >= 0 && kind <= 2 ? kind : 0];
    size_t limit = max_out < 0 || max_out > (int64_t)UINT32_MAX ? (size_t)UINT32_MAX : (size_t)max_out;
    char msg[96];
    if (x->len == 0) { snprintf(msg, sizeof msg, "compress.%s: not %s data (empty)", fn, name); tern_compress_fail(msg); return TERN_EMPTY_STR; }
    struct libdeflate_decompressor *d = tern_ld_decompressor();
    const char *in = x->data;
    size_t left = x->len, got = 0;
    // a gzip member ends with its size (mod 4GB): a good first guess at the output's, unless
    // it's more than deflate can expand to (~1032x: cut-short or corrupt data ends with junk)
    size_t cap = (size_t)x->len * 4;
    if (kind == 2 && x->len >= 18) {
        uint32_t isize; memcpy(&isize, x->data + x->len - 4, 4);
        if (isize >= x->len / 2 && isize <= limit && (uint64_t)isize <= (uint64_t)x->len * 1032 + 64) cap = isize;
    }
    if (cap < 64) cap = 64;
    if (cap > limit) cap = limit;
    Str_t *s = str_new((int64_t)(cap ? cap : 1));
    for (;;) {
        size_t in_used = 0, out_got = 0;
        enum libdeflate_result r = kind == 2 ? libdeflate_gzip_decompress_ex(d, in, left, s->data + got, cap - got, &in_used, &out_got)
                                 : kind == 1 ? libdeflate_zlib_decompress_ex(d, in, left, s->data + got, cap - got, &in_used, &out_got)
                                 : libdeflate_deflate_decompress_ex(d, in, left, s->data + got, cap - got, &in_used, &out_got);
        if (r == LIBDEFLATE_INSUFFICIENT_SPACE) {
            if (cap >= limit) { rl_s(s); snprintf(msg, sizeof msg, "compress.%s: too large", fn); tern_compress_fail(msg); return TERN_EMPTY_STR; }
            size_t ncap = cap < 4096 ? 8192 : cap * 2;
            if (ncap > limit) ncap = limit;
            Str_t *t = str_new((int64_t)ncap);
            memcpy(t->data, s->data, got);
            rl_s(s);
            s = t;
            cap = ncap;
            continue;                       // the member again, into the bigger buffer
        }
        if (r != LIBDEFLATE_SUCCESS) {
            rl_s(s);
            bool magic = kind != 2 || (left >= 2 && (unsigned char)in[0] == 0x1f && (unsigned char)in[1] == 0x8b);
            if (!magic && got > 0) snprintf(msg, sizeof msg, "compress.%s: data after the last gzip member", fn);
            else if (!magic) snprintf(msg, sizeof msg, "compress.%s: not %s data", fn, name);
            else if (r == LIBDEFLATE_SHORT_OUTPUT) snprintf(msg, sizeof msg, "compress.%s: truncated %s data", fn, name);
            else snprintf(msg, sizeof msg, "compress.%s: corrupt or truncated %s data", fn, name);
            tern_compress_fail(msg);
            return TERN_EMPTY_STR;
        }
        got += out_got;
        in += in_used;
        left -= in_used;
        if (kind != 2 || left == 0) break;
        // gzip: another member follows (or padding: trailing zeros end it, as gzip(1) allows)
        bool zeros = true;
        for (size_t k = 0; k < left && zeros; k++) zeros = in[k] == 0;
        if (zeros) break;
    }
    if (kind != 2 && left != 0) {
        rl_s(s);
        snprintf(msg, sizeof msg, "compress.%s: data after the end of the %s stream", fn, name);
        tern_compress_fail(msg);
        return TERN_EMPTY_STR;
    }
    return tern_compress_done(s, got);
}
#endif
