// Tern runtime: child processes that keep running (os.spawn), the working directory and
// environment (os.cwd, os.chdir, os.setenv), and the fs helpers built on directory walks
// (fs.temp_dir, fs.copy, fs.remove_all). os.run (run to completion) is in std.h.
//
// A child gets its own process group, so p.kill(sig) also reaches the processes it
// starts (a `tern run` and the program it builds, a shell pipeline). Its stdout is a pipe
// read with p.out_line() / p.out_all(); its stdin a pipe written with p.write().

#ifndef _WIN32
#include <dirent.h>
#endif

// os.error(): why the last os call on this thread failed ("" after a success)
TERN_TLS(char tern_os_err[300];)
static Str_t *tern_os_error(void) { return str_from(tern_os_err, (int64_t)strlen(tern_os_err)); }

typedef struct {
    int64_t pid;
    int in, out;                 // our ends of the child's stdin / stdout (-1: closed or not a pipe)
    char *buf; size_t len, off, cap;   // read-ahead of its stdout
    bool eof, done;
    int64_t status;
} tern_child;

static tern_child **tern_children;        // each child on its own: a pointer stays valid while its task parks
static int64_t tern_nchildren, tern_children_cap;
static pthread_mutex_t tern_children_mu = PTHREAD_MUTEX_INITIALIZER;

static tern_child *tern_child_get(int64_t id, int line) {
    pthread_mutex_lock(&tern_children_mu);
    tern_child *c = id >= 0 && id < tern_nchildren ? tern_children[id] : NULL;
    pthread_mutex_unlock(&tern_children_mu);
    if (!c) tern_panic(line, "not a running process (os.spawn failed: check p.ok())");
    return c;
}

static bool tern_mode_is(const Str_t *s, const char *c) {
    size_t n = strlen(c);
    return s->len == n && memcmp(s->data, c, n) == 0;
}

#ifndef __wasm__
// where one of the child's streams goes: "pipe", "inherit", "null", "out" (stderr only:
// into stdout), or a file path (created or emptied). -> the fd for the child, or -1 on
// error; *ours is our end of a pipe.
static int tern_child_stream(const Str_t *mode, int which, int *ours) {
    *ours = -1;
    if (tern_mode_is(mode, "inherit")) return which;
    if (tern_mode_is(mode, "null")) return open("/dev/null", which == 0 ? O_RDONLY : O_WRONLY | O_CLOEXEC);
    if (tern_mode_is(mode, "pipe")) {
        int p[2];
        if (pipe(p)) return -1;
        fcntl(p[0], F_SETFD, FD_CLOEXEC); fcntl(p[1], F_SETFD, FD_CLOEXEC);
        *ours = which == 0 ? p[1] : p[0];
        return which == 0 ? p[0] : p[1];
    }
    char *path = tern_cstr(mode);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    free(path);
    return fd;
}

// the environment for the child: ours, with each "NAME=value" of env added or replaced
static char **tern_child_env(const StrArr_t *env) {
    size_t n = 0;
    while (environ[n]) n++;
    char **e = (char **)calloc(n + env->len + 1, sizeof(char *));
    if (!e) tern_oom();
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        const char *eq = strchr(environ[i], '=');
        size_t nl = eq ? (size_t)(eq - environ[i]) : strlen(environ[i]);
        bool replaced = false;
        for (uint32_t j = 0; j < env->len; j++) {
            Str_t *s = (Str_t *)tern_dec(env->data[j]);
            if (s->len > nl && s->data[nl] == '=' && memcmp(s->data, environ[i], nl) == 0) replaced = true;
        }
        if (!replaced) e[k++] = strdup(environ[i]);
    }
    for (uint32_t j = 0; j < env->len; j++) e[k++] = tern_cstr((Str_t *)tern_dec(env->data[j]));
    return e;
}
#endif

