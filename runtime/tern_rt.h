// The Tern runtime. Generated programs include this whole directory (the compiler
// inlines these files in order, so every program is one self-contained C file).
#include "base.h"
#include "memory.h"
#include "arrays.h"
#include "strings.h"
#include "fn.h"
#include "json.h"
#include "std.h"
#include "proc.h"                        // os.spawn, os.cwd / chdir / setenv, fs.temp_dir / copy / remove_all
#include "db.h"
#include "random.h"
#include "panic.h"
#include "ops.h"
#include "sched.h"
#include "stacks.h"
#ifdef TERN_WITH_ASYNC
#include "async.h"
#else
#define TERN_SCOPE_ENTER() ((void)0)     // (with tasks: code inside `parallel:` waits like a thread)
#define TERN_SCOPE_EXIT() ((void)0)
#endif
#if defined(TERN_STD_TLS) && defined(TERN_WITH_ASYNC)
#include "tls.h"                         // import tls (OpenSSL)
#endif
#ifdef TERN_WITH_HTTP
#include "http.h"
#endif
#ifdef TERN_WITH_WEB
#include "web.h"                         // import web (needs TERN_WITH_ASYNC)
#endif
#if defined(TERN_STD_CRYPTO) || defined(TERN_STD_PG)
#include "crypto.h"                      // import crypto (pg's SCRAM login uses it too)
#endif
#if defined(TERN_STD_PG) && defined(TERN_WITH_ASYNC)
#include "pg.h"                          // import pg
#endif
#if defined(TERN_STD_TIME) || defined(TERN_STD_LOG)
#include "clock.h"                       // time formatting / parsing, log
#endif
#include "init.h"
