#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static void qsort_i64(int64_t *a, int64_t lo0, int64_t hi0) {
    int64_t lo = lo0;
    int64_t hi = hi0;
    while (lo < hi) {
        int64_t mid = lo + ((hi - lo) >> 1);
        int64_t pivot = a[mid];
        int64_t i = lo;
        int64_t j = hi;
        while (i <= j) {
            while (a[i] < pivot) i++;
            while (a[j] > pivot) j--;
            if (i <= j) {
                int64_t tmp = a[i];
                a[i] = a[j];
                a[j] = tmp;
                i++;
                j--;
            }
        }
        if (j - lo < hi - i) {
            if (lo < j) qsort_i64(a, lo, j);
            lo = i;
        } else {
            if (i < hi) qsort_i64(a, i, hi);
            hi = j;
        }
    }
}

int main(void) {
    const int64_t n = 2000000;
    int64_t *a = (int64_t *)malloc((size_t)n * sizeof(int64_t));
    if (!a) return 1;

    uint64_t st = 42;
    for (int64_t i = 0; i < n; i++) {
        st = (st * 1103515245ULL + 12345ULL) & 2147483647ULL;
        a[i] = (int64_t)st;
    }

    qsort_i64(a, 0, n - 1);

    uint64_t checksum = 0;
    for (int64_t i = 0; i < n; i++) {
        if (i > 0 && a[i - 1] > a[i]) {
            free(a);
            return 2;
        }
        checksum = (checksum * 31ULL + (uint64_t)a[i]) & 2147483647ULL;
    }
    printf("%llu\n", (unsigned long long)checksum);
    free(a);
    return 0;
}
