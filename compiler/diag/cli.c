// C helpers for the `tern` command (compiler/main.tn).
#include "cli.h"
#include <stdio.h>

void tern_cli_eprint(const char* s) {
    fputs(s, stderr);
    fputc('\n', stderr);
}

// A 128-bit FNV-1a hash of s, as 32 hex digits (the build cache's key).
const char* tern_cli_hash(const char* s) {
    static char out[33];
    uint64_t a = 0xcbf29ce484222325ULL, b = 0x84222325cbf29ce4ULL;
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        a = (a ^ *p) * 0x100000001b3ULL;
        b = (b ^ *p) * 0x100000001b3ULL;
        b ^= b >> 29;
    }
    snprintf(out, sizeof out, "%016llx%016llx", (unsigned long long)a, (unsigned long long)b);
    return out;
}
