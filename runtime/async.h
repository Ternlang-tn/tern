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
// - Tasks that haven't started yet are just a closure, and idle workers steal those, so
//   a burst of spawns spreads over every core. A started task can move too, while it
//   waits on a channel or a join (tern_migrate): its frames are copied to the same
//   offset on the other worker's stack and the addresses in them rebased. A task that
//   talks more than it computes moves to the worker that wakes it (as Go puts a woken
//   goroutine on the waker's P), so a producer and its consumer end up on one core;
//   one that computes is handed to an idle worker instead (tern_offload).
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
#ifndef _WIN32
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <signal.h>
#include <poll.h>
#endif
#include <stddef.h>
#ifdef __APPLE__
#include <sys/event.h>
#elif !defined(_WIN32)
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
// off instead of hammering the cache line. Held for long only when its holder was
// descheduled; then waiters sleep in short naps (growing to 50 us) rather than call
// sched_yield in a loop, which with 14 workers on one channel burned a queue broker's CPU
// (and on macOS also lowers the caller's priority). Unlocking stays a plain store.
__attribute__((noinline)) static void tern_alock_slow(int *l) {   // (this order: targets/split.tn parses it)
    for (int waits = 1;; waits++) {
        if (waits <= 10) {
            for (int i = 0; i < (waits < 6 ? 1 << waits : 64); i++) TERN_RELAX();
        } else {
#if defined(__wasm__) || defined(TERN_NO_THREADS)
            sched_yield();
#else
            struct timespec ts = {0, waits < 16 ? 1000L << (waits - 11) : 50000L};
            nanosleep(&ts, NULL);
#endif
        }
        if (!__atomic_load_n(l, __ATOMIC_RELAXED) && !__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) return;
    }
}
static inline void tern_alock(int *l) {
    if (TERN_LIKELY(!__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE))) return;
    tern_alock_slow(l);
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
#elif defined(_WIN32) && defined(__x86_64__)
// (Windows' convention: rdi, rsi and xmm6-15 are callee-saved too; and the stack's record goes
// along, see tern_w_stack. tern_ctx_start describes its frame, so a stack trace ends there.)
__asm__(".text\n.p2align 4\n.globl tern_ctx_swap\n"
        "tern_ctx_swap:\n"
        "pushq %rbp\n pushq %rbx\n pushq %rdi\n pushq %rsi\n pushq %r12\n pushq %r13\n pushq %r14\n pushq %r15\n"
        "subq $184, %rsp\n stmxcsr (%rsp)\n fnstcw 4(%rsp)\n"
        "movq %gs:0x28, %rax\n movq %gs:0x10, %r8\n movq %r8, 8(%rax)\n movq %rax, 8(%rsp)\n"
        "movaps %xmm6, 16(%rsp)\n movaps %xmm7, 32(%rsp)\n movaps %xmm8, 48(%rsp)\n movaps %xmm9, 64(%rsp)\n"
        "movaps %xmm10, 80(%rsp)\n movaps %xmm11, 96(%rsp)\n movaps %xmm12, 112(%rsp)\n movaps %xmm13, 128(%rsp)\n"
        "movaps %xmm14, 144(%rsp)\n movaps %xmm15, 160(%rsp)\n"
        "movq %rsp, (%rcx)\n movq %rdx, %rsp\n"
        "movq 8(%rsp), %rax\n movq %rax, %gs:0x28\n"
        "movq (%rax), %r8\n movq %r8, %gs:0x08\n movq 8(%rax), %r8\n movq %r8, %gs:0x10\n"
        "movq 16(%rax), %r8\n movq %r8, %gs:0x1478\n"
        "movaps 16(%rsp), %xmm6\n movaps 32(%rsp), %xmm7\n movaps 48(%rsp), %xmm8\n movaps 64(%rsp), %xmm9\n"
        "movaps 80(%rsp), %xmm10\n movaps 96(%rsp), %xmm11\n movaps 112(%rsp), %xmm12\n movaps 128(%rsp), %xmm13\n"
        "movaps 144(%rsp), %xmm14\n movaps 160(%rsp), %xmm15\n"
        "ldmxcsr (%rsp)\n fldcw 4(%rsp)\n addq $184, %rsp\n"
        "popq %r15\n popq %r14\n popq %r13\n popq %r12\n popq %rsi\n popq %rdi\n popq %rbx\n popq %rbp\n ret\n"
        ".globl tern_ctx_start\n.def tern_ctx_start; .scl 2; .type 32; .endef\n.seh_proc tern_ctx_start\n"
        "tern_ctx_start:\n subq $48, %rsp\n .seh_stackalloc 48\n .seh_endprologue\n"
        "movq %rbx, %rcx\n callq *%r12\n ud2\n.seh_endproc\n");
#define TERN_CTX_FRAME 272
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
#elif defined(_WIN32)
    ((uint32_t *)f)[0] = 0x1F80;                   // mxcsr
    ((uint16_t *)f)[2] = 0x027F;                   // x87 control word
    f[26] = (uint64_t)(uintptr_t)fn;               // r12
    f[29] = (uint64_t)(uintptr_t)arg;              // rbx
    f[31] = (uint64_t)(uintptr_t)tern_ctx_start;   // return address (after it, a zero one: the end of a trace)
#else
    ((uint32_t *)f)[0] = 0x1F80;                   // mxcsr
    ((uint16_t *)f)[2] = 0x037F;                   // x87 control word
    f[5] = (uint64_t)(uintptr_t)fn;                // r12
    f[6] = (uint64_t)(uintptr_t)arg;               // rbx
    f[8] = (uint64_t)(uintptr_t)tern_ctx_start;    // return address (after it, rsp is 16-aligned)
#endif
    return f;
}
#ifdef _WIN32
#define TERN_CTX_ON(sp, stack) tern_ctx_on(sp, stack)      // which stack a new context is on
static void *tern_ctx_on(void *sp, tern_w_stack *s) { ((uint64_t *)sp)[1] = (uint64_t)(uintptr_t)s; return sp; }
#else
#define TERN_CTX_ON(sp, stack) (sp)
#endif

// ---------------------------------------------------------------- tasks and workers
enum { TERN_S_READY = 1, TERN_S_RUNNING, TERN_S_PARKING, TERN_S_NOTIFIED, TERN_S_PARKED, TERN_S_DONE };
typedef struct tern_tcb tern_tcb;
typedef struct tern_twait { pthread_mutex_t mu; pthread_cond_t cv; uint64_t token; int done; } tern_twait;
// One wait: a task's (in its tcb) or an OS thread's (on its stack; threads don't move).
typedef struct tern_waiter {
    struct tern_waiter *next;
    struct tern_waiter *prev;     // (in a channel's or lock's queue: unlinked in O(1), see tern_wq_remove)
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
    bool quiet : 1;           // spawned while a web request was handled: its failure doesn't end the program
    bool net : 1;             // spawned by a socket's task: starts as one (TERN_TF_IO)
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
    tern_ref task_ref;        // its task[T] handle (compressed)
    tern_ref fn_ref;          // its closure while it runs (compressed; 0: none)
    int32_t timer_idx;        // position in the worker's timer heap, or -1
    uint32_t saved_len;       // bytes of frames
    uint32_t saved_cap : 24;  // words `saved` can hold
    uint32_t moved_from : 8;  // taken from worker moved_from-1: rebase its frames when restored
    uint8_t wid;              // its worker
    uint8_t state;
    bool in_inl;              // its stored frame words are in `inl` (not `saved`)
    uint8_t flags;            // TERN_TF_* (changed only by the thread running or holding the task)
    uint64_t inl[TERN_INLINE_WORDS];   // a bitmap word and the exceptions, when few
};
_Static_assert(sizeof(tern_tcb) == 80 + (sizeof(tern_ref) - 4) * 2, "a waiting task's state stays small: 80 bytes, 88 with 64-bit references");
#define TERN_TF_OWN 1          // main: runs on its own stack (never copied)
#define TERN_TF_MOVABLE 2      // parked where another worker may take it (see tern_migrate)
#define TERN_TF_OFF 4          // its frames are copied aside (not on its worker's stack)
#define TERN_TF_LONG 8         // its last run was long: it computes (spread it, don't gather it)
#define TERN_TF_IO 16          // it has read or written a socket: its work is its connection's
                               // (spread, don't gather: a waker doesn't take it)
#define TERN_TF_NETWOKEN 32    // a socket's task woke it last: it serves connections (don't hand
                               // it to another worker: tern_offload)
#define TERN_TF_PIN 64         // (times 0-3) holds something tied to its thread, like a SQLite
                               // transaction: it stays put (3 means for good)
