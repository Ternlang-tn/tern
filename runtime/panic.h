// Tern runtime: runtime errors (and turning them into HTTP 500s inside requests).
// ---------------------------------------------------------------- unwinding
// With TERN_UNWIND (code compiled with -fexceptions), a runtime error that something
// catches (a task, a web request, a `parallel:` block) doesn't just jump to the catch
// point: it first unwinds the frames in between, like a C++ exception, so their owned
// locals are released instead of leaked. The generated code marks each owned local
// with a cleanup (TERN_DROPS) that releases it only while unwinding (TERN_UNWINDING):
// on the normal path it releases values itself, as it always did.
#if defined(TERN_UNWIND) && !defined(TERN_NO_SJLJ) && !defined(__wasm__)
#include <unwind.h>
#ifdef TERN_PORTABLE
static __thread int tern_unwinding_tls;
#define tern_unwinding_p() (&tern_unwinding_tls)
#else
// (no thread-local storage lookup: the flag sits in the thread's stack slot, above its
// heap and below the guard page, found by masking the frame address like the heap)
#define TERN_UNWIND_FLAG_AT ((size_t)12 << 10)
#define tern_unwinding_p() \
    ((int *)(((uintptr_t)__builtin_frame_address(0) & ~(uintptr_t)(TERN_STACK - 1)) + TERN_UNWIND_FLAG_AT))
#endif
#define TERN_UNWINDING() TERN_UNLIKELY(*tern_unwinding_p())
// a cleanup for owned locals of one type: `TERN_DROPS(tern_ud_s, Str_t *, rl_s)`, then
// `Str_t *x __attribute__((cleanup(tern_ud_s))) = NULL;`
#define TERN_DROPS(name, T, rl) \
    static inline void name(T *p) { if (TERN_UNWINDING() && *p) rl(*p); }
// (the same for a struct held by value: `rl(&x)`; zeroed fields read as empty values)
#define TERN_DROPS_VAL(name, T, rl) \
    static inline void name(T *p) { if (TERN_UNWINDING()) rl(p); }
#define TERN_UNWINDING_ON 1
static void *tern_unwind_boundary;        // a task's first frame (tern_task_main): unwinding stops there
static __thread struct _Unwind_Exception tern_unwind_exc;
static _Unwind_Reason_Code tern_unwind_stop(int version, _Unwind_Action actions, _Unwind_Exception_Class cls,
                                            struct _Unwind_Exception *exc, struct _Unwind_Context *ctx, void *param) {
    (void)version; (void)cls; (void)exc;
    tern_jmp_buf *jb = (tern_jmp_buf *)param;
    char *here = (char *)__builtin_frame_address(0);
    bool jb_on_stack = (char *)jb > here && (size_t)((char *)jb - here) < TERN_STACK;
    // stop at the frame that holds the catch point (its jmp_buf is one of its locals),
    // or, for a catch point elsewhere (a task's, a web connection's), at the task's
    // first frame: only runtime frames, which own nothing, lie beyond it
    if ((actions & _UA_END_OF_STACK) || !ctx ||
        (jb_on_stack ? _Unwind_GetCFA(ctx) > (uintptr_t)jb
                     : (void *)_Unwind_GetRegionStart(ctx) == tern_unwind_boundary)) {
        *tern_unwinding_p() = 0;
        _longjmp(*jb, 1);
    }
    return _URC_NO_REASON;
}
__attribute__((noreturn)) static void tern_unwind_to(tern_jmp_buf *jb) {
    memset(&tern_unwind_exc, 0, sizeof tern_unwind_exc);
    tern_unwind_exc.exception_class = 0x5445524e00000000ull;   // "TERN"
    *tern_unwinding_p() = 1;
    _Unwind_ForcedUnwind(&tern_unwind_exc, tern_unwind_stop, jb);
    *tern_unwinding_p() = 0;             // couldn't unwind (a frame without unwind tables): just jump
    _longjmp(*jb, 1);
}
#else
#define TERN_UNWINDING() 0
#define TERN_DROPS(name, T, rl) static inline void name(T *p) { (void)p; }
#define TERN_DROPS_VAL(name, T, rl) static inline void name(T *p) { (void)p; }
#endif

