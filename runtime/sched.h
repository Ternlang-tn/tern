// Tern runtime: the work-stealing scheduler behind `parallel:`.
// ---------------------------------------------------------------- scheduler
// Each worker owns a deque: it pushes/pops at the tail (LIFO, cache-hot),
// idle workers steal from the head (FIFO, oldest = biggest work).
// A parallel block started inside a web request is "catching": a runtime error in any
// of its tasks is recorded here and re-raised by the waiting thread once all tasks
// finish (so no task is left using the block's stack frame).
// `done` counts the jobs other threads finished (atomic); `spawned` and `ran` belong to the
// waiting thread, so a job it takes back and runs itself costs no atomic operation.
typedef struct tern_scope { int64_t done; int catching; volatile int failed; char *msg; int64_t spawned, ran; } tern_scope;
typedef void (*tern_fn)(void *env, int64_t lo, int64_t hi);
typedef struct tern_job { tern_fn fn; void *env; int64_t lo, hi; tern_scope *sc; } tern_job;

// The deques are Chase-Lev (Lê et al., PPoPP 2013): the owner pushes and pops at the tail
// without a lock or an atomic read-modify-write; thieves take the head with a CAS.
// Deque 0 is shared by the threads that aren't the scheduler's (async workers, server
// threads): its owner side takes `lock`, so they act as one owner. Workers own deques
// 1..n-1 and the program's main thread owns deque n (tern_wid says which).
#define TERN_DEQ 8192
#define TERN_MAX_CHUNKS 256
typedef struct {
    _Alignas(64) int64_t head;          // thieves' end (a cache line of its own)
    _Alignas(64) int64_t tail;          // the owner's end
    int lock;                           // deque 0's owners
    tern_job *buf[TERN_DEQ];
} tern_deque;

static int tern_nworkers = 1;
static tern_deque *tern_deqs;           // tern_nworkers + 1 of them
TERN_TLS(int tern_wid;)                 // this thread's deque (0: shared)
TERN_TLS(uint32_t tern_rng;)            // whom to steal from next (0: not seeded yet)
static int tern_sleepers;              // workers asleep on tern_cv
static int64_t tern_wake_gen;          // bumped (under tern_mu) to wake them
static int tern_started;
static pthread_mutex_t tern_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tern_cv = PTHREAD_COND_INITIALIZER;

