#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static int64_t sum_passes(const int64_t *v, int64_t len, int64_t passes) {
    int64_t acc = 0;
    for (int64_t p = 0; p < passes; p++) {
        for (int64_t i = 0; i < len; i++) {
            acc += v[i];
        }
    }
    return acc;
}

int main(void) {
    const int64_t n = 1000000;
    int64_t *v = (int64_t *)malloc((size_t)n * sizeof(int64_t));
    if (!v) return 1;
    for (int64_t i = 0; i < n; i++) {
        v[i] = (i * 17 + 3) % 997;
    }
    int64_t total = sum_passes(v, n, 500);
    printf("%lld\n", (long long)total);
    free(v);
    return 0;
}
