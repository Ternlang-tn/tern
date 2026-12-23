// Tern runtime: TLS for sockets (the tls module; TERN_STD_TLS, only when a program imports
// tls). OpenSSL 3, linked statically where the compiler finds its static libraries.
//
// A TLS connection is still its socket's fd: a table maps the fd to its SSL session, and
// the socket reads / writes in net.h and web.h go through tern_sock_read / tern_sock_write,
// which use the session when there is one. The socket stays non-blocking; when OpenSSL
// wants to read or write (SSL_ERROR_WANT_READ / WANT_WRITE), the task parks on the
// poller like any other socket wait, so a handshake never holds up the other tasks.
//
// Certificates are checked by default: against $SSL_CERT_FILE / $SSL_CERT_DIR if set,
// else the system's CA bundle (/etc/ssl/cert.pem on macOS, the distribution's bundle on
// Linux, the system's store of trusted roots on Windows), and the name in the certificate must
// match the host.
#ifdef _WIN32
#include <wincrypt.h>             // (its names that OpenSSL's headers use too)
#undef X509_NAME
#undef X509_EXTENSIONS
#undef PKCS7_ISSUER_AND_SERIAL
#undef PKCS7_SIGNER_INFO
#undef OCSP_REQUEST
#undef OCSP_RESPONSE
#endif
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>

typedef struct {
    SSL *ssl;
    int fd;
    bool eof, broken;
    bool short_read;              // the socket's last read came back short (or EAGAIN): it's drained
    bool drained;                 // what tern_tls_read's last return told about the socket
    char *rb;                     // bytes read from the socket that the TLS library hasn't taken yet
    uint32_t rpos, rlen;
    int lock;                     // an SSL is one thread's at a time: a connection's reader and
                                  // writer tasks (grpc) take turns, never across a wait
    char key[272];
} tern_tls_conn;
static void tern_tls_free_conn(tern_tls_conn *t) { free(t->rb); free(t); }
#define TERN_TLS_CHUNK 1024
static tern_tls_conn **tern_tls_tab[1024];      // fd -> session, in chunks that never move
static int tern_tls_tab_lock;

static tern_tls_conn *tern_tls_get(int fd) {
    if (fd < 0 || fd >= TERN_TLS_CHUNK * 1024) return NULL;
    tern_tls_conn **chunk = __atomic_load_n(&tern_tls_tab[fd / TERN_TLS_CHUNK], __ATOMIC_ACQUIRE);
    return chunk ? __atomic_load_n(&chunk[fd % TERN_TLS_CHUNK], __ATOMIC_ACQUIRE) : NULL;
}
static bool tern_tls_has(int fd) { return tern_tls_get(fd) != NULL; }
static void tern_tls_set(int fd, tern_tls_conn *t) {
    tern_tls_conn **chunk = __atomic_load_n(&tern_tls_tab[fd / TERN_TLS_CHUNK], __ATOMIC_ACQUIRE);
    if (!chunk) {
        tern_alock(&tern_tls_tab_lock);
        chunk = tern_tls_tab[fd / TERN_TLS_CHUNK];
        if (!chunk) {
            chunk = (tern_tls_conn **)calloc(TERN_TLS_CHUNK, sizeof *chunk);
            if (!chunk) tern_oom();
            __atomic_store_n(&tern_tls_tab[fd / TERN_TLS_CHUNK], chunk, __ATOMIC_RELEASE);
        }
        tern_aunlock(&tern_tls_tab_lock);
    }
    __atomic_store_n(&chunk[fd % TERN_TLS_CHUNK], t, __ATOMIC_RELEASE);
}

