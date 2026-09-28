// Tern runtime: includes, macros, and forward declarations.
// Tern runtime: reference counting + copy-on-write storage, and a work-stealing
// scheduler for `scope { spawn ... }`. Included verbatim into generated C.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE          // memmem, M_PI on glibc
#endif
// Build modes (defined by the compiler before this file):
//   TERN_PORTABLE     heap found through thread-local storage, region placed anywhere:
//                     Tern code can run on any thread (libraries, iOS, Android, wasm)
//   TERN_NO_THREADS   one thread: `parallel` tasks run one after another (wasm)
//   TERN_NO_SJLJ      no setjmp/longjmp: a runtime error always ends the program (wasm)
//   TERN_WITH_HTTP    the web server (only when the program calls http.serve)
#if defined(__wasm__)
#ifndef TERN_PORTABLE
#define TERN_PORTABLE 1
#endif
#if !defined(TERN_NO_THREADS) && !defined(__wasm_atomics__)
#define TERN_NO_THREADS 1    // plain wasm32-wasip1; wasm32-wasip1-threads (shared memory) has threads
#endif
#if !defined(TERN_NO_SJLJ) && !defined(TERN_WASM_SJLJ)
#define TERN_NO_SJLJ 1       // wasm libraries (TERN_WASM_SJLJ) unwind with wasm exceptions instead
#endif
#endif
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#ifndef TERN_NO_SJLJ
#include <setjmp.h>
#endif
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#ifdef TERN_WITH_SQLITE
#include <sqlite3.h>
#endif
#ifndef __wasm__
#include <sys/mman.h>
#endif
#include <fcntl.h>
#include <errno.h>
#ifdef TERN_WITH_HTTP
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#ifdef __APPLE__
#include <sys/event.h>
#else
#include <sys/epoll.h>
#endif
#endif

#if defined(__aarch64__)
#define TERN_RELAX() __asm__ volatile("yield")
#elif defined(__x86_64__)
#define TERN_RELAX() __builtin_ia32_pause()
#else
#define TERN_RELAX() ((void)0)
#endif

#define TERN_LIKELY(x) __builtin_expect(!!(x), 1)
#define TERN_UNLIKELY(x) __builtin_expect(!!(x), 0)

#ifdef TERN_NO_SJLJ
typedef struct { int unused; } tern_jmp_buf;
#define tern_setjmp(jb) 0
#else
typedef jmp_buf tern_jmp_buf;
#define tern_setjmp(jb) _setjmp(jb)
#endif
static __thread tern_jmp_buf *tern_catch;         // set while a web request (or an exported call) runs
static __thread char tern_panic_msg[256];
static int tern_exit_status;                       // main returning ends the program with this (a task failed unseen: 2)
__attribute__((noreturn, cold)) static void tern_fail(void);
__attribute__((noreturn, cold)) static void tern_panic(int line, const char *msg);
__attribute__((noreturn, cold)) static void tern_oob(int64_t i, int64_t n, int line);
