// Tern runtime: includes, macros, and forward declarations.
// Tern runtime: reference counting + copy-on-write storage, and a work-stealing
// scheduler for `scope { spawn ... }`. Included verbatim into generated C.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE          // memmem, M_PI on glibc
#endif
// Build modes (defined by the compiler before this file):
//   TERN_PORTABLE     heap found through thread-local storage, region placed anywhere:
//                     Tern code can run on any thread (libraries, iOS, Android, wasm)
//   TERN_NO_THREADS   one thread: `parallel` tasks run one after another (wasm)
//   TERN_NO_SJLJ      no setjmp/longjmp: a runtime error always ends the program (wasm)
//   TERN_WITH_HTTP    the web server (only when the program calls http.serve)
#if defined(__wasm__)
#ifndef TERN_PORTABLE
#define TERN_PORTABLE 1
#endif
#if !defined(TERN_NO_THREADS) && !defined(__wasm_atomics__)
#define TERN_NO_THREADS 1    // plain wasm32-wasip1; wasm32-wasip1-threads (shared memory) has threads
#endif
#if !defined(TERN_NO_SJLJ) && !defined(TERN_WASM_SJLJ)
#define TERN_NO_SJLJ 1       // wasm libraries (TERN_WASM_SJLJ) unwind with wasm exceptions instead
#endif
#endif
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#ifndef TERN_NO_SJLJ
#include <setjmp.h>
#endif
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#ifdef TERN_WITH_SQLITE
#include <sqlite3.h>
#endif
#ifndef __wasm__
#include <sys/mman.h>
#endif
#include <fcntl.h>
#include <errno.h>
#ifdef TERN_WITH_HTTP
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#ifdef __APPLE__
#include <sys/event.h>
#else
#include <sys/epoll.h>
#endif
#endif

#if defined(__aarch64__)
#define TERN_RELAX() __asm__ volatile("yield")
#elif defined(__x86_64__)
#define TERN_RELAX() __builtin_ia32_pause()
#else
#define TERN_RELAX() ((void)0)
#endif
// Loops that read or write single bits of a [bool] (the compiler marks them): wasm SIMD would
// vectorize them into slow vector bit extraction (the sieve's count ran 29% slower),
// so on wasm they stay scalar. Other targets vectorize them well.
#if defined(__wasm__)
#define TERN_BITLOOP _Pragma("clang loop vectorize(disable)")
#else
#define TERN_BITLOOP
#endif

#define TERN_LIKELY(x) __builtin_expect(!!(x), 1)
#define TERN_UNLIKELY(x) __builtin_expect(!!(x), 0)
static inline int64_t tern_ctz64(int64_t x) { return x ? __builtin_ctzll((uint64_t)x) : 64; }   // bitset._tz