// the error behind the last failure, for net.error()
static void tern_tls_seterr(const char *what, SSL *s) {
    char detail[160] = "";
    long vr = s && !SSL_is_server(s) ? SSL_get_verify_result(s) : X509_V_OK;   // (servers don't verify)
    unsigned long e = ERR_peek_last_error();
    if (vr != X509_V_OK) {
        snprintf(detail, sizeof detail, "certificate verify failed: %s", X509_verify_cert_error_string(vr));
        char *m = detail + strlen("certificate verify failed: ");      // (aws-lc capitalizes these)
        if (*m >= 'A' && *m <= 'Z' && m[1] >= 'a' && m[1] <= 'z') *m = (char)(*m + 32);
    }
    else if (e) ERR_error_string_n(e, detail, sizeof detail);
    else if (errno) snprintf(detail, sizeof detail, "%s", strerror(errno));
    else snprintf(detail, sizeof detail, "the connection closed");
    ERR_clear_error();
    snprintf(tern_net_err, sizeof tern_net_err, "%s: %s", what, detail);
}

// ---- contexts: one verifying client context (and one that doesn't verify), made once
static SSL_CTX *tern_tls_client_ctx[2];
static pthread_once_t tern_tls_client_once = PTHREAD_ONCE_INIT;
static void tern_tls_load_roots(SSL_CTX *ctx) {
    const char *f = getenv("SSL_CERT_FILE"), *d = getenv("SSL_CERT_DIR");
    if (f || d) { SSL_CTX_load_verify_locations(ctx, f, d); return; }
#ifdef _WIN32
    HCERTSTORE roots = CertOpenSystemStoreW(0, L"ROOT");
    const CERT_CONTEXT *c = NULL;
    while (roots && (c = CertEnumCertificatesInStore(roots, c))) {
        const unsigned char *p = c->pbCertEncoded;
        X509 *x = d2i_X509(NULL, &p, (long)c->cbCertEncoded);
        if (x) { X509_STORE_add_cert(SSL_CTX_get_cert_store(ctx), x); X509_free(x); }
    }
    if (roots) CertCloseStore(roots, 0);
    ERR_clear_error();                // (a certificate that's there twice)
    return;
#endif
    static const char *bundles[] = {
        "/etc/ssl/cert.pem",                                  // macOS, Alpine, BSDs
        "/etc/ssl/certs/ca-certificates.crt",                 // Debian, Ubuntu, Arch
        "/etc/pki/tls/certs/ca-bundle.crt",                   // Fedora, RHEL
        "/etc/ssl/ca-bundle.pem",                             // openSUSE
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
        "/system/etc/security/cacerts",                       // Android (a directory)
    };
    for (size_t i = 0; i < sizeof bundles / sizeof *bundles; i++) {
        struct stat st;
        if (stat(bundles[i], &st) != 0) continue;
        if (S_ISDIR(st.st_mode) ? SSL_CTX_load_verify_locations(ctx, NULL, bundles[i])
                                : SSL_CTX_load_verify_locations(ctx, bundles[i], NULL)) return;
    }
    SSL_CTX_set_default_verify_paths(ctx);                    // OpenSSL's own OPENSSLDIR
}
static void tern_tls_ctx_common(SSL_CTX *ctx) {
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER | SSL_MODE_RELEASE_BUFFERS);
#ifdef SSL_OP_IGNORE_UNEXPECTED_EOF
    SSL_CTX_set_options(ctx, SSL_OP_NO_RENEGOTIATION | SSL_OP_IGNORE_UNEXPECTED_EOF);
#else
    SSL_CTX_set_options(ctx, SSL_OP_NO_RENEGOTIATION);                   // (aws-lc, BoringSSL)
