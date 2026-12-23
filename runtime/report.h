// Tern runtime: error reports (os.on_error, os.last_error_report).
// ---------------------------------------------------------------- error reports
// Once a program asks for them, every runtime error raised through tern_panic is also
// recorded, including errors something catches (a failed task, a web handler's 500, a
// `parallel:` task, an exported call): message, where, the raw return addresses, which
// thread and task, and when. Recording is on the error's cold path; the failing code
// isn't delayed further. One delivery thread (a Tern thread of its own, so programs
// without tasks get reports too) resolves the addresses to function names and calls
// the handler with the report encoded as one string (fields separated by chr(31);
// std/os.tn decodes it). A handler's own runtime errors are dropped and never reported,
// so reports can't loop. Stack overflows and fatal signals aren't reported: a signal
// handler can't safely allocate.
#if !defined(__wasm__) && !defined(TERN_NO_THREADS) && !defined(TERN_NO_TRACE)
#define TERN_REPORT_QUEUE 256
static tern_report *tern_rq_head, *tern_rq_tail;
static int tern_rq_n;
static int64_t tern_rq_dropped;
static tern_report tern_rq_last;               // the most recent report (os.last_error_report)
static bool tern_rq_have_last;
static pthread_mutex_t tern_rq_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tern_rq_cv = PTHREAD_COND_INITIALIZER;
static tern_fnv *tern_report_fn;               // the handler (fn(str), a reference we hold)
static __thread bool tern_reporting;           // this thread delivers reports
static int tern_rq_busy;                       // a report is being delivered
static int tern_rq_quit;                       // the program is ending: let go of the handler
static pthread_cond_t tern_rq_idle = PTHREAD_COND_INITIALIZER;

static _Unwind_Reason_Code tern_report_frame(struct _Unwind_Context *ctx, void *arg) {
    tern_report *r = (tern_report *)arg;
    if (r->npc >= TERN_REPORT_FRAMES) return _URC_END_OF_STACK;
    uintptr_t ip = _Unwind_GetIP(ctx);
    if (ip) r->pc[r->npc++] = ip - 1;             // (the call instruction, not the return address)
    return _URC_NO_REASON;
}
static uint64_t tern_thread_id(void) {
#ifdef __APPLE__
    uint64_t id = 0;
    pthread_threadid_np(NULL, &id);
    return id;
#elif defined(_WIN32)
    return GetCurrentThreadId();
#else
    return (uint64_t)syscall(SYS_gettid);
#endif
}
// called by tern_panic (tern_report_on set): record this error
static void tern_report_capture(int line) {
    if (tern_reporting) return;
    tern_report *r = (tern_report *)calloc(1, sizeof *r);
    if (!r) return;
    snprintf(r->msg, sizeof r->msg, "%s", tern_panic_msg);
    r->line = line;
    if (_Unwind_Backtrace) _Unwind_Backtrace(tern_report_frame, r);
    r->thread_id = tern_thread_id();
    r->task_id = tern_report_task_id ? tern_report_task_id() : 0;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    r->time_ns = (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
    if (tern_report_locals) r->nloc = tern_report_locals(r->loc, (int)sizeof r->loc);
    pthread_mutex_lock(&tern_rq_mu);
    tern_rq_last = *r;
    tern_rq_have_last = true;
    if (!tern_report_fn || tern_rq_n >= TERN_REPORT_QUEUE) {
        if (tern_report_fn) tern_rq_dropped++;
        pthread_mutex_unlock(&tern_rq_mu);
        free(r);
        return;
    }
    if (tern_rq_tail) tern_rq_tail->next = r; else tern_rq_head = r;
    tern_rq_tail = r;
    tern_rq_n++;
    pthread_cond_signal(&tern_rq_cv);
    pthread_mutex_unlock(&tern_rq_mu);
}

// ---- the executable's identity, for symbolicating reports elsewhere (computed once)
static uintptr_t tern_image_base, tern_image_slide;
static char tern_build_id[72];
#if !defined(__APPLE__) && !defined(_WIN32)
static int tern_phdr_image(struct dl_phdr_info *info, size_t size, void *arg) {
    (void)size; (void)arg;
    tern_image_slide = (uintptr_t)info->dlpi_addr;
    tern_image_base = (uintptr_t)info->dlpi_addr;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type == PT_LOAD) { tern_image_base = (uintptr_t)info->dlpi_addr + ph->p_vaddr; break; }
    }
    for (int i = 0; i < info->dlpi_phnum; i++) {       // the GNU build id note
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_NOTE) continue;
        const char *p = (const char *)(info->dlpi_addr + ph->p_vaddr), *end = p + ph->p_memsz;
        while (p + sizeof(ElfW(Nhdr)) <= end) {
            const ElfW(Nhdr) *nh = (const ElfW(Nhdr) *)p;
            const unsigned char *name = (const unsigned char *)(nh + 1);
            const unsigned char *desc = name + ((nh->n_namesz + 3) & ~3u);
            if (nh->n_type == NT_GNU_BUILD_ID && nh->n_namesz == 4 && !memcmp(name, "GNU", 4)) {
                for (uint32_t k = 0; k < nh->n_descsz && 2 * k + 2 < sizeof tern_build_id; k++)
                    snprintf(tern_build_id + 2 * k, 3, "%02x", desc[k]);
                return 1;
            }
            p = (const char *)desc + ((nh->n_descsz + 3) & ~3u);
        }
    }
    return 1;                                         // (the executable comes first)
}
#endif
static void tern_image_info(void) {
    static bool done;
    if (done) return;
    done = true;
#ifdef __APPLE__
    const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(0);
    tern_image_base = (uintptr_t)mh;
    tern_image_slide = (uintptr_t)_dyld_get_image_vmaddr_slide(0);
    const char *lc = (const char *)(mh + 1);
    for (uint32_t i = 0; mh && i < mh->ncmds; i++) {
        const struct load_command *c = (const struct load_command *)lc;
        if (c->cmd == LC_UUID) {
            const uint8_t *u = ((const struct uuid_command *)c)->uuid;
            for (int k = 0; k < 16; k++) snprintf(tern_build_id + 2 * k, 3, "%02x", u[k]);
            break;
        }
        lc += c->cmdsize;
    }
#elif defined(_WIN32)
    // (a PE file has no build id of its own unless it has a PDB: the pair symbol servers file it under)
    const char *m = (const char *)GetModuleHandleW(NULL);
    const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(m + ((const IMAGE_DOS_HEADER *)m)->e_lfanew);
    tern_image_base = (uintptr_t)m;
    tern_image_slide = (uintptr_t)m - (uintptr_t)nt->OptionalHeader.ImageBase;
    snprintf(tern_build_id, sizeof tern_build_id, "%08lx%lx", nt->FileHeader.TimeDateStamp, nt->OptionalHeader.SizeOfImage);
#else
    dl_iterate_phdr(tern_phdr_image, NULL);
#endif
}

