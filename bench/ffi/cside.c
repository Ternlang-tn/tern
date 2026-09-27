// The C side of the FFI benchmarks: a tiny function that can't be inlined across the call.
#include <stdint.h>
#include <string.h>
int64_t mix(int64_t acc, int64_t i) { return (acc ^ i) * 31 + 7; }
int64_t len_of(const char *s) { return (int64_t)strlen(s); }
