// A native Android program that loads libstats.so the way an app's JVM does (dlopen)
// and calls the Tern functions, from two threads.
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>

static int64_t (*sum_csv)(const char *);
static void *worker(void *arg) {
    int64_t t = 0;
    for (int i = 0; i < 1000; i++) t += sum_csv(arg);
    printf("thread %s -> %lld\n", (char *)arg, (long long)t);
    return NULL;
}

int main(void) {
    void *lib = dlopen("./libstats.so", RTLD_NOW);
    if (!lib) { printf("dlopen: %s\n", dlerror()); return 1; }
    sum_csv = dlsym(lib, "sum_csv");
    char *(*describe)(const char *) = dlsym(lib, "describe");
    void (*tern_free)(void *) = dlsym(lib, "tern_free");
    int64_t (*nth)(const char *, int64_t) = dlsym(lib, "nth");
    const char *(*last_error)(void) = dlsym(lib, "tern_last_error");
    char *d = describe("3, 1, 4, 1, 5, 9, 2, 6");
    printf("describe: %s\n", d);
    tern_free(d);
    pthread_t a, b;
    pthread_create(&a, NULL, worker, "1,2,3");
    pthread_join(a, NULL);
    pthread_create(&b, NULL, worker, "4,5,6");
    pthread_join(b, NULL);
    printf("nth(10) = %lld, error: %s\n", (long long)nth("5,6,7", 10), last_error());
    printf("JNI entry point present: %s\n", dlsym(lib, "Java_com_example_tern_Stats_sumCsv") ? "yes" : "no");
    return 0;
}