// Substring search in linear time. Apple's memmem compares the needle at every position,
// so a long needle that almost matches everywhere ("aaa...ab" in "aaaa...") takes
// O(n*m): 5.7 s for a 64KB needle in 4MB. glibc, musl, and wasi-libc use Two-Way already.
// Here needles of 256 bytes or more take Two-Way (Crochemore-Perrin: O(n + m) time, O(1)
// space). Apple's is also slow for short needles of 2+ bytes (~2 bytes/ns: "namespace" in
// 4KB of code took 6.7 us), so those find their rarest byte with memchr and compare there
// (0.25 us; worst case O(n*m) with m < 256, as Apple's); one byte is memchr.
// On arm64, x86-64 and wasm with SIMD (any OS: musl's and glibc's short-needle searches run
// 1-4 GB/s too), short needles test their two rarest bytes at their offsets 64 positions a
// round with vector compares, and compare the needle only where both are there: in 110 MB
// of JSON log lines, "declined" 2.1 -> 11 GB/s, "timeout" 3.6 -> 19, "user_8812" 14 -> 51
// (Rust's memchr crate does the same, as "packed pair"). TERN_MEMMEM_PAIR also turns on
// the other 16-byte vector paths (split, counting a byte).
#if defined(__aarch64__) || defined(__x86_64__) || defined(__wasm_simd128__)
#define TERN_MEMMEM_PAIR 1
#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__x86_64__)
#include <emmintrin.h>
#else
#include <wasm_simd128.h>
#endif
#endif
#if defined(__APPLE__) || defined(TERN_MEMMEM_PAIR)
// how common a byte is in text and code (higher: more), to pick a rare one to memchr for: a
// table (a chain of tests here was 15% of a flag parse, run for every needle byte of every find)
static const uint8_t tern_byte_ranks[256] = {
    [0 ... 127] = 100, [128 ... 255] = 50,
    ['0' ... '9'] = 140, ['A' ... 'Z'] = 150,
    ['(' ... ')'] = 190, ['.'] = 190, [','] = 190, [';'] = 190, ['='] = 190, ['"'] = 190, ['\''] = 190,
    ['\n'] = 225, ['\t'] = 225, ['a' ... 'z'] = 200,
    ['s'] = 230, ['r'] = 230, ['h'] = 230, ['l'] = 230, ['d'] = 230,
    ['t'] = 240, ['a'] = 240, ['o'] = 240, ['i'] = 240, ['n'] = 240,
    ['e'] = 250, [' '] = 255,
};
static inline uint8_t tern_byte_rank(uint8_t c) { return tern_byte_ranks[c]; }
#ifdef TERN_MEMMEM_PAIR
// (2 <= mn <= hn) candidates where both bytes match, 16 positions as 16 bits (or nibbles)
#if defined(__aarch64__)
typedef uint8x16_t tern_v16;
#define TERN_V16_SPLAT(b) vdupq_n_u8(b)
#define TERN_V16_HITS(p1, p2, v1, v2) vandq_u8(vceqq_u8(vld1q_u8(p1), v1), vceqq_u8(vld1q_u8(p2), v2))
#define TERN_V16_ANY(m) (vmaxvq_u8(m) != 0)
#define TERN_V16_OR(a, b) vorrq_u8(a, b)
#define TERN_V16_BITS(m) vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(m), 4)), 0)
#define TERN_V16_SHIFT 2                // a nibble per position
#define TERN_V16_EQ(p, v) vceqq_u8(vld1q_u8((const uint8_t *)(p)), v)
#define TERN_V16_ONE 0x8888888888888888ull     // one bit of each position's nibble
#elif defined(__x86_64__)
typedef __m128i tern_v16;
#define TERN_V16_SPLAT(b) _mm_set1_epi8((char)(b))
#define TERN_V16_HITS(p1, p2, v1, v2) _mm_and_si128(_mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(p1)), v1), \
    _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(p2)), v2))