// ---- delivery
static void tern_report_add(Str_t **s, const char *p) {
    str_append_raw(s, p, (int64_t)strlen(p));
    str_append_raw(s, "\x1f", 1);
}
static void tern_report_add_int(Str_t **s, int64_t v) {
    char b[24];
    str_append_raw(s, b, tern_itoa(b, v));
    str_append_raw(s, "\x1f", 1);
}
// message, file, line, function, image base, slide, build id, task, thread, time, locals, then
// pairs of (pc, function) for the frames: Tern functions by their Tern names, others by
// their C symbols (empty when unknown)
static Str_t *tern_report_encode(const tern_report *r) {
    tern_image_info();
    if (tern_nsyms < 0) tern_load_syms();
    Str_t *s = TERN_EMPTY_STR;
    int file = r->line >> TERN_LINE_BITS, line = r->line & ((1 << TERN_LINE_BITS) - 1);
    tern_report_add(&s, r->msg);
    tern_report_add(&s, file < tern_nsrcfiles && tern_srcfiles ? tern_srcfiles[file] : "");
    tern_report_add_int(&s, line);
    const char *top = tern_static_fn(r->line);
    if (!top) top = "";
    for (int i = 0; i < r->npc && !*top; i++) {
        const char *t = tern_pc_name(r->pc[i]);
        if (t) top = t;
    }
    tern_report_add(&s, top);
    tern_report_add_int(&s, (int64_t)tern_image_base);
    tern_report_add_int(&s, (int64_t)tern_image_slide);
    tern_report_add(&s, tern_build_id);
    tern_report_add_int(&s, (int64_t)r->task_id);
    tern_report_add_int(&s, (int64_t)r->thread_id);
    tern_report_add_int(&s, r->time_ns);
    str_append_raw(&s, r->loc, r->nloc);                // (the task-locals: one field)
    str_append_raw(&s, "\x1f", 1);
    for (int i = 0; i < r->npc; i++) {
        const char *t = tern_pc_name(r->pc[i]);
        const char *sym = t ? t : tern_pc_symbol(r->pc[i]);
        tern_report_add_int(&s, (int64_t)r->pc[i]);
        tern_report_add(&s, sym ? sym : "");
    }
    return s;
}
static void *tern_report_thread(void *arg) {
    (void)arg;
    tern_reporting = true;
    for (;;) {
        pthread_mutex_lock(&tern_rq_mu);
        while (!tern_rq_head && !tern_rq_quit) pthread_cond_wait(&tern_rq_cv, &tern_rq_mu);
        if (!tern_rq_head) {            // (released here: freeing Tern values needs a Tern thread)
            tern_fnv *f = tern_report_fn;
            tern_report_fn = NULL;
            tern_rq_quit = 0;
            pthread_mutex_unlock(&tern_rq_mu);
            if (f) rl_fn(f);
            pthread_mutex_lock(&tern_rq_mu);
            tern_rq_quit = 2;
            pthread_cond_broadcast(&tern_rq_idle);
            pthread_mutex_unlock(&tern_rq_mu);
            continue;
        }
        tern_report *r = tern_rq_head;
        tern_rq_head = r->next;
        if (!tern_rq_head) tern_rq_tail = NULL;
        tern_rq_n--;
        tern_fnv *f = tern_report_fn;
        rt_fn(f);
        tern_rq_busy = 1;
        pthread_mutex_unlock(&tern_rq_mu);
        Str_t *s = tern_report_encode(r);
        free(r);
        tern_jmp_buf jb;
        tern_catch = &jb;
        if (!tern_setjmp(jb)) ((void (*)(tern_fnv *, Str_t *))f->code)(f, s);   // (a failing handler: dropped)
        tern_catch = NULL;
        rl_s(s);
        rl_fn(f);
        pthread_mutex_lock(&tern_rq_mu);
        tern_rq_busy = 0;
        pthread_cond_broadcast(&tern_rq_idle);
        pthread_mutex_unlock(&tern_rq_mu);
    }
    return NULL;
}
// before the program exits: wait (up to 3 seconds) for the queued reports to be delivered,
// then (at the normal end) let go of the handler
static void tern_report_drain_now(bool release) {
    if (tern_reporting) return;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 3;
    pthread_mutex_lock(&tern_rq_mu);
    while ((tern_rq_head || tern_rq_busy) &&
           pthread_cond_timedwait(&tern_rq_idle, &tern_rq_mu, &ts) != ETIMEDOUT) {}
    if (release && tern_report_fn && !tern_rq_head && !tern_rq_busy) {
        tern_rq_quit = 1;
        pthread_cond_signal(&tern_rq_cv);
        while (tern_rq_quit != 2 && pthread_cond_timedwait(&tern_rq_idle, &tern_rq_mu, &ts) != ETIMEDOUT) {}
    }
    pthread_mutex_unlock(&tern_rq_mu);
}
// os.on_error(f): from now on, reports go to f (a later call replaces it)
static void tern_os_on_error(tern_fnv *f) {
    rt_fn(f);
    pthread_mutex_lock(&tern_rq_mu);
    tern_fnv *old = tern_report_fn;
    tern_report_fn = f;
    pthread_mutex_unlock(&tern_rq_mu);
    __atomic_store_n(&tern_report_on, 1, __ATOMIC_RELEASE);
    tern_report_drain = tern_report_drain_now;
    if (old) { rl_fn(old); return; }                // (the delivery thread is running)
    pthread_attr_t attr;
#ifdef TERN_PORTABLE
    tern_stack_attr(&attr);
#else
    // a stack slot of its own (the heap at its bottom), like the blocking pool's threads
    size_t sz = TERN_STACK;
    char *p = (char *)mmap(NULL, 2 * sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) tern_oom();
    char *a = (char *)(((uintptr_t)p + sz - 1) & ~(uintptr_t)(sz - 1));
    mprotect(a + TERN_STACK_GUARD - (size_t)getpagesize(), (size_t)getpagesize(), PROT_NONE);
    pthread_attr_init(&attr);
    pthread_attr_setstack(&attr, a + TERN_STACK_GUARD, TERN_STACK - TERN_STACK_GUARD);
#endif
    pthread_t th;
    int rc = tern_thread_create(&th, &attr, tern_report_thread, NULL);
    pthread_attr_destroy(&attr);
    if (rc) tern_thread_failed(rc);
    pthread_detach(th);
}
// os.last_error_report(): the most recent report, encoded ("" if there's none)
static Str_t *tern_os_last_report(void) {
    __atomic_store_n(&tern_report_on, 1, __ATOMIC_RELEASE);   // (recording starts with the first call)
    pthread_mutex_lock(&tern_rq_mu);
    tern_report r = tern_rq_last;
    bool have = tern_rq_have_last;
    pthread_mutex_unlock(&tern_rq_mu);
    return have ? tern_report_encode(&r) : TERN_EMPTY_STR;
}
#else
static void tern_os_on_error(tern_fnv *f) { (void)f; }
static Str_t *tern_os_last_report(void) { return TERN_EMPTY_STR; }
#endif

