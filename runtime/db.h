// Tern runtime: the db module (SQLite): per-thread connections, statement cache, request snapshots.
#ifdef TERN_WITH_SQLITE
// ---------------------------------------------------------------- std: db (SQLite)
// A Db names a database file; every thread lazily opens its own connection to it
// (so server threads query in parallel) and keeps a cache of prepared statements.
// SQL errors are runtime errors (a 500 inside a web request).
#define TERN_MAX_DBS 64
#define TERN_STMT_CACHE 64
static char *tern_db_paths[TERN_MAX_DBS];
static int tern_ndbs;
typedef struct { uint64_t hash; uint32_t len, rest; char *sql; sqlite3_stmt *st; } tern_stmt_slot;   // rest: where a 2nd statement starts (0: none)
// Tasks: many tasks share a worker thread, and a task may wait (sleep, a channel, a socket)
// in the middle of a transaction. So a connection whose transaction a task has open belongs
// to that task until it ends (commit or rollback): other tasks on the thread use another
// connection (opened as needed, kept for reuse). A connection in the middle of a statement
// is taken too, since a task waiting for a lock (SQLITE_BUSY) parks inside sqlite3_step.
typedef struct tern_db_conn {
    sqlite3 *conn;
    bool snapshot;
    void *owner;                      // the task whose transaction is open here (NULL: none)
    int busy;                         // a statement is running on it (its task may be parked)
    struct tern_db_conn *next;        // this thread's other connections to the same database
    tern_stmt_slot cache[TERN_STMT_CACHE];
} tern_db_conn;
// (this thread's connections, one list per database: allocated on first use, so the thread's
// static TLS stays small; glibc carves TLS out of each thread's stack)
static __thread tern_db_conn *tern_db_local_;
static tern_db_conn *tern_db_locals(void) {
    if (TERN_UNLIKELY(!tern_db_local_)) {
        tern_db_local_ = (tern_db_conn *)calloc(TERN_MAX_DBS, sizeof(tern_db_conn));
        if (!tern_db_local_) tern_oom();
    }
    return tern_db_local_;
}
static __thread tern_db_conn *tern_db_cur;       // the connection the current statement runs on
#ifdef TERN_WITH_ASYNC
static void *tern_db_task(void);                 // the running task (NULL outside tasks); net.h
static void tern_async_sleep(int64_t ms);
#else
#define tern_db_task() ((void *)0)
#endif
// Inside a web request, read queries share one read transaction (a snapshot) that is
// committed when the response is sent: one lock round-trip per request instead of one
// per query, and every read in the request sees the same consistent data. A statement
// that writes ends the snapshot first, so writes behave exactly as without it.
static __thread bool tern_in_request;
static int tern_db_snapshots = -1;               // TERN_DB_SNAPSHOT=0 turns request snapshots off
static void tern_db_end_request(void) {
    tern_in_request = false;
    for (int h = 0; h < tern_ndbs; h++) {
        tern_db_conn *c = &tern_db_locals()[h];
        if (c->snapshot) { c->snapshot = false; sqlite3_exec(c->conn, "COMMIT", NULL, NULL, NULL); }
    }
}