// ---------------------------------------------------------------- panics
// A runtime error normally ends the program. While a web request is being handled,
// it instead unwinds to the server glue, which answers 500 and keeps serving.
// Where an error happened: the generated code passes `line` as the line number, plus
// (for code in an imported module) the module's index in tern_srcfiles times 2^20. The
// main file is index 0, so a plain line number still means "in the main file".
// Generated code also lists its functions (tern_fntab), so the error can show which
// Tern functions it came through (those the C compiler didn't inline away).
#define TERN_LINE_BITS 20
typedef struct { void *fn; const char *name; } tern_fninfo;
static const char *const *tern_srcfiles;      // set by the generated main (NULL: unknown)
static int tern_nsrcfiles;
static const tern_fninfo *tern_fntab;
static int tern_nfntab;
static __thread char tern_panic_trace[256];   // the call stack of the last tern_panic on this thread,
static __thread char tern_trace_for[256];     //   and the message it goes with

static void tern_where(char *buf, size_t n, int line) {
    int file = line >> TERN_LINE_BITS;
    line &= (1 << TERN_LINE_BITS) - 1;
    if (file > 0 && file < tern_nsrcfiles && tern_srcfiles) snprintf(buf, n, "%s, line %d", tern_srcfiles[file], line);
    else snprintf(buf, n, "line %d", line);
}

#if !defined(__wasm__) && !defined(TERN_NO_TRACE)
#include <unwind.h>
extern _Unwind_Reason_Code _Unwind_Backtrace(_Unwind_Trace_Fn, void *) __attribute__((weak));
extern void *_Unwind_FindEnclosingFunction(void *pc) __attribute__((weak));
#define TERN_TRACE_MAX 512
typedef struct { const char *names[TERN_TRACE_MAX]; int n, frames; } tern_trace_st;
static _Unwind_Reason_Code tern_trace_frame(struct _Unwind_Context *ctx, void *arg) {
    tern_trace_st *st = (tern_trace_st *)arg;
    if (++st->frames > 4 * TERN_TRACE_MAX || st->n >= TERN_TRACE_MAX) return _URC_END_OF_STACK;
    uintptr_t ip = _Unwind_GetIP(ctx);          // (a return address: the call is just before it)
    void *fn = ip ? _Unwind_FindEnclosingFunction((void *)(ip - 1)) : NULL;
    for (int i = 0; fn && i < tern_nfntab; i++)
        if (tern_fntab[i].fn == fn) { st->names[st->n++] = tern_fntab[i].name; break; }
    return _URC_NO_REASON;
}
// "  in f (x1000) <- g <- main": runs of one name (recursion, or a function and the
// glue around it) show once, with a count; long stacks keep their two ends
__attribute__((noinline)) static void tern_trace(void) {
    tern_panic_trace[0] = 0;
    if (!tern_nfntab || !_Unwind_Backtrace || !_Unwind_FindEnclosingFunction) return;
    static __thread tern_trace_st st;
    st.n = st.frames = 0;
    _Unwind_Backtrace(tern_trace_frame, &st);
    const char *name[TERN_TRACE_MAX];
    int count[TERN_TRACE_MAX], runs = 0;
    for (int i = 0; i < st.n; i++) {
        if (runs && !strcmp(name[runs - 1], st.names[i])) { count[runs - 1]++; continue; }
        name[runs] = st.names[i];
        count[runs++] = 1;
    }
    // "main" twice at the end is main and the thread entry it was inlined into
    if (runs >= 1 && !strcmp(name[runs - 1], "main") && count[runs - 1] <= 3) count[runs - 1] = 1;
    if (runs == 1 && !strcmp(name[0], "main")) return;     // (says nothing the line doesn't)
    size_t len = 0, cap = sizeof tern_panic_trace;
    for (int r = 0; r < runs; r++) {
        if (runs > 10 && r == 7) {                  // keep the first 7 and the last 2
            len += (size_t)snprintf(tern_panic_trace + len, cap - len, " <- ...");
            r = runs - 3;
            if (len >= cap) break;
            continue;
        }
        int k = snprintf(tern_panic_trace + len, cap - len, "%s%s", r ? " <- " : "  in ", name[r]);
        if (k < 0 || len + (size_t)k >= cap) break;
        len += (size_t)k;
        if (count[r] > 1) {
            k = snprintf(tern_panic_trace + len, cap - len, " (x%d)", count[r]);
            if (k < 0 || len + (size_t)k >= cap) break;
            len += (size_t)k;
        }
    }
}
#else
static void tern_trace(void) {}
#endif

