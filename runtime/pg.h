// Tern runtime: the C side of the pg module (PostgreSQL wire protocol v3; TERN_STD_PG, only
// in programs that import pg). std/pg.tn builds the API (pools, task-bound transactions) on
// these calls. Sockets are net.h sockets, so every wait parks only the task; with `import
// tls`, sslmode=require/verify-full starts TLS with PostgreSQL's SSLRequest.
//
// Queries use the extended protocol with text-format parameters and results. Each
// connection keeps its statements prepared (named, per SQL text), so a repeated query is
// one Bind + Execute + Sync round trip. Results come back as JSON text (typed: numbers,
// booleans, null) that json.decode turns into structs, or as all-string maps.

// pg.error(): per thread, set only at the end of a call (after its last wait), so the task
// that reads it right after a failed call sees its own message
static __thread char tern_pg_err[512];
static Str_t *tern_pg_error(void) { return str_from(tern_pg_err, (int64_t)strlen(tern_pg_err)); }

typedef struct {
    uint64_t hash;
    char *sql; uint32_t sqln;
    char name[16];
    int ncols;
    Str_t **cols;                     // column names, JSON-quoted with the colon ("\"id\":"), immortal
    uint32_t *types;                  // column type OIDs
} tern_pg_stmt;
#define TERN_PG_STMTS 256
typedef struct {
    int fd;
    bool broken;
    char txs;                         // from ReadyForQuery: 'I' idle, 'T' in a transaction, 'E' failed one
    char *in; uint32_t ilen, ioff, icap;
    char *out; uint32_t olen, ocap;
    tern_pg_stmt *stmts; int nstmts;
} tern_pg;
#define TERN_PG_MAX 4096
static tern_pg *tern_pgs[TERN_PG_MAX];
static int tern_pg_lock;

static void tern_pg_fail(const char *fmt, const char *a) { snprintf(tern_pg_err, sizeof tern_pg_err, fmt, a); }
static tern_pg *tern_pg_get(int64_t id) {
    tern_pg *c = id >= 0 && id < TERN_PG_MAX ? tern_pgs[id] : NULL;
    if (!c) tern_pg_fail("pg: not an open connection%s", "");
    return c;
}

// ---- output: messages are built in c->out and written in one go
static void tern_pg_put(tern_pg *c, const void *p, size_t n) {
    if (c->olen + n > c->ocap) {
        uint32_t cap = c->ocap ? c->ocap : 4096;
        while (cap < c->olen + n) cap *= 2;
        char *nb = (char *)realloc(c->out, cap);
        if (!nb) tern_oom();
        c->out = nb; c->ocap = cap;
    }
    memcpy(c->out + c->olen, p, n);
    c->olen += (uint32_t)n;
}
static void tern_pg_put8(tern_pg *c, int v) { char b = (char)v; tern_pg_put(c, &b, 1); }
static void tern_pg_put16(tern_pg *c, int v) { unsigned char b[2] = { (unsigned char)(v >> 8), (unsigned char)v }; tern_pg_put(c, b, 2); }
static void tern_pg_put32(tern_pg *c, int32_t v) {
    unsigned char b[4] = { (unsigned char)(v >> 24), (unsigned char)(v >> 16), (unsigned char)(v >> 8), (unsigned char)v };
    tern_pg_put(c, b, 4);
}
static void tern_pg_putz(tern_pg *c, const char *s, size_t n) { tern_pg_put(c, s, n); tern_pg_put8(c, 0); }
static uint32_t tern_pg_begin(tern_pg *c, char type) {       // -> where the length goes
    if (type) tern_pg_put8(c, type);
    uint32_t at = c->olen;
    tern_pg_put32(c, 0);
    return at;
}
static void tern_pg_end(tern_pg *c, uint32_t at) {
    uint32_t n = c->olen - at;
    c->out[at] = (char)(n >> 24); c->out[at + 1] = (char)(n >> 16); c->out[at + 2] = (char)(n >> 8); c->out[at + 3] = (char)n;
}
static bool tern_pg_flush(tern_pg *c) {
    bool ok = tern_net_write_raw(c->fd, c->out, c->olen);
    c->olen = 0;
    if (!ok) { c->broken = true; snprintf(tern_pg_err, sizeof tern_pg_err, "pg: connection lost (%s)", tern_net_err); }
    return ok;
}

