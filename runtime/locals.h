// Tern runtime: task-locals (task.local_set / local_get / local_clear).
#ifdef TERN_WITH_ASYNC
static inline uint64_t tern_tl_task(void) { tern_tcb *t = tern_cur(); return t ? tern_ref_bits(t->task_ref) : 0; }
#else
static inline uint64_t tern_tl_task(void) { return 0; }      // (no tasks: one table per thread)
#endif
// ---------------------------------------------------------------- task-locals
// task.local_set / local_get / local_clear: string pairs that belong to the running task
// (request ids, tracing context). They sit in a side table keyed by the task, created on
// a task's first local_set, so a task that never uses them costs nothing. A spawned task
// starts with a copy of its parent's (the strings are shared, not copied), and they're
// freed with the task. Code outside tasks (a `parallel:` block, a thread) has one table
// per thread.
typedef struct tern_tl { struct tern_tl *next; uint64_t task; int n, cap; Str_t **kv; } tern_tl;
#define TERN_TL_SHARDS 64
static struct { int lock; tern_tl *head; } tern_tl_tab[TERN_TL_SHARDS];
static struct { int lock; tern_tl *head; } tern_tl_threads;     // the per-thread tables (for the leak report)
#ifndef TERN_WITH_ASYNC
static int64_t tern_tl_tasks;                  // (declared by async.h with tasks)
TERN_TLS(struct tern_tl *tern_tl_thread;)
#endif
static tern_tl *tern_tl_of(uint64_t task, bool create) {
    tern_tl *e = NULL;
    if (!create && !__atomic_load_n(&tern_tl_tasks, __ATOMIC_ACQUIRE)) return NULL;
    int sh = (int)((task >> 3) % TERN_TL_SHARDS);       // (blocks are 8-byte aligned: skip the zero bits)
    tern_lock(&tern_tl_tab[sh].lock);
    for (e = tern_tl_tab[sh].head; e && e->task != task; e = e->next) {}
    if (!e && create && (e = (tern_tl *)calloc(1, sizeof *e))) {
        e->task = task;
        e->next = tern_tl_tab[sh].head;
        tern_tl_tab[sh].head = e;
        __atomic_fetch_add(&tern_tl_tasks, 1, __ATOMIC_RELEASE);
    }
    tern_unlock(&tern_tl_tab[sh].lock);
    return e;
}
static tern_tl *tern_tl_mine(bool create) {
    uint64_t task = tern_tl_task();
    if (task) return tern_tl_of(task, create);
    if (!tern_tl_thread && create && (tern_tl_thread = (tern_tl *)calloc(1, sizeof(tern_tl)))) {
        tern_lock(&tern_tl_threads.lock);
        tern_tl_thread->next = tern_tl_threads.head;
        tern_tl_threads.head = tern_tl_thread;
        tern_unlock(&tern_tl_threads.lock);
    }
    return tern_tl_thread;
}
static void tern_tl_free(tern_tl *e) {
    for (int i = 0; i < 2 * e->n; i++) rl_s(e->kv[i]);
    free(e->kv);
    free(e);
}
static void tern_tl_put(tern_tl *e, Str_t *key, Str_t *value) {     // borrowed: retained here
    for (int i = 0; i < e->n; i++)
        if (str_eq(e->kv[2 * i], key)) { rt_s(value); rl_s(e->kv[2 * i + 1]); e->kv[2 * i + 1] = value; return; }
    if (e->n == e->cap) {
        int cap = e->cap ? 2 * e->cap : 4;
        Str_t **kv = (Str_t **)realloc(e->kv, (size_t)cap * 2 * sizeof(Str_t *));
        if (!kv) tern_oom();
        e->kv = kv;
        e->cap = cap;
    }
    rt_s(key); rt_s(value);
    e->kv[2 * e->n] = key;
    e->kv[2 * e->n + 1] = value;
    e->n++;
}
// for an error report: the running task's locals as key chr(30) value chr(30) ..., as many
// as fit in cap bytes (a lock-free read: only this task changes its table)
static int tern_tl_snapshot(char *buf, int cap) {
    tern_tl *e = tern_tl_mine(false);
    int n = 0;
    for (int i = 0; e && i < e->n; i++) {
        Str_t *k = e->kv[2 * i], *v = e->kv[2 * i + 1];
        if (n + (int)k->len + (int)v->len + 2 > cap) continue;      // (too big: left out)
        memcpy(buf + n, k->data, k->len); n += (int)k->len; buf[n++] = 30;
        memcpy(buf + n, v->data, v->len); n += (int)v->len; buf[n++] = 30;
    }
    return n;
}
static void tern_task_local_set(Str_t *key, Str_t *value) {
    tern_report_locals = tern_tl_snapshot;
    tern_tl *e = tern_tl_mine(true);
    if (!e) tern_oom();
    tern_tl_put(e, key, value);
}
static Str_t *tern_task_local_get(Str_t *key) {
    tern_tl *e = tern_tl_mine(false);
    for (int i = 0; e && i < e->n; i++)
        if (str_eq(e->kv[2 * i], key)) { rt_s(e->kv[2 * i + 1]); return e->kv[2 * i + 1]; }
    return TERN_EMPTY_STR;
}
static tern_tl *tern_tl_take(uint64_t task) {
    int sh = (int)((task >> 3) % TERN_TL_SHARDS);       // (blocks are 8-byte aligned: skip the zero bits)
    tern_lock(&tern_tl_tab[sh].lock);
    tern_tl **pp = &tern_tl_tab[sh].head, *e;
    while ((e = *pp) && e->task != task) pp = &e->next;
    if (e) { *pp = e->next; __atomic_fetch_sub(&tern_tl_tasks, 1, __ATOMIC_RELEASE); }
    tern_unlock(&tern_tl_tab[sh].lock);
    return e;
}
static void tern_task_local_clear(void) {
    uint64_t task = tern_tl_task();
    tern_tl *e = task ? tern_tl_take(task) : tern_tl_thread;
    if (!task && e) {
        tern_tl_thread = NULL;
        tern_lock(&tern_tl_threads.lock);
        tern_tl **pp = &tern_tl_threads.head;
        while (*pp != e) pp = &(*pp)->next;
        *pp = e->next;
        tern_unlock(&tern_tl_threads.lock);
    }
    if (e) tern_tl_free(e);
}
#ifdef TERN_WITH_ASYNC
// a new task starts with a copy of its spawner's locals
static void tern_tl_inherit(tern_task *child) {
    tern_tl *p = tern_tl_mine(false);
    if (!p || !p->n) return;
    tern_tl *e = tern_tl_of(tern_ref_bits(tern_enc(child)), true);
    if (!e) return;
    for (int i = 0; i < p->n; i++) tern_tl_put(e, p->kv[2 * i], p->kv[2 * i + 1]);
}
#endif
static void tern_tl_forget(uint64_t task) {
    tern_tl *e = tern_tl_take(task);
    if (e) tern_tl_free(e);
}
// The leak report, as the program ends: a string only a task's (or a thread's) locals still
// hold (one main set and never cleared) isn't a leak. (Nothing can be freed here: this runs outside the
// threads whose heaps the strings came from.)
static void tern_tl_count_one(tern_tl *e) {
    for (int i = 0; i < 2 * e->n; i++) {
        Str_t *s = e->kv[i];
        if (s && s != TERN_EMPTY_STR && s->rc >= 0 && (s->rc & TERN_RC_MASK) == 1) tern_n_immortal++;
    }
}
static void tern_tl_count_kept(void) {
    for (int sh = 0; sh < TERN_TL_SHARDS; sh++)
        for (tern_tl *e = tern_tl_tab[sh].head; e; e = e->next) tern_tl_count_one(e);
    for (tern_tl *e = tern_tl_threads.head; e; e = e->next) tern_tl_count_one(e);    // outside any task
}
