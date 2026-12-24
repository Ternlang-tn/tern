// Tern runtime: Windows (x86-64, Windows 10 1809 and later). The rest of the runtime is written
// to POSIX; this file gives it those calls over Win32, so it reads the same on every system.
// Included first by base.h, in programs built for a Windows target only (cgen.tn inline_runtime).
//
// - Strings are UTF-8 on the Tern side and UTF-16 in every call here, whatever the system's
//   code page. Paths the system returns come back with "/", which Windows takes as well as "\".
// - File descriptors: the C runtime's are 0..8191; a socket's is 8192 + its handle / 4 (handles
//   are multiples of 4), so both kinds share one number space and no table maps them.
// - Memory: Windows counts committed memory against a limit even when it's never touched, so big
//   ranges are only reserved, and committed as they are used (memory.h, tern_w_commit).
// - Threads: SRW locks, condition variables and CreateThread. (winpthreads commits each stack in
//   full, 64MB a thread, and its mutexes are slower.)
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN 1
#define NOMINMAX 1
#define WIN_PTHREADS_H 1                // (<pthread.h> from an extern header: ours stands in for it)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mswsock.h>
#include <winternl.h>
#include <bcrypt.h>
#include <psapi.h>
#include <mmsystem.h>
#include <io.h>
#include <process.h>
#include <direct.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <limits.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/utime.h>       // (before our utime: it defines its own inline)
#undef environ
// Words the headers above define, which a program's own fields and names may be.
#undef near
#undef far
#undef small
#undef hyper
#undef interface
#undef NEAR
#undef FAR
#define NEAR
#define FAR

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC _O_NOINHERIT
#endif
#define O_NONBLOCK 0x10000000
#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4
#define F_DUPFD_CLOEXEC 5
#define FD_CLOEXEC 1
#define SIGPIPE 13
#define SHUT_RD SD_RECEIVE
#define SHUT_WR SD_SEND
#define SHUT_RDWR SD_BOTH
#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0                  // (every socket of ours is non-blocking)
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#define TERN_W_SOCK 8192

static void *tern_w_mem(void *p) {
    if (!p) { fprintf(stderr, "out of memory\n"); _exit(3); }
    return p;
}

// ---- errors: Win32 and Winsock codes as errno
static int tern_w_errno(DWORD e) {
    switch (e) {
    case ERROR_SUCCESS: return 0;
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: case ERROR_INVALID_DRIVE: case ERROR_BAD_PATHNAME:
    case ERROR_BAD_NETPATH: case ERROR_BAD_NET_NAME: case ERROR_INVALID_NAME: case ERROR_NOT_READY: return ENOENT;
    case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION: case ERROR_WRITE_PROTECT:
    case ERROR_DELETE_PENDING: case ERROR_ELEVATION_REQUIRED: case WSAEACCES: return EACCES;
    case ERROR_PRIVILEGE_NOT_HELD: return EPERM;
    case ERROR_ALREADY_EXISTS: case ERROR_FILE_EXISTS: return EEXIST;
    case ERROR_DIR_NOT_EMPTY: return ENOTEMPTY;
    case ERROR_DIRECTORY: return ENOTDIR;
    case ERROR_NOT_SAME_DEVICE: return EXDEV;
    case ERROR_TOO_MANY_OPEN_FILES: case WSAEMFILE: return EMFILE;
    case ERROR_NOT_ENOUGH_MEMORY: case ERROR_OUTOFMEMORY: case ERROR_COMMITMENT_LIMIT: case WSAENOBUFS: return ENOMEM;
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: return ENOSPC;
    case ERROR_BROKEN_PIPE: case ERROR_NO_DATA: case ERROR_PIPE_NOT_CONNECTED: case WSAESHUTDOWN: return EPIPE;
    case ERROR_INVALID_HANDLE: case WSAENOTSOCK: case WSAEBADF: return EBADF;
    case ERROR_FILENAME_EXCED_RANGE: return ENAMETOOLONG;
    case ERROR_CANT_RESOLVE_FILENAME: return ELOOP;
    case ERROR_BAD_EXE_FORMAT: case ERROR_EXE_MACHINE_TYPE_MISMATCH: return ENOEXEC;
    case WSAEWOULDBLOCK: return EAGAIN;
    case WSAEINPROGRESS: case WSAEALREADY: return EINPROGRESS;
    case WSAEINTR: return EINTR;
    case WSAECONNREFUSED: case ERROR_CONNECTION_REFUSED: return ECONNREFUSED;
    case WSAECONNRESET: case WSAENETRESET: case ERROR_NETNAME_DELETED: return ECONNRESET;
    case WSAECONNABORTED: case ERROR_CONNECTION_ABORTED: return ECONNABORTED;
    case WSAETIMEDOUT: case ERROR_SEM_TIMEOUT: return ETIMEDOUT;
    case WSAEADDRINUSE: return EADDRINUSE;
    case WSAEADDRNOTAVAIL: return EADDRNOTAVAIL;
    case WSAEHOSTUNREACH: case ERROR_HOST_UNREACHABLE: return EHOSTUNREACH;
    case WSAENETUNREACH: case WSAENETDOWN: case ERROR_NETWORK_UNREACHABLE: return ENETUNREACH;
    case WSAENOTCONN: return ENOTCONN;
    case WSAEISCONN: return EISCONN;
    case WSAEAFNOSUPPORT: return EAFNOSUPPORT;
    case WSAEMSGSIZE: return EMSGSIZE;
    case WSAEOPNOTSUPP: return EOPNOTSUPP;
    default: return EINVAL;
    }
}
static int tern_w_fail(void) { errno = tern_w_errno(GetLastError()); return -1; }
static int tern_w_sfail(void) { errno = tern_w_errno((DWORD)WSAGetLastError()); return -1; }
// (the C runtime words the socket errors its own way: say them as Unix does)
static const char *tern_w_strerror(int e) {
    switch (e) {
    case ECONNREFUSED: return "Connection refused";
    case ECONNRESET: return "Connection reset by peer";
    case ECONNABORTED: return "Software caused connection abort";
    case ETIMEDOUT: return "Operation timed out";
    case EADDRINUSE: return "Address already in use";
    case EADDRNOTAVAIL: return "Can't assign requested address";
    case EHOSTUNREACH: return "No route to host";
    case ENETUNREACH: return "Network is unreachable";
    case ENOTCONN: return "Socket is not connected";
    case EINPROGRESS: return "Operation now in progress";
    case ELOOP: return "Too many levels of symbolic links";
    default: return strerror(e);
    }
}
#define strerror(e) ((char *)tern_w_strerror(e))

// ---- UTF-8 <-> UTF-16 (malloc'd)
static wchar_t *tern_w_wide(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = (wchar_t *)tern_w_mem(malloc(((size_t)n + 1) * 2));
    w[0] = 0;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}
static char *tern_w_utf8(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *s = (char *)tern_w_mem(malloc((size_t)n + 1));
    s[0] = 0;
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}
// a path for a system call. One too long for the old 260-character limit becomes absolute with
// the prefix that lifts it.
static wchar_t *tern_w_path(const char *p) {
    if (strcmp(p, "/dev/null") == 0) p = "NUL";
    wchar_t *w = tern_w_wide(p);
    size_t n = wcslen(w);
    if (n < 240 || wcsncmp(w, L"\\\\?\\", 4) == 0) return w;
    DWORD k = GetFullPathNameW(w, 0, NULL, NULL);
    wchar_t *full = (wchar_t *)tern_w_mem(malloc(((size_t)k + 16) * 2));
    bool unc = (w[0] == '/' || w[0] == '\\') && (w[1] == '/' || w[1] == '\\');
    wchar_t *at = full + (unc ? 6 : 4);
    if (!k || !GetFullPathNameW(w, k + 1, at, NULL)) { free(full); return w; }
    if (unc) memcpy(full, L"\\\\?\\UNC", 14);              // (the last over the path's own first "\")
    else memcpy(full, L"\\\\?\\", 8);
    free(w);
    return full;
}
static void tern_w_slashes(char *s) { for (; *s; s++) if (*s == '\\') *s = '/'; }