// ---- input: one message at a time. false: the connection broke (tern_pg_err says so)
static inline uint32_t tern_pg_be32(const char *p) {
    return (uint32_t)(uint8_t)p[0] << 24 | (uint32_t)(uint8_t)p[1] << 16 | (uint32_t)(uint8_t)p[2] << 8 | (uint8_t)p[3];
}
static inline int tern_pg_be16(const char *p) { return (int)((uint32_t)(uint8_t)p[0] << 8 | (uint8_t)p[1]); }
static bool tern_pg_need(tern_pg *c, uint32_t n) {
    while (c->ilen - c->ioff < n) {
        if (c->ioff && c->ioff == c->ilen) c->ioff = c->ilen = 0;
        if (c->icap - c->ilen < 16384 || c->icap - c->ioff < n) {
            if (c->ioff) { memmove(c->in, c->in + c->ioff, c->ilen - c->ioff); c->ilen -= c->ioff; c->ioff = 0; }
            uint32_t cap = c->icap ? c->icap : 16384;
            while (cap < n || cap - c->ilen < 16384) cap *= 2;
            if (cap != c->icap) {
                char *nb = (char *)realloc(c->in, cap);
                if (!nb) tern_oom();
                c->in = nb; c->icap = cap;
            }
        }
        ssize_t r = tern_net_read_some(c->fd, c->in + c->ilen, c->icap - c->ilen);
        if (r <= 0) {
            c->broken = true;
            snprintf(tern_pg_err, sizeof tern_pg_err, "pg: connection lost%s%s", r < 0 ? " " : "", r < 0 ? tern_net_err : "");
            return false;
        }
        c->ilen += (uint32_t)r;
    }
    return true;
}
// the next message: its type, and its body in *body / *n (valid until the next call)
static int tern_pg_next(tern_pg *c, const char **body, uint32_t *n) {
    for (;;) {
        if (!tern_pg_need(c, 5)) return -1;
        char type = c->in[c->ioff];
        uint32_t len = tern_pg_be32(c->in + c->ioff + 1);
        if (len < 4 || len > (1u << 30)) { c->broken = true; tern_pg_fail("pg: protocol error (bad message length)%s", ""); return -1; }
        if (!tern_pg_need(c, len + 1)) return -1;
        *body = c->in + c->ioff + 5;
        *n = len - 4;
        c->ioff += len + 1;
        if (type == 'N' || type == 'S' || type == 'A') continue;     // notices, parameter changes, notifications
        return type;
    }
}
// an ErrorResponse's fields -> tern_pg_err: "ERROR 42P01: relation \"x\" does not exist (DETAIL...)"
static void tern_pg_server_error_to(char *out, size_t cap, const char *p, uint32_t n) {
    const char *sev = "ERROR", *code = "", *msg = "", *detail = "", *hint = "";
    for (const char *e = p + n; p < e && *p; ) {
        char f = *p++;
        const char *v = p;
        p += strnlen(p, (size_t)(e - p)) + 1;
        if (f == 'S') sev = v; else if (f == 'C') code = v; else if (f == 'M') msg = v;
        else if (f == 'D') detail = v; else if (f == 'H') hint = v;
    }
    int k = snprintf(out, cap, "%s %s: %s", sev, code, msg);
    if (*detail && k < (int)cap) k += snprintf(out + k, cap - k, " (%s)", detail);
    if (*hint && k < (int)cap) snprintf(out + k, cap - k, " hint: %s", hint);
}
static void tern_pg_server_error(const char *p, uint32_t n) { tern_pg_server_error_to(tern_pg_err, sizeof tern_pg_err, p, n); }

