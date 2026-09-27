// Tern runtime: runtime errors (and turning them into HTTP 500s inside requests).
// ---------------------------------------------------------------- panics
// A runtime error normally ends the program. While a web request is being handled,
// it instead unwinds to the server glue, which answers 500 and keeps serving.
__attribute__((noreturn, cold)) static void tern_fail(void) {
#ifndef TERN_NO_SJLJ
    if (tern_catch) _longjmp(*tern_catch, 1);
#endif
    fprintf(stderr, "%s\n", tern_panic_msg);
    exit(2);
}
__attribute__((noreturn, cold)) static void tern_panic(int line, const char *msg) {
    snprintf(tern_panic_msg, sizeof tern_panic_msg, "runtime error (line %d): %s", line, msg);
    tern_fail();
}
__attribute__((noreturn, cold)) static void tern_oob(int64_t i, int64_t n, int line) {
    snprintf(tern_panic_msg, sizeof tern_panic_msg, "runtime error (line %d): index %lld out of bounds (length %lld)",
             line, (long long)i, (long long)n);
    tern_fail();
}
static inline int64_t tern_div(int64_t a, int64_t b, int line) {
    if (TERN_UNLIKELY(b == 0)) tern_panic(line, "division by zero");
    if (TERN_UNLIKELY(a == INT64_MIN && b == -1)) return a;
    return a / b;
}
static inline int64_t tern_mod(int64_t a, int64_t b, int line) {
    if (TERN_UNLIKELY(b == 0)) tern_panic(line, "division by zero");
    if (TERN_UNLIKELY(b == -1)) return 0;
    return a % b;
}
