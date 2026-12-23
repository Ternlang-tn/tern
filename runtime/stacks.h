// Tern runtime: Tern stacks (each thread's heap sits at the bottom of its stack).
// TERN_STACK-aligned stacks with a zeroed heap (and guard page) at the bottom of each.
// All of them are reserved with one mapping at startup; pages are touched lazily.
static char *tern_stacks;
static int tern_stacks_used;

#ifdef TERN_PORTABLE
// Portable builds find the heap through thread-local storage, so threads can use
// ordinary stacks (still large: deep recursion is common in value-oriented code).
static void tern_stacks_init(int n) { (void)n; }
static void tern_stack_attr(pthread_attr_t *attr) {
    pthread_attr_init(attr);
#ifdef __wasm__
    pthread_attr_setstacksize(attr, (size_t)4 << 20);   // wasm thread stacks come out of linear memory
#else
    pthread_attr_setstacksize(attr, TERN_STACK);
#endif
}
#else
static void tern_stacks_init(int n) {
    size_t sz = TERN_STACK;
    char *p = (char *)mmap(NULL, (size_t)(n + 1) * sz, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) tern_oom();
    tern_stacks = (char *)(((uintptr_t)p + sz - 1) & ~(uintptr_t)(sz - 1));
#ifdef MADV_NOHUGEPAGE
    madvise(p, (size_t)(n + 1) * sz, MADV_NOHUGEPAGE);   // stacks touch few pages: no 2MB huge pages
#endif
}

static void tern_stack_attr(pthread_attr_t *attr) {
    char *q = tern_stacks + (size_t)__atomic_fetch_add(&tern_stacks_used, 1, __ATOMIC_RELAXED) * TERN_STACK;
    size_t page = (size_t)getpagesize();
    mprotect(q + TERN_STACK_GUARD - page, page, PROT_NONE);
    pthread_attr_init(attr);
    pthread_attr_setstack(attr, q + TERN_STACK_GUARD, TERN_STACK - TERN_STACK_GUARD);
}
#endif