// ---- connecting: postgres://user:password@host:port/dbname?sslmode=disable|require|verify-full
typedef struct { char user[128], pass[256], host[256], db[128], ssl[32]; int port; } tern_pg_url;
static int tern_pg_unhex(int ch) { return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1; }
static void tern_pg_part(char *out, size_t cap, const char *p, const char *e) {     // %-decoded
    size_t o = 0;
    for (; p < e && o + 1 < cap; p++) {
        if (*p == '%' && e - p > 2 && tern_pg_unhex(p[1]) >= 0 && tern_pg_unhex(p[2]) >= 0) {
            out[o++] = (char)(tern_pg_unhex(p[1]) * 16 + tern_pg_unhex(p[2]));
            p += 2;
        } else out[o++] = *p;
    }
    out[o] = 0;
}
static bool tern_pg_parse_url(const Str_t *url, tern_pg_url *u) {
    memset(u, 0, sizeof *u);
    u->port = 5432;
    snprintf(u->host, sizeof u->host, "localhost");
    snprintf(u->user, sizeof u->user, "postgres");
    snprintf(u->ssl, sizeof u->ssl, "prefer");
    const char *p = url->data, *e = p + url->len;
    if (url->len > 13 && !memcmp(p, "postgresql://", 13)) p += 13;
    else if (url->len > 11 && !memcmp(p, "postgres://", 11)) p += 11;
    else return false;
    const char *slash = p;
    while (slash < e && *slash != '/' && *slash != '?') slash++;
    const char *at = NULL;
    for (const char *q = p; q < slash; q++) if (*q == '@') at = q;
    if (at) {
        const char *colon = p;
        while (colon < at && *colon != ':') colon++;
        tern_pg_part(u->user, sizeof u->user, p, colon);
        if (colon < at) tern_pg_part(u->pass, sizeof u->pass, colon + 1, at);
        p = at + 1;
    }
    const char *hp = p, *pc = NULL;
    if (*hp == '[') { const char *rb = memchr(hp, ']', (size_t)(slash - hp)); if (!rb) return false; tern_pg_part(u->host, sizeof u->host, hp + 1, rb); pc = rb + 1 < slash && rb[1] == ':' ? rb + 1 : NULL; }
    else { for (const char *q = hp; q < slash; q++) if (*q == ':') pc = q; if (slash > hp) tern_pg_part(u->host, sizeof u->host, hp, pc ? pc : slash); }
    if (pc) u->port = atoi(pc + 1);
    snprintf(u->db, sizeof u->db, "%s", u->user);
    const char *qm = slash;
    if (slash < e && *slash == '/') {
        qm = slash + 1;
        while (qm < e && *qm != '?') qm++;
        if (qm > slash + 1) tern_pg_part(u->db, sizeof u->db, slash + 1, qm);
    }
    while (qm < e) {                                  // ?sslmode=...&...
        const char *k = qm + 1, *amp = k;
        while (amp < e && *amp != '&') amp++;
        if ((size_t)(amp - k) > 8 && !memcmp(k, "sslmode=", 8)) tern_pg_part(u->ssl, sizeof u->ssl, k + 8, amp);
        qm = amp;
    }
    return true;
}