static inline void tern_lock(int *l) {
    while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(l, __ATOMIC_RELAXED)) TERN_RELAX();
}
static inline void tern_unlock(int *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

// calloc, not memset: an allocation this size comes from the OS as zero pages that are only
// touched as each deque fills. Zeroing them all (64KB per worker) cost every program about
// 1MB of resident memory on a 14-core machine, parallel or not. Aligned by hand to 64
// bytes (a cache line) for the deques' padding; never freed.
static tern_deque *tern_deqs_new(int n) {
    char *p = (char *)calloc(1, (size_t)(n + 1) * sizeof(tern_deque) + 64);
    if (!p) tern_oom();
    return (tern_deque *)(((uintptr_t)p + 63) & ~(uintptr_t)63);
}

__attribute__((noinline)) static void tern_wake_workers(void) {
    pthread_mutex_lock(&tern_mu);
    tern_wake_gen++;
    pthread_cond_signal(&tern_cv);
    pthread_mutex_unlock(&tern_mu);
}

#define TERN_SLOT(d, i) (&(d)->buf[(uint64_t)(i) & (TERN_DEQ - 1)])
static inline bool tern_has_work(tern_deque *d) {
    return __atomic_load_n(&d->tail, __ATOMIC_RELAXED) > __atomic_load_n(&d->head, __ATOMIC_RELAXED);
}

static bool tern_push(tern_job *j) {
    int w = tern_wid;
    tern_deque *d = &tern_deqs[w];
    if (w == 0) tern_lock(&d->lock);
    int64_t t = __atomic_load_n(&d->tail, __ATOMIC_RELAXED);
    if (t - __atomic_load_n(&d->head, __ATOMIC_ACQUIRE) >= TERN_DEQ) {
        if (w == 0) tern_unlock(&d->lock);
        return false;
    }
    __atomic_store_n(TERN_SLOT(d, t), j, __ATOMIC_RELAXED);
    // (a seq_cst store, then a seq_cst load: either a worker falling asleep sees this job or
    // we see it asleep. On ARM that is stlr + ldar, no full fence.)
    __atomic_store_n(&d->tail, t + 1, __ATOMIC_SEQ_CST);
    if (w == 0) tern_unlock(&d->lock);
    if (__atomic_load_n(&tern_sleepers, __ATOMIC_SEQ_CST) > 0) tern_wake_workers();
    return true;
}

static tern_job *tern_pop(void) {
    int w = tern_wid;
    tern_deque *d = &tern_deqs[w];
    if (!tern_has_work(d)) return NULL;
    if (w == 0) tern_lock(&d->lock);
    int64_t t = __atomic_load_n(&d->tail, __ATOMIC_RELAXED) - 1;
    __atomic_store_n(&d->tail, t, __ATOMIC_SEQ_CST);
    int64_t h = __atomic_load_n(&d->head, __ATOMIC_SEQ_CST);
    tern_job *j = NULL;
    if (h <= t) {
        j = __atomic_load_n(TERN_SLOT(d, t), __ATOMIC_RELAXED);
        if (h == t) {                   // the last job: race the thieves for it
            if (!__atomic_compare_exchange_n(&d->head, &h, h + 1, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
                j = NULL;
            __atomic_store_n(&d->tail, t + 1, __ATOMIC_RELAXED);
        }
    } else
        __atomic_store_n(&d->tail, t + 1, __ATOMIC_RELAXED);
    if (w == 0) tern_unlock(&d->lock);
    return j;
}

static tern_job *tern_steal_from(tern_deque *d) {
    for (;;) {
        int64_t h = __atomic_load_n(&d->head, __ATOMIC_ACQUIRE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        int64_t t = __atomic_load_n(&d->tail, __ATOMIC_ACQUIRE);
        if (h >= t) return NULL;
        tern_job *j = __atomic_load_n(TERN_SLOT(d, h), __ATOMIC_RELAXED);
        if (__atomic_compare_exchange_n(&d->head, &h, h + 1, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
            return j;
    }
}

static tern_job *tern_steal(void) {
    int n = tern_nworkers + 1, me = tern_wid;
    uint32_t r = tern_rng ? tern_rng : 0x9e3779b9u * (uint32_t)(me + 1);
    r ^= r << 13; r ^= r >> 17; r ^= r << 5;
    tern_rng = r;
    int start = (int)(r % (uint32_t)n);
    for (int k = 0; k < n; k++) {
        int v = start + k < n ? start + k : start + k - n;
        if (v == me && v != 0) continue;
        tern_deque *d = &tern_deqs[v];
        if (!tern_has_work(d)) continue;
        tern_job *j = tern_steal_from(d);
        if (j) return j;
    }
    return NULL;
}

__attribute__((noinline)) static void tern_call_catching(tern_scope *sc, tern_fn fn, void *env, int64_t lo, int64_t hi) {
    tern_jmp_buf jb, *saved = tern_catch;
    tern_catch = &jb;
    if (!tern_setjmp(jb)) fn(env, lo, hi);
    else if (!__atomic_exchange_n(&sc->failed, 1, __ATOMIC_ACQ_REL))
        sc->msg = strdup(tern_panic_msg);
    tern_catch = saved;
}
static inline void tern_call(tern_scope *sc, tern_fn fn, void *env, int64_t lo, int64_t hi) {
    if (TERN_UNLIKELY(sc->catching)) tern_call_catching(sc, fn, env, lo, hi);
    else fn(env, lo, hi);
}
static inline void tern_run(tern_job *j) {
    tern_call(j->sc, j->fn, j->env, j->lo, j->hi);
    __atomic_fetch_add(&j->sc->done, 1, __ATOMIC_RELEASE);
}
// run a job popped by the thread waiting on `sc`
static void tern_run_popped(tern_scope *sc, tern_job *j) {
    if (j->sc == sc) { tern_call(sc, j->fn, j->env, j->lo, j->hi); sc->ran++; }
    else tern_run(j);
}

// Take back job `j` if no one stole it; the caller then runs it (by a direct call, which
// the C compiler can inline). Any other job popped instead is run here.
static inline bool tern_take(tern_scope *sc, tern_job *j) {
    if (tern_nworkers == 1 || !tern_has_work(&tern_deqs[tern_wid])) return false;
    tern_job *p = tern_pop();
    if (p == j) { sc->ran++; return true; }
    if (p) tern_run_popped(sc, p);
    return false;
}

static void *tern_worker(void *arg) {
    tern_wid = (int)(intptr_t)arg;
    int idle = 0;
    for (;;) {
        tern_job *j = tern_pop();
        if (!j) j = tern_steal();
        if (j) { tern_run(j); idle = 0; continue; }
        // Idle: scan again at once at first, then give the core to the OS between scans
        // (sched_yield), so that with more runnable threads than cores the worker running
        // the job everyone waits for gets to run. Then sleep until work is pushed.
        if (++idle < 64) { TERN_RELAX(); continue; }
        if (idle < 300) { sched_yield(); continue; }
        tern_heap_flush(tern_me());                  // going idle: let other threads use our free memory
        pthread_mutex_lock(&tern_mu);
        int64_t gen = tern_wake_gen;
        __atomic_fetch_add(&tern_sleepers, 1, __ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        bool any = false;
        for (int v = 0; v <= tern_nworkers && !any; v++)
            any = __atomic_load_n(&tern_deqs[v].tail, __ATOMIC_SEQ_CST) > __atomic_load_n(&tern_deqs[v].head, __ATOMIC_SEQ_CST);
        if (!any)
            while (tern_wake_gen == gen)
                pthread_cond_wait(&tern_cv, &tern_mu);
        __atomic_fetch_sub(&tern_sleepers, 1, __ATOMIC_SEQ_CST);
        pthread_mutex_unlock(&tern_mu);
        idle = 0;
    }
    return NULL;
}