// ---- time
#undef CLOCK_REALTIME
#undef CLOCK_MONOTONIC
#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 1
static struct timespec tern_w_ts(FILETIME f) {            // 100ns units since 1601
    int64_t t = (int64_t)(((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime) - 116444736000000000ll;
    int64_t s = t / 10000000, r = t % 10000000;
    if (r < 0) { r += 10000000; s--; }
    struct timespec ts;
    ts.tv_sec = s; ts.tv_nsec = (long)(r * 100);
    return ts;
}
static int tern_w_clock(int c, struct timespec *t) {
    if (c == CLOCK_REALTIME) {
        FILETIME f;
        GetSystemTimePreciseAsFileTime(&f);
        *t = tern_w_ts(f);
        return 0;
    }
    static int64_t freq;
    LARGE_INTEGER v;
    if (!freq) { QueryPerformanceFrequency(&v); freq = v.QuadPart; }
    QueryPerformanceCounter(&v);
    t->tv_sec = v.QuadPart / freq;
    t->tv_nsec = (long)(v.QuadPart % freq * 1000000000 / freq);
    return 0;
}
#define clock_gettime(c, t) tern_w_clock(c, t)
// Sleep() is only as fine as the system's tick (15.6 ms); this timer goes to about 0.5 ms.
// Shorter naps (a spinlock backing off) just let another thread run.
static int tern_w_nanosleep(const struct timespec *t, struct timespec *left) {
    int64_t u = (int64_t)t->tv_sec * 10000000 + t->tv_nsec / 100;     // (first: left may be t)
    if (left) { left->tv_sec = 0; left->tv_nsec = 0; }
    if (u < 5000) { if (!SwitchToThread()) Sleep(0); return 0; }
    static __thread HANDLE timer;
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 2
#endif
    if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    LARGE_INTEGER due;
    due.QuadPart = -u;
    if (timer && SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(timer, INFINITE);
    else Sleep((DWORD)((u + 9999) / 10000));
    return 0;
}
#define nanosleep(t, left) tern_w_nanosleep(t, left)
// the C runtime's conversions refuse times before 1970: shift those by whole 400-year cycles
#define TERN_W_CYCLE 12622780800ll
static struct tm *tern_w_tm(const time_t *t, struct tm *tm, bool local) {
    int64_t s = *t, k = s < 86400 ? (86400 - s) / TERN_W_CYCLE + 1 : 0;
    __time64_t v = s + k * TERN_W_CYCLE;
    if ((local ? _localtime64_s(tm, &v) : _gmtime64_s(tm, &v)) != 0) { memset(tm, 0, sizeof *tm); return NULL; }
    tm->tm_year -= (int)(k * 400);
    return tm;
}
#undef localtime_r
#undef gmtime_r
#define localtime_r(t, tm) tern_w_tm(t, tm, true)
#define gmtime_r(t, tm) tern_w_tm(t, tm, false)
static int64_t tern_w_utcoff(time_t t, const struct tm *local) {
    struct tm l = *local, u;
    if (!gmtime_r(&t, &u)) return 0;
    // (the difference of the two clocks' fields: they're at most a day apart)
    int days = l.tm_year != u.tm_year ? (l.tm_year > u.tm_year ? 1 : -1) : l.tm_yday - u.tm_yday;
    return (int64_t)days * 86400 + (l.tm_hour - u.tm_hour) * 3600 + (l.tm_min - u.tm_min) * 60 + (l.tm_sec - u.tm_sec);
}
// the zone's short name: Windows only has long ones ("Pacific Standard Time"). The common ones
// by name, others as their offset ("+03"), as the tz database names zones without letters.
static void tern_w_zone(time_t t, char *out, size_t cap) {
    static const char *const names[][2] = {
        { "Pacific Standard Time", "PST" }, { "Pacific Daylight Time", "PDT" }, { "Mountain Standard Time", "MST" },
        { "Mountain Daylight Time", "MDT" }, { "US Mountain Standard Time", "MST" }, { "Central Standard Time", "CST" },
        { "Central Daylight Time", "CDT" }, { "Eastern Standard Time", "EST" }, { "Eastern Daylight Time", "EDT" },
        { "Alaskan Standard Time", "AKST" }, { "Alaskan Daylight Time", "AKDT" }, { "Hawaiian Standard Time", "HST" },
        { "Atlantic Standard Time", "AST" }, { "Atlantic Daylight Time", "ADT" },
        { "GMT Standard Time", "GMT" }, { "GMT Daylight Time", "BST" }, { "Coordinated Universal Time", "UTC" },
        { "W. Europe Standard Time", "CET" }, { "W. Europe Daylight Time", "CEST" }, { "Romance Standard Time", "CET" },
        { "Romance Daylight Time", "CEST" }, { "Central Europe Standard Time", "CET" }, { "Central Europe Daylight Time", "CEST" },
        { "Central European Standard Time", "CET" }, { "Central European Daylight Time", "CEST" },
        { "Tokyo Standard Time", "JST" }, { "Korea Standard Time", "KST" }, { "India Standard Time", "IST" },
        { "AUS Eastern Standard Time", "AEST" }, { "AUS Eastern Daylight Time", "AEDT" }, { "UTC", "UTC" },
    };
    struct tm tm;
    if (!localtime_r(&t, &tm)) { snprintf(out, cap, "UTC"); return; }
    char name[128] = "";
    size_t n = 0;
    _get_tzname(&n, name, sizeof name, tm.tm_isdst > 0 ? 1 : 0);
    for (size_t i = 0; i < sizeof names / sizeof *names; i++)
        if (strcmp(names[i][0], name) == 0) { snprintf(out, cap, "%s", names[i][1]); return; }
    if (name[0] && strlen(name) <= 5) { snprintf(out, cap, "%s", name); return; }     // ($TZ's own: "PST")
    int64_t off = tern_w_utcoff(t, &tm), a = off < 0 ? -off : off;
    if (a % 3600) snprintf(out, cap, "%c%02d%02d", off < 0 ? '-' : '+', (int)(a / 3600), (int)(a / 60 % 60));
    else snprintf(out, cap, "%c%02d", off < 0 ? '-' : '+', (int)(a / 3600));
}

// ---- threads
typedef struct { SRWLOCK l; } tern_w_mutex;
typedef struct { CONDITION_VARIABLE c; } tern_w_cond;
typedef struct { size_t stack; } tern_w_attr;
#define pthread_mutex_t tern_w_mutex
#define pthread_cond_t tern_w_cond
#define pthread_attr_t tern_w_attr
#define pthread_once_t INIT_ONCE
#define pthread_key_t DWORD
#define pthread_t uintptr_t
#undef PTHREAD_MUTEX_INITIALIZER
#undef PTHREAD_COND_INITIALIZER
#undef PTHREAD_ONCE_INIT
#define PTHREAD_MUTEX_INITIALIZER { SRWLOCK_INIT }
#define PTHREAD_COND_INITIALIZER { CONDITION_VARIABLE_INIT }
#define PTHREAD_ONCE_INIT INIT_ONCE_STATIC_INIT
#define pthread_mutex_init(m, a) (InitializeSRWLock(&(m)->l), 0)
#define pthread_mutex_destroy(m) ((void)(m), 0)
#define pthread_mutex_lock(m) (AcquireSRWLockExclusive(&(m)->l), 0)
#define pthread_mutex_trylock(m) (TryAcquireSRWLockExclusive(&(m)->l) ? 0 : EBUSY)
#define pthread_mutex_unlock(m) (ReleaseSRWLockExclusive(&(m)->l), 0)
#define pthread_cond_init(v, a) (InitializeConditionVariable(&(v)->c), 0)
#define pthread_cond_destroy(v) ((void)(v), 0)
#define pthread_cond_signal(v) (WakeConditionVariable(&(v)->c), 0)
#define pthread_cond_broadcast(v) (WakeAllConditionVariable(&(v)->c), 0)
#define pthread_cond_wait(v, m) (SleepConditionVariableSRW(&(v)->c, &(m)->l, INFINITE, 0), 0)
static int tern_w_cond_timedwait(tern_w_cond *c, tern_w_mutex *m, const struct timespec *until) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    int64_t ms = ((int64_t)until->tv_sec - now.tv_sec) * 1000 + (until->tv_nsec - now.tv_nsec + 999999) / 1000000;
    if (ms < 0) ms = 0;
    if (ms > 0x7FFFFFFF) ms = 0x7FFFFFFF;
    return SleepConditionVariableSRW(&c->c, &m->l, (DWORD)ms, 0) ? 0 : ETIMEDOUT;
}
#define pthread_cond_timedwait(c, m, t) tern_w_cond_timedwait(c, m, t)
static BOOL CALLBACK tern_w_once_run(PINIT_ONCE o, PVOID f, PVOID *ctx) { (void)o; (void)ctx; ((void (*)(void))f)(); return TRUE; }
#define pthread_once(o, f) (InitOnceExecuteOnce(o, tern_w_once_run, (PVOID)(f), NULL), 0)
// one key with a destructor (a thread's heap: memory.h). Fiber-local storage calls it when any
// thread ends, the host program's included; but also while the process exits, when a thread
// that was killed may still hold one of our locks, so not then.
static void (*tern_w_key_fn)(void *);
static void NTAPI tern_w_key_end(void *v) {
    static BOOLEAN(NTAPI * ending)(void);
    if (!ending) ending = (BOOLEAN(NTAPI *)(void))(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlDllShutdownInProgress");
    if (v && !(ending && ending())) tern_w_key_fn(v);
}
#define pthread_key_create(k, f) (tern_w_key_fn = (f), *(k) = FlsAlloc(tern_w_key_end), 0)
#define pthread_setspecific(k, v) (FlsSetValue(k, v) ? 0 : ENOMEM)
#define pthread_self() ((uintptr_t)GetCurrentThreadId())
#define pthread_attr_init(a) ((a)->stack = 0, 0)
#define pthread_attr_destroy(a) ((void)(a), 0)
#define pthread_attr_setstacksize(a, n) ((a)->stack = (n), 0)
typedef struct { void *(*fn)(void *); void *arg; } tern_w_start;
static DWORD WINAPI tern_w_thread(void *p) {
    tern_w_start s = *(tern_w_start *)p;
    free(p);
    s.fn(s.arg);
    return 0;
}
static int tern_w_thread_new(uintptr_t *th, const tern_w_attr *a, void *(*fn)(void *), void *arg) {
    tern_w_start *s = (tern_w_start *)malloc(sizeof *s);
    if (!s) return ENOMEM;
    s->fn = fn; s->arg = arg;
    HANDLE h = CreateThread(NULL, a ? a->stack : 0, tern_w_thread, s, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!h) { free(s); return tern_w_errno(GetLastError()); }
    *th = (uintptr_t)h;
    return 0;
}
#define pthread_create(t, a, f, x) tern_w_thread_new(t, a, f, x)
#define pthread_join(t, r) (WaitForSingleObject((HANDLE)(t), INFINITE), CloseHandle((HANDLE)(t)), 0)
#define pthread_detach(t) (CloseHandle((HANDLE)(t)), 0)
#define sched_yield() ((void)SwitchToThread(), 0)
#define pause() Sleep(INFINITE)
#define flockfile(f) _lock_file(f)
#define funlockfile(f) _unlock_file(f)
#define aligned_alloc(a, n) malloc(n)   // (free takes it back; the alignment only keeps cells on lines of their own)
#undef getpagesize
#define getpagesize() 4096

// ---- memory
static void *tern_w_reserve(size_t n) { return VirtualAlloc(NULL, n, MEM_RESERVE, PAGE_READWRITE); }
static void tern_w_commit(char *lo, char *hi) {
    if (hi > lo && !VirtualAlloc(lo, (size_t)(hi - lo), MEM_COMMIT, PAGE_READWRITE)) {
        fprintf(stderr, "out of memory\n");
        exit(3);
    }
}

// ---- files. Every open shares reading, writing, renaming and deleting, as Unix does (the C
// runtime's own open makes a file impossible to rename or delete while it's open).
static int tern_w_open(const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    int mode = va_arg(ap, int);
    va_end(ap);
    int rw = flags & (O_RDONLY | O_WRONLY | O_RDWR);
    DWORD access = rw == O_RDONLY ? GENERIC_READ : rw == O_WRONLY ? GENERIC_WRITE : GENERIC_READ | GENERIC_WRITE;
    if (flags & O_APPEND) access = (rw == O_RDWR ? GENERIC_READ : 0) | (FILE_GENERIC_WRITE & ~(DWORD)FILE_WRITE_DATA);
    DWORD how = flags & O_CREAT ? (flags & O_EXCL ? CREATE_NEW : flags & O_TRUNC ? CREATE_ALWAYS : OPEN_ALWAYS)
                                : (flags & O_TRUNC ? TRUNCATE_EXISTING : OPEN_EXISTING);
    DWORD attr = (flags & O_CREAT) && !(mode & 0200) ? FILE_ATTRIBUTE_READONLY : FILE_ATTRIBUTE_NORMAL;
    wchar_t *w = tern_w_path(path);
    HANDLE h = CreateFileW(w, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, how, attr, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError(), a = e == ERROR_ACCESS_DENIED ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
        errno = a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) ? EISDIR : tern_w_errno(e);
        free(w);
        return -1;
    }
    free(w);
    int fd = _open_osfhandle((intptr_t)h, _O_BINARY | _O_NOINHERIT | (flags & O_APPEND ? _O_APPEND : 0) | (rw == O_RDONLY ? _O_RDONLY : 0));
    if (fd < 0) { CloseHandle(h); errno = EMFILE; }
    return fd;
}
#define open(...) tern_w_open(__VA_ARGS__, 0)
static FILE *tern_w_fopen(const char *path, const char *mode) {
    bool plus = strchr(mode, '+') != NULL;
    int f = mode[0] == 'r' ? (plus ? O_RDWR : O_RDONLY) : (plus ? O_RDWR : O_WRONLY) | O_CREAT | (mode[0] == 'a' ? O_APPEND : O_TRUNC);
    int fd = tern_w_open(path, f, 0666);
    if (fd < 0) return NULL;
    FILE *r = _fdopen(fd, mode[0] == 'r' ? (plus ? "r+b" : "rb") : mode[0] == 'a' ? (plus ? "a+b" : "ab") : (plus ? "w+b" : "wb"));
    if (!r) _close(fd);
    return r;
}
#define fopen(p, m) tern_w_fopen(p, m)

static inline bool tern_w_is_sock(int fd) { return fd >= TERN_W_SOCK; }
static inline SOCKET tern_w_sock(int fd) { return (SOCKET)(uint32_t)(fd - TERN_W_SOCK) << 2; }
static inline HANDLE tern_w_handle(int fd) { return tern_w_is_sock(fd) ? (HANDLE)tern_w_sock(fd) : (HANDLE)_get_osfhandle(fd); }
static int tern_w_sock_fd(SOCKET s) {
    if (s == INVALID_SOCKET) return tern_w_sfail();
    if ((s >> 2) + TERN_W_SOCK >= (1u << 20)) { closesocket(s); errno = EMFILE; return -1; }   // (the fd tables end there)
    return (int)(s >> 2) + TERN_W_SOCK;
}
// a console's input as UTF-8 (reading its bytes loses everything beyond ASCII)
static ssize_t tern_w_console_read(HANDLE h, char *p, size_t n) {
    static char rest[3 * 1024];
    static size_t off, len;
    static SRWLOCK mu = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&mu);
    static wchar_t high;
    while (off == len) {
        wchar_t w[1025];
        DWORD got = 0, k = high ? 1 : 0;
        w[0] = high;
        high = 0;
        if (!ReadConsoleW(h, w + k, 1024 - k, &got, NULL)) { ReleaseSRWLockExclusive(&mu); return tern_w_fail(); }
        got += k;
        if (got && w[got - 1] >= 0xD800 && w[got - 1] < 0xDC00) high = w[--got];
        if (got && w[0] == 26) { ReleaseSRWLockExclusive(&mu); return 0; }        // Ctrl-Z: the end of input
        DWORD m = 0;
        for (DWORD i = 0; i < got; i++) if (!(w[i] == '\r' && i + 1 < got && w[i + 1] == '\n')) w[m++] = w[i];
        if (!m && !high) { ReleaseSRWLockExclusive(&mu); return 0; }
        off = 0;
        len = m ? (size_t)WideCharToMultiByte(CP_UTF8, 0, w, (int)m, rest, sizeof rest, NULL, NULL) : 0;
    }
    size_t k = len - off < n ? len - off : n;
    memcpy(p, rest + off, k);
    off += k;
    ReleaseSRWLockExclusive(&mu);
    return (ssize_t)k;
}
static bool tern_w_is_console(HANDLE h) { DWORD m; return GetConsoleMode(h, &m) != 0; }
static ssize_t tern_w_read(int fd, void *p, size_t n) {
    if (n > (1u << 30)) n = 1u << 30;
    if (tern_w_is_sock(fd)) {
        int r = recv(tern_w_sock(fd), (char *)p, (int)n, 0);
        if (r < 0 && WSAGetLastError() == WSAESHUTDOWN) return 0;      // (shut down by this program: the end, as on Unix)
        return r < 0 ? tern_w_sfail() : r;
    }
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (fd == 0 && tern_w_is_console(h)) return tern_w_console_read(h, (char *)p, n);
    DWORD got = 0;
    if (ReadFile(h, p, (DWORD)n, &got, NULL)) return got;
    DWORD e = GetLastError();
    if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF) return 0;
    errno = tern_w_errno(e);
    return -1;
}
static ssize_t tern_w_write(int fd, const void *p, size_t n) {
    if (n > (1u << 30)) n = 1u << 30;
    if (tern_w_is_sock(fd)) {
        int r = send(tern_w_sock(fd), (const char *)p, (int)n, 0);
        return r < 0 ? tern_w_sfail() : r;
    }
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    DWORD put = 0;
    return WriteFile(h, p, (DWORD)n, &put, NULL) ? (ssize_t)put : tern_w_fail();
}
// (a read or write at an offset moves the handle's position too: put it back)
static ssize_t tern_w_pio(int fd, void *p, size_t n, int64_t off, bool wr) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (n > (1u << 30)) n = 1u << 30;
    LARGE_INTEGER zero = { 0 }, at;
    bool seek = SetFilePointerEx(h, zero, &at, FILE_CURRENT);
    OVERLAPPED o = { 0 };
    o.Offset = (DWORD)off; o.OffsetHigh = (DWORD)(off >> 32);
    DWORD k = 0;
    BOOL ok = wr ? WriteFile(h, p, (DWORD)n, &k, &o) : ReadFile(h, p, (DWORD)n, &k, &o);
    DWORD e = ok ? 0 : GetLastError();
    if (seek) SetFilePointerEx(h, at, NULL, FILE_BEGIN);
    if (ok) return k;
    if (e == ERROR_HANDLE_EOF) return 0;
    errno = tern_w_errno(e);
    return -1;
}
static int tern_w_close(int fd) {
    if (tern_w_is_sock(fd)) return closesocket(tern_w_sock(fd)) ? tern_w_sfail() : 0;
    return _close(fd);
}
#define read(fd, p, n) tern_w_read(fd, p, n)
#define write(fd, p, n) tern_w_write(fd, p, n)
#define pread(fd, p, n, o) tern_w_pio(fd, p, n, o, false)
#define pwrite(fd, p, n, o) tern_w_pio(fd, (void *)(p), n, o, true)
#define close(fd) tern_w_close(fd)
#define fsync(fd) _commit(fd)
#define dup(fd) _dup(fd)
#define pipe(p) _pipe(p, 65536, _O_BINARY | _O_NOINHERIT)
#undef isatty
#define isatty(fd) (tern_w_is_console(tern_w_handle(fd)) ? 1 : 0)
static int tern_w_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    int v = va_arg(ap, int);
    va_end(ap);
    if (cmd == F_DUPFD_CLOEXEC) return _dup(fd);
    if (cmd == F_SETFL && tern_w_is_sock(fd)) {
        u_long on = (v & O_NONBLOCK) != 0;
        return ioctlsocket(tern_w_sock(fd), (long)FIONBIO, &on) ? tern_w_sfail() : 0;
    }
    return 0;                            // (nothing here is inherited unless spawn asks for it)
}
#define fcntl(...) tern_w_fcntl(__VA_ARGS__, 0)

