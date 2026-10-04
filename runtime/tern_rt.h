// The Tern runtime. Generated programs include this whole directory (the compiler
// inlines these files in order, so every program is one self-contained C file).
#include "base.h"
#include "memory.h"
#include "arrays.h"
#include "strings.h"
#include "simd.h"                        // bytes16 (std simd)
#include "fn.h"
#include "json.h"
#include "std.h"
#include "proc.h"                        // os.spawn, os.cwd / chdir / setenv, fs.temp_dir / copy / remove_all
#include "db.h"
#include "db_later.h"                    // import sqlite: exec_later / flush (write-behind)
#include "random.h"
#include "panic.h"
#include "ops.h"
#include "sched.h"
#include "stacks.h"
#include "report.h"                      // os.on_error: error reports
#ifdef TERN_WITH_ASYNC
#include "async.h"
#else
#ifdef TERN_WITH_SHARED
#include "shared.h"                      // shared[T] without tasks
#endif
#define TERN_SCOPE_ENTER() ((void)0)     // (with tasks: code inside `parallel:` waits like a thread)
#define TERN_SCOPE_EXIT() ((void)0)
static inline uint64_t tern_cur_task_id(void) { return 0; }   // task.id() outside tasks
#endif
#ifdef TERN_WITH_SQLITE
#include "db_writer.h"                   // import sqlite: write batches and group commit (after async.h)
#endif
#include "cells.h"                       // task.atomic, task.shared_map
#include "locals.h"                      // task.local_set / local_get
#if defined(TERN_STD_TLS) && defined(TERN_WITH_ASYNC)
#include "tls.h"                         // import tls (OpenSSL)
#endif
#ifdef TERN_WITH_HTTP
#include "http.h"
#endif
#if defined(TERN_STD_HTTP) || defined(TERN_WITH_WEB)
#include "http_text.h"                   // import http: request / response text lookups
#endif
#ifdef TERN_WITH_WEB
#include "web.h"                         // http's engine (needs TERN_WITH_ASYNC)
#endif
#ifdef TERN_STD_CRYPTO
#include "crypto.h"                      // import crypto
#endif
#ifdef TERN_STD_COMPRESS
#include "compress.h"                    // import compress (zstd: runtime/vendor/zstd)
#endif
#if defined(TERN_STD_PG) && defined(TERN_WITH_ASYNC)
#include "pg.h"                          // import pg
#endif
#if defined(TERN_STD_TIME) || defined(TERN_STD_LOG)
#include "clock.h"                       // time formatting / parsing, log
#endif
#ifdef TERN_STD_HTML
#include "html.h"                        // import html
#endif
#ifdef TERN_STD_URL
#include "url.h"                         // import url
#endif
#ifdef TERN_STD_TOML
#include "toml.h"                        // import toml
#endif
#ifdef TERN_STD_BINARY
#include "binary.h"                      // import binary
#endif
#ifdef TERN_STD_TERM
#include "term.h"                        // import term
#endif
#include "init.h"
