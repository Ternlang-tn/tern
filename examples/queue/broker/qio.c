// qio: see qio.h.
#include "qio.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

// the fd, or -errno
int64_t qio_open_append(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    return fd >= 0 ? fd : -errno;
}

// raise the soft limit on open files to the hard one (as Go does at start-up); -> the limit
int64_t qio_nofile(void) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return 256;
    if (rl.rlim_cur < rl.rlim_max) {
        rlim_t want = rl.rlim_cur;
        rl.rlim_cur = rl.rlim_max;
        if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
            rl.rlim_cur = rl.rlim_max < 10240 ? rl.rlim_max : 10240;     // macOS: OPEN_MAX
            if (setrlimit(RLIMIT_NOFILE, &rl) != 0) rl.rlim_cur = want;
        }
    }
    return rl.rlim_cur == RLIM_INFINITY ? (int64_t)1 << 20 : (int64_t)rl.rlim_cur;
}

// write all n bytes: 0, or -1 on error
int64_t qio_write(int64_t fd, const char *data, int64_t n) {
    while (n > 0) {
        ssize_t r = write((int)fd, data, (size_t)n);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        data += r;
        n -= r;
    }
    return 0;
}

void qio_close(int64_t fd) { if (fd >= 0) close((int)fd); }

// full: F_FULLFSYNC on macOS (flushes the drive's cache too); otherwise fdatasync
int64_t qio_sync(int64_t fd, int64_t full) {
#ifdef F_FULLFSYNC
    if (full) return fcntl((int)fd, F_FULLFSYNC) == 0 ? 0 : -1;
#endif
    (void)full;
    return fdatasync((int)fd) == 0 ? 0 : -1;
}

int64_t qio_truncate(const char *path, int64_t len) { return truncate(path, (off_t)len) == 0 ? 0 : -1; }

int64_t qio_fsync_dir(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int r = fsync(fd);
    close(fd);
    return r == 0 ? 0 : -1;
}

// CRC-32 (IEEE, the zlib one); the arm64 CRC instructions when there are any
static uint32_t crc_table[256];
static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[i] = c;
    }
}
static int64_t crc32_of(const char *data, int64_t n);
int64_t qio_crc32(const char *data, int64_t n) { return crc32_of(data, n); }
int64_t qio_crc32_at(const char *data, int64_t off, int64_t n) { return crc32_of(data + off, n); }
// the CRC of each of n consecutive pieces of data, lens[i] bytes each
void qio_crc32_many(const char *data, const int64_t *lens, int64_t n, int64_t *crcs) {
    for (int64_t i = 0; i < n; i++) { crcs[i] = crc32_of(data, lens[i]); data += lens[i]; }
}
static int64_t crc32_of(const char *data, int64_t n) {
    uint32_t c = 0xFFFFFFFFu;
    const unsigned char *p = (const unsigned char *)data;
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    while (n >= 8) { uint64_t v; memcpy(&v, p, 8); c = __crc32d(c, v); p += 8; n -= 8; }
    while (n > 0) { c = __crc32b(c, *p++); n--; }
#else
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, crc_init);
    while (n-- > 0) c = crc_table[(c ^ *p++) & 0xFF] ^ (c >> 8);
#endif
    (void)crc_init;
    return (int64_t)(c ^ 0xFFFFFFFFu);
}

// SIGINT / SIGTERM: one byte on each socket qio_signals returned (read it like a
// connection). Several brokers in one process (tests) each get their own socket.
#define QIO_MAXSIG 16
static int sig_rd[QIO_MAXSIG], sig_wr[QIO_MAXSIG], sig_n;
static void on_signal(int sig) {
    char c = (char)sig;
    for (int i = 0; i < sig_n; i++) { ssize_t r = write(sig_wr[i], &c, 1); (void)r; }
}
int64_t qio_signals(void) {
    int sv[2];
    if (sig_n >= QIO_MAXSIG || socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL, 0) | O_NONBLOCK);
    fcntl(sv[1], F_SETFL, fcntl(sv[1], F_GETFL, 0) | O_NONBLOCK);
    sig_rd[sig_n] = sv[0];
    sig_wr[sig_n] = sv[1];
    __atomic_store_n(&sig_n, sig_n + 1, __ATOMIC_RELEASE);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    return sv[0];
}
// wake the task reading fd (from qio_signals): a graceful shutdown that didn't come
// from a signal
void qio_wake_signals(int64_t fd) {
    for (int i = 0; i < sig_n; i++)
        if (sig_rd[i] == fd) { char c = 0; ssize_t r = write(sig_wr[i], &c, 1); (void)r; }
}

int64_t qio_rss_kb(void) {
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
    return ru.ru_maxrss / 1024;
#else
    return ru.ru_maxrss;
#endif
}

int64_t qio_now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

int64_t qio_rename(const char *src, const char *dst) { return rename(src, dst) == 0 ? 0 : -1; }

// end both directions of a connection (its reader sees the end; the owner still closes it)
void qio_shutdown(int64_t fd) { shutdown((int)fd, SHUT_RDWR); }

// print() is buffered when stdout isn't a terminal; a server's log lines should
// survive a kill -9
void qio_flush(void) { fflush(stdout); }