// stat with 100 ns times (the C runtime's has whole seconds). Directories too.
struct tern_w_stat {
    uint64_t st_dev, st_ino;
    unsigned st_mode;
    int st_nlink;
    int64_t st_size;
    struct timespec st_atim, st_mtim, st_ctim;
};
#undef S_ISLNK
#undef S_IFLNK
#define S_IFLNK 0xA000
#define S_ISLNK(m) (((m) & 0xF000) == S_IFLNK)
static void tern_w_stat_set(struct tern_w_stat *st, DWORD attr, uint64_t size, FILETIME a, FILETIME m, FILETIME c) {
    st->st_mode = attr & FILE_ATTRIBUTE_DIRECTORY ? 0x4000 | 0755 : 0x8000 | (attr & FILE_ATTRIBUTE_READONLY ? 0444 : 0644);
    st->st_nlink = 1;
    st->st_size = attr & FILE_ATTRIBUTE_DIRECTORY ? 0 : (int64_t)size;
    st->st_atim = tern_w_ts(a); st->st_mtim = tern_w_ts(m); st->st_ctim = tern_w_ts(c);
}
static int tern_w_hstat(HANDLE h, struct tern_w_stat *st) {
    memset(st, 0, sizeof *st);
    DWORD type = GetFileType(h);
    if (type != FILE_TYPE_DISK) {
        st->st_mode = (type == FILE_TYPE_PIPE ? 0x1000 : 0x2000) | 0666;
        return 0;
    }
    BY_HANDLE_FILE_INFORMATION i;
    if (!GetFileInformationByHandle(h, &i)) return tern_w_fail();
    tern_w_stat_set(st, i.dwFileAttributes, ((uint64_t)i.nFileSizeHigh << 32) | i.nFileSizeLow, i.ftLastAccessTime, i.ftLastWriteTime, i.ftCreationTime);
    st->st_dev = i.dwVolumeSerialNumber;
    st->st_ino = ((uint64_t)i.nFileIndexHigh << 32) | i.nFileIndexLow;
    st->st_nlink = (int)i.nNumberOfLinks;
    return 0;
}
static int tern_w_stat(const char *path, struct tern_w_stat *st) {
    memset(st, 0, sizeof *st);
    wchar_t *w = tern_w_path(path);
    WIN32_FILE_ATTRIBUTE_DATA d;
    int r = 0;
    if (GetFileAttributesExW(w, GetFileExInfoStandard, &d) && !(d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        tern_w_stat_set(st, d.dwFileAttributes, ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow, d.ftLastAccessTime, d.ftLastWriteTime, d.ftCreationTime);
    } else {                             // a link: what it leads to (or a device like NUL)
        HANDLE h = CreateFileW(w, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (h == INVALID_HANDLE_VALUE) r = tern_w_fail();
        else { r = tern_w_hstat(h, st); CloseHandle(h); }
    }
    free(w);
    return r;
}
static bool tern_w_is_link(DWORD attr, DWORD tag) {
    return (attr & FILE_ATTRIBUTE_REPARSE_POINT) && (tag == IO_REPARSE_TAG_SYMLINK || tag == IO_REPARSE_TAG_MOUNT_POINT);
}
static int tern_w_lstat(const char *path, struct tern_w_stat *st) {
    wchar_t *w = tern_w_path(path);
    DWORD a = GetFileAttributesW(w);
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT)) {
        WIN32_FIND_DATAW f;
        HANDLE h = FindFirstFileW(w, &f);
        if (h != INVALID_HANDLE_VALUE) {
            FindClose(h);
            if (tern_w_is_link(f.dwFileAttributes, f.dwReserved0)) {
                memset(st, 0, sizeof *st);
                tern_w_stat_set(st, 0, 0, f.ftLastAccessTime, f.ftLastWriteTime, f.ftCreationTime);
                st->st_mode = S_IFLNK | 0777;
                free(w);
                return 0;
            }
        }
    }
    free(w);
    return tern_w_stat(path, st);
}
#undef stat
#undef fstat
#undef st_atime
#undef st_mtime
#undef st_ctime
#define stat tern_w_stat
#define lstat(p, s) tern_w_lstat(p, s)
#define fstat(fd, s) tern_w_hstat((HANDLE)_get_osfhandle(fd), s)
#define st_mtime st_mtim.tv_sec

