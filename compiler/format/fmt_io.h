// C helpers for the formatter (selfhost/fmt_source.tn): what Tern's std doesn't cover yet.
#include <stdint.h>

int64_t tern_fmt_is_dir(const char* path);
void tern_fmt_eprint(const char* s);
