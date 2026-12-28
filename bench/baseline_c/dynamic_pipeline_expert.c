#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define LCG_A 1103515245ULL
#define LCG_C 12345ULL
#define MASK31 0x7fffffffULL
#define HASH_B 31ULL

#define MSD_BITS 9
#define MSD_BUCKETS (1 << MSD_BITS)
#define MSD_SHIFT (31 - MSD_BITS) /* 22 */
#define LSD_BITS 11
#define LSD_RADIX (1 << LSD_BITS)
#define LSD_MASK (LSD_RADIX - 1)
#define MAX_THREADS 32

static uint32_t lcg_jump(uint64_t steps, uint64_t state) {
    uint64_t cur_a = LCG_A;
    uint64_t cur_c = LCG_C;
    uint64_t res_a = 1;
    uint64_t res_c = 0;
    while (steps > 0) {
        if (steps & 1ULL) {
            res_a = (res_a * cur_a) & MASK31;
            res_c = (res_c * cur_a + cur_c) & MASK31;
        }
        cur_c = (cur_c * cur_a + cur_c) & MASK31;
        cur_a = (cur_a * cur_a) & MASK31;
        steps >>= 1;
    }
    return (uint32_t)((res_a * (state & MASK31) + res_c) & MASK31);
}

static uint64_t pow_mod31(uint64_t base, uint64_t exp) {
    uint64_t res = 1;
    uint64_t cur = base & MASK31;
    while (exp > 0) {
        if (exp & 1ULL) res = (res * cur) & MASK31;
        cur = (cur * cur) & MASK31;
        exp >>= 1;
    }
    return res;
}

static uint32_t *alloc_u32_buf(size_t count) {
    size_t bytes = count * sizeof(uint32_t);
    if (bytes == 0) bytes = 64;
    void *ptr = NULL;
    if (bytes >= (2u << 20)) {
        size_t aligned = (bytes + (2u << 20) - 1u) & ~((size_t)(2u << 20) - 1u);
        if (posix_memalign(&ptr, 2u << 20, aligned) == 0) {
            madvise(ptr, aligned, MADV_HUGEPAGE);
            return (uint32_t *)ptr;
        }
    }
    return (uint32_t *)malloc(bytes);
}

static int detect_available_cpus(void) {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        int c = CPU_COUNT(&set);
        if (c > 0) return c > MAX_THREADS ? MAX_THREADS : c;
    }
    return 1;
}

typedef struct {
    int nthreads;
    size_t n;
    uint64_t seed;
    uint32_t *src;
    uint32_t *dst;
    uint32_t local_hist[MAX_THREADS][MSD_BUCKETS];
    uint32_t local_off[MAX_THREADS][MSD_BUCKETS];
    size_t b_start[MSD_BUCKETS];
    size_t b_end[MSD_BUCKETS];
    uint64_t b_hash[MSD_BUCKETS];
    uint32_t b_first[MSD_BUCKETS];
    uint32_t b_last[MSD_BUCKETS];
    int b_ok[MSD_BUCKETS];
    pthread_mutex_t start_mu;
    pthread_cond_t start_cv;
    int start_go;
    pthread_barrier_t barrier;
    _Alignas(64) atomic_int next_bucket;
} SharedCtx;

typedef struct {
    SharedCtx *ctx;
    int tid;
} ThreadSlot;

static void sort_bucket_lsd(uint32_t *arr, size_t len, uint32_t *tmp) {
    if (len <= 32) {
        for (size_t i = 1; i < len; i++) {
            uint32_t key = arr[i];
            size_t j = i;
            while (j > 0 && arr[j - 1] > key) {
                arr[j] = arr[j - 1];
                j--;
            }
            arr[j] = key;
        }
        return;
    }

    uint32_t cnt0[LSD_RADIX];
    uint32_t cnt1[LSD_RADIX];
    memset(cnt0, 0, sizeof(cnt0));
    memset(cnt1, 0, sizeof(cnt1));

    for (size_t i = 0; i < len; i++) {
        uint32_t v = arr[i];
        cnt0[v & LSD_MASK]++;
        cnt1[(v >> LSD_BITS) & LSD_MASK]++;
    }

    uint32_t s0 = 0, s1 = 0;
    for (int i = 0; i < LSD_RADIX; i++) {
        uint32_t c0 = cnt0[i];
        cnt0[i] = s0;
        s0 += c0;
        uint32_t c1 = cnt1[i];
        cnt1[i] = s1;
        s1 += c1;
    }

    for (size_t i = 0; i < len; i++) {
        uint32_t v = arr[i];
        tmp[cnt0[v & LSD_MASK]++] = v;
    }
    for (size_t i = 0; i < len; i++) {
        uint32_t v = tmp[i];
        arr[cnt1[(v >> LSD_BITS) & LSD_MASK]++] = v;
    }
}

