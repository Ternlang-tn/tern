// Tern runtime: import sqlite: group commit for single writes (needs async.h).
//
// Every thread reads through its own connection (db.h), but SQLite lets one connection write
// at a time. With a write per request, concurrent writers met at SQLite's file lock and the
// losers polled it from the busy handler (sleeping 1-5 ms a try): a few thousand requests a
// second, 100+ ms tails, and most of the CPU spent waiting.
//
// So a single INSERT / UPDATE / DELETE outside an explicit transaction, in a task, joins its
// thread's write batch: one transaction on a connection of the thread's own. The first task
// to write opens it (taking the database's gate, so threads' batches take turns in memory
// rather than at the file lock), runs its statement, and yields: the thread's other ready
// tasks run, and their writes join the same transaction. Then it commits once for all of
// them. Each statement returns only after its batch has committed, so it behaves like its own
// transaction (if the batch can't commit, every statement in it fails with that error).
// Everything about a batch happens on its thread (its tasks are pinned there), so it needs no
// locks; threads hand the gate over once per batch, not once per write.
//
// Explicit transactions (BEGIN ... COMMIT), multi-statement exec calls, PRAGMA / DDL, and
// code outside tasks keep using the thread's connection as before. TERN_DB_GROUP=0 turns
// batching off.
#ifdef TERN_WITH_SQLITE
#ifdef TERN_WITH_ASYNC
enum { TERN_DBB_IDLE, TERN_DBB_OPENING, TERN_DBB_OPEN, TERN_DBB_DEAD };
typedef struct tern_db_batch {
    tern_db_conn c;                // the thread's writing connection (c.batch points back here)
    int state;                     // TERN_DBB_*
    tern_tcb *leader;              // the task that opened it: it commits
    tern_waiter *oh, *ot;          // tasks waiting for it to open (while its leader waits for the gate)
    tern_waiter *ch, *ct;          // tasks whose statements ran: waiting for the commit
    char err[200];                 // why it failed
} tern_db_batch;
static tern_amutex tern_db_gates[TERN_MAX_DBS];

