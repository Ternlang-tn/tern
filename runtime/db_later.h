// Tern runtime: import sqlite: d.exec_later and d.flush (write-behind).
//
// d.exec_later(sql, params) queues a write and returns at once; a background thread commits
// everything queued, in order, in one transaction every TERN_DB_LATER_MS (50) milliseconds,
// and at exit. For writes whose loss in a crash is acceptable (view counts, clicks, last-seen
// times): a request no longer waits for SQLite at all. d.flush() commits what's queued now,
// before a read that must see it. A queued write that fails is reported on stderr (there's
// nobody left to hand the error to) and the others still commit.
//
// The writer is a plain thread with its own connection; it meets the tasks' write batches at
// SQLite's lock once per flush.
#ifdef TERN_WITH_SQLITE
typedef struct tern_db_later_item {
    struct tern_db_later_item *next;
    char *sql;
    int n;
    char **params;                    // n values (NULL: SQL NULL)
} tern_db_later_item;
typedef struct {
    pthread_mutex_t mu;               // guards the queue and `started`
    pthread_cond_t cv;
    tern_db_later_item *head, *tail;
    bool started;
    pthread_mutex_t run;              // one flush at a time, so writes commit in order
    sqlite3 *conn;                    // the writer's own connection (opened by the first flush)
    struct { char *sql; sqlite3_stmt *st; } cache[32];
} tern_db_later_q;
static tern_db_later_q tern_db_later[TERN_MAX_DBS];
static int tern_db_later_ms = -1;
static pthread_once_t tern_db_later_once = PTHREAD_ONCE_INIT;

