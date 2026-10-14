// Tern runtime: the web request a handler is running in (http.serve's glue sets it).
// Inside one, sqlite reads share a read transaction (a snapshot) per connection, which the
// glue ends when the response is ready (sqlite._request_end): one lock round-trip per request
// instead of one per query, and every read in the request sees the same data. The connections
// that hold a snapshot are noted here so the end of the request can find them.
#ifndef TERN_SLOT_TLS
TERN_TLS(bool tern_in_request;)
TERN_TLS(int tern_nsnaps;)
TERN_TLS(int tern_tid;)
TERN_TLS(void *tern_snaps[4];)
#endif
static inline bool tern_req_active(void) { return tern_in_request; }
// a connection (an sqlite3 *) that now holds a snapshot: false if not in a request or no room
static inline bool tern_req_snap_add(void *db) {
    if (!tern_in_request || tern_nsnaps >= 4) return false;
    tern_snaps[tern_nsnaps++] = db;
    return true;
}
// the snapshot ended early (a write needed the connection)
static inline void tern_req_snap_del(void *db) {
    for (int i = 0; i < tern_nsnaps; i++)
        if (tern_snaps[i] == db) { tern_snaps[i] = tern_snaps[--tern_nsnaps]; return; }
}
static inline void *tern_req_snap_pop(void) { return tern_nsnaps > 0 ? tern_snaps[--tern_nsnaps] : NULL; }
static inline int tern_req_snaps(void) { return tern_nsnaps; }
// a small number, different for every thread (0 is never used): who owns a connection
static int tern_tid_next;
static inline int64_t tern_req_tid(void) {
    if (!tern_tid) tern_tid = __atomic_add_fetch(&tern_tid_next, 1, __ATOMIC_RELAXED);
    return tern_tid;
}