#endif
}
// Client session resumption: the last session ticket from each server (host, port) is
// kept and used once, so a new connection to a server seen before skips the full
// handshake (like rustls and browsers do).
#define TERN_TLS_SESS 64
typedef struct { char key[272]; SSL_SESSION *s; } tern_tls_sess;
static tern_tls_sess tern_tls_sessions[TERN_TLS_SESS];
static int tern_tls_sess_lock, tern_tls_sess_next, tern_tls_key_idx = -1;
static int tern_tls_new_session(SSL *ssl, SSL_SESSION *sess) {
    const char *key = (const char *)SSL_get_ex_data(ssl, tern_tls_key_idx);
    if (!key || !SSL_SESSION_is_resumable(sess)) return 0;
    SSL_SESSION *old = NULL;
    tern_alock(&tern_tls_sess_lock);
    int slot = -1;
    for (int i = 0; i < TERN_TLS_SESS; i++) if (!strcmp(tern_tls_sessions[i].key, key)) { slot = i; break; }
    if (slot < 0) { slot = tern_tls_sess_next; tern_tls_sess_next = (tern_tls_sess_next + 1) % TERN_TLS_SESS; }
    old = tern_tls_sessions[slot].s;
    snprintf(tern_tls_sessions[slot].key, sizeof tern_tls_sessions[slot].key, "%s", key);
    tern_tls_sessions[slot].s = sess;
    tern_aunlock(&tern_tls_sess_lock);
    if (old) SSL_SESSION_free(old);
    return 1;                                   // we keep the reference
}
static SSL_SESSION *tern_tls_take_session(const char *key) {
    SSL_SESSION *s = NULL;
    tern_alock(&tern_tls_sess_lock);
    for (int i = 0; i < TERN_TLS_SESS; i++)
        if (tern_tls_sessions[i].s && !strcmp(tern_tls_sessions[i].key, key)) { s = tern_tls_sessions[i].s; tern_tls_sessions[i].s = NULL; break; }
    tern_aunlock(&tern_tls_sess_lock);
    return s;
}
static void tern_tls_client_init(void) {
    tern_tls_key_idx = SSL_get_ex_new_index(0, NULL, NULL, NULL, NULL);
    for (int i = 0; i < 2; i++) {
        SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
        if (!ctx) tern_oom();
        tern_tls_ctx_common(ctx);
        SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
        SSL_CTX_sess_set_new_cb(ctx, tern_tls_new_session);
        if (i == 0) {
            SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
            tern_tls_load_roots(ctx);
        } else {
            SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
        }
        tern_tls_client_ctx[i] = ctx;
    }
}

