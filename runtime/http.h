// Tern runtime: the HTTP/1.1 server behind http.serve.
// ---------------------------------------------------------------- HTTP server
// serve(port, handler): an event loop on every core (kqueue / epoll), non-blocking
// sockets, HTTP/1.1 keep-alive and pipelining. Each server thread runs on a Tern
// stack, so handlers allocate from that thread's heap. The compiler generates the
// glue that turns a parsed request into a Tern `Request` and writes the `Response`.
typedef struct { const char *p; uint32_t n; } tern_slice;
#define TERN_MAX_HEADERS 64
typedef struct {
    tern_slice method, path, query, body;
    tern_slice head;                          // the header lines, "Name: value\r\n" each
    int nh;
    tern_slice hname[TERN_MAX_HEADERS], hval[TERN_MAX_HEADERS];
    bool close;
} tern_http_req;
typedef struct tern_conn {
    int fd;
    char *in; size_t in_len, in_cap;
    char *out; size_t out_len, out_cap, out_off;
    bool closing, want_write;
    int64_t active_ms, partial_since_ms;      // for idle / slow-client timeouts
    struct tern_conn *prev, *next;            // the owning thread's connections
#ifdef _WIN32
    int asked;                                // questions the port hasn't answered yet (bit 0 read, 1 write)
    bool gone;                                // closed: freed with the last answer
#endif
} tern_conn;
// limits (override with TERN_HTTP_IDLE_SEC, TERN_HTTP_HEADER_SEC, TERN_HTTP_MAX_BODY_MB)
static int64_t tern_idle_ms = 60000, tern_header_ms = 10000;
static size_t tern_max_body = (size_t)16 << 20;
static int64_t tern_mono_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
typedef void (*tern_glue_fn)(tern_http_req *r, tern_conn *c);
static tern_glue_fn tern_glue;
static int tern_listen_fd;

static void tern_out(tern_conn *c, const char *p, size_t n) {
    if (c->out_len + n > c->out_cap) {
        size_t cap = c->out_cap ? c->out_cap * 2 : 4096;
        while (cap < c->out_len + n) cap *= 2;
        c->out = (char *)realloc(c->out, cap);
        if (!c->out) tern_oom();
        c->out_cap = cap;
    }
    memcpy(c->out + c->out_len, p, n);
    c->out_len += n;
}
static const char *tern_reason(int64_t s) {
    switch (s) {
    case 200: return "OK"; case 201: return "Created"; case 204: return "No Content";
    case 301: return "Moved Permanently"; case 302: return "Found"; case 304: return "Not Modified";
    case 400: return "Bad Request"; case 401: return "Unauthorized"; case 403: return "Forbidden";
    case 404: return "Not Found"; case 405: return "Method Not Allowed"; case 409: return "Conflict";
    case 422: return "Unprocessable Entity"; case 500: return "Internal Server Error";
    default: return "Status";
    }
}
static void tern_http_begin(tern_conn *c, int64_t status) {
    char b[64];
    memcpy(b, "HTTP/1.1 ", 9);
    int n = 9 + tern_itoa(b + 9, status);
    b[n++] = ' ';
    const char *why = tern_reason(status);
    size_t wl = strlen(why);
    memcpy(b + n, why, wl); n += (int)wl;
    b[n++] = '\r'; b[n++] = '\n';
    tern_out(c, b, (size_t)n);
}
static void tern_http_header(tern_conn *c, const char *k, size_t kn, const char *v, size_t vn) {
    tern_out(c, k, kn); tern_out(c, ": ", 2); tern_out(c, v, vn); tern_out(c, "\r\n", 2);
}
static void tern_http_end(tern_conn *c, const Str_t *body, bool close) {
    char b[80];
    memcpy(b, "Content-Length: ", 16);
    int n = 16 + tern_itoa(b + 16, body->len);
    const char *tail = close ? "\r\nConnection: close\r\n\r\n" : "\r\n\r\n";
    size_t tl = strlen(tail);
    memcpy(b + n, tail, tl); n += (int)tl;
    tern_out(c, b, (size_t)n);
    tern_out(c, body->data, body->len);
}

