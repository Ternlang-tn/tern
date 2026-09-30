// Tern runtime: the web framework behind `import web` (std/web.tn).
// ---------------------------------------------------------------- web
// An HTTP/1.1 server on the task runtime (runtime/async.h): an accept task hands each
// connection to a task of its own, spread over the workers. A connection task reads
// into its own buffer, parses requests in place (zero-copy slices, pipelining,
// keep-alive, size limits), finds the route in a trie built once when the server
// starts, and calls the Tern handler through generated glue (tern_web_invoke, emitted
// by compiler/codegen/cgen.tn, web_glue). Responses are serialized into a per-connection
// output buffer and written once per batch of pipelined requests.
//
// Also here: WebSocket framing (RFC 6455, both ends), server-sent events, an HTTP/1.1
// client with keep-alive pooling per host, gzip (a small built-in deflate), a
// buffered log for middleware, and small helpers the Tern side calls (header, query,
// cookie, and path-parameter lookups).
//
// Idle and slow connections: a sweeper task per server shuts down connections idle
// longer than TERN_WEB_IDLE_SEC (60), or whose request's head hasn't all arrived within
// TERN_WEB_HEADER_SEC (10) of its first byte, or whose body falls further behind than
// that from a floor of 1000 bytes a second; the shutdown wakes the connection's task,
// which closes it. Connections idle for a second give their buffers back.
// Request bodies are limited to TERN_WEB_MAX_BODY_MB (16), headers to 64KB.
#include <sys/uio.h>
#ifdef __APPLE__
#include <malloc/malloc.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

typedef struct { const char *p; uint32_t n; } web_slice;

static inline bool web_ieq(const char *a, size_t an, const char *lit) {
    size_t n = strlen(lit);
    if (an != n) return false;
    for (size_t i = 0; i < n; i++) if ((a[i] | 32) != lit[i]) return false;
    return true;
}
static inline bool web_ieqn(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x |= 32;
        if (y >= 'A' && y <= 'Z') y |= 32;
        if (x != y) return false;
    }
    return true;
}
static int64_t web_mono_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static int64_t web_now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000; }
static int64_t web_now_ms = 0;              // coarse clock, advanced by the sweepers
static uint32_t web_hash(const char *s, size_t n) { uint32_t h = 2166136261u; for (size_t i = 0; i < n; i++) h = (h ^ (uint8_t)s[i]) * 16777619u; return h; }

// ---- SHA-1 and base64 (the WebSocket handshake)
static void web_sha1_block(uint32_t h[5], const uint8_t *p) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 80; i++) { uint32_t x = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]; w[i] = x << 1 | x >> 31; }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
        else { f = b ^ c ^ d; k = 0xCA62C1D6; }
        uint32_t t = (a << 5 | a >> 27) + f + e + k + w[i];
        e = d; d = c; c = b << 30 | b >> 2; b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}
static void web_sha1(const uint8_t *data, size_t n, uint8_t out[20]) {
    uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    size_t i = 0;
    for (; i + 64 <= n; i += 64) web_sha1_block(h, data + i);
    uint8_t tail[128] = { 0 };
    size_t r = n - i;
    memcpy(tail, data + i, r);
    tail[r] = 0x80;
    size_t tl = r + 9 <= 64 ? 64 : 128;
    uint64_t bits = (uint64_t)n * 8;
    for (int k = 0; k < 8; k++) tail[tl - 1 - k] = (uint8_t)(bits >> (8 * k));
    web_sha1_block(h, tail);
    if (tl == 128) web_sha1_block(h, tail + 64);
    for (int k = 0; k < 5; k++) { out[4 * k] = (uint8_t)(h[k] >> 24); out[4 * k + 1] = (uint8_t)(h[k] >> 16); out[4 * k + 2] = (uint8_t)(h[k] >> 8); out[4 * k + 3] = (uint8_t)h[k]; }
}
static size_t web_b64(const uint8_t *in, size_t n, char *out) {
    static const char tb[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0, i = 0;
    for (; i + 3 <= n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (uint32_t)in[i + 1] << 8 | in[i + 2];
        out[o++] = tb[v >> 18]; out[o++] = tb[(v >> 12) & 63]; out[o++] = tb[(v >> 6) & 63]; out[o++] = tb[v & 63];
    }
    if (n - i == 1) { uint32_t v = (uint32_t)in[i] << 16; out[o++] = tb[v >> 18]; out[o++] = tb[(v >> 12) & 63]; out[o++] = '='; out[o++] = '='; }
    else if (n - i == 2) { uint32_t v = (uint32_t)in[i] << 16 | (uint32_t)in[i + 1] << 8; out[o++] = tb[v >> 18]; out[o++] = tb[(v >> 12) & 63]; out[o++] = tb[(v >> 6) & 63]; out[o++] = '='; }
    return o;
}
// Sec-WebSocket-Accept for a Sec-WebSocket-Key
static void web_ws_accept_raw(const char *key, size_t kn, char out[29]) {
    char buf[128];
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    if (kn > 64) kn = 64;
    memcpy(buf, key, kn);
    memcpy(buf + kn, guid, 36);
    uint8_t d[20];
    web_sha1((const uint8_t *)buf, kn + 36, d);
    web_b64(d, 20, out);
    out[28] = 0;
}
static Str_t *web_ws_accept(const Str_t *key) {
    char out[29];
    web_ws_accept_raw(key->data, key->len, out);
    return str_from(out, 28);
}

// ---- small per-thread random numbers (request ids, WebSocket masks and keys)
TERN_TLS(uint64_t web_rng;)
static uint64_t web_rand(void) {
    if (TERN_UNLIKELY(!web_rng)) web_rng = (uint64_t)web_now_us() * 0x9E3779B97F4A7C15ull ^ (uint64_t)(uintptr_t)&web_rng ^ (uint64_t)getpid() << 32;
    uint64_t x = web_rng;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return web_rng = x;
}
static Str_t *web_request_id(void) {           // a random (version 4) UUID
    static const char hex[] = "0123456789abcdef";
    uint64_t a = web_rand(), b = web_rand();
    a = (a & ~0xF000ull) | 0x4000ull;
    b = (b & 0x3FFFFFFFFFFFFFFFull) | 0x8000000000000000ull;
    uint8_t by[16];
    for (int i = 0; i < 8; i++) { by[i] = (uint8_t)(a >> (56 - 8 * i)); by[8 + i] = (uint8_t)(b >> (56 - 8 * i)); }
    char s[36];
    int o = 0;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) s[o++] = '-';
        s[o++] = hex[by[i] >> 4]; s[o++] = hex[by[i] & 15];
    }
    return str_from(s, 36);
}

// ---- the Date header, formatted once a second per thread
TERN_TLS(time_t web_date_sec;)
TERN_TLS(char web_date_buf[40];)
static const char *web_date(void) {
    time_t t = time(NULL);
    if (t != web_date_sec) {
        struct tm tm;
        gmtime_r(&t, &tm);
        strftime(web_date_buf, sizeof web_date_buf, "%a, %d %b %Y %H:%M:%S GMT", &tm);
        web_date_sec = t;
    }
    return web_date_buf;       // always 29 characters
}

static const char *web_reason(int64_t s) {
    switch (s) {
    case 100: return "Continue"; case 101: return "Switching Protocols";
    case 200: return "OK"; case 201: return "Created"; case 202: return "Accepted"; case 204: return "No Content";
    case 206: return "Partial Content";
    case 301: return "Moved Permanently"; case 302: return "Found"; case 303: return "See Other";
    case 304: return "Not Modified"; case 307: return "Temporary Redirect"; case 308: return "Permanent Redirect";
    case 400: return "Bad Request"; case 401: return "Unauthorized"; case 403: return "Forbidden";
    case 404: return "Not Found"; case 405: return "Method Not Allowed"; case 406: return "Not Acceptable";
    case 408: return "Request Timeout"; case 409: return "Conflict"; case 410: return "Gone";
    case 411: return "Length Required"; case 413: return "Payload Too Large"; case 414: return "URI Too Long";
    case 415: return "Unsupported Media Type"; case 422: return "Unprocessable Entity"; case 426: return "Upgrade Required";
    case 429: return "Too Many Requests"; case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error"; case 501: return "Not Implemented"; case 502: return "Bad Gateway";
    case 503: return "Service Unavailable"; case 504: return "Gateway Timeout";
    default: return "Status";
    }
}

// ---- lookups the Tern side calls (all on raw text, no allocation until the result)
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

// ---- the log (middleware writes here): lines are buffered and written to stderr in
// batches (when 16KB are waiting, and at least every 100ms by the servers' sweepers)
static int web_log_lock;
static char *web_log_buf;
static size_t web_log_len, web_log_cap;
static void web_log_flush(void) {
    tern_alock(&web_log_lock);
    if (web_log_len) {
        size_t off = 0;
        while (off < web_log_len) {
            ssize_t n = write(2, web_log_buf + off, web_log_len - off);
            if (n <= 0) { if (n < 0 && errno == EINTR) continue; break; }
            off += (size_t)n;
        }
        web_log_len = 0;
    }
    tern_aunlock(&web_log_lock);
}
static void web_log(const Str_t *line) {
    static int registered;
    if (!__atomic_exchange_n(&registered, 1, __ATOMIC_RELAXED)) atexit(web_log_flush);
    tern_alock(&web_log_lock);
    size_t need = web_log_len + line->len + 1;
    if (need > web_log_cap) {
        size_t cap = web_log_cap ? web_log_cap * 2 : 32768;
        while (cap < need) cap *= 2;
        char *nb = (char *)realloc(web_log_buf, cap);
        if (!nb) tern_oom();
        web_log_buf = nb; web_log_cap = cap;
    }
    memcpy(web_log_buf + web_log_len, line->data, line->len);
    web_log_len += line->len;
    web_log_buf[web_log_len++] = '\n';
    bool full = web_log_len >= 16384;
    tern_aunlock(&web_log_lock);
    if (full) web_log_flush();
}