struct dirent { unsigned char d_type; char d_name[1024]; };
#define DT_UNKNOWN 0
#define DT_DIR 4
#define DT_REG 8
#define DT_LNK 10
typedef struct { HANDLE h; WIN32_FIND_DATAW f; bool first; struct dirent e; } DIR;
static DIR *tern_w_opendir(const char *path) {
    size_t n = strlen(path);
    char *pat = (char *)tern_w_mem(malloc(n + 3));
    memcpy(pat, path, n);
    strcpy(pat + n, n && path[n - 1] != '/' && path[n - 1] != '\\' ? "\\*" : "*");
    wchar_t *w = tern_w_path(pat);
    free(pat);
    DIR *d = (DIR *)tern_w_mem(malloc(sizeof *d));
    d->first = true;
    d->h = FindFirstFileExW(w, FindExInfoBasic, &d->f, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    free(w);
    if (d->h == INVALID_HANDLE_VALUE) { tern_w_fail(); free(d); return NULL; }
    return d;
}
static struct dirent *tern_w_readdir(DIR *d) {
    if (!d->first && !FindNextFileW(d->h, &d->f)) return NULL;
    d->first = false;
    WideCharToMultiByte(CP_UTF8, 0, d->f.cFileName, -1, d->e.d_name, sizeof d->e.d_name, NULL, NULL);
    d->e.d_type = tern_w_is_link(d->f.dwFileAttributes, d->f.dwReserved0) ? DT_LNK
        : d->f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ? DT_DIR : DT_REG;
    return &d->e;
}
#define opendir(p) tern_w_opendir(p)
#define readdir(d) tern_w_readdir(d)
#define closedir(d) (FindClose((d)->h), free(d), 0)

static int tern_w_done(BOOL ok, wchar_t *a, wchar_t *b) {
    int r = ok ? 0 : tern_w_fail();
    free(a); free(b);
    return r;
}
// Renaming over a file, or deleting one, while it's open: Windows 10 can do as Unix does (the name
// is gone at once, the open handle keeps working) when asked this way, on NTFS. The older calls,
// for other file systems, refuse or leave the name until the last handle closes.
static bool tern_w_info(const wchar_t *w, FILE_INFO_BY_HANDLE_CLASS what, void *info, DWORD n) {
    HANDLE h = CreateFileW(w, DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = SetFileInformationByHandle(h, what, info, n) != 0;
    CloseHandle(h);
    return ok;
}
static bool tern_w_posix_delete(const wchar_t *w) {
    DWORD flags = 1 | 2 | 16;            // DELETE, POSIX_SEMANTICS, IGNORE_READONLY_ATTRIBUTE
    return tern_w_info(w, (FILE_INFO_BY_HANDLE_CLASS)21 /* FileDispositionInfoEx */, &flags, sizeof flags);
}
static bool tern_w_posix_rename(const wchar_t *from, const wchar_t *to) {
    DWORD n = GetFullPathNameW(to, 0, NULL, NULL);      // (a relative name would be taken from the file's directory)
    size_t sz = sizeof(FILE_RENAME_INFO) + ((size_t)n + 1) * 2;
    FILE_RENAME_INFO *r = (FILE_RENAME_INFO *)tern_w_mem(calloc(1, sz));
    *(DWORD *)(void *)r = 1 | 2;         // REPLACE_IF_EXISTS, POSIX_SEMANTICS
    r->FileNameLength = GetFullPathNameW(to, n + 1, r->FileName, NULL) * 2;
    bool ok = tern_w_info(from, (FILE_INFO_BY_HANDLE_CLASS)22 /* FileRenameInfoEx */, r, (DWORD)sz);
    free(r);
    return ok;
}
// (a read-only file can't be deleted on Windows; on Unix only its directory's permissions count)
static int tern_w_unlink(const char *path) {
    wchar_t *w = tern_w_path(path);
    if (tern_w_posix_delete(w)) { free(w); return 0; }
    DWORD a = GetFileAttributesW(w);
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY)) SetFileAttributesW(w, a & ~(DWORD)FILE_ATTRIBUTE_READONLY);
    BOOL ok = a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) ? RemoveDirectoryW(w) : DeleteFileW(w);
    if (!ok && a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY)) {
        DWORD e = GetLastError();
        SetFileAttributesW(w, a);
        SetLastError(e);
    }
    return tern_w_done(ok, w, NULL);
}
static int tern_w_rename(const char *from, const char *to) {
    wchar_t *a = tern_w_path(from), *b = tern_w_path(to);
    BOOL ok = tern_w_posix_rename(a, b) || MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
    // (a virus scanner or indexer that has the target open for a moment: a few short tries)
    for (int i = 0; !ok && i < 8 && (GetLastError() == ERROR_ACCESS_DENIED || GetLastError() == ERROR_SHARING_VIOLATION); i++) {
        DWORD e = GetLastError(), at = GetFileAttributesW(b);
        SetLastError(e);
        if (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)) break;
        Sleep(1u << i);
        ok = MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
    }
    return tern_w_done(ok, a, b);
}
static int tern_w_mkdir(const char *path) { wchar_t *w = tern_w_path(path); return tern_w_done(CreateDirectoryW(w, NULL), w, NULL); }
static int tern_w_chmod(const char *path, int mode) {     // (only the owner's write bit means anything)
    wchar_t *w = tern_w_path(path);
    DWORD a = GetFileAttributesW(w);
    BOOL ok = a != INVALID_FILE_ATTRIBUTES;
    if (ok && !(a & FILE_ATTRIBUTE_DIRECTORY))
        ok = SetFileAttributesW(w, mode & 0200 ? a & ~(DWORD)FILE_ATTRIBUTE_READONLY : a | FILE_ATTRIBUTE_READONLY);
    return tern_w_done(ok, w, NULL);
}
#undef mkdir
#define mkdir(p, m) tern_w_mkdir(p)
#define remove(p) tern_w_unlink(p)
static int tern_w_link(const char *from, const char *to) {
    wchar_t *a = tern_w_path(from), *b = tern_w_path(to);
    BOOL ok = CreateHardLinkW(b, a, NULL);
    int r = ok ? 0 : tern_w_fail();
    free(a); free(b);
    return r;
}
#define link(a, b) tern_w_link(a, b)
static int tern_w_utime_now(const char *path) {
    wchar_t *w = tern_w_path(path);
    HANDLE h = CreateFileW(w, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return tern_w_fail();
    FILETIME t;
    GetSystemTimeAsFileTime(&t);
    BOOL ok = SetFileTime(h, NULL, NULL, &t);
    CloseHandle(h);
    return ok ? 0 : tern_w_fail();
}
#define utime(p, t) tern_w_utime_now(p)               // (t: always NULL, now)
#define unlink(p) tern_w_unlink(p)
#define rmdir(p) tern_w_unlink(p)
#define rename(a, b) tern_w_rename(a, b)
#define chmod(p, m) tern_w_chmod(p, (int)(m))
// a path the system gave, as UTF-8 with "/" and without the "\\?\" prefix
static char *tern_w_plain(const wchar_t *w) {
    bool unc = wcsncmp(w, L"\\\\?\\UNC\\", 8) == 0;
    char *s = tern_w_utf8(unc ? w + 6 : wcsncmp(w, L"\\\\?\\", 4) == 0 ? w + 4 : w);
    if (unc) s[0] = '\\';
    tern_w_slashes(s);
    return s;
}
static char *tern_w_realpath(const char *path, char *into) {
    (void)into;                          // (always NULL: malloc'd)
    wchar_t *w = tern_w_path(path);
    HANDLE h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) { tern_w_fail(); return NULL; }
    DWORD n = GetFinalPathNameByHandleW(h, NULL, 0, 0);
    wchar_t *r = (wchar_t *)tern_w_mem(calloc((size_t)n + 2, 2));
    DWORD k = GetFinalPathNameByHandleW(h, r, n + 1, 0);
    if (!k) tern_w_fail();
    CloseHandle(h);
    char *s = k ? tern_w_plain(r) : NULL;
    free(r);
    return s;
}
#define realpath(p, r) tern_w_realpath(p, r)
static char *tern_w_getcwd(char *buf, size_t cap) {
    DWORD n = GetCurrentDirectoryW(0, NULL);
    wchar_t *w = (wchar_t *)tern_w_mem(calloc((size_t)n + 1, 2));
    if (!GetCurrentDirectoryW(n, w)) { tern_w_fail(); free(w); return NULL; }
    char *s = tern_w_plain(w);
    free(w);
    bool fits = strlen(s) < cap;
    if (fits) strcpy(buf, s); else errno = ERANGE;
    free(s);
    return fits ? buf : NULL;
}
#undef getcwd
#define getcwd(b, n) tern_w_getcwd(b, n)
static int tern_w_chdir(const char *p) { wchar_t *w = tern_w_path(p); return tern_w_done(SetCurrentDirectoryW(w), w, NULL); }
#undef chdir
#define chdir(p) tern_w_chdir(p)
static int tern_w_entropy(void *p, size_t n) {
    return BCryptGenRandom(NULL, (PUCHAR)p, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 ? 0 : (errno = EIO, -1);
}
#define getentropy(p, n) tern_w_entropy(p, n)
static char *tern_w_mkdtemp(char *path) {
    static const char set[] = "abcdefghijklmnopqrstuvwxyz0123456789";     // (names differing only in case are the same)
    char *x = path + strlen(path) - 6;
    for (int t = 0; t < 100; t++) {
        uint8_t r[6];
        tern_w_entropy(r, sizeof r);
        for (int i = 0; i < 6; i++) x[i] = set[r[i] % 36];
        if (tern_w_mkdir(path) == 0) return path;
        if (errno != EEXIST) return NULL;
    }
    return NULL;
}
#define mkdtemp(p) tern_w_mkdtemp(p)

// ---- the environment, as UTF-8. Names are case-insensitive ("Path" is PATH). A value getenv
// returned stays valid (setenv leaves the old string alone: a few bytes, rarely).
static char **tern_w_environ;
static size_t tern_w_nenv;
static SRWLOCK tern_w_env_mu = SRWLOCK_INIT;
static void tern_w_env_load(void) {      // (under the lock)
    if (tern_w_environ) return;
    wchar_t *b = GetEnvironmentStringsW();
    size_t n = 0;
    for (wchar_t *p = b; *p; p += wcslen(p) + 1) n++;
    char **e = (char **)tern_w_mem(calloc(n + 1, sizeof(char *)));
    n = 0;
    for (wchar_t *p = b; *p; p += wcslen(p) + 1) if (*p != '=') e[n++] = tern_w_utf8(p);    // ("=C:=C:\dir": cmd's own)
    FreeEnvironmentStringsW(b);
    tern_w_nenv = n;
    tern_w_environ = e;
}
static int64_t tern_w_env_at(const char *name) {
    size_t n = strlen(name);
    for (size_t i = 0; i < tern_w_nenv; i++)
        if (_strnicmp(tern_w_environ[i], name, n) == 0 && tern_w_environ[i][n] == '=') return (int64_t)i;
    return -1;
}
static char *tern_w_getenv(const char *name) {
    AcquireSRWLockExclusive(&tern_w_env_mu);
    tern_w_env_load();
    int64_t i = tern_w_env_at(name);
    char *v = i < 0 ? NULL : tern_w_environ[i] + strlen(name) + 1;
    ReleaseSRWLockExclusive(&tern_w_env_mu);
    return v;
}
static int tern_w_setenv(const char *name, const char *value) {     // (value NULL: unset)
    if (!*name || strchr(name, '=')) { errno = EINVAL; return -1; }
    wchar_t *n = tern_w_wide(name), *v = value ? tern_w_wide(value) : NULL;
    AcquireSRWLockExclusive(&tern_w_env_mu);
    tern_w_env_load();
    SetEnvironmentVariableW(n, v);
    int64_t i = tern_w_env_at(name);
    if (value) {
        size_t k = strlen(name) + strlen(value) + 2;
        char *s = (char *)tern_w_mem(malloc(k));
        snprintf(s, k, "%s=%s", name, value);
        if (i < 0) {                     // (a new table: a reader of the old one keeps it)
            char **e = (char **)tern_w_mem(calloc(tern_w_nenv + 2, sizeof(char *)));
            memcpy(e, tern_w_environ, tern_w_nenv * sizeof(char *));
            e[tern_w_nenv] = s;
            tern_w_environ = e;
            tern_w_nenv++;
        } else tern_w_environ[i] = s;
    } else if (i >= 0) {
        tern_w_environ[i] = tern_w_environ[tern_w_nenv - 1];
        tern_w_environ[--tern_w_nenv] = NULL;
    }
    ReleaseSRWLockExclusive(&tern_w_env_mu);
    free(n); free(v);
    return 0;
}
static char **tern_w_env_all(void) {
    AcquireSRWLockExclusive(&tern_w_env_mu);
    tern_w_env_load();
    ReleaseSRWLockExclusive(&tern_w_env_mu);
    return tern_w_environ;
}
#define getenv(n) tern_w_getenv(n)
#define setenv(n, v, o) tern_w_setenv(n, v)
#define unsetenv(n) tern_w_setenv(n, NULL)
#define environ (tern_w_env_all())

// ---- the system
#undef _SC_NPROCESSORS_ONLN
#define _SC_NPROCESSORS_ONLN 84
static long tern_w_cpus(void) {          // the cores this process may run on
    DWORD_PTR mine = 0, all = 0;
    DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (n <= 64 && GetProcessAffinityMask(GetCurrentProcess(), &mine, &all) && mine) n = (DWORD)__builtin_popcountll(mine);
    return n ? (long)n : 1;
}
#define sysconf(x) tern_w_cpus()
#define getpid() ((int)GetCurrentProcessId())
#define signal(s, h) ((s) == SIGPIPE ? (void)0 : (void)(signal)(s, h))

// ---- child processes: posix_spawn, waitpid and kill over CreateProcess. A child started with
// its own group gets a job object, so killing the group ends what it started too.
typedef struct { DWORD pid; HANDLE proc, job; int asked; } tern_w_child;     // (asked: the signal it was sent)
static tern_w_child *tern_w_kids;
static int tern_w_nkids, tern_w_ckids;
static SRWLOCK tern_w_kids_mu = SRWLOCK_INIT;
#define WNOHANG 1
#define WIFEXITED(st) 1
#define WEXITSTATUS(st) ((int64_t)(uint32_t)(st))
#define WIFSIGNALED(st) 0
#define WTERMSIG(st) 0
#ifndef SIGKILL
#define SIGKILL 9
#endif

typedef struct { wchar_t *s; size_t n, cap; } tern_w_buf;
static void tern_w_put(tern_w_buf *b, wchar_t c) {
    if (b->n + 1 >= b->cap) { b->cap = b->cap ? b->cap * 2 : 256; b->s = (wchar_t *)tern_w_mem(realloc(b->s, b->cap * 2)); }
    b->s[b->n++] = c;
    b->s[b->n] = 0;
}
static void tern_w_puts(tern_w_buf *b, const wchar_t *s) { while (*s) tern_w_put(b, *s++); }
// one argument, quoted so the program's C runtime reads it back as it was
static void tern_w_arg(tern_w_buf *b, const wchar_t *a) {
    if (*a && !wcspbrk(a, L" \t\n\v\"")) { tern_w_puts(b, a); return; }
    tern_w_put(b, '"');
    size_t bs = 0;
    for (; *a; a++) {
        if (*a == '\\') { bs++; tern_w_put(b, '\\'); continue; }
        if (*a == '"') for (size_t i = 0; i <= bs; i++) tern_w_put(b, '\\');
        bs = 0;
        tern_w_put(b, *a);
    }
    while (bs--) tern_w_put(b, '\\');
    tern_w_put(b, '"');
}
// one argument of a .bat or .cmd file, which cmd.exe reads by rules of its own: everything
// special is quoted, and "%" is broken up so no variable expands (as Rust's std does it).
// False for what can't be passed at all: a line break.
static bool tern_w_bat_arg(tern_w_buf *b, const wchar_t *a) {
    size_t n = wcslen(a), bs = 0;
    bool quote = n == 0 || a[n - 1] == '\\';
    for (const wchar_t *p = a; *p; p++) {
        if (*p == '\r' || *p == '\n') return false;
        if (*p < 128 && !iswalnum(*p) && !wcschr(L"#$*+-./:?@\\_", *p)) quote = true;
    }
    if (quote) tern_w_put(b, '"');
    for (; *a; a++) {
        if (*a == '\\') bs++;
        else {
            if (*a == '"') { while (bs--) tern_w_put(b, '\\'); tern_w_put(b, '"'); }
            else if (*a == '%') tern_w_puts(b, L"%%cd:~,");
            bs = 0;
        }
        tern_w_put(b, *a);
    }
    if (quote) { while (bs--) tern_w_put(b, '\\'); tern_w_put(b, '"'); }
    return true;
}
static bool tern_w_file(const wchar_t *p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
// base itself (when its name has an extension), or with one of PATHEXT's
static wchar_t *tern_w_with_ext(const wchar_t *base) {
    const wchar_t *name = base;
    for (const wchar_t *p = base; *p; p++) if (*p == '/' || *p == '\\') name = p + 1;
    if (wcschr(name, '.') && tern_w_file(base)) return _wcsdup(base);
    const char *pe = getenv("PATHEXT");
    wchar_t *exts = tern_w_wide(pe && *pe ? pe : ".COM;.EXE;.BAT;.CMD"), *save = NULL, *found = NULL;
    for (wchar_t *e = wcstok(exts, L";", &save); e && !found; e = wcstok(NULL, L";", &save)) {
        tern_w_buf b = { 0 };
        tern_w_puts(&b, base);
        tern_w_puts(&b, e);
        if (tern_w_file(b.s)) found = b.s; else free(b.s);
    }
    free(exts);
    return found;
}
// the program cmd names: a path as it is (from dir, when relative), a bare name through PATH
static wchar_t *tern_w_find(const char *cmd, const char *dir) {
    wchar_t *c = tern_w_wide(cmd), *found = NULL;
    if (strpbrk(cmd, "/\\:")) {
        bool rel = cmd[0] != '/' && cmd[0] != '\\' && !(cmd[0] && cmd[1] == ':');
        tern_w_buf b = { 0 };
        if (rel && dir) { wchar_t *d = tern_w_wide(dir); tern_w_puts(&b, d); tern_w_put(&b, '\\'); free(d); }
        tern_w_puts(&b, c);
        found = tern_w_with_ext(b.s);
        free(b.s);
    } else if (*cmd) {
        const char *path = getenv("PATH");
        wchar_t *w = tern_w_wide(path ? path : ""), *save = NULL;
        for (wchar_t *d = wcstok(w, L";", &save); d && !found; d = wcstok(NULL, L";", &save)) {
            tern_w_buf b = { 0 };
            for (; *d; d++) if (*d != '"') tern_w_put(&b, *d);
            if (!b.n) continue;
            tern_w_put(&b, '\\');
            tern_w_puts(&b, c);
            found = tern_w_with_ext(b.s);
            free(b.s);
        }
        free(w);
    }
    free(c);
    if (found) {                         // absolute, with "\": what CreateProcess and cmd.exe expect
        DWORD n = GetFullPathNameW(found, 0, NULL, NULL);
        wchar_t *full = (wchar_t *)tern_w_mem(calloc((size_t)n + 1, 2));
        GetFullPathNameW(found, n, full, NULL);
        free(found);
        found = full;
    }
    return found;
}
static int tern_w_envcmp(const void *a, const void *b) {
    const wchar_t *x = *(wchar_t *const *)a, *y = *(wchar_t *const *)b;
    for (;; x++, y++) {
        wchar_t c = *x == '=' ? 0 : (wchar_t)towupper(*x), d = *y == '=' ? 0 : (wchar_t)towupper(*y);
        if (c != d) return c < d ? -1 : 1;
        if (!c) return 0;
    }
}
static wchar_t *tern_w_env_block(char *const *envp) {
    size_t n = 0, m = 0;
    while (envp[n]) n++;
    wchar_t **e = (wchar_t **)tern_w_mem(calloc(n + 1, sizeof *e));
    for (size_t i = 0; i < n; i++) {     // (a later "path=..." replaces an earlier "Path=...")
        wchar_t *w = tern_w_wide(envp[i]);
        size_t k = 0;
        while (k < m && tern_w_envcmp(&e[k], &w) != 0) k++;
        if (k < m) free(e[k]); else m++;
        e[k] = w;
    }
    qsort(e, m, sizeof *e, tern_w_envcmp);
    tern_w_buf b = { 0 };
    for (size_t i = 0; i < m; i++) { tern_w_puts(&b, e[i]); tern_w_put(&b, 0); free(e[i]); }
    if (!m) tern_w_put(&b, 0);
    tern_w_put(&b, 0);
    free(e);
    return b.s;
}
// -> 0 and *pid, or an errno. in / out / err become the child's; nothing else is inherited.
static int tern_w_spawn(int *pid, char *const *argv, char *const *envp, const char *dir, int in, int out, int err, bool group) {
    if (dir) {
        struct tern_w_stat st;
        if (tern_w_stat(dir, &st) != 0) return errno;
        if ((st.st_mode & 0xF000) != 0x4000) return ENOTDIR;
    }
    wchar_t *prog = tern_w_find(argv[0], dir);
    if (!prog) return ENOENT;
    size_t pl = wcslen(prog);
    bool bat = pl > 4 && (_wcsicmp(prog + pl - 4, L".bat") == 0 || _wcsicmp(prog + pl - 4, L".cmd") == 0);
    tern_w_buf line = { 0 };
    int rc = 0;
    if (bat) {
        tern_w_puts(&line, L"cmd.exe /e:ON /v:OFF /d /c \"\"");
        tern_w_puts(&line, prog);
        tern_w_put(&line, '"');
        for (int i = 1; argv[i] && rc == 0; i++) {
            wchar_t *a = tern_w_wide(argv[i]);
            tern_w_put(&line, ' ');
            if (!tern_w_bat_arg(&line, a)) rc = EINVAL;
            free(a);
        }
        tern_w_put(&line, '"');
        wchar_t sys[MAX_PATH + 16];
        UINT k = GetSystemDirectoryW(sys, MAX_PATH);
        wcscpy(sys + k, L"\\cmd.exe");
        free(prog);
        prog = _wcsdup(sys);
    } else {
        wchar_t *a0 = tern_w_wide(argv[0]);          // (the program's own name: no escapes inside its quotes)
        tern_w_put(&line, '"');
        for (wchar_t *p = a0; *p; p++) if (*p != '"') tern_w_put(&line, *p);
        tern_w_put(&line, '"');
        free(a0);
        for (int i = 1; argv[i]; i++) {
            wchar_t *a = tern_w_wide(argv[i]);
            tern_w_put(&line, ' ');
            tern_w_arg(&line, a);
            free(a);
        }
    }
    HANDLE me = GetCurrentProcess(), h[3], list[3];
    int fds[3] = { in, out, err };
    for (int i = 0; i < 3; i++) {
        HANDLE s = tern_w_handle(fds[i]);
        h[i] = NULL;
        if (s == INVALID_HANDLE_VALUE || s == NULL || s == (HANDLE)-2 || !DuplicateHandle(me, s, me, &h[i], 0, TRUE, DUPLICATE_SAME_ACCESS)) {
            SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };       // (a program without that stream: nothing)
            h[i] = CreateFileW(L"NUL", i ? GENERIC_WRITE : GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
        }
        list[i] = h[i];
    }
    SIZE_T asz = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &asz);
    STARTUPINFOEXW si;
    memset(&si, 0, sizeof si);
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)tern_w_mem(malloc(asz));
    InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &asz);
    UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list, sizeof list, NULL, NULL);
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = h[0]; si.StartupInfo.hStdOutput = h[1]; si.StartupInfo.hStdError = h[2];
    wchar_t *env = tern_w_env_block(envp), *wdir = dir ? tern_w_wide(dir) : NULL;
    HANDLE job = rc == 0 && group ? CreateJobObjectW(NULL, NULL) : NULL;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);
    DWORD fl = CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT | (group ? CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED : 0);
    if (rc == 0 && !CreateProcessW(prog, line.s, NULL, NULL, TRUE, fl, env, wdir, &si.StartupInfo, &pi)) rc = tern_w_errno(GetLastError());
    if (rc == 0) {
        if (job && !AssignProcessToJobObject(job, pi.hProcess)) { CloseHandle(job); job = NULL; }
        if (group) ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        AcquireSRWLockExclusive(&tern_w_kids_mu);
        if (tern_w_nkids == tern_w_ckids) {
            tern_w_ckids = tern_w_ckids ? tern_w_ckids * 2 : 16;
            tern_w_kids = (tern_w_child *)tern_w_mem(realloc(tern_w_kids, (size_t)tern_w_ckids * sizeof *tern_w_kids));
        }
        tern_w_kids[tern_w_nkids++] = (tern_w_child){ pi.dwProcessId, pi.hProcess, job, 0 };
        ReleaseSRWLockExclusive(&tern_w_kids_mu);
        *pid = (int)pi.dwProcessId;
    } else if (job) CloseHandle(job);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    free(si.lpAttributeList);
    for (int i = 0; i < 3; i++) CloseHandle(h[i]);
    free(env); free(wdir); free(prog); free(line.s);
    return rc;
}
static bool tern_w_kid(int pid, tern_w_child *c, bool take) {
    AcquireSRWLockExclusive(&tern_w_kids_mu);
    int i = 0;
    while (i < tern_w_nkids && tern_w_kids[i].pid != (DWORD)pid) i++;
    bool ok = i < tern_w_nkids;
    if (ok) {
        *c = tern_w_kids[i];
        if (take) tern_w_kids[i] = tern_w_kids[--tern_w_nkids];
    }
    ReleaseSRWLockExclusive(&tern_w_kids_mu);
    return ok;
}
static int tern_w_waitpid(int pid, int *st, int flags) {
    tern_w_child c;
    if (!tern_w_kid(pid, &c, false)) { errno = ECHILD; return -1; }
    if (WaitForSingleObject(c.proc, flags & WNOHANG ? 0 : INFINITE) == WAIT_TIMEOUT) return 0;
    if (!tern_w_kid(pid, &c, true)) { errno = ECHILD; return -1; }
    DWORD code = 0;
    GetExitCodeProcess(c.proc, &code);
    CloseHandle(c.proc);
    if (c.job) CloseHandle(c.job);
    if (code == 0xC000013A) code = 128 + (DWORD)(c.asked ? c.asked : 2);      // (ended by Ctrl-C or Ctrl-Break)
    *st = (int)code;
    return pid;
}
// Signals 2 and 15 ask the group to stop, with a Ctrl-Break: a program that doesn't handle it ends,
// one that does (os.wait_signal, roost.serve) finishes its work first. The others, or a child
// that isn't on our console, end the process: its status is 128 + sig.
static int tern_w_kill(int pid, int sig) {
    tern_w_child c;
    if (!tern_w_kid(pid < 0 ? -pid : pid, &c, false)) { errno = ESRCH; return -1; }
    if (sig == 0) return WaitForSingleObject(c.proc, 0) == WAIT_TIMEOUT ? 0 : (errno = ESRCH, -1);
    if (pid < 0 && c.job && (sig == 2 || sig == 15)) {
        AcquireSRWLockExclusive(&tern_w_kids_mu);
        for (int i = 0; i < tern_w_nkids; i++) if (tern_w_kids[i].pid == c.pid) tern_w_kids[i].asked = sig;
        ReleaseSRWLockExclusive(&tern_w_kids_mu);
        if (GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, c.pid)) return 0;
    }
    BOOL ok = pid < 0 && c.job ? TerminateJobObject(c.job, 128 + (UINT)sig) : TerminateProcess(c.proc, 128 + (UINT)sig);
    return ok ? 0 : tern_w_fail();
}
#define waitpid(p, s, f) tern_w_waitpid(p, s, f)
#define kill(p, s) tern_w_kill(p, s)