// SCRAM-SHA-256 (RFC 5802 / 7677), what PostgreSQL uses by default
static void tern_pg_sasl_msg(tern_pg *c, const char *mech, const char *data, size_t n) {
    uint32_t at = tern_pg_begin(c, 'p');
    if (mech) { tern_pg_putz(c, mech, strlen(mech)); tern_pg_put32(c, (int32_t)n); }
    tern_pg_put(c, data, n);
    tern_pg_end(c, at);
}
static bool tern_pg_scram(tern_pg *c, const char *pass) {
    uint8_t raw[18];
    char nonce[32], first[160], msg_buf[1024];
    tc_random(raw, sizeof raw);
    size_t nn = tc_b64_enc(nonce, raw, sizeof raw, false, true);
    nonce[nn] = 0;
    int fn = snprintf(first, sizeof first, "n,,n=,r=%s", nonce);
    tern_pg_sasl_msg(c, "SCRAM-SHA-256", first, (size_t)fn);
    if (!tern_pg_flush(c)) return false;
    const char *b; uint32_t n;
    int t = tern_pg_next(c, &b, &n);
    if (t == 'E') { tern_pg_server_error(b, n); return false; }
    if (t != 'R' || n < 4 || tern_pg_be32(b) != 11) { if (t >= 0) tern_pg_fail("pg: SCRAM: unexpected reply%s", ""); return false; }
    char server_first[512];
    snprintf(server_first, sizeof server_first, "%.*s", (int)(n - 4), b + 4);
    const char *r = strstr(server_first, "r="), *s = strstr(server_first, ",s="), *i = strstr(server_first, ",i=");
    if (!r || !s || !i || strncmp(r + 2, nonce, nn) != 0) { tern_pg_fail("pg: SCRAM: bad server message%s", ""); return false; }
    char rnonce[256], salt64[256];
    snprintf(rnonce, sizeof rnonce, "%.*s", (int)(s - r - 2), r + 2);
    snprintf(salt64, sizeof salt64, "%.*s", (int)(i - s - 3), s + 3);
    int iters = atoi(i + 3);
    uint8_t salt[192], salted[32], ckey[32], stored[32], csig[32], proof[32], skey[32], ssig[32];
    int64_t sn = tc_b64_dec(salt, salt64, strlen(salt64), false);
    if (sn <= 0 || iters < 1) { tern_pg_fail("pg: SCRAM: bad salt%s", ""); return false; }
    tc_pbkdf2_sha256((const uint8_t *)pass, strlen(pass), salt, (size_t)sn, (uint64_t)iters, salted, 32);
    tc_hmac256(salted, 32, (const uint8_t *)"Client Key", 10, ckey);
    tc_sha256 h;
    tc_sha256_init(&h); tc_sha256_update(&h, ckey, 32); tc_sha256_final(&h, stored);
    char final_wo[320];
    int fw = snprintf(final_wo, sizeof final_wo, "c=biws,r=%s", rnonce);
    int am = snprintf(msg_buf, sizeof msg_buf, "%s,%s,%s", first + 3, server_first, final_wo);
    tc_hmac256(stored, 32, (const uint8_t *)msg_buf, (size_t)am, csig);
    for (int k = 0; k < 32; k++) proof[k] = ckey[k] ^ csig[k];
    char final_msg[512], p64[64];
    size_t pn = tc_b64_enc(p64, proof, 32, false, true);
    int fl = snprintf(final_msg, sizeof final_msg, "%.*s,p=%.*s", fw, final_wo, (int)pn, p64);
    tern_pg_sasl_msg(c, NULL, final_msg, (size_t)fl);
    if (!tern_pg_flush(c)) return false;
    t = tern_pg_next(c, &b, &n);
    if (t == 'E') { tern_pg_server_error(b, n); return false; }
    if (t != 'R' || n < 4 || tern_pg_be32(b) != 12) { if (t >= 0) tern_pg_fail("pg: SCRAM: unexpected final reply%s", ""); return false; }
    tc_hmac256(salted, 32, (const uint8_t *)"Server Key", 10, skey);
    tc_hmac256(skey, 32, (const uint8_t *)msg_buf, (size_t)am, ssig);
    char v64[64];
    size_t vn = tc_b64_enc(v64, ssig, 32, false, true);
    if (n - 4 < 2 + vn || memcmp(b + 4, "v=", 2) || memcmp(b + 6, v64, vn)) {
        tern_pg_fail("pg: SCRAM: the server's signature is wrong (not the real server?)%s", "");
        return false;
    }
    return true;
}
static void tern_pg_free(tern_pg *c) {
    for (int i = 0; i < c->nstmts; i++) { free(c->stmts[i].sql); free(c->stmts[i].types); free(c->stmts[i].cols); }
    free(c->stmts); free(c->in); free(c->out); free(c);
}
// -> a connection id, or -1 (pg.error() says why)
static int64_t tern_pg_connect(const Str_t *url) {
    tern_pg_url *u = (tern_pg_url *)malloc(sizeof *u);
    if (!u) tern_oom();
    if (!tern_pg_parse_url(url, u)) { free(u); tern_pg_fail("pg: not a postgres:// url%s", ""); return -1; }
    Str_t *h = str_from(u->host, (int64_t)strlen(u->host));
    int64_t fd = tern_net_connect(h, u->port);
    if (fd < 0) { rl_s(h); snprintf(tern_pg_err, sizeof tern_pg_err, "pg: %s", tern_net_err); free(u); return -1; }
    tern_pg *c = (tern_pg *)calloc(1, sizeof *c);
    if (!c) tern_oom();
    c->fd = (int)fd;
    c->stmts = (tern_pg_stmt *)calloc(TERN_PG_STMTS, sizeof *c->stmts);
    bool want_tls = strcmp(u->ssl, "disable") && strcmp(u->ssl, "prefer") && strcmp(u->ssl, "allow");
    const char *b; uint32_t n;
    int t;
    if (want_tls) {
#ifdef TERN_STD_TLS
        uint32_t at = tern_pg_begin(c, 0);
        tern_pg_put32(c, 80877103);                       // SSLRequest
        tern_pg_end(c, at);
        if (!tern_pg_flush(c) || !tern_pg_need(c, 1)) goto fail;
        char answer = c->in[c->ioff++];
        if (answer != 'S') { tern_pg_fail("pg: the server doesn't accept TLS connections%s", ""); goto fail; }
        if (!tern_tls_client(fd, h, !strcmp(u->ssl, "verify-full"), 30000)) {
            snprintf(tern_pg_err, sizeof tern_pg_err, "pg: %s", tern_net_err);
            goto fail;
        }
#else
        tern_pg_fail("pg: sslmode=%s needs `import tls`", u->ssl);
        goto fail;
#endif
    }
    {
        uint32_t at = tern_pg_begin(c, 0);                // StartupMessage, protocol 3.0
        tern_pg_put32(c, 196608);
        tern_pg_putz(c, "user", 4); tern_pg_putz(c, u->user, strlen(u->user));
        tern_pg_putz(c, "database", 8); tern_pg_putz(c, u->db, strlen(u->db));
        tern_pg_putz(c, "application_name", 16); tern_pg_putz(c, "tern", 4);
        tern_pg_putz(c, "client_encoding", 15); tern_pg_putz(c, "UTF8", 4);
        tern_pg_put8(c, 0);
        tern_pg_end(c, at);
        if (!tern_pg_flush(c)) goto fail;
    }
    for (;;) {
        t = tern_pg_next(c, &b, &n);
        if (t < 0) goto fail;
        if (t == 'E') { tern_pg_server_error(b, n); goto fail; }
        if (t == 'Z') { c->txs = n ? b[0] : 'I'; break; }
        if (t != 'R' || n < 4) continue;                  // BackendKeyData etc.
        uint32_t kind = tern_pg_be32(b);
        if (kind == 0) continue;                          // AuthenticationOk
        if (kind == 3) {                                  // cleartext password
            uint32_t at = tern_pg_begin(c, 'p');
            tern_pg_putz(c, u->pass, strlen(u->pass));
            tern_pg_end(c, at);
            if (!tern_pg_flush(c)) goto fail;
        } else if (kind == 10) {                          // SASL: the mechanisms follow
            bool scram = false;
            for (const char *m = b + 4; m < b + n && *m; m += strlen(m) + 1) if (!strcmp(m, "SCRAM-SHA-256")) scram = true;
            if (!scram) { tern_pg_fail("pg: the server wants a SASL mechanism other than SCRAM-SHA-256%s", ""); goto fail; }
            if (!tern_pg_scram(c, u->pass)) goto fail;
        } else {
            snprintf(tern_pg_err, sizeof tern_pg_err, "pg: unsupported authentication method %u (use scram-sha-256 or password)", kind);
            goto fail;
        }
    }
    rl_s(h);
    free(u);
    tern_alock(&tern_pg_lock);
    int id = -1;
    for (int i = 0; i < TERN_PG_MAX; i++) if (!tern_pgs[i]) { id = i; tern_pgs[i] = c; break; }
    tern_aunlock(&tern_pg_lock);
    if (id < 0) { tern_net_close(fd); tern_pg_free(c); tern_pg_fail("pg: too many connections%s", ""); return -1; }
    tern_pg_err[0] = 0;
    return id;
fail:
    rl_s(h);
    free(u);
    tern_net_close(fd);
    tern_pg_free(c);
    return -1;
}
static void tern_pg_close(int64_t id) {
    tern_pg *c = id >= 0 && id < TERN_PG_MAX ? tern_pgs[id] : NULL;
    if (!c) return;
    tern_alock(&tern_pg_lock);
    tern_pgs[id] = NULL;
    tern_aunlock(&tern_pg_lock);
    if (!c->broken) { uint32_t at = tern_pg_begin(c, 'X'); tern_pg_end(c, at); tern_net_write_raw(c->fd, c->out, c->olen); }
    tern_net_close(c->fd);
    tern_pg_free(c);
}
static bool tern_pg_broken(int64_t id) { tern_pg *c = id >= 0 && id < TERN_PG_MAX ? tern_pgs[id] : NULL; return !c || c->broken; }
static bool tern_pg_in_tx(int64_t id) { tern_pg *c = id >= 0 && id < TERN_PG_MAX ? tern_pgs[id] : NULL; return c && c->txs != 'I'; }

