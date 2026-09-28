// Tern runtime: program start-up and shutdown.
static void tern_init(void) {
    tern_region_init();
    tern_batch_init();
#ifdef TERN_NO_THREADS
    long n = 1;
#else
    const char *s = getenv("TERN_THREADS");
#ifdef __wasm__
    long n = s ? atol(s) : 4;          // the JavaScript host passes the core count in TERN_THREADS
#else
    long n = s ? atol(s) : sysconf(_SC_NPROCESSORS_ONLN);
#ifdef __linux__
    cpu_set_t cpus;                    // the cores this process may run on (a container's --cpuset-cpus)
    if (!s && sched_getaffinity(0, sizeof cpus, &cpus) == 0 && CPU_COUNT(&cpus) > 0) n = CPU_COUNT(&cpus);
#endif
#endif
#endif
    if (n < 1) n = 1;
    if (n > 256) n = 256;
    tern_nworkers = (int)n;
    tern_stacks_init(2 * tern_nworkers + 2);   // workers, server threads, and the program's own
    tern_deqs = calloc((size_t)n, sizeof(tern_deque));
}

static void tern_finish(void) {
    fflush(stdout);
    if (tern_stats_on)
        fprintf(stderr, "-- memory: %lld allocations, %lld freed, %lld leaked, %lld copy-on-write copies; no GC\n",
                (long long)tern_n_alloc, (long long)tern_n_free,
                (long long)(tern_n_alloc - tern_n_free - tern_n_immortal), (long long)tern_n_cow);
    if (tern_exit_status) exit(tern_exit_status);
}
