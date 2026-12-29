#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    int64_t *data;
    int64_t len;
    int64_t cap;
} Vec;

static Vec vec_with_capacity(int64_t cap) {
    Vec v;
    v.data = (int64_t *)malloc((size_t)cap * sizeof(int64_t));
    if (!v.data) abort();
    v.len = 0;
    v.cap = cap;
    return v;
}

static inline void vec_push(Vec *v, int64_t x) {
    if (v->len == v->cap) {
        int64_t ncap = v->cap ? v->cap * 2 : 16;
        int64_t *nd = (int64_t *)realloc(v->data, (size_t)ncap * sizeof(int64_t));
        if (!nd) abort();
        v->data = nd;
        v->cap = ncap;
    }
    v->data[v->len++] = x;
}

static void vec_free(Vec *v) {
    free(v->data);
    v->data = NULL;
    v->len = 0;
    v->cap = 0;
}

int main(void) {
    const int64_t n = 1000000;
    int64_t total = 0;
    for (int64_t r = 0; r < 500; r++) {
        Vec v = vec_with_capacity(n);
        for (int64_t i = 0; i < n; i++) {
            vec_push(&v, (i * 17 + r) % 997);
        }
        int64_t s = 0;
        for (int64_t i = 0; i < v.len; i++) {
            s += v.data[i];
        }
        total += s;
        vec_free(&v);
    }
    printf("%lld\n", (long long)total);
    return 0;
}