// ---- sockets
struct iovec { void *iov_base; size_t iov_len; };
static void tern_w_net_start(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    BOOL pending;
    if (InitOnceBeginInitialize(&once, 0, &pending, NULL) && pending) {
        WSADATA d;
        WSAStartup(MAKEWORD(2, 2), &d);
        InitOnceComplete(&once, 0, NULL);
    }
}
static int tern_w_socket(int af, int type, int proto) {
    tern_w_net_start();
    SOCKET s = WSASocketW(af, type, proto, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s != INVALID_SOCKET && type == SOCK_DGRAM) {       // (an ICMP "port unreachable" must not fail the next read)
        BOOL off = FALSE;
        DWORD n = 0;
        WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &off, sizeof off, NULL, 0, &n, NULL, NULL);
    }
    return tern_w_sock_fd(s);
}
static int tern_w_accept(int fd, struct sockaddr *a, int *n) {
    SOCKET s = accept(tern_w_sock(fd), a, n);
    if (s != INVALID_SOCKET) SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
    return tern_w_sock_fd(s);
}
static int tern_w_r(int r) { return r == SOCKET_ERROR ? tern_w_sfail() : r; }
static int tern_w_connect(int fd, const struct sockaddr *a, int n) {
    // (nothing listening on this machine: say so at once instead of asking again for 2 seconds)
    if (a->sa_family == AF_INET ? *(const uint8_t *)&((const struct sockaddr_in *)a)->sin_addr == 127
                                : a->sa_family == AF_INET6 && IN6_IS_ADDR_LOOPBACK(&((const struct sockaddr_in6 *)a)->sin6_addr)) {
        TCP_INITIAL_RTO_PARAMETERS rto = { TCP_INITIAL_RTO_DEFAULT_RTT, TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS };
        DWORD got = 0;
        WSAIoctl(tern_w_sock(fd), SIO_TCP_INITIAL_RTO, &rto, sizeof rto, NULL, 0, &got, NULL, NULL);
    }
    if (connect(tern_w_sock(fd), a, n) == 0) return 0;
    tern_w_sfail();
    if (errno == EAGAIN) errno = EINPROGRESS;
    return -1;
}
// SO_REUSEADDR: on Unix, listen again on a port whose old connections linger, which Windows
// always allows; there the option lets another program take over a port in use. So the listener
// asks for the opposite: the port to itself.
static int tern_w_setsockopt(int fd, int level, int opt, const void *v, int n) {
    if (level == SOL_SOCKET && opt == SO_REUSEADDR) opt = SO_EXCLUSIVEADDRUSE;
    return tern_w_r(setsockopt(tern_w_sock(fd), level, opt, (const char *)v, n));
}
// (SO_ERROR holds a Winsock code)
static int tern_w_getsockopt(int fd, int level, int opt, void *v, int *n) {
    int r = tern_w_r(getsockopt(tern_w_sock(fd), level, opt, (char *)v, n));
    if (r == 0 && level == SOL_SOCKET && opt == SO_ERROR) *(int *)v = tern_w_errno(*(DWORD *)v);
    return r;
}
static ssize_t tern_w_writev(int fd, const struct iovec *v, int n) {
    WSABUF b[64];
    if (n > 64) n = 64;
    size_t all = 0;
    int k = 0;
    for (; k < n && all < (1u << 30); k++) {
        size_t m = v[k].iov_len < (1u << 30) ? v[k].iov_len : 1u << 30;
        b[k].buf = (char *)v[k].iov_base;
        b[k].len = (ULONG)m;
        all += m;
        if (m < v[k].iov_len) { k++; break; }
    }
    DWORD sent = 0;
    return WSASend(tern_w_sock(fd), b, (DWORD)k, &sent, 0, NULL, NULL) ? tern_w_sfail() : (ssize_t)sent;
}
#define socket(a, t, p) tern_w_socket(a, t, p)
#define accept(fd, a, n) tern_w_accept(fd, a, n)
#define bind(fd, a, n) tern_w_r(bind(tern_w_sock(fd), a, n))
#define listen(fd, n) tern_w_r(listen(tern_w_sock(fd), n))
#define connect(fd, a, n) tern_w_connect(fd, a, n)
#define shutdown(fd, h) tern_w_r(shutdown(tern_w_sock(fd), h))
#define getsockname(fd, a, n) tern_w_r(getsockname(tern_w_sock(fd), a, n))
#define getpeername(fd, a, n) tern_w_r(getpeername(tern_w_sock(fd), a, n))
#define setsockopt(fd, l, o, v, n) tern_w_setsockopt(fd, l, o, v, n)
#define getsockopt(fd, l, o, v, n) tern_w_getsockopt(fd, l, o, v, n)
#define recv(fd, p, n, f) tern_w_r(recv(tern_w_sock(fd), (char *)(p), (int)(n), f))
#define send(fd, p, n, f) tern_w_r(send(tern_w_sock(fd), (const char *)(p), (int)(n), f))
#define recvfrom(fd, p, n, f, a, l) tern_w_r(recvfrom(tern_w_sock(fd), (char *)(p), (int)(n), f, a, l))
#define sendto(fd, p, n, f, a, l) tern_w_r(sendto(tern_w_sock(fd), (const char *)(p), (int)(n), f, a, l))
#define writev(fd, v, n) tern_w_writev(fd, v, n)
static int tern_w_getaddrinfo(const char *h, const char *s, const struct addrinfo *hints, struct addrinfo **res) {
    tern_w_net_start();
    return getaddrinfo(h, s, hints, res);
}
#define getaddrinfo(h, s, i, r) tern_w_getaddrinfo(h, s, i, r)
static const char *tern_w_gai(int e) {   // (the system's is a shared buffer in the system's language)
    switch (e) {
    case EAI_NONAME: return "nodename nor servname provided, or not known";
    case EAI_AGAIN: return "Temporary failure in name resolution";
    case EAI_FAIL: return "Non-recoverable failure in name resolution";
    case EAI_FAMILY: return "ai_family not supported";
    case EAI_SERVICE: return "servname not supported for ai_socktype";
    case EAI_MEMORY: return "Memory allocation failure";
    default: return "name resolution failed";
    }
}
#undef gai_strerror
#define gai_strerror(e) tern_w_gai(e)