// -> a process id for the other calls, or -1 (os.error() says why)
static int64_t tern_os_spawn(const Str_t *cmd, const StrArr_t *args, const Str_t *dir, const StrArr_t *env,
                             const Str_t *out_mode, const Str_t *err_mode) {
#ifdef __wasm__
    (void)cmd; (void)args; (void)dir; (void)env; (void)out_mode; (void)err_mode;
    snprintf(tern_os_err, sizeof tern_os_err, "os.spawn: no subprocesses on wasm");
    return -1;
#elif defined(TERN_NO_SPAWN)
    (void)cmd; (void)args; (void)dir; (void)env; (void)out_mode; (void)err_mode;
    snprintf(tern_os_err, sizeof tern_os_err, "os.spawn: %s", TERN_NO_SPAWN);
    return -1;
#else
    char **argv = (char **)calloc((size_t)args->len + 2, sizeof(char *));
    if (!argv) tern_oom();
    argv[0] = tern_cstr(cmd);
    for (uint32_t i = 0; i < args->len; i++) argv[i + 1] = tern_cstr((Str_t *)tern_dec(args->data[i]));
    char **envp = tern_child_env(env);
    char *cdir = dir->len ? tern_cstr(dir) : NULL;
    int in_ours = -1, out_ours = -1, err_ours = -1, cin = -1;
    int ip[2];                            // stdin is always a pipe (p.close_input() ends it)
    if (pipe(ip) == 0) {
        fcntl(ip[0], F_SETFD, FD_CLOEXEC); fcntl(ip[1], F_SETFD, FD_CLOEXEC);
        cin = ip[0]; in_ours = ip[1];
    }
    int cout = tern_child_stream(out_mode, 1, &out_ours);
    int cerr = tern_mode_is(err_mode, "out") ? cout : tern_child_stream(err_mode, 2, &err_ours);
    int64_t pid = -1;
    int rc = 0;
    if (cin < 0 || cout < 0 || cerr < 0) rc = errno ? errno : EINVAL;
#ifdef TERN_NO_POSIX_SPAWN
    else {
        int ep[2];                        // exec's errno comes back through this (closed by a good exec)
        if (pipe(ep)) rc = errno;
        else {
            fcntl(ep[0], F_SETFD, FD_CLOEXEC); fcntl(ep[1], F_SETFD, FD_CLOEXEC);
            pid_t p = fork();
            if (p == 0) {                 // the child: only async-signal-safe calls until exec
                setpgid(0, 0); tern_child_nofile();
                dup2(cin, 0); dup2(cout, 1); dup2(cerr, 2);
                if (cdir && chdir(cdir) != 0) { int e = errno; (void)!write(ep[1], &e, sizeof e); _exit(127); }
                environ = envp;
                execvp(argv[0], argv);
                int e = errno;
                (void)!write(ep[1], &e, sizeof e);
                _exit(127);
            }
            close(ep[1]);
            if (p < 0) rc = errno;
            else if (read(ep[0], &rc, sizeof rc) != sizeof rc) rc = 0;
            close(ep[0]);
            if (rc && p > 0) { int st; waitpid(p, &st, 0); }
            else pid = p;
        }
    }
#elif defined(_WIN32)
    else {
        int p;
        rc = tern_w_spawn(&p, argv, envp, cdir, cin, cout, cerr, true);
        if (rc == 0) pid = p;
    }
#elif defined(TERN_VSPAWN)
    else {
        tern_vspawn_req req = { { cin, cout, cerr }, cdir, true, argv, envp, 0 };
        pid_t p;
        rc = tern_vspawn(&p, &req);
        if (rc == 0) pid = p;
    }
#else
    else {
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, cin, 0);
        posix_spawn_file_actions_adddup2(&fa, cout, 1);
        posix_spawn_file_actions_adddup2(&fa, cerr, 2);
        if (cdir) posix_spawn_file_actions_addchdir_np(&fa, cdir);
        posix_spawnattr_t attr;
        posix_spawnattr_init(&attr);
        short flags = POSIX_SPAWN_SETPGROUP;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
        flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;     // macOS: only 0, 1, 2 go to the child
#endif
        posix_spawnattr_setflags(&attr, flags);
        posix_spawnattr_setpgroup(&attr, 0);
        pid_t p;
        rc = posix_spawnp(&p, argv[0], &fa, &attr, argv, envp);
        posix_spawnattr_destroy(&attr);
        posix_spawn_file_actions_destroy(&fa);
        if (rc == 0) pid = p;
    }
