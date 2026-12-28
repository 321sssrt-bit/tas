#include <stdint.h>
#include <stdio.h>

static int64_t sum_tail(int64_t n, int64_t acc) {
    if (n <= 0) return acc;
    return sum_tail(n - 1, acc + n);
}

int main(void) {
    int64_t total = sum_tail(50000000LL, 0LL);
    printf("%lld\n", (long long)total);
    return 0;
}