static inline bool tern_tf(const tern_tcb *t, int f) { return (__atomic_load_n(&t->flags, __ATOMIC_ACQUIRE) & f) != 0; }
static inline void tern_tf_set(tern_tcb *t, int f, bool on) {
    if (on) __atomic_fetch_or(&t->flags, (uint8_t)f, __ATOMIC_RELEASE);
    else __atomic_fetch_and(&t->flags, (uint8_t)~f, __ATOMIC_RELEASE);
}
#define TERN_OWN(t) tern_tf(t, TERN_TF_OWN)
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
    uint64_t fnext_tick;               // the tick when a thief last looked at fnext
    tern_task *fnext_seen;             // a thief saw fnext waiting (the next look may take it)
    // spawned here, not started: a ring only this worker pushes to (a plain store), from
    // which it and idle workers take with a compare-and-swap (thieves take half at once)
    uint32_t sq_head, sq_tail;
    tern_task *sq[256];
    // spawned from other threads, or overflowing the ring: a locked list
    int fr_lock; tern_task *fh, *ftl; int64_t nfresh;
    // connections placed here (tern_spawn_conn): a locked list other workers leave alone
    // unless it waits too long, and how many connections this worker serves
    int pl_lock; tern_task *plh, *pltl; uint64_t pl_since;
    int nconn;
#ifdef _WIN32
    tern_wport port;                   // completion port (win.h)
    tern_w_stack stk[3];               // the tasks' stack, the scheduler's, the thread's own
#else
    int pfd;                           // kqueue / epoll
#endif
#if !defined(__APPLE__) && !defined(_WIN32)
    int efd;                           // eventfd for wake-ups
#endif
    int sleeping, notified;
    tern_timer *timers; int ntimers, ctimers;
    tern_tcb *tcb_pool; int ntcb, ntcb_total;
    tern_waiter *wpool;                // free wait records
    struct tern_frame_tmpl *tmpls[64]; // frame templates, by frame size (see tern_evict)
    size_t tmpl_bytes;                 // (capped at 1MB per worker)
    int nevicted;                      // tasks whose frames are copied aside right now
    int nstolen;                       // of those, taken by other workers (atomic)
    uint64_t run_t0;                   // when the running task was switched in (TERN_TICKS)
    int started;                       // its thread is running (workers start when first needed)
    int has_fds;                       // sockets were registered with its poller (else polling can wait for sleep)
    struct tern_chan *defer;           // senders to wake before the running task waits (see tern_chan_recv_ex)
    tern_tcb *acc_t; int acc_fd;       // the task here that net.accept just gave a connection, and its fd
                                       // (its next task.spawn is placed like web.serve's: tern_spawn_task)
    tern_jmp_buf fail_jb;              // where a runtime error in a task lands (in tern_arun)
    uint64_t tick;
    // for deadlock detection (each written only by this worker's thread; see tern_deadlock_check)
    int64_t nspawned, nfinished;       // tasks spawned here / finished here
    int64_t nruns;                     // times a task was run here (progress)
    int64_t nblk[4];                   // tasks here waiting, with no timeout, on each TERN_BLK_ kind
    int64_t dl_runs;                   // progress seen at the last check (-1: none)
    int64_t dl_since;                  // when that check first saw every task blocked
    char pad[64];
} tern_aw;

static tern_aw *tern_workers;
static int tern_nw;                    // number of async workers
TERN_TLS(tern_aw *tern_w;)             // this thread's worker (NULL on other threads)
TERN_TLS(int tern_scope_depth;)        // inside a `parallel:` block: wait like a thread
TERN_TLS(uint32_t tern_sel_rot;)       // (channel select's rotating start)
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