static int64_t tern_db_open(const Str_t *path) {
    if (tern_db_snapshots < 0) tern_db_snapshots = !(getenv("TERN_DB_SNAPSHOT") && !strcmp(getenv("TERN_DB_SNAPSHOT"), "0"));
    int h = __atomic_fetch_add(&tern_ndbs, 1, __ATOMIC_RELAXED);
    if (h >= TERN_MAX_DBS) tern_panic(0, "db.open: too many databases");
    tern_db_paths[h] = tern_cstr(path);
    sqlite3 *probe;                          // fail early if it can't be opened
    if (sqlite3_open_v2(tern_db_paths[h], &probe, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK)
        tern_panic(0, "db.open: can't open database");
    sqlite3_exec(probe, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);
    sqlite3_close(probe);
    return h;
}
// Waiting for another connection's lock: in a task, park it (the thread keeps running the
// other tasks, one of which may hold the lock); outside tasks, sleep. Up to 5 s in all.
static int tern_db_busy(void *arg, int n) {
    (void)arg;
    if (n >= 1000) return 0;
    int64_t ms = n < 10 ? 1 : 5;
#ifdef TERN_WITH_ASYNC
    if (tern_db_task()) { tern_async_sleep(ms); return 1; }
#endif
    sqlite3_sleep((int)ms);
    return 1;
}
static void tern_db_connect(int64_t h, tern_db_conn *c) {
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX | SQLITE_OPEN_URI;
    if (sqlite3_open_v2(tern_db_paths[h], &c->conn, flags, NULL) != SQLITE_OK) tern_panic(0, "db: can't open database");
    sqlite3_busy_handler(c->conn, tern_db_busy, NULL);
    // memory-mapped reads skip the page cache and pread(): much faster lookups
    sqlite3_exec(c->conn, "PRAGMA synchronous=NORMAL; PRAGMA mmap_size=1073741824;",
                 NULL, NULL, NULL);
}
static tern_db_conn *tern_db_conn_for(int64_t h) {
    if (h < 0 || h >= tern_ndbs) tern_panic(0, "db: not an open database");
    tern_db_conn *c = &tern_db_locals()[h];
    void *me = tern_db_task();
    if (me)                                        // my open transaction is where I left it
        for (tern_db_conn *p = c; p; p = p->next) if (p->owner == me && !p->busy) return tern_db_cur = p;
    tern_db_conn *last = c;
    for (tern_db_conn *p = c; p; last = p, p = p->next) {
        if (!p->conn) tern_db_connect(h, p);
        if (!p->busy && (!p->owner || p->owner == me)) return tern_db_cur = p;
    }
    tern_db_conn *n = (tern_db_conn *)calloc(1, sizeof *n);   // every connection is taken
    if (!n) tern_oom();
    tern_db_connect(h, n);
    last->next = n;
    return tern_db_cur = n;
}
// after a statement: whose connection is it now?
static void tern_db_settle(tern_db_conn *c) {
    c->busy = 0;
    c->owner = sqlite3_get_autocommit(c->conn) ? NULL : tern_db_task();
}
// the connection a statement belongs to (tern_db_cur may have moved on while its task
// was parked in a lock wait)
static tern_db_conn *tern_db_of(sqlite3_stmt *st) {
    sqlite3 *db = sqlite3_db_handle(st);
    for (int h = 0; h < tern_ndbs; h++)
        for (tern_db_conn *p = &tern_db_locals()[h]; p; p = p->next) if (p->conn == db) return p;
    return tern_db_cur;
}
static void tern_db_fail(tern_db_conn *c, sqlite3_stmt *st) {
    snprintf(tern_panic_msg, sizeof tern_panic_msg, "runtime error: db: %s", sqlite3_errmsg(c->conn));
    if (st) { sqlite3_reset(st); sqlite3_clear_bindings(st); }
    tern_db_settle(c);
    tern_fail();
}
static void tern_db_error(int64_t h, sqlite3_stmt *st) { (void)h; tern_db_fail(st ? tern_db_of(st) : tern_db_cur, st); }
// Several statements in one string ("CREATE ...; CREATE ..."): db.exec runs them all (without
// parameters, which SQLite would bind to the first statement only); db.query refuses them.
static __thread bool tern_db_want_rest;          // set by db.exec around its prepare
static __thread const char *tern_db_rest;        // the statements after the first, for db.exec
static sqlite3_stmt *tern_db_prepare(int64_t h, const Str_t *sql, const StrArr_t *params) {
    tern_db_conn *c = tern_db_conn_for(h);
    c->busy = 1;
    uint64_t hash = str_hash(sql);
    tern_stmt_slot *slot = &c->cache[hash % TERN_STMT_CACHE];
    if (!(slot->st && slot->hash == hash && slot->len == sql->len && memcmp(slot->sql, sql->data, sql->len) == 0)) {
        if (slot->st) { sqlite3_finalize(slot->st); free(slot->sql); slot->st = NULL; }
        sqlite3_stmt *st;
        const char *tail = NULL;
        if (sqlite3_prepare_v3(c->conn, sql->data, (int)sql->len, SQLITE_PREPARE_PERSISTENT, &st, &tail) != SQLITE_OK)
            tern_db_fail(c, NULL);
        uint32_t rest = tail ? (uint32_t)(tail - sql->data) : sql->len;
        while (rest < sql->len && (sql->data[rest] == ';' || sql->data[rest] == ' ' || sql->data[rest] == '\n' ||
                                   sql->data[rest] == '\t' || sql->data[rest] == '\r')) rest++;
        slot->st = st; slot->hash = hash; slot->len = sql->len; slot->rest = rest < sql->len ? rest : 0;
        slot->sql = (char *)malloc(sql->len + 1); memcpy(slot->sql, sql->data, sql->len); slot->sql[sql->len] = 0;
    }
    sqlite3_stmt *st = slot->st;
    tern_db_rest = slot->rest ? slot->sql + slot->rest : NULL;
    if (tern_db_rest && (!tern_db_want_rest || params->len)) {
        tern_db_settle(c);
        tern_panic(0, !tern_db_want_rest ? "db.query runs one SQL statement; run the others with db.exec"
                                         : "db.exec: with ? parameters, run one SQL statement per call");
    }
    if (!sqlite3_stmt_readonly(st)) {
        if (c->snapshot) { c->snapshot = false; sqlite3_exec(c->conn, "COMMIT", NULL, NULL, NULL); }
    } else if (tern_in_request && tern_db_snapshots && !c->snapshot && sqlite3_get_autocommit(c->conn)) {
        if (sqlite3_exec(c->conn, "BEGIN", NULL, NULL, NULL) == SQLITE_OK) c->snapshot = true;
    }
    for (uint32_t i = 0; i < params->len; i++) {
        Str_t *v = (Str_t *)tern_dec(params->data[i]);
        // a canonical integer ("42", "-7"; not "007") binds as an integer, so key lookups
        // stay fast; SQLite column affinity turns it back into text for TEXT columns
        bool canon = v->len > 0 && v->len < 19 && (v->data[0] != '0' || v->len == 1);
        for (uint32_t k = v->data[0] == '-' ? 1 : 0; canon && k < v->len; k++) canon = v->data[k] >= '0' && v->data[k] <= '9';
        if (canon && !(v->data[0] == '-' && (v->len == 1 || v->data[1] == '0'))) sqlite3_bind_int64(st, (int)i + 1, str_to_int(v, 0));
        else sqlite3_bind_text(st, (int)i + 1, v->data, (int)v->len, SQLITE_TRANSIENT);
    }
    return st;
}
static void tern_db_done(sqlite3_stmt *st) {
    sqlite3_reset(st);
    sqlite3_clear_bindings(st);
    tern_db_settle(tern_db_of(st));
}
static int64_t tern_db_exec(int64_t h, const Str_t *sql, const StrArr_t *params) {
    tern_db_want_rest = true;
    sqlite3_stmt *st = tern_db_prepare(h, sql, params);
    tern_db_want_rest = false;
    const char *rest = tern_db_rest;
    tern_db_conn *c = tern_db_cur;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {}
    if (rc != SQLITE_DONE) tern_db_error(h, st);
    if (rest) {
        sqlite3_reset(st);
        sqlite3_clear_bindings(st);
        if (sqlite3_exec(c->conn, rest, NULL, NULL, NULL) != SQLITE_OK) tern_db_fail(c, NULL);
    }
    int64_t id = sqlite3_last_insert_rowid(c->conn);
    tern_db_done(st);
    return id;
}
#else
static inline void tern_db_end_request(void) {}
static __thread bool tern_in_request;
#endif
