// Tern runtime: operators whose C form needs a check (owned by the language workstream).
// ---------------------------------------------------------------- shifts
// x << n, x >> n (arithmetic: keeps the sign), x >>> n (logical: shifts in zeros).
// The count must be 0 to 63; anything else is a runtime error (C leaves it undefined).
__attribute__((noreturn, cold, noinline)) static void tern_bad_shift(int64_t n, int line) {
    char m[96];
    snprintf(m, sizeof m, "can't shift by %lld: the count must be 0 to 63", (long long)n);
    tern_panic(line, m);
}
static inline int64_t tern_shl(int64_t a, int64_t n, int line) {
    if (TERN_UNLIKELY((uint64_t)n > 63)) tern_bad_shift(n, line);
    return (int64_t)((uint64_t)a << n);
}
static inline int64_t tern_shr(int64_t a, int64_t n, int line) {
    if (TERN_UNLIKELY((uint64_t)n > 63)) tern_bad_shift(n, line);
    return a >> n;
}
static inline int64_t tern_ushr(int64_t a, int64_t n, int line) {
    if (TERN_UNLIKELY((uint64_t)n > 63)) tern_bad_shift(n, line);
    return (int64_t)((uint64_t)a >> n);
}
