// Tern runtime: the fs, os, and time modules.
// ---------------------------------------------------------------- std: fs, os, time
static int tern_argc;
static char **tern_argv;
static char *tern_cstr(const Str_t *s) {          // NUL-terminated copy (caller frees)
    char *c = (char *)malloc(s->len + 1);
    if (!c) tern_oom();
    memcpy(c, s->data, s->len); c[s->len] = 0;
    return c;
}

// A NUL-terminated view of s for the length of a C call. When the block has room after
// the bytes (literals always do, most strings do), the NUL goes there and C reads the
// string in place: no copy. Otherwise *copy gets a malloc'd copy (free it after the call).
// Bytes past len are never read by Tern, so the NUL is invisible even if s is shared.
// (A big block's bucket is up to a fifth bigger than its capacity, so an exactly-sized big
// string, a request body or a join, almost always has that room too. Only this looks at
// it: recording it as the capacity made growth compound the rounding, +6MB in json.tn.)
static inline const char *tern_cstr_view(const Str_t *s, char **copy) {
    if (s->rc == -1 || str_cap(s) > (int64_t)s->len ||
        (!tern_block_class(s) && (int64_t)tern_bucket_size(((const uint32_t *)s)[-1]) - 8 - (int64_t)sizeof(Str_t) > (int64_t)s->len)) {
        __atomic_store_n((char *)&s->data[s->len], 0, __ATOMIC_RELAXED);
        *copy = NULL;
        return s->data;
    }
    return *copy = tern_cstr(s);
}
// fs.error(): why the last fs call on this thread failed ("" after a success)
TERN_TLS(char tern_fs_err[300];)
static bool tern_fs_fail(const char *what, const char *path) {
    snprintf(tern_fs_err, sizeof tern_fs_err, "%s %s: %s", what, path, strerror(errno));
    return false;
}
static inline bool tern_fs_ok(bool ok) { if (ok) tern_fs_err[0] = 0; return ok; }
static Str_t *tern_fs_error(void) { return str_from(tern_fs_err, (int64_t)strlen(tern_fs_err)); }
static Str_t *tern_fs_read(const Str_t *path) {
    char *p = tern_cstr(path);
    FILE *f = fopen(p, "rb");
    if (!f) { tern_fs_fail("can't read", p); free(p); return TERN_EMPTY_STR; }
    free(p);
    tern_fs_err[0] = 0;
    Str_t *out = TERN_EMPTY_STR;
    // a regular file: one allocation of its size and one read (growing by doubling would
    // copy it log(n) times and briefly hold twice its size). One spare byte: passing the
    // contents to C then needs no copy to add the terminating NUL.
    struct stat fst;
    if (fstat(fileno(f), &fst) == 0 && S_ISREG(fst.st_mode) && fst.st_size > 0 && fst.st_size < ((int64_t)1 << 32) - 64) {
        out = str_new((int64_t)fst.st_size + 1);
        out->len = (uint32_t)fread(out->data, 1, (size_t)fst.st_size, f);
    }
    char buf[65536]; size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) str_append_raw(&out, buf, (int64_t)n);
    fclose(f);
    return out;
}
static bool tern_fs_write(const Str_t *path, const Str_t *data, bool append) {
    char *p = tern_cstr(path);
    FILE *f = fopen(p, append ? "ab" : "wb");
    if (!f) { tern_fs_fail("can't write", p); free(p); return false; }
    bool ok = fwrite(data->data, 1, data->len, f) == data->len;
    ok = fclose(f) == 0 && ok;
    if (!ok) tern_fs_fail("can't write", p); else tern_fs_err[0] = 0;
    free(p);
    return ok;
}
static bool tern_fs_exists(const Str_t *path) { char *p = tern_cstr(path); struct stat st; bool ok = stat(p, &st) == 0; free(p); return ok; }
static bool tern_fs_remove(const Str_t *path) {
    char *p = tern_cstr(path);
    bool ok = remove(p) == 0 || tern_fs_fail("can't remove", p);
    free(p);
    return tern_fs_ok(ok);
}
static bool tern_fs_mkdir(const Str_t *path) {
    char *p = tern_cstr(path);
    bool ok = mkdir(p, 0755) == 0 || errno == EEXIST || tern_fs_fail("can't make directory", p);
    free(p);
    return tern_fs_ok(ok);
}
static bool tern_fs_rename(const Str_t *from, const Str_t *to) {
    char *a = tern_cstr(from), *b = tern_cstr(to);
    bool ok = rename(a, b) == 0 || tern_fs_fail("can't rename", a);
    free(a); free(b);
    return tern_fs_ok(ok);
}
static StrArr_t *tern_fs_list(const Str_t *path) {
    StrArr_t *out = (StrArr_t *)tern_base;
    char *p = tern_cstr(path);
    DIR *d = opendir(p);
    if (!d) { tern_fs_fail("can't list", p); free(p); return out; }
    free(p);
    tern_fs_err[0] = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        out = strarr_push(out, str_from(e->d_name, (int64_t)strlen(e->d_name)));
    }
    closedir(d);
    return out;
}
// fs.list_marked: fs.list with "/" after each directory's name, from the entry's d_type (a stat
// only for a symlink or a file system that doesn't say, so symlinks to directories count).
static StrArr_t *tern_fs_list_marked(const Str_t *path) {
    StrArr_t *out = (StrArr_t *)tern_base;
    char *p = tern_cstr(path);
    DIR *d = opendir(p);
    if (!d) { tern_fs_fail("can't list", p); free(p); return out; }
    tern_fs_err[0] = 0;
    size_t pl = strlen(p);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' && (!e->d_name[1] || (e->d_name[1] == '.' && !e->d_name[2]))) continue;
        size_t n = strlen(e->d_name);
        bool dir = false;
#ifdef DT_DIR
        if (e->d_type == DT_DIR) dir = true;
        else if (e->d_type == DT_LNK || e->d_type == DT_UNKNOWN)
#endif
        {
            char *full = malloc(pl + n + 2);
            memcpy(full, p, pl); full[pl] = '/'; memcpy(full + pl + 1, e->d_name, n + 1);
            struct stat st;
            dir = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
            free(full);
        }
        Str_t *s = str_from(e->d_name, (int64_t)n + dir);
        if (dir) s->data[n] = '/';
        out = strarr_push(out, s);
    }
    free(p);
    closedir(d);
    return out;
}
static Str_t *tern_os_env(const Str_t *name, Str_t *dflt) {
    char *n = tern_cstr(name);
    const char *v = getenv(n);
    free(n);
    if (!v) { rt_s(dflt); return dflt; }
    return str_from(v, (int64_t)strlen(v));
}
static StrArr_t *tern_os_args(void) {
    StrArr_t *out = (StrArr_t *)tern_base;
    for (int i = 0; i < tern_argc; i++) out = strarr_push(out, str_from(tern_argv[i], (int64_t)strlen(tern_argv[i])));
    return out;
}
static double tern_time_now(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return (double)t.tv_sec + t.tv_nsec / 1e9; }
static int64_t tern_time_now_ms(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static void tern_time_sleep(int64_t ms) { if (ms > 0) { struct timespec t = { ms / 1000, (ms % 1000) * 1000000 }; nanosleep(&t, NULL); } }

// ---- signals as events: os.wait_signal(), and web.serve's graceful shutdown. The handler
// only counts (async-signal-safe); waiters look every 50 ms. Installed on first use, so a
// program that never asks keeps the default behavior (SIGINT / SIGTERM end it).
#ifdef _WIN32
#ifdef TERN_WITH_ASYNC
static void tern_async_sleep(int64_t ms);
#endif
// Ctrl-C and Ctrl-Break are SIGINT; the console closing, logging off and shutting down SIGTERM
// (as Go names them). Those three end the process as soon as the handler returns, so it doesn't:
// the program has the few seconds Windows allows to finish by itself.
static const char *tern_sig_names[5] = { "SIGINT", "SIGTERM", "SIGHUP", "SIGUSR1", "SIGUSR2" };
static int64_t tern_sig_got[5], tern_sig_taken[5];
static BOOL WINAPI tern_sig_handler(DWORD ev) {
    bool stop = ev != CTRL_C_EVENT && ev != CTRL_BREAK_EVENT;
    __atomic_fetch_add(&tern_sig_got[stop], 1, __ATOMIC_SEQ_CST);
    if (stop) Sleep(INFINITE);
    return TRUE;
}
static pthread_once_t tern_sig_once = PTHREAD_ONCE_INIT;
static void tern_sig_setup(void) {
    SetConsoleCtrlHandler(NULL, FALSE);  // (a child in a group of its own starts with Ctrl-C ignored)
    SetConsoleCtrlHandler(tern_sig_handler, TRUE);
}
#elif !defined(__wasm__)
#include <signal.h>
#ifdef TERN_WITH_ASYNC
static void tern_async_sleep(int64_t ms);
#endif
static const int tern_sig_nums[5] = { SIGINT, SIGTERM, SIGHUP, SIGUSR1, SIGUSR2 };
static const char *tern_sig_names[5] = { "SIGINT", "SIGTERM", "SIGHUP", "SIGUSR1", "SIGUSR2" };
static int64_t tern_sig_got[5], tern_sig_taken[5];
static void tern_sig_handler(int sig) {
    for (int i = 0; i < 5; i++) if (tern_sig_nums[i] == sig) __atomic_fetch_add(&tern_sig_got[i], 1, __ATOMIC_SEQ_CST);
}
static pthread_once_t tern_sig_once = PTHREAD_ONCE_INIT;
static void tern_sig_setup(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = tern_sig_handler;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    for (int i = 0; i < 5; i++) sigaction(tern_sig_nums[i], &sa, NULL);
}
#endif
#ifndef __wasm__
static void tern_sig_install(void) { pthread_once(&tern_sig_once, tern_sig_setup); }
static int64_t tern_sig_count(int i) { return __atomic_load_n(&tern_sig_got[i], __ATOMIC_SEQ_CST); }
static void tern_sig_nap(void) {
#ifdef TERN_WITH_ASYNC
    tern_async_sleep(50);               // only the task waits
#else
    struct timespec ts = { 0, 50000000 };
    nanosleep(&ts, NULL);
#endif
}
// the next signal (each one goes to one waiter): "SIGINT", "SIGTERM", "SIGHUP", "SIGUSR1", "SIGUSR2"
static Str_t *tern_os_wait_signal(void) {
    tern_sig_install();
    for (;;) {
        for (int i = 0; i < 5; i++) {
            int64_t taken = __atomic_load_n(&tern_sig_taken[i], __ATOMIC_SEQ_CST);
            if (tern_sig_count(i) > taken &&
                __atomic_compare_exchange_n(&tern_sig_taken[i], &taken, taken + 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                return str_from(tern_sig_names[i], (int64_t)strlen(tern_sig_names[i]));
        }
        tern_sig_nap();
    }
}
#else
static Str_t *tern_os_wait_signal(void) { for (;;) { struct timespec ts = { 3600, 0 }; nanosleep(&ts, NULL); } }
#endif

// os.eprint: a line to stderr (after flushing stdout, so the two stay in order on a terminal)
static void tern_os_eprint(const Str_t *s) {
    fflush(stdout);
    fwrite(s->data, 1, s->len, stderr);
    fputc('\n', stderr);
}

// fs.stat: what a path is. exists = false (and fs.error() says why) if it can't be read.
typedef struct { bool exists, is_dir; int64_t size; double modified; } tern_fs_info;
static tern_fs_info tern_fs_stat(const Str_t *path) {
    tern_fs_info r = { false, false, 0, 0.0 };
    char *p = tern_cstr(path);
    struct stat st;
    if (stat(p, &st) != 0) { tern_fs_fail("can't stat", p); free(p); return r; }
    free(p);
    tern_fs_err[0] = 0;
    r.exists = true;
    r.is_dir = S_ISDIR(st.st_mode);
    r.size = (int64_t)st.st_size;
#ifdef __APPLE__
    r.modified = (double)st.st_mtimespec.tv_sec + st.st_mtimespec.tv_nsec / 1e9;
#else
    r.modified = (double)st.st_mtim.tv_sec + st.st_mtim.tv_nsec / 1e9;
#endif
    return r;
}

// fs.open / fs.create: files read a line at a time, or written piece by piece. A File is a
// handle into this table; the program's end writes out and closes whatever is still open.
// Files are buffered here, over read(2) and write(2), not with stdio: fread keeps reading
// until it has all it was asked for (so read_some on a pipe waited for max bytes), and
// stdio's per-call locking made put and small reads 3-4x slower. The table's lock takes
// stdio's place: tasks on several threads may share a File.
#define TERN_FILE_BUF 65536
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
typedef struct {
    int fd;
    bool used, writing;
    int lock;
    char *buf;
    int32_t pos, len;         // reading: the unread bytes are buf[pos..len]; writing: buf[..len] waits
} tern_file;
#define TERN_FILES 4096
static tern_file tern_files[TERN_FILES];
static int tern_files_lock;
__attribute__((noinline, cold)) static void tern_spin_wait(int *l) {
    for (int i = 0; __atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE); i++) {
        if (i < 64) TERN_RELAX(); else sched_yield();
    }
}
static inline void tern_spin_lock(int *l) {
    if (TERN_UNLIKELY(__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE))) tern_spin_wait(l);
}
static inline void tern_spin_unlock(int *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }
static bool tern_write_all(int fd, const char *p, size_t n) {
    while (n > 0) {
        ssize_t k = write(fd, p, n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return false;
        p += k; n -= (size_t)k;
    }
    return true;
}
static bool tern_file_drain(tern_file *f) {         // (writing, under its lock)
    bool ok = tern_write_all(f->fd, f->buf, (size_t)f->len);
    f->len = 0;
    return ok;
}
static void tern_files_at_exit(void) {
    for (int i = 0; i < TERN_FILES; i++)
        if (tern_files[i].used && tern_files[i].writing && tern_files[i].len) tern_file_drain(&tern_files[i]);
}
static int64_t tern_fs_open(const Str_t *path, int64_t mode) {    // 0 read, 1 write (truncate), 2 append
    static bool hooked;
    char *p = tern_cstr(path);
    int flags = mode == 0 ? O_RDONLY : O_WRONLY | O_CREAT | (mode == 1 ? O_TRUNC : O_APPEND);
    int fd = -1, std_fd = -1;
#ifndef __wasm__
    // (Linux can't open /dev/stdin when it's a socket, as Node gives a child: duplicate the fd)
    if (strcmp(p, "/dev/stdin") == 0) std_fd = 0;
    else if (strcmp(p, "/dev/stdout") == 0) std_fd = 1;
    else if (strcmp(p, "/dev/stderr") == 0) std_fd = 2;
    if (std_fd >= 0) fd = fcntl(std_fd, F_DUPFD_CLOEXEC, 0);
    else
#endif
    do fd = open(p, flags | O_CLOEXEC, 0666); while (fd < 0 && errno == EINTR);
    if (fd < 0) { tern_fs_fail(mode == 0 ? "can't open" : "can't create", p); free(p); return -1; }
    free(p);
    tern_spin_lock(&tern_files_lock);
    int64_t id = -1;
    for (int i = 0; i < TERN_FILES; i++)
        if (!tern_files[i].used) { tern_files[i] = (tern_file){ fd, true, mode != 0, 0, NULL, 0, 0 }; id = i; break; }
    if (mode != 0 && !hooked) { hooked = true; atexit(tern_files_at_exit); }
    tern_spin_unlock(&tern_files_lock);
    if (id < 0) { close(fd); errno = EMFILE; tern_fs_fail("can't open", "(too many open files)"); return -1; }
    tern_fs_err[0] = 0;
    return id;
}
// the file, locked
static inline tern_file *tern_file_get(int64_t id, int line) {
    if (id < 0 || id >= TERN_FILES || !tern_files[id].used) tern_panic(line, "used a file that isn't open (check f.ok() after fs.open)");
    tern_file *f = &tern_files[id];
    tern_spin_lock(&f->lock);
    if (TERN_UNLIKELY(!f->used)) { tern_spin_unlock(&f->lock); tern_panic(line, "used a file that isn't open (it was closed)"); }
    if (!f->buf && !(f->buf = (char *)malloc(TERN_FILE_BUF))) tern_oom();
    return f;
}
// one read(2) into the empty buffer; false at the end (or on an error, or for a file opened
// for writing). The end doesn't stick: a file another writer is appending to (a log being
// tailed) yields the new data on the next read.
static bool tern_file_fill(tern_file *f) {
    if (f->writing) return false;
    ssize_t n;
    do n = read(f->fd, f->buf, TERN_FILE_BUF); while (n < 0 && errno == EINTR);
    f->pos = 0;
    f->len = n > 0 ? (int32_t)n : 0;
    return n > 0;
}
// the next line with its "\n" ("" at the end of the file; the last line may lack "\n")
static Str_t *tern_file_read_line(int64_t id, int line) {
    tern_file *f = tern_file_get(id, line);
    Str_t *out = TERN_EMPTY_STR;
    for (;;) {
        if (f->pos == f->len && !tern_file_fill(f)) break;
        char *s = f->buf + f->pos, *nl = (char *)memchr(s, '\n', (size_t)(f->len - f->pos));
        int32_t n = nl ? (int32_t)(nl - s) + 1 : f->len - f->pos;
        f->pos += n;
        if (nl && !out->len) { out = str_from(s, n); break; }   // (the usual case: the whole line was buffered)
        str_append_raw(&out, s, n);
        if (nl) break;
    }
    tern_spin_unlock(&f->lock);
    return out;
}
// up to max bytes: what's buffered, else what one read(2) gets ("" at the end)
static Str_t *tern_file_read(int64_t id, int64_t max, int line) {
    tern_file *f = tern_file_get(id, line);
    Str_t *s = TERN_EMPTY_STR;
    if (max <= 0 || f->writing) {
    } else if (f->pos == f->len && max >= TERN_FILE_BUF) {    // a big piece: read straight into the string
        s = str_new(max);
        ssize_t n;
        do n = read(f->fd, s->data, (size_t)max); while (n < 0 && errno == EINTR);
        if (n <= 0) {
            rl_s(s);
            s = TERN_EMPTY_STR;
        } else if (n < max / 2) {                   // a short read: don't keep max bytes for it
            Str_t *t = str_from(s->data, (int64_t)n);
            rl_s(s);
            s = t;
        } else {
            s->len = (uint32_t)n;
        }
    } else if (f->pos < f->len || tern_file_fill(f)) {
        int32_t n = f->len - f->pos < max ? f->len - f->pos : (int32_t)max;
        s = str_from(f->buf + f->pos, n);
        f->pos += n;
    }
    tern_spin_unlock(&f->lock);
    return s;
}
// f.read_at(off, n): n bytes at offset off (fewer at the end of the file, "" past it), with
// pread(2): the position read_line / read_some use doesn't move, and tasks may share the file
static Str_t *tern_file_read_at(int64_t id, int64_t off, int64_t n, int line) {
    tern_file *f = tern_file_get(id, line);
    int fd = f->fd;
    tern_spin_unlock(&f->lock);
    if (n <= 0 || off < 0) return TERN_EMPTY_STR;
    if (n > (int64_t)UINT32_MAX) tern_panic(line, "f.read_at: over 4 GB in one string");
    Str_t *s = str_new(n);
    int64_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, s->data + got, (size_t)(n - got), (off_t)(off + got));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += r;
    }
    if (got == 0) { rl_s(s); return TERN_EMPTY_STR; }
    if (got < n / 2) { Str_t *t = str_from(s->data, got); rl_s(s); return t; }
    s->len = (uint32_t)got;
    return s;
}
static bool tern_file_write(int64_t id, const Str_t *data, int line) {
    tern_file *f = tern_file_get(id, line);
    bool ok = f->writing;
    int64_t n = data->len;
    if (!ok) {
        errno = EBADF;
    } else if (n <= TERN_FILE_BUF - f->len) {
        memcpy(f->buf + f->len, data->data, (size_t)n);
        f->len += (int32_t)n;
    } else {
        ok = tern_file_drain(f);
        if (ok && n >= TERN_FILE_BUF) ok = tern_write_all(f->fd, data->data, (size_t)n);
        else if (ok) { memcpy(f->buf, data->data, (size_t)n); f->len = (int32_t)n; }
    }
    tern_spin_unlock(&f->lock);
    if (!ok) snprintf(tern_fs_err, sizeof tern_fs_err, "can't write: %s", f->writing ? strerror(errno) : "the file was opened for reading");
    else tern_fs_err[0] = 0;
    return ok;
}
// what's been put so far reaches the file (a reader, or a crash, sees it)
static bool tern_file_flush(int64_t id, int line) {
    tern_file *f = tern_file_get(id, line);
    bool ok = !f->writing || tern_file_drain(f);
    tern_spin_unlock(&f->lock);
    if (!ok) snprintf(tern_fs_err, sizeof tern_fs_err, "can't write: %s", strerror(errno)); else tern_fs_err[0] = 0;
    return ok;
}
static bool tern_file_close(int64_t id) {
    if (id < 0 || id >= TERN_FILES || !tern_files[id].used) return false;
    tern_file *f = &tern_files[id];
    tern_spin_lock(&f->lock);
    if (!f->used) { tern_spin_unlock(&f->lock); return false; }
    bool ok = !f->writing || !f->len || tern_file_drain(f);
    ok = close(f->fd) == 0 && ok;
    free(f->buf);
    f->buf = NULL;
    f->used = false;
    tern_spin_unlock(&f->lock);
    if (!ok) snprintf(tern_fs_err, sizeof tern_fs_err, "can't close: %s", strerror(errno)); else tern_fs_err[0] = 0;
    return ok;
}

