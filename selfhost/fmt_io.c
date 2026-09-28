// C helpers for the formatter (selfhost/fmt_source.tn).
#include "fmt_io.h"
#include <stdio.h>
#include <sys/stat.h>

int64_t tern_fmt_is_dir(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

void tern_fmt_eprint(const char* s) {
    fputs(s, stderr);
    fputc('\n', stderr);
}