// poll(), for one or a few fds: sockets through WSAPoll; a pipe is readable when it holds bytes or
// was closed. A console or a file always counts as ready.
static int tern_w_poll1(struct pollfd *p) {
    int fd = (int)p->fd;
    p->revents = 0;
    if (tern_w_is_sock(fd)) {
        WSAPOLLFD q = { tern_w_sock(fd), p->events, 0 };
        if (WSAPoll(&q, 1, 0) < 0) return tern_w_sfail();
        p->revents = q.revents;
        return q.revents != 0;
    }
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    DWORD n = 0;
    if ((p->events & POLLIN) && GetFileType(h) == FILE_TYPE_PIPE) {
        if (!PeekNamedPipe(h, NULL, 0, NULL, &n, NULL)) p->revents = POLLHUP;
        else if (n) p->revents = POLLIN;
        return p->revents != 0;
    }
    p->revents = p->events;
    return 1;
}
static int tern_w_poll(struct pollfd *p, int n, int ms) {
    if (n == 1 && tern_w_is_sock((int)p->fd)) {
        WSAPOLLFD q = { tern_w_sock((int)p->fd), p->events, 0 };
        int r = WSAPoll(&q, 1, ms);
        p->revents = q.revents;
        return r < 0 ? tern_w_sfail() : r;
    }
    for (int64_t waited = 0, nap = 1;; waited += nap, nap = nap < 16 ? nap * 2 : 16) {
        int k = 0;
        for (int i = 0; i < n; i++) if (tern_w_poll1(&p[i]) > 0) k++;
        if (k || (ms >= 0 && waited >= ms)) return k;
        struct timespec ts = { 0, (long)nap * 1000000 };
        nanosleep(&ts, NULL);
    }
}
#define poll(p, n, ms) tern_w_poll(p, n, ms)