// ---- os.run: a subprocess, its exit status and everything it printed. From a task it runs on
// the blocking-thread pool, so only the task waits. PATH is searched for cmd.
#ifdef __APPLE__
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#define TERN_NO_SPAWN "process spawning isn't available on iOS"    // apps can't start processes
#endif
#endif
#ifdef _WIN32
static inline void tern_raise_nofile(void) {}        // (sockets aren't limited, and files stop at 8192)
#elif !defined(__wasm__)
#if defined(__ANDROID__) && __ANDROID_API__ < 34
#define TERN_NO_POSIX_SPAWN 1         // bionic has posix_spawn from API 28, its addchdir from 34: fork + exec
#else
#include <spawn.h>
#endif
#include <poll.h>
#include <sys/wait.h>
#include <sys/resource.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
extern char **environ;

// Open files: a program starts with the soft limit (256 on macOS), which a busy server runs
// past; like Go, raise it to the hard limit. Children get the old one back (tern_vspawn on
// Linux, fork on Android). On macOS, where posix_spawn can't set it, they inherit the raised
// one: fork would cost ~50% more per spawn, and the limit there stops at
// kern.maxfilesperproc (~90k), not Linux's 1M. Only for programs: a library leaves its
// host's limit alone.
static struct rlimit tern_nofile0;
static bool tern_nofile_raised;
static void tern_raise_nofile(void) {
    struct rlimit r;
    if (!tern_argv || getrlimit(RLIMIT_NOFILE, &r) != 0) return;
    rlim_t want = r.rlim_max < (1 << 20) ? r.rlim_max : (1 << 20);   // the fd tables (async.h, web.h, tls.h) end there
#ifdef __APPLE__
    int n; size_t len = sizeof n;        // macOS refuses more than this (and RLIM_INFINITY)
    if (sysctlbyname("kern.maxfilesperproc", &n, &len, NULL, 0) == 0 && n > 0 && want > (rlim_t)n) want = (rlim_t)n;
#endif
    if (r.rlim_cur >= want) return;
    struct rlimit nr = { want, r.rlim_max };
    if (setrlimit(RLIMIT_NOFILE, &nr) != 0) {
#ifdef OPEN_MAX
        nr.rlim_cur = OPEN_MAX;          // older macOS: no more than this
        if (r.rlim_cur >= OPEN_MAX || setrlimit(RLIMIT_NOFILE, &nr) != 0) return;
#else
        return;
#endif
    }
    tern_nofile0 = r;
    tern_nofile_raised = true;
}
static inline void tern_child_nofile(void) {   // in a forked child: async-signal-safe
    if (tern_nofile_raised) setrlimit(RLIMIT_NOFILE, &tern_nofile0);
}
#if defined(__linux__) && !defined(TERN_NO_POSIX_SPAWN)
#define TERN_VSPAWN 1
// Linux: start a child the way glibc's posix_spawn does (vfork: it borrows this process's
// memory until it execs, so it costs the same however big the heap is), but give it back
// the open-file limit the program started with, which posix_spawn has no attribute for.
// Raised, it's 1M on Linux, and programs that close every possible fd when they start (or
// size a table by it) slow down with it. Until the exec the child runs on this thread's
// stack with every signal blocked; a handler of ours must never run there, so caught
// signals go back to their defaults before the mask does. fd[i] becomes the child's fd i;
// a failure's errno is returned (the child writes it into r, which it shares with us).
typedef struct { int fd[3]; const char *dir; bool pgroup; char *const *argv; char *const *envp; volatile int err; } tern_vspawn_req;
static int tern_vspawn(pid_t *pid, tern_vspawn_req *r) {
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &old);
    r->err = 0;
    pid_t p = vfork();
    if (p == 0) {
        for (int s = 1; s < _NSIG; s++) {
            struct sigaction sa;
            if (sigaction(s, NULL, &sa) == 0 && sa.sa_handler != SIG_IGN && sa.sa_handler != SIG_DFL) {
                sa.sa_handler = SIG_DFL;
                sa.sa_flags = 0;
                sigemptyset(&sa.sa_mask);
                sigaction(s, &sa, NULL);
            }
        }
        sigprocmask(SIG_SETMASK, &old, NULL);
        tern_child_nofile();
        if (r->pgroup) setpgid(0, 0);
        for (int i = 0; i < 3; i++) {
            if (r->fd[i] == i) fcntl(i, F_SETFD, 0);          // (keep it open across the exec)
            else if (dup2(r->fd[i], i) < 0) goto fail;
        }
        if (r->dir && chdir(r->dir) != 0) goto fail;
        execvpe(r->argv[0], r->argv, r->envp);
    fail:
        r->err = errno;
        _exit(127);
    }
    int e = p < 0 ? errno : r->err;
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (p > 0 && e) { int st; waitpid(p, &st, 0); }
    else if (p > 0) *pid = p;
    return e;
}
#endif
#else
static inline void tern_raise_nofile(void) {}
#endif
typedef struct { int64_t status; Str_t *out, *err; } tern_proc;
typedef struct {
    char **argv;
    const char *input; size_t input_len;
    char *out, *err; size_t outn, errn;
    int status;
    char why[200];
} tern_run_job;
static void tern_buf_add(char **b, size_t *n, const char *p, size_t k) {
    char *nb = (char *)realloc(*b, *n + k + 1);
    if (!nb) tern_oom();
    memcpy(nb + *n, p, k);
    *b = nb; *n += k;
}
#ifdef _WIN32
// (pipes can't be polled here: a thread each writes the input and reads stderr)
typedef struct { int fd; const char *in; size_t n; char *out; size_t outn; } tern_run_io;
static void *tern_run_feed(void *a) {
    tern_run_io *x = (tern_run_io *)a;
    while (x->n > 0) {
        ssize_t w = write(x->fd, x->in, x->n);
        if (w <= 0) break;               // it stopped reading
        x->in += w; x->n -= (size_t)w;
    }
    close(x->fd);
    return NULL;
}
static void *tern_run_drain(void *a) {
    tern_run_io *x = (tern_run_io *)a;
    char buf[16384];
    ssize_t r;
    while ((r = read(x->fd, buf, sizeof buf)) > 0) tern_buf_add(&x->out, &x->outn, buf, (size_t)r);
    close(x->fd);
    return NULL;
}
#endif
static void tern_run_do(tern_run_job *j) {
#ifdef _WIN32
    int p[6] = { -1, -1, -1, -1, -1, -1 }, pid = 0, st = 0;
    int rc = pipe(p) || pipe(p + 2) || pipe(p + 4) ? errno : tern_w_spawn(&pid, j->argv, environ, NULL, p[0], p[3], p[5], false);
    if (p[0] >= 0) close(p[0]);
    if (p[3] >= 0) close(p[3]);
    if (p[5] >= 0) close(p[5]);
    if (rc != 0) {
        if (p[1] >= 0) close(p[1]);
        if (p[2] >= 0) close(p[2]);
        if (p[4] >= 0) close(p[4]);
        j->status = -1;
        snprintf(j->why, sizeof j->why, "os.run: can't run %s: %s", j->argv[0], strerror(rc));
        return;
    }
    tern_run_io in = { p[1], j->input, j->input_len }, out = { p[2] }, err = { p[4] };
    pthread_t ti = 0, te = 0;
    if (!j->input_len) close(p[1]);
    else if (pthread_create(&ti, NULL, tern_run_feed, &in)) tern_run_feed(&in);
    bool own = pthread_create(&te, NULL, tern_run_drain, &err) == 0;
    tern_run_drain(&out);
    if (own) pthread_join(te, NULL); else tern_run_drain(&err);
    if (ti) pthread_join(ti, NULL);
    j->out = out.out; j->outn = out.outn;
    j->err = err.out; j->errn = err.outn;
    waitpid(pid, &st, 0);
    j->status = WEXITSTATUS(st);
#elif defined(__wasm__)
    j->status = -1;
    snprintf(j->why, sizeof j->why, "os.run: no subprocesses on wasm");
#elif defined(TERN_NO_SPAWN)
    j->status = -1;
    snprintf(j->why, sizeof j->why, "os.run: %s", TERN_NO_SPAWN);
#else
    // the pipes must not leak into other children started meanwhile (another task's os.run):
    // a leaked write end keeps a reader from ever seeing the end of its input
    int in[2], out[2], err[2];
#if defined(__linux__)
    if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC) || pipe2(err, O_CLOEXEC)) {
#else
    if (pipe(in) || pipe(out) || pipe(err)) {
#endif
        j->status = -1; snprintf(j->why, sizeof j->why, "os.run: %s", strerror(errno)); return;
    }
    int all[6] = { in[0], in[1], out[0], out[1], err[0], err[1] };
    for (int i = 0; i < 6; i++) fcntl(all[i], F_SETFD, FD_CLOEXEC);
#ifdef TERN_NO_POSIX_SPAWN
    int ep[2];                        // exec's errno comes back through this (closed by a good exec)
    if (pipe(ep)) { j->status = -1; snprintf(j->why, sizeof j->why, "os.run: %s", strerror(errno)); return; }
    fcntl(ep[0], F_SETFD, FD_CLOEXEC); fcntl(ep[1], F_SETFD, FD_CLOEXEC);
    pid_t pid = fork();
    if (pid == 0) {                   // the child: only async-signal-safe calls until exec
        tern_child_nofile();
        dup2(in[0], 0); dup2(out[1], 1); dup2(err[1], 2);
        execvp(j->argv[0], j->argv);
        int e = errno;
        (void)!write(ep[1], &e, sizeof e);
        _exit(127);
    }
    close(ep[1]);
    int rc = 0;
    if (pid < 0) rc = errno;
    else if (read(ep[0], &rc, sizeof rc) != sizeof rc) rc = 0;
    close(ep[0]);
    if (rc && pid > 0) { int st; waitpid(pid, &st, 0); }
#elif defined(TERN_VSPAWN)
    tern_vspawn_req req = { { in[0], out[1], err[1] }, NULL, false, j->argv, environ, 0 };
    pid_t pid = -1;
    int rc = tern_vspawn(&pid, &req);                   // (the other pipe ends are close-on-exec)
#else
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in[0], 0);
    posix_spawn_file_actions_adddup2(&fa, out[1], 1);
    posix_spawn_file_actions_adddup2(&fa, err[1], 2);
    for (int i = 0; i < 6; i++) if (all[i] > 2) posix_spawn_file_actions_addclose(&fa, all[i]);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);     // macOS: only 0, 1, 2 go to the child