// ---- running a statement. mode 0: rows affected; 1: rows as JSON (typed); 2: rows as JSON
// with every value a string (NULL -> ""); 3: like 1, but only the first row as an object
// ("null" when there is none)
static tern_pg_stmt *tern_pg_find(tern_pg *c, const Str_t *sql, uint64_t hash) {
    for (int i = 0; i < c->nstmts; i++) {
        tern_pg_stmt *s = &c->stmts[i];
        if (s->hash == hash && s->sqln == sql->len && !memcmp(s->sql, sql->data, sql->len)) return s;
    }
    return NULL;
}
static void tern_pg_value(Str_t **o, const char *v, int32_t len, uint32_t type, int mode) {
    if (len < 0) { if (mode == 2) str_append_raw(o, "\"\"", 2); else str_append_raw(o, "null", 4); return; }
    if (mode != 2) {
        switch (type) {
        case 16: str_append_raw(o, v[0] == 't' ? "true" : "false", v[0] == 't' ? 4 : 5); return;         // bool
        case 20: case 21: case 23: case 26: str_append_raw(o, v, len); return;                           // ints, oid
        case 700: case 701: case 1700:                                                                   // floats, numeric
            if (len && (v[0] == '-' || (v[0] >= '0' && v[0] <= '9')) && v[len - 1] != 'y') { str_append_raw(o, v, len); return; }
            break;
        }
    }
    str_append_raw(o, "\"", 1);                       // a JSON string, escaped as it's copied
    const char *p = v, *e = v + len, *run = p;
    for (; p < e; p++) {
        unsigned char ch = (unsigned char)*p;
        if (ch >= 0x20 && ch != '"' && ch != '\\') continue;
        str_append_raw(o, run, p - run);
        char esc[8];
        int k = ch == '"' ? snprintf(esc, sizeof esc, "\\\"") : ch == '\\' ? snprintf(esc, sizeof esc, "\\\\") :
                ch == '\n' ? snprintf(esc, sizeof esc, "\\n") : ch == '\r' ? snprintf(esc, sizeof esc, "\\r") :
                ch == '\t' ? snprintf(esc, sizeof esc, "\\t") : snprintf(esc, sizeof esc, "\\u%04x", ch);
        str_append_raw(o, esc, k);
        run = p + 1;
    }
    str_append_raw(o, run, e - run);
    str_append_raw(o, "\"", 1);
}
static Str_t *tern_pg_colname(const char *name) {    // "\"name\":" (JSON-quoted, immortal)
    Str_t *q = TERN_EMPTY_STR;
    Str_t *n = str_from(name, (int64_t)strlen(name));
    str_append_json(&q, n);
    rl_s(n);
    str_append_raw(&q, ":", 1);
    Str_t *lit = str_literal(q->data, q->len);
    rl_s(q);
    return lit;
}
// false: an error (tern_pg_err); *out gets the result (mode 0: rows affected in *affected)
static bool tern_pg_run(int64_t id, const Str_t *sql, const StrArr_t *params, int mode, Str_t **out, int64_t *affected) {
    tern_pg *c = tern_pg_get(id);
    if (!c) return false;
    if (c->broken) { tern_pg_fail("pg: the connection is broken%s", ""); return false; }
    uint64_t hash = str_hash(sql);
    tern_pg_stmt *st = tern_pg_find(c, sql, hash);
    tern_pg_stmt fresh;
    bool describe = st == NULL;
    const char *name = st ? st->name : "";
    if (!st) {                                         // prepare it (named, if there's room to keep it)
        memset(&fresh, 0, sizeof fresh);
        if (c->nstmts < TERN_PG_STMTS) snprintf(fresh.name, sizeof fresh.name, "t%d", c->nstmts);
        name = fresh.name;
        uint32_t at = tern_pg_begin(c, 'P');
        tern_pg_putz(c, name, strlen(name));
        tern_pg_putz(c, sql->data, sql->len);
        tern_pg_put16(c, 0);
        tern_pg_end(c, at);
        at = tern_pg_begin(c, 'D');
        tern_pg_put8(c, 'S');
        tern_pg_putz(c, name, strlen(name));
        tern_pg_end(c, at);
    }
    uint32_t at = tern_pg_begin(c, 'B');               // Bind: text parameters, text results
    tern_pg_put8(c, 0);
    tern_pg_putz(c, name, strlen(name));
    tern_pg_put16(c, 0);
    tern_pg_put16(c, (int)params->len);
    for (uint32_t i = 0; i < params->len; i++) {
        Str_t *v = (Str_t *)tern_dec(params->data[i]);
        tern_pg_put32(c, (int32_t)v->len);
        tern_pg_put(c, v->data, v->len);
    }
    tern_pg_put16(c, 0);
    tern_pg_end(c, at);
    at = tern_pg_begin(c, 'E');                        // Execute, every row
    tern_pg_put8(c, 0);
    tern_pg_put32(c, 0);
    tern_pg_end(c, at);
    at = tern_pg_begin(c, 'S');                        // Sync
    tern_pg_end(c, at);
    if (!tern_pg_flush(c)) return false;
    // pg.error() is per thread and other tasks run while this one waits for the rest of the
    // reply, so the server's message is kept here and only set on the way out
    char errmsg[512];
    errmsg[0] = 0;
    bool ok = true, first_row = true, parsed = false;
    int ncols = st ? st->ncols : 0;
    uint32_t *types = st ? st->types : NULL;
    Str_t **cols = st ? st->cols : NULL;
    Str_t *res = TERN_EMPTY_STR;
    if (mode == 1 || mode == 2) str_append_raw(&res, "[", 1);
    int64_t rows = 0;
    const char *b; uint32_t n;
    for (;;) {
        int t = tern_pg_next(c, &b, &n);
        if (t < 0) { rl_s(res); if (describe && fresh.types) { free(fresh.types); free(fresh.cols); } return false; }
        if (t == 'Z') { c->txs = n ? b[0] : 'I'; break; }
        if (t == 'E') { tern_pg_server_error_to(errmsg, sizeof errmsg, b, n); ok = false; continue; }
        if (t == '1') parsed = true;                   // ParseComplete: the server has the statement now
        if (!ok) continue;
        if (t == 'T' && describe) {                    // RowDescription
            ncols = tern_pg_be16(b);
            fresh.ncols = ncols;
            fresh.types = (uint32_t *)calloc((size_t)ncols + 1, sizeof *fresh.types);
            fresh.cols = (Str_t **)calloc((size_t)ncols + 1, sizeof *fresh.cols);
            const char *p = b + 2;
            for (int i = 0; i < ncols; i++) {
                fresh.cols[i] = tern_pg_colname(p);
                p += strlen(p) + 1;
                fresh.types[i] = tern_pg_be32(p + 6);
                p += 18;
            }
            types = fresh.types; cols = fresh.cols;
        } else if (t == 'D') {                         // DataRow
            rows++;
            if (mode == 0 || (mode == 3 && !first_row)) continue;
            if (!first_row) str_append_raw(&res, ",", 1);
            first_row = false;
            str_append_raw(&res, "{", 1);
            int nf = tern_pg_be16(b);
            const char *p = b + 2;
            for (int i = 0; i < nf && i < ncols; i++) {
                int32_t len = (int32_t)tern_pg_be32(p);
                p += 4;
                if (i) str_append_raw(&res, ",", 1);
                str_append(&res, cols[i]);
                tern_pg_value(&res, p, len, types[i], mode);
                if (len > 0) p += len;
            }
            str_append_raw(&res, "}", 1);
        } else if (t == 'C') {                         // CommandComplete: "INSERT 0 3", "UPDATE 2", ...
            const char *sp = NULL;
            for (const char *q = b; q < b + n && *q; q++) if (*q == ' ') sp = q;
            if (sp) *affected = strtoll(sp + 1, NULL, 10); else *affected = rows;
        }
    }
    if (describe && fresh.name[0] && parsed && fresh.cols == NULL && fresh.types == NULL) {
        fresh.types = (uint32_t *)calloc(1, sizeof *fresh.types);    // (NoData: no columns)
        fresh.cols = (Str_t **)calloc(1, sizeof *fresh.cols);
    }
    if (!ok && !(describe && fresh.name[0] && parsed)) {
        rl_s(res);
        if (describe) { free(fresh.types); free(fresh.cols); }
        snprintf(tern_pg_err, sizeof tern_pg_err, "%s", errmsg);
        return false;
    }
    if (describe && fresh.name[0]) {                   // keep the prepared statement (even if running it failed)
        fresh.hash = hash;
        fresh.sql = (char *)malloc(sql->len + 1);
        memcpy(fresh.sql, sql->data, sql->len);
        fresh.sqln = sql->len;
        c->stmts[c->nstmts++] = fresh;
    } else if (describe) {
        free(fresh.types); free(fresh.cols);
    }
    if (!ok) { rl_s(res); snprintf(tern_pg_err, sizeof tern_pg_err, "%s", errmsg); return false; }
    if (mode == 1 || mode == 2) str_append_raw(&res, "]", 1);
    if (mode == 3 && first_row) str_append_raw(&res, "null", 4);
    *out = res;
    tern_pg_err[0] = 0;
    return true;
}
static int64_t tern_pg_exec(int64_t id, const Str_t *sql, const StrArr_t *params) {
    Str_t *out = NULL;
    int64_t n = 0;
    if (!tern_pg_run(id, sql, params, 0, &out, &n)) return -1;
    rl_s(out);
    return n;
}
static Str_t *tern_pg_query(int64_t id, const Str_t *sql, const StrArr_t *params, int64_t mode) {
    Str_t *out = NULL;
    int64_t n = 0;
    if (!tern_pg_run(id, sql, params, (int)mode, &out, &n)) return str_from(mode == 3 ? "null" : "[]", mode == 3 ? 4 : 2);
    return out;
}

