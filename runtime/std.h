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
static Str_t *tern_fs_read(const Str_t *path) {
    char *p = tern_cstr(path);
    FILE *f = fopen(p, "rb");
    free(p);
    if (!f) return TERN_EMPTY_STR;
    Str_t *out = TERN_EMPTY_STR;
    char buf[65536]; size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) str_append_raw(&out, buf, (int64_t)n);
    fclose(f);
    return out;
}
static bool tern_fs_write(const Str_t *path, const Str_t *data, bool append) {
    char *p = tern_cstr(path);
    FILE *f = fopen(p, append ? "ab" : "wb");
    free(p);
    if (!f) return false;
    bool ok = fwrite(data->data, 1, data->len, f) == data->len;
    return fclose(f) == 0 && ok;
}
static bool tern_fs_exists(const Str_t *path) { char *p = tern_cstr(path); struct stat st; bool ok = stat(p, &st) == 0; free(p); return ok; }
static bool tern_fs_remove(const Str_t *path) { char *p = tern_cstr(path); bool ok = remove(p) == 0; free(p); return ok; }
static bool tern_fs_mkdir(const Str_t *path) { char *p = tern_cstr(path); bool ok = mkdir(p, 0755) == 0 || errno == EEXIST; free(p); return ok; }
static StrArr_t *tern_fs_list(const Str_t *path) {
    StrArr_t *out = (StrArr_t *)tern_base;
    char *p = tern_cstr(path);
    DIR *d = opendir(p);
    free(p);
    if (!d) return out;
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