// ---------------------------------------------------------------- stack overflow
// Deep recursion runs into the guard page below a thread's stack. A SIGSEGV/SIGBUS
// handler (on a small stack of each thread's own) recognizes that and ends the program
// with a runtime error instead of a bare crash. Each Tern thread records the address
// range where its overflows land (tern_thread_guard) when it starts.
#ifdef _WIN32
// Windows grows a stack page by page behind a guard page and raises "stack overflow" at its end,
// on the same stack: a handler sees it first and needs some stack kept back to run on.
static __thread bool tern_guard_set;
static bool (*tern_segv_task_hook)(char *addr);   // tasks' shared stacks (async.h)
static void tern_segv_stack(void) {
    ULONG keep = 32768;
    SetThreadStackGuarantee(&keep);
}
static void tern_thread_guard(void) {
    tern_segv_stack();
    tern_guard_set = true;
}
static void tern_overflow_exit(const char *m, size_t n) {
    static int once;
    if (__atomic_exchange_n(&once, 1, __ATOMIC_ACQ_REL)) for (;;) pause();   // (another thread reports it)
    fflush(stdout);
    ssize_t r = write(2, m, n); (void)r;
    _exit(2);
}
static LONG WINAPI tern_segv(EXCEPTION_POINTERS *e) {
    DWORD c = e->ExceptionRecord->ExceptionCode;
    if (c != EXCEPTION_STACK_OVERFLOW && c != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    char *a = c == EXCEPTION_STACK_OVERFLOW ? (char *)e->ContextRecord->Rsp : (char *)e->ExceptionRecord->ExceptionInformation[1];
    if (tern_segv_task_hook && tern_segv_task_hook(a)) {
        static const char m[] = "runtime error: stack overflow in a task (recursion too deep)\n";
        tern_overflow_exit(m, sizeof m - 1);
    }
    if (tern_guard_set && c == EXCEPTION_STACK_OVERFLOW) {
        static const char m[] = "runtime error: stack overflow (recursion too deep)\n";
        tern_overflow_exit(m, sizeof m - 1);
    }
    return EXCEPTION_CONTINUE_SEARCH;              // not ours: crash as usual
}
static void tern_segv_install(void) {
    static int done;
    if (!__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL)) AddVectoredExceptionHandler(1, tern_segv);
}
#elif !defined(__wasm__)
#include <signal.h>
static __thread char *tern_guard_lo, *tern_guard_hi;
static __thread bool tern_altstack_set;
static bool (*tern_segv_task_hook)(char *addr);   // tasks' shared stacks (async.h)
static void tern_segv_stack(void) {
    if (tern_altstack_set) return;
    stack_t ss;
    ss.ss_size = 65536;                // (mapped, not malloc'd: no page is touched until a signal)
    ss.ss_sp = mmap(NULL, ss.ss_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ss.ss_flags = 0;
    if (ss.ss_sp != MAP_FAILED && sigaltstack(&ss, NULL) == 0) tern_altstack_set = true;
}
static void tern_thread_guard(void) {
    tern_segv_stack();
#ifdef TERN_PORTABLE
    char *lo;
#ifdef __APPLE__
    lo = (char *)pthread_get_stackaddr_np(pthread_self()) - pthread_get_stacksize_np(pthread_self());
#else
    pthread_attr_t a;
    void *addr = NULL;
    size_t size = 0;
    if (pthread_getattr_np(pthread_self(), &a) != 0) return;
    pthread_attr_getstack(&a, &addr, &size);
    pthread_attr_destroy(&a);
    lo = (char *)addr;
#endif
    tern_guard_lo = lo - ((size_t)256 << 10);
    tern_guard_hi = lo + ((size_t)64 << 10);
#else
    char *slot = (char *)((uintptr_t)__builtin_frame_address(0) & ~(uintptr_t)(TERN_STACK - 1));
    tern_guard_lo = slot;
    tern_guard_hi = slot + TERN_STACK_GUARD;
#endif
}
static void tern_overflow_exit(const char *m, size_t n) {
    static int once;
    if (__atomic_exchange_n(&once, 1, __ATOMIC_ACQ_REL)) for (;;) pause();   // (another thread reports it)
    if (ftrylockfile(stdout) == 0) { fflush(stdout); funlockfile(stdout); }
    ssize_t r = write(2, m, n); (void)r;
    _exit(2);
}
static void tern_segv(int sig, siginfo_t *si, void *ctx) {
    (void)ctx;
    char *a = (char *)si->si_addr;
    if (tern_segv_task_hook && tern_segv_task_hook(a)) {
        static const char m[] = "runtime error: stack overflow in a task (recursion too deep)\n";
        tern_overflow_exit(m, sizeof m - 1);
    }
    if (tern_guard_hi && a >= tern_guard_lo && a < tern_guard_hi) {
        static const char m[] = "runtime error: stack overflow (recursion too deep)\n";
        tern_overflow_exit(m, sizeof m - 1);
    }
    signal(sig, SIG_DFL);                       // not ours: crash as usual
}
static void tern_segv_install(void) {
    static int done;
    if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL)) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = tern_segv;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
}
#else
static void tern_segv_stack(void) {}
static void tern_thread_guard(void) {}
static void tern_segv_install(void) {}
#endif
// a Tern thread's entry: record its guard zone, then run
typedef struct { void *(*fn)(void *); void *arg; } tern_thread_start;
static void *tern_thread_tramp(void *p) {
    tern_thread_start s = *(tern_thread_start *)p;
    free(p);
    tern_thread_guard();
    return s.fn(s.arg);
}
static int tern_thread_create(pthread_t *th, pthread_attr_t *attr, void *(*fn)(void *), void *arg) {
    tern_thread_start *s = (tern_thread_start *)malloc(sizeof *s);
    if (!s) tern_oom();
    s->fn = fn; s->arg = arg;
    int rc = pthread_create(th, attr, tern_thread_tramp, s);
    if (rc) free(s);
    return rc;
}
// pthread_create failed (rc: its error): a runtime error, not a crash on the handle
__attribute__((noreturn, cold)) static void tern_thread_failed(int rc) {
    char m[160];
    snprintf(m, sizeof m, "can't start a thread: %s", strerror(rc));
    tern_panic(0, m);
}

