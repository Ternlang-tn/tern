// Checks tern_fmt_short (runtime/strings.h) against the snprintf loop it short-cuts: 40M
// values (decimals up to 15 digits and their neighbours, random bits, specials) must print
// the same. cc -O2 bench/float/fmt_check.c -o /tmp/fmt_check -lm && /tmp/fmt_check
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <stdbool.h>
#include <time.h>

static int tern_itoa(char *out, int64_t v) {
    char b[24]; int n = 0;
    uint64_t u = v < 0 ? 0 - (uint64_t)v : (uint64_t)v;
    do { b[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    int len = 0;
    if (v < 0) out[len++] = '-';
    while (n) out[len++] = b[--n];
    return len;
}
static int slow_fmt(char *b, size_t cap, double v) {
    int from = v != 0 && fabs(v) < 2.2250738585072014e-308 ? 1 : 15;
    for (int prec = from; prec <= 17; prec++) { snprintf(b, cap, "%.*g", prec, v); if (strtod(b, 0) == v) break; }
    if (!strpbrk(b, ".eni")) strcat(b, ".0");
    return (int)strlen(b);
}

// ---- candidate
// A short decimal (v == n / 10^k exactly, n under 15 digits, 1e-4 <= |v| < 1e15): its
// digits directly. That decimal reads back as v, and %.15g prints exactly it (DBL_DIG), so
// the output is the same as the snprintf loop's, which then isn't needed.
static int tern_fmt_short(char *b, double v) {
    static const double p10[16] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
    double a = fabs(v);
    if (!(a >= 1e-4 && a < 1e15)) return 0;
    for (int k = 0; k < 16; k++) {
        double m = a * p10[k];
        if (m >= 1e15) return 0;
        int64_t n = (int64_t)m;
        if ((double)n != m || (double)n / p10[k] != a) continue;
        while (k > 0 && n % 10 == 0) { n /= 10; k--; }   // (a later k can leave zeros: the same decimal)
        char d[24];
        int nd = tern_itoa(d, n), len = 0;
        if (signbit(v)) b[len++] = '-';
        if (k == 0) {
            memcpy(b + len, d, nd); len += nd;
            memcpy(b + len, ".0", 2); len += 2;
        } else if (nd > k) {
            memcpy(b + len, d, nd - k); len += nd - k;
            b[len++] = '.';
            memcpy(b + len, d + nd - k, k); len += k;
        } else {
            b[len++] = '0'; b[len++] = '.';
            for (int z = 0; z < k - nd; z++) b[len++] = '0';
            memcpy(b + len, d, nd); len += nd;
        }
        b[len] = 0;
        return len;
    }
    return 0;
}
static int fast_fmt(char *b, size_t cap, double v) {
    int n = tern_fmt_short(b, v);
    return n ? n : slow_fmt(b, cap, v);
}

static uint64_t rs = 88172645463325252ull;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }

int main(void) {
    char a[64], c[64];
    long long bad = 0, fastn = 0, total = 0;
    double specials[] = {0.0, -0.0, 1.0, -1.0, 0.1, 0.2, 0.3, 0.1 + 0.2, 1e-4, 9.999e-5, 1e15, 999999999999999.0, 1e14, 123456789012345.0, 0.5, 2.5, 1e-3, 100.0, 1e10, 3.14159, 2.718281828459045, 0.000123, 12.75, 1.0/3, 5e-324, 1e308, 4503599627370496.0, 0.3333333333333333};
    for (int i = 0; i < (int)(sizeof specials / sizeof *specials); i++) {
        slow_fmt(a, sizeof a, specials[i]); fast_fmt(c, sizeof c, specials[i]); total++;
        if (strcmp(a, c)) { bad++; printf("MISMATCH %.17g: slow=%s fast=%s\n", specials[i], a, c); }
    }
    for (long long i = 0; i < 20000000; i++) {
        double v;
        uint64_t r = rnd();
        switch (i % 5) {
            case 0: { static const double P[16] = {1e0,1e1,1e2,1e3,1e4,1e5,1e6,1e7,1e8,1e9,1e10,1e11,1e12,1e13,1e14,1e15}; uint64_t dig = 1 + rnd() % 15; uint64_t lim = 1; for (uint64_t q = 0; q < dig; q++) lim *= 10; int64_t n = (int64_t)(r % lim) * ((rnd() & 1) ? -1 : 1); v = (double)n / P[rnd() % 16]; if (rnd() % 7 == 0) v = nextafter(v, rnd() & 1 ? 1e300 : -1e300); break; } // decimals up to 15 digits, and their neighbours
            case 1: { uint64_t bits = rnd(); memcpy(&v, &bits, 8); if (!isfinite(v)) v = 1.5; break; }  // any bits
            case 2: v = (double)(r % 100000) * 0.25; break;
            case 3: v = (double)(int64_t)(r >> 11) / (double)(1ull << (rnd() % 60)); break;
            default: v = (double)(r % 1000000) / 1000.0 * ((r >> 40) & 1 ? -1 : 1); break;
        }
        slow_fmt(a, sizeof a, v);
        int fn = tern_fmt_short(c, v);
        if (fn) fastn++; else slow_fmt(c, sizeof c, v);
        total++;
        if (strcmp(a, c)) { if (bad < 20) printf("MISMATCH %.17g: slow=%s fast=%s\n", v, a, c); bad++; }
    }
    printf("checked %lld, fast path %lld, mismatches %lld\n", total, fastn, bad);
    // speed on short decimals
    double sum = 0; clock_t t0 = clock();
    for (int i = 0; i < 3000000; i++) { double v = (i % 1000) * 0.25; slow_fmt(a, sizeof a, v); sum += a[0]; }
    clock_t t1 = clock();
    for (int i = 0; i < 3000000; i++) { double v = (i % 1000) * 0.25; fast_fmt(c, sizeof c, v); sum += c[0]; }
    clock_t t2 = clock();
    printf("slow %.1f ns, fast %.1f ns (%g)\n", (t1 - t0) * 1e9 / CLOCKS_PER_SEC / 3e6, (t2 - t1) * 1e9 / CLOCKS_PER_SEC / 3e6, sum);
}