#endif
    if (cin > 2) close(cin);
    if (cout > 2) close(cout);
    if (cerr > 2 && cerr != cout) close(cerr);
    if (err_ours >= 0 && !tern_mode_is(err_mode, "out")) close(err_ours);   // (stderr is never read)
    if (pid < 0) {
        snprintf(tern_os_err, sizeof tern_os_err, "os.spawn: can't run %s: %s", argv[0], strerror(rc));
        if (in_ours >= 0) close(in_ours);
        if (out_ours >= 0) close(out_ours);
    }
    for (uint32_t i = 0; i <= args->len; i++) free(argv[i]);
    free(argv);
    for (size_t i = 0; envp[i]; i++) free(envp[i]);
    free(envp);
    free(cdir);
    if (pid < 0) return -1;
    signal(SIGPIPE, SIG_IGN);             // a child that stops reading must not end us
    tern_os_err[0] = 0;
    pthread_mutex_lock(&tern_children_mu);
    if (tern_nchildren == tern_children_cap) {
        tern_children_cap = tern_children_cap ? tern_children_cap * 2 : 16;
        tern_children = (tern_child **)realloc(tern_children, (size_t)tern_children_cap * sizeof *tern_children);
        if (!tern_children) tern_oom();
    }
    int64_t id = tern_nchildren++;
    tern_child *c = (tern_child *)calloc(1, sizeof *c);
    if (!c) tern_oom();
    *c = (tern_child){ .pid = pid, .in = in_ours, .out = out_ours, .status = -1 };
    tern_children[id] = c;
    pthread_mutex_unlock(&tern_children_mu);
    return id;
#endif
}

// os.call: the program gets our own stdin, stdout and stderr, in our process group (so it can read
// the terminal); while it runs a Ctrl-C is its business, as with system()
static int64_t tern_os_call(const Str_t *cmd, const StrArr_t *args) {
#if defined(__wasm__) || defined(TERN_NO_SPAWN)
    (void)cmd; (void)args;
    snprintf(tern_os_err, sizeof tern_os_err, "os.call: no subprocesses here");
    return -1;
#else
    fflush(stdout); fflush(stderr);
    char **argv = (char **)calloc((size_t)args->len + 2, sizeof(char *));
    if (!argv) tern_oom();
    argv[0] = tern_cstr(cmd);
    for (uint32_t i = 0; i < args->len; i++) argv[i + 1] = tern_cstr((Str_t *)tern_dec(args->data[i]));
    pid_t pid = -1;
    int rc = 0;
#ifdef _WIN32
    int p;
    rc = tern_w_spawn(&p, argv, environ, NULL, 0, 1, 2, false);
    if (rc == 0) pid = p;
#elif defined(TERN_NO_POSIX_SPAWN)
    pid = fork();
    if (pid == 0) { tern_child_nofile(); execvp(argv[0], argv); _exit(127); }
    if (pid < 0) rc = errno;
#elif defined(TERN_VSPAWN)
    tern_vspawn_req req = { { 0, 1, 2 }, NULL, false, argv, environ, 0 };
    rc = tern_vspawn(&pid, &req);
#else
    rc = posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ);
#endif
    if (rc != 0) snprintf(tern_os_err, sizeof tern_os_err, "os.call: can't run %s: %s", argv[0], strerror(rc));
    for (uint32_t i = 0; i <= args->len; i++) free(argv[i]);
    free(argv);
    if (rc != 0) return -1;
    tern_os_err[0] = 0;
    int st = 0;
#ifdef _WIN32
    SetConsoleCtrlHandler(NULL, TRUE);
    waitpid(pid, &st, 0);
    SetConsoleCtrlHandler(NULL, FALSE);