#ifdef _WIN32
#define TERN_SCHED_STACK ((size_t)256 << 10)   // (tern_aw_init makes a worker's stacks)
#else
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
#endif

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
    uint32_t cap = t->saved_cap, seq = t->seq;
    memset(t, 0, sizeof *t);
    t->saved = saved; t->saved_cap = cap;
    t->seq = seq;             // (tokens keep counting: a stale wait record of the last task here never matches)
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
#elif defined(_WIN32)
        tern_wport_wake(&w->port);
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
// Moving a waiting task to another worker. Its frames hold addresses on its worker's
// stack (frame pointers, pointers to its locals) and in that worker's stack slot (the
// heap, found by masking the frame address). They move to the same offset on the new
// worker's stack, and every word pointing into the old places is rebased. A task is
// movable only while it waits on a channel or a join with no timeout, outside any
// catch point of its own (a jmp_buf in its frames holds mangled pointers), and only
// once its frames are copied aside (so its old worker is done with them).
#if defined(__aarch64__)
static inline uint64_t tern_ticks(void) { uint64_t v; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v)); return v; }
static inline uint64_t tern_ticks_per_ms(void) { uint64_t f; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f)); return f / 1000; }
#else
static inline uint64_t tern_ticks(void) { return __builtin_ia32_rdtsc(); }
static inline uint64_t tern_ticks_per_ms(void) { return 2000000; }   // (roughly: only compared with a threshold)
#endif
// a task starts or stops holding a per-thread resource (db.h: a connection with its open transaction)
static void tern_task_pin(void *t, int d) {
    if (!t) return;
    tern_tcb *x = (tern_tcb *)t;
    int n = x->flags >> 6;
    if (n == 3) return;                    // (too many to count: pinned for good)
    __atomic_store_n(&x->flags, (uint8_t)((x->flags & 63) | ((n + d) << 6)), __ATOMIC_RELEASE);
}
static uint32_t tern_long_run;         // a task that ran longer than this computes: spread it, don't gather it
#if !defined(TERN_PORTABLE) && !defined(TERN_NO_MIGRATE) && !defined(TERN_MIGRATE)
#define TERN_MIGRATE 1
#endif
static int tern_mig_stress;            // TERN_MIGRATE_STRESS=1: move tasks at every chance (testing)
#if defined(TERN_MIGRATE) && !defined(TERN_PORTABLE)
static bool tern_migrate(tern_tcb *t, tern_aw *from, tern_aw *me) {
    int f = __atomic_load_n(&t->flags, __ATOMIC_ACQUIRE);
    if (!me || !me->cur || !(f & TERN_TF_MOVABLE) || !(f & TERN_TF_OFF)) return false;
    // gather only tasks that talk in memory: not one that computes, serves a socket, or is
    // woken by a socket's task (a queue fed by many connections would chase them around)
    if (!tern_mig_stress && ((f & (TERN_TF_LONG | TERN_TF_IO)) || (me->cur->flags & TERN_TF_IO))) return false;
    if (!t->moved_from) t->moved_from = (uint8_t)(from->id + 1);   // (where its frames' addresses point)
    t->wid = (uint8_t)me->id;
    __atomic_fetch_add(&from->nstolen, 1, __ATOMIC_RELAXED);
    me->nevicted++;
    return true;
}
#define TERN_RELOC_SLACK 512
static void tern_relocate(tern_aw *w, tern_tcb *t) {
    tern_aw *from = &tern_workers[t->moved_from - 1];
    t->moved_from = 0;
    uintptr_t otop = (uintptr_t)from->rs_top, oslot = otop - TERN_STACK;
    intptr_t d = (intptr_t)((uintptr_t)w->rs_top - otop);
    uintptr_t lo = otop - t->saved_len - TERN_RELOC_SLACK;
    uint64_t *f = (uint64_t *)(w->rs_top - t->saved_len);
    uint32_t n = t->saved_len / 8;
    for (uint32_t i = 0; i < n; i++) {
#if defined(__aarch64__)
        if (i >= 12 && i < 20) continue;         // d8-d15 in the switch frame
#else
        if (i == 0) continue;                    // mxcsr and the x87 control word
#endif
        uint64_t v = f[i];
        if ((v >= lo && v <= otop) || (v >= oslot && v < oslot + TERN_STACK_GUARD)) f[i] = v + (uint64_t)d;
    }
    t->sp = (char *)t->sp + d;
}
// TERN_MIGRATE_STRESS: every movable task goes to a different worker each time it wakes
static bool tern_stress_move(tern_tcb *t, tern_aw *w, tern_aw *me) {
    if (!tern_tf(t, TERN_TF_MOVABLE) || t->moved_from || !tern_tf(t, TERN_TF_OFF) || tern_nw < 2) return false;
    static int rr;
    tern_aw *v = NULL;
    for (int k = 0; k < tern_nw && !v; k++) {
        tern_aw *c = &tern_workers[(uint32_t)__atomic_fetch_add(&rr, 1, __ATOMIC_RELAXED) % (uint32_t)tern_nw];
        if (c != w && __atomic_load_n(&c->started, __ATOMIC_ACQUIRE)) v = c;
    }
    if (!v) return false;
    t->moved_from = (uint8_t)(w->id + 1);
    t->wid = (uint8_t)v->id;
    __atomic_fetch_add(&w->nstolen, 1, __ATOMIC_RELAXED);
    if (v == me) { me->nevicted++; tern_rq_push(me, t); }
    else { __atomic_fetch_sub(&v->nstolen, 1, __ATOMIC_RELAXED); tern_inbox_push(v, t); }
    return true;
}
#else
static inline bool tern_stress_move(tern_tcb *t, tern_aw *w, tern_aw *me) { (void)t; (void)w; (void)me; return false; }
static inline bool tern_migrate(tern_tcb *t, tern_aw *from, tern_aw *me) { (void)t; (void)from; (void)me; return false; }
static inline void tern_relocate(tern_aw *w, tern_tcb *t) { (void)w; (void)t; }
#endif
// a started task became ready: on its own worker it runs next; otherwise hand it over
static void tern_enqueue(tern_tcb *t) {
    tern_aw *w = TERN_TW(t), *me = tern_w;
    bool netwoken = me && me->cur && (me->cur->flags & TERN_TF_IO);
    if (netwoken != ((t->flags & TERN_TF_NETWOKEN) != 0)) tern_tf_set(t, TERN_TF_NETWOKEN, netwoken);
    if (TERN_UNLIKELY(tern_mig_stress) && tern_stress_move(t, w, me)) return;
    if (w == me && me->cur) {
        // woken by the running task (a channel handoff): run it next, like tokio's LIFO slot
        if (me->lifo) tern_rq_push(me, me->lifo);
        me->lifo = t;
    } else if (w == me) {
        tern_rq_push(me, t);                   // woken by the poller or a timer: in order (fair)
    } else if (tern_migrate(t, w, me)) {
        if (me->lifo) tern_rq_push(me, me->lifo);
        me->lifo = t;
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
// someone to wake: a worker asleep, or one not started yet (and nobody already looking)
static inline bool tern_could_wake(void) {
    return (__atomic_load_n(&tern_idle_workers, __ATOMIC_RELAXED) || __atomic_load_n(&tern_nstarted, __ATOMIC_RELAXED) < tern_nw) &&
           !__atomic_load_n(&tern_searching, __ATOMIC_RELAXED);
}
// A task in fnext runs once its spawner waits, and that may be never: the spawner may go on
// computing. So an idle worker is woken to have a look at it, but not for each spawn (a syscall
// each, and mostly the spawner joins at once): only when the last such wake-up is a while ago.
// One spawned sooner is seen by the worker woken then, which naps before it sleeps for good
// (tern_fnext_nap).
static uint64_t tern_fn_every;         // ticks between such wake-ups
static uint64_t tern_fn_woke;          // the last one
static void tern_fnext_waits(void) {
    uint64_t now = tern_ticks();
    if (now - __atomic_load_n(&tern_fn_woke, __ATOMIC_RELAXED) < tern_fn_every || !tern_could_wake()) return;
    __atomic_store_n(&tern_fn_woke, now, __ATOMIC_RELAXED);
    tern_wake_idle_ex(true);
}
// about to sleep: did somebody spawn just now, or does a task wait in a busy worker's fnext?
static bool tern_fnext_nap(tern_aw *me) {
    if (tern_ticks() - __atomic_load_n(&tern_fn_woke, __ATOMIC_RELAXED) < 2 * tern_fn_every) return true;
    for (int i = 0; i < tern_nw; i++)
        if (&tern_workers[i] != me && __atomic_load_n(&tern_workers[i].fnext, __ATOMIC_RELAXED)) return true;
    return false;
}
// A new task runs next on the spawning worker; when there's already one waiting there,
// that one moves to the ring, where idle workers can steal it.
static void tern_fresh_push(tern_aw *w, tern_task *t, bool local) {
    if (local) {
        tern_task *old = __atomic_exchange_n(&w->fnext, t, __ATOMIC_ACQ_REL);
        if (old) {
            tern_sq_push(w, old);
            // wake an idle worker when work starts piling up, then every 64 spawns: waking
            // one per spawn is a syscall each, and a burst of spawns wakes everybody over
            // and over (thieves that find plenty wake the next themselves)
            uint32_t n = tern_sq_len(w);
            if (n <= 1 || (n & 63) == 0) tern_wake_idle();
        } else {
            tern_fnext_waits();
        }
        return;
    }
    tern_fresh_list_push(w, t);
    if (!__atomic_load_n(&w->started, __ATOMIC_ACQUIRE)) tern_worker_start(w);
    tern_notify(w);
    tern_wake_idle();
}
// connections placed on this worker (tern_spawn_conn): its owner starts them; another
// worker takes one only once it has waited this long (its worker is stuck, or its
// thread isn't getting a core)
static uint64_t tern_pl_stale;
static inline bool tern_has_placed(tern_aw *w) { return __atomic_load_n(&w->plh, __ATOMIC_RELAXED) != NULL; }
static tern_task *tern_placed_pop(tern_aw *w) {
    if (!tern_has_placed(w)) return NULL;
    tern_alock(&w->pl_lock);
    tern_task *t = w->plh;
    if (t) {
        __atomic_store_n(&w->pl_since, tern_ticks(), __ATOMIC_RELAXED);   // (the next one's wait starts now)
        __atomic_store_n(&w->plh, TERN_FNEXT(t), __ATOMIC_RELEASE);
        if (!w->plh) w->pltl = NULL;
    }
    tern_aunlock(&w->pl_lock);
    return t;
}
static tern_task *tern_fresh_pop(tern_aw *w) {
    // the task spawned last runs first, as fnext promises: the older ones wait in the ring,
    // where idle workers can take them (fnext itself is out of their reach once this worker
    // moves on: taken last, it waited behind a whole task, CPU-bound fan-outs half serial)
    if (__atomic_load_n(&w->fnext, __ATOMIC_RELAXED)) {
        tern_task *n = __atomic_exchange_n(&w->fnext, NULL, __ATOMIC_ACQ_REL);
        if (n) return n;
    }
    tern_task *t = tern_placed_pop(w);
    if (t) return t;
    t = tern_sq_pop(w);
    if (t) return t;
    if (__atomic_load_n(&w->nfresh, __ATOMIC_RELAXED)) {
        tern_alock(&w->fr_lock);
        t = w->fh;
        if (t) { w->fh = TERN_FNEXT(t); if (!w->fh) w->ftl = NULL; w->nfresh--; }
        tern_aunlock(&w->fr_lock);
        if (t) return t;
    }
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
        // a connection placed there that has waited too long
        if (__atomic_load_n(&v->plh, __ATOMIC_ACQUIRE) && tern_ticks() - __atomic_load_n(&v->pl_since, __ATOMIC_RELAXED) > tern_pl_stale) {
            tern_task *t = tern_placed_pop(v);
            if (t) return t;
        }
        // its next task has waited since an earlier look (the worker has been running one
        // task all along): take it
        tern_task *fn_ = __atomic_load_n(&v->fnext, __ATOMIC_RELAXED);
        if (!fn_) continue;
        uint64_t tick = __atomic_load_n(&v->tick, __ATOMIC_RELAXED);
        bool same = __atomic_exchange_n(&v->fnext_tick, tick, __ATOMIC_RELAXED) == tick;
        if (__atomic_exchange_n(&v->fnext_seen, fn_, __ATOMIC_RELAXED) == fn_ && same &&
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
// (a fresh look at the thread-local after a switch: the task may be on another thread now)
__attribute__((noinline)) static void tern_set_catch(tern_jmp_buf *c) { tern_catch = c; }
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
    if (!b || !(TERN_OWN(t) ? w->rs_owner == b : TERN_OWN(b)) || TERN_UNLIKELY(tern_mig_stress)) return false;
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
// tasks will end: a timer, I/O, the blocking pool). A cancelled task fails here (TERN_PC_FAIL),
// or returns true (TERN_PC_LEAVE: the caller leaves the queues its wait record is in and
// fails, or, when its wait was completed anyway, carries on to fail at its next wait), or
// waits on (TERN_PC_IGNORE: for something that must end before the task can).
enum { TERN_PC_FAIL, TERN_PC_LEAVE, TERN_PC_IGNORE };
__attribute__((always_inline)) static inline bool tern_park_c(tern_tcb *t, int kind, int on_cancel) {
    if (TERN_UNLIKELY(TERN_TT(t)->cancelled) && on_cancel != TERN_PC_IGNORE &&
        tern_wait_cancel(t, __atomic_load_n(&t->token, __ATOMIC_ACQUIRE))) {
        if (t->timer_idx >= 0) tern_timer_del(TERN_TW(t), t);
        if (on_cancel) return true;
        tern_cancelled_fail(t);
    }
    if (TERN_UNLIKELY(TERN_TW(t)->defer != NULL)) tern_defer_flush(TERN_TW(t));
    uint8_t s = TERN_S_NOTIFIED;
    // (usually nobody completed the wait yet: a plain load first spares a failing CAS)
    if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != TERN_S_NOTIFIED ||
        !__atomic_compare_exchange_n(&t->state, &s, TERN_S_RUNNING, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        tern_jmp_buf *c = tern_catch;
        tern_aw *w = TERN_TW(t);
        if (kind >= 0) {
            TERN_BUMP(w->nblk[kind], 1);
            if (TERN_OWN(t)) tern_main_blk = kind;
        }
        bool movable = kind >= 0 && kind != TERN_BLK_SHARED && t->flags < TERN_TF_PIN && !(t->flags & TERN_TF_OWN) && c == &w->fail_jb;
        if (movable) tern_tf_set(t, TERN_TF_MOVABLE, true);
        if (!tern_switch_direct(w, t)) tern_ctx_swap(&t->sp, w->sched_sp);
        if (movable) tern_tf_set(t, TERN_TF_MOVABLE, false);
        tern_aw *now = TERN_TW(t);             // (maybe another worker: see tern_migrate)
        if (kind >= 0) {
            TERN_BUMP(now->nblk[kind], -1);    // (deadlock detection sums them over workers)
            if (TERN_OWN(t)) tern_main_blk = TERN_BLK_NONE;
        }
        tern_set_catch(c == &w->fail_jb ? &now->fail_jb : c);
    }
    if (t->timer_idx >= 0) tern_timer_del(TERN_TW(t), t);
    if (TERN_UNLIKELY(TERN_TT(t)->cancelled)) {
        if (on_cancel) return true;
        tern_cancelled_fail(t);
    }
    return false;
}
static void tern_park_k(tern_tcb *t, int kind) { tern_park_c(t, kind, TERN_PC_FAIL); }
static bool tern_park_leave(tern_tcb *t, int kind) { return tern_park_c(t, kind, TERN_PC_LEAVE); }
static inline void tern_park(tern_tcb *t) { tern_park_k(t, TERN_BLK_NONE); }
// other tasks are ready to run on this worker (so a task with more work at hand, like a
// connection with pipelined requests, should let them go first: tern_yield)
static inline bool tern_worker_has_ready(void) {
    tern_aw *w = tern_w;
    return w && !tern_scope_depth && (w->lifo || w->rh || __atomic_load_n(&w->ih, __ATOMIC_RELAXED));
}
// hand work to another worker? only when this one has a backlog (2+ tasks waiting) and some
// other worker is idle to take it (with one worker, all busy, or no queue, it only costs)
static inline bool tern_worker_backlog(void) {
    tern_aw *w = tern_w;
    if (!w || tern_scope_depth) return false;
    int n = (w->lifo != NULL) + (w->rh != NULL) + (w->rh && w->rh->next) + (__atomic_load_n(&w->ih, __ATOMIC_RELAXED) != NULL);
    return n >= 2;
}
static inline bool tern_worker_should_offload(void) {
    return tern_nw > 1 && tern_worker_backlog() &&
           (__atomic_load_n(&tern_idle_workers, __ATOMIC_RELAXED) > 0 || __atomic_load_n(&tern_searching, __ATOMIC_RELAXED) > 0);
}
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
// the same, but a cancelled task returns true instead of failing: the caller takes its wait
// record out of the queue it's in first (see tern_park_c). Whoever completes a wait sets
// its `ok`, so a cancelled task can tell whether it was completed anyway.
static bool tern_waiter_wait_leave(tern_tcb *me, tern_waiter *wt, tern_twait *tw, int64_t timeout_ns, int kind) {
    if (!me) { tern_waiter_wait_k(me, wt, tw, timeout_ns, kind); return false; }
    if (timeout_ns >= 0) tern_timer_add(TERN_TW(me), me, tern_mono_ns() + timeout_ns, wt->token);
    return tern_park_leave(me, timeout_ns >= 0 ? TERN_BLK_NONE : kind);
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
    int hup;                       // the poller reported the peer's end (EOF): never skip a read
    int home;                      // counted in this worker's nconn (plus 1; 0: not counted)
    int regw;                      // the worker whose poller has it (plus 1; 0: not registered)
    int shared;                    // tasks on several workers use it at once: its registration stays put
    int mv;                        // (a lock: its registration moves one worker at a time)
                                   // (runtime/net.h sets it for a Redis connection)
#ifdef _WIN32
    tern_afd_op *op;               // the open request about it (under mv); any other's answer is stale
#endif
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
// a connection's count moves with its registration (see tern_spawn_conn)
static void tern_fd_home(tern_fd *st, tern_aw *w) {
    int h = st->home;
    if (h == (w ? w->id + 1 : 0)) return;
    if (h) __atomic_fetch_sub(&tern_workers[h - 1].nconn, 1, __ATOMIC_RELAXED);
    if (w) __atomic_fetch_add(&w->nconn, 1, __ATOMIC_RELAXED);
    st->home = w ? w->id + 1 : 0;
}
#ifndef _WIN32
static void tern_poll_add(tern_aw *w, int fd, tern_fd *st) {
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
static void tern_poll_register(tern_aw *w, int fd, tern_fd *st) {
    if (__atomic_exchange_n(&st->reg, 1, __ATOMIC_ACQ_REL)) {
        // Registered with another worker's poller: its events would reach this task through
        // that worker (a hand-off to this one's inbox, and often a second thread woken up). A
        // socket that one task at a time uses, like a pooled database connection that tasks
        // on every worker take turns with, moves to this worker's poller when it changes
        // hands. A shared one (a Redis connection with callers on several workers, whose
        // readers take turns) stays put rather than bounce between pollers.
        // Moves happen one at a time under st->mv, so the registration always ends up on the
        // poller regw names: two unlocked moves (a reader on one worker, a writer on another)
        // could interleave add, add, delete, delete and leave it on neither. And a socket
        // that a task on another worker is waiting on right now is shared: moving it would
        // take the registration from under that task, and its next wait would move it back.
        int at = __atomic_load_n(&st->regw, __ATOMIC_ACQUIRE);
        if (!at || at == w->id + 1 || __atomic_load_n(&st->shared, __ATOMIC_RELAXED)) return;
        tern_alock(&st->mv);
        at = __atomic_load_n(&st->regw, __ATOMIC_ACQUIRE);
        tern_tcb *r = __atomic_load_n(&st->rt, __ATOMIC_ACQUIRE), *wr = __atomic_load_n(&st->wt, __ATOMIC_ACQUIRE);
        if ((r && TERN_TW(r) != w) || (wr && TERN_TW(wr) != w)) __atomic_store_n(&st->shared, 1, __ATOMIC_RELAXED);
        else if (at && at != w->id + 1 && !__atomic_load_n(&st->shared, __ATOMIC_RELAXED)) {
            __atomic_store_n(&w->has_fds, 1, __ATOMIC_RELAXED);
            tern_poll_add(w, fd, st);           // (added first: an event already pending is reported here)
#ifdef __APPLE__
            struct kevent64_s ev[2];
            EV_SET64(&ev[0], fd, EVFILT_READ, EV_DELETE, 0, 0, 0, 0, 0);
            EV_SET64(&ev[1], fd, EVFILT_WRITE, EV_DELETE, 0, 0, 0, 0, 0);
            kevent64(tern_workers[at - 1].pfd, ev, 2, NULL, 0, 0, NULL);
#else
            epoll_ctl(tern_workers[at - 1].pfd, EPOLL_CTL_DEL, fd, NULL);
#endif
            __atomic_store_n(&st->regw, w->id + 1, __ATOMIC_RELEASE);
            if (st->home) tern_fd_home(st, w);
        }
        tern_aunlock(&st->mv);
        return;
    }
    if (st->home) tern_fd_home(st, w);        // (taken by another worker before it waited)
    __atomic_store_n(&w->has_fds, 1, __ATOMIC_RELAXED);
    tern_alock(&st->mv);
    __atomic_store_n(&st->regw, w->id + 1, __ATOMIC_RELEASE);
    tern_poll_add(w, fd, st);
    tern_aunlock(&st->mv);
}
#else
// Windows: a completion port answers a question once, so a wait asks (tern_fd_wait, once the task
// is registered), and nothing is reported for a socket nobody waits on. A socket has one question
// open at a time (runtime/win.h): a task that waits to write while another waits to read takes
// the open one back and asks both.
static void tern_poll_register(tern_aw *w, int fd, tern_fd *st) {
    (void)fd;
    if (__atomic_exchange_n(&st->reg, 1, __ATOMIC_ACQ_REL)) return;
    if (st->home) tern_fd_home(st, w);
    __atomic_store_n(&w->has_fds, 1, __ATOMIC_RELAXED);
}
static inline void tern_fd_ready(tern_fd *st, bool rd, bool wr);
static bool tern_poll_ask(tern_aw *w, int fd, tern_fd *st, bool wr) {
    int dirs = wr ? 2 : 1;
    __atomic_store_n(&w->has_fds, 1, __ATOMIC_RELAXED);
    tern_alock(&st->mv);
    tern_afd_op *was = st->op;
    bool ok = was && (was->dirs & dirs);              // (an earlier wait's question still stands)
    if (!ok) {
        if (was) { dirs |= was->dirs; CancelIoEx(was->afd, (OVERLAPPED *)&was->iosb); }   // (its answer comes, stale)
        st->op = tern_wport_arm(&w->port, fd, dirs, st);
        ok = st->op != NULL;
    }
    tern_aunlock(&st->mv);
    if (!ok && was) tern_fd_ready(st, true, true);    // (nobody is left to wake the other task)
    return ok;
}
static void tern_poll_answer(tern_aw *w, tern_afd_op *op) {
    tern_fd *st = (tern_fd *)op->key;
    ULONG e = op->iosb.Status >= 0 && op->info.NumberOfHandles ? op->info.Handles[0].Events : TERN_AFD_ABORT;
    ULONG gone = e & (TERN_AFD_ABORT | TERN_AFD_LOCAL_CLOSE | TERN_AFD_CONNECT_FAIL);
    bool rd = gone || (e & (TERN_AFD_RECEIVE | TERN_AFD_DISCONNECT | TERN_AFD_ACCEPT)), wr = gone || (e & TERN_AFD_SEND);
    tern_alock(&st->mv);
    bool stale = st->op != op;
    if (!stale) {
        int left = op->dirs & ~((rd ? 1 : 0) | (wr ? 2 : 0));      // still waited for: ask again
        st->op = left ? tern_wport_arm(&w->port, op->fd, left, st) : NULL;
        if (left && !st->op) rd = wr = true;
    }
    tern_aunlock(&st->mv);
    free(op);
    if (stale) return;
    if (e & (TERN_AFD_DISCONNECT | TERN_AFD_ABORT)) __atomic_store_n(&st->hup, 1, __ATOMIC_SEQ_CST);
    tern_fd_ready(st, rd, wr);
}
static void tern_poll_drop(tern_fd *st) {             // the socket is gone: so is its question
    tern_alock(&st->mv);
    st->op = NULL;
    tern_aunlock(&st->mv);
}
#endif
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
// shutdown() both ways, which ends the waits of the tasks using fd (Windows tells the peer only)
static void tern_fd_shutdown(int fd) {
    shutdown(fd, SHUT_RDWR);
#ifdef _WIN32
    tern_fd *st = tern_fdst(fd);
    __atomic_store_n(&st->hup, 1, __ATOMIC_SEQ_CST);
    tern_fd_ready(st, true, true);
#endif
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
#ifdef _WIN32
    if (!tern_poll_ask(TERN_TW(t), fd, st, want_write) && tern_wait_cancel(t, tok)) {
        __atomic_store_n(who, NULL, __ATOMIC_RELAXED);
        return true;                       // (not a socket that can be waited on: the next call says why)
    }
#endif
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
    tern_tcb *t = tern_cur();
    if (t && !(t->flags & TERN_TF_IO)) tern_tf_set(t, TERN_TF_IO, true);   // (a socket's task: see TERN_TF_IO)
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
    tern_fd_home(st, NULL);
    st->reg = 0; st->rready = st->wready = 0; st->rt = st->wt = NULL; st->kind = 0; st->eof = 0; st->hup = 0;
    st->regw = 0; st->shared = 0;
#ifdef _WIN32
    tern_poll_drop(st);
#endif
    close(fd);
    // the slot is free again: the next socket with this number starts fresh (extern code may open
    // sockets without tern_fd_open). Unless another thread has that socket already: the number was
    // up for reuse from the close on, and its use count is not ours to clear.
    uint32_t mine = TERN_FD_CLOSING | TERN_FD_CLOSED;
    __atomic_compare_exchange_n(&st->use, &mine, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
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
    // Ends what others are doing on it. When nobody is, it closes just below: a goodbye here would
    // come before the reset that SO_LINGER asks for (and end a copy another process has).
    if ((u & ~(TERN_FD_CLOSING | TERN_FD_CLOSED)) != 0 || __atomic_load_n(&st->rt, __ATOMIC_SEQ_CST) || __atomic_load_n(&st->wt, __ATOMIC_SEQ_CST))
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
    tern_fd_home(st, NULL);
    st->buf = NULL; st->blen = st->boff = st->bcap = 0;
    st->reg = 0;                   // (closing an fd drops its kqueue / epoll registration)
    st->regw = 0; st->shared = 0;
    st->rt = st->wt = NULL;
    st->kind = kind;
    st->eof = 0;
    st->drained = 0;
    st->hup = 0;
    st->rready = st->wready = 0;
#ifdef _WIN32
    tern_poll_drop(st);
#endif
    __atomic_store_n(&st->use, 0, __ATOMIC_RELEASE);
    return st;
}
// forget a closed fd's state (the poller drops closed fds by itself)
static void tern_fd_forget(int fd) {
    tern_fd *st = tern_fdst(fd);
    free(st->buf);
    tern_fd_home(st, NULL);
#ifdef _WIN32
    tern_poll_drop(st);
#endif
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
        // data and the peer's FIN can come in one edge: remember the FIN (see tern_sock_drained)
        if (evs[i].filter == EVFILT_READ && (evs[i].flags & EV_EOF)) __atomic_store_n(&st->hup, 1, __ATOMIC_SEQ_CST);
        tern_fd_ready(st, evs[i].filter == EVFILT_READ, evs[i].filter == EVFILT_WRITE);
    }
#elif defined(_WIN32)
    OVERLAPPED_ENTRY evs[256];
    int n = tern_wport_wait(&w->port, evs, 256, timeout_ns);
    for (int i = 0; i < n; i++) {
        tern_afd_op *op = (tern_afd_op *)(void *)evs[i].lpOverlapped;
        if (!op) { __atomic_store_n(&w->notified, 0, __ATOMIC_SEQ_CST); continue; }
        tern_poll_answer(w, op);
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
        if (e & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)) __atomic_store_n(&((tern_fd *)evs[i].data.ptr)->hup, 1, __ATOMIC_SEQ_CST);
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
    if (++w->nevicted - __atomic_load_n(&w->nstolen, __ATOMIC_RELAXED) > 256 && n <= TERN_TMPL_MAX_WORDS) {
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
            tern_tf_set(o, TERN_TF_OFF, true);
            return;
        }
    }
    memcpy(tern_saved_room(o, n), f, len);            // no template fits: a plain copy
    tern_tf_set(o, TERN_TF_OFF, true);
}
// put a task's frames back on the shared stack
static void tern_restore(tern_aw *w, tern_tcb *t) {
    w->nevicted--;
    tern_tf_set(t, TERN_TF_OFF, false);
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
    if (task->net) t->flags = TERN_TF_IO;
    task->tcb = t;
    __atomic_store_n(&task->started, 1, __ATOMIC_RELEASE);
    t->state = TERN_S_READY;
    return t;
}

static void tern_arun(tern_aw *w, tern_tcb *t) {
    if (!TERN_OWN(t) && w->rs_owner != t) {
        tern_evict(w);
        if (!t->sp) t->sp = TERN_CTX_ON(tern_ctx_new(w->rs_top, tern_task_main, t), &w->stk[0]);
        else { tern_restore(w, t); if (TERN_UNLIKELY(t->moved_from)) tern_relocate(w, t); }
        w->rs_owner = t;
    }
    t->state = TERN_S_RUNNING;
    w->cur = t;
    TERN_BUMP(w->nruns, 1);
    tern_scope_depth = 0;          // (a task never switches inside `parallel:`; an error may have left it set)
    if (TERN_UNLIKELY(tern_setjmp(w->fail_jb))) {
        // a runtime error in the task: its frames are simply dropped (like any unwinding
        // runtime error, values they held aren't freed), and it ends as failed
#ifdef _WIN32
        tern_w_stack_on(&w->stk[1]);
#endif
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
    w->run_t0 = tern_ticks();
    tern_ctx_swap(&w->sched_sp, t->sp);
    tern_tf_set(w->cur, TERN_TF_LONG, tern_ticks() - w->run_t0 > tern_long_run);
    tern_switched_out(w);
}
// the task that just switched to the scheduler: parked, ready again, or finished
static void tern_switched_out(tern_aw *w) {
    tern_tcb *t = w->cur;
    w->cur = NULL;
    tern_catch = NULL;                         // (the scheduler itself catches nothing)
    uint8_t s = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
    if (TERN_UNLIKELY(tern_mig_stress) && s == TERN_S_PARKING && tern_tf(t, TERN_TF_MOVABLE) && w->rs_owner == t) tern_evict(w);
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
            __atomic_load_n(&v->ih, __ATOMIC_RELAXED) || tern_has_fresh(v) || tern_has_placed(v))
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
    // a connection placed on some worker and not started yet: sleep 1ms at most, then take it
    // if it has waited too long (tern_steal_fresh). Its worker was notified; this only makes
    // sure a lost notification costs a millisecond, not a hang (I/O waits aren't deadlocks).
    if (wait < 0 || wait > 1000000)
        for (int i = 0; i < tern_nw; i++)
            if (tern_has_placed(&tern_workers[i])) return 1000000;
    if ((wait < 0 || wait > 1000000) && tern_fnext_nap(w)) return 1000000;
#ifdef TERN_WITH_HTTP
    return wait;                         // (the old server's threads wake tasks from outside)
#endif
    if (wait >= 0 || !tern_main_worker0) return wait;
    int64_t nblk[4], runs;
    if (!tern_all_blocked(nblk, &runs)) { w->dl_runs = -1; return wait; }
    // no task run for a full second of blocked checks. (Two checks with no run between them
    // aren't enough: a spurious wake-up can bring the second one microseconds after the
    // first, while a task that just handed a lock over is preempted before queueing the
    // new holder; under load that faked a deadlock in a busy program.)
    int64_t now = tern_mono_ns();
    if (w->dl_runs != runs) { w->dl_runs = runs; w->dl_since = now; }
    else if (now - w->dl_since >= 1000000000) tern_deadlock_fail(nblk);
    return 100 * 1000000;
}

#if defined(TERN_MIGRATE) && !defined(TERN_PORTABLE)
// A ready task that computes (its last run was long), with more work queued here and a
// worker asleep: hand it to that worker, frames and all (Go's work stealing, pushed).
static bool tern_offload(tern_aw *w, tern_tcb *t) {
    int f = __atomic_load_n(&t->flags, __ATOMIC_ACQUIRE);
    if (!(f & TERN_TF_MOVABLE) || t->moved_from || !(f & TERN_TF_OFF)) return false;
    // (a real backlog: two more tasks ready here. With one, handing it over costs a wake-up and
    // a cold cache for little: a queue's actor bounced between cores that way)
    int more = (w->lifo != NULL) + (w->rh != NULL) + (w->rh && w->rh->next);
    // (and not a socket's task, or one they feed: its poller and its peers are here)
    if (!tern_mig_stress && (!(f & TERN_TF_LONG) || (f & (TERN_TF_IO | TERN_TF_NETWOKEN)) || more < 2 ||
                             !__atomic_load_n(&tern_idle_workers, __ATOMIC_RELAXED)))
        return false;
    for (int i = 1; i < tern_nw; i++) {
        tern_aw *v = &tern_workers[(w->id + i) % tern_nw];
        if (!__atomic_load_n(&v->started, __ATOMIC_ACQUIRE)) continue;
        if (!tern_mig_stress && !__atomic_load_n(&v->sleeping, __ATOMIC_RELAXED)) continue;
        if (!t->moved_from) t->moved_from = (uint8_t)(w->id + 1);   // (not yet restored since its last move)
        t->wid = (uint8_t)v->id;
        __atomic_fetch_add(&w->nstolen, 1, __ATOMIC_RELAXED);
        __atomic_fetch_sub(&v->nstolen, 1, __ATOMIC_RELAXED);
        tern_inbox_push(v, t);
        return true;
    }
    return false;
}
#else
static inline bool tern_offload(tern_aw *w, tern_tcb *t) { (void)w; (void)t; return false; }
#endif
static void tern_sched_loop(tern_aw *w) {
    for (;;) {
        tern_tcb *t = tern_next_ready(w);
        if (t && TERN_UNLIKELY(tern_offload(w, t))) continue;
        if (t) { tern_arun(w, t); continue; }
        tern_task *f = tern_fresh_pop(w);
        if (f) {
            // starting one while more wait here, and nobody is looking for work: wake a worker
            // (as Go's wakep). A task that computes never waits, so it only spreads before
            // it starts; without this, tasks a busy handler spawned could run one by one here
            if (tern_could_wake() && tern_has_fresh(w))
                tern_wake_idle_ex(true);           // (it starts a worker that isn't running yet, if none is idle)
            tern_arun(w, tern_start_task(w, f));
            continue;
        }
        int64_t wait = tern_timers_fire(w);
        if (w->lifo || w->rh) continue;
#if defined(TERN_MIGRATE) && !defined(TERN_PORTABLE)
        // going idle: a parked task that another worker may want gets its frames copied aside
        // (then that worker can take it); one that would only come back here stays put
        if (w->rs_owner && (w->rs_owner->flags & (TERN_TF_MOVABLE | TERN_TF_LONG | TERN_TF_IO)) == TERN_TF_MOVABLE &&
            __atomic_load_n(&w->rs_owner->state, __ATOMIC_ACQUIRE) == TERN_S_PARKED)
            tern_evict(w);
#endif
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
                if (__atomic_load_n(&w->ih, __ATOMIC_RELAXED) || tern_has_fresh(w) || tern_has_placed(w)) { found = true; break; }
            }
            if (!found && (spin & 7) == 7 && w->has_fds) {
                tern_poll(w, 0);
                if (w->lifo || w->rh) found = true;
            }
        }
        __atomic_sub_fetch(&tern_searching, 1, __ATOMIC_SEQ_CST);
        if (!f && !spins) f = tern_steal_fresh(w);
        if (f) {
            // unstarted tasks left (here or anywhere): pass the wake-up on, now that this worker
            // no longer counts as searching (from inside the search it saw itself and did nothing)
            if (tern_could_wake()) {
                bool more = tern_has_fresh(w);
                for (int i = 0; i < tern_nw && !more; i++) more = tern_has_fresh(&tern_workers[i]);
                if (more) tern_wake_idle_ex(true);
            }
            tern_arun(w, tern_start_task(w, f));
            continue;
        }
        if (found) continue;
        // nothing to do: sleep in the poller until an event, a timer, or a notification
        __atomic_store_n(&w->sleeping, 1, __ATOMIC_SEQ_CST);
        __atomic_fetch_add(&tern_idle_workers, 1, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&w->ih, __ATOMIC_SEQ_CST) && !tern_has_fresh(w) && !tern_has_placed(w)) {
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
static int64_t tern_ncancelling;              // cancelled tasks that haven't ended yet (main waits for them)
static void tern_task_finish(tern_task *task) {
    TERN_BUMP(tern_w->nfinished, 1);
    tern_block_lock(&task->lock);
    if (task->cancelled) __atomic_sub_fetch(&tern_ncancelling, 1, __ATOMIC_RELAXED);
    task->tcb = NULL;
    __atomic_store_n(&task->done, 1, __ATOMIC_RELEASE);
    tern_waiter *j = task->joiners, *claimed = NULL;
    task->joiners = NULL;
    for (tern_waiter *n; j; j = n) {          // claim under the lock, wake after it
        n = j->next;
        if (tern_claim(j)) { j->ok = 1; j->next = claimed; claimed = j; }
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
// task-locals (locals.h): a table per task that uses them, in a side table
struct tern_tl;
static int64_t tern_tl_tasks;                  // tasks with a table (0: nothing to look up)
TERN_TLS(struct tern_tl *tern_tl_thread;)
static void tern_tl_inherit(tern_task *child);
static void tern_tl_forget(uint64_t task);
static uint64_t tern_cur_task_id(void) {        // for error reports
    tern_tcb *t = tern_cur();
    return t ? t->task_ref : 0;
}
static void tern_task_drop(tern_obj *o) {
    tern_task *task = (tern_task *)o;
    if (TERN_UNLIKELY(__atomic_load_n(&tern_tl_tasks, __ATOMIC_ACQUIRE))) tern_tl_forget(tern_ref_bits(tern_enc(task)));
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
static tern_task *tern_task_new(tern_fnv *f, void (*run)(tern_fnv *, void *), const tern_ty *rty) {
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
    if (me && (me->flags & TERN_TF_IO)) task->net = true;       // (a connection's helper: its writer, say)
    if (TERN_UNLIKELY(__atomic_load_n(&tern_tl_tasks, __ATOMIC_RELAXED) || tern_tl_thread)) tern_tl_inherit(task);
    if (w) TERN_BUMP(w->nspawned, 1);
    else __atomic_fetch_add(&tern_nspawned_ext, 1, __ATOMIC_RELAXED);
    return task;
}
// spawn: the new task runs next on this worker, or on whichever worker steals it
// (stealable: queue it where idle workers look first, and wake one: for work the spawner
// hands off because its own worker is busy)
static tern_task *tern_spawn_task_ex(tern_fnv *f, void (*run)(tern_fnv *, void *), const tern_ty *rty, bool stealable) {
    tern_task *task = tern_task_new(f, run, rty);
    tern_aw *w = tern_w;
    if (w && stealable) {
        tern_fresh_list_push(w, task);
        tern_wake_idle_ex(true);
    } else if (w && !tern_scope_depth) {
        tern_fresh_push(w, task, true);
    } else {
        tern_fresh_push(&tern_workers[__atomic_fetch_add(&tern_rr, 1, __ATOMIC_RELAXED) % tern_nw], task, false);
    }
    return task;
}
static tern_task *tern_spawn_conn(int fd, tern_fnv *f, void (*run)(tern_fnv *, void *), const tern_ty *rty);
// A task that has just accepted a connection (net.accept) and spawns: that's the
// connection's task (`task.spawn(fn() serve(conn))`), placed like web.serve's. Only while
// the socket isn't registered with a poller yet (nobody waited on it): a wrong guess costs
// placement, never correctness.
static tern_task *tern_spawn_task(tern_fnv *f, void (*run)(tern_fnv *, void *), const tern_ty *rty) {
    tern_aw *w = tern_w;
    if (w && w->acc_t && w->acc_t == tern_cur()) {
        int fd = w->acc_fd;
        w->acc_t = NULL;
        tern_fd *st = tern_fdst(fd);
        if (st->kind == 2 && !__atomic_load_n(&st->reg, __ATOMIC_ACQUIRE)) return tern_spawn_conn(fd, f, run, rty);
    }
    return tern_spawn_task_ex(f, run, rty, false);
}
// A server's new connection (socket fd): its task goes to the worker serving the fewest
// connections, which it then stays on (its socket is registered with that worker's
// poller). Left to work stealing, whichever worker was idle at the moment (usually the
// accepting one) took most of a burst of new connections, and kept them for good.
static tern_task *tern_spawn_conn(int fd, tern_fnv *f, void (*run)(tern_fnv *, void *), const tern_ty *rty) {
    if (!tern_w || tern_scope_depth || tern_nw < 2) {
        tern_scope_depth++;                    // (round-robin, as for a spawn outside the tasks)
        tern_task *t = tern_spawn_task(f, run, rty);
        tern_scope_depth--;
        return t;
    }
    tern_task *task = tern_task_new(f, run, rty);
    tern_aw *v = NULL;
    int start = (int)((uint32_t)__atomic_fetch_add(&tern_rr, 1, __ATOMIC_RELAXED) % (uint32_t)tern_nw);
    int64_t best = INT64_MAX;
    uint64_t now = tern_ticks();
    for (int k = 0; k < tern_nw; k++) {
        tern_aw *c = &tern_workers[(start + k) % tern_nw];
        int64_t n = __atomic_load_n(&c->nconn, __ATOMIC_RELAXED);
        // (not one that has been running one task for a while, a handler computing, unless all are)
        if (__atomic_load_n(&c->cur, __ATOMIC_RELAXED) && now - __atomic_load_n(&c->run_t0, __ATOMIC_RELAXED) > tern_pl_stale)
            n += (int64_t)1 << 32;
        if (n < best) { best = n; v = c; }
    }
    tern_fd_home(tern_fdst(fd), v);
    TERN_FNEXT(task) = NULL;
    tern_alock(&v->pl_lock);
    if (v->pltl) TERN_FNEXT(v->pltl) = task;
    else { __atomic_store_n(&v->pl_since, tern_ticks(), __ATOMIC_RELAXED); __atomic_store_n(&v->plh, task, __ATOMIC_RELEASE); }
    v->pltl = task;
    tern_aunlock(&v->pl_lock);
    if (!__atomic_load_n(&v->started, __ATOMIC_ACQUIRE)) tern_worker_start(v);
    else if (v != tern_w) tern_notify(v);
    return task;
}
// join: wait for the task, then copy its result into out (a +1 reference)
static void tern_join_wait(tern_task *task, int line);
static void tern_join(tern_task *task, void *out, int line) {
    tern_join_wait(task, line);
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
// the same, but a failed task returns false (its error in tern_panic_msg) instead of raising it
static bool tern_join_ok(tern_task *task, void *out) {
    tern_join_wait(task, 0);
    task->joined = true;
    if (task->failed) {
        snprintf(tern_panic_msg, sizeof tern_panic_msg, "%s", task->u.err ? task->u.err : "task failed");
        return false;
    }
    if (task->rty && out) {
        memcpy(out, task->u.result, task->rty->size);
        if (task->rty->rt) task->rty->rt(out);
    }
    return true;
}
static void tern_join_wait(tern_task *task, int line) {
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
            if (TERN_UNLIKELY(tern_waiter_wait_leave(me, wt, &tw, -1, TERN_BLK_JOIN)) && wt->ok != 1) {
                tern_block_lock(&task->lock);          // cancelled: leave the joiners
                for (tern_waiter **p = &task->joiners; *p; p = &(*p)->next)
                    if (*p == wt) { *p = wt->next; break; }
                tern_block_unlock(&task->lock);
                tern_waiter_end(me, wt);
                tern_cancelled_fail(me);
            }
            tern_waiter_end(me, wt);
        } else {
            tern_block_unlock(&task->lock);
        }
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
        if (!task->cancelled) __atomic_add_fetch(&tern_ncancelling, 1, __ATOMIC_RELAXED);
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
    int64_t len;
    tern_waiter *sq;              // (closed, len, sq: what a select's look reads, together at the front)
    const tern_ty *ty;
    int64_t cap, head, bcap;
    char *buf;
    tern_waiter *rq, *rqt, *sqt;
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
// Waiter queues are doubly linked: a select waits in every channel's queue and leaves
// all but one of them when it wakes (a walk to find itself there was quadratic when
// thousands of tasks select on one shared channel).
static inline void tern_wq_push(tern_waiter **h, tern_waiter **tl, tern_waiter *w) {
    w->next = NULL; w->prev = *tl; w->linked = true;
    if (*tl) (*tl)->next = w; else *h = w;
    *tl = w;
}
static inline void tern_wq_push_front(tern_waiter **h, tern_waiter **tl, tern_waiter *w) {
    w->prev = NULL; w->next = *h; w->linked = true;
    if (*h) (*h)->prev = w; else *tl = w;
    *h = w;
}
static inline tern_waiter *tern_wq_pop(tern_waiter **h, tern_waiter **tl) {
    tern_waiter *w = *h;
    if (w) {
        *h = w->next;
        if (*h) (*h)->prev = NULL; else *tl = NULL;
        w->linked = false;
    }
    return w;
}
static inline void tern_wq_remove(tern_waiter **h, tern_waiter **tl, tern_waiter *w) {
    if (!w->linked) return;
    if (w->prev) w->prev->next = w->next; else *h = w->next;
    if (w->next) w->next->prev = w->prev; else *tl = w->prev;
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
    bool cancelled = tern_waiter_wait_leave(me, wt, &tw, timeout_ns, sending ? TERN_BLK_SEND : TERN_BLK_RECV);
    int ok = wt->ok;
    if (ok == -2) {                 // timed out (or cancelled): unlink if still queued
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
    if (TERN_UNLIKELY(cancelled) && ok != 1) {
        if (sending && c->ty->rl) c->ty->rl(v);       // (not sent: still ours)
        tern_cancelled_fail(me);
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
    __atomic_store_n(&c->closed, true, __ATOMIC_RELEASE);   // (select looks without the lock)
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
    int64_t deadline = timeout_ns > 0 ? tern_mono_ns() + timeout_ns : 0;
    for (;;) {
        // look without waiting, from a rotating start so no channel is favored
        int64_t closed = 0, start = tern_sel_rot++ % (uint64_t)n;
        for (int64_t k = 0; k < n; k++) {
            int64_t i = start + k < n ? start + k : start + k - n;
            tern_chan *c = chs[i];
            // (a look without the lock first: most of a wide select's channels are empty,
            // and locking each one makes every channel's line dirty. A value that arrives
            // after this look is seen when the wait registers, under the lock.)
            // (closed first: once it's set no value comes, so an empty look after it is final)
            bool cl = __atomic_load_n(&c->closed, __ATOMIC_ACQUIRE);
            if (!__atomic_load_n(&c->len, __ATOMIC_ACQUIRE) && !__atomic_load_n(&c->sq, __ATOMIC_ACQUIRE)) {
                closed += cl;
                continue;
            }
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
        bool cancelled = false;
        if (got < 0 && __atomic_load_n(&me->token, __ATOMIC_ACQUIRE) == tok) {
            if (timeout_ns >= 0) tern_timer_add(TERN_TW(me), me, deadline, tok);
            cancelled = tern_park_leave(me, timeout_ns >= 0 ? TERN_BLK_NONE : TERN_BLK_RECV);
        } else if (got < 0) {
            cancelled = tern_park_leave(me, TERN_BLK_NONE);   // completed while registering: consume it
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
        if (TERN_UNLIKELY(cancelled)) tern_cancelled_fail(me);
        // woken by a close, or timed out: look again (the loop re-checks both)
    }
}

// ---------------------------------------------------------------- shared cells
// shared[T]: one value many tasks can read and change. get() returns a snapshot (O(1):
// values are copy-on-write); update(f) runs f on the value under a lock that parks
// tasks (not threads) while another update runs.
typedef struct { int spin; bool locked, woken; void *owner; tern_waiter *h, *t; } tern_amutex;
// who holds a lock: the task, or (outside tasks) the thread
static inline void *tern_amutex_me(void) {
    tern_tcb *t = tern_cur();
    return t ? (void *)t : (void *)&tern_scope_depth;
}
static void tern_amutex_wake_next(tern_amutex *m);
static void tern_amutex_lock_at(tern_amutex *m, int line) {
    void *me_id = tern_amutex_me();
    tern_alock(&m->spin);
    if (!m->locked) { m->locked = true; m->owner = me_id; tern_aunlock(&m->spin); return; }
    if (TERN_UNLIKELY(m->owner == me_id)) {     // it would wait for itself forever
        tern_aunlock(&m->spin);
        tern_panic(line, "a shared value was used inside its own update (the update holds it until it returns)");
    }
    // Wait. The unlocker frees the lock and wakes the first waiter (ok = 2), which then
    // competes for it: a task that is running may take it first (barging), so a hot lock
    // changes hands without a context switch each time. A waiter that loses goes back to
    // the front, and once it has waited 1ms the unlocker hands the lock straight to it
    // (ok = 1), so nobody starves. And while a woken waiter is on its way, unlocking wakes
    // nobody else (m->woken): several woken at once would mostly lose to the running tasks
    // and park again, a context switch each. (Go's sync.Mutex works the same way.)
    tern_tcb *me = tern_cur();
    uint64_t since = tern_ticks();
    for (bool front = false;; front = true) {
        tern_waiter local;
        tern_twait tw;
        tern_waiter *wt = tern_waiter_begin(me, &local, &tw);
        memcpy(wt->xfer, &since, sizeof since);
        if (front) tern_wq_push_front(&m->h, &m->t, wt); else tern_wq_push(&m->h, &m->t, wt);
        tern_aunlock(&m->spin);
        bool cancelled = tern_waiter_wait_leave(me, wt, &tw, -1, TERN_BLK_SHARED);
        int ok = wt->ok;
        if (TERN_UNLIKELY(cancelled) && ok != 1) {
            tern_alock(&m->spin);              // cancelled: leave the queue (or pass the wake-up on)
            tern_wq_remove(&m->h, &m->t, wt);
            if (ok == 2) m->woken = false;
            tern_aunlock(&m->spin);
            tern_waiter_end(me, wt);
            if (ok == 2) tern_amutex_wake_next(m);
            tern_cancelled_fail(me);
        }
        tern_waiter_end(me, wt);
        if (ok == 1) break;                    // handed over
        tern_alock(&m->spin);
        m->woken = false;
        if (!m->locked) { m->locked = true; tern_aunlock(&m->spin); break; }
    }
    __atomic_store_n(&m->owner, me_id, __ATOMIC_RELAXED);
}
static void tern_amutex_lock(tern_amutex *m) { tern_amutex_lock_at(m, 0); }
// (under m->spin) the first waiter still waiting, claimed: 1ms or more in line gets the lock
// handed to it (ok = 1, still locked), the rest compete for it once woken (ok = 2, unlocked)
static tern_waiter *tern_amutex_next(tern_amutex *m) {
    tern_waiter *w;
    while ((w = tern_wq_pop(&m->h, &m->t))) {
        if (!tern_claim(w)) continue;
        uint64_t since;
        memcpy(&since, w->xfer, sizeof since);
        w->ok = tern_ticks() - since >= tern_ticks_per_ms() ? 1 : 2;
        if (w->ok == 2) { m->locked = false; m->woken = true; }
        return w;
    }
    m->locked = false;
    return NULL;
}
static void tern_amutex_unlock(tern_amutex *m) {
    tern_alock(&m->spin);
    m->owner = NULL;
    if (m->woken) { m->locked = false; tern_aunlock(&m->spin); return; }   // (it will compete for it)
    tern_waiter *w = tern_amutex_next(m);
    tern_aunlock(&m->spin);
    if (w) tern_wake(w);
}
// a woken waiter that was cancelled instead of competing: wake the next one, if the lock is free
static void tern_amutex_wake_next(tern_amutex *m) {
    tern_alock(&m->spin);
    tern_waiter *w = m->locked || m->woken ? NULL : tern_amutex_next(m);
    if (w && w->ok == 1) m->locked = true;   // (tern_amutex_next hands over: keep it held for it)
    tern_aunlock(&m->spin);
    if (w) tern_wake(w);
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
    bool finished;                // (under tern_bmu)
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
        pthread_mutex_lock(&tern_bmu);          // (a cancelled task waits again for this: tern_blocking)
        j->finished = true;
        bool claimed = tern_claim(j->wt);
        if (claimed) j->wt->ok = 1;
        pthread_mutex_unlock(&tern_bmu);
        if (claimed) tern_wake(j->wt);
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
    bool cancelled = tern_waiter_wait_leave(me, wt, NULL, -1, TERN_BLK_NONE) && wt->ok != 1;
    while (TERN_UNLIKELY(cancelled)) {
        // cancelled, but the job can't be stopped and uses what this task lent it: wait it out
        pthread_mutex_lock(&tern_bmu);
        bool running = !jp->finished;
        if (running) wt->token = tern_wait_begin(me);
        pthread_mutex_unlock(&tern_bmu);
        if (!running) break;
        tern_park_c(me, TERN_BLK_NONE, TERN_PC_IGNORE);
    }
    tern_waiter_end(me, wt);
    char *err = jp->err;
    if (size && !cancelled) memcpy(out, jp->out, size);   // (cancelled: a result holding references leaks them)
    free(jp->out);
    free(jp);
    if (TERN_UNLIKELY(cancelled)) { free(err); tern_cancelled_fail(me); }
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
#elif defined(_WIN32)
    tern_wport_init(&w->port);
#else
    w->pfd = epoll_create1(EPOLL_CLOEXEC);
    w->efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    struct epoll_event ev;
    ev.events = EPOLLIN | EPOLLET;
    ev.data.ptr = NULL;
    epoll_ctl(w->pfd, EPOLL_CTL_ADD, w->efd, &ev);
#endif
#ifdef _WIN32
    tern_w_stack_new(&w->stk[0], TERN_STACK, (size_t)1 << 20);       // (committed isn't used: no page is touched yet)
    tern_w_stack_new(&w->stk[1], TERN_SCHED_STACK, TERN_SCHED_STACK / 2);
    w->rs_top = w->stk[0].base;
    w->sched_top = w->stk[1].base;
#else
    w->rs_top = tern_run_stack_new(&w->sched_top);
#endif
#ifdef TERN_SLOT_TLS
    tern_tb_of(w->rs_top - TERN_STACK)->w = w;   // (its scheduler and its tasks run in this slot)
#endif
}
static void tern_sched_entry_worker(void *arg) { tern_sched_loop((tern_aw *)arg); }
// A worker thread only starts here: it moves straight onto its scheduler stack (in the
// worker's slot), so the thread's own small stack is barely touched.
static void *tern_aw_thread(void *arg) {
    tern_aw *w = (tern_aw *)arg;
#ifndef TERN_SLOT_TLS
    tern_w = w;                                  // (native builds: set in its slot by tern_aw_init)
#endif
    tern_segv_stack();
    __atomic_store_n(&tern_starting, 0, __ATOMIC_RELEASE);
    void *boot;
#ifdef _WIN32
    tern_w_stack_here(&w->stk[2]);
#endif
    tern_ctx_swap(&boot, TERN_CTX_ON(tern_ctx_new(w->sched_top, tern_sched_entry_worker, w), &w->stk[1]));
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
    tern_long_run = (uint32_t)(tern_ticks_per_ms() / 20);         // 50us
    tern_pl_stale = tern_ticks_per_ms();                           // 1ms
    tern_fn_every = tern_pl_stale / 5;
    tern_mig_stress = getenv("TERN_MIGRATE_STRESS") != NULL;
    if (tern_nw > 256) tern_nw = 256;
    tern_fds = (tern_fd **)calloc(1024, sizeof(tern_fd *));
    tern_workers = (tern_aw *)calloc((size_t)tern_nw, sizeof(tern_aw));
    for (int i = 0; i < tern_nw; i++) tern_aw_init(&tern_workers[i], i);
    signal(SIGPIPE, SIG_IGN);
    tern_segv_task_hook = tern_segv_in_task;
    tern_report_task_id = tern_cur_task_id;
#ifdef TERN_UNWINDING_ON
    tern_unwind_boundary = (void *)tern_task_main;
#endif
    tern_segv_install();
    __atomic_store_n(&tern_async_on, 1, __ATOMIC_RELEASE);
    if (tern_mig_stress)                       // (every worker running: somewhere to move tasks to)
        for (int i = 1; i < tern_nw; i++) tern_worker_start(&tern_workers[i]);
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
    t->flags = TERN_TF_OWN;
    t->state = TERN_S_RUNNING;
#ifdef _WIN32
    tern_w_stack_here(&w->stk[2]);
    timeBeginPeriod(1);              // (waits end on a 1 ms tick, not a 15.6 ms one)
#endif
    w->sched_sp = TERN_CTX_ON(tern_ctx_new(w->sched_top, tern_sched_entry, w), &w->stk[1]);
    w->cur = t;
    mainfn();
    // tasks cancelled on the way out (an early return from task.try_all) end at their next
    // wait, microseconds away: let them, so what they hold is freed rather than abandoned
    for (int i = 0; i < 200 && __atomic_load_n(&tern_ncancelling, __ATOMIC_RELAXED) > 0; i++) tern_async_sleep(1);
#ifdef TERN_WITH_STATS
    // a task's worker lets go of it a moment after the join that saw it done: not a leak
    for (int i = 0; i < 50 && __atomic_load_n(&tern_n_alloc, __ATOMIC_RELAXED) - __atomic_load_n(&tern_n_free, __ATOMIC_RELAXED) > tern_n_immortal; i++)
        tern_async_sleep(1);
#endif
    w->cur = NULL;
}

#include "net.h"