#define TERN_V16_ANY(m) (_mm_movemask_epi8(m) != 0)
#define TERN_V16_OR(a, b) _mm_or_si128(a, b)
#define TERN_V16_BITS(m) ((uint64_t)(unsigned)_mm_movemask_epi8(m))
#define TERN_V16_SHIFT 0                // a bit per position
#define TERN_V16_EQ(p, v) _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(p)), v)
#define TERN_V16_ONE 0xFFFFull
#else
typedef v128_t tern_v16;                // wasm SIMD128
#define TERN_V16_SPLAT(b) wasm_i8x16_splat((int8_t)(b))
#define TERN_V16_HITS(p1, p2, v1, v2) wasm_v128_and(wasm_i8x16_eq(wasm_v128_load(p1), v1), wasm_i8x16_eq(wasm_v128_load(p2), v2))
#define TERN_V16_ANY(m) wasm_v128_any_true(m)
#define TERN_V16_OR(a, b) wasm_v128_or(a, b)
#define TERN_V16_BITS(m) ((uint64_t)wasm_i8x16_bitmask(m))
#define TERN_V16_SHIFT 0                // a bit per position
#define TERN_V16_EQ(p, v) wasm_i8x16_eq(wasm_v128_load((const void *)(p)), v)
#define TERN_V16_ONE 0xFFFFull
#endif
static inline const uint8_t *tern_pair_check(uint64_t bits, const uint8_t *at, const uint8_t *x, size_t mn) {
    while (bits) {
        int k = __builtin_ctzll(bits) >> TERN_V16_SHIFT;
        if (memcmp(at + k, x, mn) == 0) return at + k;
        bits &= ~((uint64_t)((1 << (1 << TERN_V16_SHIFT)) - 1) << (k << TERN_V16_SHIFT));
    }
    return NULL;
}
// the candidates in the 64 positions at y (both rare bytes there), checked: out of line,
// so the search loop keeps nothing but its pointers and two vectors in registers (inlined
// into a big function, it reloaded both from the stack every 64 bytes)
__attribute__((noinline)) static const uint8_t *tern_pair_block(const uint8_t *y, size_t i1, size_t i2, uint8_t b1, uint8_t b2, const uint8_t *x, size_t mn) {
    tern_v16 v1 = TERN_V16_SPLAT(b1), v2 = TERN_V16_SPLAT(b2);
    const uint8_t *hit;
    for (int k = 0; k < 64; k += 16)
        if ((hit = tern_pair_check(TERN_V16_BITS(TERN_V16_HITS(y + k + i1, y + k + i2, v1, v2)), y + k, x, mn))) return hit;
    return NULL;
}
static void *tern_memmem_short(const uint8_t *y, size_t hn, const uint8_t *x, size_t mn) {
    size_t lim = mn < 32 ? mn : 32, i1 = 0;
    for (size_t k = 1; k < lim; k++) if (tern_byte_rank(x[k]) < tern_byte_rank(x[i1])) i1 = k;
    size_t i2 = i1 == 0 ? 1 : 0;
    for (size_t k = 0; k < lim; k++) if (k != i1 && tern_byte_rank(x[k]) < tern_byte_rank(x[i2])) i2 = k;
    uint8_t b1 = x[i1], b2 = x[i2];
    size_t last = hn - mn, s = 0;          // starts 0..last; a load at s + i reads to s + i + 15
    tern_v16 v1 = TERN_V16_SPLAT(b1), v2 = TERN_V16_SPLAT(b2);
    const uint8_t *hit;
    while (s + 64 <= last + 1) {
        const uint8_t *p1 = y + s + i1, *p2 = y + s + i2;
        tern_v16 m0 = TERN_V16_HITS(p1, p2, v1, v2), m1 = TERN_V16_HITS(p1 + 16, p2 + 16, v1, v2);
        tern_v16 m2 = TERN_V16_HITS(p1 + 32, p2 + 32, v1, v2), m3 = TERN_V16_HITS(p1 + 48, p2 + 48, v1, v2);
        if (TERN_V16_ANY(TERN_V16_OR(TERN_V16_OR(m0, m1), TERN_V16_OR(m2, m3))) &&
            (hit = tern_pair_block(y + s, i1, i2, b1, b2, x, mn))) return (void *)hit;
        s += 64;
    }
    while (s + 16 <= last + 1) {
        if ((hit = tern_pair_check(TERN_V16_BITS(TERN_V16_HITS(y + s + i1, y + s + i2, v1, v2)), y + s, x, mn))) return (void *)hit;
        s += 16;
    }
    for (; s <= last; s++)
        if (y[s + i1] == b1 && y[s + i2] == b2 && memcmp(y + s, x, mn) == 0) return (void *)(y + s);
    return NULL;
}
#else
static void *tern_memmem_short(const uint8_t *y, size_t hn, const uint8_t *x, size_t mn) {
    size_t r = 0, lim = mn < 16 ? mn : 16;
    for (size_t k = 1; k < lim; k++) if (tern_byte_rank(x[k]) < tern_byte_rank(x[r])) r = k;
    const uint8_t *p = y + r, *end = y + hn - (mn - r) + 1;   // where x[r] can be
    while (p < end) {
        const uint8_t *q = (const uint8_t *)memchr(p, x[r], (size_t)(end - p));
        if (!q) return NULL;
        if (memcmp(q - r, x, mn) == 0) return (void *)(q - r);
        p = q + 1;
    }
    return NULL;
}
#endif
// the maximal suffix of x[0..m) under byte order (rev: the reversed order), and its period
static int64_t tern_maxsuf(const uint8_t *x, int64_t m, int64_t *per, bool rev) {
    int64_t ms = -1, j = 0, k = 1, p = 1;
    while (j + k < m) {
        uint8_t a = x[j + k], b = x[ms + k];
        if (a == b) {
            if (k != p) k++;
            else { j += p; k = 1; }
        } else if ((a < b) != rev) { j += k; k = 1; p = j - ms; }
        else { ms = j; j = ms + 1; k = p = 1; }
    }
    *per = p;
    return ms;
}
static void *tern_memmem(const void *hay, size_t hn, const void *needle, size_t mn) {
    if (mn == 0) return (void *)hay;
    if (hn < mn) return NULL;
    if (mn == 1) return memchr(hay, *(const uint8_t *)needle, hn);
    if (mn < 256) return tern_memmem_short((const uint8_t *)hay, hn, (const uint8_t *)needle, mn);
    const uint8_t *y = (const uint8_t *)hay, *x = (const uint8_t *)needle;
    int64_t n = (int64_t)hn, m = (int64_t)mn, p, q;
    int64_t i = tern_maxsuf(x, m, &p, false), j = tern_maxsuf(x, m, &q, true);
    int64_t ell = i > j ? i : j, per = i > j ? p : q, pos = 0;
    // pos jumps ahead to where x[ell + 1] lines up when that's the first byte compared
    #define TERN_TW_SKIP() do { const uint8_t *f = memchr(y + pos + ell + 1, x[ell + 1], (size_t)(n - pos - ell - 1)); \
        if (!f) return NULL; pos = f - y - ell - 1; } while (0)
    if (memcmp(x, x + per, (size_t)(ell + 1)) == 0) {   // x is periodic: remember what matched
        int64_t mem = -1;
        while (pos <= n - m) {
            if (mem < 0) { TERN_TW_SKIP(); if (pos > n - m) break; }
            i = (ell > mem ? ell : mem) + 1;
            while (i < m && x[i] == y[pos + i]) i++;
            if (i < m) { pos += i - ell; mem = -1; continue; }
            i = ell;
            while (i > mem && x[i] == y[pos + i]) i--;
            if (i <= mem) return (void *)(y + pos);
            pos += per;
            mem = m - per - 1;
        }
    } else {
        per = (ell + 1 > m - ell - 1 ? ell + 1 : m - ell - 1) + 1;
        while (pos <= n - m) {
            TERN_TW_SKIP();
            if (pos > n - m) break;
            i = ell + 1;
            while (i < m && x[i] == y[pos + i]) i++;
            if (i < m) { pos += i - ell; continue; }
            i = ell;
            while (i >= 0 && x[i] == y[pos + i]) i--;
            if (i < 0) return (void *)(y + pos);
            pos += per;
        }
    }
    #undef TERN_TW_SKIP
    return NULL;
}
#define memmem(h, n, x, m) tern_memmem(h, n, x, m)
#endif

