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
// Generated code also names its functions (tern_fnnames: C symbol, Tern name), so an
// error that ends the program can show which Tern functions it came through (those the
// C compiler didn't inline away). The addresses come from the executable's own symbol
// table, read only then: taking functions' addresses in the program would stop clang
// from specializing and unrolling them.
#define TERN_LINE_BITS 20
static const char *const *tern_srcfiles;      // set by the generated main (NULL: unknown)
static int tern_nsrcfiles;
#define TERN_FNNAMES 1
static const char *const *tern_fnnames;       // pairs: C symbol, Tern name; then NULL
// and where each is (tern_fnlines: file, first line, last line, index into the pairs;
// ... ; -1), so an error names the Tern function it happened in even when the C compiler
// inlined it away
static const int *tern_fnlines;
#define TERN_SET_FNNAMES() (tern_fnnames = tern_fnnames_, tern_fnlines = tern_fnlines_)
TERN_TLS(const char *tern_panic_fn;)   // the Tern function the last tern_panic named (or NULL)
TERN_TLS(char tern_panic_trace[256];)  // the call stack of the last tern_panic on this thread,
TERN_TLS(char tern_trace_for[256];)    //   and the message it goes with

// the innermost Tern function whose lines hold this error's line (NULL: unknown)
static const char *tern_static_fn(int line) {
    if (!tern_fnlines || !tern_fnnames || line <= 0) return NULL;
    int file = line >> TERN_LINE_BITS, ln = line & ((1 << TERN_LINE_BITS) - 1), span = -1;
    const char *best = NULL;
    for (const int *q = tern_fnlines; q[0] >= 0; q += 4)
        if (q[0] == file && q[1] <= ln && ln <= q[2] && (span < 0 || q[2] - q[1] < span)) {
            span = q[2] - q[1];
            best = tern_fnnames[2 * q[3] + 1];
        }
    return best;
}
static void tern_where(char *buf, size_t n, int line) {
    int file = line >> TERN_LINE_BITS;
    line &= (1 << TERN_LINE_BITS) - 1;
    if (file > 0 && file < tern_nsrcfiles && tern_srcfiles) snprintf(buf, n, "%s, line %d", tern_srcfiles[file], line);
    else snprintf(buf, n, "line %d", line);
}

