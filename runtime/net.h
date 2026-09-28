// Tern runtime: TCP sockets for tasks (the net module).
// ---------------------------------------------------------------- net
// Sockets are non-blocking; an operation that would block parks the task on the poller
// (runtime/async.h) and retries when the socket is ready. Outside a task it waits with
// poll(). A socket is its file descriptor; net.Conn and net.Listener hold it. Each
// connection has a read buffer (for read_line / read_exact) kept with its poller state.
#include <sys/uio.h>                           // writev
static __thread char tern_net_err[160];
static __thread char tern_net_rbuf[65536];     // plain reads land here, then become a str

static void *tern_db_task(void) { return tern_cur(); }      // (runtime/db.h: whose transaction)

static void tern_net_seterr(const char *what, int e) {
    snprintf(tern_net_err, sizeof tern_net_err, "%s: %s", what, strerror(e));
}
static Str_t *tern_net_error(void) { return str_from(tern_net_err, (int64_t)strlen(tern_net_err)); }

// Socket I/O with read(2) / write(2) semantics that goes through TLS when the socket has
// a session (runtime/tls.h, only in programs that import tls).
#ifdef TERN_STD_TLS
static bool tern_tls_has(int fd);
static ssize_t tern_tls_read(int fd, void *p, size_t n);
static ssize_t tern_tls_write(int fd, const void *p, size_t n);
static ssize_t tern_tls_writev(int fd, const struct iovec *iov, int cnt);
static void tern_tls_close(int fd);
#define TERN_IS_TLS(fd) TERN_UNLIKELY(tern_tls_has(fd))
#else
#define TERN_IS_TLS(fd) false
#endif
static inline ssize_t tern_sock_read(int fd, void *p, size_t n) {
#ifdef TERN_STD_TLS
    if (TERN_IS_TLS(fd)) return tern_tls_read(fd, p, n);
#endif
    return read(fd, p, n);
}
static inline ssize_t tern_sock_write(int fd, const void *p, size_t n) {
#ifdef TERN_STD_TLS
    if (TERN_IS_TLS(fd)) return tern_tls_write(fd, p, n);
#endif
    return write(fd, p, n);
}
static inline ssize_t tern_sock_writev(int fd, const struct iovec *iov, int cnt) {
#ifdef TERN_STD_TLS
    if (TERN_IS_TLS(fd)) return tern_tls_writev(fd, iov, cnt);
#endif
    return writev(fd, iov, cnt);
}