#else
    struct sigaction off, was_int, was_quit;
    memset(&off, 0, sizeof off);
    off.sa_handler = SIG_IGN;
    sigemptyset(&off.sa_mask);
    sigaction(SIGINT, &off, &was_int);
    sigaction(SIGQUIT, &off, &was_quit);
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    sigaction(SIGINT, &was_int, NULL);
    sigaction(SIGQUIT, &was_quit, NULL);
#endif
    return WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : -1;
#endif
}

#ifndef __wasm__
#ifdef TERN_WITH_ASYNC
static bool tern_fd_wait(int fd, bool want_write, int64_t timeout_ms);
#endif
// waits (parking only the task, in a task) until fd can be read or written
static void tern_proc_ready(int fd, bool want_write) {
#ifdef _WIN32
    (void)fd; (void)want_write;       // (TERN_READ_WAIT, TERN_WRITE_WAIT)
#else
    struct pollfd pf = { fd, (short)(want_write ? POLLOUT : POLLIN), 0 };
#ifdef TERN_WITH_ASYNC
    if (poll(&pf, 1, 0) == 0) tern_fd_wait(fd, want_write, -1);
#else
    while (poll(&pf, 1, -1) < 0 && errno == EINTR) {}
#endif
#endif
}

static bool tern_child_fill(tern_child *c) {
    if (c->eof || c->out < 0) return false;
    if (c->off > 0) {
        memmove(c->buf, c->buf + c->off, c->len - c->off);
        c->len -= c->off; c->off = 0;
    }
    if (c->cap - c->len < 4096) {
        c->cap = c->cap ? c->cap * 2 : 65536;
        c->buf = (char *)realloc(c->buf, c->cap);
        if (!c->buf) tern_oom();
    }
    tern_proc_ready(c->out, false);
    ssize_t r;
    do r = TERN_READ_WAIT(c->out, c->buf + c->len, c->cap - c->len); while (r < 0 && errno == EINTR);
    if (r <= 0) { c->eof = true; return false; }
    c->len += (size_t)r;
    return true;
}
#endif

// the next line of the child's stdout, with its "\n"; "" once it has closed it
static Str_t *tern_proc_out_line(int64_t id, int line) {
    tern_child *c = tern_child_get(id, line);
#ifdef __wasm__
    (void)c; return TERN_EMPTY_STR;
#else
    size_t scanned = c->off;
    for (;;) {
        char *nl = c->buf ? (char *)memchr(c->buf + scanned, '\n', c->len - scanned) : NULL;
        if (nl) {
            size_t n = (size_t)(nl + 1 - (c->buf + c->off));
            Str_t *s = str_from(c->buf + c->off, (int64_t)n);
            c->off += n;
            return s;
        }
        scanned = c->len - c->off;
        if (!tern_child_fill(c)) {
            Str_t *s = c->buf ? str_from(c->buf + c->off, (int64_t)(c->len - c->off)) : TERN_EMPTY_STR;
            c->off = c->len;
            return s;
        }
        scanned += c->off;
    }
#endif
}

// the next n bytes of the child's stdout (fewer once it has closed it)
static Str_t *tern_proc_out_bytes(int64_t id, int64_t n, int line) {
    tern_child *c = tern_child_get(id, line);
#ifdef __wasm__
    (void)c; (void)n; return TERN_EMPTY_STR;
#else
    while ((int64_t)(c->len - c->off) < n && tern_child_fill(c)) {}
    int64_t k = (int64_t)(c->len - c->off) < n ? (int64_t)(c->len - c->off) : n;
    if (k <= 0) return TERN_EMPTY_STR;
    Str_t *s = str_from(c->buf + c->off, k);
    c->off += (size_t)k;
    return s;
#endif
}

// the rest of the child's stdout (waits for it to close it)
static Str_t *tern_proc_out_all(int64_t id, int line) {
    tern_child *c = tern_child_get(id, line);
#ifdef __wasm__
    (void)c; return TERN_EMPTY_STR;
#else
    while (tern_child_fill(c)) {}
    Str_t *s = c->buf ? str_from(c->buf + c->off, (int64_t)(c->len - c->off)) : TERN_EMPTY_STR;
    c->off = c->len;
    return s;
#endif
}

