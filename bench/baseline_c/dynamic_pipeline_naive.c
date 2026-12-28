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

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <N> <seed>\n", argv[0]);
        return 1;
    }
    int64_t n = strtoll(argv[1], NULL, 10);
    int64_t state = strtoll(argv[2], NULL, 10);
    if (n < 0) {
        fprintf(stderr, "invalid N: %lld\n", (long long)n);
        return 1;
    }
    if (n == 0) {
        printf("0\n");
        return 0;
    }

    int64_t *a = (int64_t *)malloc((size_t)n * sizeof(int64_t));
    if (!a) return 1;

    uint64_t ustate = (uint64_t)state;
    for (int64_t i = 0; i < n; i++) {
        ustate = (ustate * 1103515245ULL + 12345ULL) & 2147483647ULL;
        a[i] = (int64_t)ustate;
    }

    if (n > 1) {
        qsort_i64(a, 0, n - 1);
    }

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
