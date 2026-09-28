// C helpers for the `tern` command (selfhost/ternc.tn).
#include "cli.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

// Unless $TERN_ROOT is set, sets it to the Tern checkout this binary belongs to: the first
// directory above the (symlink-resolved) executable that has runtime/tern_rt.h.
int64_t tern_cli_find_root(void) {
    const char* set = getenv("TERN_ROOT");
    if (set && *set) return 1;
    char raw[PATH_MAX], path[PATH_MAX], probe[PATH_MAX + 32];
#ifdef __APPLE__
    uint32_t n = sizeof raw;
    if (_NSGetExecutablePath(raw, &n) != 0) return 0;
#else
    ssize_t n = readlink("/proc/self/exe", raw, sizeof raw - 1);
    if (n < 0) return 0;
    raw[n] = 0;
#endif
    if (!realpath(raw, path)) return 0;
    for (;;) {
        char* slash = strrchr(path, '/');
        if (!slash || slash == path) return 0;
        *slash = 0;
        snprintf(probe, sizeof probe, "%s/runtime/tern_rt.h", path);
        if (access(probe, R_OK) == 0) {
            setenv("TERN_ROOT", path, 1);
            return 1;
        }
    }
}

void tern_cli_eprint(const char* s) {
    fputs(s, stderr);
    fputc('\n', stderr);
}

int64_t tern_cli_setenv(const char* name, const char* value) { return setenv(name, value, 1); }
int64_t tern_cli_unsetenv(const char* name) { return unsetenv(name); }

// Makes a fresh private directory under $TMPDIR and puts its path in $TERN_CLI_TMP
// (a Tern extern can't return a string).
int64_t tern_cli_mkdtemp(void) {
    const char* base = getenv("TMPDIR");
    char tmpl[PATH_MAX];
    snprintf(tmpl, sizeof tmpl, "%s/ternXXXXXX", base && *base ? base : "/tmp");
    if (!mkdtemp(tmpl)) return 0;
    setenv("TERN_CLI_TMP", tmpl, 1);
    return 1;
}

// A 128-bit FNV-1a hash of s, as 32 hex digits (the build cache's key).
const char* tern_cli_hash(const char* s) {
    static char out[33];
    uint64_t a = 0xcbf29ce484222325ULL, b = 0x84222325cbf29ce4ULL;
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        a = (a ^ *p) * 0x100000001b3ULL;
        b = (b ^ *p) * 0x100000001b3ULL;
        b ^= b >> 29;
    }
    snprintf(out, sizeof out, "%016llx%016llx", (unsigned long long)a, (unsigned long long)b);
    return out;
}

// "size:mtime" of a file, or "" if it doesn't exist.
const char* tern_cli_stamp(const char* path) {
    static char out[64];
    struct stat st;
    if (stat(path, &st) != 0) return "";
    snprintf(out, sizeof out, "%lld:%lld", (long long)st.st_size, (long long)st.st_mtime);
    return out;
}

int64_t tern_cli_is_dir(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

// The absolute path of this executable ("" if unknown).
const char* tern_cli_exe(void) {
    static char path[PATH_MAX];
    char raw[PATH_MAX];
#ifdef __APPLE__
    uint32_t n = sizeof raw;
    if (_NSGetExecutablePath(raw, &n) != 0) return "";
#else
    ssize_t n = readlink("/proc/self/exe", raw, sizeof raw - 1);
    if (n < 0) return "";
    raw[n] = 0;
#endif
    return realpath(raw, path) ? path : "";
}

// The working directory ("" if unknown). $PWD can be stale when a parent process changed
// directory without updating it, so `tern` resets $PWD from this at start-up.
const char* tern_cli_cwd(void) {
    static char path[PATH_MAX];
    return getcwd(path, sizeof path) ? path : "";
}
