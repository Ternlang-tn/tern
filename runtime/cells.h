// Tern runtime: task.atomic and task.shared_map: shared state without task locks.
//
// shared[T] (async.h) holds any value, and every get / update takes a lock that parks
// tasks: right for a struct that must change as a whole, but a hot counter or cache read by
// every request then hands a lock between cores on each access. These two cover the common
// cases with no task lock at all:
//   task.atomic(v): an int changed by atomic instructions (a 64-byte cell of its own, so two
//     busy counters don't share a cache line).
//   task.shared_map(): str -> str (and a per-key int for counting), in 64 shards, each an
//     open-addressing table behind a mutex held for one lookup.
// Each is a shared[int] (a refcounted handle, shared by its copies) holding a pointer to the
// cell or table, whose type descriptor frees it: the last copy dropped frees it, like a
// channel. (They used to live until the program ended, and a cache that started again with a
// new map leaked the old one whole: a server grew 1.8 GB in hours.)
#include <pthread.h>
#if defined(TERN_WITH_ASYNC) || defined(TERN_WITH_SHARED)   // (any program using them has shared[int])

static inline int64_t tern_cell_ptr(tern_shared *s) { return *(int64_t *)(void *)s->val; }
static void tern_atomic_rl(void *slot) { free((void *)(intptr_t)*(int64_t *)slot); }
static const tern_ty tern_atomic_ty = { 8, NULL, tern_atomic_rl };
static tern_shared *tern_atomic_new(int64_t v) {
    int64_t *cell = (int64_t *)aligned_alloc(64, 64);
    if (!cell) tern_oom();
    __atomic_store_n(cell, v, __ATOMIC_RELEASE);
    int64_t p = (int64_t)(intptr_t)cell;
    return tern_shared_new(&p, &tern_atomic_ty);
}
static inline int64_t *tern_atomic_cell(tern_shared *h) {
    if (TERN_UNLIKELY(!h || (char *)h == tern_base)) tern_panic(0, "task.Atomic: not made with task.atomic(v)");
    return (int64_t *)(intptr_t)tern_cell_ptr(h);
}
static int64_t tern_atomic_get(tern_shared *h) { return __atomic_load_n(tern_atomic_cell(h), __ATOMIC_ACQUIRE); }
static void tern_atomic_set(tern_shared *h, int64_t v) { __atomic_store_n(tern_atomic_cell(h), v, __ATOMIC_RELEASE); }
static int64_t tern_atomic_add(tern_shared *h, int64_t d) { return __atomic_add_fetch(tern_atomic_cell(h), d, __ATOMIC_ACQ_REL); }
static bool tern_atomic_cas(tern_shared *h, int64_t old, int64_t v) {
    return __atomic_compare_exchange_n(tern_atomic_cell(h), &old, v, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

#define TERN_SMAP_SHARDS 64
typedef struct {
    uint64_t hash;                   // 0: empty; 1: removed
    char *key, *val;                 // malloc'd
    uint32_t klen, vlen;
    int64_t n;                       // the key's int (m.add / m.get_int)
} tern_smap_ent;
typedef struct {
    pthread_mutex_t mu;
    tern_smap_ent *e;
    uint32_t cap, used, live;        // used counts removed slots too (they slow lookups)
    char pad[64];
} tern_smap_shard;
typedef struct { tern_smap_shard s[TERN_SMAP_SHARDS]; int64_t live; } tern_smap;

// the last copy is gone: every key and value and the tables (the map itself is the shared
// cell's value: no pointer to follow on each lookup)
static void tern_smap_rl(void *slot) {
    tern_smap *m = (tern_smap *)slot;
    for (int i = 0; i < TERN_SMAP_SHARDS; i++) {
        tern_smap_shard *s = &m->s[i];
        for (uint32_t j = 0; j < s->cap; j++)
            if (s->e[j].hash >= 2) { free(s->e[j].key); free(s->e[j].val); }
        free(s->e);
        pthread_mutex_destroy(&s->mu);
    }
}
static const tern_ty tern_smap_ty = { sizeof(tern_smap), NULL, tern_smap_rl };
static tern_shared *tern_smap_new(void) {
    tern_smap *z = (tern_smap *)calloc(1, sizeof *z);     // (zeroed, copied in, then set up in place)
    if (!z) tern_oom();
    tern_shared *h = tern_shared_new(z, &tern_smap_ty);
    free(z);
    tern_smap *m = (tern_smap *)(void *)h->val;
    for (int i = 0; i < TERN_SMAP_SHARDS; i++) pthread_mutex_init(&m->s[i].mu, NULL);
    return h;
}
static inline tern_smap *tern_smap_of(tern_shared *h) {
    if (TERN_UNLIKELY(!h || (char *)h == tern_base)) tern_panic(0, "task.SharedMap: not made with task.shared_map()");
    return (tern_smap *)(void *)h->val;
}
static uint64_t tern_smap_hash(const Str_t *k) {
    uint64_t x = 1469598103934665603ULL;                  // FNV-1a, then a mix
    for (uint32_t i = 0; i < k->len; i++) x = (x ^ (uint8_t)k->data[i]) * 1099511628211ULL;
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33;
    return x < 2 ? x + 2 : x;
}
// the slot for k in shard s (hash h): its entry, or the empty slot where it would go
static tern_smap_ent *tern_smap_find(tern_smap_shard *s, const Str_t *k, uint64_t h) {
    uint32_t mask = s->cap - 1, i = (uint32_t)(h >> 6) & mask;
    tern_smap_ent *tomb = NULL;
    for (;;) {
        tern_smap_ent *e = &s->e[i];
        if (e->hash == 0) return tomb ? tomb : e;
        if (e->hash == 1) { if (!tomb) tomb = e; }
        else if (e->hash == h && e->klen == k->len && memcmp(e->key, k->data, k->len) == 0) return e;
        i = (i + 1) & mask;
    }
}
static void tern_smap_grow(tern_smap_shard *s) {
    uint32_t oc = s->cap, nc = oc ? (s->live * 2 >= oc ? oc * 2 : oc) : 16;
    tern_smap_ent *old = s->e;
    s->e = (tern_smap_ent *)calloc(nc, sizeof *s->e);
    if (!s->e) tern_oom();
    s->cap = nc; s->used = s->live;
    for (uint32_t i = 0; i < oc; i++) {
        if (old[i].hash < 2) continue;
        uint32_t j = (uint32_t)(old[i].hash >> 6) & (nc - 1);
        while (s->e[j].hash) j = (j + 1) & (nc - 1);
        s->e[j] = old[i];
    }
    free(old);
}
// k's entry, made if missing (with an empty value); shard locked by the caller
static tern_smap_ent *tern_smap_slot(tern_smap *m, tern_smap_shard *s, const Str_t *k, uint64_t h) {
    if (s->cap == 0 || (s->used + 1) * 4 > s->cap * 3) tern_smap_grow(s);
    tern_smap_ent *e = tern_smap_find(s, k, h);
    if (e->hash >= 2) return e;
    if (e->hash == 0) s->used++;
    e->hash = h;
    e->key = (char *)malloc(k->len + 1);
    if (!e->key) tern_oom();
    memcpy(e->key, k->data, k->len);
    e->klen = k->len;
    e->val = NULL; e->vlen = 0; e->n = 0;
    s->live++;
    __atomic_add_fetch(&m->live, 1, __ATOMIC_RELAXED);
    return e;
}
#define TERN_SMAP_LOCK(m, k, h, s) \
    tern_smap *m = tern_smap_of(mh); uint64_t h = tern_smap_hash(k); \
    tern_smap_shard *s = &m->s[h & (TERN_SMAP_SHARDS - 1)]; pthread_mutex_lock(&s->mu)

static void tern_smap_put(tern_shared *mh, const Str_t *k, const Str_t *v) {
    char *copy = (char *)malloc(v->len + 1);        // (outside the lock)
    if (!copy) tern_oom();
    memcpy(copy, v->data, v->len);
    TERN_SMAP_LOCK(m, k, h, s);
    tern_smap_ent *e = tern_smap_slot(m, s, k, h);
    char *old = e->val;
    e->val = copy; e->vlen = v->len;
    pthread_mutex_unlock(&s->mu);
    free(old);
}
static Str_t *tern_smap_get_or(tern_shared *mh, const Str_t *k, const Str_t *dflt) {
    TERN_SMAP_LOCK(m, k, h, s);
    tern_smap_ent *e = s->cap ? tern_smap_find(s, k, h) : NULL;
    Str_t *out;
    if (e && e->hash >= 2 && e->val) out = str_from(e->val, e->vlen);
    else { out = (Str_t *)dflt; rt_s(out); }
    pthread_mutex_unlock(&s->mu);
    return out;
}
static bool tern_smap_has(tern_shared *mh, const Str_t *k) {
    TERN_SMAP_LOCK(m, k, h, s);
    tern_smap_ent *e = s->cap ? tern_smap_find(s, k, h) : NULL;
    bool r = e && e->hash >= 2;
    pthread_mutex_unlock(&s->mu);
    return r;
}
static bool tern_smap_remove(tern_shared *mh, const Str_t *k) {
    TERN_SMAP_LOCK(m, k, h, s);
    tern_smap_ent *e = s->cap ? tern_smap_find(s, k, h) : NULL;
    char *key = NULL, *val = NULL;
    bool r = e && e->hash >= 2;
    if (r) {
        key = e->key; val = e->val;
        e->hash = 1; e->key = e->val = NULL;
        s->live--;
        __atomic_sub_fetch(&m->live, 1, __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&s->mu);
    free(key); free(val);
    return r;
}
static int64_t tern_smap_len(tern_shared *mh) { return __atomic_load_n(&tern_smap_of(mh)->live, __ATOMIC_RELAXED); }
static int64_t tern_smap_add(tern_shared *mh, const Str_t *k, int64_t d) {
    TERN_SMAP_LOCK(m, k, h, s);
    tern_smap_ent *e = tern_smap_slot(m, s, k, h);
    int64_t r = e->n += d;
    pthread_mutex_unlock(&s->mu);
    return r;
}
static int64_t tern_smap_get_int(tern_shared *mh, const Str_t *k) {
    TERN_SMAP_LOCK(m, k, h, s);
    tern_smap_ent *e = s->cap ? tern_smap_find(s, k, h) : NULL;
    int64_t r = e && e->hash >= 2 ? e->n : 0;
    pthread_mutex_unlock(&s->mu);
    return r;
}
#undef TERN_SMAP_LOCK
#endif

// ---- lazy constants (`const X = f()`, codegen gen_lazy): computed on first use, once
// who is computing one (a task, or a thread outside tasks): a const whose value needs itself
// is reported instead of waiting forever
static inline uintptr_t tern_lazy_me(void) {
    uint64_t t = tern_cur_task_id();
#ifdef TERN_NO_THREADS
    return t ? (uintptr_t)t << 1 : 1;
#else
    return t ? (uintptr_t)t << 1 : ((uintptr_t)pthread_self() | 1);
#endif
}
// another task or thread is computing it: wait (letting other tasks run) until it's there
__attribute__((noinline, cold)) static void tern_lazy_wait(int32_t *st) {
    while (__atomic_load_n(st, __ATOMIC_ACQUIRE) != 2) {
#ifdef TERN_WITH_ASYNC
        tern_yield();
#elif !defined(TERN_NO_THREADS)
        sched_yield();
#endif
    }
}
#ifdef TERN_WITH_STATS
// (TERN_STATS builds free everything at the end to count leaks: the values too)
static void (*tern_lazy_drops[1024])(void);
static int tern_nlazy_drops, tern_lazy_lock;
static void tern_lazy_keep(void (*drop)(void)) {
    tern_lock(&tern_lazy_lock);
    if (tern_nlazy_drops < 1024) tern_lazy_drops[tern_nlazy_drops++] = drop;
    tern_unlock(&tern_lazy_lock);
}
static void tern_lazy_drop_all(void) {
    for (int i = 0; i < tern_nlazy_drops; i++) tern_lazy_drops[i]();
    tern_nlazy_drops = 0;
}
// (at the end of main's thread: releasing needs a Tern stack, which tern_finish isn't on)
#define TERN_LAZY_DROP() tern_lazy_drop_all()
#else
#define TERN_LAZY_DROP() ((void)0)
#endif
