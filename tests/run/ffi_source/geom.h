#include <stdint.h>
#include <stdbool.h>
double area(double w, double h);
void fill(double* buf, double v, int64_t n);
double sum(const double* xs, int64_t n);
int64_t isum(const int64_t* xs, int64_t n);
void minmax(const int64_t* xs, int64_t n, int64_t* lo, int64_t* hi);
const char* greeting(bool loud);
void* counter_new(int64_t start);
int64_t counter_next(void* c);
void counter_free(void* c);
int64_t each_sum(int64_t n, int64_t (*f)(void *, int64_t), void *ud);
double integrate(double a, double b, int64_t steps, double (*f)(void *, double), void *ud);
char *shout(const char *s);
int64_t each_with(void *st, int64_t n, int64_t (*f)(void *, void *, int64_t), void *ud);
