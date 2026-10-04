// Tern runtime: TCP sockets for tasks (the net module).
// ---------------------------------------------------------------- net
// Sockets are non-blocking; an operation that would block parks the task on the poller
// (runtime/async.h) and retries when the socket is ready. Outside a task it waits with
// poll(). A socket is its file descriptor; net.Conn and net.Listener hold it. Each
// connection has a read buffer (for read_line / read_exact) kept with its poller state.
#include <sys/uio.h>                           // writev
TERN_TLS(char tern_net_err[160];)
#define TERN_NET_RBUF 65536
TERN_TLS(char *tern_net_rbuf;)          // plain reads land here, then become a str (malloc'd
                                               // per thread on first use: static TLS stays small)

static void *tern_db_task(void) { return tern_cur(); }      // (runtime/db.h: whose transaction)

// redis.error(): why the last redis call on this thread failed (library/redis sets it)
TERN_TLS(char tern_redis_err[300];)
static void tern_redis_set_error(const Str_t *s) {
    size_t n = s->len < sizeof tern_redis_err - 1 ? s->len : sizeof tern_redis_err - 1;
    memcpy(tern_redis_err, s->data, n);
    tern_redis_err[n] = 0;
}
static Str_t *tern_redis_error(void) { return str_from(tern_redis_err, (int64_t)strlen(tern_redis_err)); }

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
static bool tern_tls_drained(int fd);
static bool tern_tls_client(int64_t fd, const Str_t *host, bool verify, int64_t timeout_ms);
#define TERN_IS_TLS(fd) TERN_UNLIKELY(tern_tls_has(fd))
#else
#define TERN_IS_TLS(fd) false
#endif
// after a read of r bytes into room for n: is the socket drained? (a short plain read says
// so; over TLS, tern_tls_read knows)
static inline bool tern_sock_drained(int fd, ssize_t r, size_t n) {
    bool d;
#ifdef TERN_STD_TLS
    if (TERN_IS_TLS(fd)) d = r > 0 && tern_tls_drained(fd);
    else
#endif
    d = r > 0 && (size_t)r < n;
    // (once the poller has seen the peer's end, its edge may already be spent: a skipped
    // read would wait for an event that never comes, so never skip it then)
    return d && !__atomic_load_n(&tern_fdst(fd)->hup, __ATOMIC_SEQ_CST);
}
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
// a connection accepted non-blocking and close-on-exec: on Linux one call (accept4), not four
static int tern_accept_nb(int lfd) {
#ifdef __linux__
    return accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
    int fd = accept(lfd, NULL, NULL);
    if (fd >= 0) tern_net_nonblock(fd);
    return fd;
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
        int fd = tern_accept_nb((int)lfd);
        if (fd >= 0) {
            tern_fd_exit((int)lfd, ls);
            tern_net_tcp_opts(fd);
            tern_fd_open(fd, 2);
            tern_tcb *me = tern_cur();
            if (me) { tern_w->acc_t = me; tern_w->acc_fd = fd; }   // (its task's placement: tern_spawn_task)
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
// TERN_CONNECT_TIMEOUT seconds (default 30) and tries the next. With a deadline (monotonic
// ms, 0 = none) the whole attempt ends by then, and each address gets an equal share of what
// is left, at least 2 s (as Go's dialer does), so a host with several dead addresses can't
// hold a request far past its timeout.
static int64_t tern_net_connect_until(const Str_t *host, int64_t port, int64_t deadline);
static int64_t tern_net_connect(const Str_t *host, int64_t port) { return tern_net_connect_until(host, port, 0); }
static int64_t tern_net_connect_until(const Str_t *host, int64_t port, int64_t deadline) {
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
            int64_t wait_ms = timeout_ms;
            if (deadline > 0) {
                struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
                int64_t left = deadline - ((int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
                int64_t share = left / (ad->n - i);
                if (share < 2000) share = left < 2000 ? left : 2000;
                if (share < wait_ms) wait_ms = share;
                if (wait_ms < 1) wait_ms = 1;
            }
            if (!tern_fd_wait(fd, true, wait_ms)) {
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
    if (st->drained && !__atomic_load_n(&st->hup, __ATOMIC_SEQ_CST) && tern_cur()) {
        st->drained = 0;
        tern_fd_wait(fd, false, -1);
    }
    for (;;) {
        r = tern_sock_read(fd, p, n);
        // (TLS: a short read may leave records in the socket, so never skip the next read)
        if (r >= 0) { st->drained = tern_sock_drained(fd, r, n); break; }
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
    if (max > TERN_NET_RBUF) max = TERN_NET_RBUF;
    if (TERN_UNLIKELY(!tern_net_rbuf) && !(tern_net_rbuf = (char *)malloc(TERN_NET_RBUF))) tern_oom();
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

// ---------------------------------------------------------------- redis connections
// A Redis connection shared by many tasks, pipelined automatically (library/redis). There
// are no helper tasks: a caller appends its commands to the connection's output buffer; if
// no one is flushing, it yields once (so the other ready tasks add theirs) and writes the lot.
// Replies come back in order, and whichever caller holds the reader role reads the socket,
// completes the calls at the head of the queue, and wakes their tasks; when its own reply is
// in, it hands the role to the next waiting call. About one task switch per call.
typedef struct tern_rcall {
    struct tern_rcall *next;
    int n, got;                   // replies wanted / completed
    Str_t *raw;                   // their bytes, as received
    int state;                    // 0 waiting, 1 done, 2 failed, 3 your turn to read
    tern_waiter *wt;              // set while its task is parked
} tern_rcall;
typedef struct {
    int fd;
    int lock;
    char *ob; uint32_t olen, ocap;
    bool flushing, reading, broken;
    int worker;                   // the worker its calls come from (-1: several; -2: none yet)
    tern_rcall *head, *tail;
    char *in; uint32_t ilen, ioff, icap;
    char err[160];
} tern_rmux;
#define TERN_RMUX_MAX 4096
static tern_rmux *tern_rmuxes[TERN_RMUX_MAX];
static int tern_rmuxes_lock;

// the length of one complete RESP reply at p (0: not all here yet, -1: not RESP)
static int64_t tern_resp_len(const char *p, size_t n, int depth) {
    if (n < 3 || depth > 32) return n < 3 ? 0 : -1;
    const char *nl = (const char *)memchr(p, '\n', n);
    if (!nl) return 0;
    size_t line = (size_t)(nl + 1 - p);
    long long v = strtoll(p + 1, NULL, 10);
    switch (p[0]) {
    case '+': case '-': case ':': case '_': case ',': case '#': case '(': return (int64_t)line;
    case '$': case '!': case '=':
        if (v < 0) return (int64_t)line;
        return n < line + (size_t)v + 2 ? 0 : (int64_t)(line + (size_t)v + 2);
    case '*': case '~': case '>': case '%': {
        if (v < 0) return (int64_t)line;
        if (p[0] == '%') v *= 2;
        size_t off = line;
        for (long long i = 0; i < v; i++) {
            int64_t r = tern_resp_len(p + off, n - off, depth + 1);
            if (r <= 0) return r;
            off += (size_t)r;
        }
        return (int64_t)off;
    }
    default: return -1;
    }
}
static int64_t tern_rmux_new(int64_t fd) {
    if (fd < 0) return -1;
    tern_rmux *m = (tern_rmux *)calloc(1, sizeof *m);
    if (!m) tern_oom();
    m->fd = (int)fd;
    m->worker = -2;                               // (no call yet)
    int64_t id = -1;
    tern_alock(&tern_rmuxes_lock);
    for (int i = 0; i < TERN_RMUX_MAX; i++) if (!tern_rmuxes[i]) { tern_rmuxes[i] = m; id = i; break; }
    tern_aunlock(&tern_rmuxes_lock);
    if (id < 0) { free(m); tern_net_close(fd); }
    return id;
}
static tern_rmux *tern_rmux_get(int64_t id) { return id >= 0 && id < TERN_RMUX_MAX ? tern_rmuxes[id] : NULL; }
// under m->lock: the connection is gone; every waiting call fails
static void tern_rmux_fail_locked(tern_rmux *m, const char *why) {
    if (!m->broken) snprintf(m->err, sizeof m->err, "%s", why);
    m->broken = true;
    m->reading = m->flushing = false;
    m->olen = 0;
    for (tern_rcall *c = m->head; c; c = c->next) {
        c->state = 2;
        if (c->wt && tern_claim(c->wt)) tern_wake(c->wt);
        c->wt = NULL;
    }
    m->head = m->tail = NULL;
}
static bool tern_rmux_broken(int64_t id) { tern_rmux *m = tern_rmux_get(id); return !m || m->broken; }
// a new socket for a broken connection (false: it wasn't broken, or someone else fixed it)
static bool tern_rmux_reset(int64_t id, int64_t fd) {
    tern_rmux *m = tern_rmux_get(id);
    if (!m || fd < 0) return false;
    tern_alock(&m->lock);
    if (!m->broken || m->head) { tern_aunlock(&m->lock); tern_net_close(fd); return false; }
    int old = m->fd;
    m->fd = (int)fd;
    if (m->worker == -1) tern_fdst((int)fd)->shared = 1;
    m->ilen = m->ioff = 0;
    m->broken = false;
    m->err[0] = 0;
    tern_aunlock(&m->lock);
    tern_net_close(old);
    return true;
}
static void tern_rmux_close(int64_t id) {
    tern_rmux *m = tern_rmux_get(id);
    if (!m) return;
    tern_alock(&m->lock);
    tern_rmux_fail_locked(m, "redis: the client is closed");
    int fd = m->fd;
    m->fd = -1;
    tern_aunlock(&m->lock);
    if (fd >= 0) tern_net_close(fd);
}
// write out what the callers have queued, until the buffer stays empty
static void tern_rmux_flush(tern_rmux *m) {
    if (tern_cur()) tern_yield();               // let the other ready tasks queue their commands
    char *spare = NULL;
    uint32_t spare_cap = 0;
    for (;;) {
        tern_alock(&m->lock);
        if (!m->olen || m->broken) { m->flushing = false; tern_aunlock(&m->lock); break; }
        char *buf = m->ob;
        uint32_t len = m->olen;
        m->ob = spare; m->ocap = spare_cap; m->olen = 0;       // new commands go to the other buffer
        int fd = m->fd;
        tern_aunlock(&m->lock);
        bool ok = tern_net_write_raw(fd, buf, len);
        spare = buf; spare_cap = len > 0 ? len : 0;
        if (!ok) {
            tern_alock(&m->lock);
            tern_rmux_fail_locked(m, "redis: connection lost");
            tern_aunlock(&m->lock);
            break;
        }
    }
    free(spare);
}
// the reader role: read replies until mine is complete (or the connection fails)
static void tern_rmux_read(tern_rmux *m, tern_rcall *mine) {
    for (;;) {
        tern_alock(&m->lock);
        while (m->head && m->ilen > m->ioff) {
            int64_t len = tern_resp_len(m->in + m->ioff, m->ilen - m->ioff, 0);
            if (len < 0) { tern_rmux_fail_locked(m, "redis: protocol error"); break; }
            if (len == 0) break;
            tern_rcall *c = m->head;
            str_append_raw(&c->raw, m->in + m->ioff, len);
            m->ioff += (uint32_t)len;
            if (++c->got < c->n) continue;
            m->head = c->next;
            if (!m->head) m->tail = NULL;
            c->state = 1;
            if (c != mine && c->wt && tern_claim(c->wt)) tern_wake(c->wt);
            if (c != mine) c->wt = NULL;
        }
        if (mine->state != 0) {                 // mine is in (or everything failed): pass the role on
            if (!m->broken && m->head) {
                tern_rcall *nx = m->head;
                nx->state = 3;
                if (nx->wt && tern_claim(nx->wt)) tern_wake(nx->wt);
                nx->wt = NULL;
            } else {
                m->reading = false;
            }
            tern_aunlock(&m->lock);
            return;
        }
        int fd = m->fd;
        tern_aunlock(&m->lock);
        if (m->ioff > 0) {                       // (only the reader touches in / ilen / ioff)
            memmove(m->in, m->in + m->ioff, m->ilen - m->ioff);
            m->ilen -= m->ioff; m->ioff = 0;
        }
        if (m->icap - m->ilen < 16384) {
            m->icap = m->icap ? m->icap * 2 : 65536;
            m->in = (char *)realloc(m->in, m->icap);
            if (!m->in) tern_oom();
        }
        ssize_t r = tern_net_read_some(fd, m->in + m->ilen, m->icap - m->ilen);
        if (r <= 0) {
            tern_alock(&m->lock);
            tern_rmux_fail_locked(m, "redis: connection lost");
            m->reading = false;
            tern_aunlock(&m->lock);
            return;
        }
        m->ilen += (uint32_t)r;
    }
}
// send payload (n commands) and wait for their n replies: the raw reply bytes, or NULL
// (redis.error() says why; it's set here, after the last wait)
static Str_t *tern_rmux_call(int64_t id, const Str_t *payload, int64_t n) {
    tern_rmux *m = tern_rmux_get(id);
    if (!m) { snprintf(tern_redis_err, sizeof tern_redis_err, "redis: not connected"); return NULL; }
    tern_rcall *c = (tern_rcall *)calloc(1, sizeof *c);
    if (!c) tern_oom();
    c->n = (int)n;
    c->raw = TERN_EMPTY_STR;
    tern_alock(&m->lock);
    if (m->broken) {
        snprintf(tern_redis_err, sizeof tern_redis_err, "%s", m->err[0] ? m->err : "redis: connection lost");
        tern_aunlock(&m->lock);
        free(c);
        return NULL;
    }
    if (m->ocap - m->olen < payload->len) {
        uint32_t cap = m->ocap ? m->ocap : 4096;
        while (cap - m->olen < payload->len) cap *= 2;
        m->ob = (char *)realloc(m->ob, cap);
        if (!m->ob) tern_oom();
        m->ocap = cap;
    }
    memcpy(m->ob + m->olen, payload->data, payload->len);
    m->olen += payload->len;
    // Callers on one worker (library/redis gives each worker its own connection): the socket
    // moves to that worker's poller when its first reader waits. Once callers come from
    // several workers, it stays where it is (see tern_poll_register).
    int wk = tern_w ? tern_w->id : -1;
    if (TERN_UNLIKELY(m->worker != wk) && m->worker != -1) {
        if (m->worker != -2 || wk < 0) { m->worker = -1; __atomic_store_n(&tern_fdst(m->fd)->shared, 1, __ATOMIC_RELAXED); }
        else m->worker = wk;
    }
    if (m->tail) m->tail->next = c; else m->head = c;
    m->tail = c;
    bool flush = !m->flushing, read = !m->reading;
    if (flush) m->flushing = true;
    if (read) m->reading = true;
    tern_aunlock(&m->lock);
    if (flush) tern_rmux_flush(m);
    if (read) tern_rmux_read(m, c);
    tern_tcb *me = tern_cur();
    for (;;) {
        tern_alock(&m->lock);
        if (c->state == 1 || c->state == 2) { tern_aunlock(&m->lock); break; }
        if (c->state == 3) {                     // handed the reader role
            c->state = 0;
            tern_aunlock(&m->lock);
            tern_rmux_read(m, c);
            continue;
        }
        tern_waiter local;
        tern_twait tw;
        c->wt = tern_waiter_begin(me, &local, &tw);
        tern_waiter *wt = c->wt;
        tern_aunlock(&m->lock);
        tern_waiter_wait(me, wt, &tw, -1);
        tern_alock(&m->lock);                    // (a waker finishes with wt under the lock)
        c->wt = NULL;
        tern_aunlock(&m->lock);
        tern_waiter_end(me, wt);
    }
    Str_t *raw = NULL;
    if (c->state == 1) { raw = c->raw; tern_redis_err[0] = 0; }
    else { rl_s(c->raw); snprintf(tern_redis_err, sizeof tern_redis_err, "%s", m->err[0] ? m->err : "redis: connection lost"); }
    free(c);
    return raw;
}
static Str_t *tern_rmux_calln(int64_t id, const Str_t *payload, int64_t n) {
    Str_t *r = tern_rmux_call(id, payload, n);
    return r ? r : TERN_EMPTY_STR;
}
// one command whose reply isn't an array, as a redis.Reply (arrays: kind "raw", the bytes in text)
typedef struct { Str_t *kind, *text; int64_t num; } tern_rrep;
static Str_t *tern_rk_str, *tern_rk_int, *tern_rk_nil, *tern_rk_err, *tern_rk_raw;
static tern_rrep tern_rmux_call1(int64_t id, const Str_t *payload) {
    if (!tern_rk_raw) {
        tern_rk_str = str_literal("str", 3); tern_rk_int = str_literal("int", 3); tern_rk_nil = str_literal("nil", 3);
        tern_rk_err = str_literal("error", 5); tern_rk_raw = str_literal("raw", 3);
    }
    tern_rrep r = { tern_rk_err, TERN_EMPTY_STR, 0 };
    Str_t *raw = tern_rmux_call(id, payload, 1);
    if (!raw) { r.text = str_from(tern_redis_err, (int64_t)strlen(tern_redis_err)); return r; }
    const char *p = raw->data, *e = (const char *)memchr(p, '\r', raw->len);
    int64_t ln = e ? e - p - 1 : 0;
    switch (raw->len ? p[0] : 0) {
    case '+': r.kind = tern_rk_str; r.text = str_from(p + 1, ln); break;
    case '-': r.kind = tern_rk_err; r.text = str_from(p + 1, ln); snprintf(tern_redis_err, sizeof tern_redis_err, "%.*s", (int)ln, p + 1); break;
    case ':': r.kind = tern_rk_int; r.num = strtoll(p + 1, NULL, 10); break;
    case '$': {
        long long len = strtoll(p + 1, NULL, 10);
        if (len < 0) r.kind = tern_rk_nil;
        else { r.kind = tern_rk_str; r.text = str_from(e + 2, len); }
        break;
    }
    default: r.kind = tern_rk_raw; rt_s(raw); r.text = raw; break;
    }
    rl_s(raw);
    return r;
}
// where the next "\r\n" starts in s from pos (-1: none); library/redis parses arrays with it
static int64_t tern_redis_crlf(const Str_t *s, int64_t pos) {
    if (pos < 0 || pos >= (int64_t)s->len) return -1;
    const char *f = (const char *)memmem(s->data + pos, s->len - pos, "\r\n", 2);
    return f ? f - s->data : -1;
}

// rediss://: TLS on the connected socket (programs that import tls)
static bool tern_redis_tls(int64_t fd, const Str_t *host) {
#ifdef TERN_STD_TLS
    return tern_tls_client(fd, host, true, 30000);
#else
    (void)fd; (void)host;
    snprintf(tern_net_err, sizeof tern_net_err, "rediss:// needs `import tls` (TLS is linked only into programs that import it)");
    return false;
#endif
}
// net.starttls: TLS on a connected socket (PostgreSQL's SSLRequest, SMTP's STARTTLS), in
// programs that import tls; without it, false and net.error() says so
static bool tern_net_starttls(int64_t fd, const Str_t *host, bool verify) {
#ifdef TERN_STD_TLS
    return tern_tls_client(fd, host, verify, 30000);
#else
    (void)fd; (void)host; (void)verify;
    snprintf(tern_net_err, sizeof tern_net_err, "TLS needs `import tls` in the program (it is linked only into programs that import it)");
    return false;
#endif
}
// net.pending: would a read return at once (data, or the end, waiting)? A look, no wait
static bool tern_net_pending(int64_t fd) {
    if (fd < 0) return false;
    tern_fd *st = tern_fdst((int)fd);
    if (st->blen > st->boff) return true;
    struct pollfd pf = { (int)fd, POLLIN, 0 };
    return poll(&pf, 1, 0) != 0;
}
// net.refill(c, &buf, from, max): a buffered reader's step. buf[..from] is dropped (moved
// down in place), then up to max bytes are read onto buf's end, without a string of their
// own. -> the bytes read (0: the end, or an error; see net.error()). Only the task waits.
static int64_t tern_net_refill(int64_t fd, Str_t **p, int64_t from, int64_t max, int line) {
    tern_net_check(fd, line);
    Str_t *s = *p;
    if (from > (int64_t)s->len) from = s->len;
    if (from > 0) {
        if (s != TERN_EMPTY_STR && tern_is_unique(&s->rc)) {
            memmove(s->data, s->data + from, s->len - from);
            s->len -= (uint32_t)from;
        } else {
            Str_t *t = str_from(s->data + from, s->len - from);
            rl_s(s);
            *p = s = t;
        }
    }
    if (max <= 0) return 0;
    tern_fd *st = tern_fdst((int)fd);
    if (st->blen > st->boff) {                         // buffered by read_line
        int64_t n = st->blen - st->boff;
        if (n > max) n = max;
        str_append_raw(p, st->buf + st->boff, n);
        st->boff += (uint32_t)n;
        return n;
    }
    s = str_reserve(p, max);
    ssize_t r = tern_net_read_some((int)fd, s->data + s->len, (size_t)max);
    if (r <= 0) return 0;
    s->len += (uint32_t)r;
    return r;
}