static bool tern_proc_write(int64_t id, const Str_t *text, int line) {
    tern_child *c = tern_child_get(id, line);
#ifdef __wasm__
    (void)c; (void)text; return false;
#else
    if (c->in < 0) return false;
    size_t sent = 0;
    while (sent < text->len) {
        tern_proc_ready(c->in, true);
        ssize_t w = TERN_WRITE_WAIT(c->in, text->data + sent, text->len - sent);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;         // it closed its stdin (or exited)
        sent += (size_t)w;
    }
    return true;
#endif
}

static void tern_proc_close_input(int64_t id, int line) {
    tern_child *c = tern_child_get(id, line);
#ifndef __wasm__
    if (c->in >= 0) { close(c->in); c->in = -1; }
#else
    (void)c;
#endif
}

#ifndef __wasm__
static int64_t tern_wait_status(int st) {
    return WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : -1;
}
static void tern_child_finish(tern_child *c, int st) {
    c->done = true;
    c->status = tern_wait_status(st);
    if (c->in >= 0) { close(c->in); c->in = -1; }
}
static void tern_sleep_ms(int64_t ms) {
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}
#endif

// its exit status once it has ended (128 + n when killed by signal n), -1 while it still
// runs after ms milliseconds (ms < 0: wait as long as it takes). Checks every few ms.
static int64_t tern_proc_wait_ms(int64_t id, int64_t ms, int line) {
    tern_child *c = tern_child_get(id, line);
#ifdef __wasm__
    (void)c; (void)ms; return -1;
#else
    if (c->done) return c->status;
    int64_t waited = 0, step = 1;
    for (;;) {
        int st = 0;
        pid_t r = waitpid((pid_t)c->pid, &st, WNOHANG);
        if (r == (pid_t)c->pid) { tern_child_finish(c, st); return c->status; }
        if (r < 0 && errno != EINTR) { c->done = true; return c->status; }
        if (ms >= 0 && waited >= ms) return -1;
        tern_sleep_ms(step);
        waited += step;
        if (step < 20) step *= 2;
    }
#endif
}

static int64_t tern_proc_wait(int64_t id, int line) { return tern_proc_wait_ms(id, -1, line); }

// sends signal sig to the child's process group (the child and what it started)
static bool tern_proc_kill(int64_t id, int64_t sig, int line) {
    tern_child *c = tern_child_get(id, line);
#ifdef __wasm__
    (void)c; (void)sig; return false;
#else
    if (c->done) return false;
    if (kill(-(pid_t)c->pid, (int)sig) == 0) return true;
    return kill((pid_t)c->pid, (int)sig) == 0;
#endif
}

static int64_t tern_proc_pid(int64_t id, int line) { return tern_child_get(id, line)->pid; }

// ---- the working directory and environment

static Str_t *tern_os_cwd(void) {
    char buf[4096];
    if (!getcwd(buf, sizeof buf)) return TERN_EMPTY_STR;
    return str_from(buf, (int64_t)strlen(buf));
}
static bool tern_os_chdir(const Str_t *dir) {
    char *d = tern_cstr(dir);
    bool ok = chdir(d) == 0;
    if (!ok) snprintf(tern_os_err, sizeof tern_os_err, "can't change to %s: %s", d, strerror(errno));
    else tern_os_err[0] = 0;
    free(d);
    return ok;
}
static void tern_os_setenv(const Str_t *name, const Str_t *value) {
    char *n = tern_cstr(name), *v = tern_cstr(value);
    if (value->len) setenv(n, v, 1); else unsetenv(n);
    free(n); free(v);
}

// ---- fs helpers

