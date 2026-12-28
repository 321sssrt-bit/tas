#include <stdint.h>
#include <stdio.h>

static int64_t lcg_tail(int64_t n, int64_t state) {
    if (n <= 0) return state;
    int64_t next = (state * 1103515245LL + 12345LL) & 2147483647LL;
    return lcg_tail(n - 1, next);
}

int main(void) {
    int64_t out = lcg_tail(50000000LL, 42LL);
    printf("%lld\n", (long long)out);
    return 0;
}
