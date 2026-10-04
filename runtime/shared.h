// Tern runtime: shared[T] (task.shared) in a program without tasks or channels (no async.h):
// a refcounted cell behind a spinlock. With tasks, async.h has the same functions over a
// lock that lets a waiting task give way. (It's what lets std modules keep a cache in a
// shared cell, like re's DFA states, on targets without tasks: wasm.)
typedef struct tern_obj { int32_t rc; uint32_t kind; } tern_obj;
enum { TERN_OBJ_TASK = 1, TERN_OBJ_CHAN, TERN_OBJ_SHARED };
static void tern_shared_drop(tern_obj *o);
static inline void rt_h(void *o) { if (o) tern_retain(&((tern_obj *)o)->rc); }
static inline void rl_h(void *o) {
    tern_obj *h = (tern_obj *)o;
    if (h && tern_release(&h->rc)) {
        if (h->kind == TERN_OBJ_SHARED) tern_shared_drop(h);
        tern_block_free(h);
    }
}
static inline void *tern_h_check(void *o, const char *what, int line) {
    if (TERN_UNLIKELY((char *)o == tern_base || o == NULL)) {
        char m[96];
        snprintf(m, sizeof m, "used a %s that was never set", what);
        tern_panic(line, m);
    }
    return o;
}
typedef struct { uint32_t size; void (*rt)(void *slot); void (*rl)(void *slot); } tern_ty;
typedef struct tern_shared {
    tern_obj h;
    int lock;
    uintptr_t owner;                   // who holds it (to catch a use inside its own update)
    const tern_ty *ty;
    _Alignas(16) char val[];
} tern_shared;
static void tern_shared_drop(tern_obj *o) {
    tern_shared *s = (tern_shared *)o;
    if (s->ty->rl) s->ty->rl(s->val);
}
static inline uintptr_t tern_shared_me(void) {
#ifdef TERN_NO_THREADS
    return 1;
#else
    return (uintptr_t)pthread_self();
#endif
}
// take the cell's lock; using it inside its own update would wait forever: an error instead
static void tern_shared_take(tern_shared *s, int line) {
    uintptr_t me = tern_shared_me();
    if (TERN_UNLIKELY(__atomic_load_n(&s->lock, __ATOMIC_RELAXED) && __atomic_load_n(&s->owner, __ATOMIC_RELAXED) == me))
        tern_panic(line, "a shared value was used inside its own update (the update holds it until it returns)");
    tern_lock(&s->lock);
    __atomic_store_n(&s->owner, me, __ATOMIC_RELAXED);
}
static inline void tern_shared_give(tern_shared *s) {
    __atomic_store_n(&s->owner, 0, __ATOMIC_RELAXED);
    tern_unlock(&s->lock);
}
static tern_shared *tern_shared_new(void *v, const tern_ty *ty) {     // v: owned
    tern_shared *s = (tern_shared *)tern_block_new(sizeof(tern_shared) + ((ty->size + 15) & ~(size_t)15), 0);
    memset((char *)s + sizeof(tern_hdr), 0, sizeof(tern_shared) - sizeof(tern_hdr));
    s->h.kind = TERN_OBJ_SHARED;
    s->ty = ty;
    memcpy(s->val, v, ty->size);
    return s;
}
static void tern_shared_get(tern_shared *s, void *out, int line) {
    tern_h_check(s, "shared value", line);
    tern_shared_take(s, line);
    memcpy(out, s->val, s->ty->size);
    if (s->ty->rt) s->ty->rt(out);
    tern_shared_give(s);
}
static void tern_shared_set(tern_shared *s, void *v, int line) {    // v: owned
    tern_h_check(s, "shared value", line);
    char old[s->ty->size];
    tern_shared_take(s, line);
    memcpy(old, s->val, s->ty->size);
    memcpy(s->val, v, s->ty->size);
    tern_shared_give(s);
    if (s->ty->rl) s->ty->rl(old);
}
static void *tern_shared_lock(tern_shared *s, int line) {
    tern_h_check(s, "shared value", line);
    tern_shared_take(s, line);
    return s->val;
}
static void tern_shared_unlock(tern_shared *s) { tern_shared_give(s); }
