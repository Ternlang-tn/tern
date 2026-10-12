// Tern runtime: the sqlite package (SQLite): per-thread connections, statement cache, request snapshots.
// Does text (a database label) name the enum variant `name`? Exactly, or
// ignoring case and _ - and spaces: "in_progress", "IN-PROGRESS", "in progress" all name
// InProgress. (The generated tern_ev_<enum> tries every variant exactly before any loosely; the json
// module has its own, json._loose.)
static bool tern_name_loose(const char *s, int64_t n, const char *name) {
    const char *e = s + n;
    for (;;) {
        while (s < e && (*s == '_' || *s == '-' || *s == ' ')) s++;
        while (*name == '_') name++;
        if (s == e || !*name) return s == e && !*name;
        char a = *s >= 'A' && *s <= 'Z' ? (char)(*s + 32) : *s, b = *name >= 'A' && *name <= 'Z' ? (char)(*name + 32) : *name;
        if (a != b) return false;
        s++; name++;
    }
}
static inline bool tern_name_exact(const char *s, int64_t n, const char *name) {
    return (int64_t)strlen(name) == n && memcmp(s, name, (size_t)n) == 0;
}

#ifdef TERN_WITH_SQLITE
// ---------------------------------------------------------------- sqlite (SQLite)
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
    bool writer;                      // a write batch's connection (db_writer.h)
    void *batch;                      // (a list head: this thread's write batch; a writer: its batch)
    int64_t changes, rowid;           // (a list head) this thread's last write: what changes() and
                                      // last_insert_rowid() return, whichever connection it ran on
    bool failing;                    // (the writer's statement failed: don't wait for its batch)
    struct tern_db_conn *next;        // this thread's other connections to the same database
    tern_stmt_slot cache[TERN_STMT_CACHE];
} tern_db_conn;
// (this thread's connections, one list per database: allocated on first use, so the thread's
// static TLS stays small; glibc carves TLS out of each thread's stack)
TERN_TLS(tern_db_conn *tern_db_local_;)
static tern_db_conn *tern_db_locals(void) {
    if (TERN_UNLIKELY(!tern_db_local_)) {
        tern_db_local_ = (tern_db_conn *)calloc(TERN_MAX_DBS, sizeof(tern_db_conn));
        if (!tern_db_local_) tern_oom();
    }
    return tern_db_local_;
}
TERN_TLS(tern_db_conn *tern_db_cur;)      // the connection the current statement runs on
#ifdef TERN_WITH_ASYNC
static void *tern_db_task(void);                 // the running task (NULL outside tasks); net.h
static void tern_async_sleep(int64_t ms);
static void tern_task_pin(void *t, int d);       // a task with an open transaction stays on this thread (async.h)
#else
#define tern_db_task() ((void *)0)
#define tern_task_pin(t, d) ((void)0)
#endif
// Inside a web request, read queries share one read transaction (a snapshot) that is
// committed when the response is sent: one lock round-trip per request instead of one
// per query, and every read in the request sees the same consistent data. A statement
// that writes ends the snapshot first, so writes behave exactly as without it.
TERN_TLS(bool tern_in_request;)
static int tern_db_snapshots = -1;               // TERN_DB_SNAPSHOT=0 turns request snapshots off
static void tern_db_end_request(void) {
    tern_in_request = false;
    for (int h = 0; h < tern_ndbs; h++) {
        tern_db_conn *c = &tern_db_locals()[h];
        if (c->snapshot) { c->snapshot = false; sqlite3_exec(c->conn, "COMMIT", NULL, NULL, NULL); }
    }
}