// ---- transactions bound to a task: pool id + the running task -> the connection it holds
typedef struct { int64_t pool; void *task; int64_t conn; } tern_pg_bind_t;
static tern_pg_bind_t *tern_pg_binds;
static int tern_pg_nbinds, tern_pg_cbinds, tern_pg_bind_lock, tern_pg_npools;
static int64_t tern_pg_pool_new(void) { return __atomic_add_fetch(&tern_pg_npools, 1, __ATOMIC_RELAXED); }
static int64_t tern_pg_bound(int64_t pool) {
    void *me = tern_cur();
    int64_t conn = -1;
    tern_alock(&tern_pg_bind_lock);
    for (int i = 0; i < tern_pg_nbinds; i++) if (tern_pg_binds[i].pool == pool && tern_pg_binds[i].task == me) { conn = tern_pg_binds[i].conn; break; }
    tern_aunlock(&tern_pg_bind_lock);
    return conn;
}
static void tern_pg_bind(int64_t pool, int64_t conn) {
    tern_alock(&tern_pg_bind_lock);
    if (tern_pg_nbinds == tern_pg_cbinds) {
        tern_pg_cbinds = tern_pg_cbinds ? tern_pg_cbinds * 2 : 16;
        tern_pg_binds = (tern_pg_bind_t *)realloc(tern_pg_binds, (size_t)tern_pg_cbinds * sizeof *tern_pg_binds);
        if (!tern_pg_binds) tern_oom();
    }
    tern_pg_binds[tern_pg_nbinds++] = (tern_pg_bind_t){ pool, tern_cur(), conn };
    tern_aunlock(&tern_pg_bind_lock);
}
static void tern_pg_unbind(int64_t pool) {
    void *me = tern_cur();
    tern_alock(&tern_pg_bind_lock);
    for (int i = 0; i < tern_pg_nbinds; i++)
        if (tern_pg_binds[i].pool == pool && tern_pg_binds[i].task == me) { tern_pg_binds[i] = tern_pg_binds[--tern_pg_nbinds]; break; }
    tern_aunlock(&tern_pg_bind_lock);
}