// ---- I/O through a session. Same contract as read(2) / write(2) on a non-blocking
// socket: -1 with errno EAGAIN means wait for the socket and call again.
static ssize_t tern_tls_read(int fd, void *p, size_t n) {
    tern_tls_conn *t = tern_tls_get(fd);
    t->drained = false;
    if (t->eof) return 0;
    size_t got = 0;
    while (got < n) {                 // until n bytes or the socket is drained (see net.h)
        tern_alock(&t->lock);         // (per record: a writer waits for one record's decryption at most)
        int r = SSL_read(t->ssl, (char *)p + got, (int)(n - got > INT32_MAX ? INT32_MAX : n - got));
        if (r > 0) {
            got += (size_t)r;
            bool drained = got < n && t->short_read && t->rpos == t->rlen && !SSL_has_pending(t->ssl);
            tern_aunlock(&t->lock);
            if (drained) { t->drained = true; break; }
            continue;
        }
        int e = SSL_get_error(t->ssl, r), en = errno;
        if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE && e != SSL_ERROR_ZERO_RETURN && !got && !(e == SSL_ERROR_SYSCALL && en))
            tern_tls_seterr("read", t->ssl);
        tern_aunlock(&t->lock);
        if (e == SSL_ERROR_WANT_READ) {
            if (got) { t->drained = true; return (ssize_t)got; }
            errno = EAGAIN;
            return -1;
        }
        if (e == SSL_ERROR_WANT_WRITE) {       // (TLS 1.3 key update) wait for room, then read on
            if (!tern_fd_wait(fd, true, 30000)) { errno = ETIMEDOUT; return got ? (ssize_t)got : -1; }
            continue;
        }
        if (e == SSL_ERROR_ZERO_RETURN) { t->eof = true; return (ssize_t)got; }
        t->eof = t->broken = true;             // a broken connection: what arrived, then the end
        if (got) return (ssize_t)got;
        if (e == SSL_ERROR_SYSCALL && en) { errno = en; return -1; }
        errno = ECONNRESET;
        return -1;
    }
    return (ssize_t)got;
}
static ssize_t tern_tls_write(int fd, const void *p, size_t n) {
    tern_tls_conn *t = tern_tls_get(fd);
    if (n == 0) return 0;
    for (;;) {
        tern_alock(&t->lock);
        int r = SSL_write(t->ssl, p, (int)(n > INT32_MAX ? INT32_MAX : n));
        int e = r > 0 ? SSL_ERROR_NONE : SSL_get_error(t->ssl, r), en = errno;
        if (e != SSL_ERROR_NONE && e != SSL_ERROR_WANT_WRITE && e != SSL_ERROR_WANT_READ && !(e == SSL_ERROR_SYSCALL && en)) ERR_clear_error();
        tern_aunlock(&t->lock);
        if (r > 0) return r;
        if (e == SSL_ERROR_WANT_WRITE) { errno = EAGAIN; return -1; }
        if (e == SSL_ERROR_WANT_READ) {
            if (!tern_fd_wait(fd, false, 30000)) { errno = ETIMEDOUT; return -1; }
            continue;
        }
        if (e == SSL_ERROR_SYSCALL && en) { errno = en; return -1; }
        errno = EPIPE;
        return -1;
    }
}
static ssize_t tern_tls_writev(int fd, const struct iovec *iov, int cnt) {
    size_t total = 0;
    for (int i = 0; i < cnt; i++) {
        if (!iov[i].iov_len) continue;
        if (iov[i].iov_len < 16384 && i + 1 < cnt) {           // small pieces: one TLS record
            size_t sz = 0;
            int j = i;
            while (j < cnt && sz + iov[j].iov_len <= 16384) sz += iov[j++].iov_len;
            if (j - i > 1) {
                char *buf = (char *)malloc(sz), *q = buf;
                if (!buf) tern_oom();
                for (int k = i; k < j; k++) { memcpy(q, iov[k].iov_base, iov[k].iov_len); q += iov[k].iov_len; }
                ssize_t r = tern_tls_write(fd, buf, sz);
                free(buf);
                if (r < 0) return total ? (ssize_t)total : -1;
                total += (size_t)r;
                if ((size_t)r < sz) return (ssize_t)total;
                i = j - 1;
                continue;
            }
        }
        ssize_t r = tern_tls_write(fd, iov[i].iov_base, iov[i].iov_len);
        if (r < 0) return total ? (ssize_t)total : -1;
        total += (size_t)r;
        if ((size_t)r < iov[i].iov_len) break;
    }
    return (ssize_t)total;
}