static void tern_net_nonblock(int fd) {
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
}
static void tern_net_tcp_opts(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

// listen on host:port (host "" or "0.0.0.0": every address); reuse_port lets several
// listeners share the port (the kernel spreads connections over them)
static int64_t tern_net_listen_ex(const Str_t *host, int64_t port, bool reuse_port, int line) {
    if (TERN_UNLIKELY(!__atomic_load_n(&tern_async_on, __ATOMIC_ACQUIRE))) tern_async_start();
    char *copy = NULL;
    const char *h = host && host->len ? tern_cstr_view(host, &copy) : NULL;
    struct addrinfo hints = { 0 }, *res = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    char ps[16];
    snprintf(ps, sizeof ps, "%lld", (long long)port);
    int rc = getaddrinfo(h, ps, &hints, &res);
    free(copy);
    if (rc != 0 || !res) {
        char m[200];
        snprintf(m, sizeof m, "net.listen: can't resolve address: %s", gai_strerror(rc));
        tern_panic(line, m);
    }
    // prefer IPv4 for the wildcard address (like most servers' defaults)
    struct addrinfo *ai = res;
    for (struct addrinfo *p = res; p; p = p->ai_next) if (p->ai_family == AF_INET) { ai = p; break; }
    int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
    if (reuse_port) setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
    if (bind(fd, ai->ai_addr, ai->ai_addrlen) != 0 || listen(fd, 4096) != 0) {
        int e = errno;
        close(fd);
        freeaddrinfo(res);
        char m[200];
        snprintf(m, sizeof m, "net.listen: port %lld: %s", (long long)port, strerror(e));
        tern_panic(line, m);
    }
    freeaddrinfo(res);
    tern_net_nonblock(fd);
    tern_fd_open(fd, 1);
    return fd;
}
static int64_t tern_net_listen(const Str_t *host, int64_t port, int line) { return tern_net_listen_ex(host, port, false, line); }
static int64_t tern_net_port(int64_t fd) {        // the port a listener is bound to (after listen(…, 0))
    struct sockaddr_storage ss;
    socklen_t n = sizeof ss;
    if (getsockname((int)fd, (struct sockaddr *)&ss, &n) != 0) return 0;
    if (ss.ss_family == AF_INET) return ntohs(((struct sockaddr_in *)&ss)->sin_port);
    return ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
}

static int64_t tern_net_accept(int64_t lfd, int line) {
    tern_fd *ls = tern_fdst((int)lfd);
    if (!tern_fd_enter(ls)) tern_panic(line, "net.accept: the listener was stopped");
    for (;;) {
        int fd = accept((int)lfd, NULL, NULL);
        if (fd >= 0) {
            tern_fd_exit((int)lfd, ls);
            tern_net_nonblock(fd);
            tern_net_tcp_opts(fd);
            tern_fd_open(fd, 2);
            return fd;
        }
        int e = errno;
        if (tern_fd_closing(ls)) { tern_fd_exit((int)lfd, ls); tern_panic(line, "net.accept: the listener was stopped"); }
        if (e == EAGAIN || e == EWOULDBLOCK) { tern_fd_wait((int)lfd, false, -1); continue; }
        if (e == EINTR || e == ECONNABORTED) continue;
        if (e == EMFILE || e == ENFILE) { tern_async_sleep(10); continue; }   // out of fds: back off
        tern_fd_exit((int)lfd, ls);
        char m[160];
        snprintf(m, sizeof m, "net.accept: %s", strerror(e));
        tern_panic(line, m);
    }
}

// ---- name resolution. getaddrinfo can take a long time (a DNS query), so from a task it
// runs on the blocking-thread pool (like task.blocking) and only the task waits. Answers are
// cached for TERN_DNS_TTL seconds (default 30), and the address that last accepted a
// connection goes first next time (so "localhost" doesn't try a refused ::1 every time).
#define TERN_DNS_MAX 8
typedef struct { struct sockaddr_storage a[TERN_DNS_MAX]; socklen_t len[TERN_DNS_MAX]; int n; } tern_addrs;
typedef struct tern_dns_ent { char host[256]; tern_addrs ad; int64_t expires; struct tern_dns_ent *next; } tern_dns_ent;
#define TERN_DNS_BUCKETS 64
static tern_dns_ent *tern_dns_tab[TERN_DNS_BUCKETS];
static int tern_dns_lock;
static int64_t tern_dns_ttl_ms = -1;
static uint32_t tern_dns_hash(const char *s) { uint32_t h = 2166136261u; while (*s) h = (h ^ (uint8_t)*s++) * 16777619u; return h % TERN_DNS_BUCKETS; }
typedef struct { char host[256]; tern_addrs ad; int rc; } tern_dns_job;
static void tern_dns_run(tern_fnv *f, void *out) {
    (void)out;
    tern_dns_job *j = (tern_dns_job *)(void *)f;
    struct addrinfo hints = { 0 }, *res = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    j->rc = getaddrinfo(j->host, NULL, &hints, &res);
    j->ad.n = 0;
    for (struct addrinfo *ai = res; ai && j->ad.n < TERN_DNS_MAX; ai = ai->ai_next) {
        if (ai->ai_family != AF_INET && ai->ai_family != AF_INET6) continue;
        memcpy(&j->ad.a[j->ad.n], ai->ai_addr, ai->ai_addrlen);
        j->ad.len[j->ad.n++] = ai->ai_addrlen;
    }
    if (res) freeaddrinfo(res);
    if (j->rc == 0 && j->ad.n == 0) j->rc = EAI_NONAME;
}
// false: net.error() says why
static bool tern_resolve(const char *host, tern_addrs *out) {
    out->n = 0;
    struct sockaddr_in *v4 = (struct sockaddr_in *)&out->a[0];
    struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&out->a[0];
    memset(&out->a[0], 0, sizeof out->a[0]);
    if (inet_pton(AF_INET, host, &v4->sin_addr) == 1) { v4->sin_family = AF_INET; out->len[0] = sizeof *v4; out->n = 1; return true; }
    if (inet_pton(AF_INET6, host, &v6->sin6_addr) == 1) { v6->sin6_family = AF_INET6; out->len[0] = sizeof *v6; out->n = 1; return true; }
    if (tern_dns_ttl_ms < 0) { const char *e = getenv("TERN_DNS_TTL"); tern_dns_ttl_ms = (e ? atoll(e) : 30) * 1000; }
    int64_t now = tern_mono_ns() / 1000000;
    uint32_t b = tern_dns_hash(host);
    tern_alock(&tern_dns_lock);
    for (tern_dns_ent *e = tern_dns_tab[b]; e; e = e->next)
        if (!strcmp(e->host, host) && e->expires > now) { *out = e->ad; tern_aunlock(&tern_dns_lock); return true; }
    tern_aunlock(&tern_dns_lock);
    tern_dns_job *j = (tern_dns_job *)calloc(1, sizeof *j);      // (not on the stack: see tern_blocking)
    if (!j) tern_oom();
    snprintf(j->host, sizeof j->host, "%s", host);
    tern_blocking((tern_fnv *)(void *)j, tern_dns_run, NULL, 0, 0);
    if (j->rc != 0) {
        snprintf(tern_net_err, sizeof tern_net_err, "can't resolve %s: %s", host, gai_strerror(j->rc));
        free(j);
        return false;
    }
    *out = j->ad;
    free(j);
    if (tern_dns_ttl_ms > 0) {
        tern_alock(&tern_dns_lock);
        tern_dns_ent *e = tern_dns_tab[b];
        while (e && strcmp(e->host, host)) e = e->next;
        if (!e) {
            e = (tern_dns_ent *)calloc(1, sizeof *e);
            if (!e) tern_oom();
            snprintf(e->host, sizeof e->host, "%s", host);
            e->next = tern_dns_tab[b];
            tern_dns_tab[b] = e;
        }
        e->ad = *out;
        e->expires = now + tern_dns_ttl_ms;
        tern_aunlock(&tern_dns_lock);
    }
    return true;
}
static void tern_dns_prefer(const char *host, const struct sockaddr_storage *sa) {   // it worked: try it first
    struct sockaddr_storage z = *sa, *ok = &z;         // (cached addresses have port 0)
    if (z.ss_family == AF_INET) ((struct sockaddr_in *)&z)->sin_port = 0; else ((struct sockaddr_in6 *)&z)->sin6_port = 0;
    uint32_t b = tern_dns_hash(host);
    tern_alock(&tern_dns_lock);
    for (tern_dns_ent *e = tern_dns_tab[b]; e; e = e->next) {
        if (strcmp(e->host, host)) continue;
        for (int i = 1; i < e->ad.n; i++)
            if (!memcmp(&e->ad.a[i], ok, e->ad.len[i])) {
                struct sockaddr_storage t = e->ad.a[i]; socklen_t tl = e->ad.len[i];
                memmove(&e->ad.a[1], &e->ad.a[0], sizeof t * (size_t)i);
                memmove(&e->ad.len[1], &e->ad.len[0], sizeof tl * (size_t)i);
                e->ad.a[0] = t; e->ad.len[0] = tl;
                break;
            }
        break;
    }
    tern_aunlock(&tern_dns_lock);
}

// connect: the socket, or -1 (net.error() says why). Gives up on an address after
// TERN_CONNECT_TIMEOUT seconds (default 30) and tries the next.
static int64_t tern_net_connect(const Str_t *host, int64_t port) {
    if (TERN_UNLIKELY(!__atomic_load_n(&tern_async_on, __ATOMIC_ACQUIRE))) tern_async_start();
    char h[256];
    if (host->len >= sizeof h) { snprintf(tern_net_err, sizeof tern_net_err, "can't resolve a %u-byte host name", host->len); return -1; }
    memcpy(h, host->data, host->len);
    h[host->len] = 0;
    tern_addrs *ad = (tern_addrs *)malloc(sizeof *ad);
    if (!ad) tern_oom();
    if (!tern_resolve(h, ad)) { free(ad); return -1; }
    static int64_t timeout_ms = -1;
    if (timeout_ms < 0) { const char *e = getenv("TERN_CONNECT_TIMEOUT"); timeout_ms = (e ? atoll(e) : 30) * 1000; }
    int fd = -1, err = 0;
    for (int i = 0; i < ad->n; i++) {
        struct sockaddr_storage *sa = &ad->a[i];
        if (sa->ss_family == AF_INET) ((struct sockaddr_in *)sa)->sin_port = htons((uint16_t)port);
        else ((struct sockaddr_in6 *)sa)->sin6_port = htons((uint16_t)port);
        fd = socket(sa->ss_family, SOCK_STREAM, 0);
        if (fd < 0) { err = errno; continue; }
        tern_fd_open(fd, 2);
        tern_net_nonblock(fd);
        if (connect(fd, (struct sockaddr *)sa, ad->len[i]) == 0) { if (i) tern_dns_prefer(h, sa); break; }
        if (errno == EINPROGRESS) {
            if (!tern_fd_wait(fd, true, timeout_ms)) {
                err = ETIMEDOUT;
            } else {
                socklen_t n = sizeof err;
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &n);
                if (err == 0) { if (i) tern_dns_prefer(h, sa); break; }
            }
        } else {
            err = errno;
        }
        tern_fd_open(fd, 0);
        close(fd);
        fd = -1;
    }
    free(ad);
    if (fd < 0) { tern_net_seterr("connect", err); return -1; }
    tern_net_tcp_opts(fd);
    tern_fd_open(fd, 2);
    return fd;
}