#endif
    pid_t pid;
    int rc = posix_spawnp(&pid, j->argv[0], &fa, &attr, j->argv, environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
#endif
    close(in[0]); close(out[1]); close(err[1]);
    if (rc != 0) {
        close(in[1]); close(out[0]); close(err[0]);
        j->status = -1;
        snprintf(j->why, sizeof j->why, "os.run: can't run %s: %s", j->argv[0], strerror(rc));
        return;
    }
    signal(SIGPIPE, SIG_IGN);
    fcntl(in[1], F_SETFL, O_NONBLOCK);
    size_t sent = 0;
    if (j->input_len == 0) { close(in[1]); in[1] = -1; }
    struct pollfd p[3];
    int open_out = 1, open_err = 1;
    char buf[65536];
    while (open_out || open_err || in[1] >= 0) {
        int np = 0, io = -1, ie = -1, ii = -1;
        if (open_out) { p[np] = (struct pollfd){ out[0], POLLIN, 0 }; io = np++; }
        if (open_err) { p[np] = (struct pollfd){ err[0], POLLIN, 0 }; ie = np++; }
        if (in[1] >= 0) { p[np] = (struct pollfd){ in[1], POLLOUT, 0 }; ii = np++; }
        if (poll(p, np, -1) < 0) { if (errno == EINTR) continue; break; }
        if (io >= 0 && p[io].revents) { ssize_t r = read(out[0], buf, sizeof buf); if (r > 0) tern_buf_add(&j->out, &j->outn, buf, (size_t)r); else open_out = 0; }
        if (ie >= 0 && p[ie].revents) { ssize_t r = read(err[0], buf, sizeof buf); if (r > 0) tern_buf_add(&j->err, &j->errn, buf, (size_t)r); else open_err = 0; }
        if (ii >= 0 && p[ii].revents) {
            ssize_t w = write(in[1], j->input + sent, j->input_len - sent);
            if (w > 0) sent += (size_t)w;
            if (w < 0 && errno != EAGAIN && errno != EINTR) sent = j->input_len;       // it stopped reading
            if (sent >= j->input_len) { close(in[1]); in[1] = -1; }
        }
    }
    if (in[1] >= 0) close(in[1]);
    close(out[0]); close(err[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    j->status = WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : -1;
#endif
}
#ifdef TERN_WITH_ASYNC
static void tern_blocking(tern_fnv *f, void (*run)(tern_fnv *, void *), void *out, size_t size, int line);
static void tern_run_thunk(tern_fnv *f, void *out) { (void)out; tern_run_do((tern_run_job *)(void *)f); }
#endif
// -> status (-1: couldn't run it; err then says why), stdout, stderr
static tern_proc tern_os_run(const Str_t *cmd, const StrArr_t *args, const Str_t *input) {
    tern_run_job *j = (tern_run_job *)calloc(1, sizeof *j);
    if (!j) tern_oom();
    j->argv = (char **)calloc((size_t)args->len + 2, sizeof(char *));
    j->argv[0] = tern_cstr(cmd);
    for (uint32_t i = 0; i < args->len; i++) j->argv[i + 1] = tern_cstr((Str_t *)tern_dec(args->data[i]));
    j->input = input->data;
    j->input_len = input->len;
#ifdef TERN_WITH_ASYNC
    tern_blocking((tern_fnv *)(void *)j, tern_run_thunk, NULL, 0, 0);
#else
    tern_run_do(j);
#endif
    tern_proc r = { j->status, TERN_EMPTY_STR, TERN_EMPTY_STR };
    if (j->out) r.out = str_from(j->out, (int64_t)j->outn);
    if (j->status == -1 && j->why[0]) r.err = str_from(j->why, (int64_t)strlen(j->why));
    else if (j->err) r.err = str_from(j->err, (int64_t)j->errn);
    for (uint32_t i = 0; i <= args->len; i++) free(j->argv[i]);
    free(j->argv); free(j->out); free(j->err); free(j);
    return r;
}

// ---- stdin: os.read_line() (with its "\n"; "" at the end) and os.read_all(). From a task,
// the task waits for input to arrive; the thread keeps running the others.
#ifdef TERN_WITH_ASYNC
static bool tern_fd_wait(int fd, bool want_write, int64_t timeout_ms);
#endif
// read(2) on a pipe or a terminal, where only the task waits: the poller watches such an fd, or on
// Windows, which can't poll one, a thread of the blocking pool reads it.
#if defined(_WIN32) && defined(TERN_WITH_ASYNC)
static void tern_blocking(tern_fnv *f, void (*run)(tern_fnv *, void *), void *out, size_t size, int line);
typedef struct { int fd; bool wr; void *p; size_t n; ssize_t r; int e; } tern_w_io;
static void tern_w_io_run(tern_fnv *f, void *out) {
    (void)out;
    tern_w_io *x = (tern_w_io *)(void *)f;
    x->r = x->wr ? write(x->fd, x->p, x->n) : read(x->fd, x->p, x->n);
    x->e = errno;
}
static ssize_t tern_w_io_wait(int fd, bool wr, const void *p, size_t n) {
    struct pollfd pf = { (SOCKET)fd, POLLIN, 0 };
    if (!wr && GetFileType(tern_w_handle(fd)) == FILE_TYPE_PIPE && poll(&pf, 1, 0) > 0) return read(fd, (void *)p, n);
    // (malloc'd: a waiting task's own frames may be copied off its stack)
    tern_w_io *x = (tern_w_io *)calloc(1, sizeof *x);
    if (!x) tern_oom();
    *x = (tern_w_io){ fd, wr, (void *)p, n, 0, 0 };
    tern_blocking((tern_fnv *)(void *)x, tern_w_io_run, NULL, 0, 0);
    ssize_t r = x->r;
    errno = x->e;
    free(x);
    return r;
}
#define TERN_READ_WAIT(fd, p, n) tern_w_io_wait(fd, false, p, n)
#define TERN_WRITE_WAIT(fd, p, n) tern_w_io_wait(fd, true, p, n)
#else
#define TERN_READ_WAIT(fd, p, n) read(fd, p, n)
#define TERN_WRITE_WAIT(fd, p, n) write(fd, p, n)
#endif
static char *tern_stdin_buf;
static size_t tern_stdin_len, tern_stdin_off, tern_stdin_cap;
static bool tern_stdin_eof;
static bool tern_stdin_fill(void) {
    if (tern_stdin_eof) return false;
    if (tern_stdin_off > 0) {
        memmove(tern_stdin_buf, tern_stdin_buf + tern_stdin_off, tern_stdin_len - tern_stdin_off);
        tern_stdin_len -= tern_stdin_off; tern_stdin_off = 0;
    }
    if (tern_stdin_cap - tern_stdin_len < 4096) {
        tern_stdin_cap = tern_stdin_cap ? tern_stdin_cap * 2 : 65536;
        tern_stdin_buf = (char *)realloc(tern_stdin_buf, tern_stdin_cap);
        if (!tern_stdin_buf) tern_oom();
    }
#if defined(TERN_WITH_ASYNC) && !defined(__wasm__) && !defined(_WIN32)
    struct pollfd pf = { 0, POLLIN, 0 };
    if (poll(&pf, 1, 0) == 0) tern_fd_wait(0, false, -1);
#endif
    ssize_t r;
    do r = TERN_READ_WAIT(0, tern_stdin_buf + tern_stdin_len, tern_stdin_cap - tern_stdin_len); while (r < 0 && errno == EINTR);
    if (r <= 0) { tern_stdin_eof = true; return false; }
    tern_stdin_len += (size_t)r;
    return true;
}
static Str_t *tern_os_read_line(void) {
    size_t scanned = tern_stdin_off;
    for (;;) {
        char *nl = (char *)memchr(tern_stdin_buf + scanned, '\n', tern_stdin_len - scanned);
        if (nl) {
            size_t n = (size_t)(nl + 1 - (tern_stdin_buf + tern_stdin_off));
            Str_t *s = str_from(tern_stdin_buf + tern_stdin_off, (int64_t)n);
            tern_stdin_off += n;
            return s;
        }
        scanned = tern_stdin_len - tern_stdin_off;
        if (!tern_stdin_fill()) {
            Str_t *s = str_from(tern_stdin_buf + tern_stdin_off, (int64_t)(tern_stdin_len - tern_stdin_off));
            tern_stdin_off = tern_stdin_len;
            return s;
        }
        scanned += tern_stdin_off;          // (fill moved the unread bytes to the front)
    }
}
static Str_t *tern_os_read_all(void) {
    while (tern_stdin_fill()) {}
    Str_t *s = str_from(tern_stdin_buf ? tern_stdin_buf + tern_stdin_off : "", (int64_t)(tern_stdin_len - tern_stdin_off));
    tern_stdin_off = tern_stdin_len;
    return s;
}

// os.flush(): write out buffered stdout now (print stays fully buffered when stdout isn't a
// terminal); os.cpu_count(): the cores this process may use (Linux: its affinity mask, so
// a container's --cpuset-cpus counts); os.load_avg(): the 1-minute load average (-1.0 where
// the system doesn't report one)
static void tern_os_flush(void) { fflush(stdout); }
static int64_t tern_os_cpu_count(void) {
#ifdef __wasm__
    const char *s = getenv("TERN_THREADS");
    long n = s ? atol(s) : 1;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
#ifdef __linux__
    cpu_set_t cpus;
    if (sched_getaffinity(0, sizeof cpus, &cpus) == 0 && CPU_COUNT(&cpus) > 0) n = CPU_COUNT(&cpus);
#endif
#endif
    return n < 1 ? 1 : n;
}
static double tern_os_load_avg(void) {
#if defined(__wasm__) || defined(_WIN32) || (defined(__ANDROID__) && __ANDROID_API__ < 29)
    return -1.0;
#else
    double l[1];
    return getloadavg(l, 1) == 1 ? l[0] : -1.0;
#endif
}
// os.getpid(): this process's id; os.executable(): the running program's absolute path,
// symlinks resolved ("" where the system can't say)
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
static int64_t tern_os_getpid(void) {
#ifdef __wasm__
    return 0;
#else
    return (int64_t)getpid();
#endif
}
// os.name()
#if defined(_WIN32)
#define TERN_OS_NAME "windows"
#elif defined(__ANDROID__)
#define TERN_OS_NAME "android"
#elif defined(__linux__)
#define TERN_OS_NAME "linux"
#elif defined(__wasm__)
#define TERN_OS_NAME "wasm"
#elif defined(__APPLE__) && defined(__ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__)
#define TERN_OS_NAME "ios"
#elif defined(__APPLE__)
#define TERN_OS_NAME "macos"
#else
#define TERN_OS_NAME "unix"
#endif
static Str_t *tern_os_name(void) { return str_from(TERN_OS_NAME, (int64_t)sizeof TERN_OS_NAME - 1); }
static Str_t *tern_os_executable(void) {
#if defined(__APPLE__)
    char buf[PATH_MAX], real[PATH_MAX];
    uint32_t n = sizeof buf;
    if (_NSGetExecutablePath(buf, &n) != 0) return TERN_EMPTY_STR;
    const char *p = realpath(buf, real) ? real : buf;
    return str_from(p, (int64_t)strlen(p));
#elif defined(_WIN32)
    wchar_t w[4096];
    DWORD n = GetModuleFileNameW(NULL, w, 4096);
    if (!n || n >= 4096) return TERN_EMPTY_STR;
    char *p = tern_w_plain(w), *r = realpath(p, NULL);
    const char *q = r ? r : p;
    Str_t *s = str_from(q, (int64_t)strlen(q));
    free(r); free(p);
    return s;
#elif defined(__linux__)
    char buf[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    return n > 0 ? str_from(buf, (int64_t)n) : TERN_EMPTY_STR;
#else
    return TERN_EMPTY_STR;
#endif
}
