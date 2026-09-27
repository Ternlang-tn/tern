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
    pthread_attr_setstacksize(attr, TERN_STACK);
}
#else
static void tern_stacks_init(int n) {
    size_t sz = TERN_STACK;
    char *p = (char *)mmap(NULL, (size_t)(n + 1) * sz, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) tern_oom();
    tern_stacks = (char *)(((uintptr_t)p + sz - 1) & ~(uintptr_t)(sz - 1));
}

static void tern_stack_attr(pthread_attr_t *attr) {
    char *q = tern_stacks + (size_t)__atomic_fetch_add(&tern_stacks_used, 1, __ATOMIC_RELAXED) * TERN_STACK;
    size_t page = (size_t)getpagesize();
    mprotect(q + TERN_STACK_GUARD - page, page, PROT_NONE);
    pthread_attr_init(attr);
    pthread_attr_setstack(attr, q + TERN_STACK_GUARD, TERN_STACK - TERN_STACK_GUARD);
}
#endif

#ifdef TERN_NO_THREADS
static void tern_start(void) { tern_started = 1; }
static void tern_run_main(void *(*fn)(void *)) { fn(NULL); }
#else
static void tern_start(void) {
    tern_started = 1;
    for (int i = 1; i < tern_nworkers; i++) {
        pthread_attr_t attr;
        tern_stack_attr(&attr);
        pthread_t th;
        pthread_create(&th, &attr, tern_worker, (void *)(intptr_t)i);
        pthread_detach(th);
    }
}

// the program itself also runs on a Tern stack
static void tern_run_main(void *(*fn)(void *)) {
    pthread_attr_t attr;
    tern_stack_attr(&attr);
    pthread_t th;
    pthread_create(&th, &attr, fn, NULL);
    pthread_join(th, NULL);
}
#endif

static inline void tern_spawn(tern_scope *sc, tern_job *j, tern_fn fn, void *env, int64_t lo, int64_t hi) {
    j->fn = fn; j->env = env; j->lo = lo; j->hi = hi; j->sc = sc;
    if (tern_nworkers == 1) { tern_call(sc, fn, env, lo, hi); return; }
    if (TERN_UNLIKELY(!tern_started)) tern_start();
    __atomic_fetch_add(&sc->pending, 1, __ATOMIC_RELAXED);
    if (!tern_push(j)) { __atomic_fetch_sub(&sc->pending, 1, __ATOMIC_RELAXED); tern_call(sc, fn, env, lo, hi); }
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
static void tern_wait(tern_scope *sc) {
    while (__atomic_load_n(&sc->pending, __ATOMIC_ACQUIRE) > 0) {
        tern_job *j = tern_pop();
        if (!j) j = tern_steal();
        if (j) tern_run(j); else TERN_RELAX();
    }
    if (TERN_UNLIKELY(sc->failed)) {
        snprintf(tern_panic_msg, sizeof tern_panic_msg, "%s", sc->msg ? sc->msg : "task failed");
        free(sc->msg);
        tern_fail();
    }
}