// connection settings run with sqlite.exec ("PRAGMA foreign_keys = ON"): every connection
// opened afterwards (other threads', the writer's) runs them too
static char *tern_db_pragmas[TERN_MAX_DBS];
static pthread_mutex_t tern_db_pragma_mu = PTHREAD_MUTEX_INITIALIZER;
// single writes share one connection and commit in batches (db_writer.h); TERN_DB_GROUP=0: off
static int tern_db_group = -1;
static bool tern_db_solo[TERN_MAX_DBS];      // in-memory / temporary: each connection is its own database
static tern_db_conn *tern_db_writer_take(int64_t h);          // waits for the writer; NULL: none
static void tern_db_writer_done(tern_db_conn *c);             // after its statement
static tern_db_conn *tern_db_writer_of(sqlite3 *db);
static int64_t tern_db_open(const Str_t *path) {
    if (tern_db_snapshots < 0) tern_db_snapshots = !(getenv("TERN_DB_SNAPSHOT") && !strcmp(getenv("TERN_DB_SNAPSHOT"), "0"));
    if (tern_db_group < 0) tern_db_group = !(getenv("TERN_DB_GROUP") && !strcmp(getenv("TERN_DB_GROUP"), "0"));
    int h = __atomic_fetch_add(&tern_ndbs, 1, __ATOMIC_RELAXED);
    if (h >= TERN_MAX_DBS) tern_panic(0, "sqlite.open: too many databases");
    tern_db_paths[h] = tern_cstr(path);
    tern_db_solo[h] = path->len == 0 || !strcmp(tern_db_paths[h], ":memory:") || strstr(tern_db_paths[h], "mode=memory");
    sqlite3 *probe;                          // fail early if it can't be opened
    if (sqlite3_open_v2(tern_db_paths[h], &probe, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK)
        tern_panic(0, "sqlite.open: can't open database");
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
// changes() and last_insert_rowid() in SQL: the calling thread's last write to the database,
// on whichever of its connections that ran (a single write runs on the write batch's)
static void tern_db_fn_changes(sqlite3_context *cx, int n, sqlite3_value **v) {
    (void)n; (void)v;
    sqlite3_result_int64(cx, tern_db_locals()[(intptr_t)sqlite3_user_data(cx)].changes);
}
static void tern_db_fn_rowid(sqlite3_context *cx, int n, sqlite3_value **v) {
    (void)n; (void)v;
    sqlite3_result_int64(cx, tern_db_locals()[(intptr_t)sqlite3_user_data(cx)].rowid);
}
static void tern_db_connect(int64_t h, tern_db_conn *c) {
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX | SQLITE_OPEN_URI;
    if (sqlite3_open_v2(tern_db_paths[h], &c->conn, flags, NULL) != SQLITE_OK) tern_panic(0, "sqlite: can't open database");
    sqlite3_busy_handler(c->conn, tern_db_busy, NULL);
    sqlite3_create_function_v2(c->conn, "changes", 0, SQLITE_UTF8, (void *)(intptr_t)h, tern_db_fn_changes, NULL, NULL, NULL);
    sqlite3_create_function_v2(c->conn, "last_insert_rowid", 0, SQLITE_UTF8, (void *)(intptr_t)h, tern_db_fn_rowid, NULL, NULL, NULL);
    // memory-mapped reads skip the page cache and pread(): much faster lookups
    sqlite3_exec(c->conn, "PRAGMA synchronous=NORMAL; PRAGMA mmap_size=1073741824;",
                 NULL, NULL, NULL);
    pthread_mutex_lock(&tern_db_pragma_mu);
    if (tern_db_pragmas[h]) sqlite3_exec(c->conn, tern_db_pragmas[h], NULL, NULL, NULL);
    pthread_mutex_unlock(&tern_db_pragma_mu);
}
static tern_db_conn *tern_db_conn_for(int64_t h) {
    if (h < 0 || h >= tern_ndbs) tern_panic(0, "sqlite: not an open database");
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
    if (c->writer) { tern_db_writer_done(c); return; }
    void *was = c->owner;
    c->owner = sqlite3_get_autocommit(c->conn) ? NULL : tern_db_task();
    if (c->owner != was) { tern_task_pin(was, -1); tern_task_pin(c->owner, 1); }   // (the connection is this thread's)
}
// the connection a statement belongs to (tern_db_cur may have moved on while its task
// was parked in a lock wait)
static tern_db_conn *tern_db_of(sqlite3_stmt *st) {
    sqlite3 *db = sqlite3_db_handle(st);
    tern_db_conn *wc = tern_db_writer_of(db);
    if (wc) return wc;
    for (int h = 0; h < tern_ndbs; h++)
        for (tern_db_conn *p = &tern_db_locals()[h]; p; p = p->next) if (p->conn == db) return p;
    return tern_db_cur;
}
static void tern_db_fail(tern_db_conn *c, sqlite3_stmt *st) {
    c->failing = true;
    snprintf(tern_panic_msg, sizeof tern_panic_msg, "runtime error: sqlite: %s", sqlite3_errmsg(c->conn));
    if (st) { sqlite3_reset(st); sqlite3_clear_bindings(st); }
    tern_db_settle(c);
    tern_fail();
}
// a column value that doesn't fit its field (query_into: text that names no variant of the
// field's enum) -> runtime error: sqlite: the value "x" doesn't fit status: Status
static void tern_db_misfit(sqlite3_stmt *st, const char *field, const char *v, int n) {
    tern_db_conn *c = tern_db_of(st);
    c->failing = true;
    snprintf(tern_panic_msg, sizeof tern_panic_msg, "runtime error: sqlite: the value \"%.*s\" doesn't fit %s", n > 60 ? 60 : n, v ? v : "", field);
    sqlite3_reset(st); sqlite3_clear_bindings(st);
    tern_db_settle(c);
    tern_fail();
}
static void tern_db_error(int64_t h, sqlite3_stmt *st) { (void)h; tern_db_fail(st ? tern_db_of(st) : tern_db_cur, st); }
// Several statements in one string ("CREATE ...; CREATE ..."): db.exec runs them all (without
// parameters, which SQLite would bind to the first statement only); db.query refuses them.
TERN_TLS(bool tern_db_want_rest;)         // set by db.exec around its prepare
TERN_TLS(const char *tern_db_rest;)       // the statements after the first, for db.exec
// the statement for sql on connection c, from its cache (sets tern_db_rest)
static sqlite3_stmt *tern_db_prepare_on(tern_db_conn *c, const Str_t *sql) {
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
    tern_db_rest = slot->rest ? slot->sql + slot->rest : NULL;
    return slot->st;
}
// sql's first word, uppercased, into w (up to n-1 letters)
static void tern_db_first_word_of(const char *d, uint32_t len, char *w, int n) {
    uint32_t i = 0, k = 0;
    while (i < len && (d[i] == ' ' || d[i] == '\n' || d[i] == '\t' || d[i] == '\r')) i++;
    for (char x; i < len && k < (uint32_t)n - 1 && (((x = d[i]) >= 'a' && x <= 'z') || (x >= 'A' && x <= 'Z')); i++)
        w[k++] = x >= 'a' ? (char)(x - 32) : x;
    w[k] = 0;
}
static void tern_db_first_word(const Str_t *sql, char *w, int n) { tern_db_first_word_of(sql->data, sql->len, w, n); }
static bool tern_db_is_row_write(const Str_t *sql) {
    char w[8];
    tern_db_first_word(sql, w, sizeof w);
    return !strcmp(w, "INSERT") || !strcmp(w, "UPDATE") || !strcmp(w, "DELETE") || !strcmp(w, "REPLACE") || !strcmp(w, "WITH");
}
static sqlite3_stmt *tern_db_prepare(int64_t h, const Str_t *sql, const StrArr_t *params) {
    tern_db_conn *c = tern_db_conn_for(h);
    c->busy = 1;
    sqlite3_stmt *st = tern_db_prepare_on(c, sql);
    if (tern_db_rest && (!tern_db_want_rest || params->len)) {
        tern_db_settle(c);
        tern_panic(0, !tern_db_want_rest ? "sqlite.query runs one SQL statement; run the others with sqlite.exec"
                                         : "sqlite.exec: with ? parameters, run one SQL statement per call");
    }
    if (!sqlite3_stmt_readonly(st)) {
        if (c->snapshot) { c->snapshot = false; sqlite3_exec(c->conn, "COMMIT", NULL, NULL, NULL); }
        // a single row write, outside a transaction: on the shared writer, in a batch
        if (tern_db_group && !tern_db_solo[h] && !tern_db_rest && sqlite3_get_autocommit(c->conn) && tern_db_is_row_write(sql)) {
            c->busy = 0;                           // (this thread's connection is free again)
            tern_db_conn *wc = tern_db_writer_take(h);
            if (wc) {
                wc->busy = 1;
                st = tern_db_prepare_on(wc, sql);
                tern_db_cur = wc;
            } else c->busy = 1;
        }
    } else if (tern_in_request && tern_db_snapshots && !c->snapshot && sqlite3_get_autocommit(c->conn)) {
        if (sqlite3_exec(c->conn, "BEGIN", NULL, NULL, NULL) == SQLITE_OK) c->snapshot = true;
    }
    for (uint32_t i = 0; i < params->len; i++) {
        Str_t *v = (Str_t *)tern_dec(params->data[i]);
        if (v->len == 1 && v->data[0] == 0) { sqlite3_bind_null(st, (int)i + 1); continue; }     // db.null()
        // a canonical integer ("42", "-7"; not "007") binds as an integer, so key lookups
        // stay fast; SQLite column affinity turns it back into text for TEXT columns
        bool canon = v->len > 0 && v->len < 19 && (v->data[0] != '0' || v->len == 1);
        for (uint32_t k = v->data[0] == '-' ? 1 : 0; canon && k < v->len; k++) canon = v->data[k] >= '0' && v->data[k] <= '9';
        if (canon && !(v->data[0] == '-' && (v->len == 1 || v->data[1] == '0'))) sqlite3_bind_int64(st, (int)i + 1, str_to_int(v, 0));
        else sqlite3_bind_text(st, (int)i + 1, v->data, (int)v->len, SQLITE_TRANSIENT);
    }
    return st;
}
// is c one of database h's connections on this thread (its list, or its write batch's)?
static bool tern_db_owns(int64_t h, tern_db_conn *c) {
    tern_db_conn *head = &tern_db_locals()[h];
    if (c->writer) return head->batch && c->batch == head->batch;
    for (tern_db_conn *p = head; p; p = p->next) if (p == c) return true;
    return false;
}
static void tern_db_done(sqlite3_stmt *st) {
    tern_db_conn *c = tern_db_of(st);
    bool wrote = !sqlite3_stmt_readonly(st);
    int64_t changes = sqlite3_changes(c->conn), rowid = sqlite3_last_insert_rowid(c->conn);
    char w[8];
    const char *q = sqlite3_sql(st);
    tern_db_first_word_of(q ? q : "", q ? (uint32_t)strlen(q) : 0, w, sizeof w);
    bool inserted = !strcmp(w, "INSERT") || !strcmp(w, "REPLACE");
    sqlite3_reset(st);
    sqlite3_clear_bindings(st);
    int64_t h = 0;
    while (h < tern_ndbs && !tern_db_owns(h, c)) h++;
    tern_db_settle(c);                            // (a single write waits here for its batch to commit)
    if (wrote && h < tern_ndbs) {                 // for changes() / last_insert_rowid() in later SQL
        tern_db_locals()[h].changes = changes;
        if (inserted) tern_db_locals()[h].rowid = rowid;
    }
}
// "PRAGMA name = value" (not journal_mode, which is the database's): remembered for new connections
static void tern_db_remember_pragma(int64_t h, const Str_t *sql) {
    char w[8];
    tern_db_first_word(sql, w, sizeof w);
    if (strcmp(w, "PRAGMA") || !memchr(sql->data, '=', sql->len)) return;
    for (uint32_t i = 0; i + 12 <= sql->len; i++) if (!strncasecmp(sql->data + i, "journal_mode", 12)) return;
    pthread_mutex_lock(&tern_db_pragma_mu);
    size_t old = tern_db_pragmas[h] ? strlen(tern_db_pragmas[h]) : 0;
    char *p = (char *)realloc(tern_db_pragmas[h], old + sql->len + 2);
    if (!p) tern_oom();
    memcpy(p + old, sql->data, sql->len);
    p[old + sql->len] = ';';
    p[old + sql->len + 1] = 0;
    tern_db_pragmas[h] = p;
    pthread_mutex_unlock(&tern_db_pragma_mu);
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
    if (!params->len) tern_db_remember_pragma(h, sql);
    if (rest) {
        sqlite3_reset(st);
        sqlite3_clear_bindings(st);
        if (sqlite3_exec(c->conn, rest, NULL, NULL, NULL) != SQLITE_OK) tern_db_fail(c, NULL);
    }
    int64_t id = sqlite3_last_insert_rowid(c->conn);
    tern_db_done(st);
    return id;
}
// db.run_script: every statement in sql, in order; an error is returned ("" when there's
// none) rather than being a runtime error. *changed: the rows inserted, updated or deleted.
TERN_TLS(int64_t tern_db_script_changed;)
static Str_t *tern_db_script(int64_t h, const Str_t *sql) {
    tern_db_conn *c = tern_db_conn_for(h);
    c->busy = 1;
    if (c->snapshot) { c->snapshot = false; sqlite3_exec(c->conn, "COMMIT", NULL, NULL, NULL); }
    char *text = tern_cstr(sql);
    int64_t before = (int64_t)sqlite3_total_changes(c->conn);
    char *err = NULL;
    int rc = sqlite3_exec(c->conn, text, NULL, NULL, &err);
    free(text);
    tern_db_script_changed = (int64_t)sqlite3_total_changes(c->conn) - before;
    tern_db_locals()[h].changes = sqlite3_changes(c->conn);
    tern_db_locals()[h].rowid = sqlite3_last_insert_rowid(c->conn);
    Str_t *out = TERN_EMPTY_STR;
    if (rc != SQLITE_OK) {
        const char *m = err ? err : sqlite3_errmsg(c->conn);
        out = str_from(m, (int64_t)strlen(m));
    }
    sqlite3_free(err);
    tern_db_settle(c);
    return out;
}
static int64_t tern_db_script_rows(void) { return tern_db_script_changed; }
// db.describe: a statement's parameters and columns, without running it -> {"params":[name
// or "", ...],"columns":[{"name","decl","table","column","not_null"}, ...]} or {"error":..}.
// Where the column comes from needs SQLite built with SQLITE_ENABLE_COLUMN_METADATA (macOS,
// Debian, Alpine...); without it (weak symbols left NULL) every column is an expression.
#pragma weak sqlite3_column_table_name
#pragma weak sqlite3_column_origin_name
#pragma weak sqlite3_table_column_metadata
static void tern_db_json_field(Str_t **o, const char *key, const char *v) {
    str_append_raw(o, key, (int64_t)strlen(key));
    Str_t *s = str_from(v ? v : "", v ? (int64_t)strlen(v) : 0);
    str_append_json(o, s);
    rl_s(s);
}
static Str_t *tern_db_describe(int64_t h, const Str_t *sql) {
    tern_db_conn *c = tern_db_conn_for(h);
    sqlite3_stmt *st = NULL;
    const char *tail = NULL;
    Str_t *out = TERN_EMPTY_STR;
    if (sqlite3_prepare_v2(c->conn, sql->data, (int)sql->len, &st, &tail) != SQLITE_OK || !st) {
        tern_db_json_field(&out, "{\"error\":", st || sqlite3_errcode(c->conn) != SQLITE_OK ? sqlite3_errmsg(c->conn) : "no SQL statement");
        str_append_raw(&out, "}", 1);
        return out;
    }
    str_append_raw(&out, "{\"params\":[", 11);
    for (int i = 1; i <= sqlite3_bind_parameter_count(st); i++) {
        if (i > 1) str_append_raw(&out, ",", 1);
        tern_db_json_field(&out, "", sqlite3_bind_parameter_name(st, i));
    }
    str_append_raw(&out, "],\"columns\":[", 13);
    for (int i = 0; i < sqlite3_column_count(st); i++) {
        const char *table = sqlite3_column_table_name ? sqlite3_column_table_name(st, i) : NULL;
        const char *origin = sqlite3_column_origin_name ? sqlite3_column_origin_name(st, i) : NULL;
        int notnull = 0, pk = 0;
        const char *decl = NULL;
        if (table && origin && sqlite3_table_column_metadata)
            sqlite3_table_column_metadata(c->conn, NULL, table, origin, &decl, NULL, &notnull, &pk, NULL);
        if (pk && decl && !sqlite3_stricmp(decl, "INTEGER")) notnull = 1;     // the rowid: never NULL
        tern_db_json_field(&out, i ? ",{\"name\":" : "{\"name\":", sqlite3_column_name(st, i));
        tern_db_json_field(&out, ",\"decl\":", sqlite3_column_decltype(st, i));
        tern_db_json_field(&out, ",\"table\":", table);
        tern_db_json_field(&out, ",\"column\":", origin);
        str_append_raw(&out, notnull ? ",\"not_null\":true}" : ",\"not_null\":false}", notnull ? 17 : 18);
    }
    str_append_raw(&out, "]}", 2);
    sqlite3_finalize(st);
    return out;
}
#else
static inline void tern_db_end_request(void) {}
TERN_TLS(bool tern_in_request;)
#endif
