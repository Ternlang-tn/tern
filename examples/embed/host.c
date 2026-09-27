// A C program that uses a Tern library: two threads call into it at once, and a
// runtime error inside Tern comes back as an error value instead of ending the process.
#include <pthread.h>
#include <stdio.h>
#include "stats.h"

static void *worker(void *arg) {
    const char *csv = arg;
    long long total = 0;
    for (int i = 0; i < 2000; i++) total += sum_csv(csv);
    printf("thread: sum_csv(\"%s\") x 2000 = %lld\n", csv, total);
    return NULL;
}

int main(void) {
    char *d = describe("3, 1, 4, 1, 5, 9, 2, 6");
    printf("describe: %s\n", d);
    tern_free(d);
    printf("squares_total(1000) = %lld\n", (long long)squares_total(1000));

    pthread_t a, b;
    pthread_create(&a, NULL, worker, "1,2,3");
    pthread_join(a, NULL);
    pthread_create(&b, NULL, worker, "10,20,30");
    pthread_join(b, NULL);

    long long v = nth("5,6,7", 1);
    printf("nth(1) = %lld, error: %s\n", v, tern_last_error() ? tern_last_error() : "none");
    v = nth("5,6,7", 10);
    printf("nth(10) = %lld, error: %s\n", v, tern_last_error() ? tern_last_error() : "none");
    printf("still running: sum_csv = %lld\n", (long long)sum_csv("40, 2"));
    tern_stats();
    return 0;
}
