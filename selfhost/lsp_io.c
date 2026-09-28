// C helpers for the Tern language server (selfhost/lsp.tn).
#include "lsp_io.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

// Reads one message's headers; returns its Content-Length, or -1 at end of input.
int64_t lsp_read_header(void) {
    char line[1024];
    int64_t len = -1;
    for (;;) {
        if (!fgets(line, sizeof line, stdin)) return -1;
        if (line[0] == '\r' || line[0] == '\n') {
            if (len >= 0) return len;
            continue;
        }
        if (strncasecmp(line, "Content-Length:", 15) == 0) len = atoll(line + 15);
    }
}

// Exactly n bytes of stdin (fewer at end of input), as a malloc'd string.
char* lsp_read_body(int64_t n) {
    char* buf = malloc((size_t)n + 1);
    size_t got = fread(buf, 1, (size_t)n, stdin);
    buf[got] = 0;
    return buf;
}

void lsp_write(const char* body) {
    fprintf(stdout, "Content-Length: %zu\r\n\r\n%s", strlen(body), body);
    fflush(stdout);
}

// Runs a shell command (stdin from /dev/null, stderr dropped) and returns its stdout.
char* lsp_capture(const char* cmd) {
    size_t n = strlen(cmd);
    char* full = malloc(n + 32);
    snprintf(full, n + 32, "%s </dev/null 2>/dev/null", cmd);
    FILE* p = popen(full, "r");
    free(full);
    size_t cap = 4096, len = 0;
    char* out = malloc(cap);
    if (p) {
        size_t k;
        while ((k = fread(out + len, 1, cap - len - 1, p)) > 0) {
            len += k;
            if (cap - len < 2) out = realloc(out, cap *= 2);
        }
        pclose(p);
    }
    out[len] = 0;
    return out;
}

char* lsp_cwd(void) {
    char* buf = malloc(PATH_MAX);
    if (!getcwd(buf, PATH_MAX)) strcpy(buf, ".");
    return buf;
}

void lsp_log(const char* s) {        // stderr: the client shows it in its output panel
    fputs(s, stderr);
    fputc('\n', stderr);
}