// ---------------------------------------------------------------- os.at_exit
// Tern functions run when the program ends through exit() (main returning, os.exit, a
// runtime error), the last added first; a runtime error in one is printed and the others
// still run. They run on a thread with a Tern stack slot of its own (the exiting thread may
// have none), which exit waits for.
static tern_fnv **tern_exit_fns;
static int tern_exit_n, tern_exit_cap, tern_exit_lock;
static bool tern_exit_hooked;
static void *tern_exit_thread(void *arg) {
    (void)arg;
    for (;;) {
        tern_spin_lock(&tern_exit_lock);
        tern_fnv *f = tern_exit_n ? tern_exit_fns[--tern_exit_n] : NULL;
        tern_spin_unlock(&tern_exit_lock);
        if (!f) return NULL;
#ifndef TERN_NO_SJLJ
        tern_jmp_buf jb;
        tern_jmp_buf *outer = tern_catch;
        tern_catch = &jb;
        if (!tern_setjmp(jb)) ((void (*)(tern_fnv *))f->code)(f);
        else { fflush(stdout); fprintf(stderr, "%s (in a function os.at_exit runs)\n", tern_panic_msg); }
        tern_catch = outer;
#else
        ((void (*)(tern_fnv *))f->code)(f);
#endif
        rl_fn(f);                                    // (the reference os.at_exit took; counted as a leak otherwise)
    }
}
// From a task (the end of main, while the scheduler still runs): the functions run right on
// the task, so they can use tasks (wait for a background task to stop) like any other code.
static void tern_os_run_at_exit_here(void) {
    if (tern_exit_n) tern_exit_thread(NULL);
}
static void tern_os_run_at_exit(void) {
    if (!tern_exit_n) return;                      // (also called by tern_finish, before exit's atexit)
#if defined(TERN_NO_THREADS) || defined(__wasm__)
    tern_exit_thread(NULL);
#else
    pthread_attr_t attr;
#ifdef TERN_PORTABLE
    tern_stack_attr(&attr);
#else
    size_t sz = TERN_STACK;                          // (a slot of its own, as for on_error's thread)
    char *p = (char *)mmap(NULL, 2 * sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return;
    char *a = (char *)(((uintptr_t)p + sz - 1) & ~(uintptr_t)(sz - 1));
    mprotect(a + TERN_STACK_GUARD - (size_t)getpagesize(), (size_t)getpagesize(), PROT_NONE);
    pthread_attr_init(&attr);
    pthread_attr_setstack(&attr, a + TERN_STACK_GUARD, TERN_STACK - TERN_STACK_GUARD);
#endif
    pthread_t th;
    int rc = tern_thread_create(&th, &attr, tern_exit_thread, NULL);
    pthread_attr_destroy(&attr);
    if (!rc) pthread_join(th, NULL);
#endif
}
static void tern_os_at_exit(tern_fnv *f) {
    rt_fn(f);
    tern_spin_lock(&tern_exit_lock);
    if (tern_exit_n == tern_exit_cap) {
        tern_exit_cap = tern_exit_cap ? tern_exit_cap * 2 : 8;
        tern_exit_fns = (tern_fnv **)realloc(tern_exit_fns, sizeof(tern_fnv *) * (size_t)tern_exit_cap);
        if (!tern_exit_fns) tern_oom();
    }
    tern_exit_fns[tern_exit_n++] = f;
    bool first = !tern_exit_hooked;
    tern_exit_hooked = true;
    tern_spin_unlock(&tern_exit_lock);
    if (first) atexit(tern_os_run_at_exit);
}