// ---- handshakes
static bool tern_tls_handshake(int fd, SSL *s, bool client, int64_t timeout_ms) {
    int64_t deadline = tern_mono_ns() / 1000000 + timeout_ms;
    for (;;) {
        ERR_clear_error();
        errno = 0;
        int r = client ? SSL_connect(s) : SSL_accept(s);
        if (r == 1) return true;
        int e = SSL_get_error(s, r);
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
            int64_t left = deadline - tern_mono_ns() / 1000000;
            if (left <= 0 || !tern_fd_wait(fd, e == SSL_ERROR_WANT_WRITE, left) || tern_fd_closing(tern_fdst(fd))) {
                snprintf(tern_net_err, sizeof tern_net_err, "tls handshake: timed out");
                return false;
            }
            continue;
        }
        tern_tls_seterr("tls handshake", s);
        return false;
    }
}
// The socket BIO: plain read / write on the non-blocking fd, noting whether a read came back
// short. Reads take whatever has arrived (up to 32 KB) in one read(2), keeping what the TLS
// library didn't ask for yet: aws-lc asks for a record's 5-byte header and then its body, and
// ignores read-ahead. A short read tells us the socket is drained, so the caller can wait for
// the poller without one more read that would only say EAGAIN.
#define TERN_BIO_CHUNK 32768
static __thread char *tern_bio_scratch;
static BIO_METHOD *tern_bio_method;
static int tern_bio_read(BIO *b, char *buf, int len) {
    tern_tls_conn *t = (tern_tls_conn *)BIO_get_data(b);
    BIO_clear_retry_flags(b);
    if (len <= 0) return 0;
    if (t->rpos < t->rlen) {                         // what the last read left over
        uint32_t k = t->rlen - t->rpos < (uint32_t)len ? t->rlen - t->rpos : (uint32_t)len;
        memcpy(buf, t->rb + t->rpos, k);
        t->rpos += k;
        if (t->rpos == t->rlen) { free(t->rb); t->rb = NULL; t->rpos = t->rlen = 0; }
        return (int)k;
    }
    char *dst = buf;
    size_t cap = (size_t)len;
    if (cap < TERN_BIO_CHUNK) {                      // read more than asked, into a scratch buffer
        if (!tern_bio_scratch && !(tern_bio_scratch = (char *)malloc(TERN_BIO_CHUNK))) tern_oom();
        dst = tern_bio_scratch;
        cap = TERN_BIO_CHUNK;
    }
    ssize_t r = read(t->fd, dst, cap);
    if (r > 0) {
        t->short_read = (size_t)r < cap;
        if (dst == buf) return (int)r;
        size_t k = (size_t)r < (size_t)len ? (size_t)r : (size_t)len;
        memcpy(buf, dst, k);
        if ((size_t)r > k) {                         // keep the rest for the next call
            if (!(t->rb = (char *)malloc((size_t)r - k))) tern_oom();
            memcpy(t->rb, dst + k, (size_t)r - k);
            t->rpos = 0;
            t->rlen = (uint32_t)((size_t)r - k);
        }
        return (int)k;
    }
    if (r == 0) return 0;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) { t->short_read = true; BIO_set_retry_read(b); }
    return -1;
}
static int tern_bio_write(BIO *b, const char *buf, int len) {
    tern_tls_conn *t = (tern_tls_conn *)BIO_get_data(b);
    BIO_clear_retry_flags(b);
    ssize_t r = write(t->fd, buf, (size_t)len);
    if (r >= 0) return (int)r;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) BIO_set_retry_write(b);
    return -1;
}
static long tern_bio_ctrl(BIO *b, int cmd, long num, void *ptr) {
    (void)b; (void)num; (void)ptr;
    return cmd == BIO_CTRL_FLUSH ? 1 : 0;
}
static int tern_bio_create(BIO *b) { BIO_set_init(b, 1); return 1; }
static pthread_once_t tern_bio_once = PTHREAD_ONCE_INIT;
static void tern_bio_init(void) {
    tern_bio_method = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "tern socket");
    BIO_meth_set_read(tern_bio_method, tern_bio_read);
    BIO_meth_set_write(tern_bio_method, tern_bio_write);
    BIO_meth_set_ctrl(tern_bio_method, tern_bio_ctrl);
    BIO_meth_set_create(tern_bio_method, tern_bio_create);
}
static tern_tls_conn *tern_tls_attach(int fd, SSL *s) {
    tern_tls_conn *t = (tern_tls_conn *)calloc(1, sizeof *t);
    if (!t) tern_oom();
    t->ssl = s;
    t->fd = fd;
    pthread_once(&tern_bio_once, tern_bio_init);
    BIO *b = BIO_new(tern_bio_method);
    if (!b) tern_oom();
    BIO_set_data(b, t);
    SSL_set_bio(s, b, b);
    SSL_set_read_ahead(s, 1);
    return t;
}
// after tern_tls_read returned: is the socket drained (so the next read would only wait)?
static bool tern_tls_drained(int fd) { tern_tls_conn *t = tern_tls_get(fd); return t && t->drained; }
// decrypted bytes (or a whole record) wait in the session: a read returns them without the socket
static bool tern_tls_pending(int fd) {
    tern_tls_conn *t = tern_tls_get(fd);
    if (!t) return false;
    tern_alock(&t->lock);
    bool p = t->rpos < t->rlen || SSL_has_pending(t->ssl);
    tern_aunlock(&t->lock);
    return p;
}
// make fd (a connected socket) a TLS client connection to host: false (net.error() says
// why) if the handshake or the certificate check fails
static bool tern_tls_client_alpn(int64_t fd, const Str_t *host, bool verify, int64_t timeout_ms, const Str_t *alpn);
static bool tern_tls_client(int64_t fd, const Str_t *host, bool verify, int64_t timeout_ms) {
    return tern_tls_client_alpn(fd, host, verify, timeout_ms, NULL);
}
// the same, offering the application protocols in alpn (ALPN's wire form: each name
// after its length byte; NULL or "": none)
static bool tern_tls_client_alpn(int64_t fd, const Str_t *host, bool verify, int64_t timeout_ms, const Str_t *alpn) {
    if (fd < 0) return false;
    pthread_once(&tern_tls_client_once, tern_tls_client_init);
    SSL *s = SSL_new(tern_tls_client_ctx[verify ? 0 : 1]);
    if (!s) tern_oom();
    char h[256];
    snprintf(h, sizeof h, "%.*s", (int)(host->len < 255 ? host->len : 255), host->data);
    bool is_ip = strchr(h, ':') || strspn(h, "0123456789.") == strlen(h);
    if (!is_ip) SSL_set_tlsext_host_name(s, h);               // SNI (not sent for IP addresses)
    if (verify) {
        if (is_ip) X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(s), h);
        else SSL_set1_host(s, h);
    }
    if (alpn && alpn->len) SSL_set_alpn_protos(s, (const unsigned char *)alpn->data, (unsigned)alpn->len);
    tern_tls_conn *t = tern_tls_attach((int)fd, s);
    // resume a session with this server (the key names the host, port and whether it was verified)
    struct sockaddr_storage ss;
    socklen_t sl = sizeof ss;
    int port = 0;
    if (getpeername((int)fd, (struct sockaddr *)&ss, &sl) == 0)
        port = ntohs(ss.ss_family == AF_INET ? ((struct sockaddr_in *)&ss)->sin_port : ((struct sockaddr_in6 *)&ss)->sin6_port);
    snprintf(t->key, sizeof t->key, "%s:%d:%d", h, port, verify);
    SSL_set_ex_data(s, tern_tls_key_idx, t->key);
    SSL_SESSION *sess = tern_tls_take_session(t->key);
    if (sess) { SSL_set_session(s, sess); SSL_SESSION_free(sess); }
    if (!tern_tls_handshake((int)fd, s, true, timeout_ms > 0 ? timeout_ms : 30000)) {
        SSL_free(s);
        tern_tls_free_conn(t);
        return false;
    }
    tern_tls_set((int)fd, t);
    tern_net_err[0] = 0;
    return true;
}
// also trust the CA certificates in this PEM file (a private CA, a test certificate)
static bool tern_tls_trust(const Str_t *path) {
    pthread_once(&tern_tls_client_once, tern_tls_client_init);
    char p[1024];
    snprintf(p, sizeof p, "%.*s", (int)path->len, path->data);
    if (SSL_CTX_load_verify_locations(tern_tls_client_ctx[0], p, NULL) != 1) {
        tern_tls_seterr(p, NULL);
        return false;
    }
    tern_net_err[0] = 0;
    return true;
}