static inline void tern_net_check(int64_t fd, int line) {
    if (TERN_UNLIKELY(fd < 0)) tern_panic(line, "used a connection that isn't open (check c.ok() after net.connect)");
}
// one read(2) into p, waiting if nothing is there yet: bytes read, 0 at the end (or
// once the connection is closed by another task), -1 on error
static ssize_t tern_net_read_some(int fd, char *p, size_t n) {
    tern_fd *st = tern_fdst(fd);
    if (!tern_fd_enter(st)) return 0;
    ssize_t r;
    // a short read drained the socket: skip the read that would only say EAGAIN and wait
    // for the poller first (it's edge-triggered, and the ready flag covers data that came
    // in meanwhile). One syscall fewer per message than read-until-EAGAIN.
    if (st->drained && tern_cur()) {
        st->drained = 0;
        tern_fd_wait(fd, false, -1);
    }
    for (;;) {
        r = tern_sock_read(fd, p, n);
        // (TLS: a short read may leave records in the socket, so never skip the next read)
        if (r >= 0) { st->drained = r > 0 && (size_t)r < n && !TERN_IS_TLS(fd); break; }
        int e = errno;
        if (tern_fd_closing(st)) { r = 0; break; }
        if (e == EAGAIN || e == EWOULDBLOCK) { tern_fd_wait(fd, false, -1); continue; }
        if (e == EINTR) continue;
        tern_net_seterr("read", e);
        break;
    }
    tern_fd_exit(fd, st);
    return r;
}
// up to max bytes ("" at the end of the stream)
static Str_t *tern_net_read(int64_t fd, int64_t max, int line) {
    tern_net_check(fd, line);
    if (max <= 0) return TERN_EMPTY_STR;
    tern_fd *st = tern_fdst((int)fd);
    if (st->blen > st->boff) {                      // buffered by read_line
        int64_t n = st->blen - st->boff;
        if (n > max) n = max;
        Str_t *s = str_from(st->buf + st->boff, n);
        st->boff += (uint32_t)n;
        return s;
    }
    if (max > (int64_t)sizeof tern_net_rbuf) max = sizeof tern_net_rbuf;
    ssize_t r = tern_net_read_some((int)fd, tern_net_rbuf, (size_t)max);
    return r > 0 ? str_from(tern_net_rbuf, r) : TERN_EMPTY_STR;
}
// make room and read more into the connection's buffer: false at the end
static bool tern_net_fill(tern_fd *st, int fd) {
    if (st->boff > 0 && st->boff == st->blen) st->boff = st->blen = 0;
    if (st->bcap - st->blen < 4096) {
        if (st->boff > 0) {
            memmove(st->buf, st->buf + st->boff, st->blen - st->boff);
            st->blen -= st->boff; st->boff = 0;
        }
        if (st->bcap - st->blen < 4096) {
            uint32_t cap = st->bcap ? st->bcap * 2 : 8192;
            char *nb = (char *)realloc(st->buf, cap);
            if (!nb) tern_oom();
            st->buf = nb; st->bcap = cap;
        }
    }
    ssize_t r = tern_net_read_some(fd, st->buf + st->blen, st->bcap - st->blen);
    if (r <= 0) return false;
    st->blen += (uint32_t)r;
    return true;
}
// the next line, including its "\n" ("" at the end of the stream; the last line may lack "\n")
static Str_t *tern_net_read_line(int64_t fd, int line) {
    tern_net_check(fd, line);
    tern_fd *st = tern_fdst((int)fd);
    uint32_t scanned = st->boff;
    for (;;) {
        char *nl = (char *)memchr(st->buf + scanned, '\n', st->blen - scanned);
        if (nl) {
            int64_t n = nl + 1 - (st->buf + st->boff);
            Str_t *s = str_from(st->buf + st->boff, n);
            st->boff += (uint32_t)n;
            return s;
        }
        uint32_t off = st->boff;
        scanned = st->blen;
        if (!tern_net_fill(st, (int)fd)) {
            int64_t n = st->blen - st->boff;
            Str_t *s = n ? str_from(st->buf + st->boff, n) : TERN_EMPTY_STR;
            st->boff = st->blen;
            return s;
        }
        scanned -= off - st->boff;                 // the buffer may have moved down
    }
}
// exactly n bytes (a runtime error if the stream ends first)
static Str_t *tern_net_read_exact(int64_t fd, int64_t n, int line) {
    tern_net_check(fd, line);
    if (n <= 0) return TERN_EMPTY_STR;
    tern_fd *st = tern_fdst((int)fd);
    int64_t have = st->blen - st->boff;
    if (have >= n) {
        Str_t *s = str_from(st->buf + st->boff, n);
        st->boff += (uint32_t)n;
        return s;
    }
    Str_t *s = str_new(n);
    memcpy(s->data, st->buf + st->boff, (size_t)have);
    st->boff = st->blen = 0;
    int64_t got = have;
    while (got < n) {
        ssize_t r = tern_net_read_some((int)fd, s->data + got, (size_t)(n - got));
        if (r <= 0) {
            rl_s(s);
            tern_panic(line, "net.read_exact: the connection closed first");
        }
        got += r;
    }
    s->len = (uint32_t)n;
    return s;
}
// write all of data: false if the connection is gone (or closed by another task)
static bool tern_net_write_raw(int fd, const char *p, size_t n) {
    tern_fd *st = tern_fdst(fd);
    if (!tern_fd_enter(st)) { tern_net_seterr("write", EBADF); return false; }
    bool ok = true;
    while (n > 0) {
        ssize_t r = tern_sock_write(fd, p, n);
        if (r > 0) { p += r; n -= (size_t)r; continue; }
        int e = r < 0 ? errno : EPIPE;
        if (tern_fd_closing(st)) { tern_net_seterr("write", EBADF); ok = false; break; }
        if (r < 0 && (e == EAGAIN || e == EWOULDBLOCK)) { tern_fd_wait(fd, true, -1); continue; }
        if (r < 0 && e == EINTR) continue;
        tern_net_seterr("write", e);
        ok = false;
        break;
    }
    tern_fd_exit(fd, st);
    return ok;
}
static bool tern_net_write(int64_t fd, const Str_t *data, int line) {
    tern_net_check(fd, line);
    return tern_net_write_raw((int)fd, data->data, data->len);
}
static void tern_net_close(int64_t fd) {
    if (fd < 0) return;
    tern_fd_close((int)fd);             // (a TLS session is freed when the socket really closes)
}
static Str_t *tern_net_peer(int64_t fd) {
    struct sockaddr_storage ss;
    socklen_t n = sizeof ss;
    if (fd < 0 || getpeername((int)fd, (struct sockaddr *)&ss, &n) != 0) return TERN_EMPTY_STR;
    char host[64], out[80];
    int port;
    if (ss.ss_family == AF_INET) {
        inet_ntop(AF_INET, &((struct sockaddr_in *)&ss)->sin_addr, host, sizeof host);
        port = ntohs(((struct sockaddr_in *)&ss)->sin_port);
        snprintf(out, sizeof out, "%s:%d", host, port);
    } else {
        inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&ss)->sin6_addr, host, sizeof host);
        port = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
        snprintf(out, sizeof out, "[%s]:%d", host, port);
    }
    return str_from(out, (int64_t)strlen(out));
}
