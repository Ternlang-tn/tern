// The Tern runtime. Generated programs include this whole directory (the compiler
// inlines these files in order, so every program is one self-contained C file).
#include "base.h"
#include "memory.h"
#include "arrays.h"
#include "strings.h"
#include "fn.h"
#include "json.h"
#include "std.h"
#include "db.h"
#include "random.h"
#include "panic.h"
#include "sched.h"
#include "stacks.h"
#ifdef TERN_WITH_HTTP
#include "http.h"
#endif
#include "init.h"