// ---- servers: a context per certificate (made once, kept for the program's life)
static int64_t tern_tls_server_ctx(const Str_t *cert, const Str_t *key, int line) {
    char c[1024], k[1024], m[400];
    snprintf(c, sizeof c, "%.*s", (int)cert->len, cert->data);
    snprintf(k, sizeof k, "%.*s", (int)key->len, key->data);
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) tern_oom();
    tern_tls_ctx_common(ctx);
    if (SSL_CTX_use_certificate_chain_file(ctx, c) != 1) {
        tern_tls_seterr("", NULL);
        snprintf(m, sizeof m, "tls: can't load the certificate %s%s", c, tern_net_err);
        SSL_CTX_free(ctx);
        tern_panic(line, m);
    }
    if (SSL_CTX_use_PrivateKey_file(ctx, k, SSL_FILETYPE_PEM) != 1 || SSL_CTX_check_private_key(ctx) != 1) {
        tern_tls_seterr("", NULL);
        snprintf(m, sizeof m, "tls: can't use the private key %s%s", k, tern_net_err);
        SSL_CTX_free(ctx);
        tern_panic(line, m);
    }
    return (int64_t)(intptr_t)ctx;
}
// the server side of the handshake on an accepted socket
static bool tern_tls_accept(int64_t fd, int64_t ctx, int64_t timeout_ms) {
    if (fd < 0 || !ctx) return false;
    SSL *s = SSL_new((SSL_CTX *)(intptr_t)ctx);
    if (!s) tern_oom();
    tern_tls_conn *t = tern_tls_attach((int)fd, s);
    if (!tern_tls_handshake((int)fd, s, false, timeout_ms > 0 ? timeout_ms : 10000)) {
        SSL_free(s);
        tern_tls_free_conn(t);
        return false;
    }
    tern_tls_set((int)fd, t);
    tern_net_err[0] = 0;
    return true;
}
// before the socket closes: say goodbye (close_notify, if it goes out right away) and free
static void tern_tls_close(int fd) {
    tern_tls_conn *t = tern_tls_get(fd);
    if (!t) return;
    tern_tls_set(fd, NULL);
    if (!t->broken) {
        SSL_shutdown(t->ssl);
        // a clean end: keep its session resumable (OpenSSL drops sessions of unclean ones)
        SSL_set_shutdown(t->ssl, SSL_SENT_SHUTDOWN | SSL_RECEIVED_SHUTDOWN);
    }
    SSL_free(t->ssl);
    tern_tls_free_conn(t);
    ERR_clear_error();
}
// ALPN on a server context: the protocols it speaks (wire form, in order of preference). A
// client that offers ALPN gets the first of these it offered; one that offers only others
// fails the handshake (no_application_protocol, as RFC 7301 says); one that offers none
// gets none (tern_tls_alpn says "", for the server to decide).
static int tern_tls_alpn_select(SSL *s, const unsigned char **out, unsigned char *outlen,
                                const unsigned char *in, unsigned inlen, void *arg) {
    (void)s;
    const unsigned char *mine = (const unsigned char *)arg;        // (its length, then the list)
    for (unsigned i = 0, len = mine[0]; i < len; i += 1u + mine[1 + i]) {
        unsigned n = mine[1 + i];
        for (unsigned j = 0; j < inlen; j += 1u + in[j]) {
            if (in[j] == n && j + 1 + n <= inlen && memcmp(in + j + 1, mine + 2 + i, n) == 0) {
                *out = in + j + 1;
                *outlen = (unsigned char)n;
                return SSL_TLSEXT_ERR_OK;
            }
        }
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}
static void tern_tls_alpn_server(int64_t ctx, const Str_t *alpn) {
    if (!ctx) return;
    SSL_CTX *c = (SSL_CTX *)(intptr_t)ctx;
    if (!alpn->len || alpn->len > 255) { SSL_CTX_set_alpn_select_cb(c, NULL, NULL); return; }
    unsigned char *keep = (unsigned char *)malloc((size_t)alpn->len + 1);   // (kept with the context, for good)
    if (!keep) tern_oom();
    keep[0] = (unsigned char)alpn->len;
    memcpy(keep + 1, alpn->data, (size_t)alpn->len);
    SSL_CTX_set_alpn_select_cb(c, tern_tls_alpn_select, keep);
}
static Str_t *tern_tls_alpn(int64_t fd) {           // the negotiated protocol ("" if none)
    tern_tls_conn *t = fd >= 0 ? tern_tls_get((int)fd) : NULL;
    const unsigned char *p = NULL;
    unsigned n = 0;
    if (t) SSL_get0_alpn_selected(t->ssl, &p, &n);
    return p ? str_from((const char *)p, (int64_t)n) : TERN_EMPTY_STR;
}
static Str_t *tern_tls_version(int64_t fd) {        // "TLSv1.3" ("" for a plain socket)
    tern_tls_conn *t = fd >= 0 ? tern_tls_get((int)fd) : NULL;
    const char *v = t ? SSL_get_version(t->ssl) : "";
    return str_from(v, (int64_t)strlen(v));
}