#ifdef TERN_NO_SJLJ
typedef struct { int unused; } tern_jmp_buf;
#define tern_setjmp(jb) 0
#else
typedef jmp_buf tern_jmp_buf;
#define tern_setjmp(jb) _setjmp(jb)
#endif
// Thread-locals. Native builds keep them in a block at the bottom of the thread's stack
// slot (next to its heap), found by masking the frame address, not in thread-local
// storage. That's cheaper (on macOS every TLS access is a call), and it's what lets a
// waiting task move to another worker thread (see tern_migrate in async.h): the compiler
// may keep a thread-local's address in a register across a call, and an address in the
// slot gets rebased with the task's frames, while a TLS address would still name the old
// thread's variable. Portable builds (and wasm) use ordinary TLS; their tasks never move.
// TERN_TLS(decl) declares one (a no-op in native builds, where a macro below names it).
#define TERN_STACK ((size_t)64 << 20)
#if defined(TERN_PORTABLE) || defined(__wasm__)
#define TERN_TLS(...) static __thread __VA_ARGS__
#else
#define TERN_SLOT_TLS 1
#define TERN_TLS(...)
struct tern_aw; struct tern_tl; struct tern_db_conn;
struct tern_tb {
    struct tern_aw *w;                  // tern_w (async.h)
    tern_jmp_buf *catch_;               // tern_catch
    int scope_depth;                    // tern_scope_depth (async.h)
    int wid; uint32_t rng;              // tern_wid, tern_rng (sched.h)
    bool in_request, db_want_rest;      // db.h
    uint32_t sel_rot, uuid_seq;         // channel select's rotation (async.h); uuid7 (crypto.h)
    uint64_t uuid_last_ms;
    const char *db_rest;
    struct tern_db_conn *db_local, *db_cur;
    char *net_rbuf;                     // net.h
    void *ld_comp, *ld_decomp;          // compress.h: this thread's libdeflate (de)compressor
    int ld_level;                       //   and the level ld_comp was made for
    struct tern_tl *tl_thread;          // task-locals outside tasks (locals.h)
    const char *panic_fn;               // panic.h
    uint64_t rs[4];                     // random.h
    char panic_msg[256], panic_trace[256], trace_for[256];
    char time_err[200], os_err[300], net_err[160], redis_err[300], html_err[256], crypto_err[160], compress_err[160];
    char fs_err[300], pg_err[512], web_err[200];     // std.h, pg.h, web.h
    uint64_t web_rng; int64_t web_date_sec; char web_date_buf[40];
    int64_t db_script_changed;          // db.h
    char re_err[200];                   // re.h: its error, match scratch, and caches (pointers)
    _Alignas(8) unsigned char re_sc[128];
    int64_t *re_slots; int re_nslots, re_ntl;
    uint64_t *re_bt_seen; size_t re_bt_capseen;
    int64_t *re_bt_jobs; size_t re_bt_capjobs;
    void **re_tl;
    int *re_dstack; int re_capdstack;
    uint32_t *re_dseen; uint32_t re_dstamp; int re_capdseen;
    int *re_dnext; int re_capdnext;
};
#define TERN_TB_AT ((size_t)8 << 10)     // (the heap is below it, the unwinding flag at 12KB)
#define TERN_TB() ((struct tern_tb *)(((uintptr_t)__builtin_frame_address(0) & ~(uintptr_t)(TERN_STACK - 1)) + TERN_TB_AT))
#define tern_tb_of(slot) ((struct tern_tb *)((char *)(slot) + TERN_TB_AT))
_Static_assert(sizeof(struct tern_tb) <= ((size_t)4 << 10), "thread block must fit below the unwinding flag");
#define tern_catch (TERN_TB()->catch_)
#define tern_panic_msg (TERN_TB()->panic_msg)
#define tern_w (TERN_TB()->w)
#define tern_scope_depth (TERN_TB()->scope_depth)
#define tern_wid (TERN_TB()->wid)
#define tern_rng (TERN_TB()->rng)
#define tern_sel_rot (TERN_TB()->sel_rot)
#define tern_uuid_seq (TERN_TB()->uuid_seq)
#define tern_uuid_last_ms (TERN_TB()->uuid_last_ms)
#define tern_in_request (TERN_TB()->in_request)
#define tern_db_want_rest (TERN_TB()->db_want_rest)
#define tern_db_rest (TERN_TB()->db_rest)
#define tern_db_local_ (TERN_TB()->db_local)
#define tern_db_cur (TERN_TB()->db_cur)
#define tern_net_rbuf (TERN_TB()->net_rbuf)
#define tern_tl_thread (TERN_TB()->tl_thread)
#define tern_panic_fn (TERN_TB()->panic_fn)
#define tern_rs (TERN_TB()->rs)
#define tern_panic_trace (TERN_TB()->panic_trace)
#define tern_trace_for (TERN_TB()->trace_for)
#define tern_time_err (TERN_TB()->time_err)
#define tern_os_err (TERN_TB()->os_err)
#define tern_net_err (TERN_TB()->net_err)
#define tern_redis_err (TERN_TB()->redis_err)
#define tern_html_err (TERN_TB()->html_err)
#define tern_crypto_err (TERN_TB()->crypto_err)
#define tern_compress_err (TERN_TB()->compress_err)
#define tern_ld_comp (TERN_TB()->ld_comp)
#define tern_ld_decomp (TERN_TB()->ld_decomp)
#define tern_ld_level (TERN_TB()->ld_level)
#define tern_fs_err (TERN_TB()->fs_err)
#define tern_pg_err (TERN_TB()->pg_err)
#define web_err (TERN_TB()->web_err)
#define web_rng (TERN_TB()->web_rng)
#define web_date_sec (*(time_t *)&TERN_TB()->web_date_sec)
#define web_date_buf (TERN_TB()->web_date_buf)
#define tern_db_script_changed (TERN_TB()->db_script_changed)
#define tern_re_err (TERN_TB()->re_err)
#define re_sc (*(re_scratch *)TERN_TB()->re_sc)
#define tern_re_slots (TERN_TB()->re_slots)
#define tern_re_nslots (TERN_TB()->re_nslots)
#define re_bt_seen (TERN_TB()->re_bt_seen)
#define re_bt_capseen (TERN_TB()->re_bt_capseen)
#define re_bt_jobs (TERN_TB()->re_bt_jobs)
#define re_bt_capjobs (TERN_TB()->re_bt_capjobs)
#define re_tl (*(re_dfas ***)&TERN_TB()->re_tl)
#define re_ntl (TERN_TB()->re_ntl)
#define re_dstack (TERN_TB()->re_dstack)
#define re_capdstack (TERN_TB()->re_capdstack)
#define re_dseen (TERN_TB()->re_dseen)
#define re_dstamp (TERN_TB()->re_dstamp)
#define re_capdseen (TERN_TB()->re_capdseen)
#define re_dnext (TERN_TB()->re_dnext)
#define re_capdnext (TERN_TB()->re_capdnext)
#endif
TERN_TLS(tern_jmp_buf *tern_catch;)                // set while a web request (or an exported call) runs
TERN_TLS(char tern_panic_msg[256];)
static int tern_exit_status;                       // main returning ends the program with this (a task failed unseen: 2)
__attribute__((noreturn, cold)) static void tern_fail(void);
__attribute__((noreturn, cold)) static void tern_panic(int line, const char *msg);
__attribute__((noreturn, cold)) static void tern_oob(int64_t i, int64_t n, int line);
