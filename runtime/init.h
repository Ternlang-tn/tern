// Tern runtime: program start-up and shutdown.
static void tern_init(void) {
#ifdef _WIN32
    tern_w_init(&tern_argc, &tern_argv);
#endif
    tern_region_init();
    tern_raise_nofile();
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
    tern_deqs = tern_deqs_new((int)n);
}

static void tern_finish(void) {
    tern_os_run_at_exit();                         // (before the report: what they free isn't a leak)
    fflush(stdout);
    if (tern_report_drain) tern_report_drain(true);
    if (tern_stats_on) tern_tl_count_kept();       // (strings still in task-locals aren't leaks)
    if (tern_stats_on)
        fprintf(stderr, "-- memory: %lld allocations, %lld freed, %lld leaked, %lld copy-on-write copies; no GC\n",
                (long long)tern_n_alloc, (long long)tern_n_free,
                (long long)(tern_n_alloc - tern_n_free - tern_n_immortal), (long long)tern_n_cow);
    if (tern_exit_status) exit(tern_exit_status);
}

// The end of main: flush, report, and exit without freeing what main built. The OS takes
// the memory back at once; releasing a big structure piece by piece only costs time (8ms
// of 76 for 4M strings in bench/wasm_apps text). Builds with TERN_STATS free everything,
// to count leaks. (Only the outermost main: a program may call main() itself.)
static int tern_main_depth;
static void tern_quick_exit(void) {
    tern_os_run_at_exit_here();     // (os.at_exit, while main's task still runs: tasks work, and
                                    // what the functions free is counted before the report)
#ifndef TERN_WITH_STATS
    tern_finish();
    exit(0);
#endif
}
