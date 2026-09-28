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
static inline const char *tern_cstr_view(const Str_t *s, char **copy) {
    if (s->rc == -1 || str_cap(s) > (int64_t)s->len) {
        __atomic_store_n((char *)&s->data[s->len], 0, __ATOMIC_RELAXED);
        *copy = NULL;
        return s->data;
    }
    return *copy = tern_cstr(s);
}
// fs.error(): why the last fs call on this thread failed ("" after a success)
static __thread char tern_fs_err[300];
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
#ifndef __wasm__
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
// handle into this table; the program's end closes whatever is still open.
typedef struct { FILE *f; bool writing; } tern_file;
#define TERN_FILES 4096
static tern_file tern_files[TERN_FILES];
static int tern_files_lock;
static int64_t tern_fs_open(const Str_t *path, int64_t mode) {    // 0 read, 1 write (truncate), 2 append
    char *p = tern_cstr(path);
    FILE *f = fopen(p, mode == 0 ? "rb" : mode == 1 ? "wb" : "ab");
    if (!f) { tern_fs_fail(mode == 0 ? "can't open" : "can't create", p); free(p); return -1; }
    free(p);
    while (__atomic_exchange_n(&tern_files_lock, 1, __ATOMIC_ACQUIRE)) sched_yield();
    int64_t id = -1;
    for (int i = 0; i < TERN_FILES; i++) if (!tern_files[i].f) { tern_files[i].f = f; tern_files[i].writing = mode != 0; id = i; break; }
    __atomic_store_n(&tern_files_lock, 0, __ATOMIC_RELEASE);
    if (id < 0) { fclose(f); errno = EMFILE; tern_fs_fail("can't open", "(too many open files)"); return -1; }
    tern_fs_err[0] = 0;
    return id;
}
static FILE *tern_file_get(int64_t id, int line) {
    if (id < 0 || id >= TERN_FILES || !tern_files[id].f) tern_panic(line, "used a file that isn't open (check f.ok() after fs.open)");
    return tern_files[id].f;
}
// the next line with its "\n" ("" at the end of the file; the last line may lack "\n")
static Str_t *tern_file_read_line(int64_t id, int line) {
    FILE *f = tern_file_get(id, line);
    Str_t *out = TERN_EMPTY_STR;
    char buf[4096];
    while (fgets(buf, sizeof buf, f)) {
        size_t n = strlen(buf);
        str_append_raw(&out, buf, (int64_t)n);
        if (n && buf[n - 1] == '\n') break;
    }
    return out;
}
static Str_t *tern_file_read(int64_t id, int64_t max, int line) {       // up to max bytes ("" at the end)
    FILE *f = tern_file_get(id, line);
    if (max <= 0) return TERN_EMPTY_STR;
    Str_t *s = str_new(max);
    size_t n = fread(s->data, 1, (size_t)max, f);
    if (n == 0) { rl_s(s); return TERN_EMPTY_STR; }
    s->len = (uint32_t)n;
    return s;
}
static bool tern_file_write(int64_t id, const Str_t *data, int line) {
    FILE *f = tern_file_get(id, line);
    bool ok = fwrite(data->data, 1, data->len, f) == data->len;
    if (!ok) snprintf(tern_fs_err, sizeof tern_fs_err, "can't write: %s", strerror(errno)); else tern_fs_err[0] = 0;
    return ok;
}
static bool tern_file_close(int64_t id) {
    if (id < 0 || id >= TERN_FILES || !tern_files[id].f) return false;
    FILE *f = tern_files[id].f;
    tern_files[id].f = NULL;
    bool ok = fclose(f) == 0;
    if (!ok) snprintf(tern_fs_err, sizeof tern_fs_err, "can't close: %s", strerror(errno)); else tern_fs_err[0] = 0;
    return ok;
}

// ---- os.run: a subprocess, its exit status and everything it printed. From a task it runs on
// the blocking-thread pool, so only the task waits. PATH is searched for cmd.
#ifndef __wasm__
#if defined(__ANDROID__) && __ANDROID_API__ < 28
#define TERN_NO_POSIX_SPAWN 1         // bionic has posix_spawn from API 28: fork + exec instead
#else
#include <spawn.h>
#endif
#include <poll.h>
#include <sys/wait.h>
extern char **environ;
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
static void tern_run_do(tern_run_job *j) {
#ifdef __wasm__
    j->status = -1;
    snprintf(j->why, sizeof j->why, "os.run: no subprocesses on wasm");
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
#if defined(TERN_WITH_ASYNC) && !defined(__wasm__)
    struct pollfd pf = { 0, POLLIN, 0 };
    if (poll(&pf, 1, 0) == 0) tern_fd_wait(0, false, -1);
#endif
    ssize_t r;
    do r = read(0, tern_stdin_buf + tern_stdin_len, tern_stdin_cap - tern_stdin_len); while (r < 0 && errno == EINTR);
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
#if defined(__wasm__) || (defined(__ANDROID__) && __ANDROID_API__ < 29)
    return -1.0;
#else
    double l[1];
    return getloadavg(l, 1) == 1 ? l[0] : -1.0;
#endif
}
