#include "geom.h"
#include <stdlib.h>
double area(double w, double h) { return w * h; }
void fill(double* buf, double v, int64_t n) { for (int64_t i = 0; i < n; i++) buf[i] = v * (double)i; }
double sum(const double* xs, int64_t n) { double s = 0; for (int64_t i = 0; i < n; i++) s += xs[i]; return s; }
int64_t isum(const int64_t* xs, int64_t n) { int64_t s = 0; for (int64_t i = 0; i < n; i++) s += xs[i]; return s; }
void minmax(const int64_t* xs, int64_t n, int64_t* lo, int64_t* hi) {
    for (int64_t i = 0; i < n; i++) { if (xs[i] < *lo) *lo = xs[i]; if (xs[i] > *hi) *hi = xs[i]; }
}
const char* greeting(bool loud) { return loud ? "HELLO FROM C" : "hello from c"; }
typedef struct { int64_t n; } counter;
void* counter_new(int64_t start) { counter* c = malloc(sizeof *c); c->n = start; return c; }
int64_t counter_next(void* c) { return ((counter*)c)->n++; }
void counter_free(void* c) { free(c); }
int64_t each_sum(int64_t n, int64_t (*f)(void *, int64_t), void *ud) {
    int64_t s = 0;
    for (int64_t i = 0; i < n; i++) s += f(ud, i);
    return s;
}
double integrate(double a, double b, int64_t steps, double (*f)(void *, double), void *ud) {
    double h = (b - a) / (double)steps, s = 0;
    for (int64_t i = 0; i < steps; i++) s += f(ud, a + h * ((double)i + 0.5));
    return s * h;
}
#include <string.h>
#include <ctype.h>
char *shout(const char *s) {            // the caller owns the result
    size_t n = strlen(s);
    char *out = malloc(n + 2);
    for (size_t i = 0; i < n; i++) out[i] = (char)toupper((unsigned char)s[i]);
    out[n] = '!'; out[n + 1] = 0;
    return out;
}
int64_t each_with(void *st, int64_t n, int64_t (*f)(void *, void *, int64_t), void *ud) {     // st: only passed on
    int64_t s = 0;
    for (int64_t i = 0; i < n; i++) s += f(ud, st, i);
    return s;
}