static void do_phase1(SharedCtx *ctx, int tid) {
    size_t lo = (ctx->n * (size_t)tid) / (size_t)ctx->nthreads;
    size_t hi = (ctx->n * (size_t)(tid + 1)) / (size_t)ctx->nthreads;
    uint32_t *hist = ctx->local_hist[tid];
    memset(hist, 0, MSD_BUCKETS * sizeof(uint32_t));

    uint64_t st = lcg_jump((uint64_t)lo, ctx->seed);
    uint32_t *out = ctx->src;
    for (size_t i = lo; i < hi; i++) {
        st = (st * LCG_A + LCG_C) & MASK31;
        uint32_t v = (uint32_t)st;
        out[i] = v;
        hist[v >> MSD_SHIFT]++;
    }
}

static void do_phase2(SharedCtx *ctx, int tid) {
    size_t lo = (ctx->n * (size_t)tid) / (size_t)ctx->nthreads;
    size_t hi = (ctx->n * (size_t)(tid + 1)) / (size_t)ctx->nthreads;
    uint32_t *off = ctx->local_off[tid];
    const uint32_t *src = ctx->src;
    uint32_t *dst = ctx->dst;
    for (size_t i = lo; i < hi; i++) {
        uint32_t v = src[i];
        dst[off[v >> MSD_SHIFT]++] = v;
    }
}

static void do_phase3(SharedCtx *ctx) {
    size_t max_len = 0;
    for (int b = 0; b < MSD_BUCKETS; b++) {
        size_t len = ctx->b_end[b] - ctx->b_start[b];
        if (len > max_len) max_len = len;
    }
    uint32_t *tmp = (uint32_t *)malloc((max_len ? max_len : 1) * sizeof(uint32_t));
    if (!tmp) return;

    for (;;) {
        int b0 = atomic_fetch_add_explicit(&ctx->next_bucket, 4, memory_order_relaxed);
        if (b0 >= MSD_BUCKETS) break;
        int b1 = b0 + 4;
        if (b1 > MSD_BUCKETS) b1 = MSD_BUCKETS;
        for (int b = b0; b < b1; b++) {
            size_t start = ctx->b_start[b];
            size_t len = ctx->b_end[b] - start;
            if (len == 0) {
                ctx->b_hash[b] = 0;
                ctx->b_ok[b] = 1;
                continue;
            }
            uint32_t *arr = ctx->dst + start;
            sort_bucket_lsd(arr, len, tmp);

            uint64_t h = 0;
            int ok = 1;
            uint32_t prev = arr[0];
            h = (h * HASH_B + prev) & MASK31;
            for (size_t i = 1; i < len; i++) {
                uint32_t cur = arr[i];
                if (prev > cur) ok = 0;
                prev = cur;
                h = (h * HASH_B + cur) & MASK31;
            }
            ctx->b_first[b] = arr[0];
            ctx->b_last[b] = arr[len - 1];
            ctx->b_hash[b] = h;
            ctx->b_ok[b] = ok;
        }
    }

    free(tmp);
}