// ---- the I/O poller: one completion port per worker (async.h). A task about to wait for a socket
// asks the socket driver (AFD, which select and WSAPoll are built on) to post to the port once the
// socket is ready. At most one request is open per socket, for all that's waited for there: with a
// second one open, Windows completes the first with the second's event and never the second.
typedef struct { HANDLE Handle; ULONG Events; NTSTATUS Status; } tern_afd_handle;
typedef struct { LARGE_INTEGER Timeout; ULONG NumberOfHandles; ULONG Exclusive; tern_afd_handle Handles[1]; } tern_afd_info;
typedef struct tern_afd_op {
    IO_STATUS_BLOCK iosb;                // (first: a completion's lpOverlapped is this address)
    tern_afd_info info;
    void *key;
    HANDLE afd;                          // the driver handle it was asked on
    int fd, dirs;                        // what for: 1 to read, 2 to write
} tern_afd_op;
#define TERN_AFD_RECEIVE 0x1
#define TERN_AFD_SEND 0x4
#define TERN_AFD_DISCONNECT 0x8
#define TERN_AFD_ABORT 0x10
#define TERN_AFD_LOCAL_CLOSE 0x20
#define TERN_AFD_ACCEPT 0x80
#define TERN_AFD_CONNECT_FAIL 0x100
#define TERN_AFD_GROUP 32                // requests in flight per driver handle (more on one slow each other down)
typedef struct { HANDLE iocp; HANDLE afd[32]; int nafd; uint32_t nreq; } tern_wport;
static bool tern_wport_afd(tern_wport *w) {
    static const wchar_t name[] = L"\\Device\\Afd\\Tern";
    UNICODE_STRING us = { sizeof name - 2, sizeof name, (wchar_t *)name };
    OBJECT_ATTRIBUTES oa = { .Length = sizeof oa, .ObjectName = &us };
    IO_STATUS_BLOCK io;
    HANDLE h;
    if (NtCreateFile(&h, SYNCHRONIZE, &oa, &io, NULL, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, 1 /* FILE_OPEN */, 0, NULL, 0) != 0) return false;
    if (!CreateIoCompletionPort(h, w->iocp, 1, 0)) { CloseHandle(h); return false; }
    SetFileCompletionNotificationModes(h, FILE_SKIP_SET_EVENT_ON_HANDLE);
    w->afd[w->nafd++] = h;
    return true;
}
static void tern_wport_init(tern_wport *w) {
    memset(w, 0, sizeof *w);
    tern_w_net_start();
    w->iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
}
static void tern_wport_wake(tern_wport *w) { PostQueuedCompletionStatus(w->iocp, 0, 0, NULL); }
// ask for one post when fd can be read (dirs 1), written (2) or either (3), or its peer is gone.
// Null: couldn't ask
// (the caller takes the socket as ready, and its next call says what's wrong). Only from the
// thread the port belongs to.
static tern_afd_op *tern_wport_arm(tern_wport *w, int fd, int dirs, void *key) {
    uint32_t g = w->nreq++ / TERN_AFD_GROUP % 32;
    if ((int)g >= w->nafd && !tern_wport_afd(w) && !w->nafd) return NULL;
    SOCKET s = tern_w_sock(fd), base = s;
    DWORD n = 0;
    if (WSAIoctl(s, SIO_BASE_HANDLE, NULL, 0, &base, sizeof base, &n, NULL, NULL) != 0) base = s;
    tern_afd_op *op = (tern_afd_op *)calloc(1, sizeof *op);
    if (!op) return NULL;
    op->key = key; op->fd = fd; op->dirs = dirs;
    op->afd = w->afd[(int)g < w->nafd ? (int)g : 0];
    op->info.Timeout.QuadPart = INT64_MAX;
    op->info.NumberOfHandles = 1;
    op->info.Handles[0].Handle = (HANDLE)base;
    op->info.Handles[0].Events = TERN_AFD_ABORT | TERN_AFD_LOCAL_CLOSE | TERN_AFD_CONNECT_FAIL |
        (dirs & 1 ? TERN_AFD_RECEIVE | TERN_AFD_DISCONNECT | TERN_AFD_ACCEPT : 0) | (dirs & 2 ? TERN_AFD_SEND : 0);
    op->iosb.Status = (NTSTATUS)0x103;   // STATUS_PENDING
    NTSTATUS st = NtDeviceIoControlFile(op->afd, NULL, NULL, op, &op->iosb, 0x12024 /* IOCTL_AFD_POLL */,
                                        &op->info, sizeof op->info, &op->info, sizeof op->info);
    if (st != 0 && st != (NTSTATUS)0x103) { free(op); return NULL; }
    return op;                           // (ready already: posted all the same)
}
static int tern_wport_wait(tern_wport *w, OVERLAPPED_ENTRY *e, int max, int64_t timeout_ns) {
    DWORD n = 0, ms = timeout_ns < 0 ? INFINITE : (DWORD)((timeout_ns + 999999) / 1000000);
    return GetQueuedCompletionStatusEx(w->iocp, e, (ULONG)max, &n, ms, FALSE) ? (int)n : 0;
}

