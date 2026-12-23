// C helpers for the formatter (selfhost/fmt_source.tn).
#include "fmt_io.h"
#include <stdio.h>

void tern_fmt_eprint(const char* s) {
    fputs(s, stderr);
    fputc('\n', stderr);
}
