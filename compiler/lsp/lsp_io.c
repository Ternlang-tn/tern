// C helpers for the Tern language server (compiler/lsp/lsp.tn).
#include "lsp_io.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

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

void lsp_log(const char* s) {        // stderr: the client shows it in its output panel
    fputs(s, stderr);
    fputc('\n', stderr);
}
