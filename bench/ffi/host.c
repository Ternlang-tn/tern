// Calls step() 200M times and count_char() 2M times, from C, into either library.
#include <stdint.h>
#include <stdio.h>
int64_t step(int64_t acc, int64_t i);
int64_t count_char(const char *s, const char *c);
int main(void) {
    int64_t acc = 0;
    for (int64_t i = 0; i < 200000000; i++) acc = step(acc, i);
    int64_t n = 0;
    for (int i = 0; i < 2000000; i++) n += count_char("the quick brown fox jumps over the lazy dog", "o");
    printf("%lld %lld\n", (long long)acc, (long long)n);
    return 0;
}