static inline bool tern_ieq(tern_slice s, const char *lit) {
    size_t n = strlen(lit);
    if (s.n != n) return false;
    for (size_t i = 0; i < n; i++) if ((s.p[i] | 32) != lit[i]) return false;
    return true;
}
// 1: a full request is in buf (sets *used); 0: need more bytes; -1: malformed; -2: too large
static int tern_http_parse(const char *buf, size_t len, tern_http_req *r, size_t *used) {
    const char *end = (const char *)memmem(buf, len, "\r\n\r\n", 4);
    if (!end) return len > 65536 ? -1 : 0;
    const char *p = buf, *eol = (const char *)memchr(p, '\r', (size_t)(end - p));
    if (!eol) eol = end;
    const char *sp1 = (const char *)memchr(p, ' ', (size_t)(eol - p));
    if (!sp1) return -1;
    const char *sp2 = (const char *)memchr(sp1 + 1, ' ', (size_t)(eol - sp1 - 1));
    if (!sp2) return -1;
    r->method = (tern_slice){ p, (uint32_t)(sp1 - p) };
    const char *target = sp1 + 1, *q = (const char *)memchr(target, '?', (size_t)(sp2 - target));
    r->path = (tern_slice){ target, (uint32_t)((q ? q : sp2) - target) };
    r->query = q ? (tern_slice){ q + 1, (uint32_t)(sp2 - q - 1) } : (tern_slice){ "", 0 };
    bool http10 = (size_t)(eol - sp2 - 1) >= 8 && memcmp(sp2 + 1, "HTTP/1.0", 8) == 0;
    r->close = http10;
    r->head = eol + 2 <= end + 2 ? (tern_slice){ eol + 2, (uint32_t)(end + 2 - (eol + 2)) } : (tern_slice){ "", 0 };
    r->nh = 0;
    size_t clen = 0;
    p = eol + 2;
    while (p < end) {
        const char *e = (const char *)memmem(p, (size_t)(end + 2 - p), "\r\n", 2);
        if (!e) e = end;
        const char *colon = (const char *)memchr(p, ':', (size_t)(e - p));
        if (colon && r->nh < TERN_MAX_HEADERS) {
            const char *v = colon + 1;
            while (v < e && (*v == ' ' || *v == '\t')) v++;
            tern_slice name = { p, (uint32_t)(colon - p) }, val = { v, (uint32_t)(e - v) };
            r->hname[r->nh] = name; r->hval[r->nh] = val; r->nh++;
            if (tern_ieq(name, "content-length")) clen = (size_t)strtoull(v, NULL, 10);
            else if (tern_ieq(name, "connection")) {
                if (tern_ieq(val, "close")) r->close = true;
                else if (tern_ieq(val, "keep-alive")) r->close = false;
            }
        }
        p = e + 2;
    }
    size_t head = (size_t)(end - buf) + 4;
    if (clen > tern_max_body) return -2;
    if (len < head + clen) return 0;
    r->body = (tern_slice){ buf + head, (uint32_t)clen };
    *used = head + clen;
    return 1;
}

#ifdef _WIN32
static void tern_conn_free(tern_conn *c) {
    if (!c->gone) { close(c->fd); free(c->in); free(c->out); c->gone = true; }
    if (!c->asked) free(c);
}
static void tern_conn_ask(tern_wport *q, tern_conn *c, int dirs) {     // (only once its last question is answered)
    c->asked = tern_wport_arm(q, c->fd, dirs, c) != NULL;
}
#else
static void tern_conn_free(tern_conn *c) { close(c->fd); free(c->in); free(c->out); free(c); }
#endif

