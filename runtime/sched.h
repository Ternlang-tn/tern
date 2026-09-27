// Tern runtime: the work-stealing scheduler behind `parallel:`.
// ---------------------------------------------------------------- scheduler
// Each worker owns a deque: it pushes/pops at the tail (LIFO, cache-hot),
// idle workers steal from the head (FIFO, oldest = biggest work).
// A parallel block started inside a web request is "catching": a runtime error in any
// of its tasks is recorded here and re-raised by the waiting thread once all tasks
// finish (so no task is left using the block's stack frame).
typedef struct tern_scope { int64_t pending; int catching; volatile int failed; char *msg; } tern_scope;
typedef void (*tern_fn)(void *env, int64_t lo, int64_t hi);
typedef struct tern_job { tern_fn fn; void *env; int64_t lo, hi; tern_scope *sc; } tern_job;

#define TERN_DEQ 8192
#define TERN_MAX_CHUNKS 256
typedef struct {
    int lock;
    int64_t head, tail;
    tern_job *buf[TERN_DEQ];
    char pad[64];
} tern_deque;

static int tern_nworkers = 1;
static tern_deque *tern_deqs;
static __thread int tern_wid = 0;
static __thread uint32_t tern_rng = 0x9e3779b9u;
static int64_t tern_queued;
static int tern_sleepers;
static int tern_started;
static pthread_mutex_t tern_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tern_cv = PTHREAD_COND_INITIALIZER;

static inline void tern_lock(int *l) {
    while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(l, __ATOMIC_RELAXED)) TERN_RELAX();
}
static inline void tern_unlock(int *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

static bool tern_push(tern_job *j) {
    tern_deque *d = &tern_deqs[tern_wid];
    tern_lock(&d->lock);
    int64_t h = d->head, t = d->tail;
    if (t - h >= TERN_DEQ) { tern_unlock(&d->lock); return false; }
    d->buf[t % TERN_DEQ] = j;
    __atomic_store_n(&d->tail, t + 1, __ATOMIC_RELAXED);
    tern_unlock(&d->lock);
    __atomic_fetch_add(&tern_queued, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&tern_sleepers, __ATOMIC_SEQ_CST) > 0) {
        pthread_mutex_lock(&tern_mu);
        pthread_cond_signal(&tern_cv);
        pthread_mutex_unlock(&tern_mu);
    }
    return true;
}

static tern_job *tern_pop(void) {
    tern_deque *d = &tern_deqs[tern_wid];
    if (__atomic_load_n(&d->tail, __ATOMIC_RELAXED) == __atomic_load_n(&d->head, __ATOMIC_RELAXED))
        return NULL;
    tern_job *j = NULL;
    tern_lock(&d->lock);
    if (d->tail > d->head) {
        int64_t t = d->tail - 1;
        j = d->buf[t % TERN_DEQ];
        __atomic_store_n(&d->tail, t, __ATOMIC_RELAXED);
    }
    tern_unlock(&d->lock);
    if (j) __atomic_fetch_sub(&tern_queued, 1, __ATOMIC_SEQ_CST);
    return j;
}

static tern_job *tern_steal(void) {
    int n = tern_nworkers;
    tern_rng ^= tern_rng << 13; tern_rng ^= tern_rng >> 17; tern_rng ^= tern_rng << 5;
    int start = (int)(tern_rng % (uint32_t)n);
    for (int k = 0; k < n; k++) {
        int v = (start + k) % n;
        if (v == tern_wid) continue;
        tern_deque *d = &tern_deqs[v];
        if (__atomic_load_n(&d->tail, __ATOMIC_RELAXED) == __atomic_load_n(&d->head, __ATOMIC_RELAXED))
            continue;
        tern_job *j = NULL;
        tern_lock(&d->lock);
        if (d->tail > d->head) {
            j = d->buf[d->head % TERN_DEQ];
            __atomic_store_n(&d->head, d->head + 1, __ATOMIC_RELAXED);
        }
        tern_unlock(&d->lock);
        if (j) { __atomic_fetch_sub(&tern_queued, 1, __ATOMIC_SEQ_CST); return j; }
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
    __atomic_fetch_sub(&j->sc->pending, 1, __ATOMIC_ACQ_REL);
}

static void *tern_worker(void *arg) {
    tern_wid = (int)(intptr_t)arg;
    tern_rng = 0x9e3779b9u * (uint32_t)(tern_wid + 1);
    int idle = 0;
    for (;;) {
        tern_job *j = tern_pop();
        if (!j) j = tern_steal();
        if (j) { tern_run(j); idle = 0; continue; }
        if (++idle < 4000) { TERN_RELAX(); continue; }
        if (idle == 4000) tern_heap_flush(tern_me());  // going idle: let other threads use our free memory
        pthread_mutex_lock(&tern_mu);
        __atomic_fetch_add(&tern_sleepers, 1, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&tern_queued, __ATOMIC_SEQ_CST) == 0)
            pthread_cond_wait(&tern_cv, &tern_mu);
        __atomic_fetch_sub(&tern_sleepers, 1, __ATOMIC_SEQ_CST);
        pthread_mutex_unlock(&tern_mu);
        idle = 0;
    }
    return NULL;
}