static sqlite3_stmt *tern_db_later_stmt(tern_db_later_q *q, const char *sql) {
    unsigned k = 0;
    for (const char *p = sql; *p; p++) k = k * 31 + (unsigned char)*p;
    k %= 32;
    if (q->cache[k].st && !strcmp(q->cache[k].sql, sql)) return q->cache[k].st;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v3(q->conn, sql, -1, SQLITE_PREPARE_PERSISTENT, &st, NULL) != SQLITE_OK) return NULL;
    if (q->cache[k].st) { sqlite3_finalize(q->cache[k].st); free(q->cache[k].sql); }
    q->cache[k].st = st;
    q->cache[k].sql = strdup(sql);
    return st;
}
static void tern_db_later_free(tern_db_later_item *it) {
    for (int i = 0; i < it->n; i++) free(it->params[i]);
    free(it->params);
    free(it->sql);
    free(it);
}
// Commit everything queued for database h (on the calling thread, which waits).
static void tern_db_later_flush(int64_t h) {
    tern_db_later_q *q = &tern_db_later[h];
    pthread_mutex_lock(&q->run);
    pthread_mutex_lock(&q->mu);
    tern_db_later_item *it = q->head;
    q->head = q->tail = NULL;
    pthread_mutex_unlock(&q->mu);
    if (!it) { pthread_mutex_unlock(&q->run); return; }
    if (!q->conn) {
        if (sqlite3_open_v2(tern_db_paths[h], &q->conn, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX | SQLITE_OPEN_URI, NULL) != SQLITE_OK) {
            fprintf(stderr, "sqlite: exec_later: can't open %s\n", tern_db_paths[h]);
            while (it) { tern_db_later_item *n = it->next; tern_db_later_free(it); it = n; }
            pthread_mutex_unlock(&q->run);
            return;
        }
        sqlite3_busy_timeout(q->conn, 5000);
        sqlite3_exec(q->conn, "PRAGMA synchronous=NORMAL;", NULL, NULL, NULL);
        pthread_mutex_lock(&tern_db_pragma_mu);
        if (tern_db_pragmas[h]) sqlite3_exec(q->conn, tern_db_pragmas[h], NULL, NULL, NULL);
        pthread_mutex_unlock(&tern_db_pragma_mu);
    }
    sqlite3_exec(q->conn, "BEGIN IMMEDIATE", NULL, NULL, NULL);
    while (it) {
        sqlite3_stmt *st = tern_db_later_stmt(q, it->sql);
        int rc = SQLITE_ERROR;
        if (st) {
            for (int i = 0; i < it->n; i++) {
                const char *v = it->params[i];
                size_t len = v ? strlen(v) : 0;
                bool canon = v && len > 0 && len < 19 && (v[0] != '0' || len == 1) && !(v[0] == '-' && (len == 1 || v[1] == '0'));
                for (size_t k = v && v[0] == '-' ? 1 : 0; canon && k < len; k++) canon = v[k] >= '0' && v[k] <= '9';
                if (canon) sqlite3_bind_int64(st, i + 1, strtoll(v, NULL, 10));   // (as exec binds them)
                else if (v) sqlite3_bind_text(st, i + 1, v, (int)len, SQLITE_STATIC);
                else sqlite3_bind_null(st, i + 1);
            }
            while ((rc = sqlite3_step(st)) == SQLITE_ROW) {}
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
        }
        if (rc != SQLITE_DONE) {
            fprintf(stderr, "sqlite: a write from exec_later failed: %s (%s)\n", sqlite3_errmsg(q->conn), it->sql);
            if (sqlite3_get_autocommit(q->conn)) sqlite3_exec(q->conn, "BEGIN IMMEDIATE", NULL, NULL, NULL);
        }
        tern_db_later_item *n = it->next;
        tern_db_later_free(it);
        it = n;
    }
    if (sqlite3_exec(q->conn, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        fprintf(stderr, "sqlite: writes from exec_later couldn't commit: %s\n", sqlite3_errmsg(q->conn));
        sqlite3_exec(q->conn, "ROLLBACK", NULL, NULL, NULL);
    }
    pthread_mutex_unlock(&q->run);
}
static void tern_db_later_flush_all(void) {
    for (int h = 0; h < tern_ndbs; h++) if (tern_db_later[h].started) tern_db_later_flush(h);
}
static void *tern_db_later_thread(void *arg) {
    int64_t h = (int64_t)(intptr_t)arg;
    tern_db_later_q *q = &tern_db_later[h];
    for (;;) {
        pthread_mutex_lock(&q->mu);
        while (!q->head) pthread_cond_wait(&q->cv, &q->mu);
        pthread_mutex_unlock(&q->mu);
        struct timespec ts = { tern_db_later_ms / 1000, (long)(tern_db_later_ms % 1000) * 1000000L };
        nanosleep(&ts, NULL);                    // (let a batch gather)
        tern_db_later_flush(h);
    }
    return NULL;
}
static void tern_db_later_setup(void) {
    const char *e = getenv("TERN_DB_LATER_MS");
    tern_db_later_ms = e && atoi(e) >= 0 ? atoi(e) : 50;
    for (int h = 0; h < TERN_MAX_DBS; h++) {
        pthread_mutex_init(&tern_db_later[h].mu, NULL);
        pthread_cond_init(&tern_db_later[h].cv, NULL);
        pthread_mutex_init(&tern_db_later[h].run, NULL);
    }
    atexit(tern_db_later_flush_all);
}
static void tern_db_exec_later(int64_t h, const Str_t *sql, const StrArr_t *params) {
    if (h < 0 || h >= tern_ndbs) tern_panic(0, "sqlite: not an open database");
    pthread_once(&tern_db_later_once, tern_db_later_setup);
    tern_db_later_item *it = (tern_db_later_item *)calloc(1, sizeof *it);
    if (!it) tern_oom();
    it->sql = tern_cstr(sql);
    it->n = (int)params->len;
    it->params = (char **)calloc(params->len ? params->len : 1, sizeof(char *));
    if (!it->params) tern_oom();
    for (uint32_t i = 0; i < params->len; i++) {
        Str_t *v = (Str_t *)tern_dec(params->data[i]);
        it->params[i] = (v->len == 1 && v->data[0] == 0) ? NULL : tern_cstr(v);    // sqlite.NULL
    }
    tern_db_later_q *q = &tern_db_later[h];
    pthread_mutex_lock(&q->mu);
    if (q->tail) q->tail->next = it; else q->head = it;
    q->tail = it;
    bool start = !q->started;
    q->started = true;
    pthread_cond_signal(&q->cv);
    pthread_mutex_unlock(&q->mu);
    if (start) {
        pthread_t t;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        pthread_create(&t, &a, tern_db_later_thread, (void *)(intptr_t)h);
        pthread_attr_destroy(&a);
    }
}
static void tern_db_flush(int64_t h) {
    if (h < 0 || h >= tern_ndbs) tern_panic(0, "sqlite: not an open database");
    pthread_once(&tern_db_later_once, tern_db_later_setup);
    tern_db_later_flush(h);
}
#endif
