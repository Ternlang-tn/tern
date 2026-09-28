// Tern runtime: tasks (green threads), channels, shared cells, timers, and the I/O poller.
// ---------------------------------------------------------------- tasks
// `task.spawn(f)` runs f as a task. Code in a task looks blocking (ch.recv(),
// conn.read(), time.sleep()), but only the task waits: its worker thread switches to
// another task. There's one worker per core, each with its own run queue, timer heap,
// and kqueue/epoll instance.
//
// - Copied stacks. A worker runs its tasks on one big shared stack (a 64MB Tern stack
//   slot, so the heap is found from the stack as everywhere else). When a task waits and
//   another one needs the stack, the waiting task's frames are copied aside: only the
//   bytes in use, typically well under 1KB. So a waiting task costs about as much memory
//   as a Rust future, yet every task can recurse 64MB deep, and there's no per-task
//   stack to map, protect, or grow. A task that's resumed before anything else ran on
//   the stack isn't copied at all.
// - A task stays on the worker that first runs it (its frames live at that worker's
//   stack addresses). Tasks that haven't started yet are just a closure, and idle
//   workers steal those, so a burst of spawns spreads over every core.
// - A task[T] handle is small (a closure and a result slot); the running state (saved
//   registers, the stack copy, the current wait) is pooled per worker and recycled when
//   the task ends.
// - Waking is by token: every wait gets a fresh token, and whoever completes the wait
//   (a channel, a timer, the poller) claims it with one compare-and-swap. So timeouts
//   and wake-ups can race without double wake-ups, and a waker never touches a task
//   that has moved on.
// - Nothing outside a task points into its frames while it waits (its wait record and
//   the value being handed over live in its pooled state), which is what makes copying
//   them safe. Inside a `parallel:` block, other threads do point into the frames, so
//   code there waits like a thread instead of switching tasks (tern_scope_depth).
// - main() is a task too, on the program's own stack; worker 0's scheduler gets a stack
//   of its own. The program ends when main returns (like Go and tokio).
#if defined(TERN_NO_THREADS) || defined(__wasm__)
#error "tasks need threads (not available on wasm)"
#endif
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <signal.h>
#include <poll.h>
#include <stddef.h>
#ifdef __APPLE__
#include <sys/event.h>
#else
#include <sys/epoll.h>
#include <sys/eventfd.h>
#endif

// ---------------------------------------------------------------- handles
// chan[T], task[T], and shared[T] are refcounted blocks with a destructor, like
// closures: copying one shares the same channel / task / cell.
// The header is the usual 8 bytes; `kind` says which destructor to run.
typedef struct tern_obj { int32_t rc; uint32_t kind; } tern_obj;
enum { TERN_OBJ_TASK = 1, TERN_OBJ_CHAN, TERN_OBJ_SHARED };
static void tern_task_drop(tern_obj *o);
static void tern_chan_drop(tern_obj *o);
static void tern_shared_drop(tern_obj *o);
static inline void rt_h(void *o) { if (o) tern_retain(&((tern_obj *)o)->rc); }
static inline void rl_h(void *o) {
    tern_obj *h = (tern_obj *)o;
    if (h && tern_release(&h->rc)) {
        switch (h->kind) {
        case TERN_OBJ_TASK: tern_task_drop(h); break;
        case TERN_OBJ_CHAN: tern_chan_drop(h); break;
        case TERN_OBJ_SHARED: tern_shared_drop(h); break;
        }
        tern_block_free(h);
    }
}
// a byte-sized spinlock (a task handle packs its lock with its flags)
static inline void tern_block_lock(uint8_t *l) {
    while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(l, __ATOMIC_RELAXED)) TERN_RELAX();
}
static inline void tern_block_unlock(uint8_t *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }
static inline void *tern_h_check(void *o, const char *what, int line) {
    if (TERN_UNLIKELY((char *)o == tern_base || o == NULL)) {
        char m[96];
        snprintf(m, sizeof m, "used a %s that was never set", what);
        tern_panic(line, m);
    }
    return o;
}
// How the runtime moves values of one Tern type around: byte size, retain, release.
typedef struct { uint32_t size; void (*rt)(void *slot); void (*rl)(void *slot); } tern_ty;