// ---- gzip: a small deflate encoder (LZ77 with hash chains, fixed Huffman codes), so
// compression needs no zlib and works on every target (static builds included). It
// output is about 20% larger than zlib level 6 on text and JSON.
typedef struct { uint8_t *o; size_t n, cap; uint64_t bits; int nb; } web_bw;
static inline void web_bw_put(web_bw *w, uint32_t v, int n) {       // n <= 32 bits, LSB first
    w->bits |= (uint64_t)v << w->nb;
    w->nb += n;
    while (w->nb >= 8) {
        if (TERN_UNLIKELY(w->n == w->cap)) { w->cap *= 2; w->o = (uint8_t *)realloc(w->o, w->cap); if (!w->o) tern_oom(); }
        w->o[w->n++] = (uint8_t)w->bits;
        w->bits >>= 8; w->nb -= 8;
    }
}
static inline uint32_t web_rev(uint32_t c, int n) { uint32_t r = 0; for (int i = 0; i < n; i++) { r = r << 1 | (c & 1); c >>= 1; } return r; }
static inline void web_lit(web_bw *w, int x) {                      // literal / length symbol, fixed code
    if (x < 144) web_bw_put(w, web_rev(0x30 + (uint32_t)x, 8), 8);
    else if (x < 256) web_bw_put(w, web_rev(0x190 + (uint32_t)(x - 144), 9), 9);
    else if (x < 280) web_bw_put(w, web_rev((uint32_t)(x - 256), 7), 7);
    else web_bw_put(w, web_rev(0xC0 + (uint32_t)(x - 280), 8), 8);
}
static const uint16_t web_lbase[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
static const uint8_t web_lext[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
static const uint16_t web_dbase[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
static const uint8_t web_dext[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
static void web_match_out(web_bw *w, int len, int dist) {
    int i = 28;
    while (web_lbase[i] > len) i--;
    web_lit(w, 257 + i);
    if (web_lext[i]) web_bw_put(w, (uint32_t)(len - web_lbase[i]), web_lext[i]);
    int d = 29;
    while (web_dbase[d] > dist) d--;
    web_bw_put(w, web_rev((uint32_t)d, 5), 5);
    if (web_dext[d]) web_bw_put(w, (uint32_t)(dist - web_dbase[d]), web_dext[d]);
}
static uint32_t web_crc_table[256];
static int web_crc_ready;
static uint32_t web_crc32(const uint8_t *p, size_t n) {
    if (!__atomic_load_n(&web_crc_ready, __ATOMIC_ACQUIRE)) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            web_crc_table[i] = c;
        }
        __atomic_store_n(&web_crc_ready, 1, __ATOMIC_RELEASE);
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = web_crc_table[(c ^ p[i]) & 255] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
#define WEB_ZHASH 15
#define WEB_ZWIN 32768
// s gzip-compressed (one fixed-Huffman block)
static Str_t *web_gzip(const Str_t *s) {
    const uint8_t *in = (const uint8_t *)s->data;
    size_t n = s->len;
    web_bw w = { (uint8_t *)malloc(n / 2 + 64), 0, n / 2 + 64, 0, 0 };
    if (!w.o) tern_oom();
    static const uint8_t hdr[10] = { 0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 3 };
    memcpy(w.o, hdr, 10);
    w.n = 10;
    web_bw_put(&w, 1, 1);          // BFINAL
    web_bw_put(&w, 1, 2);          // BTYPE 01: fixed Huffman
    int32_t *head = (int32_t *)malloc(sizeof(int32_t) << WEB_ZHASH);
    int32_t *prev = (int32_t *)malloc(sizeof(int32_t) * WEB_ZWIN);
    if (!head || !prev) tern_oom();
    memset(head, 0xff, sizeof(int32_t) << WEB_ZHASH);
    size_t i = 0;
    while (i < n) {
        int best = 0, bdist = 0;
        if (i + 3 <= n) {
            uint32_t h = ((uint32_t)in[i] << 16 | (uint32_t)in[i + 1] << 8 | in[i + 2]) * 2654435761u >> (32 - WEB_ZHASH);
            int32_t cand = head[h];
            prev[i & (WEB_ZWIN - 1)] = cand;
            head[h] = (int32_t)i;
            size_t maxl = n - i < 258 ? n - i : 258;
            for (int chain = 0; chain < 32 && cand >= 0 && i - (size_t)cand <= WEB_ZWIN - 1; chain++) {
                const uint8_t *a = in + cand, *b = in + i;
                if (a[best] == b[best]) {
                    size_t l = 0;
                    while (l < maxl && a[l] == b[l]) l++;
                    if ((int)l > best) { best = (int)l; bdist = (int)(i - (size_t)cand); if (l == maxl) break; }
                }
                int32_t nx = prev[cand & (WEB_ZWIN - 1)];
                if (nx >= cand) break;
                cand = nx;
            }
        }
        if (best >= 3) {
            web_match_out(&w, best, bdist);
            // index the skipped positions (cheaply: every one, for short matches)
            size_t end = i + (size_t)best;
            for (size_t k = i + 1; k < end && k + 3 <= n; k++) {
                uint32_t h = ((uint32_t)in[k] << 16 | (uint32_t)in[k + 1] << 8 | in[k + 2]) * 2654435761u >> (32 - WEB_ZHASH);
                prev[k & (WEB_ZWIN - 1)] = head[h];
                head[h] = (int32_t)k;
            }
            i = end;
        } else {
            web_lit(&w, in[i]);
            i++;
        }
    }
    web_lit(&w, 256);              // end of block
    if (w.nb) web_bw_put(&w, 0, 8 - w.nb);
    free(head);
    free(prev);
    uint32_t crc = web_crc32(in, n), isz = (uint32_t)n;
    uint8_t tail[8];
    for (int k = 0; k < 4; k++) { tail[k] = (uint8_t)(crc >> (8 * k)); tail[4 + k] = (uint8_t)(isz >> (8 * k)); }
    Str_t *out = str_new((int64_t)(w.n + 8));
    memcpy(out->data, w.o, w.n);
    memcpy(out->data + w.n, tail, 8);
    out->len = (uint32_t)(w.n + 8);
    free(w.o);
    return out;
}

TERN_TLS(char web_err[200];)       // web.error(): why the last client call failed

// ---- writing to sockets from tasks
// write everything (EAGAIN parks the task; timeout_ms < 0: no limit); false if the peer is gone
static bool web_writev_all(int fd, struct iovec *iov, int n, int64_t timeout_ms) {
    while (n > 0) {
        ssize_t w = tern_sock_writev(fd, iov, n);
        if (w < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (!tern_fd_wait(fd, true, timeout_ms) || tern_fd_closing(tern_fdst(fd))) return false;
                continue;
            }
            if (errno == EINTR) continue;
            return false;
        }
        size_t left = (size_t)w;
        while (n > 0 && left >= iov->iov_len) { left -= iov->iov_len; iov++; n--; }
        if (n > 0) { iov->iov_base = (char *)iov->iov_base + left; iov->iov_len -= left; }
    }
    return true;
}
static bool web_write_all(int fd, const char *p, size_t len, int64_t timeout_ms) {
    struct iovec v = { (void *)p, len };
    return web_writev_all(fd, &v, 1, timeout_ms);
}

// ---------------------------------------------------------------- WebSocket / SSE sockets
// A web.Socket / web.Stream is (fd, gen). The per-fd record below holds the generation
// of the session now using the fd, so a copy of a Socket that outlived its connection
// (say, in a list of chat members) fails cleanly instead of writing to whatever
// connection reuses the number. Writes take the record's task mutex (several tasks may
// send on one socket); reading is for one task at a time.
enum { WEB_K_NONE, WEB_K_WS_SERVER, WEB_K_WS_CLIENT, WEB_K_SSE };
typedef struct web_fdx {
    uint32_t gen;
    int kind;
    bool closed, sent_close, last_binary;
    bool drained;                                  // the last read was short: wait before reading
    tern_amutex wmu;
    char *rb; uint32_t rlen, roff, rcap;          // read buffer
    char *wb; uint32_t wlen, wcap;                // events queued by out.forward, written together
    const char *route;                            // the route pattern of the request being handled
} web_fdx;
static web_fdx **web_fdxs;
static int web_fdxs_lock;
static web_fdx *web_fdx_get(int fd) {
    if (fd < 0 || fd >= 1024 * 1024) return NULL;
    web_fdx **t = __atomic_load_n(&web_fdxs, __ATOMIC_ACQUIRE);
    if (!t) {
        tern_alock(&web_fdxs_lock);
        if (!web_fdxs) __atomic_store_n(&web_fdxs, (web_fdx **)calloc(1024, sizeof(web_fdx *)), __ATOMIC_RELEASE);
        tern_aunlock(&web_fdxs_lock);
        t = web_fdxs;
    }
    web_fdx *chunk = __atomic_load_n(&t[fd / 1024], __ATOMIC_ACQUIRE);
    if (!chunk) {
        tern_alock(&web_fdxs_lock);
        chunk = t[fd / 1024];
        if (!chunk) { chunk = (web_fdx *)calloc(1024, sizeof(web_fdx)); if (!chunk) tern_oom(); __atomic_store_n(&t[fd / 1024], chunk, __ATOMIC_RELEASE); }
        tern_aunlock(&web_fdxs_lock);
    }
    return &chunk[fd % 1024];
}
// a live session's record, or NULL when (fd, gen) is stale
static web_fdx *web_sock(int64_t fd, int64_t gen) {
    web_fdx *x = web_fdx_get((int)fd);
    if (!x || x->gen != (uint32_t)gen || x->kind == WEB_K_NONE) return NULL;
    return x;
}
// start a session on fd (its read buffer starts with `pre`): returns its generation
static uint32_t web_session_begin(int fd, int kind, const char *pre, size_t pn) {
    web_fdx *x = web_fdx_get(fd);
    tern_amutex_lock(&x->wmu);
    x->gen++;
    if (!x->gen) x->gen = 1;
    x->kind = kind;
    x->closed = x->sent_close = x->last_binary = x->drained = false;
    x->rlen = x->roff = 0;
    if (pn) {
        if (x->rcap < pn) { free(x->rb); x->rcap = (uint32_t)(pn < 8192 ? 8192 : pn); x->rb = (char *)malloc(x->rcap); if (!x->rb) tern_oom(); }
        memcpy(x->rb, pre, pn);
        x->rlen = (uint32_t)pn;
    }
    uint32_t g = x->gen;
    tern_amutex_unlock(&x->wmu);
    return g;
}
// end the session: later operations on its Sockets fail
static void web_session_end(int fd) {
    web_fdx *x = web_fdx_get(fd);
    tern_amutex_lock(&x->wmu);
    x->gen++;
    x->kind = WEB_K_NONE;
    x->closed = true;
    if (x->rcap > 65536) { free(x->rb); x->rb = NULL; x->rcap = 0; }
    x->rlen = x->roff = 0;
    tern_amutex_unlock(&x->wmu);
}

// ---- WebSocket frames
// send one frame (the caller holds x->wmu); clients mask their frames
static bool web_ws_frame(int fd, web_fdx *x, int opcode, const char *p, size_t n) {
    uint8_t h[14];
    int hl = 2;
    h[0] = (uint8_t)(0x80 | opcode);
    bool mask = x->kind == WEB_K_WS_CLIENT;
    if (n < 126) h[1] = (uint8_t)n;
    else if (n < 65536) { h[1] = 126; h[2] = (uint8_t)(n >> 8); h[3] = (uint8_t)n; hl = 4; }
    else { h[1] = 127; for (int i = 0; i < 8; i++) h[2 + i] = (uint8_t)((uint64_t)n >> (56 - 8 * i)); hl = 10; }
    if (!mask) {
        struct iovec v[2] = { { h, (size_t)hl }, { (void *)p, n } };
        return web_writev_all(fd, v, n ? 2 : 1, 30000);
    }
    h[1] |= 0x80;
    uint32_t m = (uint32_t)web_rand();
    uint8_t mk[4];
    memcpy(mk, &m, 4);
    memcpy(h + hl, mk, 4);
    hl += 4;
    char stackbuf[4096];
    char *buf = n <= sizeof stackbuf ? stackbuf : (char *)malloc(n);
    if (!buf) tern_oom();
    for (size_t i = 0; i < n; i++) buf[i] = (char)(p[i] ^ mk[i & 3]);
    struct iovec v[2] = { { h, (size_t)hl }, { buf, n } };
    bool ok = web_writev_all(fd, v, n ? 2 : 1, 30000);
    if (buf != stackbuf) free(buf);
    return ok;
}
static bool web_ws_send(int64_t fd, int64_t gen, const Str_t *data, int64_t opcode) {
    web_fdx *x = web_sock(fd, gen);
    if (!x || (x->kind != WEB_K_WS_SERVER && x->kind != WEB_K_WS_CLIENT)) return false;
    tern_amutex_lock(&x->wmu);
    bool ok = false;
    if (x->gen == (uint32_t)gen && !x->sent_close) {
        ok = web_ws_frame((int)fd, x, (int)opcode, data->data, data->len);
        if (!ok) x->closed = true;
    }
    tern_amutex_unlock(&x->wmu);
    return ok;
}
static void web_ws_close(int64_t fd, int64_t gen, int64_t code, const Str_t *reason) {
    web_fdx *x = web_sock(fd, gen);
    if (!x) return;
    tern_amutex_lock(&x->wmu);
    if (x->gen == (uint32_t)gen && !x->sent_close) {
        char b[125];
        size_t rn = reason->len > 123 ? 123 : reason->len;
        b[0] = (char)(code >> 8); b[1] = (char)code;
        memcpy(b + 2, reason->data, rn);
        web_ws_frame((int)fd, x, 8, b, rn + 2);
        x->sent_close = true;
    }
    tern_amutex_unlock(&x->wmu);
}
// make sure `need` bytes are buffered after roff (reads more, parking the task); false at EOF
static bool web_ws_fill(int fd, web_fdx *x, size_t need) {
    while (x->rlen - x->roff < need) {
        if (x->roff == x->rlen) x->roff = x->rlen = 0;
        else if (x->roff && x->rcap - x->rlen < (need > 1024 ? need : 1024)) {
            memmove(x->rb, x->rb + x->roff, x->rlen - x->roff);
            x->rlen -= x->roff; x->roff = 0;
        }
        if (x->rcap - x->rlen < need || x->rcap - x->rlen < 1024) {
            size_t cap = x->rcap ? x->rcap : 8192;
            while (cap - x->rlen < need || cap - x->rlen < 1024) cap *= 2;
            char *nb = (char *)realloc(x->rb, cap);
            if (!nb) tern_oom();
            x->rb = nb; x->rcap = (uint32_t)cap;
        }
        if (x->drained) {            // (skips the read() that would only say EAGAIN; see web_conn_main)
            x->drained = false;
            tern_fd_wait(fd, false, -1);
            if (tern_fd_closing(tern_fdst(fd))) return false;
        }
        size_t space = x->rcap - x->rlen;
        ssize_t r = tern_sock_read(fd, x->rb + x->rlen, space);
        if (r > 0) { x->rlen += (uint32_t)r; x->drained = tern_sock_drained(fd, r, space); continue; }
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { x->drained = true; continue; }
        if (r < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}
static int64_t web_ws_max = (int64_t)16 << 20;      // largest message accepted (TERN_WEB_WS_MAX_MB)
// the next data message (text or binary); on close or error, "" and the session is closed
static Str_t *web_ws_recv(int64_t fd, int64_t gen) {
    web_fdx *x = web_sock(fd, gen);
    if (!x || x->closed) return TERN_EMPTY_STR;
    Str_t *acc = NULL;             // a fragmented message being put together
    bool acc_binary = false;
    for (;;) {
        if (!web_ws_fill((int)fd, x, 2)) goto closed;
        uint8_t *h = (uint8_t *)x->rb + x->roff;
        bool fin = h[0] & 0x80, masked = h[1] & 0x80;
        int op = h[0] & 15;
        uint64_t len = h[1] & 127;
        size_t hl = 2;
        if (len == 126) {
            if (!web_ws_fill((int)fd, x, 4)) goto closed;
            h = (uint8_t *)x->rb + x->roff;
            len = (uint64_t)h[2] << 8 | h[3]; hl = 4;
        } else if (len == 127) {
            if (!web_ws_fill((int)fd, x, 10)) goto closed;
            h = (uint8_t *)x->rb + x->roff;
            len = 0;
            for (int i = 0; i < 8; i++) len = len << 8 | h[2 + i];
            hl = 10;
        }
        if ((int64_t)len > web_ws_max || (acc && (int64_t)(acc->len + len) > web_ws_max)) {
            tern_amutex_lock(&x->wmu);
            if (!x->sent_close) { char b[2] = { 0x03, (char)0xF1 }; web_ws_frame((int)fd, x, 8, b, 2); x->sent_close = true; }  // 1009
            tern_amutex_unlock(&x->wmu);
            goto closed;
        }
        size_t mh = masked ? 4 : 0;
        if (!web_ws_fill((int)fd, x, hl + mh + (size_t)len)) goto closed;
        h = (uint8_t *)x->rb + x->roff;
        char *pl = (char *)h + hl + mh;
        if (masked) {
            uint8_t mk[4];
            memcpy(mk, h + hl, 4);
            for (uint64_t i = 0; i < len; i++) pl[i] ^= (char)mk[i & 3];
        }
        x->roff += (uint32_t)(hl + mh + len);
        if (op >= 8) {                                 // control frames
            if (op == 8) {
                tern_amutex_lock(&x->wmu);
                if (!x->sent_close) {
                    char b[2] = { 0x03, (char)0xE8 };        // 1000: normal closure
                    if (len >= 2) { b[0] = pl[0]; b[1] = pl[1]; }
                    web_ws_frame((int)fd, x, 8, b, 2);
                    x->sent_close = true;
                }
                tern_amutex_unlock(&x->wmu);
                goto closed;
            }
            if (op == 9) {                             // ping: answer with the same payload
                tern_amutex_lock(&x->wmu);
                if (!x->sent_close) web_ws_frame((int)fd, x, 10, pl, (size_t)len);
                tern_amutex_unlock(&x->wmu);
            }
            continue;                                  // (pongs need no answer)
        }
        if (op == 1 || op == 2) {
            if (acc) goto protocol;                    // a new message inside a fragmented one
            if (fin) { x->last_binary = op == 2; return str_from(pl, (int64_t)len); }
            acc = str_from(pl, (int64_t)len);
            if (acc->rc < 0) { Str_t *c = str_new((int64_t)len + 16); memcpy(c->data, pl, len); c->len = (uint32_t)len; acc = c; }
            acc_binary = op == 2;
            continue;
        }
        if (op == 0) {
            if (!acc) goto protocol;
            str_append_raw(&acc, pl, (int64_t)len);
            if (fin) { x->last_binary = acc_binary; return acc; }
            continue;
        }
        goto protocol;
    }
protocol:
    tern_amutex_lock(&x->wmu);
    if (!x->sent_close) { char b[2] = { 0x03, (char)0xEA }; web_ws_frame((int)fd, x, 8, b, 2); x->sent_close = true; }   // 1002
    tern_amutex_unlock(&x->wmu);
closed:
    if (acc) rl_s(acc);
    x->closed = true;
    return TERN_EMPTY_STR;
}
static bool web_ws_is_closed(int64_t fd, int64_t gen) {
    web_fdx *x = web_sock(fd, gen);
    return !x || x->closed;
}
static bool web_ws_binary(int64_t fd, int64_t gen) {
    web_fdx *x = web_sock(fd, gen);
    return x && x->last_binary;
}

// ---- server-sent events: each event is one chunk of the chunked response
// append one event ("event: name\n" + "data: line\n" per line + "\n", or ": comment\n\n"),
// framed as a chunk, to *buf
static void web_sse_format(char **buf, uint32_t *len, uint32_t *cap, const Str_t *event, const Str_t *data, bool comment) {
    size_t lines = 1;
    for (uint32_t i = 0; i < data->len; i++) if (data->data[i] == '\n') lines++;
    size_t body = comment ? 2 + data->len + 2 : (event->len ? 7 + event->len + 1 : 0) + data->len + lines * 7 + 1;
    if (*len + body + 32 > *cap) {
        size_t nc = *cap ? *cap * 2 : 4096;
        while (nc < *len + body + 32) nc *= 2;
        char *nb = (char *)realloc(*buf, nc);
        if (!nb) tern_oom();
        *buf = nb; *cap = (uint32_t)nc;
    }
    char *start = *buf + *len, *o = start + 16;      // the chunk-size line goes in front, once known
    if (comment) {
        memcpy(o, ": ", 2); o += 2;
        memcpy(o, data->data, data->len); o += data->len;
        memcpy(o, "\n\n", 2); o += 2;
    } else {
        if (event->len) { memcpy(o, "event: ", 7); o += 7; memcpy(o, event->data, event->len); o += event->len; *o++ = '\n'; }
        const char *p = data->data, *end = p + data->len;
        for (;;) {
            const char *e = (const char *)memchr(p, '\n', (size_t)(end - p));
            const char *le = e ? e : end;
            memcpy(o, "data: ", 6); o += 6;
            memcpy(o, p, (size_t)(le - p)); o += le - p;
            *o++ = '\n';
            if (!e) break;
            p = e + 1;
        }
        *o++ = '\n';
    }
    char hx[16];
    int hn = snprintf(hx, sizeof hx, "%zx\r\n", (size_t)(o - (start + 16)));
    memcpy(o, "\r\n", 2); o += 2;
    size_t n = (size_t)(o - (start + 16));
    memmove(start + hn, start + 16, n);
    memcpy(start, hx, (size_t)hn);
    *len += (uint32_t)(hn + n);
}
static bool web_sse_send(int64_t fd, int64_t gen, const Str_t *event, const Str_t *data, bool comment) {
    web_fdx *x = web_sock(fd, gen);
    if (!x || x->kind != WEB_K_SSE) return false;
    char *b = NULL;
    uint32_t len = 0, cap = 0;
    web_sse_format(&b, &len, &cap, event, data, comment);
    tern_amutex_lock(&x->wmu);
    bool ok = false;
    if (x->gen == (uint32_t)gen && !x->closed) {
        ok = web_write_all((int)fd, b, len, 30000);
        if (!ok) x->closed = true;
    }
    tern_amutex_unlock(&x->wmu);
    free(b);
    return ok;
}
// out.forward: queue an event without writing it yet (then web_sse_flush)
static bool web_sse_queue(int64_t fd, int64_t gen, const Str_t *data) {
    web_fdx *x = web_sock(fd, gen);
    if (!x || x->kind != WEB_K_SSE || x->closed) return false;
    web_sse_format(&x->wb, &x->wlen, &x->wcap, TERN_EMPTY_STR, data, false);
    return true;
}
static bool web_sse_flush(int64_t fd, int64_t gen) {
    web_fdx *x = web_sock(fd, gen);
    if (!x || x->kind != WEB_K_SSE) return false;
    tern_amutex_lock(&x->wmu);
    bool ok = false;
    if (x->gen == (uint32_t)gen && !x->closed) {
        ok = web_write_all((int)fd, x->wb, x->wlen, 30000);
        if (!ok) x->closed = true;
    }
    x->wlen = 0;
    if (x->wcap > 262144) { free(x->wb); x->wb = NULL; x->wcap = 0; }
    tern_amutex_unlock(&x->wmu);
    return ok;
}

// true while the peer hasn't closed its side (it only peeks; never consumes)
static bool web_peer_alive(int fd) {
    char c;
    ssize_t r = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
    return r > 0 || (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR));
}
// out.forward(ch): every message from ch as an event, until ch is closed (true) or the
// client goes away (false: noticed within a second even while ch is quiet). Messages
// already waiting in ch go out together in one write.
static bool web_sse_forward(int64_t fd, int64_t gen, tern_chan *ch, int line) {
    for (;;) {
        Str_t *m;
        int r = tern_chan_recv_ex(ch, &m, INT64_C(1000000000), line);
        if (r == 0) return true;
        web_fdx *x = web_sock(fd, gen);
        if (r < 0) {
            if (!x || x->closed || !web_peer_alive((int)fd)) { if (x) x->closed = true; return false; }
            continue;
        }
        bool ok = web_sse_queue(fd, gen, m);
        rl_s(m);
        while (ok && x->wlen < 65536 && tern_chan_recv_ex(ch, &m, 0, line) == 1) {     // up to 64KB per write
            ok = web_sse_queue(fd, gen, m);
            rl_s(m);
        }
        if (!ok || !web_sse_flush(fd, gen)) return false;
    }
}

// ---------------------------------------------------------------- routes
// A trie of path segments: static text, then {param}, then {*wildcard}, tried in that
// order (with backtracking). Each node lists the routes whose pattern ends there.
typedef struct web_route {
    char method[16]; uint8_t mlen;         // "*": any method
    char *pattern;
    tern_fnv *h, *ws, *sse;
    bool stream;                           // post_stream / put_stream: the handler reads the body
    int np;
    char *pn[16]; uint8_t pnl[16];         // parameter names, in order
} web_route;
typedef struct web_node {
    char *seg; uint32_t slen, hash;
    struct web_node **kids; int nkids, ckids;
    uint32_t *tab, tmask;                  // over WEB_KID_SCAN kids: a hash index (kid number + 1; 0 empty)
    struct web_node *param, *wild;
    int *rix; int nr;
} web_node;
#define WEB_MAX_PARAMS 16

// WEB_TRIM: the sweeper is freeing an idle connection's buffers
enum { WEB_IDLE, WEB_PARTIAL, WEB_BUSY, WEB_BODY, WEB_TRIM };
struct web_srv;
typedef struct web_conn {
    struct web_srv *srv;
    int fd;
    int state;                    // for the sweeper: idle, in the head, in the body, or running a handler
    int64_t since;                // coarse ms: when the idle wait or the request's deadline clock started
    int64_t rsince;               // coarse ms: the pending request's first byte (or the previous response)
    int64_t bsince;               // its body's clock: from the end of the head, plus 1 ms per byte received
    char *in; uint32_t ilen, icap;
    uint32_t hscan;               // bytes of the pending request searched for the end of its head
    uint32_t hlen;                // the pending request's head length, once it's all in (else 0)
    Str_t *big;                   // a large body, read straight into the str that becomes req.body
    uint32_t bneed;               //   (its Content-Length)
    char *out; uint32_t olen, ocap;
    uint32_t consumed;            // input used by the requests handled so far (for upgrades)
    bool closing, upgraded, sent_continue;
    int pend_kind;                // an accepted upgrade (1 WebSocket, 2 events), run from the top
    struct web_route *pend_rt;    //   of the connection's task so a parked session's stack is small
    _Alignas(16) char pend_req[64];   //   (the web.Request it answers; see tern_web_session)
    struct web_conn *prev, *next;
    tern_jmp_buf jb;              // a runtime error in a handler lands here
    struct web_body *body;        // a streamed request body being read (post_stream), or NULL
    int last_status;              // the status of the last response (for metrics)
} web_conn;
typedef struct web_srv {
    int id;
    int lfd;
    int64_t port;
    web_route *routes; int nroutes, croutes;
    web_node root;
    tern_fnv *fallback;
    int stopping;
    int64_t live;                 // connection tasks still running
    int lock;
    web_conn *conns;
    tern_task *accept_task, *sweep_task;
    int64_t idle_ms, header_ms;
    size_t max_body;
    int64_t tls_ctx;              // an SSL_CTX* (web.serve_tls), 0 for plain HTTP
    int draining;                 // shutting down gracefully: no new connections or requests
    int nstream;                  // routes that stream their request bodies
    int64_t max_conns;            // accept no more than this many at once (0: no limit)
} web_srv;
#define WEB_MAX_SERVERS 256
static web_srv *web_srvs[WEB_MAX_SERVERS];
static int web_srvs_lock;
static Str_t *web_methods[8];              // GET POST PUT DELETE PATCH HEAD OPTIONS (immortal)
static Str_t *web_500_ct, *web_500_msg;    // immortal, made when the first server starts

static web_srv *web_srv_get(int64_t id, int line) {
    if (id < 0 || id >= WEB_MAX_SERVERS || !web_srvs[id]) tern_panic(line, "roost: that server isn't running");
    return web_srvs[id];
}
static int64_t web_server_new(void) {
    if (TERN_UNLIKELY(!__atomic_load_n(&tern_async_on, __ATOMIC_ACQUIRE))) tern_async_start();
    web_srv *s = (web_srv *)calloc(1, sizeof *s);
    if (!s) tern_oom();
    s->lfd = -1;
    s->idle_ms = 60000; s->header_ms = 10000; s->max_body = (size_t)16 << 20;
    const char *e;
    if ((e = getenv("TERN_WEB_IDLE_SEC"))) s->idle_ms = atoll(e) * 1000;
    if ((e = getenv("TERN_WEB_HEADER_SEC"))) s->header_ms = atoll(e) * 1000;
    if ((e = getenv("TERN_WEB_MAX_BODY_MB"))) s->max_body = (size_t)atoll(e) << 20;
    if ((e = getenv("TERN_WEB_WS_MAX_MB"))) web_ws_max = (int64_t)atoll(e) << 20;
    if ((e = getenv("TERN_WEB_MAX_CONNS"))) s->max_conns = atoll(e);
    tern_alock(&web_srvs_lock);
    if (!web_methods[0]) {
        const char *m[] = { "GET", "POST", "PUT", "DELETE", "PATCH", "HEAD", "OPTIONS" };
        for (int i = 0; i < 7; i++) web_methods[i] = str_literal(m[i], (int64_t)strlen(m[i]));
        web_500_ct = str_literal("text/plain; charset=utf-8", 25);
        web_500_msg = str_literal("internal server error", 21);
    }
    int id = -1;
    for (int i = 0; i < WEB_MAX_SERVERS; i++) if (!web_srvs[i]) { id = i; break; }
    if (id < 0) { tern_aunlock(&web_srvs_lock); tern_panic(0, "roost: too many servers"); }
    s->id = id;
    web_srvs[id] = s;
    tern_aunlock(&web_srvs_lock);
    return id;
}
#define WEB_KID_SCAN 8
static web_node *web_kid_find(const web_node *n, const char *seg, uint32_t len) {
    if (!n->tab) {
        for (int i = 0; i < n->nkids; i++)
            if (n->kids[i]->slen == len && memcmp(n->kids[i]->seg, seg, len) == 0) return n->kids[i];
        return NULL;
    }
    uint32_t h = web_hash(seg, len);
    for (uint32_t i = h & n->tmask;; i = (i + 1) & n->tmask) {
        uint32_t k = n->tab[i];
        if (!k) return NULL;
        web_node *c = n->kids[k - 1];
        if (c->hash == h && c->slen == len && memcmp(c->seg, seg, len) == 0) return c;
    }
}
static void web_kid_index(web_node *n, int k) {
    uint32_t i = n->kids[k]->hash & n->tmask;
    while (n->tab[i]) i = (i + 1) & n->tmask;
    n->tab[i] = (uint32_t)k + 1;
}
static void web_kid_add(web_node *n, web_node *k) {
    if (n->nkids == n->ckids) {
        n->ckids = n->ckids ? n->ckids * 2 : 4;
        n->kids = (web_node **)realloc(n->kids, sizeof(web_node *) * (size_t)n->ckids);
        if (!n->kids) tern_oom();
    }
    n->kids[n->nkids++] = k;
    if (n->nkids <= WEB_KID_SCAN) return;
    if (n->tab && (uint32_t)n->nkids * 2 <= n->tmask + 1) { web_kid_index(n, n->nkids - 1); return; }
    free(n->tab);                          // (re)build at a load of at most 1/4
    uint32_t size = 64;
    while (size < (uint32_t)n->nkids * 4) size *= 2;
    n->tab = (uint32_t *)calloc(size, sizeof(uint32_t));
    if (!n->tab) tern_oom();
    n->tmask = size - 1;
    for (int i = 0; i < n->nkids; i++) web_kid_index(n, i);
}
static web_node *web_node_kid(web_node *n, const char *seg, uint32_t len) {
    web_node *k = web_kid_find(n, seg, len);
    if (k) return k;
    k = (web_node *)calloc(1, sizeof *k);
    if (!k || !(k->seg = (char *)malloc(len + 1))) tern_oom();
    memcpy(k->seg, seg, len);
    k->seg[len] = 0;
    k->slen = len;
    k->hash = web_hash(seg, len);
    web_kid_add(n, k);
    return k;
}
static void web_server_route(int64_t id, const Str_t *method, const Str_t *pattern, tern_fnv *h, tern_fnv *ws, tern_fnv *sse, int line) {
    web_srv *s = web_srv_get(id, line);
    char msg[300];
    if (pattern->len == 0 || pattern->data[0] != '/') {
        snprintf(msg, sizeof msg, "roost: route `%.*s` must start with /", (int)pattern->len, pattern->data);
        tern_panic(line, msg);
    }
    if (s->nroutes == s->croutes) {
        s->croutes = s->croutes ? s->croutes * 2 : 16;
        s->routes = (web_route *)realloc(s->routes, sizeof(web_route) * (size_t)s->croutes);
    }
    web_route *rt = &s->routes[s->nroutes];
    memset(rt, 0, sizeof *rt);
    rt->mlen = (uint8_t)(method->len < 15 ? method->len : 15);
    memcpy(rt->method, method->data, rt->mlen);
    rt->pattern = tern_cstr(pattern);
    web_node *n = &s->root;
    const char *p = pattern->data + 1, *end = pattern->data + pattern->len;
    if (p < end || pattern->len > 1) {
        for (;;) {
            const char *e = (const char *)memchr(p, '/', (size_t)(end - p));
            if (!e) e = end;
            uint32_t len = (uint32_t)(e - p);
            if (len >= 2 && p[0] == '{' && p[len - 1] == '}') {
                bool wild = p[1] == '*';
                const char *nm = p + (wild ? 2 : 1);
                uint32_t nl = len - (wild ? 3 : 2);
                if (rt->np >= WEB_MAX_PARAMS) tern_panic(line, "roost: at most 16 parameters in a route");
                rt->pn[rt->np] = (char *)malloc(nl + 1);
                memcpy(rt->pn[rt->np], nm, nl);
                rt->pn[rt->np][nl] = 0;
                rt->pnl[rt->np] = (uint8_t)(nl > 255 ? 255 : nl);
                rt->np++;
                if (wild) {
                    if (e != end) {
                        snprintf(msg, sizeof msg, "roost: in `%s`, a {*wildcard} must be the last segment", rt->pattern);
                        tern_panic(line, msg);
                    }
                    if (!n->wild) n->wild = (web_node *)calloc(1, sizeof(web_node));
                    n = n->wild;
                } else {
                    if (!n->param) n->param = (web_node *)calloc(1, sizeof(web_node));
                    n = n->param;
                }
            } else {
                n = web_node_kid(n, p, len);
            }
            if (e == end) break;
            p = e + 1;
        }
    }
    for (int i = 0; i < n->nr; i++) {
        web_route *o = &s->routes[n->rix[i]];
        if (o->mlen == rt->mlen && memcmp(o->method, rt->method, rt->mlen) == 0) {
            snprintf(msg, sizeof msg, "roost: two routes for %.*s %s (the second is `%s`)", (int)rt->mlen, rt->method, o->pattern, rt->pattern);
            tern_panic(line, msg);
        }
    }
    n->rix = (int *)realloc(n->rix, sizeof(int) * (size_t)(n->nr + 1));
    n->rix[n->nr++] = s->nroutes;
    rt_fn(h); rt_fn(ws); rt_fn(sse);
    rt->h = h; rt->ws = ws; rt->sse = sse;
    s->nroutes++;
}
// walk the trie for the segments starting at s (NULL: none left)
static web_node *web_walk(web_node *n, const char *s, const char *end, web_slice *vals, int nv, int *outnv) {
    if (!s) { if (n->nr) { *outnv = nv; return n; } return NULL; }
    const char *e = (const char *)memchr(s, '/', (size_t)(end - s));
    if (!e) e = end;
    const char *next = e < end ? e + 1 : NULL;
    uint32_t len = (uint32_t)(e - s);
    web_node *k = web_kid_find(n, s, len);
    if (k) {
        web_node *r = web_walk(k, next, end, vals, nv, outnv);
        if (r) return r;
    }
    if (n->param && len > 0 && nv < WEB_MAX_PARAMS) {
        vals[nv] = (web_slice){ s, len };
        web_node *r = web_walk(n->param, next, end, vals, nv + 1, outnv);
        if (r) return r;
    }
    if (n->wild && n->wild->nr && nv < WEB_MAX_PARAMS) {
        vals[nv] = (web_slice){ s, (uint32_t)(end - s) };
        *outnv = nv + 1;
        return n->wild;
    }
    return NULL;
}

// ---------------------------------------------------------------- requests
typedef struct {
    web_slice method, path, query, head, body;
    bool close, head_only, expect, chunked;
    bool keep10;                  // HTTP/1.0 with "Connection: keep-alive": the answer must say so too
    size_t clen;                 // Content-Length (0 if none)
    int8_t mid;                  // index into web_methods, or -1
    Str_t *body_str;             // the body as a str (chunked, or read straight into one), owned; or NULL
    uint32_t hlen;               // bytes before the body once the head is complete (0: not yet)
} web_req;

// walk a chunked body in p (len bytes available), copying its data to dst if not NULL:
// 1 complete (*total data bytes, *used encoded bytes), 0 need more, -1 bad, -2 too large
static int web_chunks(const char *p, size_t len, size_t max, char *dst, size_t *total, size_t *used) {
    size_t off = 0, got = 0;
    for (;;) {
        const char *eol = (const char *)memmem(p + off, len - off, "\r\n", 2);
        if (!eol) return len - off > 1024 ? -1 : 0;
        size_t sz = 0;
        const char *q = p + off;
        int digits = 0;
        while (q < eol && web_hexval(*q) >= 0) { sz = sz * 16 + (size_t)web_hexval(*q); q++; if (++digits > 12) return -1; }
        if (!digits) return -1;
        size_t data = (size_t)(eol - p) + 2;
        if (sz == 0) {
            // trailers until an empty line
            size_t t = data;
            for (;;) {
                const char *te = (const char *)memmem(p + t, len - t, "\r\n", 2);
                if (!te) return 0;
                if (te == p + t) { t += 2; break; }
                t = (size_t)(te - p) + 2;
            }
            *total = got; *used = t;
            return 1;
        }
        if (got + sz > max) return -2;
        if (len < data + sz + 2) return 0;
        if (dst) memcpy(dst + got, p + data, sz);
        got += sz;
        off = data + sz + 2;
    }
}
// decode a chunked body: sized first, then copied once into a str of exactly that size
static int web_dechunk(const char *p, size_t len, size_t max, Str_t **out, size_t *used) {
    size_t total = 0;
    int st = web_chunks(p, len, max, NULL, &total, used);
    if (st <= 0) return st;
    Str_t *s = str_new((int64_t)total);
    if (total) web_chunks(p, len, max, s->data, &total, used);
    s->len = (uint32_t)total;
    *out = s;
    return 1;
}
// 1: a complete request (sets *used); 0: need more bytes; -1 malformed; -2 body too
// large; -3 headers too large; -4 unsupported (HTTP/2 preface, bad version).
// scan: bytes at the start of buf already searched for the end of the head, in vain.
static int web_parse(const char *buf, size_t len, size_t max_body, web_req *r, size_t *used, size_t scan) {
    r->body_str = NULL;
    r->hlen = 0;
    // skip empty lines between pipelined requests
    size_t lead = 0;
    while (lead + 1 < len && buf[lead] == '\r' && buf[lead + 1] == '\n') lead += 2;
    buf += lead; len -= lead;
    size_t from = scan > lead + 3 ? scan - lead - 3 : 0;
    const char *end = (const char *)memmem(buf + from, len - from, "\r\n\r\n", 4);
    if (!end) return len > 65536 ? -3 : 0;
    if ((size_t)(end - buf) > 65536) return -3;
    const char *eol = (const char *)memchr(buf, '\r', (size_t)(end - buf) + 1);
    const char *sp1 = (const char *)memchr(buf, ' ', (size_t)(eol - buf));
    if (!sp1 || sp1 == buf) return -1;
    const char *sp2 = (const char *)memchr(sp1 + 1, ' ', (size_t)(eol - sp1 - 1));
    if (!sp2 || sp2 == sp1 + 1) return -1;
    if (eol - sp2 - 1 != 8 || memcmp(sp2 + 1, "HTTP/1.", 7) != 0) return -4;
    bool http10 = sp2[8] == '0';
    r->method = (web_slice){ buf, (uint32_t)(sp1 - buf) };
    const char *target = sp1 + 1;
    if (*target != '/' && !(sp2 - target == 1 && *target == '*')) {
        // absolute-form (proxies): keep the path
        const char *s = (const char *)memmem(target, (size_t)(sp2 - target), "://", 3);
        if (s) { const char *sl = (const char *)memchr(s + 3, '/', (size_t)(sp2 - s - 3)); target = sl ? sl : sp2; }
    }
    const char *q = (const char *)memchr(target, '?', (size_t)(sp2 - target));
    r->path = (web_slice){ target, (uint32_t)((q ? q : sp2) - target) };
    if (r->path.n == 0) r->path = (web_slice){ "/", 1 };
    r->query = q ? (web_slice){ q + 1, (uint32_t)(sp2 - q - 1) } : (web_slice){ "", 0 };
    r->head = (web_slice){ eol + 2, (uint32_t)(end + 2 - (eol + 2)) };
    r->close = http10;
    r->keep10 = false;
    r->expect = false;
    const char *m = r->method.p;
    uint32_t ml = r->method.n;
    r->mid = -1;
    switch (ml) {
    case 3: if (!memcmp(m, "GET", 3)) r->mid = 0; else if (!memcmp(m, "PUT", 3)) r->mid = 2; break;
    case 4: if (!memcmp(m, "POST", 4)) r->mid = 1; else if (!memcmp(m, "HEAD", 4)) r->mid = 5; break;
    case 5: if (!memcmp(m, "PATCH", 5)) r->mid = 4; break;
    case 6: if (!memcmp(m, "DELETE", 6)) r->mid = 3; break;
    case 7: if (!memcmp(m, "OPTIONS", 7)) r->mid = 6; break;
    }
    r->head_only = r->mid == 5;
    size_t clen = 0;
    bool has_clen = false, chunked = false;
    const char *p = eol + 2;
    while (p < end) {
        const char *e = (const char *)memchr(p, '\r', (size_t)(end + 1 - p));
        if (!e) e = end;
        size_t ln = (size_t)(e - p);
        switch (p[0] | 32) {
        case 'c':
            if (ln > 15 && web_ieqn(p, "content-length:", 15)) {
                const char *v = p + 15;
                while (v < e && *v == ' ') v++;
                size_t n = 0; int d = 0;
                while (v < e && *v >= '0' && *v <= '9') { n = n * 10 + (size_t)(*v - '0'); v++; if (++d > 15) return -2; }
                if (!d) return -1;
                if (has_clen && n != clen) return -1;
                clen = n; has_clen = true;
            } else if (ln > 11 && web_ieqn(p, "connection:", 11)) {
                const char *v = p + 11;
                while (v < e && *v == ' ') v++;
                if (web_ieq(v, (size_t)(e - v), "close")) r->close = true;
                else if (web_ieq(v, (size_t)(e - v), "keep-alive")) { r->close = false; r->keep10 = http10; }
                else if ((size_t)(e - v) >= 5 && memmem(v, (size_t)(e - v), "lose", 4)) r->close = true;
            }
            break;
        case 't':
            if (ln > 18 && web_ieqn(p, "transfer-encoding:", 18)) {
                const char *v = p + 18;
                while (v < e && *v == ' ') v++;
                if ((size_t)(e - v) >= 7 && web_ieqn(e - 7, "chunked", 7)) chunked = true;
                else return -1;
            }
            break;
        case 'e':
            if (ln > 7 && web_ieqn(p, "expect:", 7)) r->expect = true;
            break;
        }
        p = e + 2;
    }
    size_t head = (size_t)(end - buf) + 4;
    r->chunked = chunked;
    r->clen = clen;
    r->hlen = (uint32_t)(lead + head);
    if (chunked) {
        if (has_clen) return -1;
        Str_t *b = NULL; size_t u = 0;
        int st = web_dechunk(buf + head, len - head, max_body, &b, &u);
        if (st <= 0) return st;
        r->body_str = b;
        r->body = (web_slice){ b->data, b->len };
        *used = lead + head + u;
        return 1;
    }
    if (clen > max_body) return -2;
    if (len < head + clen) return 0;
    r->body = (web_slice){ buf + head, (uint32_t)clen };
    *used = lead + head + clen;
    return 1;
}
static Str_t *web_method_str(const web_req *r) {
    if (r->mid >= 0) return web_methods[r->mid];
    return str_from(r->method.p, r->method.n);
}
// find the route for a request; NULL: none (the fallback answers)
static web_route *web_route_find(web_srv *s, const web_req *r, web_slice *vals, int *nv) {
    const char *p = r->path.p, *end = p + r->path.n;
    const char *first = p + 1 < end ? p + 1 : NULL;
    *nv = 0;
    web_node *n = web_walk(&s->root, first, end, vals, 0, nv);
    if (!n) return NULL;
    web_route *get = NULL, *any = NULL;
    for (int i = 0; i < n->nr; i++) {
        web_route *rt = &s->routes[n->rix[i]];
        if (rt->mlen == r->method.n && memcmp(rt->method, r->method.p, rt->mlen) == 0) return rt;
        if (rt->mlen == 3 && memcmp(rt->method, "GET", 3) == 0) get = rt;
        else if (rt->mlen == 1 && rt->method[0] == '*') any = rt;
    }
    if (r->head_only && get) return get;
    return any;
}
static Str_t *web_pack_params(const web_route *rt, const web_slice *vals, int nv) {
    int n = nv < rt->np ? nv : rt->np;
    size_t total = 0;
    for (int i = 0; i < n; i++) total += 1 + rt->pnl[i] + 4 + vals[i].n;
    if (!total) return TERN_EMPTY_STR;
    Str_t *s = str_new((int64_t)total);
    char *o = s->data;
    for (int i = 0; i < n; i++) {
        *o++ = (char)rt->pnl[i];
        memcpy(o, rt->pn[i], rt->pnl[i]); o += rt->pnl[i];
        const char *v = vals[i].p;
        uint32_t vl = vals[i].n;
        if (memchr(v, '%', vl)) {           // decode in place into the packed string
            char *lenp = o; o += 4;
            uint32_t k = 0;
            for (uint32_t j = 0; j < vl; j++) {
                char c = v[j];
                if (c == '%' && j + 2 < vl && web_hexval(v[j + 1]) >= 0 && web_hexval(v[j + 2]) >= 0) {
                    c = (char)(web_hexval(v[j + 1]) * 16 + web_hexval(v[j + 2]));
                    j += 2;
                }
                o[k++] = c;
            }
            memcpy(lenp, &k, 4);
            o += k;
        } else {
            memcpy(o, &vl, 4); o += 4;
            memcpy(o, v, vl); o += vl;
        }
    }
    s->len = (uint32_t)(o - s->data);
    return s;
}

// Input buffers up to WEB_IN_HEAP bytes come from malloc; bigger ones are Tern heap
// blocks, whose pages go back to the OS when they're freed (malloc keeps them resident).
#define WEB_IN_HEAP 65536
static void web_in_free(web_conn *c) {
    if (c->icap > WEB_IN_HEAP) tern_block_free_grown(c->in - offsetof(Str_t, data));
    else free(c->in);
    c->in = NULL; c->icap = 0;
}
static void web_in_resize(web_conn *c, size_t cap) {
    char *nb;
    if (cap <= WEB_IN_HEAP && c->icap <= WEB_IN_HEAP) {
        nb = (char *)realloc(c->in, cap);
        if (!nb) tern_oom();
    } else {
        nb = cap <= WEB_IN_HEAP ? (char *)malloc(cap) : str_new((int64_t)cap)->data;
        if (!nb) tern_oom();
        memcpy(nb, c->in, c->ilen);
        web_in_free(c);
    }
    c->in = nb; c->icap = (uint32_t)cap;
}
static bool web_in_grow(web_conn *c) {
    size_t cap = c->icap ? (size_t)c->icap * 2 : 8192;
    if (cap > c->srv->max_body + 131072) cap = c->srv->max_body + 131072;
    if (cap <= c->icap) return false;
    web_in_resize(c, cap);
    return true;
}

// ---------------------------------------------------------------- responses
static void web_out_grow(web_conn *c, size_t need) {
    size_t cap = c->ocap ? c->ocap : 4096;
    while (cap < c->olen + need) cap *= 2;
    char *nb = (char *)realloc(c->out, cap);
    if (!nb) tern_oom();
    c->out = nb; c->ocap = (uint32_t)cap;
}
static inline void web_out(web_conn *c, const char *p, size_t n) {
    if (TERN_UNLIKELY(c->olen + n > c->ocap)) web_out_grow(c, n);
    memcpy(c->out + c->olen, p, n);
    c->olen += (uint32_t)n;
}
static bool web_flush(web_conn *c) {
    if (!c->olen) return true;
    bool ok = web_write_all(c->fd, c->out, c->olen, 30000);
    c->olen = 0;
    if (c->ocap > 262144) { free(c->out); c->out = NULL; c->ocap = 0; }
    return ok;
}
// a file's bytes after the response head (the head is flushed first); false: the client is gone
static bool web_send_file(web_conn *c, const char *path, size_t pn, int64_t off, int64_t len) {
    char p[1024];
    snprintf(p, sizeof p, "%.*s", (int)(pn < sizeof p ? pn : sizeof p - 1), path);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = web_flush(c);
    char *buf = ok ? (char *)malloc(65536) : NULL;
    while (ok && len > 0) {
        ssize_t r = pread(fd, buf, (size_t)(len < 65536 ? len : 65536), off);
        if (r <= 0) { ok = false; break; }
        ok = web_write_all(c->fd, buf, (size_t)r, 30000);
        off += r; len -= r;
    }
    free(buf);
    close(fd);
    return ok;
}
// the response head and body; up: 1 WebSocket (101, no body), 2 event stream (chunked), 3 a file
static void web_respond(web_conn *c, const web_req *r, int64_t status, const Str_t *ct, const Str_t *hdrs, const Str_t *body, int64_t up) {
    if (status < 100 || status > 999) status = 500;
    c->last_status = (int)status;
    size_t need = 176 + ct->len + hdrs->len;
    if (TERN_UNLIKELY(c->olen + need > c->ocap)) web_out_grow(c, need);
    char *o = c->out + c->olen;
    memcpy(o, "HTTP/1.1 ", 9); o += 9;
    o[0] = (char)('0' + status / 100); o[1] = (char)('0' + status / 10 % 10); o[2] = (char)('0' + status % 10); o[3] = ' ';
    o += 4;
    const char *why = web_reason(status);
    size_t wl = strlen(why);
    memcpy(o, why, wl); o += wl;
    memcpy(o, "\r\n", 2); o += 2;
    if (ct->len) {
        memcpy(o, "Content-Type: ", 14); o += 14;
        memcpy(o, ct->data, ct->len); o += ct->len;
        memcpy(o, "\r\n", 2); o += 2;
    }
    if (hdrs->len) {
        memcpy(o, hdrs->data, hdrs->len); o += hdrs->len;
        if (hdrs->data[hdrs->len - 1] != '\n') { memcpy(o, "\r\n", 2); o += 2; }
    }
    bool nobody = status == 204 || status == 304 || status < 200;
    int64_t foff = 0, flen = 0;
    const char *fpath = NULL;
    if (up == 3) {                     // a file (web.static): body is "offset length path"
        char *q = NULL;
        foff = strtoll(body->data, &q, 10);
        flen = strtoll(q, &q, 10);
        fpath = q + 1;
    }
    if (up == 2) {
        memcpy(o, "Transfer-Encoding: chunked\r\n", 28); o += 28;
    } else if (!nobody) {
        memcpy(o, "Content-Length: ", 16); o += 16;
        o += tern_itoa(o, up == 3 ? flen : body->len);
        memcpy(o, "\r\n", 2); o += 2;
    }
    if (up != 1) {
        memcpy(o, "Date: ", 6); o += 6;
        memcpy(o, web_date(), 29); o += 29;
        memcpy(o, "\r\n", 2); o += 2;
    }
    if (r->close && up != 1) { memcpy(o, "Connection: close\r\n", 19); o += 19; }
    else if (r->keep10 && up != 1) { memcpy(o, "Connection: keep-alive\r\n", 24); o += 24; }
    memcpy(o, "\r\n", 2); o += 2;
    c->olen = (uint32_t)(o - c->out);
    if (up == 3) {
        if (!nobody && !r->head_only && !web_send_file(c, fpath, body->len - (uint32_t)(fpath - body->data), foff, flen)) c->closing = true;
        return;
    }
    if (nobody || r->head_only || up) return;
    if (body->len >= 65536) {           // large bodies go straight to the socket
        struct iovec v[2] = { { c->out, c->olen }, { (void *)body->data, body->len } };
        if (!web_writev_all(c->fd, v, 2, 30000)) c->closing = true;
        c->olen = 0;
        return;
    }
    web_out(c, body->data, body->len);
}
static void web_fail_500(web_conn *c, const web_req *r) {
    fflush(stdout);
    fprintf(stderr, "roost: %.*s %.*s failed: %s\n", (int)r->method.n, r->method.p, (int)r->path.n, r->path.p, tern_panic_msg);
    web_respond(c, r, 500, web_500_ct, TERN_EMPTY_STR, web_500_msg, 0);
}
static void web_bad_request(web_conn *c, int st) {
    const char *m = st == -2 ? "HTTP/1.1 413 Payload Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                  : st == -3 ? "HTTP/1.1 431 Request Header Fields Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                  : st == -4 ? "HTTP/1.1 505 HTTP Version Not Supported\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                  : "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    web_out(c, m, strlen(m));
    c->closing = true;
}

// the glue that calls Tern handlers (generated for the program's types by web_glue in compiler/codegen/cgen.tn)
static void tern_web_invoke(web_conn *c, web_req *r, web_route *rt, tern_fnv *h, Str_t *params);
static void tern_web_session(web_conn *c);
// req.body: the str the body was read into (handed over), else a copy of the bytes
static Str_t *web_req_body(web_req *r) {
    Str_t *s = r->body_str;
    if (!s) return str_from(r->body.p, r->body.n);
    r->body_str = NULL;
    return s;
}

// after a 101 / event-stream response: send it, and start the socket session
static uint32_t web_upgrade_begin(web_conn *c, int kind) {
    if (!web_flush(c)) c->closing = true;
    c->upgraded = true;
    size_t left = c->ilen > c->consumed ? c->ilen - c->consumed : 0;
    return web_session_begin(c->fd, kind == 1 ? WEB_K_WS_SERVER : WEB_K_SSE, c->in + c->consumed, left);
}
static void web_upgrade_end(web_conn *c, int kind) {
    web_fdx *x = web_fdx_get(c->fd);
    tern_amutex_lock(&x->wmu);
    if (kind == 1 && !x->sent_close && !x->closed) {
        char b[2] = { 0x03, (char)0xE8 };
        web_ws_frame(c->fd, x, 8, b, 2);
        x->sent_close = true;
    } else if (kind == 2 && !x->closed) {
        web_write_all(c->fd, "0\r\n\r\n", 5, 5000);
    }
    tern_amutex_unlock(&x->wmu);
    web_session_end(c->fd);
    c->closing = true;
}

// ---------------------------------------------------------------- streamed request bodies
// A post_stream / put_stream route's handler runs once the headers are in. Its reads decode
// the body (Content-Length or chunked) out of the connection's input buffer into bd, reading
// the socket as needed; multipart parsing works on bd too. Handlers find their connection
// through the running task (web_body_of).
typedef struct web_body {
    web_conn *c;
    uint32_t pos;                 // where the unread (still encoded) body starts in c->in
    bool chunked, done, broken;
    int64_t left;                 // Content-Length bytes left, or bytes left in this chunk
    int cstate;                   // chunked: 0 size line, 1 data, 2 CRLF after data, 3 trailers
    char *bd; uint32_t blen, boff, bcap;   // decoded bytes not yet handed out
    char boundary[80]; uint32_t bn;         // multipart: "\r\n--" + boundary
    int mstate;                   // multipart: 0 before the first part, 1 in a part, 2 between parts, 3 done
    void *task;
} web_body;
static web_body *web_bodies[256];
static int web_bodies_lock;
static web_body *web_body_of(int line) {
    void *me = tern_cur();
    web_body *b = NULL;
    tern_alock(&web_bodies_lock);
    for (int i = 0; i < 256; i++) if (web_bodies[i] && web_bodies[i]->task == me) { b = web_bodies[i]; break; }
    tern_aunlock(&web_bodies_lock);
    if (!b) tern_panic(line, "roost: req.read_body / next_part work in a post_stream or put_stream handler (in its own task)");
    return b;
}
// read more of the socket into c->in (after compacting away what's used); false: gone
static bool web_body_recv(web_body *b) {
    web_conn *c = b->c;
    if (b->pos > 0) {
        memmove(c->in, c->in + b->pos, c->ilen - b->pos);
        c->ilen -= b->pos;
        b->pos = 0;
    }
    if (c->icap - c->ilen < 16384) web_in_resize(c, c->icap ? (size_t)c->icap * 2 : 65536);
    for (;;) {
        ssize_t r = tern_sock_read(c->fd, c->in + c->ilen, c->icap - c->ilen);
        if (r > 0) { c->ilen += (uint32_t)r; return true; }
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!tern_fd_wait(c->fd, false, c->srv->idle_ms) || tern_fd_closing(tern_fdst(c->fd))) break;
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        break;
    }
    b->broken = true;
    snprintf(web_err, sizeof web_err, "the client stopped sending the body");
    return false;
}
static void web_bd_put(web_body *b, const char *p, size_t n) {
    if (b->boff && b->boff == b->blen) b->boff = b->blen = 0;
    if (b->bcap - b->blen < n) {
        if (b->boff) { memmove(b->bd, b->bd + b->boff, b->blen - b->boff); b->blen -= b->boff; b->boff = 0; }
        uint32_t cap = b->bcap ? b->bcap : 65536;
        while (cap - b->blen < n) cap *= 2;
        if (cap != b->bcap) { char *nb = (char *)realloc(b->bd, cap); if (!nb) tern_oom(); b->bd = nb; b->bcap = cap; }
    }
    memcpy(b->bd + b->blen, p, n);
    b->blen += (uint32_t)n;
}
// decode some more of the body into bd: false at its end (or when the client is gone)
static bool web_body_more(web_body *b) {
    web_conn *c = b->c;
    for (;;) {
        if (b->done || b->broken) return false;
        uint32_t avail = c->ilen - b->pos;
        if (!b->chunked) {
            if (b->left == 0) { b->done = true; return false; }
            if (!avail) { if (!web_body_recv(b)) return false; continue; }
            uint32_t take = avail < b->left ? avail : (uint32_t)b->left;
            web_bd_put(b, c->in + b->pos, take);
            b->pos += take; b->left -= take;
            return true;
        }
        const char *p = c->in + b->pos;
        if (b->cstate == 1) {                                   // chunk data
            if (!avail) { if (!web_body_recv(b)) return false; continue; }
            uint32_t take = avail < b->left ? avail : (uint32_t)b->left;
            web_bd_put(b, p, take);
            b->pos += take; b->left -= take;
            if (b->left == 0) b->cstate = 2;
            return true;
        }
        const char *nl = (const char *)memchr(p, '\n', avail);
        if (!nl) {
            if (avail > 4096) { b->broken = true; return false; }
            if (!web_body_recv(b)) return false;
            continue;
        }
        uint32_t ll = (uint32_t)(nl + 1 - p);
        if (b->cstate == 0) {                                   // "1a3f;ext\r\n"
            int64_t n = 0; int d = 0;
            for (const char *q = p; q < nl; q++) {
                int v = web_hexval(*q);
                if (v < 0) break;
                n = n * 16 + v;
                if (++d > 15) { b->broken = true; return false; }
            }
            if (!d) { b->broken = true; return false; }
            b->pos += ll;
            if (n == 0) b->cstate = 3; else { b->left = n; b->cstate = 1; }
        } else if (b->cstate == 2) {                            // the CRLF after a chunk
            b->pos += ll;
            b->cstate = 0;
        } else {                                                // trailers, until an empty line
            b->pos += ll;
            if (ll <= 2) { b->done = true; return false; }
        }
    }
}
static Str_t *web_body_read(int64_t max, int line) {
    web_body *b = web_body_of(line);
    if (max <= 0) return TERN_EMPTY_STR;
    while (b->blen == b->boff && web_body_more(b)) {}
    uint32_t n = b->blen - b->boff;
    if (n > max) n = (uint32_t)max;
    Str_t *s = str_from(b->bd + b->boff, n);
    b->boff += n;
    return s;
}
// multipart: the next part's headers; a Part with no name and no filename after the last
typedef struct { Str_t *name, *filename, *ct; } web_part;
static bool web_bd_need(web_body *b, uint32_t n) {        // at least n decoded bytes buffered
    while (b->blen - b->boff < n) if (!web_body_more(b)) return false;
    return true;
}
static const char *web_bd_find(web_body *b, const char *pat, uint32_t pn, uint32_t from) {
    return b->blen - b->boff >= from + pn ? (const char *)memmem(b->bd + b->boff + from, b->blen - b->boff - from, pat, pn) : NULL;
}
static int64_t web_part_data(web_body *b, char *out, int64_t max);
static Str_t *web_hval(const char *p, const char *e, const char *key) {     // key="value" in a header value
    size_t kl = strlen(key);
    for (const char *q = p; q + kl < e; q++) {
        if ((q == p || q[-1] == ';' || q[-1] == ' ') && web_ieqn(q, key, kl) && q[kl] == '=') {
            const char *v = q + kl + 1, *ve;
            if (v < e && *v == '"') { v++; ve = v; while (ve < e && *ve != '"') ve++; }
            else { ve = v; while (ve < e && *ve != ';') ve++; }
            return str_from(v, ve - v);
        }
    }
    return TERN_EMPTY_STR;
}
static web_part web_part_next(int line) {
    web_body *b = web_body_of(line);
    web_part r = { TERN_EMPTY_STR, TERN_EMPTY_STR, TERN_EMPTY_STR };
    if (!b->bn) { snprintf(web_err, sizeof web_err, "not a multipart body"); return r; }
    if (b->mstate == 1) { char junk[16384]; while (web_part_data(b, junk, sizeof junk) > 0) {} }
    if (b->mstate == 3) return r;
    if (b->mstate == 0) {                    // the first delimiter has no CRLF before it
        const char *d;
        for (;;) {
            d = web_bd_find(b, b->boundary + 2, b->bn - 2, 0);
            if (d || !web_body_more(b)) break;
        }
        if (!d) { b->mstate = 3; return r; }
        b->boff = (uint32_t)(d - b->bd) + b->bn - 2;
    }
    if (!web_bd_need(b, 2)) { b->mstate = 3; return r; }
    if (!memcmp(b->bd + b->boff, "--", 2)) { b->mstate = 3; return r; }   // the closing delimiter
    const char *he;
    for (;;) {
        he = web_bd_find(b, "\r\n\r\n", 4, 0);
        if (he || b->blen - b->boff > 65536 || !web_body_more(b)) break;
    }
    if (!he) { b->mstate = 3; b->broken = true; return r; }
    const char *p = b->bd + b->boff;
    while (p < he) {
        const char *e = (const char *)memmem(p, (size_t)(he + 2 - p), "\r\n", 2);
        if (!e) e = he;
        const char *colon = (const char *)memchr(p, ':', (size_t)(e - p));
        if (colon) {
            const char *v = colon + 1;
            while (v < e && *v == ' ') v++;
            if (web_ieq(p, (size_t)(colon - p), "content-disposition")) {
                rl_s(r.name); rl_s(r.filename);
                r.name = web_hval(v, e, "name");
                r.filename = web_hval(v, e, "filename");
            } else if (web_ieq(p, (size_t)(colon - p), "content-type")) {
                rl_s(r.ct);
                r.ct = str_from(v, e - v);
            }
        }
        p = e + 2;
    }
    b->boff = (uint32_t)(he - b->bd) + 4;
    b->mstate = 1;
    return r;
}
// the current part's bytes, up to max (0 at the part's end)
static int64_t web_part_data(web_body *b, char *out, int64_t max) {
    if (b->mstate != 1) return 0;
    for (;;) {
        const char *d = web_bd_find(b, b->boundary, b->bn, 0);
        uint32_t have = b->blen - b->boff;
        int64_t safe = d ? d - (b->bd + b->boff) : (int64_t)have - (int64_t)b->bn;   // bytes surely before the delimiter
        if (safe > 0 || d) {
            int64_t n = safe < max ? safe : max;
            if (n > 0) { memcpy(out, b->bd + b->boff, (size_t)n); b->boff += (uint32_t)n; return n; }
            b->boff += b->bn;                  // at the delimiter: the part is over
            b->mstate = 2;
            return 0;
        }
        if (!web_body_more(b)) { b->mstate = 3; return 0; }
    }
}
static Str_t *web_part_read(int64_t max, int line) {
    web_body *b = web_body_of(line);
    if (max <= 0 || b->mstate != 1) return TERN_EMPTY_STR;
    if (max > (1 << 24)) max = 1 << 24;
    Str_t *s = str_new(max);
    int64_t n = web_part_data(b, s->data, max);
    if (n <= 0) { rl_s(s); return TERN_EMPTY_STR; }
    s->len = (uint32_t)n;
    return s;
}
// the rest of the body (or of the current part) into a file: bytes written, -1 on failure
static int64_t web_body_save(const Str_t *path, bool part, int line) {
    web_body *b = web_body_of(line);
    char *p = tern_cstr(path);
    FILE *f = fopen(p, "wb");
    if (!f) { snprintf(web_err, sizeof web_err, "can't write %s: %s", p, strerror(errno)); free(p); return -1; }
    free(p);
    int64_t total = 0;
    char *buf = (char *)malloc(65536);
    bool ok = true;
    for (;;) {
        int64_t n;
        if (part) n = web_part_data(b, buf, 65536);
        else {
            while (b->blen == b->boff && web_body_more(b)) {}
            n = b->blen - b->boff;
            if (n > 65536) n = 65536;
            memcpy(buf, b->bd + b->boff, (size_t)n);
            b->boff += (uint32_t)n;
        }
        if (n <= 0) break;
        if (fwrite(buf, 1, (size_t)n, f) != (size_t)n) { ok = false; snprintf(web_err, sizeof web_err, "write failed: %s", strerror(errno)); break; }
        total += n;
    }
    free(buf);
    if (fclose(f) != 0) ok = false;
    if (b->broken) ok = false;
    return ok ? total : -1;
}
static void web_server_limit(int64_t id, int64_t n, int line) { web_srv_get(id, line)->max_conns = n; }
static void web_route_stream(int64_t id, int line) {
    web_srv *s = web_srv_get(id, line);
    if (s->nroutes) { s->routes[s->nroutes - 1].stream = true; s->nstream++; }
}

// ---------------------------------------------------------------- metrics (r.metrics(path))
// Per route, method and status: a request count and a latency histogram, kept only once a
// router asks for them; plus the counters and gauges programs set (web.metric_add / _set).
// Served in Prometheus' text format.
#include <sys/resource.h>
#define WEB_LIT(o, lit) str_append_raw(o, lit, (int64_t)(sizeof(lit) - 1))
static const double web_mb[] = { 0.001, 0.0025, 0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1, 2.5, 5, 10 };
#define WEB_NB (int)(sizeof web_mb / sizeof *web_mb)
typedef struct { const char *route; int8_t mid; int16_t status; uint64_t n; double sum; uint64_t b[WEB_NB]; } web_mrow;
typedef struct { char name[96]; char labels[160]; double v; bool gauge; } web_umetric;
static int web_metrics_on, web_metrics_lock;
static web_mrow *web_mrows; static int web_nmrows, web_cmrows;
static web_umetric *web_umetrics; static int web_numetrics, web_cumetrics;
static int64_t web_mstart_us;
static void web_metrics_enable(void) {
    if (!web_mstart_us) web_mstart_us = web_now_us();
    __atomic_store_n(&web_metrics_on, 1, __ATOMIC_RELEASE);
}
static void web_metrics_record(const web_route *rt, int mid, int status, double secs) {
    const char *route = rt ? rt->pattern : "(unmatched)";
    tern_alock(&web_metrics_lock);
    web_mrow *m = NULL;
    for (int i = 0; i < web_nmrows; i++)
        if (web_mrows[i].route == route && web_mrows[i].mid == mid && web_mrows[i].status == status) { m = &web_mrows[i]; break; }
    if (!m) {
        if (web_nmrows == web_cmrows) {
            web_cmrows = web_cmrows ? web_cmrows * 2 : 64;
            web_mrows = (web_mrow *)realloc(web_mrows, (size_t)web_cmrows * sizeof *web_mrows);
            if (!web_mrows) tern_oom();
        }
        m = &web_mrows[web_nmrows++];
        memset(m, 0, sizeof *m);
        m->route = route; m->mid = (int8_t)mid; m->status = (int16_t)status;
    }
    m->n++;
    m->sum += secs;
    for (int i = 0; i < WEB_NB; i++) if (secs <= web_mb[i]) m->b[i]++;
    tern_aunlock(&web_metrics_lock);
}
static void web_metric_put(const Str_t *name, const Str_t *labels, double v, bool gauge) {
    tern_alock(&web_metrics_lock);
    web_umetric *m = NULL;
    for (int i = 0; i < web_numetrics; i++)
        if (str_eq_lit(name, web_umetrics[i].name, (uint32_t)strlen(web_umetrics[i].name)) &&
            str_eq_lit(labels, web_umetrics[i].labels, (uint32_t)strlen(web_umetrics[i].labels))) { m = &web_umetrics[i]; break; }
    if (!m) {
        if (web_numetrics == web_cumetrics) {
            web_cumetrics = web_cumetrics ? web_cumetrics * 2 : 32;
            web_umetrics = (web_umetric *)realloc(web_umetrics, (size_t)web_cumetrics * sizeof *web_umetrics);
            if (!web_umetrics) tern_oom();
        }
        m = &web_umetrics[web_numetrics++];
        memset(m, 0, sizeof *m);
        snprintf(m->name, sizeof m->name, "%.*s", (int)name->len, name->data);
        snprintf(m->labels, sizeof m->labels, "%.*s", (int)labels->len, labels->data);
        m->gauge = gauge;
    }
    if (gauge) m->v = v; else m->v += v;
    tern_aunlock(&web_metrics_lock);
}
static void web_prom_route(Str_t **o, const web_mrow *m) {      // route="...",method="..."
    WEB_LIT(o, "route=\"");
    for (const char *p = m->route; *p; p++) {
        if (*p == '"' || *p == '\\') WEB_LIT(o, "\\");
        str_append_raw(o, p, 1);
    }
    WEB_LIT(o, "\",method=\"");
    const char *mn = m->mid >= 0 && m->mid < 7 && web_methods[m->mid] ? web_methods[m->mid]->data : "OTHER";
    str_append_raw(o, mn, (int64_t)strlen(mn));
    WEB_LIT(o, "\"");
}
static Str_t *web_metrics_text(void) {
    Str_t *o = TERN_EMPTY_STR;
    char b[256];
    tern_alock(&web_metrics_lock);
    WEB_LIT(&o, "# HELP tern_http_requests_total HTTP requests answered.\n# TYPE tern_http_requests_total counter\n");
    for (int i = 0; i < web_nmrows; i++) {
        WEB_LIT(&o, "tern_http_requests_total{");
        web_prom_route(&o, &web_mrows[i]);
        int n = snprintf(b, sizeof b, ",status=\"%d\"} %llu\n", web_mrows[i].status, (unsigned long long)web_mrows[i].n);
        str_append_raw(&o, b, n);
    }
    WEB_LIT(&o, "# HELP tern_http_request_duration_seconds Time to answer HTTP requests.\n# TYPE tern_http_request_duration_seconds histogram\n");
    for (int i = 0; i < web_nmrows; i++) {
        web_mrow *m = &web_mrows[i];
        for (int k = 0; k <= WEB_NB; k++) {
            WEB_LIT(&o, "tern_http_request_duration_seconds_bucket{");
            web_prom_route(&o, m);
            int n = k < WEB_NB ? snprintf(b, sizeof b, ",status=\"%d\",le=\"%g\"} %llu\n", m->status, web_mb[k], (unsigned long long)m->b[k])
                               : snprintf(b, sizeof b, ",status=\"%d\",le=\"+Inf\"} %llu\n", m->status, (unsigned long long)m->n);
            str_append_raw(&o, b, n);
        }
        WEB_LIT(&o, "tern_http_request_duration_seconds_sum{");
        web_prom_route(&o, m);
        int n = snprintf(b, sizeof b, ",status=\"%d\"} %.6f\n", m->status, m->sum);
        str_append_raw(&o, b, n);
        WEB_LIT(&o, "tern_http_request_duration_seconds_count{");
        web_prom_route(&o, m);
        n = snprintf(b, sizeof b, ",status=\"%d\"} %llu\n", m->status, (unsigned long long)m->n);
        str_append_raw(&o, b, n);
    }
    const char *last = "";
    for (int i = 0; i < web_numetrics; i++) {
        web_umetric *m = &web_umetrics[i];
        if (strcmp(last, m->name)) {
            int n = snprintf(b, sizeof b, "# TYPE %s %s\n", m->name, m->gauge ? "gauge" : "counter");
            str_append_raw(&o, b, n);
            last = m->name;
        }
        int n = m->labels[0] ? snprintf(b, sizeof b, "%s{%s} %.17g\n", m->name, m->labels, m->v) : snprintf(b, sizeof b, "%s %.17g\n", m->name, m->v);
        str_append_raw(&o, b, n < (int)sizeof b ? n : (int)sizeof b - 1);
    }
    tern_aunlock(&web_metrics_lock);
    int64_t live = 0;
    tern_alock(&web_srvs_lock);
    for (int i = 0; i < WEB_MAX_SERVERS; i++) if (web_srvs[i]) live += __atomic_load_n(&web_srvs[i]->live, __ATOMIC_RELAXED);
    tern_aunlock(&web_srvs_lock);
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    double cpu = (double)ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 + (double)ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
#ifdef __APPLE__
    double rss = (double)ru.ru_maxrss;              // (bytes on macOS: the peak)
#else
    double rss = (double)ru.ru_maxrss * 1024;       // (KB on Linux: the peak)
#endif
    int n = snprintf(b, sizeof b, "# TYPE tern_http_connections gauge\ntern_http_connections %lld\n"
                     "# TYPE process_cpu_seconds_total counter\nprocess_cpu_seconds_total %.3f\n", (long long)live, cpu);
    str_append_raw(&o, b, n);
    n = snprintf(b, sizeof b, "# TYPE process_max_resident_memory_bytes gauge\nprocess_max_resident_memory_bytes %.0f\n"
                 "# TYPE process_uptime_seconds gauge\nprocess_uptime_seconds %.3f\n", rss, (double)(web_now_us() - web_mstart_us) / 1e6);
    str_append_raw(&o, b, n);
    return o;
}

// req's matched route pattern ("/users/{id}"; "" if none), once web_track_routes was called
// (Sentry's middleware does): recorded per connection, only then
static int web_routes_tracked;
static void web_track_routes(void) { __atomic_store_n(&web_routes_tracked, 1, __ATOMIC_RELEASE); }
static Str_t *web_route_of(int64_t fd) {
    web_fdx *x = web_fdx_get((int)fd);
    const char *p = x ? x->route : NULL;
    return p ? str_from(p, (int64_t)strlen(p)) : TERN_EMPTY_STR;
}
static void web_handle(web_conn *c, web_req *r) {
    web_srv *s = c->srv;
    web_slice vals[WEB_MAX_PARAMS];
    int nv = 0;
    web_route *rt = web_route_find(s, r, vals, &nv);
    Str_t *params = rt && rt->np && nv ? web_pack_params(rt, vals, nv) : TERN_EMPTY_STR;
    if (TERN_UNLIKELY(__atomic_load_n(&web_routes_tracked, __ATOMIC_RELAXED)))
        web_fdx_get(c->fd)->route = rt ? rt->pattern : NULL;
    if (TERN_UNLIKELY(__atomic_load_n(&web_metrics_on, __ATOMIC_RELAXED))) {
        int64_t t0 = web_now_us();
        tern_web_invoke(c, r, rt, rt ? rt->h : s->fallback, params);
        web_metrics_record(rt, r->mid, c->last_status, (double)(web_now_us() - t0) / 1e6);
        return;
    }
    tern_web_invoke(c, r, rt, rt ? rt->h : s->fallback, params);
}

// A request for a streaming route: run its handler now (with an empty req.body), then skip
// whatever of the body it didn't read. 1: handled (*off is past it), 0: not one, -1: close.
static int web_try_stream(web_conn *c, size_t *off, size_t scan) {
    const char *start = c->in + *off;
    size_t avail = c->ilen - *off, from = scan > 3 ? scan - 3 : 0;
    const char *end = (const char *)memmem(start + from, avail - from, "\r\n\r\n", 4);
    if (!end) return 0;
    size_t hl = (size_t)(end + 4 - start);
    web_req r;
    size_t used = 0;
    int st = web_parse(start, hl, (size_t)1 << 62, &r, &used, 0);
    if (st < 0 || !(r.clen || r.chunked)) { rl_s(r.body_str); return 0; }
    web_slice vals[WEB_MAX_PARAMS];
    int nv = 0;
    web_route *rt = web_route_find(c->srv, &r, vals, &nv);
    if (!rt || !rt->stream) { rl_s(r.body_str); return 0; }
    rl_s(r.body_str);
    r.body_str = NULL;
    r.body = (web_slice){ "", 0 };
    if (r.expect) { web_out(c, "HTTP/1.1 100 Continue\r\n\r\n", 25); if (!web_flush(c)) return -1; }
    web_body *b = (web_body *)calloc(1, sizeof *b);
    if (!b) tern_oom();
    b->c = c;
    b->pos = (uint32_t)(*off + hl);
    b->chunked = r.chunked;
    b->left = r.chunked ? 0 : (int64_t)r.clen;
    b->task = tern_cur();
    Str_t *hn = str_from("content-type", 12), *hv = str_from(r.head.p, r.head.n), *ct = web_header_get(hv, hn);
    rl_s(hn); rl_s(hv);
    if (ct->len > 10 && web_ieqn(ct->data, "multipart/", 10)) {
        Str_t *bd = web_hval(ct->data, ct->data + ct->len, "boundary");
        if (bd->len && bd->len < sizeof b->boundary - 5) {
            b->bn = (uint32_t)snprintf(b->boundary, sizeof b->boundary, "\r\n--%.*s", (int)bd->len, bd->data);
        }
        rl_s(bd);
    }
    rl_s(ct);
    int slot = -1;
    tern_alock(&web_bodies_lock);
    for (int i = 0; i < 256; i++) if (!web_bodies[i]) { web_bodies[i] = b; slot = i; break; }
    tern_aunlock(&web_bodies_lock);
    if (slot < 0) { free(b); web_bad_request(c, -2); return -1; }
    c->body = b;
    Str_t *params = rt->np && nv ? web_pack_params(rt, vals, nv) : TERN_EMPTY_STR;
    tern_web_invoke(c, &r, rt, rt->h, params);    // (copies what it needs out of c->in first)
    tern_alock(&web_bodies_lock);
    web_bodies[slot] = NULL;
    tern_aunlock(&web_bodies_lock);
    c->body = NULL;
    // skip the unread rest of the body (up to 64 MB; beyond that, just close)
    int64_t skipped = 0;
    while (!b->done && !b->broken && skipped < ((int64_t)64 << 20)) {
        b->boff = b->blen;
        if (!web_body_more(b)) break;
        skipped += b->blen - b->boff;
    }
    bool ok = b->done && !b->broken;
    *off = b->pos;
    free(b->bd);
    free(b);
    if (!ok || r.close) c->closing = true;
    if (c->olen && !web_flush(c)) return -1;
    return ok ? 1 : -1;
}
// Bodies from WEB_BIG_BODY bytes (Content-Length) are read straight into the str that
// becomes req.body, allocated once at their size, instead of growing the input buffer.
#define WEB_BIG_BODY 65536
// a request at off isn't all in yet: remember how far its head was searched, answer
// "Expect: 100-continue", and start reading a big body into its str
static void web_pending(web_conn *c, const web_req *r, size_t off) {
    size_t avail = c->ilen - off;
    c->hscan = (uint32_t)(r->hlen ? r->hlen - 1 : avail);
    if (!r->hlen) return;
    if (!c->hlen) c->bsince = __atomic_load_n(&web_now_ms, __ATOMIC_RELAXED);
    c->hlen = r->hlen;
    if (r->expect && !c->sent_continue) {
        web_out(c, "HTTP/1.1 100 Continue\r\n\r\n", 25);
        c->sent_continue = true;
    }
    if (r->chunked || r->clen < WEB_BIG_BODY || c->big) return;
    size_t have = avail - r->hlen;
    Str_t *b = str_new((int64_t)r->clen);
    memcpy(b->data, c->in + off + r->hlen, have);
    b->len = (uint32_t)have;
    c->big = b;
    c->bneed = (uint32_t)r->clen;
    c->ilen = (uint32_t)(off + r->hlen);
}
// the big body is all in: it's the request's body
static int web_big_done(web_conn *c, web_req *r, size_t off, size_t *used) {
    if (off || r->hlen != c->ilen || r->chunked || r->clen != c->bneed || c->big->len != c->bneed) return -1;
    r->body_str = c->big;
    r->body = (web_slice){ c->big->data, c->big->len };
    c->big = NULL;
    *used = r->hlen;
    return 1;
}
// handle every complete request in the input buffer; false: close the connection
static bool web_process(web_conn *c) {
    size_t off = 0, scan = c->hscan;    // (scan: for the request at offset 0)
    while (off < c->ilen && !c->closing) {
        web_req r;
        size_t used = 0;
        if (c->srv->nstream) {
            int sst = web_try_stream(c, &off, off ? 0 : scan);
            if (sst < 0) return false;
            if (sst > 0) { c->hscan = c->hlen = 0; continue; }
        }
        int st = web_parse(c->in + off, c->ilen - off, c->srv->max_body, &r, &used, off ? 0 : scan);
        if (st == 0 && c->big) st = web_big_done(c, &r, off, &used);
        if (st == 0) { web_pending(c, &r, off); break; }
        if (st < 0) { web_bad_request(c, st); break; }
        c->sent_continue = false;
        c->hscan = c->hlen = 0;
        c->consumed = (uint32_t)(off + used);
        web_handle(c, &r);
        rl_s(r.body_str);
        off += used;
        if (c->pend_kind) return false;               // web_conn_main runs the session
        if (r.close) c->closing = true;
        if (c->olen > 65536 && !c->upgraded && !web_flush(c)) return false;
    }
    if (c->upgraded) return false;
    if (off) {
        if (off < c->ilen) {
            memmove(c->in, c->in + off, c->ilen - off);
            c->rsince = __atomic_load_n(&web_now_ms, __ATOMIC_RELAXED);
        }
        c->ilen -= (uint32_t)off;
    }
    return true;
}

// ---------------------------------------------------------------- connection tasks
typedef struct { tern_fnv h; web_srv *srv; web_conn *c; } web_task_fn;

// n bytes arrived; body bytes buy the body's clock time (a floor of 1000 bytes a second)
static inline void web_got(web_conn *c, size_t n) {
    if (c->big) c->big->len += (uint32_t)n;
    else {
        if (!c->ilen) c->rsince = __atomic_load_n(&web_now_ms, __ATOMIC_RELAXED);
        c->ilen += (uint32_t)n;
    }
    if (c->hlen) c->bsince += (int64_t)n;
}
// before waiting for input: what the sweeper holds the connection to. Idle: the keep-alive
// timeout from now. Mid-head: the header timeout from the request's first byte. Mid-body:
// the header timeout from the body's clock, which can't run ahead of now.
static void web_park(web_conn *c) {
    int64_t now = __atomic_load_n(&web_now_ms, __ATOMIC_RELAXED);
    int st;
    if (!c->ilen && !c->big) {
        c->since = now; st = WEB_IDLE;
    } else if (c->hlen) {
        if (c->bsince > now) c->bsince = now;
        c->since = c->bsince; st = WEB_BODY;
    } else {
        c->since = c->rsince; st = WEB_PARTIAL;
    }
    __atomic_store_n(&c->state, st, __ATOMIC_RELEASE);
}
// after the wait: take the connection back from the sweeper (which may be trimming it)
static inline void web_unpark(web_conn *c) {
    int st = WEB_IDLE;
    while (!__atomic_compare_exchange_n(&c->state, &st, WEB_BUSY, true, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        if (st != WEB_IDLE && st != WEB_TRIM) return;
        st = WEB_IDLE;
    }
}
// the sweeper: a connection idle for a while gives back its buffers (reallocated on its next read)
static size_t web_trim(web_conn *c) {
    int st = WEB_IDLE;
    if (!__atomic_compare_exchange_n(&c->state, &st, WEB_TRIM, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
    size_t freed = 0;
    if (!c->ilen) { freed += c->icap; web_in_free(c); }
    if (!c->olen) { freed += c->ocap; free(c->out); c->out = NULL; c->ocap = 0; }
    __atomic_store_n(&c->state, WEB_IDLE, __ATOMIC_RELEASE);
    return freed;
}
// many buffers were just freed: have malloc give their pages back (it keeps them otherwise)
static void web_malloc_relief(void) {
#ifdef __APPLE__
    malloc_zone_pressure_relief(NULL, 0);
#elif defined(__GLIBC__)
    malloc_trim(0);
#endif
}
static void web_conn_close(web_conn *c) {
    web_srv *s = c->srv;
    tern_alock(&s->lock);
    if (c->prev) c->prev->next = c->next; else s->conns = c->next;
    if (c->next) c->next->prev = c->prev;
    tern_aunlock(&s->lock);
    tern_net_close(c->fd);
    web_in_free(c);
    rl_s(c->big);
    free(c->out);
    free(c);
    __atomic_fetch_sub(&s->live, 1, __ATOMIC_ACQ_REL);
}
static void web_conn_main(tern_fnv *f, void *out) {
    (void)out;
    web_conn *c = ((web_task_fn *)f)->c;
    bool drained = false;
#ifdef TERN_STD_TLS
    if (c->srv->tls_ctx && !tern_tls_accept(c->fd, c->srv->tls_ctx, c->srv->header_ms)) {
        web_conn_close(c);
        return;
    }
#endif
    for (;;) {
        if (drained) {
            web_park(c);
            tern_fd_wait(c->fd, false, -1);
            web_unpark(c);
            drained = false;
        }
        char *dst;
        size_t space;
        if (c->big) {
            dst = c->big->data + c->big->len;
            space = c->bneed - c->big->len;
        } else {
            if (c->icap - c->ilen < 2048 && !web_in_grow(c)) break;
            dst = c->in + c->ilen;
            space = c->icap - c->ilen;
        }
        ssize_t n = tern_sock_read(c->fd, dst, space);
        if (n > 0) {
            web_got(c, (size_t)n);
            // a short read means the socket is drained: skip the read() that would only
            // say EAGAIN (the edge-triggered event fires again when more data arrives)
            drained = tern_sock_drained(c->fd, n, space);
        } else if (n == 0) {
            break;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            drained = true;
            continue;
        } else if (errno == EINTR) {
            continue;
        } else {
            break;
        }
        if (c->big && c->big->len < c->bneed) continue;
        c->state = WEB_BUSY;
        if (!web_process(c)) {
            if (c->pend_kind) tern_web_session(c);
            break;
        }
        if (c->olen && !web_flush(c)) break;
        if (c->closing || __atomic_load_n(&c->srv->draining, __ATOMIC_ACQUIRE)) break;
        if (c->icap > WEB_IN_HEAP && c->ilen == 0) web_in_free(c);
        // more requests may be waiting (pipelined): let this worker's other ready tasks go
        // first, so one busy connection can't hold up the others
        if (!drained && tern_worker_has_ready()) tern_yield();
    }
    if (c->olen && !c->upgraded) web_flush(c);
    web_conn_close(c);
}

static tern_task *web_spawn(web_srv *s, web_conn *c, void (*run)(tern_fnv *, void *), bool spread) {
    web_task_fn *f = (web_task_fn *)tern_fn_new(sizeof(web_task_fn), NULL, NULL);
    f->srv = s;
    f->c = c;
    // spread: queue it round-robin over the workers (the runtime does that for tasks
    // spawned outside a task, which is what a scope depth > 0 looks like to it)
    if (spread) tern_scope_depth++;
    tern_task *t = tern_spawn_task(&f->h, run, NULL);
    if (spread) tern_scope_depth--;
    return t;
}
static void web_accept_main(tern_fnv *f, void *out) {
    (void)out;
    web_srv *s = ((web_task_fn *)f)->srv;
    int lfd = s->lfd;
    while (!__atomic_load_n(&s->stopping, __ATOMIC_ACQUIRE) && !__atomic_load_n(&s->draining, __ATOMIC_ACQUIRE)) {
        if (s->max_conns > 0 && __atomic_load_n(&s->live, __ATOMIC_ACQUIRE) >= s->max_conns) {
            tern_async_sleep(1);                     // at the limit: leave new ones in the backlog
            continue;
        }
        int fd = tern_accept_nb(lfd);
        if (fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) { tern_fd_wait(lfd, false, 100); continue; }
            if (errno == EINTR || errno == ECONNABORTED) continue;
            if (errno == EMFILE || errno == ENFILE) { tern_async_sleep(10); continue; }
            break;
        }
        tern_net_tcp_opts(fd);
        tern_fd *st = tern_fdst(fd);
        st->kind = 2;
        st->eof = 0;
        web_conn *c = (web_conn *)calloc(1, sizeof *c);
        if (!c) tern_oom();
        c->srv = s;
        c->fd = fd;
        c->state = WEB_BUSY;
        c->since = __atomic_load_n(&web_now_ms, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s->live, 1, __ATOMIC_ACQ_REL);
        tern_alock(&s->lock);
        c->next = s->conns;
        if (s->conns) s->conns->prev = c;
        s->conns = c;
        tern_aunlock(&s->lock);
        web_task_fn *cf = (web_task_fn *)tern_fn_new(sizeof(web_task_fn), NULL, NULL);
        cf->srv = s;
        cf->c = c;
        rl_h(tern_spawn_conn(fd, &cf->h, web_conn_main, NULL));   // (on the worker with the fewest connections)
    }
    tern_net_close(lfd);
}
// once a tick: advance the coarse clock, flush the log, close idle and stalled connections
static void web_sweep_main(tern_fnv *f, void *out) {
    (void)out;
    web_srv *s = ((web_task_fn *)f)->srv;
    int ticks = 0;
    while (!__atomic_load_n(&s->stopping, __ATOMIC_ACQUIRE)) {
        tern_async_sleep(100);
        int64_t now = web_mono_ms();
        __atomic_store_n(&web_now_ms, now, __ATOMIC_RELAXED);
        web_log_flush();
        if (++ticks % 10) continue;
        size_t trimmed = 0;
        tern_alock(&s->lock);
        for (web_conn *c = s->conns; c; c = c->next) {
            int st = __atomic_load_n(&c->state, __ATOMIC_RELAXED);
            int64_t since = __atomic_load_n(&c->since, __ATOMIC_RELAXED);
            if ((st == WEB_IDLE && now - since > s->idle_ms) || ((st == WEB_PARTIAL || st == WEB_BODY) && now - since > s->header_ms))
                shutdown(c->fd, SHUT_RDWR);
            else if (st == WEB_IDLE && now - since >= 1000)
                trimmed += web_trim(c);
        }
        tern_aunlock(&s->lock);
        if (trimmed >= ((size_t)1 << 20)) web_malloc_relief();
    }
}
// web.serve_tls: the same, over TLS with this certificate chain and key (PEM files)
static int64_t web_server_listen(int64_t id, const Str_t *host, int64_t port, tern_fnv *fallback, int line);
static int64_t web_server_listen_tls(int64_t id, const Str_t *host, int64_t port, tern_fnv *fallback,
                                     const Str_t *cert, const Str_t *key, int line) {
#ifdef TERN_STD_TLS
    web_srv_get(id, line)->tls_ctx = tern_tls_server_ctx(cert, key, line);
    return web_server_listen(id, host, port, fallback, line);
#else
    (void)host; (void)port; (void)fallback; (void)cert; (void)key; (void)id;
    tern_panic(line, "web.serve_tls needs `import tls` (TLS is linked only into programs that import it)");
#endif
}
// listen and start serving; returns the port (useful with port 0)
static int64_t web_server_listen(int64_t id, const Str_t *host, int64_t port, tern_fnv *fallback, int line) {
    web_srv *s = web_srv_get(id, line);
    if (s->lfd >= 0) tern_panic(line, "roost: this server is already running");
    __atomic_store_n(&web_now_ms, web_mono_ms(), __ATOMIC_RELAXED);
    rt_fn(fallback);
    s->fallback = fallback;
    s->lfd = (int)tern_net_listen_ex(host, port, false, line);
    s->port = tern_net_port(s->lfd);
    s->accept_task = web_spawn(s, NULL, web_accept_main, false);
    s->sweep_task = web_spawn(s, NULL, web_sweep_main, true);
    return s->port;
}
static void web_node_free(web_node *n, bool self) {
    for (int i = 0; i < n->nkids; i++) web_node_free(n->kids[i], true);
    free(n->kids);
    free(n->tab);
    if (n->param) web_node_free(n->param, true);
    if (n->wild) web_node_free(n->wild, true);
    free(n->rix);
    free(n->seg);
    if (self) free(n);
}
// stop accepting, close every connection, wait for their tasks, and free the server
static void web_server_stop(int64_t id, int line) {
    web_srv *s = web_srv_get(id, line);
    if (__atomic_exchange_n(&s->stopping, 1, __ATOMIC_ACQ_REL)) return;
    if (s->accept_task) { tern_join(s->accept_task, NULL, line); rl_h(s->accept_task); }
    if (s->sweep_task) { tern_join(s->sweep_task, NULL, line); rl_h(s->sweep_task); }
    for (int spins = 0; __atomic_load_n(&s->live, __ATOMIC_ACQUIRE) > 0; spins++) {
        tern_alock(&s->lock);
        for (web_conn *c = s->conns; c; c = c->next) shutdown(c->fd, SHUT_RDWR);
        tern_aunlock(&s->lock);
        tern_async_sleep(spins < 10 ? 1 : 10);
    }
    web_log_flush();
    for (int i = 0; i < s->nroutes; i++) {
        web_route *rt = &s->routes[i];
        rl_fn(rt->h); rl_fn(rt->ws); rl_fn(rt->sse);
        free(rt->pattern);
        for (int k = 0; k < rt->np; k++) free(rt->pn[k]);
    }
    free(s->routes);
    rl_fn(s->fallback);
    web_node_free(&s->root, false);
    tern_alock(&web_srvs_lock);
    web_srvs[s->id] = NULL;
    tern_aunlock(&web_srvs_lock);
    free(s);
}
// Graceful shutdown (SIGINT / SIGTERM while web.serve runs): stop accepting, let the
// requests in progress finish (idle keep-alive connections are closed now, busy ones after
// their response), for up to TERN_WEB_DRAIN_SEC seconds (default 10; a second signal cuts
// it short), then close what's left. web.serve then returns, so main can clean up.
static void web_server_drain(web_srv *s, const char *why, int line) {
    int64_t secs = 10;
    const char *e = getenv("TERN_WEB_DRAIN_SEC");
    if (e) secs = atoll(e);
    fprintf(stderr, "tern: %s: shutting down (finishing %lld connections, up to %llds)\n", why,
            (long long)__atomic_load_n(&s->live, __ATOMIC_ACQUIRE), (long long)secs);
    int64_t sigs = tern_sig_count(0) + tern_sig_count(1);
    __atomic_store_n(&s->draining, 1, __ATOMIC_RELEASE);
    int64_t deadline = web_mono_ms() + secs * 1000;
    while (__atomic_load_n(&s->live, __ATOMIC_ACQUIRE) > 0 && web_mono_ms() < deadline &&
           tern_sig_count(0) + tern_sig_count(1) == sigs) {
        tern_alock(&s->lock);
        for (web_conn *c = s->conns; c; c = c->next)
            if (__atomic_load_n(&c->state, __ATOMIC_RELAXED) == WEB_IDLE) shutdown(c->fd, SHUT_RDWR);
        tern_aunlock(&s->lock);
        tern_async_sleep(20);
    }
    int64_t left = __atomic_load_n(&s->live, __ATOMIC_ACQUIRE);
    if (left) fprintf(stderr, "tern: closing %lld connections that didn't finish\n", (long long)left);
    web_server_stop(s->id, line);
}
// serve until the server is stopped, or until SIGINT / SIGTERM (then drain and return)
static void web_server_wait(int64_t id, int line) {
    web_srv *s = web_srv_get(id, line);
    fprintf(stderr, "tern: serving %s://localhost:%lld on %d threads\n", s->tls_ctx ? "https" : "http", (long long)s->port, tern_nw);
    tern_sig_install();
    int64_t sigs = tern_sig_count(0) + tern_sig_count(1);
    tern_task *t = s->accept_task;
    rt_h(t);
    while (!tern_task_done(t, line)) {
        int64_t now = tern_sig_count(0) + tern_sig_count(1);
        if (now != sigs) {
            rl_h(t);
            web_server_drain(s, tern_sig_count(1) ? "SIGTERM" : "SIGINT", line);
            return;
        }
        tern_async_sleep(50);
    }
    tern_join(t, NULL, line);
    rl_h(t);
}

// s.find(sub) from byte start on (-1: not there); multipart parsing in std/web.tn uses it
static int64_t web_find_from(const Str_t *s, const Str_t *sub, int64_t start) {
    if (start < 0) start = 0;
    if (start > (int64_t)s->len || sub->len > s->len - start) return -1;
    const char *f = sub->len ? (const char *)memmem(s->data + start, s->len - start, sub->data, sub->len) : s->data + start;
    return f ? f - s->data : -1;
}

// ---------------------------------------------------------------- client addresses
static int64_t web_trusted_hops;                 // web.trust_proxies(n)
static void web_trust_proxies(int64_t n) { web_trusted_hops = n < 0 ? 0 : n; }
static Str_t *web_peer(int64_t fd) { return tern_net_peer(fd); }
static Str_t *web_client_ip(int64_t fd, const Str_t *head) {
    if (web_trusted_hops > 0) {
        Str_t *hn = str_from("x-forwarded-for", 15), *xff = web_header_get(head, hn);
        rl_s(hn);
        if (xff->len) {
            // entries "client, proxy1, proxy2": take the one n from the right
            const char *p = xff->data, *e = p + xff->len;
            int64_t count = 1;
            for (const char *q = p; q < e; q++) if (*q == ',') count++;
            int64_t want = count - web_trusted_hops;
            if (want < 0) want = 0;
            int64_t i = 0;
            const char *s = p;
            for (const char *q = p; q <= e; q++) {
                if (q == e || *q == ',') {
                    if (i == want) {
                        while (s < q && *s == ' ') s++;
                        const char *t = q;
                        while (t > s && t[-1] == ' ') t--;
                        Str_t *r = str_from(s, t - s);
                        rl_s(xff);
                        return r;
                    }
                    i++;
                    s = q + 1;
                }
            }
        }
        rl_s(xff);
    }
    Str_t *peer = tern_net_peer(fd);
    // "1.2.3.4:5678" -> "1.2.3.4", "[::1]:5678" -> "::1"
    const char *p = peer->data, *e = p + peer->len;
    Str_t *r;
    if (peer->len && p[0] == '[') {
        const char *rb = (const char *)memchr(p, ']', peer->len);
        r = str_from(p + 1, rb ? rb - p - 1 : 0);
    } else {
        const char *colon = NULL;
        for (const char *q = p; q < e; q++) if (*q == ':') colon = q;
        r = str_from(p, colon ? colon - p : peer->len);
    }
    rl_s(peer);
    return r;
}

// ---------------------------------------------------------------- rate limiting (token buckets)
typedef struct { uint64_t h; double tokens; int64_t last; char key[48]; } web_rl_ent;
typedef struct { double rate, burst; int lock; uint32_t cap, n; web_rl_ent *tab; } web_rl;
static web_rl *web_rls[256];
static int web_rls_n, web_rls_lock;
static int64_t web_rl_new(double rate, double burst) {
    web_rl *l = (web_rl *)calloc(1, sizeof *l);
    if (!l) tern_oom();
    l->rate = rate > 0 ? rate : 1e-9;
    l->burst = burst >= 1 ? burst : 1;
    l->cap = 4096;
    l->tab = (web_rl_ent *)calloc(l->cap, sizeof *l->tab);
    tern_alock(&web_rls_lock);
    int64_t id = web_rls_n < 256 ? web_rls_n++ : -1;
    if (id >= 0) web_rls[id] = l;
    tern_aunlock(&web_rls_lock);
    if (id < 0) tern_panic(0, "web.rate_limit: at most 256 limiters");
    return id;
}
// 0: allowed (a token taken); else the seconds until one is available
static double web_rl_take(int64_t id, const Str_t *key) {
    web_rl *l = web_rls[id];
    uint64_t h = str_hash(key) | 1;
    uint32_t kn = key->len < 47 ? key->len : 47;
    int64_t now = web_now_us();
    tern_alock(&l->lock);
    if (l->n * 4 >= l->cap * 3) {               // mostly full: forget the buckets that have refilled
        web_rl_ent *old = l->tab;
        uint32_t oc = l->cap;
        l->tab = (web_rl_ent *)calloc(oc, sizeof *l->tab);
        l->n = 0;
        for (uint32_t i = 0; i < oc; i++) {
            web_rl_ent *e = &old[i];
            if (!e->h || e->tokens + (double)(now - e->last) / 1e6 * l->rate >= l->burst) continue;
            uint32_t j = (uint32_t)(e->h % oc);
            while (l->tab[j].h) j = (j + 1) % oc;
            l->tab[j] = *e;
            l->n++;
        }
        free(old);
        if (l->n * 2 >= l->cap) {                // still busy: grow
            web_rl_ent *o2 = l->tab;
            l->cap *= 2;
            l->tab = (web_rl_ent *)calloc(l->cap, sizeof *l->tab);
            for (uint32_t i = 0; i < oc; i++) if (o2[i].h) {
                uint32_t j = (uint32_t)(o2[i].h % l->cap);
                while (l->tab[j].h) j = (j + 1) % l->cap;
                l->tab[j] = o2[i];
            }
            free(o2);
        }
    }
    uint32_t j = (uint32_t)(h % l->cap);
    while (l->tab[j].h && !(l->tab[j].h == h && !strncmp(l->tab[j].key, key->data, kn) && l->tab[j].key[kn] == 0))
        j = (j + 1) % l->cap;
    web_rl_ent *e = &l->tab[j];
    if (!e->h) {
        e->h = h; e->tokens = l->burst; e->last = now;
        memcpy(e->key, key->data, kn); e->key[kn] = 0;
        l->n++;
    }
    e->tokens += (double)(now - e->last) / 1e6 * l->rate;
    if (e->tokens > l->burst) e->tokens = l->burst;
    e->last = now;
    double wait = 0;
    if (e->tokens >= 1) e->tokens -= 1;
    else wait = (1 - e->tokens) / l->rate;
    tern_aunlock(&l->lock);
    return wait;
}

// ---------------------------------------------------------------- static files (web.static)
typedef struct { int64_t status; Str_t *ct, *headers, *body; int64_t up; } web_sres;
static const char *web_mime(const char *path) {
    const char *dot = strrchr(path, '.'), *slash = strrchr(path, '/');
    if (!dot || (slash && dot < slash)) return "application/octet-stream";
    static const char *map[][2] = {
        {"html", "text/html; charset=utf-8"}, {"htm", "text/html; charset=utf-8"}, {"css", "text/css; charset=utf-8"},
        {"js", "text/javascript; charset=utf-8"}, {"mjs", "text/javascript; charset=utf-8"}, {"json", "application/json"},
        {"txt", "text/plain; charset=utf-8"}, {"md", "text/markdown; charset=utf-8"}, {"csv", "text/csv; charset=utf-8"},
        {"xml", "application/xml"}, {"svg", "image/svg+xml"}, {"png", "image/png"}, {"jpg", "image/jpeg"},
        {"jpeg", "image/jpeg"}, {"gif", "image/gif"}, {"webp", "image/webp"}, {"avif", "image/avif"}, {"ico", "image/x-icon"},
        {"woff", "font/woff"}, {"woff2", "font/woff2"}, {"ttf", "font/ttf"}, {"otf", "font/otf"}, {"wasm", "application/wasm"},
        {"pdf", "application/pdf"}, {"zip", "application/zip"}, {"gz", "application/gzip"}, {"mp4", "video/mp4"},
        {"webm", "video/webm"}, {"mp3", "audio/mpeg"}, {"wav", "audio/wav"}, {"ogg", "audio/ogg"}, {"map", "application/json"},
    };
    for (size_t i = 0; i < sizeof map / sizeof *map; i++) if (!strcasecmp(dot + 1, map[i][0])) return map[i][1];
    return "application/octet-stream";
}
static web_sres web_sres_status(int64_t status, const char *msg) {
    web_sres r = { status, str_from("text/plain; charset=utf-8", 25), TERN_EMPTY_STR, str_from(msg, (int64_t)strlen(msg)), 0 };
    return r;
}
// the file for rel (a path relative to dir, already URL-decoded) as a response: 200 / 206 /
// 304 / 404 / 416. Refuses "..", and dot files other than .well-known.
static web_sres web_static(const Str_t *dir, const Str_t *rel, const Str_t *head) {
    char path[2048];
    int n;
    if (dir->len) n = snprintf(path, sizeof path, "%.*s", (int)dir->len, dir->data);
    else n = snprintf(path, sizeof path, "%s", rel->len && rel->data[0] == '/' ? "" : ".");   // file_response: as given
    while (n > 1 && path[n - 1] == '/') path[--n] = 0;
    const char *p = rel->data, *e = p + rel->len;
    if (memchr(p, 0, rel->len)) return web_sres_status(404, "not found");
    while (p < e) {
        const char *s = p;
        while (p < e && *p != '/' && *p != '\\') p++;
        size_t len = (size_t)(p - s);
        if (p < e) p++;
        if (len == 0 || (len == 1 && s[0] == '.')) continue;
        if (s[0] == '.' && !(len == 11 && !memcmp(s, ".well-known", 11))) return web_sres_status(404, "not found");
        if (n + 1 + (int)len >= (int)sizeof path) return web_sres_status(404, "not found");
        path[n++] = '/';
        memcpy(path + n, s, len);
        n += (int)len;
        path[n] = 0;
    }
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        if (n + 12 >= (int)sizeof path) return web_sres_status(404, "not found");
        memcpy(path + n, "/index.html", 12);
        n += 11;
    }
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return web_sres_status(404, "not found");
#ifdef __APPLE__
    int64_t mtime = st.st_mtimespec.tv_sec;
#else
    int64_t mtime = st.st_mtim.tv_sec;
#endif
    char etag[64], lm[64], hdrs[512];
    snprintf(etag, sizeof etag, "\"%llx-%llx\"", (long long)st.st_size, (long long)mtime);
    struct tm tm;
    time_t mt = (time_t)mtime;
    gmtime_r(&mt, &tm);
    strftime(lm, sizeof lm, "%a, %d %b %Y %H:%M:%S GMT", &tm);
    Str_t *hn = str_from("if-none-match", 13), *inm = web_header_get(head, hn);
    rl_s(hn);
    bool fresh = inm->len && (memmem(inm->data, inm->len, etag, strlen(etag)) || (inm->len == 1 && inm->data[0] == '*'));
    rl_s(inm);
    if (!fresh) {
        Str_t *hm = str_from("if-modified-since", 17), *ims = web_header_get(head, hm);
        rl_s(hm);
        if (ims->len && ims->len == strlen(lm) && !memcmp(ims->data, lm, ims->len)) fresh = true;
        rl_s(ims);
    }
    int hl = snprintf(hdrs, sizeof hdrs, "ETag: %s\r\nLast-Modified: %s\r\nAccept-Ranges: bytes\r\n", etag, lm);
    if (fresh) {
        web_sres r = { 304, TERN_EMPTY_STR, str_from(hdrs, hl), TERN_EMPTY_STR, 0 };
        return r;
    }
    int64_t size = (int64_t)st.st_size, off = 0, len = size, status = 200;
    Str_t *rn = str_from("range", 5), *range = web_header_get(head, rn);
    rl_s(rn);
    if (range->len > 6 && !memcmp(range->data, "bytes=", 6) && !memchr(range->data, ',', range->len)) {
        char rb[64];
        snprintf(rb, sizeof rb, "%.*s", (int)(range->len - 6 < 63 ? range->len - 6 : 63), range->data + 6);
        char *dash = strchr(rb, '-');
        if (dash) {
            *dash = 0;
            int64_t a = rb[0] ? strtoll(rb, NULL, 10) : -1, b = dash[1] ? strtoll(dash + 1, NULL, 10) : -1;
            if (a < 0 && b > 0) { a = size > b ? size - b : 0; b = size - 1; }       // the last b bytes
            else if (b < 0 || b >= size) b = size - 1;
            if (a < 0 || a >= size || a > b) {
                rl_s(range);
                hl += snprintf(hdrs + hl, sizeof hdrs - hl, "Content-Range: bytes */%lld\r\n", (long long)size);
                web_sres r = { 416, str_from("text/plain; charset=utf-8", 25), str_from(hdrs, hl), str_from("range not satisfiable", 21), 0 };
                return r;
            }
            off = a; len = b - a + 1; status = 206;
            hl += snprintf(hdrs + hl, sizeof hdrs - hl, "Content-Range: bytes %lld-%lld/%lld\r\n", (long long)a, (long long)b, (long long)size);
        }
    }
    rl_s(range);
    const char *mime = web_mime(path);
    web_sres r = { status, str_from(mime, (int64_t)strlen(mime)), str_from(hdrs, hl), TERN_EMPTY_STR, 0 };
    if (len <= 262144) {                             // small: read it into the body
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) { rl_s(r.ct); rl_s(r.headers); return web_sres_status(404, "not found"); }
        Str_t *b = str_new(len);
        ssize_t got = len ? pread(fd, b->data, (size_t)len, off) : 0;
        close(fd);
        if (got != len) { rl_s(b); rl_s(r.ct); rl_s(r.headers); return web_sres_status(500, "can't read the file"); }
        if (len) b->len = (uint32_t)len;
        r.body = b;
    } else {                                         // big: web_respond streams it from the file
        char spec[2100];
        int sl = snprintf(spec, sizeof spec, "%lld %lld %s", (long long)off, (long long)len, path);
        r.body = str_from(spec, sl);
        r.up = 3;
    }
    return r;
}

// ---------------------------------------------------------------- HTTP client
// web.fetch: HTTP/1.1, over TLS for https:// (programs that import tls). Idle keep-alive
// connections are pooled per scheme, host and port, and reused by any task; a task takes one
// its worker's poller already watches if there is one (the most recently used first), so
// the reply wakes it without a hand-off from another thread (see tern_poll_register).
typedef struct { int64_t status; Str_t *ct, *headers, *body; } web_cres;
#define WEB_POOL_BUCKETS 64
#define WEB_POOL_PER_HOST 64
typedef struct web_pool { char key[256]; int nfd; int fds[WEB_POOL_PER_HOST]; struct web_pool *next; } web_pool;
static web_pool *web_pools[WEB_POOL_BUCKETS];
static int web_pool_lock;
static int web_pool_take(const char *key) {
    uint32_t b = web_hash(key, strlen(key)) % WEB_POOL_BUCKETS;
    int fd = -1;
    tern_alock(&web_pool_lock);
    for (web_pool *p = web_pools[b]; p; p = p->next)
        if (!strcmp(p->key, key)) {
            if (p->nfd) {
                int k = p->nfd - 1, me = tern_w ? tern_w->id + 1 : 0;
                for (int i = k; me && i >= 0; i--)
                    if (__atomic_load_n(&tern_fdst(p->fds[i])->regw, __ATOMIC_RELAXED) == me) { k = i; break; }
                fd = p->fds[k];
                memmove(&p->fds[k], &p->fds[k + 1], sizeof(int) * (size_t)(p->nfd - 1 - k));
                p->nfd--;
            }
            break;
        }
    tern_aunlock(&web_pool_lock);
    return fd;
}
static void web_pool_put(const char *key, int fd) {
    uint32_t b = web_hash(key, strlen(key)) % WEB_POOL_BUCKETS;
    tern_alock(&web_pool_lock);
    web_pool *p = web_pools[b];
    while (p && strcmp(p->key, key)) p = p->next;
    if (!p) {
        p = (web_pool *)calloc(1, sizeof *p);
        snprintf(p->key, sizeof p->key, "%s", key);
        p->next = web_pools[b];
        web_pools[b] = p;
    }
    if (p->nfd < WEB_POOL_PER_HOST) { p->fds[p->nfd++] = fd; fd = -1; }
    tern_aunlock(&web_pool_lock);
    if (fd >= 0) tern_net_close(fd);
}
static web_cres web_cerr(const char *fmt, const char *arg) {
    char m[300];
    snprintf(m, sizeof m, fmt, arg);
    web_cres r = { 0, TERN_EMPTY_STR, TERN_EMPTY_STR, str_from(m, (int64_t)strlen(m)) };
    return r;
}
// read until `need` more bytes are buffered (or the deadline); -1 timeout, 0 eof, 1 ok
static int web_cfill(int fd, char **buf, size_t *len, size_t *cap, size_t need, int64_t deadline) {
    while (*len < need) {
        if (*cap < need + 1 || *cap - *len < 4096) {
            size_t nc = *cap ? *cap * 2 : 16384;
            while (nc < need + 4096) nc *= 2;
            char *nb = (char *)realloc(*buf, nc);
            if (!nb) tern_oom();
            *buf = nb; *cap = nc;
        }
        ssize_t r = tern_sock_read(fd, *buf + *len, *cap - *len);
        if (r > 0) { *len += (size_t)r; continue; }
        if (r == 0) return 0;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            int64_t left = deadline - web_mono_ms();
            if (left <= 0 || !tern_fd_wait(fd, false, left) || tern_fd_closing(tern_fdst(fd))) return -1;
            continue;
        }
        if (errno == EINTR) continue;
        return 0;
    }
    return 1;
}
static web_cres web_fetch(const Str_t *method, const Str_t *url, const Str_t *hdrs, const Str_t *body, int64_t timeout_ms) {
    if (TERN_UNLIKELY(!__atomic_load_n(&tern_async_on, __ATOMIC_ACQUIRE))) tern_async_start();
    if (timeout_ms <= 0) timeout_ms = 30000;
    int64_t deadline = web_mono_ms() + timeout_ms;
    const char *u = url->data, *ue = u + url->len;
    bool tls = url->len >= 8 && web_ieqn(u, "https://", 8);
#ifndef TERN_STD_TLS
    if (tls) return web_cerr("https:// needs `import tls` (TLS is linked only into programs that import it)%s", "");
#endif
    if (!tls && (url->len < 7 || !web_ieqn(u, "http://", 7))) return web_cerr("not an http:// or https:// url%s", "");
    const char *hs = u + (tls ? 8 : 7), *pe = hs;
    while (pe < ue && *pe != '/' && *pe != '?' && *pe != '#') pe++;
    const char *colon = NULL;
    for (const char *q = hs; q < pe; q++) if (*q == ':') colon = q;
    if (pe - hs > 200 || pe == hs) return web_cerr("bad host in url%s", "");
    char host[256], key[300];
    size_t hl = (size_t)((colon ? colon : pe) - hs);
    memcpy(host, hs, hl);
    host[hl] = 0;
    int64_t port = tls ? 443 : 80;
    if (colon) { port = 0; for (const char *q = colon + 1; q < pe; q++) port = port * 10 + (*q - '0'); }
    snprintf(key, sizeof key, "%s%s:%lld", tls ? "tls:" : "", host, (long long)port);
    const char *path = pe < ue ? pe : "/";
    size_t pathn = pe < ue ? (size_t)(ue - pe) : 1;
    for (size_t i = 0; i < pathn; i++) if (path[i] == '#') { pathn = i; break; }
    // the request
    Str_t *req = TERN_EMPTY_STR;
    str_append(&req, method);
    str_append_raw(&req, " ", 1);
    if (path[0] == '?') str_append_raw(&req, "/", 1);
    str_append_raw(&req, path, (int64_t)pathn);
    str_append_raw(&req, " HTTP/1.1\r\nHost: ", 17);
    str_append_raw(&req, hs, pe - hs);
    str_append_raw(&req, "\r\n", 2);
    if (hdrs->len) {
        str_append(&req, hdrs);
        if (hdrs->data[hdrs->len - 1] != '\n') str_append_raw(&req, "\r\n", 2);
    }
    bool is_head = method->len == 4 && memcmp(method->data, "HEAD", 4) == 0;
    if (body->len || !(method->len == 3 && memcmp(method->data, "GET", 3) == 0) && !is_head) {
        str_append_raw(&req, "Content-Length: ", 16);
        str_append_int(&req, body->len);
        str_append_raw(&req, "\r\n", 2);
    }
    str_append_raw(&req, "\r\n", 2);
    web_cres res = { 0, TERN_EMPTY_STR, TERN_EMPTY_STR, TERN_EMPTY_STR };
    char *buf = NULL;
    size_t len = 0, cap = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        int fd = attempt == 0 ? web_pool_take(key) : -1;
        bool reused = fd >= 0;
        if (fd < 0) {
            Str_t *h = str_from(host, (int64_t)hl);
            fd = (int)tern_net_connect(h, port);
#ifdef TERN_STD_TLS
            if (fd >= 0 && tls && !tern_tls_client(fd, h, true, deadline - web_mono_ms())) {
                tern_net_close(fd);
                fd = -1;
            }
#endif
            rl_s(h);
            if (fd < 0) { rl_s(req); free(buf); return web_cerr("%s", tern_net_err); }
        }
        struct iovec v[2] = { { req->data, req->len }, { (void *)body->data, body->len } };
        if (!web_writev_all(fd, v, body->len ? 2 : 1, timeout_ms)) {
            tern_net_close(fd);
            if (reused) continue;
            rl_s(req); free(buf);
            return web_cerr("write failed%s", "");
        }
        len = 0;
        // the head
        const char *end = NULL;
        int st = 1;
        for (;;) {
            if (len) end = (const char *)memmem(buf, len, "\r\n\r\n", 4);
            if (end) break;
            if (len > 65536) { st = -2; break; }
            st = web_cfill(fd, &buf, &len, &cap, len + 1, deadline);
            if (st <= 0) break;
        }
        if (!end) {
            tern_net_close(fd);
            if (st == 0 && len == 0 && reused) continue;      // a pooled connection the server had closed
            rl_s(req); free(buf);
            return web_cerr(st < 0 ? "timed out waiting for the response%s" : "connection closed before a response%s", "");
        }
        size_t head = (size_t)(end - buf) + 4;
        if (len < 12 || memcmp(buf, "HTTP/1.", 7) != 0) { tern_net_close(fd); rl_s(req); free(buf); return web_cerr("not an HTTP response%s", ""); }
        int64_t status = (buf[9] - '0') * 100 + (buf[10] - '0') * 10 + (buf[11] - '0');
        bool keep = buf[7] == '1';
        const char *hp = (const char *)memchr(buf, '\n', head) + 1;
        size_t clen = 0;
        bool has_clen = false, chunked = false;
        Str_t *ct = TERN_EMPTY_STR, *hd = TERN_EMPTY_STR;
        for (const char *p = hp; p < end;) {
            const char *e = (const char *)memchr(p, '\r', (size_t)(end + 1 - p));
            size_t ln = (size_t)(e - p);
            const char *cl = (const char *)memchr(p, ':', ln);
            if (cl) {
                const char *v = cl + 1;
                while (v < e && *v == ' ') v++;
                size_t kn = (size_t)(cl - p), vn = (size_t)(e - v);
                if (web_ieq(p, kn, "content-length")) { clen = (size_t)strtoull(v, NULL, 10); has_clen = true; }
                else if (web_ieq(p, kn, "transfer-encoding") && vn >= 7 && web_ieqn(e - 7, "chunked", 7)) chunked = true;
                else if (web_ieq(p, kn, "connection")) { if (web_ieq(v, vn, "close")) keep = false; else if (web_ieq(v, vn, "keep-alive")) keep = true; }
                if (web_ieq(p, kn, "content-type")) { rl_s(ct); ct = str_from(v, (int64_t)vn); }
                else str_append_raw(&hd, p, (int64_t)ln + 2);
            }
            p = e + 2;
        }
        Str_t *b = TERN_EMPTY_STR;
        bool ok = true;
        size_t consumed = head;
        if (is_head || status == 204 || status == 304 || status < 200) {
            consumed = head;
        } else if (chunked) {
            for (;;) {
                size_t used = 0;
                int dst = web_dechunk(buf + head, len - head, (size_t)1 << 31, &b, &used);
                if (dst == 1) { consumed = head + used; break; }
                if (dst < 0) { ok = false; break; }
                int fst = web_cfill(fd, &buf, &len, &cap, len + 1, deadline);
                if (fst <= 0) { ok = false; break; }
            }
        } else if (has_clen) {
            if (web_cfill(fd, &buf, &len, &cap, head + clen, deadline) <= 0) ok = false;
            else { b = str_from(buf + head, (int64_t)clen); consumed = head + clen; }
        } else {
            keep = false;                           // the body runs until the connection closes
            for (;;) {
                int fst = web_cfill(fd, &buf, &len, &cap, len + 1, deadline);
                if (fst < 0) { ok = false; break; }
                if (fst == 0) break;
            }
            if (ok) { b = str_from(buf + head, (int64_t)(len - head)); consumed = len; }
        }
        if (!ok) {
            tern_net_close(fd);
            rl_s(ct); rl_s(hd); rl_s(b); rl_s(req); free(buf);
            return web_cerr("the response ended early or timed out%s", "");
        }
        if (keep && len == consumed) {
            web_pool_put(key, fd);
        } else {
            tern_net_close(fd);
        }
        res.status = status; res.ct = ct; res.headers = hd; res.body = b;
        break;
    }
    rl_s(req);
    free(buf);
    if (res.status == 0 && res.body->len == 0) return web_cerr("connection failed%s", "");
    return res;
}

// ---- WebSocket client: connect and handshake; (fd, gen), fd -1 on failure (see web.error)
static int64_t web_ws_connect(const Str_t *url, const Str_t *hdrs, int64_t *gen) {
    if (TERN_UNLIKELY(!__atomic_load_n(&tern_async_on, __ATOMIC_ACQUIRE))) tern_async_start();
    *gen = 0;
    const char *u = url->data, *ue = u + url->len;
    if (!(url->len > 5 && web_ieqn(u, "ws://", 5))) { snprintf(web_err, sizeof web_err, "not a ws:// url"); return -1; }
    const char *hs = u + 5, *pe = hs;
    while (pe < ue && *pe != '/') pe++;
    const char *colon = NULL;
    for (const char *q = hs; q < pe; q++) if (*q == ':') colon = q;
    char host[256];
    size_t hl = (size_t)((colon ? colon : pe) - hs);
    if (hl == 0 || hl > 200) { snprintf(web_err, sizeof web_err, "bad host in url"); return -1; }
    memcpy(host, hs, hl);
    host[hl] = 0;
    int64_t port = 80;
    if (colon) { port = 0; for (const char *q = colon + 1; q < pe; q++) port = port * 10 + (*q - '0'); }
    Str_t *h = str_from(host, (int64_t)hl);
    int fd = (int)tern_net_connect(h, port);
    rl_s(h);
    if (fd < 0) { snprintf(web_err, sizeof web_err, "%s", tern_net_err); return -1; }
    uint8_t kb[16];
    for (int i = 0; i < 16; i++) kb[i] = (uint8_t)web_rand();
    char key[25];
    web_b64(kb, 16, key);
    key[24] = 0;
    Str_t *req = TERN_EMPTY_STR;
    str_append_raw(&req, "GET ", 4);
    if (pe < ue) str_append_raw(&req, pe, ue - pe); else str_append_raw(&req, "/", 1);
    str_append_raw(&req, " HTTP/1.1\r\nHost: ", 17);
    str_append_raw(&req, hs, pe - hs);
    str_append_raw(&req, "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: ", 88);
    str_append_raw(&req, key, 24);
    str_append_raw(&req, "\r\n", 2);
    if (hdrs->len) { str_append(&req, hdrs); if (hdrs->data[hdrs->len - 1] != '\n') str_append_raw(&req, "\r\n", 2); }
    str_append_raw(&req, "\r\n", 2);
    bool ok = web_write_all(fd, req->data, req->len, 30000);
    rl_s(req);
    char *buf = NULL;
    size_t len = 0, cap = 0;
    const char *end = NULL;
    int64_t deadline = web_mono_ms() + 30000;
    while (ok && !end) {
        if (web_cfill(fd, &buf, &len, &cap, len + 1, deadline) <= 0 || len > 65536) { ok = false; break; }
        end = (const char *)memmem(buf, len, "\r\n\r\n", 4);
    }
    if (!ok || len < 12 || memcmp(buf + 9, "101", 3) != 0) {
        snprintf(web_err, sizeof web_err, "websocket handshake failed%s%.*s", len >= 12 ? ": HTTP " : "", len >= 12 ? 3 : 0, buf ? buf + 9 : "");
        free(buf);
        tern_net_close(fd);
        return -1;
    }
    char want[29];
    web_ws_accept_raw(key, 24, want);
    Str_t *hv = str_from(buf, (int64_t)(end + 2 - buf));
    Str_t *nm = str_literal("sec-websocket-accept", 20);
    Str_t *got = web_header_get(hv, nm);
    bool good = got->len == 28 && memcmp(got->data, want, 28) == 0;
    rl_s(got); rl_s(hv);
    if (!good) { snprintf(web_err, sizeof web_err, "websocket handshake: bad Sec-WebSocket-Accept"); free(buf); tern_net_close(fd); return -1; }
    size_t head = (size_t)(end - buf) + 4;
    *gen = web_session_begin(fd, WEB_K_WS_CLIENT, buf + head, len - head);
    free(buf);
    return fd;
}
// a client socket's end: send close (if not yet), then close the connection
static void web_ws_disconnect(int64_t fd, int64_t gen) {
    web_fdx *x = web_sock(fd, gen);
    if (!x || x->kind != WEB_K_WS_CLIENT) return;
    tern_amutex_lock(&x->wmu);
    if (!x->sent_close) { char b[2] = { 0x03, (char)0xE8 }; web_ws_frame((int)fd, x, 8, b, 2); x->sent_close = true; }
    tern_amutex_unlock(&x->wmu);
    web_session_end((int)fd);
    tern_net_close(fd);
}
static Str_t *web_error(void) { return str_from(web_err, (int64_t)strlen(web_err)); }
static void web_ws_close_any(int64_t fd, int64_t gen) {
    web_fdx *x = web_sock(fd, gen);
    if (!x) return;
    if (x->kind == WEB_K_WS_CLIENT) web_ws_disconnect(fd, gen);
    else web_ws_close(fd, gen, 1000, TERN_EMPTY_STR);
}