// ---------------------------------------------------------------- panics
// A runtime error normally ends the program. While a web request is being handled,
// it instead unwinds to the server glue, which answers 500 and keeps serving.
__attribute__((noreturn, cold)) static void tern_fail(void) {
#ifndef TERN_NO_SJLJ
#ifdef TERN_UNWINDING_ON
    if (tern_catch) tern_unwind_to(tern_catch);
#endif
    if (tern_catch) _longjmp(*tern_catch, 1);
#endif
    fflush(stdout);
    fprintf(stderr, "%s\n", tern_panic_msg);
    if (tern_panic_trace[0] && !strcmp(tern_trace_for, tern_panic_msg)) fprintf(stderr, "%s\n", tern_panic_trace);
    exit(2);
}
__attribute__((noreturn, cold)) static void tern_panic(int line, const char *msg) {
    if (line > 0) {
        char w[160];
        tern_where(w, sizeof w, line);
        snprintf(tern_panic_msg, sizeof tern_panic_msg, "runtime error (%s): %s", w, msg);
    } else {
        snprintf(tern_panic_msg, sizeof tern_panic_msg, "runtime error: %s", msg);   // raised inside a library call
    }
    if (!tern_catch) tern_trace();            // (only when the error ends the program: it costs microseconds)
    memcpy(tern_trace_for, tern_panic_msg, sizeof tern_trace_for);
    tern_fail();
}
__attribute__((noreturn, cold)) static void tern_oob(int64_t i, int64_t n, int line) {
    char m[96];
    snprintf(m, sizeof m, "index %lld out of bounds (length %lld)", (long long)i, (long long)n);
    tern_panic(line, m);
}
// int(x) for a float: C's conversion is undefined for NaN, infinities, and values
// outside int's range
static inline int64_t tern_f2i(double x, int line) {
    if (TERN_LIKELY(x >= -9223372036854775808.0 && x < 9223372036854775808.0)) return (int64_t)x;
    char m[96];
    if (x != x) snprintf(m, sizeof m, "can't convert nan to int");
    else if (isinf(x)) snprintf(m, sizeof m, "can't convert %sinf to int", x < 0 ? "-" : "");
    else snprintf(m, sizeof m, "can't convert %.17g to int (out of range)", x);
    tern_panic(line, m);
}
// chr(n): the one-byte string with byte value n (0 to 255)
static inline Str_t *tern_chr(int64_t n, int line) {
    if (TERN_UNLIKELY((uint64_t)n > 255)) {
        char m[96];
        snprintf(m, sizeof m, "chr(%lld): the byte value must be 0 to 255", (long long)n);
        tern_panic(line, m);
    }
    return tern_chars[n];
}
static inline int64_t tern_div(int64_t a, int64_t b, int line) {
    if (TERN_UNLIKELY(b == 0)) tern_panic(line, "division by zero");
    if (TERN_UNLIKELY(a == INT64_MIN && b == -1)) return a;
    return a / b;
}
static inline int64_t tern_mod(int64_t a, int64_t b, int line) {
    if (TERN_UNLIKELY(b == 0)) tern_panic(line, "division by zero");
    if (TERN_UNLIKELY(b == -1)) return 0;
    return a % b;
}