#ifdef TERN_NO_THREADS
static void tern_start(void) { tern_started = 1; }
static void tern_run_main(void *(*fn)(void *)) { fn(NULL); }
#else
#ifdef __wasm__
// wasm threads: the program runs on the thread that started it (in a browser that may be a
// Worker; a thread of its own would only add a join the host thread may not block on)
static void tern_run_main(void *(*fn)(void *)) { tern_wid = tern_nworkers; fn(NULL); }
#endif
static void tern_start(void) {
    tern_started = 1;
    for (int i = 1; i < tern_nworkers; i++) {
        pthread_attr_t attr;
        tern_stack_attr(&attr);
        pthread_t th;
        int rc = tern_thread_create(&th, &attr, tern_worker, (void *)(intptr_t)i);
        pthread_attr_destroy(&attr);
        if (rc) tern_thread_failed(rc);
        pthread_detach(th);
    }
}

// the program itself also runs on a Tern stack: the first thread moves onto one and calls
// it there (a thread of its own cost a thread start, a join and a page of RSS per run)
#ifndef __wasm__
static void *(*tern_main_fn)(void *);
static void *tern_main_tramp(void *arg) {
    tern_wid = tern_nworkers;            // the main thread has a deque of its own
    return tern_main_fn(arg);
}
#if !defined(TERN_PORTABLE) && (defined(__aarch64__) || defined(__x86_64__))
#ifdef __APPLE__
#define TERN_CSYM(n) "_" n
#define TERN_CHIDE(n) ".private_extern _" n "\n"
#else
#define TERN_CSYM(n) n
#define TERN_CHIDE(n) ".hidden " n "\n.type " n ",@function\n"
#endif
// tern_call_on(fn, arg, top): fn(arg) with the stack pointer at top, then back
#if defined(__aarch64__)
__asm__(".text\n.p2align 4\n.globl " TERN_CSYM("tern_call_on") "\n" TERN_CHIDE("tern_call_on")
        TERN_CSYM("tern_call_on") ":\n"
        "stp x29, x30, [sp, #-16]!\n mov x29, sp\n"
        "mov x3, sp\n mov sp, x2\n str x3, [sp, #-16]!\n"
        "mov x16, x0\n mov x0, x1\n blr x16\n"
        "ldr x3, [sp]\n mov sp, x3\n ldp x29, x30, [sp], #16\n ret\n");
#else
__asm__(".text\n.p2align 4\n.globl " TERN_CSYM("tern_call_on") "\n" TERN_CHIDE("tern_call_on")
        TERN_CSYM("tern_call_on") ":\n"
        "pushq %rbp\n movq %rsp, %rbp\n"
        "movq %rdx, %rsp\n pushq %rbp\n subq $8, %rsp\n"
        "movq %rdi, %rax\n movq %rsi, %rdi\n callq *%rax\n"
        "movq 8(%rsp), %rsp\n popq %rbp\n ret\n");
#endif
extern void *tern_call_on(void *(*fn)(void *), void *arg, char *top) __asm__(TERN_CSYM("tern_call_on"));
static void *tern_main_start(void *arg) {
    tern_thread_guard();
    return tern_main_tramp(arg);
}
static void tern_run_main(void *(*fn)(void *)) {
    tern_segv_install();
    char *q = tern_stacks + (size_t)__atomic_fetch_add(&tern_stacks_used, 1, __ATOMIC_RELAXED) * TERN_STACK;
    size_t page = (size_t)getpagesize();
    mprotect(q + TERN_STACK_GUARD - page, page, PROT_NONE);
    tern_main_fn = fn;
    tern_call_on(tern_main_start, NULL, q + TERN_STACK);
}
#else
static void tern_run_main(void *(*fn)(void *)) {
    tern_segv_install();
    pthread_attr_t attr;
    tern_stack_attr(&attr);
    pthread_t th;
    tern_main_fn = fn;
    int rc = tern_thread_create(&th, &attr, tern_main_tramp, NULL);
    pthread_attr_destroy(&attr);
    if (rc) {                          // (not tern_panic: this thread isn't on a Tern stack)
        fprintf(stderr, "runtime error: can't start the program's thread: %s\n", strerror(rc));
        exit(2);
    }
    pthread_join(th, NULL);
}
#endif
#endif
#endif