static void *worker_main(void *arg) {
    ThreadSlot *slot = (ThreadSlot *)arg;
    SharedCtx *ctx = slot->ctx;
    int tid = slot->tid;

    pthread_mutex_lock(&ctx->start_mu);
    while (!ctx->start_go) {
        pthread_cond_wait(&ctx->start_cv, &ctx->start_mu);
    }
    pthread_mutex_unlock(&ctx->start_mu);

    do_phase1(ctx, tid);
    pthread_barrier_wait(&ctx->barrier);
    /* Wait for main thread prefix sum */
    pthread_barrier_wait(&ctx->barrier);

    do_phase2(ctx, tid);
    pthread_barrier_wait(&ctx->barrier);

    do_phase3(ctx);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <N> <seed>\n", argv[0]);
        return 1;
    }
    int64_t n_in = strtoll(argv[1], NULL, 10);
    int64_t seed_in = strtoll(argv[2], NULL, 10);
    if (n_in < 0) {
        fprintf(stderr, "invalid N: %lld\n", (long long)n_in);
        return 1;
    }
    size_t n = (size_t)n_in;
    uint64_t seed = (uint64_t)seed_in & MASK31;

    if (n == 0) {
        printf("0\n");
        return 0;
    }
    if (n == 1) {
        printf("%u\n", lcg_jump(1, seed));
        return 0;
    }

    int target_threads = detect_available_cpus();
    if (n < 32768) target_threads = 1;

    uint32_t *src = alloc_u32_buf(n);
    uint32_t *dst = alloc_u32_buf(n);
    SharedCtx *ctx = NULL;
    if (posix_memalign((void **)&ctx, 64, sizeof(SharedCtx)) != 0) {
        ctx = NULL;
    } else {
        memset(ctx, 0, sizeof(SharedCtx));
    }
    if (!src || !dst || !ctx) {
        free(src);
        free(dst);
        free(ctx);
        return 1;
    }

    ctx->n = n;
    ctx->seed = seed;
    ctx->src = src;
    ctx->dst = dst;
    atomic_init(&ctx->next_bucket, 0);

    pthread_t tids[MAX_THREADS];
    ThreadSlot slots[MAX_THREADS];
    int actual_workers = 0;

    if (target_threads > 1) {
        pthread_mutex_init(&ctx->start_mu, NULL);
        pthread_cond_init(&ctx->start_cv, NULL);
        ctx->start_go = 0;

        for (int t = 1; t < target_threads; t++) {
            slots[t].ctx = ctx;
            slots[t].tid = t;
            if (pthread_create(&tids[t], NULL, worker_main, &slots[t]) == 0) {
                actual_workers++;
            } else {
                break;
            }
        }
    }

    if (actual_workers > 0) {
        int total_threads = actual_workers + 1;
        ctx->nthreads = total_threads;
        pthread_barrier_init(&ctx->barrier, NULL, (unsigned)total_threads);

        pthread_mutex_lock(&ctx->start_mu);
        ctx->start_go = 1;
        pthread_cond_broadcast(&ctx->start_cv);
        pthread_mutex_unlock(&ctx->start_mu);

        do_phase1(ctx, 0);
        pthread_barrier_wait(&ctx->barrier);

        size_t cursor = 0;
        for (int b = 0; b < MSD_BUCKETS; b++) {
            ctx->b_start[b] = cursor;
            for (int t = 0; t < total_threads; t++) {
                ctx->local_off[t][b] = (uint32_t)cursor;
                cursor += ctx->local_hist[t][b];
            }
            ctx->b_end[b] = cursor;
        }
        pthread_barrier_wait(&ctx->barrier);

        do_phase2(ctx, 0);
        pthread_barrier_wait(&ctx->barrier);

        do_phase3(ctx);

        for (int t = 1; t <= actual_workers; t++) {
            pthread_join(tids[t], NULL);
        }
        pthread_barrier_destroy(&ctx->barrier);
        pthread_cond_destroy(&ctx->start_cv);
        pthread_mutex_destroy(&ctx->start_mu);
    } else {
        if (target_threads > 1) {
            pthread_cond_destroy(&ctx->start_cv);
            pthread_mutex_destroy(&ctx->start_mu);
        }
        ctx->nthreads = 1;
        do_phase1(ctx, 0);
        size_t cursor = 0;
        for (int b = 0; b < MSD_BUCKETS; b++) {
            ctx->b_start[b] = cursor;
            ctx->local_off[0][b] = (uint32_t)cursor;
            cursor += ctx->local_hist[0][b];
            ctx->b_end[b] = cursor;
        }
        do_phase2(ctx, 0);
        do_phase3(ctx);
    }

    uint64_t total_hash = 0;
    int have_prev = 0;
    uint32_t prev_last = 0;
    for (int b = 0; b < MSD_BUCKETS; b++) {
        size_t len = ctx->b_end[b] - ctx->b_start[b];
        if (len == 0) continue;
        if (!ctx->b_ok[b]) {
            free(src);
            free(dst);
            free(ctx);
            return 2;
        }
        if (have_prev && prev_last > ctx->b_first[b]) {
            free(src);
            free(dst);
            free(ctx);
            return 2;
        }
        total_hash = (total_hash * pow_mod31(HASH_B, (uint64_t)len) + ctx->b_hash[b]) & MASK31;
        prev_last = ctx->b_last[b];
        have_prev = 1;
    }

    printf("%llu\n", (unsigned long long)total_hash);
    free(src);
    free(dst);
    free(ctx);
    return 0;
}