#if !defined(__wasm__) && !defined(TERN_NO_TRACE)
#include <unwind.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#elif !defined(_WIN32)
#include <elf.h>
#include <link.h>
#include <sys/syscall.h>
static int tern_phdr_first(struct dl_phdr_info *info, size_t size, void *base) {
    (void)size;
    *(uintptr_t *)base = (uintptr_t)info->dlpi_addr;     // the executable comes first
    return 1;
}
#endif
#ifndef _WIN32
extern _Unwind_Reason_Code _Unwind_Backtrace(_Unwind_Trace_Fn, void *) __attribute__((weak));
#endif
// ---- the executable's function symbols, sorted by address (loaded once, on the cold path)
typedef struct { uintptr_t addr; const char *name; } tern_sym;
static tern_sym *tern_syms;
static int tern_nsyms = -1;                   // -1: not loaded yet; 0: none (a stripped binary)
static int tern_sym_cmp(const void *a, const void *b) {
    uintptr_t x = ((const tern_sym *)a)->addr, y = ((const tern_sym *)b)->addr;
    return x < y ? -1 : x > y;
}
static void tern_sym_add(int *cap, uintptr_t addr, const char *name) {
    if (tern_nsyms == *cap) {
        *cap = *cap ? 2 * *cap : 1024;
        tern_sym *n = (tern_sym *)realloc(tern_syms, (size_t)*cap * sizeof(tern_sym));
        if (!n) return;
        tern_syms = n;
    }
    tern_syms[tern_nsyms].addr = addr;
    tern_syms[tern_nsyms++].name = name;
}
#ifdef _WIN32
static void tern_sym_found(void *cap, uintptr_t addr, const char *name) { tern_sym_add((int *)cap, addr, name); }
static void tern_load_syms(void) {
    tern_nsyms = 0;
    int cap = 0;
    tern_w_symbols(tern_sym_found, &cap);
    qsort(tern_syms, (size_t)tern_nsyms, sizeof(tern_sym), tern_sym_cmp);
}
#else
static void tern_load_syms(void) {
    tern_nsyms = 0;
    int cap = 0;
    char path[4096];
#ifdef __APPLE__
    uint32_t psz = sizeof path;
    if (_NSGetExecutablePath(path, &psz) != 0) return;
#else
    snprintf(path, sizeof path, "/proc/self/exe");
#endif
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    struct stat stt;
    char *m = fstat(fd, &stt) == 0 && stt.st_size > 64
        ? (char *)mmap(NULL, (size_t)stt.st_size, PROT_READ, MAP_PRIVATE, fd, 0) : (char *)MAP_FAILED;
    close(fd);
    if (m == (char *)MAP_FAILED) return;         // (kept mapped: the names point into it)
    size_t size = (size_t)stt.st_size;
#ifdef __APPLE__
    const struct mach_header_64 *mh = (const struct mach_header_64 *)m;
    if (mh->magic != MH_MAGIC_64) return;
    const char *lc = m + sizeof *mh;
    for (uint32_t i = 0; i < mh->ncmds && lc + sizeof(struct load_command) <= m + size; i++) {
        const struct load_command *c = (const struct load_command *)lc;
        if (c->cmd == LC_SYMTAB) {
            const struct symtab_command *st = (const struct symtab_command *)c;
            if ((size_t)st->symoff + (size_t)st->nsyms * sizeof(struct nlist_64) > size || st->stroff >= size) return;
            const struct nlist_64 *nl = (const struct nlist_64 *)(m + st->symoff);
            for (uint32_t k = 0; k < st->nsyms; k++) {
                if ((nl[k].n_type & N_STAB) || (nl[k].n_type & N_TYPE) != N_SECT) continue;
                if (nl[k].n_un.n_strx >= st->strsize) continue;
                const char *name = m + st->stroff + nl[k].n_un.n_strx;
                tern_sym_add(&cap, (uintptr_t)nl[k].n_value, name[0] == '_' ? name + 1 : name);
            }
        }
        lc += c->cmdsize;
    }
#else
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)m;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_ident[EI_CLASS] != ELFCLASS64) return;
    if (eh->e_shoff + (size_t)eh->e_shnum * sizeof(Elf64_Shdr) > size) return;
    const Elf64_Shdr *sh = (const Elf64_Shdr *)(m + eh->e_shoff);
    for (int i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_type != SHT_SYMTAB || sh[i].sh_link >= eh->e_shnum) continue;
        const Elf64_Shdr *strs = &sh[sh[i].sh_link];
        if (sh[i].sh_offset + sh[i].sh_size > size || strs->sh_offset + strs->sh_size > size) continue;
        const Elf64_Sym *sy = (const Elf64_Sym *)(m + sh[i].sh_offset);
        size_t n = sh[i].sh_size / sizeof(Elf64_Sym);
        for (size_t k = 0; k < n; k++) {
            if (ELF64_ST_TYPE(sy[k].st_info) != STT_FUNC || !sy[k].st_value || sy[k].st_name >= strs->sh_size) continue;
            tern_sym_add(&cap, (uintptr_t)sy[k].st_value, m + strs->sh_offset + sy[k].st_name);
        }
    }
#endif
    // where the executable was loaded (ASLR, PIE)
    uintptr_t bias = 0;
#ifdef __APPLE__
    bias = (uintptr_t)_dyld_get_image_vmaddr_slide(0);
#else
    if (eh->e_type == ET_DYN) dl_iterate_phdr(tern_phdr_first, &bias);
