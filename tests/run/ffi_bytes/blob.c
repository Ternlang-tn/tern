#include "blob.h"
#include <stdlib.h>
// n bytes 0, 1, 2, ... (mod 256): binary data with NULs in it; its length through *len
void *blob_make(int64_t n, int64_t *len) {
    unsigned char *p = malloc(n > 0 ? (size_t)n : 1);
    for (int64_t i = 0; i < n; i++) p[i] = (unsigned char)(i % 256);
    *len = n;
    return p;
}
void blob_free(void *p) { free(p); }