// write what we can; true when everything was sent
static bool tern_conn_flush(tern_conn *c) {
    while (c->out_off < c->out_len) {
        ssize_t n = write(c->fd, c->out + c->out_off, c->out_len - c->out_off);
        if (n > 0) { c->out_off += (size_t)n; continue; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return false;
        c->closing = true;
        return true;
    }
    c->out_len = c->out_off = 0;
    return true;
}

// read everything available, answer every complete request; false = close the connection
static bool tern_conn_read(tern_conn *c) {
    for (;;) {
        if (c->in_cap - c->in_len < 4096) {
            c->in_cap = c->in_cap ? c->in_cap * 2 : 8192;
            c->in = (char *)realloc(c->in, c->in_cap);
            if (!c->in) tern_oom();
        }
        size_t space = c->in_cap - c->in_len;
        ssize_t n = read(c->fd, c->in + c->in_len, space);
        // a short read means the socket is drained: skip the extra read() that would
        // just return EAGAIN (the edge-triggered event fires again when data arrives)
        if (n > 0) { c->in_len += (size_t)n; if ((size_t)n < space) break; continue; }
        if (n == 0) return false;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        if (errno == EINTR) continue;
        return false;
    }
    size_t off = 0;
    while (!c->closing) {
        tern_http_req r;
        size_t used;
        int st = tern_http_parse(c->in + off, c->in_len - off, &r, &used);
        if (st == 0) break;
        if (st < 0) {
            const char *bad = st == -2
                ? "HTTP/1.1 413 Payload Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                : "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            tern_out(c, bad, strlen(bad));
            c->closing = true;
            break;
        }
        tern_glue(&r, c);
        if (r.close) c->closing = true;
        off += used;
    }
    if (off) { memmove(c->in, c->in + off, c->in_len - off); c->in_len -= off; }
    int64_t now = tern_mono_ms();
    c->active_ms = now;
    if (c->in_len == 0) c->partial_since_ms = 0;
    else if (!c->partial_since_ms) c->partial_since_ms = now;
    return true;
}

static void *tern_http_loop(void *arg) {
    (void)arg;
    tern_conn *conns = NULL;                  // this thread's open connections
    int64_t last_sweep = tern_mono_ms();
#ifdef __APPLE__
    int q = kqueue();
    struct kevent ev;
    EV_SET(&ev, tern_listen_fd, EVFILT_READ, EV_ADD, 0, 0, NULL);
    kevent(q, &ev, 1, NULL, 0, NULL);
    struct kevent evs[256];
#elif defined(_WIN32)
    tern_wport *q = (tern_wport *)malloc(sizeof *q);     // (its answers are asked for one at a time: win.h)
    if (!q) tern_oom();
    tern_wport_init(q);
    tern_wport_arm(q, tern_listen_fd, 1, NULL);
    OVERLAPPED_ENTRY evs[256];
#else
    int q = epoll_create1(0);
    struct epoll_event ev = { .events = EPOLLIN | EPOLLEXCLUSIVE, .data.ptr = NULL };
    epoll_ctl(q, EPOLL_CTL_ADD, tern_listen_fd, &ev);
    struct epoll_event evs[256];
#endif
    for (;;) {
#ifdef __APPLE__
        struct timespec tick = { 1, 0 };
        int n = kevent(q, NULL, 0, evs, 256, &tick);
#elif defined(_WIN32)
        int n = tern_wport_wait(q, evs, 256, 1000000000);
#else
        int n = epoll_wait(q, evs, 256, 1000);
#endif
        int64_t now = tern_mono_ms();
        if (now - last_sweep >= 1000) {        // close idle keep-alive and stalled connections
            last_sweep = now;
            for (tern_conn *c = conns, *next; c; c = next) {
                next = c->next;
                bool idle = c->in_len == 0 && c->out_len == 0 && now - c->active_ms > tern_idle_ms;
                bool stalled = c->partial_since_ms && now - c->partial_since_ms > tern_header_ms;
                if (idle || stalled) {
                    if (c->prev) c->prev->next = c->next; else conns = c->next;
                    if (c->next) c->next->prev = c->prev;
                    tern_conn_free(c);
                }
            }
        }
        for (int i = 0; i < n; i++) {
#ifdef __APPLE__
            tern_conn *c = (tern_conn *)evs[i].udata;
            bool writable = evs[i].filter == EVFILT_WRITE;
#elif defined(_WIN32)
            tern_afd_op *op = (tern_afd_op *)(void *)evs[i].lpOverlapped;
            tern_conn *c = (tern_conn *)op->key;
            bool writable = false;                                         // (whichever it was: read, then write)
            free(op);
            if (c) {
                c->asked = 0;
                if (c->gone) { tern_conn_free(c); continue; }
            } else tern_wport_arm(q, tern_listen_fd, 1, NULL);     // (asked before accepting: none is missed)
#else
            tern_conn *c = (tern_conn *)evs[i].data.ptr;
            bool writable = (evs[i].events & EPOLLOUT) != 0;
#endif
            if (!c) {                         // the listening socket: accept everything waiting
                for (;;) {
                    int fd = accept(tern_listen_fd, NULL, NULL);
                    if (fd < 0) break;
                    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
                    int one = 1;
                    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef __APPLE__
                    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
                    tern_conn *nc = (tern_conn *)calloc(1, sizeof *nc);
                    nc->fd = fd;
                    nc->active_ms = now;
                    nc->next = conns;
                    if (conns) conns->prev = nc;
                    conns = nc;
#ifdef __APPLE__
                    EV_SET(&ev, fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, nc);
                    kevent(q, &ev, 1, NULL, 0, NULL);
#elif defined(_WIN32)
                    tern_conn_ask(q, nc, 1);
#else
                    struct epoll_event ce = { .events = EPOLLIN | EPOLLET, .data.ptr = nc };
                    epoll_ctl(q, EPOLL_CTL_ADD, fd, &ce);
#endif
                }
                continue;
            }
            bool alive = writable ? true : tern_conn_read(c);
            bool done = tern_conn_flush(c);
            if (!alive || (c->closing && done)) {
                if (c->prev) c->prev->next = c->next; else conns = c->next;
                if (c->next) c->next->prev = c->prev;
                tern_conn_free(c);
                continue;
            }
#ifdef _WIN32
            tern_conn_ask(q, c, done ? 1 : 3);
            continue;
#endif
            if (!done && !c->want_write) {        // socket buffer full: wait until writable
                c->want_write = true;
#ifdef __APPLE__
                EV_SET(&ev, c->fd, EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, c);
                kevent(q, &ev, 1, NULL, 0, NULL);
#elif !defined(_WIN32)
                struct epoll_event ce = { .events = EPOLLIN | EPOLLOUT | EPOLLET, .data.ptr = c };
                epoll_ctl(q, EPOLL_CTL_MOD, c->fd, &ce);
#endif
            }
        }
    }
    return NULL;
}

static void tern_serve(int64_t port, tern_glue_fn glue) {
    signal(SIGPIPE, SIG_IGN);
    tern_glue = glue;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) { perror("tern: bind"); exit(1); }
    if (listen(fd, 4096) < 0) { perror("tern: listen"); exit(1); }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    tern_listen_fd = fd;
    const char *s = getenv("TERN_HTTP_THREADS");
    int n = s ? atoi(s) : tern_nworkers;
    if (getenv("TERN_HTTP_IDLE_SEC")) tern_idle_ms = atoll(getenv("TERN_HTTP_IDLE_SEC")) * 1000;
    if (getenv("TERN_HTTP_HEADER_SEC")) tern_header_ms = atoll(getenv("TERN_HTTP_HEADER_SEC")) * 1000;
    if (getenv("TERN_HTTP_MAX_BODY_MB")) tern_max_body = (size_t)atoll(getenv("TERN_HTTP_MAX_BODY_MB")) << 20;
    if (n < 1) n = 1;
    fprintf(stderr, "tern: serving http://localhost:%lld on %d threads\n", (long long)port, n);
    for (int i = 1; i < n; i++) {
        pthread_attr_t attr;
        tern_stack_attr(&attr);
        pthread_t th;
        pthread_create(&th, &attr, tern_http_loop, NULL);
        pthread_detach(th);
    }
    tern_http_loop(NULL);
}