#endif
    for (int i = 0; i < tern_nsyms; i++) tern_syms[i].addr += bias;
    qsort(tern_syms, (size_t)tern_nsyms, sizeof(tern_sym), tern_sym_cmp);
}
#endif
// The table, loaded once. The failing thread wants it for its trace while the report thread names
// the same frames (report.h), so whoever comes second waits for it whole. (Not forever: a crash
// inside the loading itself gets here again on the same thread.)
static void tern_need_syms(void) {
    static int state;                          // 1: being loaded, 2: there
    int none = 0;
    if (__atomic_load_n(&state, __ATOMIC_ACQUIRE) == 2) return;
    if (__atomic_compare_exchange_n(&state, &none, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        tern_load_syms();
        __atomic_store_n(&state, 2, __ATOMIC_RELEASE);
        return;
    }
    for (int i = 0; i < 3000 && __atomic_load_n(&state, __ATOMIC_ACQUIRE) != 2; i++) {
        struct timespec ms = { 0, 1000000 };
        nanosleep(&ms, NULL);
    }
}
// the C symbol of the function holding pc, or NULL
static const char *tern_pc_symbol(uintptr_t pc) {
    int lo = 0, hi = tern_nsyms - 1, at = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (tern_syms[mid].addr <= pc) { at = mid; lo = mid + 1; } else hi = mid - 1;
    }
    return at < 0 ? NULL : tern_syms[at].name;
}
// the Tern name of the function holding pc, or NULL (a runtime function, or unknown)
static const char *tern_pc_name(uintptr_t pc) {
    const char *s = tern_pc_symbol(pc);
    if (!s || !tern_fnnames) return NULL;
    size_t n = strcspn(s, ".");                   // (tn_f.cold.1, tn_f.llvm.123: parts of tn_f)
    for (const char *const *f = tern_fnnames; f[0]; f += 2)
        if (strlen(f[0]) == n && !memcmp(f[0], s, n)) return f[1];
    return NULL;
}
#define TERN_TRACE_MAX 512
typedef struct { const char *names[TERN_TRACE_MAX]; int n, frames; } tern_trace_st;
static _Unwind_Reason_Code tern_trace_frame(struct _Unwind_Context *ctx, void *arg) {
    tern_trace_st *st = (tern_trace_st *)arg;
    if (++st->frames > 4 * TERN_TRACE_MAX || st->n >= TERN_TRACE_MAX) return _URC_END_OF_STACK;
    uintptr_t ip = _Unwind_GetIP(ctx);          // (a return address: the call is just before it)
    const char *name = ip ? tern_pc_name(ip - 1) : NULL;
    if (name) st->names[st->n++] = name;
    return _URC_NO_REASON;
}
// "  in f (x1000) <- g <- main": runs of one name (recursion, or a function and the
// glue around it) show once, with a count; long stacks keep their two ends
__attribute__((noinline)) static void tern_trace(void) {
    tern_panic_trace[0] = 0;
    if (!tern_fnnames || !_Unwind_Backtrace) return;
    tern_need_syms();
    if (tern_nsyms == 0) {                    // (a stripped binary: say why, unless the message names the function)
        if (!tern_panic_fn) snprintf(tern_panic_trace, sizeof tern_panic_trace, "  (no call stack: the binary has no symbols)");
        return;
    }
    static __thread tern_trace_st st;
    st.n = st.frames = 0;
    _Unwind_Backtrace(tern_trace_frame, &st);
    const char *name[TERN_TRACE_MAX];
    int count[TERN_TRACE_MAX], runs = 0, from = 0;
    // (the frames of the function the message already names aren't repeated)
    while (tern_panic_fn && from < st.n && !strcmp(st.names[from], tern_panic_fn)) from++;
    for (int i = from; i < st.n; i++) {
        if (runs && !strcmp(name[runs - 1], st.names[i])) { count[runs - 1]++; continue; }
        name[runs] = st.names[i];
        count[runs++] = 1;
    }
    // "main" twice at the end is main and the thread entry it was inlined into
    if (runs >= 1 && !strcmp(name[runs - 1], "main") && count[runs - 1] <= 3) count[runs - 1] = 1;
    if (runs == 0 || (runs == 1 && !strcmp(name[0], "main"))) return;   // (says little the line doesn't)
    const char *lead = tern_panic_fn ? "  called from " : "  in ";
    size_t len = 0, cap = sizeof tern_panic_trace;
    for (int r = 0; r < runs; r++) {
        if (runs > 10 && r == 7) {                  // keep the first 7 and the last 2
            len += (size_t)snprintf(tern_panic_trace + len, cap - len, " <- ...");
            r = runs - 3;
            if (len >= cap) break;
            continue;
        }
        int k = snprintf(tern_panic_trace + len, cap - len, "%s%s", r ? " <- " : lead, name[r]);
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

// ---- error reports (os.on_error; recorded here, delivered by report.h)
#define TERN_REPORT_FRAMES 64
typedef struct tern_report {
    struct tern_report *next;
    char msg[256];
    int line;                                 // as passed to tern_panic
    int npc;
    uintptr_t pc[TERN_REPORT_FRAMES];
    uint64_t thread_id, task_id;
    int64_t time_ns;
    int nloc;                                 // the failing task's task-locals: key, chr(30),
    char loc[4096];                           //   value, chr(30), ... (what fits)
} tern_report;
static int tern_report_on;                    // os.on_error or os.last_error_report was used
static uint64_t (*tern_report_task_id)(void); // the running task's id (async.h)
static void (*tern_report_drain)(bool release);   // deliver what's queued (report.h; before exiting)
static int (*tern_report_locals)(char *buf, int cap);   // the running task's locals (locals.h, once used)
#if !defined(__wasm__) && !defined(TERN_NO_THREADS) && !defined(TERN_NO_TRACE)
#define TERN_REPORTS 1
static void tern_report_capture(int line);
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
    if (tern_report_drain) tern_report_drain(false);   // (the error ending the program gets reported too)
    fprintf(stderr, "%s\n", tern_panic_msg);
    if (tern_panic_trace[0] && !strcmp(tern_trace_for, tern_panic_msg)) fprintf(stderr, "%s\n", tern_panic_trace);
    exit(2);
}
__attribute__((noreturn, cold)) static void tern_panic(int line, const char *msg) {
    tern_panic_fn = tern_static_fn(line);
    if (tern_panic_fn) {       // "runtime error in util.average (util.tn:5): division by zero"
        int file = line >> TERN_LINE_BITS;
        snprintf(tern_panic_msg, sizeof tern_panic_msg, "runtime error in %s (%s:%d): %s", tern_panic_fn,
                 tern_srcfiles && file < tern_nsrcfiles ? tern_srcfiles[file] : "?", line & ((1 << TERN_LINE_BITS) - 1), msg);
    } else if (line > 0) {
        char w[160];
        tern_where(w, sizeof w, line);
        snprintf(tern_panic_msg, sizeof tern_panic_msg, "runtime error (%s): %s", w, msg);
    } else {
        snprintf(tern_panic_msg, sizeof tern_panic_msg, "runtime error: %s", msg);   // raised inside a library call
    }
#ifdef TERN_REPORTS
    if (TERN_UNLIKELY(__atomic_load_n(&tern_report_on, __ATOMIC_ACQUIRE))) tern_report_capture(line);
#endif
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
// outside int's range. |x| < 2^63 is the exponent field below 1086 (NaN and infinities have
// 2047): one shift and compare of the bits, with no float constants to load in a loop.
// (-2^63, the one valid value past that, takes the slow way.)
__attribute__((noinline, cold)) static int64_t tern_f2i_slow(double x, int line) {
    if (x == -9223372036854775808.0) return INT64_MIN;
    char m[96];
    if (x != x) snprintf(m, sizeof m, "can't convert nan to int");
    else if (isinf(x)) snprintf(m, sizeof m, "can't convert %sinf to int", x < 0 ? "-" : "");
    else snprintf(m, sizeof m, "can't convert %.17g to int (out of range)", x);
    tern_panic(line, m);
}
static inline int64_t tern_f2i(double x, int line) {
    uint64_t b;
    memcpy(&b, &x, 8);
    if (TERN_LIKELY(((b >> 52) & 0x7ff) < 1086)) return (int64_t)x;
    return tern_f2i_slow(x, line);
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
// string_at(p, n): a copy of the n bytes at C pointer p (NUL bytes included)
static Str_t *tern_string_at(const void *p, int64_t n, int line) {
    if (TERN_UNLIKELY(n < 0 || n > 0xffffffffLL || (!p && n > 0))) {
        char m[96];
        snprintf(m, sizeof m, "string_at(%s, %lld): %s", p ? "p" : "null", (long long)n, n < 0 ? "the length is negative" : n > 0xffffffffLL ? "the length is over 4 GB" : "the pointer is null");
        tern_panic(line, m);
    }
    return str_from((const char *)p, n);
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