// a new empty directory under $TMPDIR (or /tmp), named prefix + random letters
static Str_t *tern_fs_temp_dir(const Str_t *prefix) {
    const char *base = getenv("TMPDIR");
#ifdef _WIN32
    char tmp[1024];
    if (!base || !*base) base = getenv("TEMP");
    if (!base || !*base) base = getenv("TMP");
    if (!base || !*base) base = "C:/Windows/Temp";
    snprintf(tmp, sizeof tmp, "%s", base);
    tern_w_slashes(tmp);
    base = tmp;
#else
    if (!base || !*base) base = "/tmp";
#endif
    char *p = tern_cstr(prefix);
    char path[4096];
    snprintf(path, sizeof path, "%s%s%sXXXXXX", base, base[strlen(base) - 1] == '/' ? "" : "/", p);
    free(p);
#ifdef __wasm__
    tern_fs_fail("can't make a directory in", base);
    return TERN_EMPTY_STR;
#else
    if (!mkdtemp(path)) { tern_fs_fail("can't make a directory in", base); return TERN_EMPTY_STR; }
    tern_fs_err[0] = 0;
    return str_from(path, (int64_t)strlen(path));
#endif
}

// copies a file's bytes and permissions (a copied program stays runnable)
static bool tern_fs_copy(const Str_t *from, const Str_t *to) {
    char *a = tern_cstr(from), *b = tern_cstr(to);
    bool ok = false;
    int in = open(a, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (in < 0 || fstat(in, &st) != 0) { tern_fs_fail("can't read", a); goto done; }
    int out = open(b, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, st.st_mode & 07777);
    if (out < 0) { tern_fs_fail("can't write", b); goto done; }
    char buf[65536];
    ssize_t n;
    ok = true;
    while ((n = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)n) != n) { ok = false; break; }
    if (n < 0) ok = false;
    if (close(out) != 0) ok = false;
    if (!ok) tern_fs_fail("can't write", b); else tern_fs_err[0] = 0;
done:
    if (in >= 0) close(in);
    free(a); free(b);
    return ok;
}

// sets a file's permission bits (0o600: only the owner reads and writes); WASI has no
// permissions, so there it only checks the file exists
static bool tern_fs_chmod(const Str_t *path, int64_t mode) {
    char *p = tern_cstr(path);
#ifdef __wasi__
    struct stat st;
    bool ok = stat(p, &st) == 0;
    (void)mode;
#else
    bool ok = chmod(p, (mode_t)(mode & 07777)) == 0;
#endif
    if (!ok) tern_fs_fail("can't change the permissions of", p); else tern_fs_err[0] = 0;
    free(p);
    return ok;
}

// the absolute path with every symlink, "." and ".." resolved (as tsc and Node resolve a
// pnpm package); "" if it doesn't exist
static Str_t *tern_fs_realpath(const Str_t *path) {
    char *p = tern_cstr(path);
    char *r = realpath(p, NULL);
    if (!r) { tern_fs_fail("can't resolve", p); free(p); return TERN_EMPTY_STR; }
    tern_fs_err[0] = 0;
    Str_t *s = str_from(r, (int64_t)strlen(r));
    free(r); free(p);
    return s;
}

// whether path itself is a symbolic link (one system call: realpath asks about every directory above it too)
static bool tern_fs_is_link(const Str_t *path) {
    char *p = tern_cstr(path);
    struct stat st;
    bool yes = lstat(p, &st) == 0 && S_ISLNK(st.st_mode);
    free(p);
    return yes;
}

static bool tern_remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (!d) return false;
        struct dirent *e;
        bool ok = true;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            size_t n = strlen(path) + strlen(e->d_name) + 2;
            char *sub = (char *)malloc(n);
            if (!sub) tern_oom();
            snprintf(sub, n, "%s/%s", path, e->d_name);
            ok = tern_remove_tree(sub) && ok;
            free(sub);
        }
        closedir(d);
        return rmdir(path) == 0 && ok;
    }
    return unlink(path) == 0;
}

// removes a file, or a directory and everything in it; true if it's gone (or never was).
// An empty path is refused: under WASI "" opens the preopened working directory, and a
// program whose fs.temp_dir failed (it always does on wasm) would delete everything there.
static bool tern_fs_remove_all(const Str_t *path) {
    if (path->len == 0) { tern_fs_fail("can't remove", "an empty path"); return false; }
    char *p = tern_cstr(path);
    bool ok = tern_remove_tree(p);
    if (!ok) tern_fs_fail("can't remove", p); else tern_fs_err[0] = 0;
    free(p);
    return ok;
}