// A spinlock for short critical sections that many cores may hit at once: it backs
// off (and eventually yields the CPU) instead of hammering the cache line.
static inline void tern_alock(int *l) {
    if (TERN_LIKELY(!__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE))) return;
    for (int spins = 1;; spins++) {
        int n = spins < 8 ? 1 << spins : 256;
        while (__atomic_load_n(l, __ATOMIC_RELAXED)) {
            for (int i = 0; i < n; i++) TERN_RELAX();
            if (spins > 64) sched_yield();
        }
        if (!__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) return;
    }
}
static inline void tern_aunlock(int *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

// ---------------------------------------------------------------- context switch
// tern_ctx_swap(&save, to): saves the callee-saved registers on the current stack,
// stores the stack pointer in *save, and resumes the stack `to` was saved from. A new
// task's stack is set up so that the swap "returns" into tern_ctx_start, which calls
// the function in a callee-saved register with its argument.
#ifdef __APPLE__
#define TERN_ASYM(n) "_" n
#define TERN_AHIDE(n) ".private_extern _" n "\n"
#else
#define TERN_ASYM(n) n
#define TERN_AHIDE(n) ".hidden " n "\n.type " n ",@function\n"
#endif
#if defined(__aarch64__)
__asm__(".text\n.p2align 4\n.globl " TERN_ASYM("tern_ctx_swap") "\n" TERN_AHIDE("tern_ctx_swap")
        TERN_ASYM("tern_ctx_swap") ":\n"
        "sub sp, sp, #160\n"
        "stp x19, x20, [sp, #0]\n stp x21, x22, [sp, #16]\n stp x23, x24, [sp, #32]\n"
        "stp x25, x26, [sp, #48]\n stp x27, x28, [sp, #64]\n stp x29, x30, [sp, #80]\n"
        "stp d8, d9, [sp, #96]\n stp d10, d11, [sp, #112]\n stp d12, d13, [sp, #128]\n stp d14, d15, [sp, #144]\n"
        "mov x2, sp\n str x2, [x0]\n mov sp, x1\n"
        "ldp x19, x20, [sp, #0]\n ldp x21, x22, [sp, #16]\n ldp x23, x24, [sp, #32]\n"
        "ldp x25, x26, [sp, #48]\n ldp x27, x28, [sp, #64]\n ldp x29, x30, [sp, #80]\n"
        "ldp d8, d9, [sp, #96]\n ldp d10, d11, [sp, #112]\n ldp d12, d13, [sp, #128]\n ldp d14, d15, [sp, #144]\n"
        "add sp, sp, #160\n ret\n"
        ".globl " TERN_ASYM("tern_ctx_start") "\n" TERN_AHIDE("tern_ctx_start")
        TERN_ASYM("tern_ctx_start") ":\n mov x0, x19\n blr x20\n brk #0\n");
#define TERN_CTX_FRAME 160
#elif defined(__x86_64__)
__asm__(".text\n.p2align 4\n.globl " TERN_ASYM("tern_ctx_swap") "\n" TERN_AHIDE("tern_ctx_swap")
        TERN_ASYM("tern_ctx_swap") ":\n"
        "pushq %rbp\n pushq %rbx\n pushq %r12\n pushq %r13\n pushq %r14\n pushq %r15\n"
        "subq $16, %rsp\n stmxcsr (%rsp)\n fnstcw 4(%rsp)\n"
        "movq %rsp, (%rdi)\n movq %rsi, %rsp\n"
        "ldmxcsr (%rsp)\n fldcw 4(%rsp)\n addq $16, %rsp\n"
        "popq %r15\n popq %r14\n popq %r13\n popq %r12\n popq %rbx\n popq %rbp\n ret\n"
        ".globl " TERN_ASYM("tern_ctx_start") "\n" TERN_AHIDE("tern_ctx_start")
        TERN_ASYM("tern_ctx_start") ":\n movq %rbx, %rdi\n callq *%r12\n ud2\n");
#define TERN_CTX_FRAME 88
#else
#error "tasks: unsupported CPU (need arm64 or x86-64)"
#endif
extern void tern_ctx_swap(void **save, void *to) __asm__(TERN_ASYM("tern_ctx_swap"));
extern void tern_ctx_start(void) __asm__(TERN_ASYM("tern_ctx_start"));

// A fresh stack (top 16-aligned) whose first swap enters fn(arg).
static void *tern_ctx_new(char *top, void (*fn)(void *), void *arg) {
    top = (char *)((uintptr_t)top & ~(uintptr_t)15);
    uint64_t *f = (uint64_t *)(top - TERN_CTX_FRAME);
    memset(f, 0, TERN_CTX_FRAME);
#if defined(__aarch64__)
    f[0] = (uint64_t)(uintptr_t)arg;               // x19
    f[1] = (uint64_t)(uintptr_t)fn;                // x20
    f[11] = (uint64_t)(uintptr_t)tern_ctx_start;   // x30
#else
    ((uint32_t *)f)[0] = 0x1F80;                   // mxcsr
    ((uint16_t *)f)[2] = 0x037F;                   // x87 control word
    f[5] = (uint64_t)(uintptr_t)fn;                // r12
    f[6] = (uint64_t)(uintptr_t)arg;               // rbx
    f[8] = (uint64_t)(uintptr_t)tern_ctx_start;    // return address (after it, rsp is 16-aligned)
#endif
    return f;
}

// ---------------------------------------------------------------- tasks and workers
enum { TERN_S_READY = 1, TERN_S_RUNNING, TERN_S_PARKING, TERN_S_NOTIFIED, TERN_S_PARKED, TERN_S_DONE };
typedef struct tern_tcb tern_tcb;
typedef struct tern_twait { pthread_mutex_t mu; pthread_cond_t cv; uint64_t token; int done; } tern_twait;
// One wait: a task's (in its tcb) or an OS thread's (on its stack; threads don't move).
typedef struct tern_waiter {
    struct tern_waiter *next;
    tern_tcb *t;              // NULL: an OS thread (tw)
    tern_twait *tw;
    uint64_t token;
    void *slot;               // the value being sent / where the value received goes
    int ok;
    bool linked;
    _Alignas(16) char xfer[16];   // a task's value in flight (bigger ones: malloc)
} tern_waiter;

// task[T]: the handle. Before the task starts it holds the closure; after it ends,
// the result (or the runtime error that ended it).
typedef struct tern_task {
    tern_obj h;
    uint8_t done;
    bool failed, joined, cancelled, is_main;
    bool quiet;               // spawned while a web request was handled: its failure doesn't end the program
    uint8_t lock;
    uint8_t started;
    tern_waiter *joiners;
    const tern_ty *rty;
    tern_tcb *tcb;            // while it runs
    union {
        struct { tern_fnv *fn; void (*run)(tern_fnv *, void *); } f;   // not started
        char *err;                                           // failed
        char result[16];                                     // (or more: sized by rty)
    } u;
} tern_task;
// (before it starts, a task's `tcb` field links the not-started queue instead)
#define TERN_FNEXT(t) (*(tern_task **)&(t)->tcb)
#define TERN_TASK_HEAD offsetof(tern_task, u)

// A running task's state, pooled per worker.
struct tern_frame_tmpl;
#define TERN_INLINE_WORDS 2
// (Packed: a million waiting tasks means a million of these. The task handle and the
// closure are Tern heap blocks, so they're kept as 32-bit compressed references.)
struct tern_tcb {
    void *sp;                 // saved stack pointer while switched out
    tern_tcb *next;           // run-queue link
    struct tern_frame_tmpl *tmpl;   // the template its frames are stored against (NULL: a plain copy)
    uint64_t *saved;          // its frames off the shared stack: a plain copy, or the words the
                              // template doesn't predict (unless they fit in `inl`)
    uint32_t token;           // the current wait's token (0: not waiting)
    uint32_t seq;             // last token handed out
    uint32_t task_ref;        // its task[T] handle (compressed)
    uint32_t fn_ref;          // its closure while it runs (compressed; 0: none)
    int32_t timer_idx;        // position in the worker's timer heap, or -1
    uint32_t saved_len;       // bytes of frames
    uint32_t saved_cap;       // words `saved` can hold
    uint8_t wid;              // its worker
    uint8_t state;
    bool own_stack;           // main: runs on its own stack (never copied)
    bool in_inl;              // its stored frame words are in `inl` (not `saved`)
    uint64_t inl[TERN_INLINE_WORDS];   // a bitmap word and the exceptions, when few
};
#define TERN_TW(t) (&tern_workers[(t)->wid])
#define TERN_TT(t) ((tern_task *)tern_dec((t)->task_ref))
#define TERN_TF(t) ((t)->fn_ref ? (tern_fnv *)tern_dec((t)->fn_ref) : (tern_fnv *)NULL)
// (A task that waits on a channel, a lock, or a join borrows a tern_waiter from its
// worker's pool for the wait; a sleeping or socket-waiting task needs none. Its catch
// point is its worker's fail_jb, not a jmp_buf of its own. Both keep waiting tasks small.)

typedef struct { int64_t when; tern_tcb *t; } tern_timer;

typedef struct tern_aw {
    int id;
    tern_tcb *cur;
    void *sched_sp;
    char *rs_top;                      // the shared task stack
    char *sched_top;                   // the scheduler's stack (the bottom of the same slot)
    tern_tcb *rs_owner;                // whose frames are on it (maybe waiting)
    tern_tcb *lifo;                    // just woken on this worker: runs next
    tern_tcb *rh, *rtl;                // ready queue (owner only)
    int in_lock; tern_tcb *ih, *itl;   // woken from other threads
    tern_task *fnext;                  // spawned here, runs next here (not stolen at once)
    uint64_t fnext_tick;
    tern_task *fnext_seen;             // a thief saw fnext waiting (the next look may take it)
    // spawned here, not started: a ring only this worker pushes to (a plain store), from
    // which it and idle workers take with a compare-and-swap (thieves take half at once)
    uint32_t sq_head, sq_tail;
    tern_task *sq[256];
    // spawned from other threads, or overflowing the ring: a locked list
    int fr_lock; tern_task *fh, *ftl; int64_t nfresh;
    int pfd;                           // kqueue / epoll
#ifndef __APPLE__
    int efd;                           // eventfd for wake-ups
#endif
    int sleeping, notified;
    tern_timer *timers; int ntimers, ctimers;
    tern_tcb *tcb_pool; int ntcb, ntcb_total;
    tern_waiter *wpool;                // free wait records
    struct tern_frame_tmpl *tmpls[64]; // frame templates, by frame size (see tern_evict)
    size_t tmpl_bytes;                 // (capped at 1MB per worker)
    int nevicted;                      // tasks whose frames are copied aside right now
    int started;                       // its thread is running (workers start when first needed)
    int has_fds;                       // sockets were registered with its poller (else polling can wait for sleep)
    struct tern_chan *defer;           // senders to wake before the running task waits (see tern_chan_recv_ex)
    tern_jmp_buf fail_jb;              // where a runtime error in a task lands (in tern_arun)
    uint64_t tick;
    // for deadlock detection (each written only by this worker's thread; see tern_deadlock_check)
    int64_t nspawned, nfinished;       // tasks spawned here / finished here
    int64_t nruns;                     // times a task was run here (progress)
    int64_t nblk[4];                   // tasks here waiting, with no timeout, on each TERN_BLK_ kind
    int64_t dl_runs;                   // progress seen at the last check (-1: none)
    char pad[64];
} tern_aw;

static tern_aw *tern_workers;
static int tern_nw;                    // number of async workers
static __thread tern_aw *tern_w;       // this thread's worker (NULL on other threads)
static __thread int tern_scope_depth;  // inside a `parallel:` block: wait like a thread
static int tern_async_on;
static int tern_main_worker0;          // main() runs as a task on worker 0 (tern_async_main)
static int tern_idle_workers;
static int tern_searching;             // idle workers looking for work (at most half: see tern_sched_loop)
static int tern_rr;
static int64_t tern_nspawned_ext;      // tasks spawned outside any worker thread
enum { TERN_BLK_RECV, TERN_BLK_SEND, TERN_BLK_JOIN, TERN_BLK_SHARED, TERN_BLK_NONE = -1 };
static int tern_main_blk = TERN_BLK_NONE;   // what main waits for (while it does)
#define TERN_BUMP(x, d) __atomic_store_n(&(x), (x) + (d), __ATOMIC_RELAXED)

static inline tern_tcb *tern_cur(void) {
    tern_aw *w = tern_w;
    return w && !tern_scope_depth ? w->cur : NULL;
}
static inline int64_t tern_mono_ns(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
static void tern_defer_flush(tern_aw *w);
#define TERN_SCOPE_ENTER() ((tern_w && tern_w->defer ? tern_defer_flush(tern_w) : (void)0), tern_scope_depth++)
#define TERN_SCOPE_EXIT() (tern_scope_depth--)

// ---- stacks: 64MB slots with a heap at the bottom (see tern_stack_attr)
static char *tern_slot_new(void) {
    size_t sz = TERN_STACK;
    char *p = (char *)mmap(NULL, 2 * sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) tern_oom();
    char *a = (char *)(((uintptr_t)p + sz - 1) & ~(uintptr_t)(sz - 1));
    if (a > p) munmap(p, (size_t)(a - p));
    munmap(a + sz, (size_t)(p + 2 * sz - (a + sz)));
#ifdef MADV_NOHUGEPAGE
    madvise(a, sz, MADV_NOHUGEPAGE);           // (a 2MB huge page per stack would inflate memory use)
#endif
    size_t page = (size_t)getpagesize();
    mprotect(a + TERN_STACK_GUARD - page, page, PROT_NONE);
    return a;
}
// the top of a new stack for tasks or a scheduler
// A worker's stacks: one 64MB region (a Tern stack slot: the heap at the bottom) holding
// the scheduler's stack just above the heap, a guard page, then the tasks' shared stack
// up to the top. One slot per worker, not two: fewer pages touched per thread.
#define TERN_SCHED_STACK ((size_t)256 << 10)
static char *tern_run_stack_new(char **sched_top) {
    size_t page = (size_t)getpagesize();
#ifdef TERN_PORTABLE
    size_t sz = (size_t)64 << 20;
    char *p = (char *)mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) tern_oom();
    mprotect(p, page, PROT_NONE);
    char *base = p + page;
#else
    char *p = tern_slot_new();
    size_t sz = TERN_STACK;
    char *base = p + TERN_STACK_GUARD;
#endif
    char *st = base + TERN_SCHED_STACK;
    mprotect(st, page, PROT_NONE);             // between the scheduler's stack and the tasks'
    if (sched_top) *sched_top = st;
    return p + sz;
}

// ---- task state (pooled per worker)
// Task states come from a per-worker slab (no allocator header per task) and go back to
// it when the task ends.
static tern_tcb *tern_tcb_get(tern_aw *w) {
    tern_tcb *t = w->tcb_pool;
    if (!t) {
        int n = w->ntcb_total < 1024 ? 32 : 256;      // small at first: idle workers stay small
        tern_tcb *slab = (tern_tcb *)calloc((size_t)n, sizeof(tern_tcb));
        if (!slab) tern_oom();
        for (int i = n - 1; i >= 0; i--) { slab[i].next = w->tcb_pool; w->tcb_pool = &slab[i]; }
        w->ntcb += n;
        w->ntcb_total += n;
        t = w->tcb_pool;
    }
    w->tcb_pool = t->next;
    w->ntcb--;
    uint64_t *saved = t->saved;
    uint32_t cap = t->saved_cap;
    memset(t, 0, sizeof *t);
    t->saved = saved; t->saved_cap = cap;
    t->wid = (uint8_t)w->id;
    t->timer_idx = -1;
    return t;
}
static void tern_frames_release(tern_tcb *t);
static void tern_tcb_put(tern_aw *w, tern_tcb *t) {
    tern_frames_release(t);
    if (t->saved_cap > 64) { free(t->saved); t->saved = NULL; t->saved_cap = 0; }
    t->next = w->tcb_pool;
    w->tcb_pool = t;
    w->ntcb++;
}
static tern_tcb *tern_tcb_new_raw(void) {
    tern_tcb *t = (tern_tcb *)calloc(1, sizeof(tern_tcb));
    if (!t) tern_oom();
    t->timer_idx = -1;
    return t;
}

// ---- run queues
static inline void tern_rq_push(tern_aw *w, tern_tcb *t) {
    t->next = NULL;
    if (w->rtl) w->rtl->next = t; else w->rh = t;
    w->rtl = t;
}
static void tern_notify(tern_aw *w) {
    if (__atomic_load_n(&w->sleeping, __ATOMIC_SEQ_CST) && !__atomic_exchange_n(&w->notified, 1, __ATOMIC_SEQ_CST)) {
#ifdef __APPLE__
        struct kevent64_s ev;
        EV_SET64(&ev, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, 0, 0, 0);
        kevent64(w->pfd, &ev, 1, NULL, 0, 0, NULL);
#else
        uint64_t one = 1;
        ssize_t r = write(w->efd, &one, 8); (void)r;
#endif
    }
}
static void tern_inbox_push(tern_aw *w, tern_tcb *t) {
    t->next = NULL;
    tern_alock(&w->in_lock);
    if (w->itl) w->itl->next = t; else w->ih = t;
    w->itl = t;
    tern_aunlock(&w->in_lock);
    tern_notify(w);
}
// a started task became ready: on its own worker it runs next; otherwise hand it over
static void tern_enqueue(tern_tcb *t) {
    tern_aw *w = TERN_TW(t), *me = tern_w;
    if (w == me && me->cur) {
        // woken by the running task (a channel handoff): run it next, like tokio's LIFO slot
        if (me->lifo) tern_rq_push(me, me->lifo);
        me->lifo = t;
    } else if (w == me) {
        tern_rq_push(me, t);                   // woken by the poller or a timer: in order (fair)
    } else {
        tern_inbox_push(w, t);
    }
}
static void tern_worker_start(tern_aw *w);
static uint32_t tern_sq_len(tern_aw *w);
static int tern_nstarted;
static int tern_starting;              // a worker thread is starting (it will look for work)
static void tern_wake_idle_ex(bool passing_on);
static void tern_wake_idle(void) { tern_wake_idle_ex(false); }
static void tern_wake_idle_ex(bool passing_on) {
    // Nobody idle and work backing up here: start a worker that isn't running yet, one at
    // a time; a worker that then finds more work than it needs starts the next (tokio's
    // chained wake-ups). Like Go, a program that never has spare work never pays for the
    // extra threads.
    tern_aw *me = tern_w;
    if (!__atomic_load_n(&tern_idle_workers, __ATOMIC_SEQ_CST) && __atomic_load_n(&tern_nstarted, __ATOMIC_RELAXED) < tern_nw &&
        !__atomic_load_n(&tern_starting, __ATOMIC_ACQUIRE) &&
        (passing_on || !me || tern_sq_len(me) >= 64 || !__atomic_load_n(&tern_searching, __ATOMIC_SEQ_CST))) {
        for (int i = 0; i < tern_nw; i++)
            if (!__atomic_load_n(&tern_workers[i].started, __ATOMIC_ACQUIRE)) { tern_worker_start(&tern_workers[i]); return; }
    }
    // someone is already looking for work: they'll find it (like tokio, wake a sleeper
    // only when nobody is searching)
    if (__atomic_load_n(&tern_searching, __ATOMIC_SEQ_CST) > 0) return;
    if (!__atomic_load_n(&tern_idle_workers, __ATOMIC_SEQ_CST)) return;
    for (int i = 0; i < tern_nw; i++) {
        tern_aw *w = &tern_workers[i];
        if (__atomic_load_n(&w->sleeping, __ATOMIC_SEQ_CST) && !__atomic_load_n(&w->notified, __ATOMIC_RELAXED)) {
            tern_notify(w);
            return;
        }
    }
}
static void tern_fresh_list_push(tern_aw *w, tern_task *t) {
    TERN_FNEXT(t) = NULL;
    tern_alock(&w->fr_lock);
    if (w->ftl) TERN_FNEXT(w->ftl) = t; else w->fh = t;
    w->ftl = t;
    w->nfresh++;
    tern_aunlock(&w->fr_lock);
}
#define TERN_SQ 256
static inline uint32_t tern_sq_len(tern_aw *w) {
    int32_t n = (int32_t)(__atomic_load_n(&w->sq_tail, __ATOMIC_ACQUIRE) - __atomic_load_n(&w->sq_head, __ATOMIC_ACQUIRE));
    return n > 0 ? (uint32_t)n : 0;
}
static inline bool tern_has_fresh(tern_aw *w) {
    return tern_sq_len(w) || __atomic_load_n(&w->nfresh, __ATOMIC_RELAXED) || __atomic_load_n(&w->fnext, __ATOMIC_RELAXED);
}
// owner: add to the ring (a full ring moves half of itself, plus t, to the locked list)
static void tern_sq_push(tern_aw *w, tern_task *t) {
    for (;;) {
        uint32_t tail = w->sq_tail, head = __atomic_load_n(&w->sq_head, __ATOMIC_ACQUIRE);
        if (tail - head < TERN_SQ) {
            w->sq[tail % TERN_SQ] = t;
            __atomic_store_n(&w->sq_tail, tail + 1, __ATOMIC_RELEASE);
            return;
        }
        uint32_t half = TERN_SQ / 2;
        if (!__atomic_compare_exchange_n(&w->sq_head, &head, head + half, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            continue;                              // a thief took some: there's room now
        tern_alock(&w->fr_lock);
        for (uint32_t i = 0; i < half; i++) {
            tern_task *x = w->sq[(head + i) % TERN_SQ];
            TERN_FNEXT(x) = NULL;
            if (w->ftl) TERN_FNEXT(w->ftl) = x; else w->fh = x;
            w->ftl = x;
        }
        w->nfresh += half;
        tern_aunlock(&w->fr_lock);
    }
}
static tern_task *tern_sq_pop(tern_aw *w) {
    for (;;) {
        uint32_t head = __atomic_load_n(&w->sq_head, __ATOMIC_ACQUIRE), tail = w->sq_tail;
        if (head == tail) return NULL;
        tern_task *t = w->sq[head % TERN_SQ];
        if (__atomic_compare_exchange_n(&w->sq_head, &head, head + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return t;
    }
}
// A new task runs next on the spawning worker; when there's already one waiting there,
// that one moves to the ring, where idle workers can steal it.
static void tern_fresh_push(tern_aw *w, tern_task *t, bool local) {
    if (local) {
        tern_task *old = __atomic_exchange_n(&w->fnext, t, __ATOMIC_ACQ_REL);
        w->fnext_tick = w->tick;
        if (old) {
            tern_sq_push(w, old);
            tern_wake_idle();
        }
        return;
    }
    tern_fresh_list_push(w, t);
    if (!__atomic_load_n(&w->started, __ATOMIC_ACQUIRE)) tern_worker_start(w);
    tern_notify(w);
    tern_wake_idle();
}
static tern_task *tern_fresh_pop(tern_aw *w) {
    tern_task *t = tern_sq_pop(w);
    if (t) return t;
    if (__atomic_load_n(&w->nfresh, __ATOMIC_RELAXED)) {
        tern_alock(&w->fr_lock);
        t = w->fh;
        if (t) { w->fh = TERN_FNEXT(t); if (!w->fh) w->ftl = NULL; w->nfresh--; }
        tern_aunlock(&w->fr_lock);
        if (t) return t;
    }
    if (__atomic_load_n(&w->fnext, __ATOMIC_RELAXED)) return __atomic_exchange_n(&w->fnext, NULL, __ATOMIC_ACQ_REL);
    return NULL;
}
// take half of another worker's not-yet-started tasks (or its next task, when that
// worker has been busy with one task since it was spawned)
static tern_task *tern_steal_fresh(tern_aw *me) {
    int n = tern_nw;
    int start = (int)(me->tick % (uint64_t)n);
    for (int k = 0; k < n; k++) {
        tern_aw *v = &tern_workers[(start + k) % n];
        if (v == me) continue;
        // the ring: copy half, then claim it with one compare-and-swap
        for (;;) {
            uint32_t head = __atomic_load_n(&v->sq_head, __ATOMIC_ACQUIRE);
            uint32_t tail = __atomic_load_n(&v->sq_tail, __ATOMIC_ACQUIRE);
            int32_t avail = (int32_t)(tail - head);
            if (avail <= 0 || avail > TERN_SQ) break;
            uint32_t take = (uint32_t)avail - (uint32_t)avail / 2;
            tern_task *got[TERN_SQ / 2 + 1];
            for (uint32_t i = 0; i < take; i++) got[i] = v->sq[(head + i) % TERN_SQ];
            if (!__atomic_compare_exchange_n(&v->sq_head, &head, head + take, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                continue;
            for (uint32_t i = 1; i < take; i++) tern_sq_push(me, got[i]);
            // more work than this worker needs (here, or left behind there): pass it on
            if (take > 1 || (uint32_t)avail > take) tern_wake_idle_ex(true);
            return got[0];
        }
        // the locked list
        if (__atomic_load_n(&v->nfresh, __ATOMIC_RELAXED) > 0) {
            tern_alock(&v->fr_lock);
            tern_task *first = NULL, *last = NULL;
            int64_t take = 0;
            if (v->nfresh > 0) {
                take = (v->nfresh + 1) / 2;
                first = v->fh;
                tern_task *t = first;
                for (int64_t i = 0; i < take && t; i++) { last = t; t = TERN_FNEXT(t); }
                v->fh = t;
                if (!t) v->ftl = NULL;
                v->nfresh -= take;
                TERN_FNEXT(last) = NULL;
            }
            tern_aunlock(&v->fr_lock);
            if (first) {
                for (tern_task *x = TERN_FNEXT(first), *nx; x; x = nx) { nx = TERN_FNEXT(x); tern_sq_push(me, x); }
                TERN_FNEXT(first) = NULL;
                if (take > 1 || __atomic_load_n(&v->nfresh, __ATOMIC_RELAXED)) tern_wake_idle_ex(true);
                return first;
            }
        }
        // its next task has waited since an earlier look (the worker has been running one
        // task all along): take it
        tern_task *fn_ = __atomic_load_n(&v->fnext, __ATOMIC_RELAXED);
        if (fn_ && __atomic_load_n(&v->tick, __ATOMIC_RELAXED) == __atomic_load_n(&v->fnext_tick, __ATOMIC_RELAXED) &&
            __atomic_exchange_n(&v->fnext_seen, fn_, __ATOMIC_RELAXED) == fn_ &&
            __atomic_compare_exchange_n(&v->fnext, &fn_, NULL, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return fn_;
    }
    return NULL;
}

// ---- waking
static void tern_wake_task(tern_tcb *t) {
    for (;;) {
        uint8_t s = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
        if (s == TERN_S_PARKING) {
            if (__atomic_compare_exchange_n(&t->state, &s, TERN_S_NOTIFIED, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
        } else if (s == TERN_S_PARKED) {
            if (__atomic_compare_exchange_n(&t->state, &s, TERN_S_READY, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                tern_enqueue(t);
                return;
            }
        } else {
            return;
        }
    }
}
// claim a wait: true for exactly one of the parties racing to complete it
static inline bool tern_claim_task(tern_tcb *t, uint64_t token) {
    uint32_t k = (uint32_t)token;
    return k && __atomic_compare_exchange_n(&t->token, &k, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static bool tern_claim(tern_waiter *wt) {
    if (wt->t) return tern_claim_task(wt->t, wt->token);
    uint64_t k = wt->token;
    return __atomic_compare_exchange_n(&wt->tw->token, &k, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static void tern_wake(tern_waiter *wt) {       // after a successful claim
    if (wt->t) { tern_wake_task(wt->t); return; }
    tern_twait *tw = wt->tw;
    pthread_mutex_lock(&tw->mu);
    tw->done = 1;
    pthread_cond_signal(&tw->cv);
    pthread_mutex_unlock(&tw->mu);
}

// ---- timers (a binary min-heap per worker; a task has at most one timer)
static void tern_timer_set(tern_aw *w, int i, tern_timer tm) { w->timers[i] = tm; tm.t->timer_idx = i; }
static void tern_timer_up(tern_aw *w, int i) {
    tern_timer tm = w->timers[i];
    while (i > 0) {
        int p = (i - 1) / 2;
        if (w->timers[p].when <= tm.when) break;
        tern_timer_set(w, i, w->timers[p]);
        i = p;
    }
    tern_timer_set(w, i, tm);
}
static void tern_timer_down(tern_aw *w, int i) {
    tern_timer tm = w->timers[i];
    for (;;) {
        int c = 2 * i + 1;
        if (c >= w->ntimers) break;
        if (c + 1 < w->ntimers && w->timers[c + 1].when < w->timers[c].when) c++;
        if (w->timers[c].when >= tm.when) break;
        tern_timer_set(w, i, w->timers[c]);
        i = c;
    }
    tern_timer_set(w, i, tm);
}
static void tern_timer_add(tern_aw *w, tern_tcb *t, int64_t when, uint64_t token) {
    if (w->ntimers == w->ctimers) {
        w->ctimers = w->ctimers ? w->ctimers * 2 : 64;
        w->timers = (tern_timer *)realloc(w->timers, sizeof(tern_timer) * (size_t)w->ctimers);
        if (!w->timers) tern_oom();
    }
    int i = w->ntimers++;
    (void)token;
    tern_timer_set(w, i, (tern_timer){ when, t });
    tern_timer_up(w, i);
}
static void tern_timer_del(tern_aw *w, tern_tcb *t) {
    int i = t->timer_idx;
    if (i < 0) return;
    t->timer_idx = -1;
    int last = --w->ntimers;
    if (i != last) {
        tern_timer_set(w, i, w->timers[last]);
        tern_timer_down(w, i);
        tern_timer_up(w, w->timers[i].t->timer_idx);
    }
}
static int64_t tern_timers_fire(tern_aw *w) {   // ns until the next timer (-1: none)
    if (!w->ntimers) return -1;
    int64_t now = tern_mono_ns();
    while (w->ntimers && w->timers[0].when <= now) {
        tern_timer tm = w->timers[0];
        tern_timer_del(w, tm.t);
        if (tern_claim_task(tm.t, __atomic_load_n(&tm.t->token, __ATOMIC_ACQUIRE))) tern_wake_task(tm.t);
    }
    return w->ntimers ? w->timers[0].when - now : -1;
}

// ---- waiting
static void tern_cancelled_fail(tern_tcb *t);
// Begin a wait: returns its token. Register the waiter, then call tern_park().
static inline uint64_t tern_wait_begin(tern_tcb *t) {
    uint64_t tok = ++t->seq;
    if (TERN_UNLIKELY(tok == 0)) tok = ++t->seq;
    __atomic_store_n(&t->state, TERN_S_PARKING, __ATOMIC_RELAXED);
    __atomic_store_n(&t->token, tok, __ATOMIC_SEQ_CST);
    return tok;
}
// Give up a wait nobody completed yet (true), or learn that somebody did (false: park to consume it).
static inline bool tern_wait_cancel(tern_tcb *t, uint64_t tok) {
    if (tern_claim_task(t, tok)) { __atomic_store_n(&t->state, TERN_S_RUNNING, __ATOMIC_RELAXED); return true; }
    return false;
}
// A task about to wait, having just woken the task in its worker's LIFO slot (a channel
// hand-off): switch straight to that task, without a round trip through the scheduler
// (Go's runnext). Only when neither needs its frames moved: one of them is main (on its
// own stack) and the other's frames are still on the shared stack. Every 61st switch
// goes through the scheduler anyway, so timers and I/O are never starved.
static bool tern_switch_direct(tern_aw *w, tern_tcb *t) {
    tern_tcb *b = w->lifo;
    if (!b || !(t->own_stack ? w->rs_owner == b : b->own_stack)) return false;
    if (TERN_UNLIKELY(++w->tick % 61 == 0)) return false;
    uint8_t s = TERN_S_PARKING;
    if (!__atomic_compare_exchange_n(&t->state, &s, TERN_S_PARKED, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return false;                          // woken meanwhile: the scheduler puts it back in line
    // (from here on a waker on another thread may queue t; only this thread runs t, and
    // it's done with t's stack once the swap below has saved it)
    w->lifo = NULL;
    b->state = TERN_S_RUNNING;
    w->cur = b;
    TERN_BUMP(w->nruns, 1);
    tern_ctx_swap(&t->sp, b->sp);
    return true;
}
// Switch out until the wait is completed (returns at once if it already was). `kind`:
// what a wait with no timeout waits for (TERN_BLK_NONE: a wait something outside the
// tasks will end: a timer, I/O, the blocking pool).
static void tern_park_k(tern_tcb *t, int kind) {
    if (TERN_UNLIKELY(TERN_TT(t)->cancelled) && tern_wait_cancel(t, __atomic_load_n(&t->token, __ATOMIC_ACQUIRE))) {
        if (t->timer_idx >= 0) tern_timer_del(TERN_TW(t), t);
        tern_cancelled_fail(t);
    }
    if (TERN_UNLIKELY(TERN_TW(t)->defer != NULL)) tern_defer_flush(TERN_TW(t));
    uint8_t s = TERN_S_NOTIFIED;
    if (!__atomic_compare_exchange_n(&t->state, &s, TERN_S_RUNNING, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        tern_jmp_buf *c = tern_catch;
        tern_aw *w = TERN_TW(t);
        if (kind >= 0) {
            TERN_BUMP(w->nblk[kind], 1);
            if (t->own_stack) tern_main_blk = kind;
        }
        if (!tern_switch_direct(w, t)) tern_ctx_swap(&t->sp, w->sched_sp);
        if (kind >= 0) {
            TERN_BUMP(w->nblk[kind], -1);
            if (t->own_stack) tern_main_blk = TERN_BLK_NONE;
        }
        tern_catch = c;
    }
    if (t->timer_idx >= 0) tern_timer_del(TERN_TW(t), t);
    if (TERN_UNLIKELY(TERN_TT(t)->cancelled)) tern_cancelled_fail(t);
}
static inline void tern_park(tern_tcb *t) { tern_park_k(t, TERN_BLK_NONE); }
static void tern_yield(void) {
    tern_tcb *t = tern_cur();
    if (!t) { sched_yield(); return; }
    if (TERN_UNLIKELY(TERN_TW(t)->defer != NULL)) tern_defer_flush(TERN_TW(t));
    t->state = TERN_S_READY;
    tern_jmp_buf *c = tern_catch;
    tern_ctx_swap(&t->sp, TERN_TW(t)->sched_sp);
    tern_catch = c;
    if (TERN_UNLIKELY(TERN_TT(t)->cancelled)) tern_cancelled_fail(t);
}
// A thread outside any task waits for its waiter to be claimed (timeout_ns < 0: forever).
static bool tern_thread_wait(tern_twait *tw, int64_t timeout_ns) {
    pthread_mutex_lock(&tw->mu);
    if (timeout_ns < 0) {
        while (!tw->done) pthread_cond_wait(&tw->cv, &tw->mu);
    } else {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        int64_t ns = ts.tv_nsec + timeout_ns;
        ts.tv_sec += ns / 1000000000; ts.tv_nsec = ns % 1000000000;
        while (!tw->done) {
            if (pthread_cond_timedwait(&tw->cv, &tw->mu, &ts) == ETIMEDOUT) {
                uint64_t k = tw->token;
                if (k && __atomic_compare_exchange_n(&tw->token, &k, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    pthread_mutex_unlock(&tw->mu);
                    return false;
                }
            }
        }
    }
    pthread_mutex_unlock(&tw->mu);
    return true;
}
static void tern_twait_init(tern_twait *tw) {
    pthread_mutex_init(&tw->mu, NULL); pthread_cond_init(&tw->cv, NULL);
    tw->token = 1; tw->done = 0;
}
static void tern_twait_free(tern_twait *tw) { pthread_mutex_destroy(&tw->mu); pthread_cond_destroy(&tw->cv); }
// Set up a waiter for the current task (me) or thread (tw, on the thread's stack).
static inline tern_waiter *tern_waiter_begin(tern_tcb *me, tern_waiter *local, tern_twait *tw) {
    tern_waiter *wt;
    if (me) {
        tern_aw *w = TERN_TW(me);
        if ((wt = w->wpool)) w->wpool = wt->next;
        else if (!(wt = (tern_waiter *)malloc(sizeof(tern_waiter)))) tern_oom();
        memset(wt, 0, offsetof(tern_waiter, xfer));
        wt->t = me;
        wt->token = tern_wait_begin(me);
    } else {
        wt = local;
        memset(wt, 0, sizeof *wt);
        tern_twait_init(tw);
        wt->tw = tw;
        wt->token = 1;
    }
    return wt;
}
// wait (timeout_ns < 0: forever); false on timeout. kind: see tern_park_k
static bool tern_waiter_wait_k(tern_tcb *me, tern_waiter *wt, tern_twait *tw, int64_t timeout_ns, int kind) {
    if (me) {
        if (timeout_ns >= 0) tern_timer_add(TERN_TW(me), me, tern_mono_ns() + timeout_ns, wt->token);
        tern_park_k(me, timeout_ns >= 0 ? TERN_BLK_NONE : kind);
        return true;              // the caller checks whether its waker set `ok`
    }
    bool r = tern_thread_wait(tw, timeout_ns);
    tern_twait_free(tw);
    return r;
}
static bool tern_waiter_wait(tern_tcb *me, tern_waiter *wt, tern_twait *tw, int64_t timeout_ns) {
    return tern_waiter_wait_k(me, wt, tw, timeout_ns, TERN_BLK_NONE);
}
// done with a wait record (a task's goes back to its worker's pool)
static inline void tern_waiter_end(tern_tcb *me, tern_waiter *wt) {
    if (!me) return;
    wt->next = TERN_TW(me)->wpool;
    TERN_TW(me)->wpool = wt;
}

// ---- sleeping
static void tern_async_sleep(int64_t ms) {
    tern_tcb *t = tern_cur();
    if (!t) {
        if (ms > 0) { struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 }; nanosleep(&ts, NULL); }
        return;
    }
    if (ms <= 0) { tern_yield(); return; }
    uint64_t tok = tern_wait_begin(t);
    tern_timer_add(TERN_TW(t), t, tern_mono_ns() + ms * 1000000, tok);
    tern_park(t);
}
#define tern_time_sleep(ms) tern_async_sleep(ms)

// ---------------------------------------------------------------- the I/O poller
// Every socket has a state slot (indexed by fd). A task that gets EAGAIN registers
// itself as the fd's reader (or writer), re-checks the readiness flag the poller sets
// (so an event between the EAGAIN and the registration isn't lost), and parks.
// Sockets are registered edge-triggered, once, with the poller of the worker that
// first waits on them; events wake the waiting task wherever it runs.
typedef struct tern_fd {
    int reg;                       // registered with a poller
    int rready, wready;            // an event arrived since the last EAGAIN
    tern_tcb *rt, *wt;             // waiting reader / writer
    uint64_t rtok, wtok;
    char *buf; uint32_t blen, boff, bcap;   // read buffer (net.read_line, read_exact)
    int kind;                      // 0 free, 1 listener, 2 connection
    int eof;
    uint32_t use;                  // operations in progress, plus the CLOSING / CLOSED bits
    int drained;                   // the last read was short: the socket is (almost surely) empty
} tern_fd;
#define TERN_FD_CLOSING 0x80000000u
#define TERN_FD_CLOSED 0x40000000u
static tern_fd **tern_fds;         // 1024 chunks of 1024
static int tern_fds_lock;
#define TERN_FD_CHUNK 1024
static tern_fd *tern_fdst(int fd) {
    int c = fd / TERN_FD_CHUNK;
    if (TERN_UNLIKELY(fd < 0 || c >= 1024)) tern_panic(0, "bad socket");
    tern_fd *chunk = __atomic_load_n(&tern_fds[c], __ATOMIC_ACQUIRE);
    if (TERN_UNLIKELY(!chunk)) {
        tern_alock(&tern_fds_lock);
        chunk = tern_fds[c];
        if (!chunk) {
            chunk = (tern_fd *)calloc(TERN_FD_CHUNK, sizeof(tern_fd));
            if (!chunk) tern_oom();
            __atomic_store_n(&tern_fds[c], chunk, __ATOMIC_RELEASE);
        }
        tern_aunlock(&tern_fds_lock);
    }
    return &chunk[fd % TERN_FD_CHUNK];
}
static void tern_poll_register(tern_aw *w, int fd, tern_fd *st) {
    if (__atomic_exchange_n(&st->reg, 1, __ATOMIC_ACQ_REL)) return;
    __atomic_store_n(&w->has_fds, 1, __ATOMIC_RELAXED);
#ifdef __APPLE__
    struct kevent64_s ev[2];      // (kevent64 throughout: a kqueue can't mix it with kevent)
    EV_SET64(&ev[0], fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, (uint64_t)(uintptr_t)st, 0, 0);
    EV_SET64(&ev[1], fd, EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, (uint64_t)(uintptr_t)st, 0, 0);
    kevent64(w->pfd, ev, 2, NULL, 0, 0, NULL);
#else
    struct epoll_event ev;
    ev.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET;
    ev.data.ptr = st;
    epoll_ctl(w->pfd, EPOLL_CTL_ADD, fd, &ev);
#endif
}
static inline void tern_fd_ready(tern_fd *st, bool rd, bool wr) {
    if (rd) {
        __atomic_store_n(&st->rready, 1, __ATOMIC_SEQ_CST);
        tern_tcb *t = __atomic_load_n(&st->rt, __ATOMIC_SEQ_CST);
        if (t && tern_claim_task(t, __atomic_load_n(&st->rtok, __ATOMIC_ACQUIRE))) tern_wake_task(t);
    }
    if (wr) {
        __atomic_store_n(&st->wready, 1, __ATOMIC_SEQ_CST);
        tern_tcb *t = __atomic_load_n(&st->wt, __ATOMIC_SEQ_CST);
        if (t && tern_claim_task(t, __atomic_load_n(&st->wtok, __ATOMIC_ACQUIRE))) tern_wake_task(t);
    }
}
// Wait until fd is readable (want_write: writable), for at most timeout_ms (< 0:
// forever); false on timeout. The caller then retries its syscall. Threads outside
// tasks use poll().
static bool tern_fd_wait(int fd, bool want_write, int64_t timeout_ms) {
    tern_tcb *t = tern_cur();
    if (!t) {
        struct pollfd p = { fd, (short)(want_write ? POLLOUT : POLLIN), 0 };
        return poll(&p, 1, timeout_ms < 0 ? -1 : (int)timeout_ms) > 0;
    }
    tern_fd *st = tern_fdst(fd);
    tern_poll_register(TERN_TW(t), fd, st);
    int *ready = want_write ? &st->wready : &st->rready;
    tern_tcb **who = want_write ? &st->wt : &st->rt;
    if (__atomic_exchange_n(ready, 0, __ATOMIC_SEQ_CST)) return true;    // an event came since the EAGAIN
    uint64_t tok = tern_wait_begin(t);
    __atomic_store_n(want_write ? &st->wtok : &st->rtok, tok, __ATOMIC_SEQ_CST);
    __atomic_store_n(who, t, __ATOMIC_SEQ_CST);
    if (__atomic_exchange_n(ready, 0, __ATOMIC_SEQ_CST) && tern_wait_cancel(t, tok)) {
        __atomic_store_n(who, NULL, __ATOMIC_RELAXED);
        return true;
    }
    if (timeout_ms >= 0) tern_timer_add(TERN_TW(t), t, tern_mono_ns() + timeout_ms * 1000000, tok);
    tern_park(t);
    __atomic_store_n(who, NULL, __ATOMIC_RELAXED);
    bool ready_now = __atomic_exchange_n(ready, 0, __ATOMIC_SEQ_CST) != 0;
    if (__atomic_load_n(&st->use, __ATOMIC_ACQUIRE) & TERN_FD_CLOSING) return true;   // closed meanwhile: the caller sees that
    return timeout_ms < 0 || ready_now;
}
// Closing a socket another task is using (Go's approach): an operation holds a use
// count while it runs; close() marks the socket closing, wakes whoever waits on it (their
// operation then ends as if the peer had closed), and the last one out closes the fd. So
// the fd number can't be reused under a task still using it.
static bool tern_fd_enter(tern_fd *st) {
    uint32_t u = __atomic_load_n(&st->use, __ATOMIC_ACQUIRE);
    do {
        if (u & TERN_FD_CLOSING) return false;
    } while (!__atomic_compare_exchange_n(&st->use, &u, u + 1, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return true;
}
#ifdef TERN_STD_TLS
static void tern_tls_close(int fd);
#endif
static void tern_fd_really_close(int fd, tern_fd *st) {
#ifdef TERN_STD_TLS
    tern_tls_close(fd);            // (its TLS state goes with it, once no task is using it)
#endif
    free(st->buf);
    st->buf = NULL; st->blen = st->boff = st->bcap = 0;
    st->reg = 0; st->rready = st->wready = 0; st->rt = st->wt = NULL; st->kind = 0; st->eof = 0;
    close(fd);
    // the slot is free again: the next socket with this number starts fresh (web.h and
    // extern code may open sockets without tern_fd_open)
    __atomic_store_n(&st->use, 0, __ATOMIC_RELEASE);
}
static void tern_fd_exit(int fd, tern_fd *st) {
    uint32_t u = __atomic_sub_fetch(&st->use, 1, __ATOMIC_ACQ_REL);
    if ((u & ~(TERN_FD_CLOSING | TERN_FD_CLOSED)) == 0 && (u & TERN_FD_CLOSING) && !(u & TERN_FD_CLOSED) &&
        __atomic_compare_exchange_n(&st->use, &u, u | TERN_FD_CLOSED, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        tern_fd_really_close(fd, st);
}
static inline bool tern_fd_closing(tern_fd *st) { return (__atomic_load_n(&st->use, __ATOMIC_ACQUIRE) & TERN_FD_CLOSING) != 0; }
static void tern_fd_close(int fd) {
    tern_fd *st = tern_fdst(fd);
    uint32_t u = __atomic_fetch_or(&st->use, TERN_FD_CLOSING, __ATOMIC_ACQ_REL);
    if (u & TERN_FD_CLOSING) return;                        // already closed
    shutdown(fd, SHUT_RDWR);
    for (int k = 0; k < 2; k++) {                           // wake anyone waiting on it
        tern_tcb *t = __atomic_load_n(k ? &st->wt : &st->rt, __ATOMIC_SEQ_CST);
        if (t && tern_claim_task(t, __atomic_load_n(k ? &st->wtok : &st->rtok, __ATOMIC_ACQUIRE))) tern_wake_task(t);
    }
    if ((u & ~(TERN_FD_CLOSING | TERN_FD_CLOSED)) == 0) {
        uint32_t c = TERN_FD_CLOSING;
        if (__atomic_compare_exchange_n(&st->use, &c, TERN_FD_CLOSING | TERN_FD_CLOSED, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            tern_fd_really_close(fd, st);
    }
}
// a new socket in this fd slot (after the old one really closed)
static tern_fd *tern_fd_open(int fd, int kind) {
    tern_fd *st = tern_fdst(fd);
    free(st->buf);                 // whatever an earlier socket with this number left
    st->buf = NULL; st->blen = st->boff = st->bcap = 0;
    st->reg = 0;                   // (closing an fd drops its kqueue / epoll registration)
    st->rt = st->wt = NULL;
    st->kind = kind;
    st->eof = 0;
    st->drained = 0;
    st->rready = st->wready = 0;
    __atomic_store_n(&st->use, 0, __ATOMIC_RELEASE);
    return st;
}
// forget a closed fd's state (the poller drops closed fds by itself)
static void tern_fd_forget(int fd) {
    tern_fd *st = tern_fdst(fd);
    free(st->buf);
    memset(st, 0, sizeof *st);
}

// Poll for I/O events: timeout_ns < 0 blocks, 0 just looks.
static void tern_poll(tern_aw *w, int64_t timeout_ns) {
#ifdef __APPLE__
    // kevent64 with KEVENT_FLAG_IMMEDIATE: plain kevent() with a zero timeout takes ~50us
    // on macOS (it goes through the timer path); this takes ~0.1us
    struct kevent64_s evs[256];
    struct timespec ts, *tp = NULL;
    unsigned flags = 0;
    if (timeout_ns == 0) flags = KEVENT_FLAG_IMMEDIATE;
    else if (timeout_ns > 0) { ts.tv_sec = timeout_ns / 1000000000; ts.tv_nsec = timeout_ns % 1000000000; tp = &ts; }
    int n = kevent64(w->pfd, NULL, 0, evs, 256, flags, tp);
    for (int i = 0; i < n; i++) {
        if (evs[i].filter == EVFILT_USER) { __atomic_store_n(&w->notified, 0, __ATOMIC_SEQ_CST); continue; }
        tern_fd *st = (tern_fd *)(uintptr_t)evs[i].udata;
        tern_fd_ready(st, evs[i].filter == EVFILT_READ, evs[i].filter == EVFILT_WRITE);
    }
#else
    struct epoll_event evs[256];
    int ms = timeout_ns < 0 ? -1 : (int)((timeout_ns + 999999) / 1000000);
    int n = epoll_wait(w->pfd, evs, 256, ms);
    for (int i = 0; i < n; i++) {
        if (evs[i].data.ptr == NULL) {
            uint64_t v; ssize_t r = read(w->efd, &v, 8); (void)r;
            __atomic_store_n(&w->notified, 0, __ATOMIC_SEQ_CST);
            continue;
        }
        uint32_t e = evs[i].events;
        tern_fd_ready((tern_fd *)evs[i].data.ptr, e & (EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR),
                      e & (EPOLLOUT | EPOLLHUP | EPOLLERR));
    }
#endif
}

// ---------------------------------------------------------------- the scheduler
static void tern_task_main(void *arg);
static void tern_switched_out(tern_aw *w);
static void tern_task_finish(tern_task *task);

// ---- copying a waiting task's frames aside
// Tasks that wait at the same place have nearly the same frames: the same return
// addresses, the same addresses on the shared stack, mostly the same saved registers.
// What differs is mostly pointers to the task's own state (its tcb, its handle, its
// closure). So each worker keeps templates: the frames of some earlier task, with every
// word that pointed into *that* task's tcb, handle, or closure recorded as an offset
// from it. A waiting task stores only the words the template (rebased onto its own tcb,
// handle, and closure) doesn't predict, plus a bitmap of which ones those are. For 100k
// tasks sleeping in the same place, that's about 3 words each instead of ~46. Frames that
// match no template are copied as they are; restoring is exact either way.
typedef struct tern_frame_tmpl {
    struct tern_frame_tmpl *next;      // same-size templates
    uint32_t words;
    int32_t uses;                      // tasks whose frames are stored against it
    uint64_t *val;                     // literal value, offset from the base kind[i] names, or a word index
    uint8_t *kind;                     // 0 literal, 1 tcb, 2 task handle, 3 closure, 4 same as word val[i]
} tern_frame_tmpl;
#define TERN_TMPL_MAX_WORDS 1024       // frames up to 8KB get templates
#define TERN_TMPL_PER_SIZE 4
static inline uint64_t tern_tmpl_base(const tern_tcb *t, int k) {
    return k == 1 ? (uint64_t)(uintptr_t)t : k == 2 ? (uint64_t)(uintptr_t)TERN_TT(t) : (uint64_t)(uintptr_t)TERN_TF(t);
}
// (f: the frame being stored or rebuilt; words before i are already final)
static inline uint64_t tern_tmpl_predict(const tern_frame_tmpl *m, uint32_t i, uint64_t b1, uint64_t b2, uint64_t b3,
                                         const uint64_t *f) {
    uint8_t k = m->kind[i];
    return k == 0 ? m->val[i] : k == 4 ? f[m->val[i]] : (k == 1 ? b1 : k == 2 ? b2 : b3) + m->val[i];
}
static tern_frame_tmpl *tern_tmpl_new(const tern_tcb *t, const uint64_t *f, uint32_t n) {
    tern_frame_tmpl *m = (tern_frame_tmpl *)malloc(sizeof *m + n * 9);
    if (!m) tern_oom();
    m->next = NULL;
    m->words = n;
    m->uses = 0;
    m->val = (uint64_t *)(m + 1);
    m->kind = (uint8_t *)(m->val + n);
    uint64_t b[4] = { 0, tern_tmpl_base(t, 1), tern_tmpl_base(t, 2), tern_tmpl_base(t, 3) };
    uint64_t span[4] = { 0, sizeof(tern_tcb), 256, 256 };
    for (uint32_t i = 0; i < n; i++) {
        m->kind[i] = 0;
        m->val[i] = f[i];
        for (int k = 1; k <= 3; k++)
            if (b[k] && f[i] - b[k] < span[k]) { m->kind[i] = (uint8_t)k; m->val[i] = f[i] - b[k]; break; }
        // a value that isn't a small constant and repeats an earlier word (a register
        // saved twice on the way down, say) is predicted from that word
        if (m->kind[i] == 0 && f[i] > 4096)
            for (uint32_t j = i > 64 ? i - 64 : 0; j < i; j++)
                if (f[j] == f[i]) { m->kind[i] = 4; m->val[i] = j; break; }
    }
    return m;
}
// how many words of f the template misses (stops counting past `limit`)
static uint32_t tern_tmpl_misses(const tern_frame_tmpl *m, const tern_tcb *t, const uint64_t *f, uint32_t n, uint32_t limit) {
    uint64_t b1 = tern_tmpl_base(t, 1), b2 = tern_tmpl_base(t, 2), b3 = tern_tmpl_base(t, 3);
    uint32_t miss = 0;
    for (uint32_t i = 0; i < n && miss <= limit; i++)
        miss += tern_tmpl_predict(m, i, b1, b2, b3, f) != f[i];
    return miss;
}
static void tern_frames_release(tern_tcb *t) {
    if (t->tmpl) { t->tmpl->uses--; t->tmpl = NULL; }
}
static uint64_t *tern_saved_room(tern_tcb *t, uint32_t words) {
    t->in_inl = words <= TERN_INLINE_WORDS;
    if (t->in_inl) return t->inl;
    if (words > t->saved_cap) {
        uint32_t cap = (words + 7) & ~7u;
        free(t->saved);
        if (!(t->saved = (uint64_t *)malloc((size_t)cap * 8))) tern_oom();
        t->saved_cap = cap;
    } else if (t->saved_cap > 2 * words + 32) {     // sized to fit: waiting tasks stay small
        free(t->saved);
        if (!(t->saved = (uint64_t *)malloc((size_t)words * 8))) tern_oom();
        t->saved_cap = words;
    }
    return t->saved;
}
static void tern_evict(tern_aw *w) {
    tern_tcb *o = w->rs_owner;
    w->rs_owner = NULL;
    if (!o) return;
    uint32_t len = (uint32_t)(w->rs_top - (char *)o->sp);
    const uint64_t *f = (const uint64_t *)o->sp;
    uint32_t n = len / 8;
    o->saved_len = len;
    tern_frames_release(o);
    // Templates pay off when many tasks wait at once; with a few hundred (a server's
    // connections, each resumed within milliseconds) a plain copy is cheaper.
    if (++w->nevicted > 256 && n <= TERN_TMPL_MAX_WORDS) {
        // the best template of this size, or a new one
        uint32_t slot = n % 64, bitw = (n + 63) / 64, limit = n / 4;
        tern_frame_tmpl *best = NULL;
        uint32_t best_miss = limit + 1, count = 0;
        for (tern_frame_tmpl *m = w->tmpls[slot]; m; m = m->next) {
            if (m->words != n) continue;
            count++;
            uint32_t miss = tern_tmpl_misses(m, o, f, n, best_miss < limit ? best_miss : limit);
            if (miss < best_miss) { best = m; best_miss = miss; }
            if (miss == 0) break;
        }
        if ((!best || best_miss > 2) && count < TERN_TMPL_PER_SIZE && w->tmpl_bytes + n * 9 <= ((size_t)1 << 20)) {
            w->tmpl_bytes += sizeof(tern_frame_tmpl) + n * 9;
            tern_frame_tmpl *m = tern_tmpl_new(o, f, n);
            m->next = w->tmpls[slot];
            w->tmpls[slot] = m;
            best = m;
            best_miss = 0;
        }
        if (best && best_miss <= limit) {
            uint64_t *out = tern_saved_room(o, bitw + best_miss);
            uint64_t *lit = out + bitw;
            uint64_t b1 = tern_tmpl_base(o, 1), b2 = tern_tmpl_base(o, 2), b3 = tern_tmpl_base(o, 3);
            memset(out, 0, bitw * 8);
            for (uint32_t i = 0; i < n; i++)
                if (tern_tmpl_predict(best, i, b1, b2, b3, f) != f[i]) {
                    out[i / 64] |= (uint64_t)1 << (i % 64);
                    *lit++ = f[i];
                }
            best->uses++;
            o->tmpl = best;
            return;
        }
    }
    memcpy(tern_saved_room(o, n), f, len);            // no template fits: a plain copy
}
// put a task's frames back on the shared stack
static void tern_restore(tern_aw *w, tern_tcb *t) {
    w->nevicted--;
    uint32_t n = t->saved_len / 8;
    uint64_t *f = (uint64_t *)(w->rs_top - t->saved_len);
    const uint64_t *src = t->in_inl ? t->inl : t->saved;
    if (!t->tmpl) { memcpy(f, src, t->saved_len); return; }
    const tern_frame_tmpl *m = t->tmpl;
    uint32_t bitw = (n + 63) / 64;
    const uint64_t *lit = src + bitw;
    uint64_t b1 = tern_tmpl_base(t, 1), b2 = tern_tmpl_base(t, 2), b3 = tern_tmpl_base(t, 3);
    for (uint32_t i = 0; i < n; i++)
        f[i] = (src[i / 64] >> (i % 64)) & 1 ? *lit++ : tern_tmpl_predict(m, i, b1, b2, b3, f);
    tern_frames_release(t);
}

static inline tern_tcb *tern_next_ready(tern_aw *w) {
    tern_tcb *t;
    // every 61 turns, look at I/O, timers, and the inbox first, so busy queues can't starve them
    if (TERN_UNLIKELY(++w->tick % 61 == 0)) {
        if (w->has_fds) tern_poll(w, 0);
        tern_timers_fire(w);
        if ((t = w->lifo)) { w->lifo = NULL; tern_rq_push(w, t); }
    } else if ((t = w->lifo)) {
        w->lifo = NULL;
        return t;
    }
    if (__atomic_load_n(&w->ih, __ATOMIC_RELAXED)) {
        tern_alock(&w->in_lock);
        tern_tcb *h = w->ih, *tl = w->itl;
        w->ih = w->itl = NULL;
        tern_aunlock(&w->in_lock);
        if (h) {
            if (w->rtl) w->rtl->next = h; else w->rh = h;
            w->rtl = tl;
        }
    }
    if ((t = w->rh)) {
        w->rh = t->next;
        if (!w->rh) w->rtl = NULL;
        return t;
    }
    return NULL;
}

// start a task that hasn't run yet
static tern_tcb *tern_start_task(tern_aw *w, tern_task *task) {
    tern_tcb *t = tern_tcb_get(w);
    t->task_ref = tern_enc(task);
    task->tcb = t;
    __atomic_store_n(&task->started, 1, __ATOMIC_RELEASE);
    t->state = TERN_S_READY;
    return t;
}

static void tern_arun(tern_aw *w, tern_tcb *t) {
    if (!t->own_stack && w->rs_owner != t) {
        tern_evict(w);
        if (!t->sp) t->sp = tern_ctx_new(w->rs_top, tern_task_main, t);
        else tern_restore(w, t);
        w->rs_owner = t;
    }
    t->state = TERN_S_RUNNING;
    w->cur = t;
    TERN_BUMP(w->nruns, 1);
    tern_scope_depth = 0;          // (a task never switches inside `parallel:`; an error may have left it set)
    if (TERN_UNLIKELY(tern_setjmp(w->fail_jb))) {
        // a runtime error in the task: its frames are simply dropped (like any unwinding
        // runtime error, values they held aren't freed), and it ends as failed
        t = w->cur;
        tern_catch = NULL;
        if (w->defer) tern_defer_flush(w);
        tern_task *task = TERN_TT(t);
        task->failed = true;
        task->u.err = strdup(tern_panic_msg);
        if (t->fn_ref) { rl_fn(TERN_TF(t)); t->fn_ref = 0; }
        if (t->timer_idx >= 0) tern_timer_del(w, t);
        tern_task_finish(task);
        t->state = TERN_S_DONE;
        if (w->rs_owner == t) w->rs_owner = NULL;
        tern_switched_out(w);
        return;
    }
    tern_ctx_swap(&w->sched_sp, t->sp);
    tern_switched_out(w);
}
// the task that just switched to the scheduler: parked, ready again, or finished
static void tern_switched_out(tern_aw *w) {
    tern_tcb *t = w->cur;
    w->cur = NULL;
    tern_catch = NULL;                         // (the scheduler itself catches nothing)
    uint8_t s = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
    if (s == TERN_S_PARKING) {
        if (__atomic_compare_exchange_n(&t->state, &s, TERN_S_PARKED, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
        s = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
    }
    if (s == TERN_S_NOTIFIED || s == TERN_S_READY) {       // woken while switching out, or yielded
        t->state = TERN_S_READY;
        tern_rq_push(w, t);
    } else if (s == TERN_S_DONE) {
        if (w->rs_owner == t) w->rs_owner = NULL;
        tern_task *task = TERN_TT(t);
        tern_tcb_put(w, t);
        rl_h(task);                                  // the runtime's reference
    }
}

// ---- deadlock detection
// Every task waits, with no timeout, on a channel, a join, or a shared value: nothing
// can ever wake them (like Go's "all goroutines are asleep"). A worker about to sleep
// with no timers checks the counts; when they add up, it sleeps 100ms instead of
// forever and looks again: if no task ran meanwhile and nothing is queued, it's a
// deadlock. (Waits on I/O, timers, and the blocking pool aren't counted, so a server
// waiting for connections is never taken for one.)
static const char *const tern_blk_what[4] = {
    "to receive from a channel", "to send on a channel", "for a task to finish", "for a shared value",
};
static bool tern_all_blocked(int64_t *nblk, int64_t *runs) {
    int64_t live = 1 + __atomic_load_n(&tern_nspawned_ext, __ATOMIC_RELAXED), blocked = 0;
    *runs = 0;
    for (int k = 0; k < 4; k++) nblk[k] = 0;
    for (int i = 0; i < tern_nw; i++) {
        tern_aw *v = &tern_workers[i];
        live += __atomic_load_n(&v->nspawned, __ATOMIC_RELAXED) - __atomic_load_n(&v->nfinished, __ATOMIC_RELAXED);
        *runs += __atomic_load_n(&v->nruns, __ATOMIC_RELAXED);
        for (int k = 0; k < 4; k++) nblk[k] += __atomic_load_n(&v->nblk[k], __ATOMIC_RELAXED);
        if (__atomic_load_n(&v->lifo, __ATOMIC_RELAXED) || __atomic_load_n(&v->rh, __ATOMIC_RELAXED) ||
            __atomic_load_n(&v->ih, __ATOMIC_RELAXED) || tern_has_fresh(v))
            return false;
    }
    for (int k = 0; k < 4; k++) blocked += nblk[k];
    return blocked == live;
}
__attribute__((noreturn, cold)) static void tern_deadlock_fail(int64_t *nblk) {
    static int once;
    if (__atomic_exchange_n(&once, 1, __ATOMIC_ACQ_REL)) for (;;) pause();   // (another worker reports it)
    char m[512];
    int n = snprintf(m, sizeof m, "runtime error: all tasks are blocked (deadlock)");
    int mk = tern_main_blk;
    if (mk >= 0) {
        n += snprintf(m + n, sizeof m - (size_t)n, ": main is waiting %s", tern_blk_what[mk]);
        nblk[mk]--;
    }
    for (int k = 0, first = 1; k < 4; k++) {
        if (nblk[k] <= 0 || (size_t)n >= sizeof m) continue;
        n += snprintf(m + n, sizeof m - (size_t)n, "%s%lld %s waiting %s", first ? (mk >= 0 ? "; " : ": ") : ", ",
                      (long long)nblk[k], nblk[k] == 1 ? "task is" : "tasks are", tern_blk_what[k]);
        first = 0;
    }
    fflush(stdout);
    fprintf(stderr, "%s\n", m);
    _exit(2);
}
static int64_t tern_deadlock_check(tern_aw *w, int64_t wait) {
#ifdef TERN_WITH_HTTP
    return wait;                         // (the old server's threads wake tasks from outside)
#endif
    if (wait >= 0 || !tern_main_worker0) return wait;
    int64_t nblk[4], runs;
    if (!tern_all_blocked(nblk, &runs)) { w->dl_runs = -1; return wait; }
    if (w->dl_runs == runs) tern_deadlock_fail(nblk);
    w->dl_runs = runs;
    return 100 * 1000000;
}

static void tern_sched_loop(tern_aw *w) {
    for (;;) {
        tern_tcb *t = tern_next_ready(w);
        if (t) { tern_arun(w, t); continue; }
        tern_task *f = tern_fresh_pop(w);
        if (f) { tern_arun(w, tern_start_task(w, f)); continue; }
        int64_t wait = tern_timers_fire(w);
        if (w->lifo || w->rh) continue;
        // idle: look around for a while before sleeping (a wake-up then costs no syscall).
        // At most half the workers search at once: on a busy machine, a crowd of spinning
        // workers mostly gets in the way of the ones with work.
        bool found = false;
        int searchers = __atomic_add_fetch(&tern_searching, 1, __ATOMIC_SEQ_CST);
        int spins = searchers * 2 <= tern_nw + 1 ? 16 : 0;   // (longer spins mostly burn CPU)
        for (int spin = 0; spin < spins && !found; spin++) {
            if ((f = tern_steal_fresh(w))) { found = true; break; }
            for (int i = 0; i < 64; i++) {
                TERN_RELAX();
                if (__atomic_load_n(&w->ih, __ATOMIC_RELAXED) || tern_has_fresh(w)) { found = true; break; }
            }
            if (!found && (spin & 7) == 7 && w->has_fds) {
                tern_poll(w, 0);
                if (w->lifo || w->rh) found = true;
            }
        }
        __atomic_sub_fetch(&tern_searching, 1, __ATOMIC_SEQ_CST);
        if (!f && !spins) f = tern_steal_fresh(w);
        if (f) { tern_arun(w, tern_start_task(w, f)); continue; }
        if (found) continue;
        // nothing to do: sleep in the poller until an event, a timer, or a notification
        __atomic_store_n(&w->sleeping, 1, __ATOMIC_SEQ_CST);
        __atomic_fetch_add(&tern_idle_workers, 1, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&w->ih, __ATOMIC_SEQ_CST) && !tern_has_fresh(w)) {
            wait = tern_timers_fire(w);
            if (!w->lifo && !w->rh) tern_poll(w, tern_deadlock_check(w, wait));
        }
        __atomic_fetch_sub(&tern_idle_workers, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&w->sleeping, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&w->notified, 0, __ATOMIC_SEQ_CST);
    }
}
static void tern_sched_entry(void *arg) {      // worker 0's scheduler, first entered when main waits
    tern_aw *w = (tern_aw *)arg;
    tern_switched_out(w);
    tern_sched_loop(w);
}

// ---- a task's life
// A task failed and nobody joined it: say so, and (like an unrecovered panic in Go)
// the program ends with status 2 once main returns. (A web handler's runtime error
// doesn't come here: the server catches it inside the task and answers 500.)
static void tern_task_fail_report(tern_task *task) {
    if (tern_main_worker0 && !task->quiet) tern_exit_status = 2;
    fflush(stdout);
    fprintf(stderr, "task failed: %s\n", task->u.err ? task->u.err : "runtime error");
}
static void tern_task_finish(tern_task *task);
static void tern_task_main(void *arg) {
    tern_tcb *t = (tern_tcb *)arg;
    tern_task *task = TERN_TT(t);
    tern_fnv *fn = task->u.f.fn;
    void (*run)(tern_fnv *, void *) = task->u.f.run;
    t->fn_ref = tern_enc(fn);
    tern_catch = &TERN_TW(t)->fail_jb;               // a runtime error ends the task (see tern_arun)
    if (TERN_UNLIKELY(task->cancelled)) tern_cancelled_fail(t);
    run(fn, task->u.result);
    tern_catch = NULL;
    if (TERN_UNLIKELY(TERN_TW(t)->defer != NULL)) tern_defer_flush(TERN_TW(t));
    rl_fn(fn);
    t->fn_ref = 0;
    tern_task_finish(task);
    t->state = TERN_S_DONE;
    tern_ctx_swap(&t->sp, TERN_TW(t)->sched_sp);     // never resumed
    __builtin_trap();
}
static void tern_task_finish(tern_task *task) {
    TERN_BUMP(tern_w->nfinished, 1);
    tern_block_lock(&task->lock);
    task->tcb = NULL;
    __atomic_store_n(&task->done, 1, __ATOMIC_RELEASE);
    tern_waiter *j = task->joiners, *claimed = NULL;
    task->joiners = NULL;
    for (tern_waiter *n; j; j = n) {          // claim under the lock, wake after it
        n = j->next;
        if (tern_claim(j)) { j->next = claimed; claimed = j; }
    }
    // nobody holds the handle (only the runtime's reference): nobody will ever see the error
    if (task->failed && !task->joined && (__atomic_load_n(&task->h.rc, __ATOMIC_ACQUIRE) & TERN_RC_MASK) == 1) {
        task->joined = true;
        tern_task_fail_report(task);
    }
    tern_block_unlock(&task->lock);
    for (tern_waiter *n; claimed; claimed = n) {
        n = claimed->next;
        tern_wake(claimed);
    }
}
static void tern_task_drop(tern_obj *o) {
    tern_task *task = (tern_task *)o;
    if (!task->started) {                      // never ran (the program is ending)
        rl_fn(task->u.f.fn);
        return;
    }
    if (task->failed) {
        if (!task->joined) tern_task_fail_report(task);
        free(task->u.err);
    } else if (task->rty && task->rty->rl) {
        task->rty->rl(task->u.result);
    }
}

static void tern_async_start(void);
// spawn: the new task runs next on this worker, or on whichever worker steals it
static tern_task *tern_spawn_task(tern_fnv *f, void (*run)(tern_fnv *, void *), const tern_ty *rty) {
    if (TERN_UNLIKELY(!__atomic_load_n(&tern_async_on, __ATOMIC_ACQUIRE))) tern_async_start();
    size_t rs = rty ? (rty->size + 7) & ~(size_t)7 : 0;
    if (rs < sizeof(((tern_task *)0)->u)) rs = sizeof(((tern_task *)0)->u);
    tern_task *task = (tern_task *)tern_block_new(TERN_TASK_HEAD + rs, 0);
    memset((char *)task + sizeof(tern_hdr), 0, TERN_TASK_HEAD - sizeof(tern_hdr));
    task->h.kind = TERN_OBJ_TASK;
    task->u.f.fn = f;          // owned (the caller passes a +1 reference)
    task->u.f.run = run;
    task->rty = rty;
    task->h.rc += 1;           // one reference for the caller's handle, one for the runtime
    tern_aw *w = tern_w;
    // spawned by code that catches its runtime errors (a web handler: it answers 500 and
    // the server goes on), or by such a task: a failure there doesn't end the program
    tern_tcb *me = tern_cur();
    if (me && ((tern_catch && tern_catch != &TERN_TW(me)->fail_jb) || TERN_TT(me)->quiet)) task->quiet = true;
    if (w) TERN_BUMP(w->nspawned, 1);
    else __atomic_fetch_add(&tern_nspawned_ext, 1, __ATOMIC_RELAXED);
    if (w && !tern_scope_depth) tern_fresh_push(w, task, true);
    else tern_fresh_push(&tern_workers[__atomic_fetch_add(&tern_rr, 1, __ATOMIC_RELAXED) % tern_nw], task, false);
    return task;
}
// join: wait for the task, then copy its result into out (a +1 reference)
static void tern_join(tern_task *task, void *out, int line) {
    tern_h_check(task, "task", line);
    if (!__atomic_load_n(&task->done, __ATOMIC_ACQUIRE)) {
        tern_tcb *me = tern_cur();
        if (me && TERN_TT(me) == task) tern_panic(line, "a task can't wait for itself");
        tern_waiter local;
        tern_twait tw;
        tern_block_lock(&task->lock);
        if (!__atomic_load_n(&task->done, __ATOMIC_ACQUIRE)) {
            tern_waiter *wt = tern_waiter_begin(me, &local, &tw);
            wt->next = task->joiners;
            task->joiners = wt;
            tern_block_unlock(&task->lock);
            tern_waiter_wait_k(me, wt, &tw, -1, TERN_BLK_JOIN);
            tern_waiter_end(me, wt);
        } else {
            tern_block_unlock(&task->lock);
        }
    }
    task->joined = true;
    if (task->failed) {
        snprintf(tern_panic_msg, sizeof tern_panic_msg, "%s", task->u.err ? task->u.err : "task failed");
        tern_fail();
    }
    if (task->rty && out) {
        memcpy(out, task->u.result, task->rty->size);
        if (task->rty->rt) task->rty->rt(out);
    }
}
static bool tern_task_done(tern_task *task, int line) {
    tern_h_check(task, "task", line);
    return __atomic_load_n(&task->done, __ATOMIC_ACQUIRE) != 0;
}
// cancel: the task ends with a runtime error ("task cancelled") at its next wait
static void tern_cancelled_fail(tern_tcb *t) {
    (void)t;
    snprintf(tern_panic_msg, sizeof tern_panic_msg, "task cancelled");
    tern_fail();
}
static void tern_task_cancel(tern_task *task, int line) {
    tern_h_check(task, "task", line);
    tern_block_lock(&task->lock);
    if (task->done) {
        task->joined = true;                   // (cancelling a task that failed discards its error)
    } else {
        task->joined = true;                   // a cancelled task's error isn't news
        __atomic_store_n(&task->cancelled, true, __ATOMIC_SEQ_CST);
        tern_tcb *t = __atomic_load_n(&task->started, __ATOMIC_ACQUIRE) ? task->tcb : NULL;    // (before it starts, `tcb` is a queue link)
        if (t) {
            uint64_t tok = __atomic_load_n(&t->token, __ATOMIC_ACQUIRE);
            if (tern_claim_task(t, tok)) tern_wake_task(t);
        }
    }
    tern_block_unlock(&task->lock);
}

// ---------------------------------------------------------------- channels
// A ring buffer behind a lock, with queues of waiting receivers and senders. A sender
// that finds a waiting receiver hands the value straight to it. Values move in and out
// owned (no copies). task.channel(n) holds up to n values; n = 0 is unbounded.
// Waiting tasks' values sit in their pooled state (xfer), never in their frames.
typedef struct tern_chan {
    tern_obj h;
    int lock;
    bool closed;
    const tern_ty *ty;
    int64_t cap, len, head, bcap;
    char *buf;
    tern_waiter *rq, *rqt, *sq, *sqt;
} tern_chan;
static void tern_chan_drop(tern_obj *o) {
    tern_chan *c = (tern_chan *)o;
    if (c->ty->rl)
        for (int64_t i = 0; i < c->len; i++) c->ty->rl(c->buf + ((c->head + i) % c->bcap) * c->ty->size);
    free(c->buf);
}
static tern_chan *tern_chan_new(int64_t cap, const tern_ty *ty, int line) {
    if (cap < 0) tern_panic(line, "task.channel(n): n can't be negative");
    if (TERN_UNLIKELY(!__atomic_load_n(&tern_async_on, __ATOMIC_ACQUIRE))) tern_async_start();
    tern_chan *c = (tern_chan *)tern_block_new(sizeof(tern_chan), 0);
    memset((char *)c + sizeof(tern_hdr), 0, sizeof(tern_chan) - sizeof(tern_hdr));
    c->h.kind = TERN_OBJ_CHAN;
    c->ty = ty;
    c->cap = cap;
    c->bcap = cap > 0 && cap <= 1024 ? cap : 16;
    c->buf = (char *)malloc((size_t)c->bcap * ty->size);
    if (!c->buf) tern_oom();
    return c;
}
static inline void tern_wq_push(tern_waiter **h, tern_waiter **tl, tern_waiter *w) {
    w->next = NULL; w->linked = true;
    if (*tl) (*tl)->next = w; else *h = w;
    *tl = w;
}
static inline tern_waiter *tern_wq_pop(tern_waiter **h, tern_waiter **tl) {
    tern_waiter *w = *h;
    if (w) { *h = w->next; if (!*h) *tl = NULL; w->linked = false; }
    return w;
}
static void tern_wq_remove(tern_waiter **h, tern_waiter **tl, tern_waiter *w) {
    if (!w->linked) return;
    tern_waiter *p = NULL;
    for (tern_waiter *x = *h; x; p = x, x = x->next) {
        if (x != w) continue;
        if (p) p->next = x->next; else *h = x->next;
        if (*tl == x) *tl = p;
        break;
    }
    w->linked = false;
}
static void tern_chan_grow(tern_chan *c) {
    int64_t nc = c->bcap * 2;
    size_t sz = c->ty->size;
    char *nb = (char *)malloc((size_t)nc * sz);
    if (!nb) tern_oom();
    for (int64_t i = 0; i < c->len; i++) memcpy(nb + i * sz, c->buf + ((c->head + i) % c->bcap) * sz, sz);
    free(c->buf);
    c->buf = nb; c->bcap = nc; c->head = 0;
}
// Wait in a channel queue; called with c->lock held, returns with it released.
// A task's value in flight sits in its wait record (never in its frames, which may be
// copied away while it waits); a thread's stays where it is. `v` is the value to send
// (sending) or where the received value goes (receiving). Returns the waiter's `ok`
// (1 done, 0 closed, 2 look again) or -1 on timeout.
static int tern_chan_block(tern_chan *c, tern_waiter **h, tern_waiter **tl, void *v, bool sending, int64_t timeout_ns) {
    tern_tcb *me = tern_cur();
    tern_waiter local;
    tern_twait tw;
    tern_waiter *wt = tern_waiter_begin(me, &local, &tw);
    size_t sz = c->ty->size;
    void *slot = v;
    if (me) {
        slot = sz <= sizeof wt->xfer ? (void *)wt->xfer : malloc(sz);
        if (!slot) tern_oom();
        if (sending) memcpy(slot, v, sz);
    }
    wt->slot = slot;
    wt->ok = -2;                    // the channel sets 0 or 1 before waking us; a timeout leaves -2
    tern_wq_push(h, tl, wt);
    tern_aunlock(&c->lock);
    tern_waiter_wait_k(me, wt, &tw, timeout_ns, sending ? TERN_BLK_SEND : TERN_BLK_RECV);
    int ok = wt->ok;
    if (ok == -2) {                 // timed out: unlink if still queued
        tern_alock(&c->lock);
        tern_wq_remove(h, tl, wt);
        tern_aunlock(&c->lock);
        ok = -1;
    }
    if (me) {
        if (ok == 1 && !sending) memcpy(v, slot, sz);
        if (slot != (void *)wt->xfer) free(slot);
        tern_waiter_end(me, wt);
    }
    return ok;
}
static void tern_chan_send(tern_chan *c, void *v, int line) {
    tern_h_check(c, "channel", line);
    size_t sz = c->ty->size;
    tern_alock(&c->lock);
retry:
    if (c->closed) goto closed;
    tern_waiter *r;
    while ((r = tern_wq_pop(&c->rq, &c->rqt))) {       // a receiver is waiting: hand over
        if (!tern_claim(r)) continue;                  // it timed out
        memcpy(r->slot, v, sz);
        r->ok = 1;
        tern_aunlock(&c->lock);
        tern_wake(r);
        return;
    }
    if (c->cap == 0 || c->len < c->cap) {
        if (c->len == c->bcap) tern_chan_grow(c);
        memcpy(c->buf + ((c->head + c->len) % c->bcap) * sz, v, sz);
        c->len++;
        tern_aunlock(&c->lock);
        return;
    }
    {   // full: wait for room (a receiver takes our value from our wait record, or
        // tells us there's room now: ok == 2, try again)
        int ok = tern_chan_block(c, &c->sq, &c->sqt, v, true, -1);
        if (ok == 1) return;
        tern_alock(&c->lock);
        if (ok == 2) goto retry;
        // closed while waiting (our value is still ours)
    }
closed:
    tern_aunlock(&c->lock);
    if (c->ty->rl) c->ty->rl(v);
    tern_panic(line, "send on a closed channel");
}
// under c->lock: move waiting senders' values into the buffer while there's room;
// returns them, claimed, to be woken after unlocking
static tern_waiter *tern_chan_take_senders(tern_chan *c) {
    size_t sz = c->ty->size;
    tern_waiter *s, *claimed = NULL;
    while ((c->cap == 0 || c->len < c->cap) && (s = tern_wq_pop(&c->sq, &c->sqt))) {
        if (!tern_claim(s)) continue;
        if (c->len == c->bcap) tern_chan_grow(c);
        memcpy(c->buf + ((c->head + c->len) % c->bcap) * sz, s->slot, sz);
        c->len++;
        s->ok = 1;
        s->next = claimed;
        claimed = s;
    }
    return claimed;
}
static void tern_defer_flush_one(tern_chan *c) {        // c: a reference we own
    tern_alock(&c->lock);
    tern_waiter *claimed = tern_chan_take_senders(c);
    tern_aunlock(&c->lock);
    for (tern_waiter *n; claimed; claimed = n) { n = claimed->next; tern_wake(claimed); }
    rl_h(c);
}
static void tern_defer_flush(tern_aw *w) {
    tern_chan *c = w->defer;
    w->defer = NULL;
    if (c) tern_defer_flush_one(c);
}
// receive into out: 1 got a value, 0 the channel is closed and empty, -1 timed out
static int tern_chan_recv_ex(tern_chan *c, void *out, int64_t timeout_ns, int line) {
    tern_h_check(c, "channel", line);
    size_t sz = c->ty->size;
    tern_alock(&c->lock);
    if (c->len > 0) {
        memcpy(out, c->buf + c->head * sz, sz);
        c->head = (c->head + 1) % c->bcap;
        c->len--;
        tern_waiter *s;
        if (c->sq && c->cap >= 8) {
            // senders are waiting for room. Rather than wake one per value taken (which,
            // with the buffer kept full, costs a wake-up per message, usually across
            // cores), a task receiving wakes them once the buffer is half empty, or when
            // it's about to wait itself, whichever comes first (tern_defer_flush): each
            // then refills many slots before it has to wait again. Their waiting values
            // go into the buffer here, under the lock held anyway (as Go's chanrecv does),
            // so a woken sender's send is already done.
            tern_aw *w = tern_w;
            if (c->len > c->cap / 2 && w && w->cur && !tern_scope_depth) {
                tern_chan *old = w->defer;
                if (old != c) { rt_h(c); w->defer = c; }
                tern_aunlock(&c->lock);
                if (old && old != c) tern_defer_flush_one(old);
                return 1;
            }
            tern_waiter *claimed = tern_chan_take_senders(c);
            if (w && w->defer == c) { w->defer = NULL; rl_h(c); }   // (not the last reference: the caller has one)
            tern_aunlock(&c->lock);
            for (tern_waiter *n; claimed; claimed = n) { n = claimed->next; tern_wake(claimed); }
            return 1;
        }
        while ((s = tern_wq_pop(&c->sq, &c->sqt))) {       // a sender was waiting for room
            if (!tern_claim(s)) continue;
            memcpy(c->buf + ((c->head + c->len) % c->bcap) * sz, s->slot, sz);
            c->len++;
            s->ok = 1;
            tern_aunlock(&c->lock);
            tern_wake(s);
            return 1;
        }
        tern_aunlock(&c->lock);
        return 1;
    }
    tern_waiter *s;
    while ((s = tern_wq_pop(&c->sq, &c->sqt))) {           // (a full unbounded channel can't happen, but cap 0 senders can)
        if (!tern_claim(s)) continue;
        memcpy(out, s->slot, sz);
        s->ok = 1;
        tern_aunlock(&c->lock);
        tern_wake(s);
        return 1;
    }
    if (c->closed) { tern_aunlock(&c->lock); return 0; }
    if (timeout_ns == 0) { tern_aunlock(&c->lock); return -1; }
    return tern_chan_block(c, &c->rq, &c->rqt, out, false, timeout_ns);
}
static inline bool tern_chan_next(tern_chan *c, void *out, int line) { return tern_chan_recv_ex(c, out, -1, line) == 1; }
static void tern_chan_recv(tern_chan *c, void *out, int line) {
    if (tern_chan_recv_ex(c, out, -1, line) != 1)
        tern_panic(line, "recv on a closed channel (use `for x in ch:` or ch.next(&x) to stop when it closes)");
}
static void tern_chan_close(tern_chan *c, int line) {
    tern_h_check(c, "channel", line);
    tern_alock(&c->lock);
    c->closed = true;
    tern_waiter *claimed = NULL, *w;
    while ((w = tern_wq_pop(&c->rq, &c->rqt)) || (w = tern_wq_pop(&c->sq, &c->sqt)))
        if (tern_claim(w)) { w->ok = 0; w->next = claimed; claimed = w; }   // claimed under the lock
    tern_aunlock(&c->lock);
    for (tern_waiter *n; claimed; claimed = n) { n = claimed->next; tern_wake(claimed); }
}
static int64_t tern_chan_len(tern_chan *c, int line) {
    tern_h_check(c, "channel", line);
    return __atomic_load_n(&c->len, __ATOMIC_RELAXED);
}

// select: receive from whichever of several channels (of one type) has a value first.
// The task waits on all of them with one token, so exactly one channel (or the timer)
// completes the wait; it then leaves the other channels' queues. Returns the channel's
// index, -1 on timeout, -2 when every channel is closed and empty.
static int64_t tern_chan_select(tern_chan **chs, int64_t n, void *out, int64_t timeout_ns, int line) {
    if (n <= 0) tern_panic(line, "task.select: no channels");
    for (int64_t i = 0; i < n; i++) tern_h_check(chs[i], "channel", line);
    tern_tcb *me = tern_cur();
    size_t sz = chs[0]->ty->size;
    static __thread uint32_t rot;
    int64_t deadline = timeout_ns > 0 ? tern_mono_ns() + timeout_ns : 0;
    for (;;) {
        // look without waiting, from a rotating start so no channel is favored
        int64_t closed = 0, start = rot++ % (uint64_t)n;
        for (int64_t k = 0; k < n; k++) {
            int64_t i = (start + k) % n;
            tern_chan *c = chs[i];
            int r = tern_chan_recv_ex(c, out, 0, line);
            if (r == 1) return i;
            if (r == 0) closed++;
        }
        if (closed == n) return -2;
        int64_t left = timeout_ns < 0 ? -1 : timeout_ns == 0 ? 0 : deadline - tern_mono_ns();
        if (timeout_ns >= 0 && left <= 0) return -1;
        if (!me) {                                   // a thread: poll (rare; tasks wait properly)
            struct timespec ts = { 0, 200000 };
            nanosleep(&ts, NULL);
            continue;
        }
        // wait on every open channel with one token
        tern_waiter *ws[n];
        uint64_t tok = tern_wait_begin(me);
        int64_t got = -1;
        int64_t reg = 0;
        for (int64_t i = 0; i < n; i++) {
            tern_chan *c = chs[i];
            tern_aw *w = TERN_TW(me);
            tern_waiter *wt;
            if ((wt = w->wpool)) w->wpool = wt->next;
            else if (!(wt = (tern_waiter *)malloc(sizeof(tern_waiter)))) tern_oom();
            memset(wt, 0, offsetof(tern_waiter, xfer));
            wt->t = me;
            wt->token = tok;
            wt->ok = -2;
            wt->slot = sz <= sizeof wt->xfer ? (void *)wt->xfer : malloc(sz);
            ws[i] = wt;
            reg = i + 1;
            tern_alock(&c->lock);
            if (c->len > 0 || c->sq) {                // a value arrived meanwhile: take it if the wait is still ours
                if (tern_claim_task(me, tok)) {
                    __atomic_store_n(&me->state, TERN_S_RUNNING, __ATOMIC_RELAXED);
                    tern_aunlock(&c->lock);
                    if (tern_chan_recv_ex(c, out, 0, line) == 1) got = i;
                    break;
                }
                tern_aunlock(&c->lock);
                break;                                // someone else completed the wait
            }
            if (!c->closed) tern_wq_push(&c->rq, &c->rqt, wt);
            tern_aunlock(&c->lock);
        }
        if (got < 0 && __atomic_load_n(&me->token, __ATOMIC_ACQUIRE) == tok) {
            if (timeout_ns >= 0) tern_timer_add(TERN_TW(me), me, deadline, tok);
            tern_park_k(me, timeout_ns >= 0 ? TERN_BLK_NONE : TERN_BLK_RECV);
        } else if (got < 0) {
            tern_park(me);                            // completed while registering: consume it
        }
        // leave every queue; find the channel that completed us, if any
        for (int64_t i = 0; i < reg; i++) {
            tern_waiter *wt = ws[i];
            tern_chan *c = chs[i];
            tern_alock(&c->lock);
            tern_wq_remove(&c->rq, &c->rqt, wt);
            tern_aunlock(&c->lock);
            if (wt->ok == 1 && got < 0) { memcpy(out, wt->slot, sz); got = i; }
            if (wt->slot != (void *)wt->xfer) free(wt->slot);
            wt->next = TERN_TW(me)->wpool;
            TERN_TW(me)->wpool = wt;
        }
        if (got >= 0) return got;
        // woken by a close, or timed out: look again (the loop re-checks both)
    }
}

// ---------------------------------------------------------------- shared cells
// shared[T]: one value many tasks can read and change. get() returns a snapshot (O(1):
// values are copy-on-write); update(f) runs f on the value under a lock that parks
// tasks (not threads) while another update runs.
typedef struct { int spin; bool locked; void *owner; tern_waiter *h, *t; } tern_amutex;
// who holds a lock: the task, or (outside tasks) the thread
static inline void *tern_amutex_me(void) {
    tern_tcb *t = tern_cur();
    return t ? (void *)t : (void *)&tern_scope_depth;
}
static void tern_amutex_lock_at(tern_amutex *m, int line) {
    void *me_id = tern_amutex_me();
    tern_alock(&m->spin);
    if (!m->locked) { m->locked = true; m->owner = me_id; tern_aunlock(&m->spin); return; }
    if (TERN_UNLIKELY(m->owner == me_id)) {     // it would wait for itself forever
        tern_aunlock(&m->spin);
        tern_panic(line, "a shared value was used inside its own update (the update holds it until it returns)");
    }
    tern_tcb *me = tern_cur();
    tern_waiter local;
    tern_twait tw;
    tern_waiter *wt = tern_waiter_begin(me, &local, &tw);
    tern_wq_push(&m->h, &m->t, wt);
    tern_aunlock(&m->spin);
    tern_waiter_wait_k(me, wt, &tw, -1, TERN_BLK_SHARED);   // the unlocker hands the lock straight to us
    tern_waiter_end(me, wt);
    __atomic_store_n(&m->owner, me_id, __ATOMIC_RELAXED);
}
static void tern_amutex_lock(tern_amutex *m) { tern_amutex_lock_at(m, 0); }
static void tern_amutex_unlock(tern_amutex *m) {
    tern_alock(&m->spin);
    m->owner = NULL;
    tern_waiter *w;
    while ((w = tern_wq_pop(&m->h, &m->t))) {
        if (!tern_claim(w)) continue;
        tern_aunlock(&m->spin);
        tern_wake(w);
        return;
    }
    m->locked = false;
    tern_aunlock(&m->spin);
}
typedef struct tern_shared {
    tern_obj h;
    tern_amutex mu;
    const tern_ty *ty;
    _Alignas(16) char val[];
} tern_shared;
static void tern_shared_drop(tern_obj *o) {
    tern_shared *s = (tern_shared *)o;
    if (s->ty->rl) s->ty->rl(s->val);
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
    tern_amutex_lock_at(&s->mu, line);
    memcpy(out, s->val, s->ty->size);
    if (s->ty->rt) s->ty->rt(out);
    tern_amutex_unlock(&s->mu);
}
static void tern_shared_set(tern_shared *s, void *v, int line) {    // v: owned
    tern_h_check(s, "shared value", line);
    char old[s->ty->size];
    tern_amutex_lock_at(&s->mu, line);
    memcpy(old, s->val, s->ty->size);
    memcpy(s->val, v, s->ty->size);
    tern_amutex_unlock(&s->mu);
    if (s->ty->rl) s->ty->rl(old);
}
// update: lock, return the value's address; the generated code calls f on it, then
// unlocks (a runtime error inside f unlocks on its way out)
static void *tern_shared_lock(tern_shared *s, int line) {
    tern_h_check(s, "shared value", line);
    tern_amutex_lock_at(&s->mu, line);
    return s->val;
}
static void tern_shared_unlock(tern_shared *s) { tern_amutex_unlock(&s->mu); }

// ---------------------------------------------------------------- blocking work
// task.blocking(f): run f on a separate pool of threads, for work that would stall a
// worker (fsync, SQLite, big file reads), like tokio's spawn_blocking. Only the calling
// task waits. The result lands in a buffer here (not in the task's frames, which may be
// copied away while it waits). Pool threads are Tern threads (a stack slot and heap
// each), started as needed, up to TERN_BLOCKING_THREADS (default 64).
typedef struct tern_bjob {
    struct tern_bjob *next;
    tern_fnv *fn;
    void (*run)(tern_fnv *, void *);
    void *out;
    tern_waiter *wt;              // the waiting task's wait record (or a thread's)
    char *err;
} tern_bjob;
static pthread_mutex_t tern_bmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tern_bcv = PTHREAD_COND_INITIALIZER;
static tern_bjob *tern_bh, *tern_btl;
static int tern_bthreads, tern_bidle, tern_bmax;
static void *tern_bthread(void *arg) {         // (started by tern_thread_create: its guard zone is set)
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&tern_bmu);
        tern_bidle++;
        while (!tern_bh) pthread_cond_wait(&tern_bcv, &tern_bmu);
        tern_bidle--;
        tern_bjob *j = tern_bh;
        tern_bh = j->next;
        if (!tern_bh) tern_btl = NULL;
        pthread_mutex_unlock(&tern_bmu);
        tern_jmp_buf jb;
        tern_catch = &jb;
        if (!tern_setjmp(jb)) j->run(j->fn, j->out);
        else j->err = strdup(tern_panic_msg);
        tern_catch = NULL;
        if (tern_claim(j->wt)) tern_wake(j->wt);
    }
    return NULL;
}
static void tern_blocking(tern_fnv *f, void (*run)(tern_fnv *, void *), void *out, size_t size, int line) {
    tern_tcb *me = tern_cur();
    if (!me) { run(f, out); return; }                // not in a task: just run it here
    if (TERN_UNLIKELY(!tern_bmax)) {
        const char *e = getenv("TERN_BLOCKING_THREADS");
        tern_bmax = e && atoi(e) > 0 ? atoi(e) : 64;
    }
    tern_bjob j = { 0 };
    j.fn = f; j.run = run;
    j.out = size ? malloc(size) : NULL;
    tern_waiter *wt = tern_waiter_begin(me, NULL, NULL);
    j.wt = wt;
    // the job record lives in this task's frames: copy it off the stack too
    tern_bjob *jp = (tern_bjob *)malloc(sizeof j);
    if (!jp || (size && !j.out)) tern_oom();
    *jp = j;
    pthread_mutex_lock(&tern_bmu);
    if (tern_btl) tern_btl->next = jp; else tern_bh = jp;
    tern_btl = jp;
    bool start = tern_bidle == 0 && tern_bthreads < tern_bmax;
    if (start) tern_bthreads++;
    pthread_cond_signal(&tern_bcv);
    pthread_mutex_unlock(&tern_bmu);
    if (start) {
        pthread_attr_t attr;
#ifdef TERN_PORTABLE
        tern_stack_attr(&attr);
#else
        char *q = tern_slot_new();
        pthread_attr_init(&attr);
        pthread_attr_setstack(&attr, q + TERN_STACK_GUARD, TERN_STACK - TERN_STACK_GUARD);
#endif
        pthread_t th;
        int rc = tern_thread_create(&th, &attr, tern_bthread, NULL);
        pthread_attr_destroy(&attr);
        if (rc == 0) {
            pthread_detach(th);
        } else {
            pthread_mutex_lock(&tern_bmu);
            bool none = --tern_bthreads == 0;          // (with other pool threads, one of them takes the job)
            pthread_mutex_unlock(&tern_bmu);
            if (none) tern_thread_failed(rc);
        }
    }
    tern_waiter_wait(me, wt, NULL, -1);
    tern_waiter_end(me, wt);
    char *err = jp->err;
    if (size) memcpy(out, jp->out, size);
    free(jp->out);
    free(jp);
    if (err) {
        snprintf(tern_panic_msg, sizeof tern_panic_msg, "%s", err);
        free(err);
        (void)line;
        tern_fail();
    }
}

// ---------------------------------------------------------------- start-up
// Deep recursion in a task runs into the guard page at the bottom of its worker's
// shared stack: say so, instead of a bare segmentation fault (see tern_segv).
static bool tern_segv_in_task(char *a) {
    for (int i = 0; i < tern_nw; i++) {
        char *top = tern_workers[i].rs_top;
        if (top && a < top && a >= top - TERN_STACK - 65536) return true;
    }
    return false;
}
static void tern_aw_init(tern_aw *w, int id) {
    memset(w, 0, sizeof *w);
    w->id = id;
    w->dl_runs = -1;
#ifdef __APPLE__
    w->pfd = kqueue();
    struct kevent64_s ev;
    EV_SET64(&ev, 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, 0, 0, 0);
    kevent64(w->pfd, &ev, 1, NULL, 0, 0, NULL);
#else
    w->pfd = epoll_create1(EPOLL_CLOEXEC);
    w->efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    struct epoll_event ev;
    ev.events = EPOLLIN | EPOLLET;
    ev.data.ptr = NULL;
    epoll_ctl(w->pfd, EPOLL_CTL_ADD, w->efd, &ev);
#endif
    w->rs_top = tern_run_stack_new(&w->sched_top);
}
static void tern_sched_entry_worker(void *arg) { tern_sched_loop((tern_aw *)arg); }
// A worker thread only starts here: it moves straight onto its scheduler stack (in the
// worker's slot), so the thread's own small stack is barely touched.
static void *tern_aw_thread(void *arg) {
    tern_aw *w = (tern_aw *)arg;
    tern_w = w;
    tern_segv_stack();
    __atomic_store_n(&tern_starting, 0, __ATOMIC_RELEASE);
    void *boot;
    tern_ctx_swap(&boot, tern_ctx_new(w->sched_top, tern_sched_entry_worker, w));
    return NULL;
}
static void tern_async_start(void) {
    static int once;
    if (__atomic_exchange_n(&once, 1, __ATOMIC_ACQ_REL)) {
        while (!__atomic_load_n(&tern_async_on, __ATOMIC_ACQUIRE)) TERN_RELAX();
        return;
    }
    const char *ts = getenv("TERN_ASYNC_THREADS");
    tern_nw = ts && atoi(ts) > 0 ? atoi(ts) : tern_nworkers;
    if (tern_nw > 256) tern_nw = 256;
    tern_fds = (tern_fd **)calloc(1024, sizeof(tern_fd *));
    tern_workers = (tern_aw *)calloc((size_t)tern_nw, sizeof(tern_aw));
    for (int i = 0; i < tern_nw; i++) tern_aw_init(&tern_workers[i], i);
    signal(SIGPIPE, SIG_IGN);
    tern_segv_task_hook = tern_segv_in_task;
#ifdef TERN_UNWINDING_ON
    tern_unwind_boundary = (void *)tern_task_main;
#endif
    tern_segv_install();
    __atomic_store_n(&tern_async_on, 1, __ATOMIC_RELEASE);
    // worker 0 belongs to main (tern_async_main); the others get threads when there's
    // work for them (tern_worker_start)
    if (tern_main_worker0) { tern_workers[0].started = 1; tern_nstarted = 1; }
}
static void tern_worker_start(tern_aw *w) {
    int z = 0;
    if (!__atomic_compare_exchange_n(&w->started, &z, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    __atomic_fetch_add(&tern_nstarted, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&tern_starting, 1, __ATOMIC_RELEASE);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    // only the boot frame and signal setup run on this stack, but glibc also carves the
    // program's thread-local storage out of it: 1MB of address space, few pages touched
    pthread_attr_setstacksize(&attr, (size_t)1 << 20);
    pthread_t th;
    int rc = pthread_create(&th, &attr, tern_aw_thread, w);
    pthread_attr_destroy(&attr);
    if (rc) tern_thread_failed(rc);
    pthread_detach(th);
}
// main() as a task: it keeps the program's own stack, and worker 0's scheduler gets a
// stack of its own. When main returns, the program ends (tasks still running are
// dropped, as in Go and tokio).
static void tern_async_main(void (*mainfn)(void)) {
    tern_main_worker0 = 1;
    tern_async_start();
    tern_aw *w = &tern_workers[0];
    tern_w = w;
    tern_segv_stack();
    tern_task *task = (tern_task *)tern_block_new(sizeof(tern_task), 0);
    memset((char *)task + sizeof(tern_hdr), 0, sizeof(tern_task) - sizeof(tern_hdr));
    task->is_main = true;
    task->started = 1;
    TERN_COUNT(tern_n_immortal);     // main's task lives until the program ends
    tern_tcb *t = tern_tcb_new_raw();
    t->wid = (uint8_t)w->id;
    t->task_ref = tern_enc(task);
    task->tcb = t;
    t->own_stack = true;
    t->state = TERN_S_RUNNING;
    w->sched_sp = tern_ctx_new(w->sched_top, tern_sched_entry, w);
    w->cur = t;
    mainfn();
    w->cur = NULL;
}

#include "net.h"
