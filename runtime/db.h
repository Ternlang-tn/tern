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
typedef struct { uint64_t hash; uint32_t len; char *sql; sqlite3_stmt *st; } tern_stmt_slot;
typedef struct { sqlite3 *conn; bool snapshot; tern_stmt_slot cache[TERN_STMT_CACHE]; } tern_db_conn;
static __thread tern_db_conn tern_db_local[TERN_MAX_DBS];
// Inside a web request, read queries share one read transaction (a snapshot) that is
// committed when the response is sent: one lock round-trip per request instead of one
// per query, and every read in the request sees the same consistent data. A statement
// that writes ends the snapshot first, so writes behave exactly as without it.
static __thread bool tern_in_request;
static int tern_db_snapshots = -1;               // TERN_DB_SNAPSHOT=0 turns request snapshots off
static void tern_db_end_request(void) {
    tern_in_request = false;
    for (int h = 0; h < tern_ndbs; h++) {
        tern_db_conn *c = &tern_db_local[h];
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
static tern_db_conn *tern_db_conn_for(int64_t h) {
    if (h < 0 || h >= tern_ndbs) tern_panic(0, "db: not an open database");
    tern_db_conn *c = &tern_db_local[h];
    if (!c->conn) {
        int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX | SQLITE_OPEN_URI;
        if (sqlite3_open_v2(tern_db_paths[h], &c->conn, flags, NULL) != SQLITE_OK) tern_panic(0, "db: can't open database");
        sqlite3_busy_timeout(c->conn, 5000);
        // memory-mapped reads skip the page cache and pread(): much faster lookups
        sqlite3_exec(c->conn, "PRAGMA synchronous=NORMAL; PRAGMA mmap_size=1073741824;",
                     NULL, NULL, NULL);
    }
    return c;
}
static void tern_db_error(int64_t h, sqlite3_stmt *st) {
    snprintf(tern_panic_msg, sizeof tern_panic_msg, "db: %s", sqlite3_errmsg(tern_db_local[h].conn));
    if (st) { sqlite3_reset(st); sqlite3_clear_bindings(st); }
    tern_fail();
}
static sqlite3_stmt *tern_db_prepare(int64_t h, const Str_t *sql, const StrArr_t *params) {
    tern_db_conn *c = tern_db_conn_for(h);
    uint64_t hash = str_hash(sql);
    tern_stmt_slot *slot = &c->cache[hash % TERN_STMT_CACHE];
    if (!(slot->st && slot->hash == hash && slot->len == sql->len && memcmp(slot->sql, sql->data, sql->len) == 0)) {
        if (slot->st) { sqlite3_finalize(slot->st); free(slot->sql); slot->st = NULL; }
        sqlite3_stmt *st;
        if (sqlite3_prepare_v3(c->conn, sql->data, (int)sql->len, SQLITE_PREPARE_PERSISTENT, &st, NULL) != SQLITE_OK)
            tern_db_error(h, NULL);
        slot->st = st; slot->hash = hash; slot->len = sql->len;
        slot->sql = (char *)malloc(sql->len + 1); memcpy(slot->sql, sql->data, sql->len);
    }
    sqlite3_stmt *st = slot->st;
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
static void tern_db_done(sqlite3_stmt *st) { sqlite3_reset(st); sqlite3_clear_bindings(st); }
static int64_t tern_db_exec(int64_t h, const Str_t *sql, const StrArr_t *params) {
    sqlite3_stmt *st = tern_db_prepare(h, sql, params);
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {}
    if (rc != SQLITE_DONE) tern_db_error(h, st);
    tern_db_done(st);
    return sqlite3_last_insert_rowid(tern_db_local[h].conn);
}
#else
static inline void tern_db_end_request(void) {}
static __thread bool tern_in_request;
#endif
