#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    int64_t *data;
    size_t len;
    size_t cap;
} BinaryHeap;

static BinaryHeap bh_with_capacity(size_t cap) {
    BinaryHeap h;
    h.data = (int64_t *)malloc(cap * sizeof(int64_t));
    if (!h.data) abort();
    h.len = 0;
    h.cap = cap;
    return h;
}

static inline void bh_push(BinaryHeap *h, int64_t val) {
    if (h->len == h->cap) {
        size_t ncap = h->cap ? h->cap * 2u : 16u;
        int64_t *nd = (int64_t *)realloc(h->data, ncap * sizeof(int64_t));
        if (!nd) abort();
        h->data = nd;
        h->cap = ncap;
    }
    size_t i = h->len++;
    while (i > 0) {
        size_t p = (i - 1u) >> 1;
        if (h->data[p] >= val) break;
        h->data[i] = h->data[p];
        i = p;
    }
    h->data[i] = val;
}

static inline int64_t bh_pop(BinaryHeap *h) {
    if (h->len == 0) return 0;
    int64_t top = h->data[0];
    int64_t last = h->data[--h->len];
    if (h->len > 0) {
        size_t i = 0;
        size_t n = h->len;
        for (;;) {
            size_t l = (i << 1) + 1u;
            if (l >= n) break;
            size_t r = l + 1u;
            size_t best = (r < n && h->data[r] > h->data[l]) ? r : l;
            if (last >= h->data[best]) break;
            h->data[i] = h->data[best];
            i = best;
        }
        h->data[i] = last;
    }
    return top;
}

int main(void) {
    const int64_t n = 1000000;
    BinaryHeap h = bh_with_capacity((size_t)n);

    uint64_t st = 42;
    for (int64_t i = 0; i < n; i++) {
        st = (st * 1103515245ULL + 12345ULL) & 2147483647ULL;
        bh_push(&h, (int64_t)st);
    }

    int64_t prev = INT64_MAX;
    uint64_t checksum = 0;
    for (int64_t i = 0; i < n; i++) {
        int64_t x = bh_pop(&h);
        if (x > prev) {
            free(h.data);
            return 2;
        }
        prev = x;
        checksum = (checksum * 31ULL + (uint64_t)x) & 2147483647ULL;
    }

    printf("%llu\n", (unsigned long long)checksum);
    free(h.data);
    return 0;
}