// ---- switching stacks (async.h). Windows keeps the running stack's bounds in the thread's
// block, for growing it, for exceptions and for its own checks: they change with the stack.
// The current stack's record is at gs:0x28, the word there for a program's own use.
typedef struct { char *base, *limit, *lo; } tern_w_stack;    // its top, how far down it's committed, its end
static void tern_w_stack_here(tern_w_stack *s) {             // the stack the thread was started with
    s->base = (char *)__readgsqword(0x08);
    s->limit = (char *)__readgsqword(0x10);
    s->lo = (char *)__readgsqword(0x1478);
    __writegsqword(0x28, (uint64_t)(uintptr_t)s);
}
static void tern_w_stack_on(tern_w_stack *s) {               // after a longjmp from another one
    tern_w_stack *was = (tern_w_stack *)__readgsqword(0x28);
    if (was == s) return;
    was->limit = (char *)__readgsqword(0x10);
    __writegsqword(0x28, (uint64_t)(uintptr_t)s);
    __writegsqword(0x08, (uint64_t)(uintptr_t)s->base);
    __writegsqword(0x10, (uint64_t)(uintptr_t)s->limit);
    __writegsqword(0x1478, (uint64_t)(uintptr_t)s->lo);
}
static void tern_w_stack_new(tern_w_stack *s, size_t size, size_t commit) {
    char *p = (char *)tern_w_mem(tern_w_reserve(size));
    s->lo = p;
    s->base = p + size;
    s->limit = s->base - commit;
    tern_w_commit(s->limit, s->base);
    // (the page below it is the guard: touching it makes the kernel commit it and guard the next)
    if (!VirtualAlloc(s->limit - 4096, 4096, MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD)) tern_w_mem(NULL);
}

// the process's CPU seconds and peak memory in bytes
static void tern_w_usage(double *cpu, double *rss) {
    FILETIME a, b, k, u;
    PROCESS_MEMORY_COUNTERS m = { sizeof m };
    GetProcessTimes(GetCurrentProcess(), &a, &b, &k, &u);
    K32GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m);
    *cpu = (double)((((uint64_t)k.dwHighDateTime + u.dwHighDateTime) << 32) + k.dwLowDateTime + u.dwLowDateTime) / 1e7;
    *rss = (double)m.PeakWorkingSetSize;
}

// ---- the executable's function symbols (panic.h): its COFF symbol table, which mingw's linker
// keeps unless told to strip. f gets each function's address as loaded.
static void tern_w_symbols(void (*f)(void *, uintptr_t, const char *), void *arg) {
    wchar_t path[4096];
    if (!GetModuleFileNameW(NULL, path, 4096)) return;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz;
    HANDLE map = GetFileSizeEx(h, &sz) ? CreateFileMappingW(h, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
    const char *m = map ? (const char *)MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (map) CloseHandle(map);
    CloseHandle(h);
    if (!m) return;                      // (kept mapped: the names point into it)
    size_t size = (size_t)sz.QuadPart;
    const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(m + ((const IMAGE_DOS_HEADER *)m)->e_lfanew);
    const IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    size_t at = nt->FileHeader.PointerToSymbolTable, n = nt->FileHeader.NumberOfSymbols;
    if (!at || at + n * 18 + 4 > size) return;
    const char *strs = m + at + n * 18;
    char *base = (char *)GetModuleHandleW(NULL);
    for (size_t i = 0; i < n; i++) {
        const IMAGE_SYMBOL *s = (const IMAGE_SYMBOL *)(m + at + i * 18);
        size_t aux = s->NumberOfAuxSymbols;
        if (s->SectionNumber > 0 && s->SectionNumber <= nt->FileHeader.NumberOfSections && (s->Type & 0x30) == 0x20) {
            const char *name;
            if (s->N.Name.Short) {       // up to 8 bytes in place, not always with a NUL
                char b[9] = "";
                memcpy(b, s->N.ShortName, 8);
                name = b[7] ? strdup(b) : (const char *)s->N.ShortName;
            } else name = strs + s->N.Name.Long < m + size ? strs + s->N.Name.Long : "";
            f(arg, (uintptr_t)base + sec[s->SectionNumber - 1].VirtualAddress + s->Value, name);
        }
        i += aux;
    }
}

// ---- start-up: binary standard streams, a console that speaks UTF-8 and colors, and the
// arguments as they were typed (UTF-8, wildcards not expanded, as other native programs)
static UINT tern_w_cp0;
static void tern_w_cp_back(void) { SetConsoleOutputCP(tern_w_cp0); }
wchar_t ***__cdecl __p___wargv(void);
int *__cdecl __p___argc(void);
static void tern_w_init(int *argc, char ***argv) {
    for (int i = 0; i < 3; i++) _setmode(i, _O_BINARY);
    for (int i = 1; i < 3; i++) {
        HANDLE h = (HANDLE)_get_osfhandle(i);
        DWORD m;
        if (!GetConsoleMode(h, &m)) continue;
        SetConsoleMode(h, m | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        if (!tern_w_cp0 && (tern_w_cp0 = GetConsoleOutputCP()) != CP_UTF8) {
            SetConsoleOutputCP(CP_UTF8);
            atexit(tern_w_cp_back);      // (the setting is the console's: the shell gets its own back)
        }
    }
    if (!tern_w_is_console((HANDLE)_get_osfhandle(1))) setvbuf(stdout, NULL, _IOFBF, 65536);
    if (!*argv || _configure_wide_argv(_crt_argv_unexpanded_arguments) != 0 || !*__p___wargv()) return;
    int n = *__p___argc();
    char **a = (char **)tern_w_mem(calloc((size_t)n + 1, sizeof(char *)));
    for (int i = 0; i < n; i++) a[i] = tern_w_utf8((*__p___wargv())[i]);
    *argc = n;
    *argv = a;
}
