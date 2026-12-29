#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

enum { SLOT_EMPTY = 0, SLOT_FULL = 1, SLOT_TOMB = 2 };

typedef struct {
    int64_t *keys;
    int64_t *vals;
    uint8_t *state;
    size_t cap;
    size_t len;
    size_t used;
} HashMap;

static inline uint64_t hash_i64(int64_t k) {
    uint64_t x = (uint64_t)k;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return x;
}

static HashMap hm_with_capacity(size_t need) {
    size_t cap = 16;
    while (cap * 7u / 10u < need) cap <<= 1;
    HashMap m;
    m.keys = (int64_t *)malloc(cap * sizeof(int64_t));
    m.vals = (int64_t *)malloc(cap * sizeof(int64_t));
    m.state = (uint8_t *)calloc(cap, 1);
    if (!m.keys || !m.vals || !m.state) abort();
    m.cap = cap;
    m.len = 0;
    m.used = 0;
    return m;
}

static void hm_free(HashMap *m) {
    free(m->keys);
    free(m->vals);
    free(m->state);
}

static void hm_rehash(HashMap *m, size_t new_cap) {
    int64_t *nk = (int64_t *)malloc(new_cap * sizeof(int64_t));
    int64_t *nv = (int64_t *)malloc(new_cap * sizeof(int64_t));
    uint8_t *ns = (uint8_t *)calloc(new_cap, 1);
    if (!nk || !nv || !ns) abort();
    size_t mask = new_cap - 1u;
    for (size_t i = 0; i < m->cap; i++) {
        if (m->state[i] == SLOT_FULL) {
            size_t idx = (size_t)hash_i64(m->keys[i]) & mask;
            while (ns[idx] == SLOT_FULL) idx = (idx + 1u) & mask;
            nk[idx] = m->keys[i];
            nv[idx] = m->vals[i];
            ns[idx] = SLOT_FULL;
        }
    }
    free(m->keys);
    free(m->vals);
    free(m->state);
    m->keys = nk;
    m->vals = nv;
    m->state = ns;
    m->cap = new_cap;
    m->used = m->len;
}

static void hm_insert(HashMap *m, int64_t k, int64_t v) {
    if ((m->used + 1u) * 10u >= m->cap * 7u) {
        hm_rehash(m, m->cap << 1);
    }
    size_t mask = m->cap - 1u;
    size_t idx = (size_t)hash_i64(k) & mask;
    size_t first_tomb = (size_t)-1;
    for (;;) {
        uint8_t s = m->state[idx];
        if (s == SLOT_EMPTY) {
            size_t dst = (first_tomb != (size_t)-1) ? first_tomb : idx;
            if (first_tomb == (size_t)-1) m->used++;
            m->keys[dst] = k;
            m->vals[dst] = v;
            m->state[dst] = SLOT_FULL;
            m->len++;
            return;
        }
        if (s == SLOT_FULL && m->keys[idx] == k) {
            m->vals[idx] = v;
            return;
        }
        if (s == SLOT_TOMB && first_tomb == (size_t)-1) {
            first_tomb = idx;
        }
        idx = (idx + 1u) & mask;
    }
}

static int64_t hm_get_or(const HashMap *m, int64_t k, int64_t def) {
    size_t mask = m->cap - 1u;
    size_t idx = (size_t)hash_i64(k) & mask;
    for (;;) {
        uint8_t s = m->state[idx];
        if (s == SLOT_EMPTY) return def;
        if (s == SLOT_FULL && m->keys[idx] == k) return m->vals[idx];
        idx = (idx + 1u) & mask;
    }
}

static int hm_remove(HashMap *m, int64_t k) {
    size_t mask = m->cap - 1u;
    size_t idx = (size_t)hash_i64(k) & mask;
    for (;;) {
        uint8_t s = m->state[idx];
        if (s == SLOT_EMPTY) return 0;
        if (s == SLOT_FULL && m->keys[idx] == k) {
            m->state[idx] = SLOT_TOMB;
            m->len--;
            return 1;
        }
        idx = (idx + 1u) & mask;
    }
}

int main(void) {
    const int64_t n = 1000000;
    HashMap m = hm_with_capacity((size_t)n);

    for (int64_t i = 0; i < n; i++) {
        int64_t k = (int64_t)(((uint64_t)i * 2654435761ULL) & 2147483647ULL);
        hm_insert(&m, k, i * 3 + 7);
    }

    int64_t acc = 0;
    for (int64_t i = 0; i < n; i++) {
        int64_t k = (int64_t)(((uint64_t)i * 2654435761ULL) & 2147483647ULL);
        acc += hm_get_or(&m, k, 0);
    }

    for (int64_t i = 0; i < 500000; i++) {
        int64_t k = (int64_t)(((uint64_t)i * 2654435761ULL) & 2147483647ULL);
        hm_remove(&m, k);
    }

    printf("%lld\n", (long long)(acc + (int64_t)m.len));
    hm_free(&m);
    return 0;
}
