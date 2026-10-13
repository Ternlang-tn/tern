// Tern runtime: the random module.
// ---- random numbers: xoshiro256** per thread, seeded from the clock and the thread
TERN_TLS(uint64_t tern_rs[4];)
static inline uint64_t tern_rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }
static uint64_t tern_rand(void) {
    uint64_t *s = tern_rs;
    if (!(s[0] | s[1] | s[2] | s[3])) {
        struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
        uint64_t z = (uint64_t)t.tv_nsec ^ ((uint64_t)t.tv_sec << 32) ^ (uint64_t)(uintptr_t)&s;
        for (int i = 0; i < 4; i++) { z += 0x9E3779B97F4A7C15ull; uint64_t x = z; x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull; x = (x ^ (x >> 27)) * 0x94D049BB133111EBull; s[i] = x ^ (x >> 31); }
    }
    uint64_t result = tern_rotl(s[1] * 5, 7) * 9, t = s[1] << 17;
    s[2] ^= s[0]; s[3] ^= s[1]; s[1] ^= s[2]; s[0] ^= s[3]; s[2] ^= t; s[3] = tern_rotl(s[3], 45);
    return result;
}
static int64_t tern_rand_int(int64_t lo, int64_t hi) {       // lo..hi inclusive
    if (hi < lo) tern_panic(0, "random.int: hi < lo");
    uint64_t span = (uint64_t)hi - (uint64_t)lo + 1;               // (unsigned: hi - lo can pass INT64_MAX)
    return (int64_t)((uint64_t)lo + (span ? tern_rand() % span : tern_rand()));
}
static double tern_rand_float(void) { return (double)(tern_rand() >> 11) * 0x1.0p-53; }