static inline void tern_spawn(tern_scope *sc, tern_job *j, tern_fn fn, void *env, int64_t lo, int64_t hi) {
    j->fn = fn; j->env = env; j->lo = lo; j->hi = hi; j->sc = sc;
    if (tern_nworkers == 1) { tern_call(sc, fn, env, lo, hi); return; }
    if (TERN_UNLIKELY(!tern_started)) tern_start();
    sc->spawned++;
    if (!tern_push(j)) { sc->spawned--; tern_call(sc, fn, env, lo, hi); }
}

// Split [lo, hi) into chunks, one job each; idle workers steal whole chunks.
static void tern_spawn_for(tern_scope *sc, tern_job *jobs, tern_fn fn, void *env,
                           int64_t lo, int64_t hi, bool inline_last, int64_t align) {
    int64_t n = hi - lo;
    if (n <= 0) return;
    int64_t k = (int64_t)tern_nworkers * 8;
    if (k > n) k = n;
    if (k > TERN_MAX_CHUNKS) k = TERN_MAX_CHUNKS;
    if (tern_nworkers == 1) k = 1;
    // when the loop writes a bit-packed [bool] (align = 64), chunk boundaries fall on
    // multiples of 64 so two chunks never share a 64-bit word
    if (align > 1 && k > n / align) k = n / align > 0 ? n / align : 1;
    #define TERN_CUT(c) ((c) == 0 ? lo : (c) == k ? hi : \
        (((lo + n * (c) / k) & ~(align - 1)) < lo ? lo : ((lo + n * (c) / k) & ~(align - 1))))
    int64_t last = inline_last ? k - 1 : k;
    for (int64_t c = 0; c < last; c++)
        if (TERN_CUT(c + 1) > TERN_CUT(c)) tern_spawn(sc, &jobs[c], fn, env, TERN_CUT(c), TERN_CUT(c + 1));
    if (inline_last && hi > TERN_CUT(k - 1)) tern_call(sc, fn, env, TERN_CUT(k - 1), hi);
    #undef TERN_CUT
}

// Wait for a scope's tasks, running other queued work meanwhile (never blocks a worker).
// The loop is out of line: inlined, its registers made every call of a function with a
// `parallel:` block save and restore 12 of them, even the calls that return early
// (fine-grained fork-join: 15% more CPU).
__attribute__((noinline)) static void tern_wait_slow(tern_scope *sc) {
    int idle = 0;
    while (sc->spawned - sc->ran > __atomic_load_n(&sc->done, __ATOMIC_ACQUIRE)) {
        tern_job *j = tern_pop();
        if (j) { tern_run_popped(sc, j); idle = 0; }
        else if ((j = tern_steal())) { tern_run(j); idle = 0; }
        else if (++idle < 64) TERN_RELAX();
        else sched_yield();              // (the thread running our job may need this core)
    }
}
static inline void tern_wait(tern_scope *sc) {
    if (sc->spawned - sc->ran > __atomic_load_n(&sc->done, __ATOMIC_ACQUIRE)) tern_wait_slow(sc);
    if (TERN_UNLIKELY(sc->failed)) {
        snprintf(tern_panic_msg, sizeof tern_panic_msg, "%s", sc->msg ? sc->msg : "task failed");
        free(sc->msg);
        tern_fail();
    }
}