static tern_db_conn *tern_db_writer_of(sqlite3 *db) {
    tern_db_conn *locals = tern_db_local_;
    if (!locals) return NULL;
    for (int h = 0; h < tern_ndbs; h++) {
        tern_db_batch *b = (tern_db_batch *)locals[h].batch;
        if (b && b->c.conn == db) return &b->c;
    }
    return NULL;
}
// Wait in queue (h, t) on this thread until woken; the waker's `ok`. A cancelled task leaves
// the queue and fails (after letting go of its pin).
static int tern_db_batch_wait(tern_waiter **h, tern_waiter **t) {
    tern_tcb *me = tern_cur();
    tern_waiter *wt = tern_waiter_begin(me, NULL, NULL);
    tern_wq_push(h, t, wt);
    if (TERN_UNLIKELY(tern_waiter_wait_leave(me, wt, NULL, -1, TERN_BLK_SHARED)) && wt->ok == 0) {
        tern_wq_remove(h, t, wt);
        tern_waiter_end(me, wt);
        tern_task_pin(me, -1);
        tern_cancelled_fail(me);
    }
    int ok = wt->ok;
    tern_waiter_end(me, wt);
    return ok;
}
static void tern_db_batch_wake(tern_waiter **h, tern_waiter **t, int ok) {
    tern_waiter *x;
    while ((x = tern_wq_pop(h, t)))
        if (tern_claim(x)) { x->ok = ok; tern_wake(x); }
}
// let this thread's other ready tasks run (like tern_yield, but a cancellation waits: the
// leader must still commit its batch)
static void tern_db_yield(tern_tcb *t) {
    if (TERN_UNLIKELY(TERN_TW(t)->defer != NULL)) tern_defer_flush(TERN_TW(t));
    t->state = TERN_S_READY;
    tern_jmp_buf *c = tern_catch;
    tern_ctx_swap(&t->sp, TERN_TW(t)->sched_sp);
    tern_catch = c;
}
static void tern_db_batch_fail(const char *msg) {
    snprintf(tern_panic_msg, sizeof tern_panic_msg, "runtime error: sqlite: %s", msg);
    tern_fail();
}
// The connection a single write of database h runs on: this thread's batch, joined or opened.
// NULL outside tasks (the caller uses its own connection).
static tern_db_conn *tern_db_writer_take(int64_t h) {
    tern_tcb *me = tern_cur();
    if (!me) return NULL;
    tern_db_conn *head = &tern_db_locals()[h];
    tern_db_batch *b = (tern_db_batch *)head->batch;
    if (!b) {
        if (!(b = (tern_db_batch *)calloc(1, sizeof *b))) tern_oom();
        tern_db_connect(h, &b->c);
        b->c.batch = b;
        b->c.writer = true;
        head->batch = b;
    }
    tern_task_pin(me, 1);                              // (held until its batch commits)
    for (;;) {
        if (b->state == TERN_DBB_OPEN) return &b->c;
        if (b->state != TERN_DBB_IDLE) {               // opening, or failed and closing: wait
            tern_db_batch_wait(&b->oh, &b->ot);
            continue;
        }
        b->state = TERN_DBB_OPENING;
        b->leader = me;
        tern_amutex_lock(&tern_db_gates[h]);           // other threads' batches go first (parked: this
                                                       // thread runs its other tasks meanwhile)
        if (sqlite3_exec(b->c.conn, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
            snprintf(b->err, sizeof b->err, "%s", sqlite3_errmsg(b->c.conn));
            b->state = TERN_DBB_IDLE;
            b->leader = NULL;
            tern_amutex_unlock(&tern_db_gates[h]);
            tern_db_batch_wake(&b->oh, &b->ot, 1);     // (they try to open it themselves)
            tern_task_pin(me, -1);
            tern_db_batch_fail(b->err);
        }
        b->state = TERN_DBB_OPEN;
        tern_db_batch_wake(&b->oh, &b->ot, 1);
        return &b->c;
    }
}
// After a statement on a batch's connection (c->failing: it failed, and its error follows).
static void tern_db_writer_done(tern_db_conn *c) {
    tern_db_batch *b = (tern_db_batch *)c->batch;
    tern_tcb *me = tern_cur();
    bool failing = c->failing;
    c->failing = false;
    if (b->state == TERN_DBB_OPEN && sqlite3_get_autocommit(c->conn)) {    // its error undid the batch
        snprintf(b->err, sizeof b->err, "%s", sqlite3_errmsg(c->conn));
        b->state = TERN_DBB_DEAD;
        tern_db_batch_wake(&b->ch, &b->ct, 2);
    }
    if (me != b->leader) {
        if (failing || b->state == TERN_DBB_DEAD) { tern_task_pin(me, -1); return; }
        int ok = tern_db_batch_wait(&b->ch, &b->ct);
        tern_task_pin(me, -1);
        if (ok == 2) tern_db_batch_fail(b->err);
        return;
    }
    if (b->state == TERN_DBB_OPEN && tern_worker_has_ready()) tern_db_yield(me);   // let the others join
    int ok = 2;
    if (b->state == TERN_DBB_OPEN) {
        if (sqlite3_exec(c->conn, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) ok = 1;
        else {
            snprintf(b->err, sizeof b->err, "%s", sqlite3_errmsg(c->conn));
            sqlite3_exec(c->conn, "ROLLBACK", NULL, NULL, NULL);
        }
    }
    b->state = TERN_DBB_IDLE;
    b->leader = NULL;
    int64_t h = 0;
    while (tern_db_local_[h].batch != b) h++;
    tern_amutex_unlock(&tern_db_gates[h]);
    tern_db_batch_wake(&b->ch, &b->ct, ok);
    tern_db_batch_wake(&b->oh, &b->ot, 1);             // (the next one opens a new batch)
    tern_task_pin(me, -1);
    if (ok == 2 && !failing) tern_db_batch_fail(b->err);
}
#else
static tern_db_conn *tern_db_writer_take(int64_t h) { (void)h; return NULL; }
static void tern_db_writer_done(tern_db_conn *c) { (void)c; }
static tern_db_conn *tern_db_writer_of(sqlite3 *db) { (void)db; return NULL; }
#endif
#endif
