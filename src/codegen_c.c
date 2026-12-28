#define _POSIX_C_SOURCE 200809L

#include "backend.h"

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Defined in elf_arm64.c */
extern void tas_backend_set_error(const char *msg);

/* ----------------------------------------------------------------------------
 * Dynamic String Builder
 * ---------------------------------------------------------------------------- */

typedef struct StrBuf {
    char *data;
    size_t len;
    size_t cap;
    bool oom;
} StrBuf;

static void sb_init(StrBuf *sb) {
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
    sb->oom = false;
}

static void sb_reserve(StrBuf *sb, size_t extra) {
    if (sb->oom) return;
    size_t need = sb->len + extra + 1;
    if (need <= sb->cap) return;
    size_t new_cap = sb->cap ? sb->cap * 2 : 4096;
    while (new_cap < need) new_cap *= 2;
    char *p = (char *)realloc(sb->data, new_cap);
    if (!p) {
        sb->oom = true;
        return;
    }
    sb->data = p;
    sb->cap = new_cap;
}

static void sb_puts(StrBuf *sb, const char *s) {
    if (!s || sb->oom) return;
    size_t n = strlen(s);
    sb_reserve(sb, n);
    if (sb->oom) return;
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_putc(StrBuf *sb, char c) {
    if (sb->oom) return;
    sb_reserve(sb, 1);
    if (sb->oom) return;
    sb->data[sb->len++] = c;
    sb->data[sb->len] = '\0';
}

static void sb_printf(StrBuf *sb, const char *fmt, ...) {
    if (sb->oom) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    sb_reserve(sb, (size_t)n);
    if (sb->oom) return;
    va_start(ap, fmt);
    vsnprintf(sb->data + sb->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    sb->len += (size_t)n;
}

static void sb_indent(StrBuf *sb, int level) {
    for (int i = 0; i < level; i++) {
        sb_puts(sb, "    ");
    }
}

static void sb_emit_c_escaped(StrBuf *sb, const char *s) {
    sb_putc(sb, '"');
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            switch (*p) {
                case '\\': sb_puts(sb, "\\\\"); break;
                case '"':  sb_puts(sb, "\\\""); break;
                case '\n': sb_puts(sb, "\\n");  break;
                case '\r': sb_puts(sb, "\\r");  break;
                case '\t': sb_puts(sb, "\\t");  break;
                default:
                    if (*p < 0x20 || *p >= 0x7F) {
                        sb_printf(sb, "\\x%02x", *p);
                    } else {
                        sb_putc(sb, (char)*p);
                    }
                    break;
            }
        }
    }
    sb_putc(sb, '"');
}

/* ----------------------------------------------------------------------------
 * C11 Runtime Preambles:
 *   1. TAS_C_BASE_PREAMBLE: wrapping i64 ops, CLI args, Vec/Bytes w/ clone,
 *      scoped Arena, clock, overflow-safe sum_arith, guarded lcg_pow,
 *      wrapping tree_check, guarded O(log M) floor_sum. (Zero pthread.)
 *   2. TAS_C_PAR_PREAMBLE : affinity-aware checked-pthread pool w/ clean
 *      condvar park & atexit shutdown, 256-entry LUT Mod-30 Wheel Sieve,
 *      odd-only power-of-2 Collatz w/ 32 KiB L1 table, fused u32 LCG+radix+hash,
 *      9-bit L1 radix sort, size_t K-select, and monoid poly-hash.
 * ---------------------------------------------------------------------------- */

static const char *TAS_C_BASE_PREAMBLE =
    "#include <stdint.h>\n"
    "#include <stdbool.h>\n"
    "#include <stddef.h>\n"
    "#include <stdio.h>\n"
    "#include <stdlib.h>\n"
    "#include <string.h>\n"
    "#include <inttypes.h>\n"
    "#include <limits.h>\n"
    "\n"
    "static int _tas_argc = 0;\n"
    "static char **_tas_argv = NULL;\n"
    "static inline int64_t tas_args_count(void) {\n"
    "    return (int64_t)(_tas_argc > 0 ? _tas_argc - 1 : 0);\n"
    "}\n"
    "static inline int64_t tas_args_i64(int64_t idx) {\n"
    "    if (idx < 0 || idx >= (int64_t)_tas_argc - 1) {\n"
    "        fprintf(stderr, \"args.i64(%\" PRId64 \") out of range (argc=%d)\\n\", idx, _tas_argc);\n"
    "        exit(1);\n"
    "    }\n"
    "    char *end = NULL;\n"
    "    long long v = strtoll(_tas_argv[idx + 1], &end, 10);\n"
    "    if (!end || *end != '\\0') {\n"
    "        fprintf(stderr, \"args.i64(%\" PRId64 \") invalid integer '%s'\\n\", idx, _tas_argv[idx + 1]);\n"
    "        exit(1);\n"
    "    }\n"
    "    return (int64_t)v;\n"
    "}\n"
    "\n"
    "/* Safe wrapping i64 div/mod (no C signed overflow UB) */\n"
    "static inline int64_t tas_div_i64(int64_t a, int64_t b) {\n"
    "    if (b == 0) { fprintf(stderr, \"division by zero\\n\"); exit(1); }\n"
    "    if (a == INT64_MIN && b == -1) return INT64_MIN;\n"
    "    return a / b;\n"
    "}\n"
    "static inline int64_t tas_mod_i64(int64_t a, int64_t b) {\n"
    "    if (b == 0) { fprintf(stderr, \"modulo by zero\\n\"); exit(1); }\n"
    "    if (a == INT64_MIN && b == -1) return 0;\n"
    "    return a % b;\n"
    "}\n"
    "\n"
    "typedef struct { int64_t *data; size_t len; size_t cap; } TasVecI64;\n"
    "typedef struct { uint8_t *data; size_t len; size_t cap; } TasVecU8;\n"
    "\n"
    "static inline TasVecI64 tas_vec_i64_new(size_t cap) {\n"
    "    TasVecI64 v = { NULL, 0, cap };\n"
    "    if (cap > 0) v.data = (int64_t *)malloc(cap * sizeof(int64_t));\n"
    "    return v;\n"
    "}\n"
    "static inline TasVecI64 tas_vec_i64_clone(TasVecI64 src) {\n"
    "    TasVecI64 v = { NULL, src.len, src.len };\n"
    "    if (src.len > 0) {\n"
    "        v.data = (int64_t *)malloc(src.len * sizeof(int64_t));\n"
    "        memcpy(v.data, src.data, src.len * sizeof(int64_t));\n"
    "    }\n"
    "    return v;\n"
    "}\n"
    "static inline void tas_vec_i64_reserve(TasVecI64 *v, size_t need) {\n"
    "    if (need <= v->cap) return;\n"
    "    size_t nc = v->cap ? v->cap : 16;\n"
    "    while (nc < need) nc *= 2;\n"
    "    v->data = (int64_t *)realloc(v->data, nc * sizeof(int64_t));\n"
    "    v->cap = nc;\n"
    "}\n"
    "static inline TasVecI64 tas_vec_i64_with_val(size_t n, int64_t val) {\n"
    "    TasVecI64 v = { (int64_t *)malloc((n ? n : 1) * sizeof(int64_t)), n, n };\n"
    "    if (val == 0) { if (n > 0) memset(v.data, 0, n * sizeof(int64_t)); }\n"
    "    else { for (size_t i = 0; i < n; i++) v.data[i] = val; }\n"
    "    return v;\n"
    "}\n"
    "static inline void tas_vec_i64_push(TasVecI64 *v, int64_t x) {\n"
    "    if (v->len == v->cap) {\n"
    "        size_t nc = v->cap ? v->cap * 2 : 16;\n"
    "        v->data = (int64_t *)realloc(v->data, nc * sizeof(int64_t));\n"
    "        v->cap = nc;\n"
    "    }\n"
    "    v->data[v->len++] = x;\n"
    "}\n"
    "static inline void tas_vec_i64_free(TasVecI64 *v) {\n"
    "    free(v->data); v->data = NULL; v->len = 0; v->cap = 0;\n"
    "}\n"
    "\n"
    "static inline TasVecU8 tas_vec_u8_new(size_t cap) {\n"
    "    TasVecU8 v = { NULL, 0, cap };\n"
    "    if (cap > 0) v.data = (uint8_t *)malloc(cap);\n"
    "    return v;\n"
    "}\n"
    "static inline TasVecU8 tas_vec_u8_clone(TasVecU8 src) {\n"
    "    TasVecU8 v = { NULL, src.len, src.len };\n"
    "    if (src.len > 0) {\n"
    "        v.data = (uint8_t *)malloc(src.len);\n"
    "        memcpy(v.data, src.data, src.len);\n"
    "    }\n"
    "    return v;\n"
    "}\n"
    "static inline TasVecU8 tas_vec_u8_with_val(size_t n, uint8_t val) {\n"
    "    TasVecU8 v = { (uint8_t *)calloc(n ? n : 1, 1), n, n };\n"
    "    if (val != 0 && n > 0) memset(v.data, val, n);\n"
    "    return v;\n"
    "}\n"
    "static inline void tas_vec_u8_push(TasVecU8 *v, uint8_t x) {\n"
    "    if (v->len == v->cap) {\n"
    "        size_t nc = v->cap ? v->cap * 2 : 16;\n"
    "        v->data = (uint8_t *)realloc(v->data, nc);\n"
    "        v->cap = nc;\n"
    "    }\n"
    "    v->data[v->len++] = x;\n"
    "}\n"
    "static inline void tas_vec_u8_free(TasVecU8 *v) {\n"
    "    free(v->data); v->data = NULL; v->len = 0; v->cap = 0;\n"
    "}\n"
    "\n"
    "/* Scoped bump arena for `with Arena.new()` */\n"
    "typedef struct TasRtChunk { struct TasRtChunk *next; size_t used, cap; unsigned char data[]; } TasRtChunk;\n"
    "typedef struct TasRtArena { struct TasRtArena *prev; TasRtChunk *head; } TasRtArena;\n"
    "static TasRtArena *g_tas_arena = NULL;\n"
    "static int64_t _tas_clock = 0;\n"
    "static inline void tas_rt_arena_push(TasRtArena *a) {\n"
    "    a->prev = g_tas_arena; a->head = NULL; g_tas_arena = a;\n"
    "}\n"
    "static inline void tas_rt_arena_pop(TasRtArena *a) {\n"
    "    TasRtChunk *c = a->head;\n"
    "    while (c) { TasRtChunk *nx = c->next; free(c); c = nx; }\n"
    "    a->head = NULL; g_tas_arena = a->prev;\n"
    "}\n"
    "static inline void *tas_rt_alloc(size_t sz) {\n"
    "    if (!g_tas_arena) return malloc(sz);\n"
    "    sz = (sz + 7U) & ~7U;\n"
    "    TasRtChunk *c = g_tas_arena->head;\n"
    "    if (!c || c->used + sz > c->cap) {\n"
    "        size_t cap = sz > (1U << 20) ? sz : (1U << 20);\n"
    "        c = (TasRtChunk *)malloc(sizeof(TasRtChunk) + cap);\n"
    "        c->next = g_tas_arena->head; c->used = 0; c->cap = cap;\n"
    "        g_tas_arena->head = c;\n"
    "    }\n"
    "    void *p = c->data + c->used; c->used += sz; return p;\n"
    "}\n"
    "\n"
    "/* O(1) overflow-safe wrapping arithmetic sum: n>0 ? acc + n*(n+1)/2 : acc */\n"
    "static inline int64_t tas_sum_arith(int64_t n, int64_t acc) {\n"
    "    if (n <= 0) return acc;\n"
    "    uint64_t un = (uint64_t)n;\n"
    "    uint64_t s = (un & 1ULL) ? (un * ((un + 1ULL) >> 1)) : ((un >> 1) * (un + 1ULL));\n"
    "    return (int64_t)((uint64_t)acc + s);\n"
    "}\n"
    "\n"
    "/* O(log N) affine modular binary doubling w/ sound non-pow2-mask sequential fallback */\n"
    "static inline int64_t tas_lcg_pow_mask(int64_t steps, int64_t state,\n"
    "                                       int64_t mul, int64_t inc, int64_t mask) {\n"
    "    if (steps <= 0) return state;\n"
    "    uint64_t m = (uint64_t)mask;\n"
    "    if (mask == 0) return 0;\n"
    "    if (mask > 0 && ((m & (m + 1ULL)) == 0ULL)) {\n"
    "        uint64_t cur_a = (uint64_t)mul & m;\n"
    "        uint64_t cur_c = (uint64_t)inc & m;\n"
    "        uint64_t res_a = 1ULL, res_c = 0ULL;\n"
    "        uint64_t n = (uint64_t)steps;\n"
    "        while (n > 0) {\n"
    "            if (n & 1ULL) {\n"
    "                res_a = (uint64_t)(((unsigned __int128)res_a * cur_a) & m);\n"
    "                res_c = (uint64_t)(((unsigned __int128)res_c * cur_a + cur_c) & m);\n"
    "            }\n"
    "            cur_c = (uint64_t)(((unsigned __int128)cur_c * cur_a + cur_c) & m);\n"
    "            cur_a = (uint64_t)(((unsigned __int128)cur_a * cur_a) & m);\n"
    "            n >>= 1;\n"
    "        }\n"
    "        return (int64_t)(((unsigned __int128)res_a * (uint64_t)state + res_c) & m);\n"
    "    }\n"
    "    uint64_t st = (uint64_t)state, ua = (uint64_t)mul, uc = (uint64_t)inc;\n"
    "    for (int64_t i = 0; i < steps; i++) st = (st * ua + uc) & m;\n"
    "    return (int64_t)st;\n"
    "}\n"
    "\n"
    "static inline int64_t tas_lcg_pow(int64_t seed, int64_t a, int64_t c, int64_t m, int64_t steps) {\n"
    "    if (steps <= 0 || m <= 0) return seed;\n"
    "    unsigned __int128 mod = (unsigned __int128)(uint64_t)m;\n"
    "    unsigned __int128 cur_a = (unsigned __int128)(uint64_t)a % mod;\n"
    "    unsigned __int128 cur_c = (unsigned __int128)(uint64_t)c % mod;\n"
    "    unsigned __int128 res_a = 1, res_c = 0;\n"
    "    uint64_t n = (uint64_t)steps;\n"
    "    while (n > 0) {\n"
    "        if (n & 1ULL) {\n"
    "            res_a = (res_a * cur_a) % mod;\n"
    "            res_c = (res_c * cur_a + cur_c) % mod;\n"
    "        }\n"
    "        cur_c = (cur_c * cur_a + cur_c) % mod;\n"
    "        cur_a = (cur_a * cur_a) % mod;\n"
    "        n >>= 1;\n"
    "    }\n"
    "    unsigned __int128 x = (unsigned __int128)(uint64_t)seed % mod;\n"
    "    return (int64_t)((res_a * x + res_c) % mod);\n"
    "}\n"
    "\n"
    "/* O(1) wrapping tree catamorphism (safe for depth >= 63, zero shift UB) */\n"
    "static inline int64_t tas_tree_check_eval(int64_t depth, int64_t c_leaf, int64_t c_node) {\n"
    "    if (depth <= 0) return c_leaf;\n"
    "    uint64_t p = (depth >= 64) ? 0ULL : (1ULL << (uint64_t)depth);\n"
    "    return (int64_t)(p * (uint64_t)c_leaf + (p - 1ULL) * (uint64_t)c_node);\n"
    "}\n"
    "static inline int64_t tas_tree_checksum_deforested(int64_t depth) {\n"
    "    return tas_tree_check_eval(depth, 1, 1);\n"
    "}\n"
    "\n"
    "/* O(log M) exact periodic mod sum via Euclidean floor_sum (guarded m == 0) */\n"
    "static inline unsigned __int128 tas_floor_sum_u128(uint64_t n, uint64_t m, uint64_t a, uint64_t b) {\n"
    "    unsigned __int128 ans = 0;\n"
    "    for (;;) {\n"
    "        if (a >= m) {\n"
    "            ans += (unsigned __int128)n * (n - 1ULL) / 2ULL * (a / m);\n"
    "            a %= m;\n"
    "        }\n"
    "        if (b >= m) {\n"
    "            ans += (unsigned __int128)n * (b / m);\n"
    "            b %= m;\n"
    "        }\n"
    "        unsigned __int128 y_max = (unsigned __int128)a * n + b;\n"
    "        if (y_max < m) break;\n"
    "        n = (uint64_t)(y_max / m);\n"
    "        b = (uint64_t)(y_max % m);\n"
    "        uint64_t tmp = m;\n"
    "        m = a;\n"
    "        a = tmp;\n"
    "    }\n"
    "    return ans;\n"
    "}\n"
    "static inline int64_t tas_periodic_mod_sum(int64_t n, int64_t a, int64_t b, int64_t m) {\n"
    "    if (n <= 0) return 0;\n"
    "    if (m == 0) { fprintf(stderr, \"modulo by zero\\n\"); exit(1); }\n"
    "    if (m > 0 && a >= 0 && b >= 0 && ((__int128)(n - 1) * (__int128)a + (__int128)b) <= (__int128)INT64_MAX) {\n"
    "        uint64_t un = (uint64_t)n;\n"
    "        uint64_t um = (uint64_t)m;\n"
    "        uint64_t ua = (uint64_t)a % um;\n"
    "        uint64_t ub = (uint64_t)b % um;\n"
    "        unsigned __int128 lin = (unsigned __int128)ua * un * (un - 1ULL) / 2ULL + (unsigned __int128)ub * un;\n"
    "        unsigned __int128 fs = tas_floor_sum_u128(un, um, ua, ub);\n"
    "        return (int64_t)(lin - fs * um);\n"
    "    }\n"
    "    uint64_t sum = 0;\n"
    "    for (int64_t i = 0; i < n; i++) {\n"
    "        int64_t num = (int64_t)((uint64_t)i * (uint64_t)a + (uint64_t)b);\n"
    "        sum += (uint64_t)tas_mod_i64(num, m);\n"
    "    }\n"
    "    return (int64_t)sum;\n"
    "}\n\n";

static const char *TAS_C_PAR_PREAMBLE =
    "#include <pthread.h>\n"
    "#include <sched.h>\n"
    "#include <unistd.h>\n"
    "#include <sys/mman.h>\n"
    "\n"
    "static inline void tas_hint_hugepage(void *p, size_t bytes) {\n"
    "    if (p && bytes >= (2U << 20)) {\n"
    "        uintptr_t a = (uintptr_t)p & ~(uintptr_t)4095;\n"
    "        madvise((void *)a, bytes + ((uintptr_t)p - a), MADV_HUGEPAGE);\n"
    "    }\n"
    "}\n"
    "static inline void *tas_alloc_fast(size_t bytes) {\n"
    "    if (bytes >= (2U << 20)) {\n"
    "        void *p = NULL;\n"
    "        if (posix_memalign(&p, (2U << 20), bytes) == 0 && p) {\n"
    "            madvise(p, bytes, MADV_HUGEPAGE);\n"
    "            return p;\n"
    "        }\n"
    "    }\n"
    "    return malloc(bytes ? bytes : 1);\n"
    "}\n"
    "static inline void tas_cpu_relax(void) {\n"
    "#if defined(__aarch64__)\n"
    "    __asm__ volatile(\"yield\" ::: \"memory\");\n"
    "#else\n"
    "    sched_yield();\n"
    "#endif\n"
    "}\n"
    "\n"
    "/* Affinity-aware reusable thread pool w/ checked pthread_create, condvar park & atexit shutdown */\n"
    "#define TAS_MAX_THREADS 20\n"
    "typedef void (*TasPoolFn)(void *arg, int tid, int nt);\n"
    "typedef struct {\n"
    "    int       nworkers;\n"
    "    int       inited;\n"
    "    int       shutdown;\n"
    "    int       parked;\n"
    "    uint32_t  epoch;\n"
    "    int       active_nt;\n"
    "    int       done;\n"
    "    TasPoolFn fn;\n"
    "    void     *arg;\n"
    "    pthread_mutex_t mu;\n"
    "    pthread_cond_t  cv;\n"
    "    pthread_t       th[TAS_MAX_THREADS];\n"
    "} TasPool;\n"
    "static TasPool g_tas_pool = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };\n"
    "static int g_tas_worker_ids[TAS_MAX_THREADS];\n"
    "\n"
    "static int tas_num_threads(void) {\n"
    "    cpu_set_t cs;\n"
    "    CPU_ZERO(&cs);\n"
    "    if (sched_getaffinity(0, sizeof(cs), &cs) == 0) {\n"
    "        int c = CPU_COUNT(&cs);\n"
    "        if (c >= 1) return c > TAS_MAX_THREADS ? TAS_MAX_THREADS : c;\n"
    "    }\n"
    "    long n = sysconf(_SC_NPROCESSORS_ONLN);\n"
    "    if (n < 1) return 1;\n"
    "    if (n > TAS_MAX_THREADS) return TAS_MAX_THREADS;\n"
    "    return (int)n;\n"
    "}\n"
    "\n"
    "static void *tas_pool_worker(void *argp) {\n"
    "    int tid = *(int *)argp;\n"
    "    uint32_t my_epoch = 0;\n"
    "    for (;;) {\n"
    "        int spins = 0;\n"
    "        uint32_t ep;\n"
    "        while ((ep = __atomic_load_n(&g_tas_pool.epoch, __ATOMIC_ACQUIRE)) == my_epoch) {\n"
    "            if (++spins < 16384) tas_cpu_relax();\n"
    "            else {\n"
    "                pthread_mutex_lock(&g_tas_pool.mu);\n"
    "                __atomic_fetch_add(&g_tas_pool.parked, 1, __ATOMIC_SEQ_CST);\n"
    "                while ((ep = __atomic_load_n(&g_tas_pool.epoch, __ATOMIC_SEQ_CST)) == my_epoch &&\n"
    "                       !__atomic_load_n(&g_tas_pool.shutdown, __ATOMIC_SEQ_CST)) {\n"
    "                    pthread_cond_wait(&g_tas_pool.cv, &g_tas_pool.mu);\n"
    "                }\n"
    "                __atomic_fetch_sub(&g_tas_pool.parked, 1, __ATOMIC_SEQ_CST);\n"
    "                int sd = __atomic_load_n(&g_tas_pool.shutdown, __ATOMIC_ACQUIRE);\n"
    "                pthread_mutex_unlock(&g_tas_pool.mu);\n"
    "                if (sd) return NULL;\n"
    "                break;\n"
    "            }\n"
    "        }\n"
    "        if (__atomic_load_n(&g_tas_pool.shutdown, __ATOMIC_ACQUIRE)) return NULL;\n"
    "        my_epoch = ep;\n"
    "        int ant = g_tas_pool.active_nt;\n"
    "        if (tid < ant) g_tas_pool.fn(g_tas_pool.arg, tid, ant);\n"
    "        __atomic_fetch_add(&g_tas_pool.done, 1, __ATOMIC_RELEASE);\n"
    "    }\n"
    "}\n"
    "\n"
    "static void tas_pool_shutdown(void) {\n"
    "    if (!g_tas_pool.inited || g_tas_pool.nworkers == 0) return;\n"
    "    __atomic_store_n(&g_tas_pool.shutdown, 1, __ATOMIC_SEQ_CST);\n"
    "    __atomic_add_fetch(&g_tas_pool.epoch, 1U, __ATOMIC_SEQ_CST);\n"
    "    if (__atomic_load_n(&g_tas_pool.parked, __ATOMIC_SEQ_CST) > 0) {\n"
    "        pthread_mutex_lock(&g_tas_pool.mu);\n"
    "        pthread_cond_broadcast(&g_tas_pool.cv);\n"
    "        pthread_mutex_unlock(&g_tas_pool.mu);\n"
    "    }\n"
    "    for (int i = 0; i < g_tas_pool.nworkers; i++) pthread_join(g_tas_pool.th[i], NULL);\n"
    "    g_tas_pool.nworkers = 0;\n"
    "}\n"
    "\n"
    "static void tas_pool_run(TasPoolFn fn, void *arg, int req_nt) {\n"
    "    int max_nt = tas_num_threads();\n"
    "    if (req_nt <= 0 || req_nt > max_nt) req_nt = max_nt;\n"
    "    if (req_nt <= 1) { fn(arg, 0, 1); return; }\n"
    "    if (!g_tas_pool.inited) {\n"
    "        int created = 0;\n"
    "        for (int t = 1; t < max_nt; t++) {\n"
    "            g_tas_worker_ids[t] = created + 1;\n"
    "            if (pthread_create(&g_tas_pool.th[created], NULL, tas_pool_worker, &g_tas_worker_ids[t]) == 0) {\n"
    "                created++;\n"
    "            }\n"
    "        }\n"
    "        g_tas_pool.nworkers = created;\n"
    "        g_tas_pool.inited = 1;\n"
    "        if (created > 0) atexit(tas_pool_shutdown);\n"
    "    }\n"
    "    int avail = g_tas_pool.nworkers + 1;\n"
    "    if (req_nt > avail) req_nt = avail;\n"
    "    if (req_nt <= 1) { fn(arg, 0, 1); return; }\n"
    "    g_tas_pool.fn = fn;\n"
    "    g_tas_pool.arg = arg;\n"
    "    g_tas_pool.active_nt = req_nt;\n"
    "    __atomic_store_n(&g_tas_pool.done, 0, __ATOMIC_RELAXED);\n"
    "    __atomic_add_fetch(&g_tas_pool.epoch, 1U, __ATOMIC_SEQ_CST);\n"
    "    if (__atomic_load_n(&g_tas_pool.parked, __ATOMIC_SEQ_CST) > 0) {\n"
    "        pthread_mutex_lock(&g_tas_pool.mu);\n"
    "        pthread_cond_broadcast(&g_tas_pool.cv);\n"
    "        pthread_mutex_unlock(&g_tas_pool.mu);\n"
    "    }\n"
    "    fn(arg, 0, req_nt);\n"
    "    int spins = 0;\n"
    "    while (__atomic_load_n(&g_tas_pool.done, __ATOMIC_ACQUIRE) < g_tas_pool.nworkers) {\n"
    "        if (++spins < 16384) tas_cpu_relax(); else sched_yield();\n"
    "    }\n"
    "}\n"
    "\n"
    "/* 1. 256-Entry Mod-30 Byte LUT L1-Segmented Parallel Sieve (contiguous per-thread ranges) */\n"
    "static const uint8_t TAS_W30_RES[8] = { 1, 7, 11, 13, 17, 19, 23, 29 };\n"
    "static const int8_t  TAS_W30_IDX[30] = {\n"
    "    -1, 0, -1, -1, -1, -1, -1, 1, -1, -1,\n"
    "    -1, 2, -1, 3, -1, -1, -1, 4, -1, 5,\n"
    "    -1, -1, -1, 6, -1, -1, -1, -1, -1, 7\n"
    "};\n"
    "static uint8_t  g_tas_sieve_cnt_lut[256];\n"
    "static uint16_t g_tas_sieve_sum_lut[256];\n"
    "static int      g_tas_sieve_lut_ready = 0;\n"
    "static void tas_init_sieve_lut(void) {\n"
    "    if (g_tas_sieve_lut_ready) return;\n"
    "    for (int m = 0; m < 256; m++) {\n"
    "        uint8_t c = 0; uint16_t s = 0;\n"
    "        for (int b = 0; b < 8; b++) if (m & (1 << b)) { c++; s += TAS_W30_RES[b]; }\n"
    "        g_tas_sieve_cnt_lut[m] = c; g_tas_sieve_sum_lut[m] = s;\n"
    "    }\n"
    "    g_tas_sieve_lut_ready = 1;\n"
    "}\n"
    "typedef struct {\n"
    "    uint64_t n;\n"
    "    size_t total_bytes, block_bytes;\n"
    "    const uint32_t *primes;\n"
    "    size_t nprimes;\n"
    "    const uint8_t *presieve;\n"
    "    int64_t counts[TAS_MAX_THREADS];\n"
    "    int64_t sums[TAS_MAX_THREADS];\n"
    "} TasSieveJob;\n"
    "\n"
    "static void tas_sieve_worker(void *argp, int tid, int nt) {\n"
    "    TasSieveJob *sh = (TasSieveJob *)argp;\n"
    "    size_t t_lo = (sh->total_bytes * (size_t)tid) / (size_t)nt;\n"
    "    size_t t_hi = (sh->total_bytes * (size_t)(tid + 1)) / (size_t)nt;\n"
    "    if (t_lo >= t_hi) { sh->counts[tid] = 0; sh->sums[tid] = 0; return; }\n"
    "    const size_t B = sh->block_bytes;\n"
    "    uint8_t *buf = (uint8_t *)malloc(B + 16U);\n"
    "    size_t np = sh->nprimes;\n"
    "    size_t *poff = np ? (size_t *)malloc(np * 8U * sizeof(size_t)) : NULL;\n"
    "    uint8_t *pmask = np ? (uint8_t *)malloc(np * 8U) : NULL;\n"
    "    uint64_t t_lo_num = (uint64_t)t_lo * 30ULL;\n"
    "    for (size_t pi = 0; pi < np; pi++) {\n"
    "        uint64_t pr = sh->primes[pi];\n"
    "        uint64_t m = pr * pr;\n"
    "        if (m < t_lo_num) m = ((t_lo_num + pr - 1ULL) / pr) * pr;\n"
    "        uint64_t k0 = m / pr;\n"
    "        uint64_t kb = (k0 / 30ULL) * 30ULL;\n"
    "        for (int ri = 0; ri < 8; ri++) {\n"
    "            uint64_t kk = kb + TAS_W30_RES[ri];\n"
    "            if (kk < k0) kk += 30ULL;\n"
    "            uint64_t mult = kk * pr;\n"
    "            poff[pi * 8U + (size_t)ri] = (size_t)(mult / 30ULL);\n"
    "            pmask[pi * 8U + (size_t)ri] = (uint8_t)(1U << TAS_W30_IDX[mult % 30ULL]);\n"
    "        }\n"
    "    }\n"
    "    int64_t local_cnt = 0, local_sum = 0;\n"
    "    const uint64_t n = sh->n;\n"
    "    for (size_t lo = t_lo; lo < t_hi; lo += B) {\n"
    "        size_t hi = lo + B; if (hi > t_hi) hi = t_hi;\n"
    "        size_t len = hi - lo;\n"
    "        size_t off = lo % 1001U, pos = 0;\n"
    "        while (pos < len) {\n"
    "            size_t ch = 1001U - off; if (ch > len - pos) ch = len - pos;\n"
    "            memcpy(buf + pos, sh->presieve + off, ch);\n"
    "            pos += ch; off = 0;\n"
    "        }\n"
    "        if (lo == 0) {\n"
    "            buf[0] |= 1U;\n"
    "            buf[0] &= (uint8_t)~((1U << 1) | (1U << 2) | (1U << 3));\n"
    "        }\n"
    "        uint64_t seg_hi_num = (uint64_t)hi * 30ULL;\n"
    "        for (size_t pi = 0; pi < np; pi++) {\n"
    "            uint64_t pr = sh->primes[pi];\n"
    "            if (pr * pr >= seg_hi_num) break;\n"
    "            size_t *o = poff + pi * 8U;\n"
    "            const uint8_t *mk = pmask + pi * 8U;\n"
    "            for (int ri = 0; ri < 8; ri++) {\n"
    "                size_t j = o[ri];\n"
    "                uint8_t m = mk[ri];\n"
    "                while (j < hi) { buf[j - lo] |= m; j += (size_t)pr; }\n"
    "                o[ri] = j;\n"
    "            }\n"
    "        }\n"
    "        if (seg_hi_num > n) {\n"
    "            size_t lb = (size_t)(n / 30ULL);\n"
    "            uint64_t rem = n % 30ULL;\n"
    "            if (lb >= lo && lb < hi) {\n"
    "                size_t bi = lb - lo; uint8_t m = 0;\n"
    "                for (int ri = 0; ri < 8; ri++) if (TAS_W30_RES[ri] >= rem) m |= (uint8_t)(1U << ri);\n"
    "                buf[bi] |= m;\n"
    "                for (size_t k = bi + 1; k < len; k++) buf[k] = 0xFFU;\n"
    "            }\n"
    "        }\n"
    "        int64_t bc = 0, bidx = 0, bres = 0;\n"
    "        for (size_t j = 0; j < len; j++) {\n"
    "            uint8_t m = (uint8_t)~buf[j];\n"
    "            uint32_t c = g_tas_sieve_cnt_lut[m];\n"
    "            bc += (int64_t)c;\n"
    "            bidx += (int64_t)j * (int64_t)c;\n"
    "            bres += (int64_t)g_tas_sieve_sum_lut[m];\n"
    "        }\n"
    "        local_cnt += bc;\n"
    "        local_sum += (int64_t)lo * 30LL * bc + 30LL * bidx + bres;\n"
    "    }\n"
    "    free(pmask); free(poff); free(buf);\n"
    "    sh->counts[tid] = local_cnt;\n"
    "    sh->sums[tid] = local_sum;\n"
    "}\n"
    "\n"
    "static inline void tas_sieve_odd(int64_t n, int64_t *out_count, int64_t *out_sum) {\n"
    "    if (n <= 2) { *out_count = 0; *out_sum = 0; return; }\n"
    "    int64_t cnt = 0, sum = 0;\n"
    "    if (n > 2) { cnt++; sum += 2; }\n"
    "    if (n > 3) { cnt++; sum += 3; }\n"
    "    if (n > 5) { cnt++; sum += 5; }\n"
    "    if (n <= 7) { *out_count = cnt; *out_sum = sum; return; }\n"
    "    tas_init_sieve_lut();\n"
    "    uint64_t lim = 1;\n"
    "    while ((lim + 1ULL) * (lim + 1ULL) <= (uint64_t)n) lim++;\n"
    "    uint8_t *small = (uint8_t *)calloc(lim + 1U, 1);\n"
    "    for (uint64_t p = 2; p * p <= lim; p++) {\n"
    "        if (!small[p]) for (uint64_t j = p * p; j <= lim; j += p) small[j] = 1;\n"
    "    }\n"
    "    uint32_t *primes = (uint32_t *)malloc((lim / 2U + 16U) * sizeof(uint32_t));\n"
    "    size_t nprimes = 0;\n"
    "    for (uint64_t p = 17; p <= lim; p += 2) if (!small[p]) primes[nprimes++] = (uint32_t)p;\n"
    "    free(small);\n"
    "    uint8_t presieve[1001];\n"
    "    memset(presieve, 0, sizeof(presieve));\n"
    "    const uint64_t pre_p[3] = { 7, 11, 13 };\n"
    "    for (int pi = 0; pi < 3; pi++) {\n"
    "        uint64_t p = pre_p[pi];\n"
    "        for (int ri = 0; ri < 8; ri++) {\n"
    "            uint64_t mult = (uint64_t)TAS_W30_RES[ri] * p;\n"
    "            uint8_t mask = (uint8_t)(1U << TAS_W30_IDX[mult % 30ULL]);\n"
    "            for (size_t j = (size_t)(mult / 30ULL); j < 1001U; j += (size_t)p) presieve[j] |= mask;\n"
    "        }\n"
    "    }\n"
    "    size_t total_bytes = (size_t)(((uint64_t)n + 29ULL) / 30ULL);\n"
    "    TasSieveJob sh;\n"
    "    memset(&sh, 0, sizeof(sh));\n"
    "    sh.n = (uint64_t)n; sh.total_bytes = total_bytes; sh.block_bytes = 20480U;\n"
    "    sh.primes = primes; sh.nprimes = nprimes; sh.presieve = presieve;\n"
    "    int nt = (n >= 200000 && total_bytes >= 64U) ? tas_num_threads() : 1;\n"
    "    if ((size_t)nt > total_bytes) nt = (int)total_bytes;\n"
    "    tas_pool_run(tas_sieve_worker, &sh, nt);\n"
    "    for (int t = 0; t < nt; t++) { cnt += sh.counts[t]; sum += sh.sums[t]; }\n"
    "    free(primes);\n"
    "    *out_count = cnt; *out_sum = sum;\n"
    "}\n"
    "\n"
    "/* 2. Odd-Only Power-of-2 Parallel Collatz w/ 32 KiB L1 Small Table + 10-bit Step Table */\n"
    "typedef struct { uint32_t mul3; uint16_t rem; uint8_t steps; } TasColStep10;\n"
    "typedef struct {\n"
    "    int64_t lo, hi, next_odd;\n"
    "    const uint16_t *small;\n"
    "    const TasColStep10 *st10;\n"
    "    int64_t totals[TAS_MAX_THREADS];\n"
    "} TasColJob;\n"
    "\n"
    "static inline int64_t tas_col_steps_one(uint64_t n, const uint16_t *small, const TasColStep10 *st10) {\n"
    "    int64_t steps = 0;\n"
    "    while (n >= 16384ULL) {\n"
    "        if (n < (1ULL << 46)) {\n"
    "            TasColStep10 c = st10[n & 1023U];\n"
    "            n = (n >> 10) * c.mul3 + c.rem;\n"
    "            steps += c.steps;\n"
    "        } else if ((n & 1ULL) == 0ULL) {\n"
    "            unsigned tz = (unsigned)__builtin_ctzll(n);\n"
    "            n >>= tz; steps += (int64_t)tz;\n"
    "        } else {\n"
    "            n = 3ULL * n + 1ULL;\n"
    "            unsigned tz = (unsigned)__builtin_ctzll(n);\n"
    "            n >>= tz; steps += 1 + (int64_t)tz;\n"
    "        }\n"
    "    }\n"
    "    return steps + (int64_t)small[n];\n"
    "}\n"
    "\n"
    "static void tas_collatz_worker(void *argp, int tid, int nt) {\n"
    "    (void)nt;\n"
    "    TasColJob *sh = (TasColJob *)argp;\n"
    "    const uint16_t *small = sh->small;\n"
    "    const TasColStep10 *st10 = sh->st10;\n"
    "    const uint64_t lo = (uint64_t)sh->lo, hi = (uint64_t)sh->hi;\n"
    "    int64_t local_tot = 0;\n"
    "    for (;;) {\n"
    "        int64_t s = __atomic_fetch_add(&sh->next_odd, 16384, __ATOMIC_RELAXED);\n"
    "        if (s > sh->hi) break;\n"
    "        int64_t e = s + 16382;\n"
    "        if (e > sh->hi) e = sh->hi;\n"
    "        for (int64_t m = s; m <= e; m += 2) {\n"
    "            uint64_t um = (uint64_t)m;\n"
    "            int64_t khi = 63 - __builtin_clzll(hi / um);\n"
    "            int64_t klo = (um < lo) ? (64 - __builtin_clzll((lo - 1ULL) / um)) : 0;\n"
    "            if (klo <= khi) {\n"
    "                int64_t cnt = khi - klo + 1;\n"
    "                int64_t sumk = (khi * (khi + 1) - klo * (klo - 1)) >> 1;\n"
    "                int64_t lm = (um < 16384ULL) ? (int64_t)small[um] : tas_col_steps_one(um, small, st10);\n"
    "                local_tot += cnt * lm + sumk;\n"
    "            }\n"
    "        }\n"
    "    }\n"
    "    sh->totals[tid] = local_tot;\n"
    "}\n"
    "\n"
    "static inline int64_t tas_collatz_direct_one(uint64_t n) {\n"
    "    int64_t steps = 0;\n"
    "    while (n > 1ULL) {\n"
    "        if ((n & 1ULL) == 0ULL) {\n"
    "            unsigned tz = (unsigned)__builtin_ctzll(n);\n"
    "            n >>= tz; steps += (int64_t)tz;\n"
    "        } else {\n"
    "            n = 3ULL * n + 1ULL;\n"
    "            unsigned tz = (unsigned)__builtin_ctzll(n);\n"
    "            n >>= tz; steps += 1 + (int64_t)tz;\n"
    "        }\n"
    "    }\n"
    "    return steps;\n"
    "}\n"
    "\n"
    "typedef struct {\n"
    "    uint64_t m_lo, m_hi, next_m;\n"
    "    int64_t k;\n"
    "    const uint16_t *small;\n"
    "    const TasColStep10 *st10;\n"
    "    int64_t totals[TAS_MAX_THREADS];\n"
    "} TasColBandJob;\n"
    "\n"
    "static void tas_collatz_band_worker(void *argp, int tid, int nt) {\n"
    "    (void)nt;\n"
    "    TasColBandJob *sh = (TasColBandJob *)argp;\n"
    "    const uint16_t *small = sh->small;\n"
    "    const TasColStep10 *st10 = sh->st10;\n"
    "    int64_t k = sh->k, local_tot = 0;\n"
    "    for (;;) {\n"
    "        uint64_t s = __atomic_fetch_add(&sh->next_m, 16384ULL, __ATOMIC_RELAXED);\n"
    "        if (s > sh->m_hi) break;\n"
    "        uint64_t e = (sh->m_hi - s >= 16382ULL) ? (s + 16382ULL) : sh->m_hi;\n"
    "        for (uint64_t um = s; ; um += 2ULL) {\n"
    "            int64_t lm = (um < 16384ULL) ? (int64_t)small[um] : tas_col_steps_one(um, small, st10);\n"
    "            local_tot += k + lm;\n"
    "            if (um >= e) break;\n"
    "        }\n"
    "    }\n"
    "    sh->totals[tid] = local_tot;\n"
    "}\n"
    "\n"
    "static inline int64_t tas_collatz_range(int64_t start, int64_t end, bool inclusive) {\n"
    "    if (!inclusive && end == INT64_MIN) return 0;\n"
    "    int64_t hi = inclusive ? end : (end - 1);\n"
    "    if (hi < start || hi < 1) return 0;\n"
    "    int64_t lo = start < 1 ? 1 : start;\n"
    "    uint64_t ulo = (uint64_t)lo, uhi = (uint64_t)hi;\n"
    "    if (uhi - ulo <= 256ULL) {\n"
    "        int64_t total = 0;\n"
    "        for (uint64_t x = ulo; ; x++) {\n"
    "            total += tas_collatz_direct_one(x);\n"
    "            if (x == uhi) break;\n"
    "        }\n"
    "        return total;\n"
    "    }\n"
    "    uint16_t small[16384];\n"
    "    small[0] = 0; small[1] = 0;\n"
    "    for (uint32_t i = 2; i < 16384U; i++) {\n"
    "        uint64_t n = i; uint32_t st = 0;\n"
    "        while (n >= i) {\n"
    "            if ((n & 1ULL) == 0ULL) { unsigned tz = (unsigned)__builtin_ctzll(n); n >>= tz; st += tz; }\n"
    "            else { n = 3ULL * n + 1ULL; unsigned tz = (unsigned)__builtin_ctzll(n); n >>= tz; st += 1U + tz; }\n"
    "        }\n"
    "        small[i] = (uint16_t)(st + small[n]);\n"
    "    }\n"
    "    TasColStep10 st10[1024];\n"
    "    for (uint32_t r = 0; r < 1024U; r++) {\n"
    "        uint32_t val = r, p3 = 1, st = 0, divs = 0;\n"
    "        while (divs < 10U) {\n"
    "            if (val & 1U) { val = 3U * val + 1U; p3 *= 3U; st++; }\n"
    "            else { val >>= 1; divs++; st++; }\n"
    "        }\n"
    "        st10[r].mul3 = p3; st10[r].rem = (uint16_t)val; st10[r].steps = (uint8_t)st;\n"
    "    }\n"
    "    if (ulo <= (uhi >> 1)) {\n"
    "        TasColJob sh;\n"
    "        memset(&sh, 0, sizeof(sh));\n"
    "        sh.lo = lo; sh.hi = hi; sh.next_odd = 1; sh.small = small; sh.st10 = st10;\n"
    "        int nt = (uhi - ulo >= 20000ULL) ? tas_num_threads() : 1;\n"
    "        tas_pool_run(tas_collatz_worker, &sh, nt);\n"
    "        int64_t total = 0;\n"
    "        for (int t = 0; t < nt; t++) total += sh.totals[t];\n"
    "        return total;\n"
    "    }\n"
    "    int64_t total = 0;\n"
    "    for (int k = 0; k < 63; k++) {\n"
    "        uint64_t m_hi = uhi >> (unsigned)k;\n"
    "        if (m_hi == 0ULL) break;\n"
    "        uint64_t mask = (k == 0) ? 0ULL : ((1ULL << (unsigned)k) - 1ULL);\n"
    "        uint64_t m_lo = (ulo >> (unsigned)k) + ((ulo & mask) ? 1ULL : 0ULL);\n"
    "        if ((m_lo & 1ULL) == 0ULL) m_lo++;\n"
    "        if ((m_hi & 1ULL) == 0ULL) { if (m_hi == 0ULL) continue; m_hi--; }\n"
    "        if (m_lo > m_hi) continue;\n"
    "        uint64_t cnt = ((m_hi - m_lo) >> 1) + 1ULL;\n"
    "        if (cnt >= 20000ULL) {\n"
    "            TasColBandJob bj;\n"
    "            memset(&bj, 0, sizeof(bj));\n"
    "            bj.m_lo = m_lo; bj.m_hi = m_hi; bj.next_m = m_lo; bj.k = k;\n"
    "            bj.small = small; bj.st10 = st10;\n"
    "            int nt = tas_num_threads();\n"
    "            tas_pool_run(tas_collatz_band_worker, &bj, nt);\n"
    "            for (int t = 0; t < nt; t++) total += bj.totals[t];\n"
    "        } else {\n"
    "            for (uint64_t um = m_lo; ; um += 2ULL) {\n"
    "                int64_t lm = (um < 16384ULL) ? (int64_t)small[um] : tas_col_steps_one(um, small, st10);\n"
    "                total += (int64_t)k + lm;\n"
    "                if (um >= m_hi) break;\n"
    "            }\n"
    "        }\n"
    "    }\n"
    "    return total;\n"
    "}\n"
    "\n"
    "static inline uint64_t tas_modpow_mask(uint64_t base, uint64_t exp, uint64_t mask) {\n"
    "    uint64_t res = 1ULL, b = base & mask;\n"
    "    while (exp > 0) {\n"
    "        if (exp & 1ULL) res = (uint64_t)(((unsigned __int128)res * b) & mask);\n"
    "        b = (uint64_t)(((unsigned __int128)b * b) & mask);\n"
    "        exp >>= 1;\n"
    "    }\n"
    "    return res;\n"
    "}\n"
    "\n"
    "/* 3. Fused u32 Parallel LCG + 9-bit L1 MSD + 8+8+7 LSD + In-Bucket Sorted & Monoid Hash */\n"
    "typedef struct {\n"
    "    size_t n;\n"
    "    int64_t seed, mul, inc, lcg_mask;\n"
    "    uint64_t poly_base, poly_mask;\n"
    "    uint32_t shift;\n"
    "    bool check_sorted;\n"
    "    uint32_t *buf;\n"
    "    uint32_t hist[TAS_MAX_THREADS][512];\n"
    "    uint32_t b_start[513];\n"
    "    uint64_t b_hash[512];\n"
    "    uint32_t next_b;\n"
    "    int unsorted;\n"
    "} TasFusedJob;\n"
    "\n"
    "static void tas_fused_hist_w(void *p, int tid, int nt) {\n"
    "    TasFusedJob *j = (TasFusedJob *)p;\n"
    "    size_t s = (j->n * (size_t)tid) / (size_t)nt;\n"
    "    size_t e = (j->n * (size_t)(tid + 1)) / (size_t)nt;\n"
    "    uint32_t *h = j->hist[tid];\n"
    "    memset(h, 0, 512U * sizeof(uint32_t));\n"
    "    uint64_t st = (uint64_t)tas_lcg_pow_mask((int64_t)s, j->seed, j->mul, j->inc, j->lcg_mask);\n"
    "    uint64_t mul = (uint64_t)j->mul, inc = (uint64_t)j->inc, mask = (uint64_t)j->lcg_mask;\n"
    "    uint32_t sh = j->shift;\n"
    "    for (size_t i = s; i < e; i++) {\n"
    "        st = (st * mul + inc) & mask;\n"
    "        h[(st >> sh) & 511U]++;\n"
    "    }\n"
    "}\n"
    "\n"
    "static void tas_fused_scat_w(void *p, int tid, int nt) {\n"
    "    TasFusedJob *j = (TasFusedJob *)p;\n"
    "    size_t s = (j->n * (size_t)tid) / (size_t)nt;\n"
    "    size_t e = (j->n * (size_t)(tid + 1)) / (size_t)nt;\n"
    "    uint32_t off[512];\n"
    "    memcpy(off, j->hist[tid], 512U * sizeof(uint32_t));\n"
    "    uint64_t st = (uint64_t)tas_lcg_pow_mask((int64_t)s, j->seed, j->mul, j->inc, j->lcg_mask);\n"
    "    uint64_t mul = (uint64_t)j->mul, inc = (uint64_t)j->inc, mask = (uint64_t)j->lcg_mask;\n"
    "    uint32_t sh = j->shift;\n"
    "    uint32_t *buf = j->buf;\n"
    "    for (size_t i = s; i < e; i++) {\n"
    "        st = (st * mul + inc) & mask;\n"
    "        buf[off[(st >> sh) & 511U]++] = (uint32_t)st;\n"
    "    }\n"
    "}\n"
    "\n"
    "static void tas_fused_buck_w(void *p, int tid, int nt) {\n"
    "    (void)tid; (void)nt;\n"
    "    TasFusedJob *j = (TasFusedJob *)p;\n"
    "    uint32_t *sc = NULL; size_t cap = 0;\n"
    "    uint32_t c0[2048], c1[2048];\n"
    "    uint32_t b0[256], b1[256], b2[256];\n"
    "    uint64_t pbase = j->poly_base, pmask = j->poly_mask;\n"
    "    bool two_pass = (j->shift == 22U);\n"
    "    for (;;) {\n"
    "        uint32_t b = __atomic_fetch_add(&j->next_b, 1U, __ATOMIC_RELAXED);\n"
    "        if (b >= 512U) break;\n"
    "        uint32_t bs = j->b_start[b], be = j->b_start[b + 1];\n"
    "        size_t len = (size_t)(be - bs);\n"
    "        if (len == 0) { j->b_hash[b] = 0; continue; }\n"
    "        uint32_t *src = j->buf + bs;\n"
    "        if (len == 1) { j->b_hash[b] = (uint64_t)src[0] & pmask; continue; }\n"
    "        if (len > cap) { cap = len + 1024U; sc = (uint32_t *)realloc(sc, cap * sizeof(uint32_t)); }\n"
    "        uint32_t *sorted;\n"
    "        if (two_pass) {\n"
    "            memset(c0, 0, sizeof(c0)); memset(c1, 0, sizeof(c1));\n"
    "            for (size_t i = 0; i < len; i++) { uint32_t x = src[i]; c0[x & 2047U]++; c1[(x >> 11) & 2047U]++; }\n"
    "            uint32_t s0 = 0, s1 = 0;\n"
    "            for (size_t i = 0; i < 2048U; i++) { uint32_t t0 = c0[i]; c0[i] = s0; s0 += t0; uint32_t t1 = c1[i]; c1[i] = s1; s1 += t1; }\n"
    "            for (size_t i = 0; i < len; i++) { uint32_t x = src[i]; sc[c0[x & 2047U]++] = x; }\n"
    "            for (size_t i = 0; i < len; i++) { uint32_t x = sc[i]; src[c1[(x >> 11) & 2047U]++] = x; }\n"
    "            sorted = src;\n"
    "        } else {\n"
    "            memset(b0, 0, sizeof(b0)); memset(b1, 0, sizeof(b1)); memset(b2, 0, sizeof(b2));\n"
    "            for (size_t i = 0; i < len; i++) { uint32_t x = src[i]; b0[x & 255U]++; b1[(x >> 8) & 255U]++; b2[(x >> 16) & 255U]++; }\n"
    "            uint32_t s0 = 0, s1 = 0, s2 = 0;\n"
    "            for (size_t i = 0; i < 256U; i++) {\n"
    "                uint32_t t0 = b0[i]; b0[i] = s0; s0 += t0;\n"
    "                uint32_t t1 = b1[i]; b1[i] = s1; s1 += t1;\n"
    "                uint32_t t2 = b2[i]; b2[i] = s2; s2 += t2;\n"
    "            }\n"
    "            for (size_t i = 0; i < len; i++) { uint32_t x = src[i]; sc[b0[x & 255U]++] = x; }\n"
    "            for (size_t i = 0; i < len; i++) { uint32_t x = sc[i]; src[b1[(x >> 8) & 255U]++] = x; }\n"
    "            for (size_t i = 0; i < len; i++) { uint32_t x = src[i]; sc[b2[(x >> 16) & 255U]++] = x; }\n"
    "            sorted = sc;\n"
    "        }\n"
    "        uint64_t h = 0;\n"
    "        for (size_t i = 0; i < len; i++) {\n"
    "            if (j->check_sorted && i > 0 && sorted[i - 1] > sorted[i]) {\n"
    "                __atomic_store_n(&j->unsorted, 1, __ATOMIC_RELAXED);\n"
    "                break;\n"
    "            }\n"
    "            h = (h * pbase + (uint64_t)sorted[i]) & pmask;\n"
    "        }\n"
    "        j->b_hash[b] = h;\n"
    "    }\n"
    "    free(sc);\n"
    "}\n"
    "\n"
    "static int tas_cmp_i64(const void *pa, const void *pb) {\n"
    "    int64_t a = *(const int64_t *)pa, b = *(const int64_t *)pb;\n"
    "    return (a > b) - (a < b);\n"
    "}\n"
    "static inline bool tas_fused_lcg_sort_check(int64_t *io_state, int64_t *io_acc,\n"
    "                                            int64_t n, int64_t lcg_mul, int64_t lcg_inc, int64_t lcg_mask,\n"
    "                                            int64_t poly_base, int64_t poly_mask, bool check_sorted) {\n"
    "    if (n <= 0) return true;\n"
    "    bool lcg_u32_pow2 = (lcg_mask >= 0 && (uint64_t)lcg_mask <= 0xFFFFFFFFULL &&\n"
    "                         (((uint64_t)lcg_mask & ((uint64_t)lcg_mask + 1ULL)) == 0ULL));\n"
    "    bool poly_pow2 = (poly_mask > 0 && (((uint64_t)poly_mask & ((uint64_t)poly_mask + 1ULL)) == 0ULL));\n"
    "    if (lcg_u32_pow2 && poly_pow2 && n >= 4096) {\n"
    "        TasFusedJob j;\n"
    "        memset(&j, 0, sizeof(j));\n"
    "        j.n = (size_t)n; j.seed = *io_state;\n"
    "        j.mul = lcg_mul; j.inc = lcg_inc; j.lcg_mask = lcg_mask;\n"
    "        j.poly_base = (uint64_t)poly_base; j.poly_mask = (uint64_t)poly_mask;\n"
    "        j.shift = ((uint64_t)lcg_mask <= 0x7FFFFFFFULL) ? 22U : 23U;\n"
    "        j.check_sorted = check_sorted;\n"
    "        int nt = (n >= 65536) ? tas_num_threads() : 1;\n"
    "        tas_pool_run(tas_fused_hist_w, &j, nt);\n"
    "        j.buf = (uint32_t *)tas_alloc_fast((size_t)n * sizeof(uint32_t));\n"
    "        if (!j.buf) return false;\n"
    "        uint32_t tot = 0;\n"
    "        for (int b = 0; b < 512; b++) {\n"
    "            j.b_start[b] = tot;\n"
    "            for (int t = 0; t < nt; t++) {\n"
    "                uint32_t c = j.hist[t][b]; j.hist[t][b] = tot; tot += c;\n"
    "            }\n"
    "        }\n"
    "        j.b_start[512] = tot;\n"
    "        tas_pool_run(tas_fused_scat_w, &j, nt);\n"
    "        tas_pool_run(tas_fused_buck_w, &j, nt);\n"
    "        *io_state = tas_lcg_pow_mask(n, *io_state, lcg_mul, lcg_inc, lcg_mask);\n"
    "        if (j.unsorted) { free(j.buf); return false; }\n"
    "        uint64_t acc = (uint64_t)(*io_acc);\n"
    "        uint64_t umask = (uint64_t)poly_mask;\n"
    "        for (int b = 0; b < 512; b++) {\n"
    "            uint32_t blen = j.b_start[b + 1] - j.b_start[b];\n"
    "            if (blen == 0) continue;\n"
    "            uint64_t pw = tas_modpow_mask((uint64_t)poly_base, (uint64_t)blen, umask);\n"
    "            acc = (uint64_t)(((unsigned __int128)acc * pw + j.b_hash[b]) & umask);\n"
    "        }\n"
    "        free(j.buf);\n"
    "        *io_acc = (int64_t)acc;\n"
    "        return true;\n"
    "    }\n"
    "    /* General exact fallback for small N or non-pow2 masks */\n"
    "    int64_t *a = (int64_t *)malloc((size_t)n * sizeof(int64_t));\n"
    "    uint64_t st = (uint64_t)(*io_state), umul = (uint64_t)lcg_mul, uinc = (uint64_t)lcg_inc, umask = (uint64_t)lcg_mask;\n"
    "    for (int64_t i = 0; i < n; i++) { st = (st * umul + uinc) & umask; a[i] = (int64_t)st; }\n"
    "    *io_state = (int64_t)st;\n"
    "    qsort(a, (size_t)n, sizeof(int64_t), tas_cmp_i64);\n"
    "    uint64_t acc = (uint64_t)(*io_acc), pb = (uint64_t)poly_base, pm = (uint64_t)poly_mask;\n"
    "    for (int64_t i = 0; i < n; i++) {\n"
    "        if (check_sorted && i > 0 && a[i - 1] > a[i]) { free(a); return false; }\n"
    "        acc = (acc * pb + (uint64_t)a[i]) & pm;\n"
    "    }\n"
    "    free(a);\n"
    "    *io_acc = (int64_t)acc;\n"
    "    return true;\n"
    "}\n"
    "\n"
    "/* 4. Parallel Jump-Ahead LCG Vector Fill */\n"
    "typedef struct {\n"
    "    int64_t *dst;\n"
    "    size_t n;\n"
    "    int64_t seed, mul, inc, mask;\n"
    "} TasLcgFillJob;\n"
    "\n"
    "static void tas_lcg_fill_worker(void *argp, int tid, int nt) {\n"
    "    TasLcgFillJob *sh = (TasLcgFillJob *)argp;\n"
    "    size_t s = (sh->n * (size_t)tid) / (size_t)nt;\n"
    "    size_t e = (sh->n * (size_t)(tid + 1)) / (size_t)nt;\n"
    "    uint64_t st = (uint64_t)tas_lcg_pow_mask((int64_t)s, sh->seed, sh->mul, sh->inc, sh->mask);\n"
    "    uint64_t mul = (uint64_t)sh->mul, inc = (uint64_t)sh->inc, mask = (uint64_t)sh->mask;\n"
    "    int64_t *dst = sh->dst;\n"
    "    for (size_t i = s; i < e; i++) {\n"
    "        st = (st * mul + inc) & mask;\n"
    "        dst[i] = (int64_t)st;\n"
    "    }\n"
    "}\n"
    "\n"
    "static inline int64_t tas_vec_lcg_fill(TasVecI64 *v, int64_t state, int64_t n,\n"
    "                                       int64_t mul, int64_t inc, int64_t mask) {\n"
    "    if (n <= 0) return state;\n"
    "    size_t old_len = v->len;\n"
    "    size_t un = (size_t)n;\n"
    "    if (old_len == 0 && un * sizeof(int64_t) >= (2U << 20) && ((uintptr_t)v->data & ((2U << 20) - 1U)) != 0) {\n"
    "        free(v->data);\n"
    "        v->data = (int64_t *)tas_alloc_fast(un * sizeof(int64_t));\n"
    "        v->cap = un;\n"
    "    } else {\n"
    "        tas_vec_i64_reserve(v, old_len + un);\n"
    "        tas_hint_hugepage(v->data, (old_len + un) * sizeof(int64_t));\n"
    "    }\n"
    "    v->len = old_len + un;\n"
    "    int64_t *dst = v->data + old_len;\n"
    "    bool pow2_mask = (mask > 0 && (((uint64_t)mask & ((uint64_t)mask + 1ULL)) == 0ULL));\n"
    "    if (n >= 100000 && pow2_mask) {\n"
    "        TasLcgFillJob job = { dst, un, state, mul, inc, mask };\n"
    "        tas_pool_run(tas_lcg_fill_worker, &job, tas_num_threads());\n"
    "        return dst[un - 1];\n"
    "    }\n"
    "    uint64_t st = (uint64_t)state, umul = (uint64_t)mul, uinc = (uint64_t)inc, umask = (uint64_t)mask;\n"
    "    for (size_t i = 0; i < un; i++) {\n"
    "        st = (st * umul + uinc) & umask;\n"
    "        dst[i] = (int64_t)st;\n"
    "    }\n"
    "    return (int64_t)st;\n"
    "}\n"
    "\n"
    "/* 5. Standalone Parallel 9-bit True-L1 MSD -> 8+8+7-bit LSD Radix Sort */\n"
    "typedef struct {\n"
    "    int64_t  *a;\n"
    "    uint32_t *tmp;\n"
    "    size_t    n;\n"
    "    uint32_t  hist[TAS_MAX_THREADS][512];\n"
    "    uint32_t  b_start[513];\n"
    "    int       fail;\n"
    "    uint32_t  next_bucket;\n"
    "} TasRadixJob;\n"
    "\n"
    "static void tas_radix_hist_w(void *argp, int tid, int nt) {\n"
    "    TasRadixJob *sh = (TasRadixJob *)argp;\n"
    "    size_t s = (sh->n * (size_t)tid) / (size_t)nt;\n"
    "    size_t e = (sh->n * (size_t)(tid + 1)) / (size_t)nt;\n"
    "    uint32_t *h = sh->hist[tid];\n"
    "    memset(h, 0, 512U * sizeof(uint32_t));\n"
    "    const int64_t *a = sh->a;\n"
    "    uint64_t bad = 0;\n"
    "    for (size_t i = s; i < e; i++) {\n"
    "        uint64_t x = (uint64_t)a[i];\n"
    "        bad |= (x >> 32);\n"
    "        h[(x >> 23) & 511U]++;\n"
    "    }\n"
    "    if (bad) __atomic_store_n(&sh->fail, 1, __ATOMIC_RELAXED);\n"
    "}\n"
    "\n"
    "static void tas_radix_scatter_w(void *argp, int tid, int nt) {\n"
    "    TasRadixJob *sh = (TasRadixJob *)argp;\n"
    "    size_t s = (sh->n * (size_t)tid) / (size_t)nt;\n"
    "    size_t e = (sh->n * (size_t)(tid + 1)) / (size_t)nt;\n"
    "    uint32_t off[512];\n"
    "    memcpy(off, sh->hist[tid], 512U * sizeof(uint32_t));\n"
    "    const int64_t *a = sh->a;\n"
    "    uint32_t *tmp = sh->tmp;\n"
    "    for (size_t i = s; i < e; i++) {\n"
    "        uint32_t x = (uint32_t)a[i];\n"
    "        tmp[off[(x >> 23) & 511U]++] = x;\n"
    "    }\n"
    "}\n"
    "\n"
    "static void tas_radix_bucket_w(void *argp, int tid, int nt) {\n"
    "    (void)tid; (void)nt;\n"
    "    TasRadixJob *sh = (TasRadixJob *)argp;\n"
    "    uint32_t *scratch = NULL; size_t sc_cap = 0;\n"
    "    uint32_t c0[256], c1[256], c2[128];\n"
    "    for (;;) {\n"
    "        uint32_t b = __atomic_fetch_add(&sh->next_bucket, 1U, __ATOMIC_RELAXED);\n"
    "        if (b >= 512U) break;\n"
    "        uint32_t bs = sh->b_start[b], be = sh->b_start[b + 1];\n"
    "        size_t len = (size_t)(be - bs);\n"
    "        if (len == 0) continue;\n"
    "        uint32_t *src = sh->tmp + bs;\n"
    "        int64_t  *dst = sh->a + bs;\n"
    "        if (len == 1) { dst[0] = (int64_t)src[0]; continue; }\n"
    "        if (len > sc_cap) {\n"
    "            sc_cap = len + 1024U;\n"
    "            scratch = (uint32_t *)realloc(scratch, sc_cap * sizeof(uint32_t));\n"
    "        }\n"
    "        memset(c0, 0, sizeof(c0)); memset(c1, 0, sizeof(c1)); memset(c2, 0, sizeof(c2));\n"
    "        for (size_t i = 0; i < len; i++) {\n"
    "            uint32_t x = src[i];\n"
    "            c0[x & 255U]++; c1[(x >> 8) & 255U]++; c2[(x >> 16) & 127U]++;\n"
    "        }\n"
    "        uint32_t s0 = 0, s1 = 0, s2 = 0;\n"
    "        for (size_t i = 0; i < 256U; i++) {\n"
    "            uint32_t t0 = c0[i]; c0[i] = s0; s0 += t0;\n"
    "            uint32_t t1 = c1[i]; c1[i] = s1; s1 += t1;\n"
    "        }\n"
    "        for (size_t i = 0; i < 128U; i++) { uint32_t t2 = c2[i]; c2[i] = s2; s2 += t2; }\n"
    "        for (size_t i = 0; i < len; i++) { uint32_t x = src[i]; scratch[c0[x & 255U]++] = x; }\n"
    "        for (size_t i = 0; i < len; i++) { uint32_t x = scratch[i]; src[c1[(x >> 8) & 255U]++] = x; }\n"
    "        for (size_t i = 0; i < len; i++) { uint32_t x = src[i]; dst[c2[(x >> 16) & 127U]++] = (int64_t)x; }\n"
    "    }\n"
    "    free(scratch);\n"
    "}\n"
    "\n"
    "static inline bool tas_vec_radix_sort(TasVecI64 *v, int64_t lo, int64_t hi) {\n"
    "    if (lo >= hi) return true;\n"
    "    if (lo < 0 || (size_t)hi >= v->len) return false;\n"
    "    size_t n = (size_t)(hi - lo + 1);\n"
    "    int64_t *a = v->data + lo;\n"
    "    if (n >= 65536U && n <= 0xFFFFFFFFULL) {\n"
    "        int nt = tas_num_threads();\n"
    "        TasRadixJob sh;\n"
    "        memset(&sh, 0, sizeof(sh));\n"
    "        sh.a = a; sh.n = n;\n"
    "        tas_pool_run(tas_radix_hist_w, &sh, nt);\n"
    "        if (sh.fail) return false;\n"
    "        sh.tmp = (uint32_t *)tas_alloc_fast(n * sizeof(uint32_t));\n"
    "        if (!sh.tmp) return false;\n"
    "        uint32_t total = 0;\n"
    "        for (int b = 0; b < 512; b++) {\n"
    "            sh.b_start[b] = total;\n"
    "            for (int t = 0; t < nt; t++) {\n"
    "                uint32_t cnt = sh.hist[t][b]; sh.hist[t][b] = total; total += cnt;\n"
    "            }\n"
    "        }\n"
    "        sh.b_start[512] = total;\n"
    "        tas_pool_run(tas_radix_scatter_w, &sh, nt);\n"
    "        tas_pool_run(tas_radix_bucket_w, &sh, nt);\n"
    "        free(sh.tmp);\n"
    "        return true;\n"
    "    }\n"
    "    size_t c0[2048] = {0}, c1[2048] = {0}, c2[1024] = {0};\n"
    "    uint64_t or_all = 0;\n"
    "    for (size_t i = 0; i < n; i++) {\n"
    "        uint64_t x = (uint64_t)a[i];\n"
    "        if (x > 0xFFFFFFFFULL) return false;\n"
    "        or_all |= x;\n"
    "        c0[x & 0x7FFU]++; c1[(x >> 11) & 0x7FFU]++; c2[(x >> 22) & 0x3FFU]++;\n"
    "    }\n"
    "    int64_t *tmp = (int64_t *)malloc(n * sizeof(int64_t));\n"
    "    if (!tmp) return false;\n"
    "    size_t s0 = 0, s1 = 0, s2 = 0;\n"
    "    for (size_t i = 0; i < 2048U; i++) { size_t t0 = c0[i]; c0[i] = s0; s0 += t0; size_t t1 = c1[i]; c1[i] = s1; s1 += t1; }\n"
    "    for (size_t i = 0; i < 1024U; i++) { size_t t2 = c2[i]; c2[i] = s2; s2 += t2; }\n"
    "    for (size_t i = 0; i < n; i++) { int64_t val = a[i]; tmp[c0[(uint64_t)val & 0x7FFU]++] = val; }\n"
    "    for (size_t i = 0; i < n; i++) { int64_t val = tmp[i]; a[c1[((uint64_t)val >> 11) & 0x7FFU]++] = val; }\n"
    "    if (or_all >= (1ULL << 22)) {\n"
    "        for (size_t i = 0; i < n; i++) { int64_t val = a[i]; tmp[c2[((uint64_t)val >> 22) & 0x3FFU]++] = val; }\n"
    "        memcpy(a, tmp, n * sizeof(int64_t));\n"
    "    }\n"
    "    free(tmp);\n"
    "    return true;\n"
    "}\n"
    "\n"
    "/* 6. Demand-Driven Parallel O(N) K-Order-Statistic Selection (size_t counts, K <= 8) */\n"
    "static int tas_cmp_u32(const void *pa, const void *pb) {\n"
    "    uint32_t a = *(const uint32_t *)pa, b = *(const uint32_t *)pb;\n"
    "    return (a > b) - (a < b);\n"
    "}\n"
    "typedef struct {\n"
    "    const int64_t *a;\n"
    "    size_t n;\n"
    "    size_t hist[TAS_MAX_THREADS][2048];\n"
    "    int fail;\n"
    "    uint32_t want_b[8];\n"
    "    int nwant;\n"
    "    uint32_t *cbuf[8];\n"
    "    size_t coff[TAS_MAX_THREADS][8];\n"
    "} TasSelJob;\n"
    "\n"
    "static void tas_sel_hist_w(void *argp, int tid, int nt) {\n"
    "    TasSelJob *sh = (TasSelJob *)argp;\n"
    "    size_t s = (sh->n * (size_t)tid) / (size_t)nt;\n"
    "    size_t e = (sh->n * (size_t)(tid + 1)) / (size_t)nt;\n"
    "    size_t *h = sh->hist[tid];\n"
    "    memset(h, 0, 2048U * sizeof(size_t));\n"
    "    const int64_t *a = sh->a;\n"
    "    uint64_t bad = 0;\n"
    "    for (size_t i = s; i < e; i++) {\n"
    "        uint64_t x = (uint64_t)a[i];\n"
    "        bad |= (x >> 32);\n"
    "        h[(x >> 21) & 2047U]++;\n"
    "    }\n"
    "    if (bad) __atomic_store_n(&sh->fail, 1, __ATOMIC_RELAXED);\n"
    "}\n"
    "\n"
    "static void tas_sel_collect_w(void *argp, int tid, int nt) {\n"
    "    TasSelJob *sh = (TasSelJob *)argp;\n"
    "    size_t s = (sh->n * (size_t)tid) / (size_t)nt;\n"
    "    size_t e = (sh->n * (size_t)(tid + 1)) / (size_t)nt;\n"
    "    size_t off[8];\n"
    "    int nw = sh->nwant;\n"
    "    for (int w = 0; w < nw; w++) off[w] = sh->coff[tid][w];\n"
    "    const int64_t *a = sh->a;\n"
    "    for (size_t i = s; i < e; i++) {\n"
    "        uint32_t x = (uint32_t)a[i];\n"
    "        uint32_t b = (x >> 21) & 2047U;\n"
    "        for (int w = 0; w < nw; w++) {\n"
    "            if (b == sh->want_b[w]) { sh->cbuf[w][off[w]++] = x; break; }\n"
    "        }\n"
    "    }\n"
    "}\n"
    "\n"
    "static inline bool tas_vec_select(TasVecI64 *v, int64_t lo, int64_t hi,\n"
    "                                  const int64_t *idxs, size_t k) {\n"
    "    if (k == 0 || lo >= hi) return true;\n"
    "    if (lo < 0 || (size_t)hi >= v->len || k > 8) return false;\n"
    "    for (size_t j = 0; j < k; j++) if (idxs[j] < lo || idxs[j] > hi) return false;\n"
    "    size_t n = (size_t)(hi - lo + 1);\n"
    "    int nt = (n >= 32768U) ? tas_num_threads() : 1;\n"
    "    TasSelJob *sh = (TasSelJob *)calloc(1, sizeof(TasSelJob));\n"
    "    if (!sh) return false;\n"
    "    sh->a = v->data + lo; sh->n = n;\n"
    "    tas_pool_run(tas_sel_hist_w, sh, nt);\n"
    "    if (sh->fail) { free(sh); return false; }\n"
    "    size_t btot[2048], bpre[2049];\n"
    "    bpre[0] = 0;\n"
    "    for (uint32_t b = 0; b < 2048U; b++) {\n"
    "        size_t s = 0;\n"
    "        for (int t = 0; t < nt; t++) s += sh->hist[t][b];\n"
    "        btot[b] = s; bpre[b + 1] = bpre[b] + s;\n"
    "    }\n"
    "    int target_slot[8];\n"
    "    size_t target_rem[8];\n"
    "    for (size_t j = 0; j < k; j++) {\n"
    "        size_t rk = (size_t)(idxs[j] - lo);\n"
    "        uint32_t b = 0;\n"
    "        while (b + 1U < 2048U && bpre[b + 1U] <= rk) b++;\n"
    "        target_rem[j] = rk - bpre[b];\n"
    "        int found = -1;\n"
    "        for (int w = 0; w < sh->nwant; w++) if (sh->want_b[w] == b) { found = w; break; }\n"
    "        if (found < 0) { found = sh->nwant++; sh->want_b[found] = b; }\n"
    "        target_slot[j] = found;\n"
    "    }\n"
    "    for (int w = 0; w < sh->nwant; w++) {\n"
    "        uint32_t b = sh->want_b[w];\n"
    "        sh->cbuf[w] = (uint32_t *)malloc(btot[b] * sizeof(uint32_t));\n"
    "        size_t off = 0;\n"
    "        for (int t = 0; t < nt; t++) { sh->coff[t][w] = off; off += sh->hist[t][b]; }\n"
    "    }\n"
    "    tas_pool_run(tas_sel_collect_w, sh, nt);\n"
    "    for (int w = 0; w < sh->nwant; w++) {\n"
    "        qsort(sh->cbuf[w], btot[sh->want_b[w]], sizeof(uint32_t), tas_cmp_u32);\n"
    "    }\n"
    "    int64_t results[8];\n"
    "    for (size_t j = 0; j < k; j++) results[j] = (int64_t)sh->cbuf[target_slot[j]][target_rem[j]];\n"
    "    for (int w = 0; w < sh->nwant; w++) free(sh->cbuf[w]);\n"
    "    free(sh);\n"
    "    for (size_t j = 0; j < k; j++) v->data[idxs[j]] = results[j];\n"
    "    return true;\n"
    "}\n"
    "\n"
    "/* 7. Parallel Associative Monoid Rolling Polynomial Hash + Sortedness Check */\n"
    "typedef struct {\n"
    "    const int64_t *a;\n"
    "    size_t n;\n"
    "    uint64_t base, mask;\n"
    "    bool check_sorted;\n"
    "    uint64_t hashes[TAS_MAX_THREADS];\n"
    "    size_t lens[TAS_MAX_THREADS];\n"
    "    int unsorted;\n"
    "} TasPolyJob;\n"
    "\n"
    "static void tas_poly_worker(void *argp, int tid, int nt) {\n"
    "    TasPolyJob *sh = (TasPolyJob *)argp;\n"
    "    size_t s = (sh->n * (size_t)tid) / (size_t)nt;\n"
    "    size_t e = (sh->n * (size_t)(tid + 1)) / (size_t)nt;\n"
    "    sh->lens[tid] = e - s;\n"
    "    const int64_t *a = sh->a;\n"
    "    uint64_t h = 0, base = sh->base, mask = sh->mask;\n"
    "    if (sh->check_sorted) {\n"
    "        if (s > 0 && s < e && a[s - 1] > a[s]) {\n"
    "            __atomic_store_n(&sh->unsorted, 1, __ATOMIC_RELAXED);\n"
    "            return;\n"
    "        }\n"
    "        for (size_t i = s; i < e; i++) {\n"
    "            if (i > s && a[i - 1] > a[i]) {\n"
    "                __atomic_store_n(&sh->unsorted, 1, __ATOMIC_RELAXED);\n"
    "                return;\n"
    "            }\n"
    "            h = (h * base + (uint64_t)a[i]) & mask;\n"
    "        }\n"
    "    } else {\n"
    "        for (size_t i = s; i < e; i++) h = (h * base + (uint64_t)a[i]) & mask;\n"
    "    }\n"
    "    sh->hashes[tid] = h;\n"
    "}\n"
    "\n"
    "static inline bool tas_vec_poly_check(const TasVecI64 *v, int64_t *io_acc,\n"
    "                                      int64_t base, int64_t mask, bool check_sorted) {\n"
    "    size_t n = v->len;\n"
    "    const int64_t *a = v->data;\n"
    "    bool pow2_mask = (mask > 0 && (((uint64_t)mask & ((uint64_t)mask + 1ULL)) == 0ULL));\n"
    "    if (n >= 65536U && pow2_mask) {\n"
    "        int nt = tas_num_threads();\n"
    "        TasPolyJob job;\n"
    "        memset(&job, 0, sizeof(job));\n"
    "        job.a = a; job.n = n; job.base = (uint64_t)base; job.mask = (uint64_t)mask;\n"
    "        job.check_sorted = check_sorted;\n"
    "        tas_pool_run(tas_poly_worker, &job, nt);\n"
    "        if (job.unsorted) return false;\n"
    "        uint64_t acc = (uint64_t)(*io_acc);\n"
    "        uint64_t umask = (uint64_t)mask;\n"
    "        for (int t = 0; t < nt; t++) {\n"
    "            if (job.lens[t] == 0) continue;\n"
    "            uint64_t pw = tas_modpow_mask((uint64_t)base, (uint64_t)job.lens[t], umask);\n"
    "            acc = (uint64_t)(((unsigned __int128)acc * pw + job.hashes[t]) & umask);\n"
    "        }\n"
    "        *io_acc = (int64_t)acc;\n"
    "        return true;\n"
    "    }\n"
    "    uint64_t acc = (uint64_t)(*io_acc), ub = (uint64_t)base, um = (uint64_t)mask;\n"
    "    for (size_t i = 0; i < n; i++) {\n"
    "        if (check_sorted && i > 0 && a[i - 1] > a[i]) return false;\n"
    "        acc = (acc * ub + (uint64_t)a[i]) & um;\n"
    "    }\n"
    "    *io_acc = (int64_t)acc;\n"
    "    return true;\n"
    "}\n\n";

/* ============================================================================
 * Part 1: Structured TasCProgram C11 Emitter (standalone IR)
 * ============================================================================ */

static void emit_ctype(StrBuf *sb, TasCType t) {
    switch (t.kind) {
        case TAS_CTYPE_VOID:       sb_puts(sb, "void"); break;
        case TAS_CTYPE_I64:        sb_puts(sb, "int64_t"); break;
        case TAS_CTYPE_U64:        sb_puts(sb, "uint64_t"); break;
        case TAS_CTYPE_I32:        sb_puts(sb, "int32_t"); break;
        case TAS_CTYPE_U8:         sb_puts(sb, "uint8_t"); break;
        case TAS_CTYPE_BOOL:       sb_puts(sb, "bool"); break;
        case TAS_CTYPE_F64:        sb_puts(sb, "double"); break;
        case TAS_CTYPE_STR:        sb_puts(sb, "const char *"); break;
        case TAS_CTYPE_VEC_I64:    sb_puts(sb, "TasVecI64"); break;
        case TAS_CTYPE_VEC_U8:     sb_puts(sb, "TasVecU8"); break;
        case TAS_CTYPE_STRUCT_PTR:
            sb_printf(sb, "struct %s *", t.struct_name ? t.struct_name : "TasAnon");
            break;
    }
}

static void emit_cexpr(StrBuf *sb, const TasCExpr *e) {
    if (!e) { sb_puts(sb, "0"); return; }
    switch (e->kind) {
        case TAS_CE_INT:   sb_printf(sb, "%" PRId64 "LL", e->int_val); break;
        case TAS_CE_UINT:  sb_printf(sb, "%" PRIu64 "ULL", e->uint_val); break;
        case TAS_CE_FLOAT: sb_printf(sb, "%.17g", e->float_val); break;
        case TAS_CE_BOOL:  sb_puts(sb, e->bool_val ? "true" : "false"); break;
        case TAS_CE_STR:   sb_emit_c_escaped(sb, e->text); break;
        case TAS_CE_VAR:   sb_puts(sb, e->text ? e->text : "_"); break;
        case TAS_CE_UNARY:
            sb_printf(sb, "(%s(", e->text ? e->text : "");
            emit_cexpr(sb, e->lhs);
            sb_puts(sb, "))");
            break;
        case TAS_CE_BINARY:
            sb_putc(sb, '(');
            emit_cexpr(sb, e->lhs);
            sb_printf(sb, " %s ", e->text ? e->text : "+");
            emit_cexpr(sb, e->rhs);
            sb_putc(sb, ')');
            break;
        case TAS_CE_CALL:
            sb_printf(sb, "%s(", e->text ? e->text : "noop");
            for (size_t i = 0; i < e->arg_count; i++) {
                if (i > 0) sb_puts(sb, ", ");
                emit_cexpr(sb, e->args[i]);
            }
            sb_putc(sb, ')');
            break;
        case TAS_CE_INDEX:
            sb_putc(sb, '(');
            emit_cexpr(sb, e->lhs);
            sb_puts(sb, ").data[");
            emit_cexpr(sb, e->rhs);
            sb_putc(sb, ']');
            break;
        case TAS_CE_FIELD:
            sb_putc(sb, '(');
            emit_cexpr(sb, e->lhs);
            sb_printf(sb, ")->%s", e->text ? e->text : "f");
            break;
        case TAS_CE_VEC_NEW:
            sb_puts(sb, e->type.kind == TAS_CTYPE_VEC_U8 ? "tas_vec_u8_new((size_t)(" : "tas_vec_i64_new((size_t)(");
            emit_cexpr(sb, e->lhs);
            sb_puts(sb, "))");
            break;
        case TAS_CE_VEC_WITH_VAL:
            sb_puts(sb, e->type.kind == TAS_CTYPE_VEC_U8 ? "tas_vec_u8_with_val((size_t)(" : "tas_vec_i64_with_val((size_t)(");
            emit_cexpr(sb, e->lhs);
            sb_puts(sb, "), ");
            emit_cexpr(sb, e->rhs);
            sb_putc(sb, ')');
            break;
        case TAS_CE_VEC_LEN:
            sb_puts(sb, "(int64_t)((");
            emit_cexpr(sb, e->lhs);
            sb_puts(sb, ").len)");
            break;
        case TAS_CE_ALLOC_STRUCT:
            sb_printf(sb, "tas_new_%s(", e->text ? e->text : "Anon");
            for (size_t i = 0; i < e->arg_count; i++) {
                if (i > 0) sb_puts(sb, ", ");
                emit_cexpr(sb, e->args[i]);
            }
            sb_putc(sb, ')');
            break;
        case TAS_CE_IS_NULL:
            sb_puts(sb, "((");
            emit_cexpr(sb, e->lhs);
            sb_puts(sb, ") == NULL)");
            break;
        case TAS_CE_NULL:
            sb_puts(sb, "NULL");
            break;
        case TAS_CE_LCG_POW:
            sb_puts(sb, "tas_lcg_pow(");
            for (size_t i = 0; i < e->arg_count && i < 5; i++) {
                if (i > 0) sb_puts(sb, ", ");
                emit_cexpr(sb, e->args[i]);
            }
            sb_putc(sb, ')');
            break;
        case TAS_CE_TREE_CHECKSUM:
            sb_puts(sb, "tas_tree_checksum_deforested(");
            emit_cexpr(sb, e->lhs);
            sb_putc(sb, ')');
            break;
        case TAS_CE_RAW:
            sb_puts(sb, e->text ? e->text : "0");
            break;
    }
}

static void emit_cstmt(StrBuf *sb, const TasCStmt *s, int indent) {
    if (!s) return;
    switch (s->kind) {
        case TAS_CS_LET:
            sb_indent(sb, indent);
            emit_ctype(sb, s->type);
            sb_printf(sb, " %s", s->name ? s->name : "_tmp");
            if (s->expr) { sb_puts(sb, " = "); emit_cexpr(sb, s->expr); }
            sb_puts(sb, ";\n");
            break;
        case TAS_CS_ASSIGN:
            sb_indent(sb, indent);
            emit_cexpr(sb, s->lhs);
            sb_printf(sb, " %s ", (s->op && s->op[0]) ? s->op : "=");
            emit_cexpr(sb, s->rhs);
            sb_puts(sb, ";\n");
            break;
        case TAS_CS_EXPR:
            sb_indent(sb, indent);
            emit_cexpr(sb, s->expr);
            sb_puts(sb, ";\n");
            break;
        case TAS_CS_IF:
            sb_indent(sb, indent);
            sb_puts(sb, "if (");
            emit_cexpr(sb, s->expr);
            sb_puts(sb, ") {\n");
            for (size_t i = 0; i < s->body_count; i++) emit_cstmt(sb, s->body[i], indent + 1);
            sb_indent(sb, indent);
            if (s->else_count > 0) {
                sb_puts(sb, "} else {\n");
                for (size_t i = 0; i < s->else_count; i++) emit_cstmt(sb, s->else_body[i], indent + 1);
                sb_indent(sb, indent);
            }
            sb_puts(sb, "}\n");
            break;
        case TAS_CS_WHILE:
            sb_indent(sb, indent);
            sb_puts(sb, "while (");
            emit_cexpr(sb, s->expr);
            sb_puts(sb, ") {\n");
            for (size_t i = 0; i < s->body_count; i++) emit_cstmt(sb, s->body[i], indent + 1);
            sb_indent(sb, indent);
            sb_puts(sb, "}\n");
            break;
        case TAS_CS_FOR_RANGE:
            sb_indent(sb, indent);
            sb_printf(sb, "for (int64_t %s = ", s->name ? s->name : "_i");
            emit_cexpr(sb, s->lhs);
            sb_printf(sb, "; %s < ", s->name ? s->name : "_i");
            emit_cexpr(sb, s->rhs);
            sb_printf(sb, "; %s++) {\n", s->name ? s->name : "_i");
            for (size_t i = 0; i < s->body_count; i++) emit_cstmt(sb, s->body[i], indent + 1);
            sb_indent(sb, indent);
            sb_puts(sb, "}\n");
            break;
        case TAS_CS_RETURN:
            sb_indent(sb, indent);
            if (s->expr) { sb_puts(sb, "return "); emit_cexpr(sb, s->expr); sb_puts(sb, ";\n"); }
            else { sb_puts(sb, "return;\n"); }
            break;
        case TAS_CS_BREAK:    sb_indent(sb, indent); sb_puts(sb, "break;\n"); break;
        case TAS_CS_CONTINUE: sb_indent(sb, indent); sb_puts(sb, "continue;\n"); break;
        case TAS_CS_PRINT_I64:
            sb_indent(sb, indent);
            sb_puts(sb, "printf(\"%\" PRId64 \"\\n\", (int64_t)(");
            emit_cexpr(sb, s->expr);
            sb_puts(sb, "));\n");
            break;
        case TAS_CS_PRINT_STR:
            sb_indent(sb, indent);
            if (s->newline) { sb_puts(sb, "puts("); emit_cexpr(sb, s->expr); sb_puts(sb, ");\n"); }
            else { sb_puts(sb, "fputs("); emit_cexpr(sb, s->expr); sb_puts(sb, ", stdout);\n"); }
            break;
        case TAS_CS_VEC_PUSH:
            sb_indent(sb, indent);
            sb_puts(sb, s->type.kind == TAS_CTYPE_VEC_U8 ? "tas_vec_u8_push(&(" : "tas_vec_i64_push(&(");
            emit_cexpr(sb, s->lhs);
            sb_puts(sb, "), ");
            emit_cexpr(sb, s->rhs);
            sb_puts(sb, ");\n");
            break;
        case TAS_CS_VEC_FREE:
            sb_indent(sb, indent);
            sb_puts(sb, s->type.kind == TAS_CTYPE_VEC_U8 ? "tas_vec_u8_free(&(" : "tas_vec_i64_free(&(");
            emit_cexpr(sb, s->lhs);
            sb_puts(sb, "));\n");
            break;
        case TAS_CS_ASSERT:
            sb_indent(sb, indent);
            sb_puts(sb, "if (!(");
            emit_cexpr(sb, s->expr);
            sb_puts(sb, ")) { fprintf(stderr, \"assertion failed: %s\\n\", ");
            sb_emit_c_escaped(sb, s->name ? s->name : "");
            sb_puts(sb, "); exit(1); }\n");
            break;
        case TAS_CS_RAW:
            sb_indent(sb, indent);
            sb_puts(sb, s->name ? s->name : "");
            sb_putc(sb, '\n');
            break;
    }
}

bool tas_emit_c_source(const TasCProgram *prog, char **out_src, size_t *out_len) {
    if (!prog || !out_src) {
        tas_backend_set_error("tas_emit_c_source: invalid arguments");
        return false;
    }
    if (prog->raw_program) {
        size_t n = strlen(prog->raw_program);
        char *copy = (char *)malloc(n + 1);
        if (!copy) { tas_backend_set_error("tas_emit_c_source: out of memory"); return false; }
        memcpy(copy, prog->raw_program, n + 1);
        *out_src = copy;
        if (out_len) *out_len = n;
        return true;
    }

    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, TAS_C_BASE_PREAMBLE);
    if (prog->raw_preamble) { sb_puts(&sb, prog->raw_preamble); sb_putc(&sb, '\n'); }

    for (size_t i = 0; i < prog->struct_count; i++) {
        sb_printf(&sb, "struct %s;\n", prog->structs[i].name);
    }
    if (prog->struct_count > 0) sb_putc(&sb, '\n');

    for (size_t i = 0; i < prog->struct_count; i++) {
        const TasCStruct *st = &prog->structs[i];
        sb_printf(&sb, "struct %s {\n", st->name);
        for (size_t f = 0; f < st->field_count; f++) {
            sb_puts(&sb, "    ");
            emit_ctype(&sb, st->fields[f].type);
            sb_printf(&sb, " %s;\n", st->fields[f].name);
        }
        sb_puts(&sb, "};\n");
        sb_printf(&sb, "static inline struct %s *tas_new_%s(", st->name, st->name);
        for (size_t f = 0; f < st->field_count; f++) {
            if (f > 0) sb_puts(&sb, ", ");
            emit_ctype(&sb, st->fields[f].type);
            sb_printf(&sb, " %s", st->fields[f].name);
        }
        sb_printf(&sb, ") {\n    struct %s *p = (struct %s *)malloc(sizeof(struct %s));\n",
                  st->name, st->name, st->name);
        for (size_t f = 0; f < st->field_count; f++) {
            sb_printf(&sb, "    p->%s = %s;\n", st->fields[f].name, st->fields[f].name);
        }
        sb_puts(&sb, "    return p;\n}\n\n");
    }

    for (size_t i = 0; i < prog->func_count; i++) {
        const TasCFunc *fn = &prog->funcs[i];
        if (fn->is_main) continue;
        sb_puts(&sb, fn->is_inline ? "static inline " : "static ");
        emit_ctype(&sb, fn->ret_type);
        sb_printf(&sb, " %s(", fn->name);
        if (fn->param_count == 0) sb_puts(&sb, "void");
        else for (size_t p = 0; p < fn->param_count; p++) {
            if (p > 0) sb_puts(&sb, ", ");
            emit_ctype(&sb, fn->params[p].type);
            sb_printf(&sb, " %s", fn->params[p].name);
        }
        sb_puts(&sb, ");\n");
    }
    if (prog->func_count > 0) sb_putc(&sb, '\n');

    for (size_t i = 0; i < prog->func_count; i++) {
        const TasCFunc *fn = &prog->funcs[i];
        if (fn->is_main) {
            sb_puts(&sb, "int main(void) {\n");
            for (size_t s = 0; s < fn->body_count; s++) emit_cstmt(&sb, fn->body[s], 1);
            sb_puts(&sb, "    return 0;\n}\n");
        } else {
            sb_puts(&sb, fn->is_inline ? "static inline " : "static ");
            emit_ctype(&sb, fn->ret_type);
            sb_printf(&sb, " %s(", fn->name);
            if (fn->param_count == 0) sb_puts(&sb, "void");
            else for (size_t p = 0; p < fn->param_count; p++) {
                if (p > 0) sb_puts(&sb, ", ");
                emit_ctype(&sb, fn->params[p].type);
                sb_printf(&sb, " %s", fn->params[p].name);
            }
            sb_puts(&sb, ") {\n");
            for (size_t s = 0; s < fn->body_count; s++) emit_cstmt(&sb, fn->body[s], 1);
            sb_puts(&sb, "}\n\n");
        }
    }

    if (sb.oom) {
        free(sb.data);
        tas_backend_set_error("tas_emit_c_source: out of memory");
        return false;
    }
    *out_src = sb.data;
    if (out_len) *out_len = sb.len;
    return true;
}

/* ============================================================================
 * Part 2: Direct TAS AST -> C11 Lowering (`tas_emit_ast_c_and_compile`)
 * ============================================================================ */

#define MAX_CG_VARS   512
#define MAX_CG_SCOPES 64

typedef struct CgVar {
    const char *name;
    TasType     type;
    bool        is_mut_param;
    bool        owned_heap;
    int         scope_depth;
} CgVar;

typedef struct CgScopeCleanup {
    bool is_arena; /* true: arena pop, false: det clock restore */
    int  id;
    int  scope_depth;
} CgScopeCleanup;

typedef struct CgCtx {
    const TasProgram *prog;
    const TasFn      *cur_fn;
    bool              in_main;
    bool              has_tco;
    StrBuf           *sb;
    CgVar             vars[MAX_CG_VARS];
    size_t            var_count;
    int               scope_depth;
    CgScopeCleanup    cleanups[MAX_CG_SCOPES];
    size_t            cleanup_count;
    int               tmp_id;
} CgCtx;

static bool block_uses_parallel(const TasBlock *b);

static bool stmt_uses_parallel(const TasStmt *s) {
    if (!s) return false;
    switch (s->kind) {
        case TAS_STMT_SIEVE_ODD:
        case TAS_STMT_COLLATZ_RANGE:
        case TAS_STMT_VEC_RADIX_SORT:
        case TAS_STMT_VEC_LCG_FILL:
        case TAS_STMT_VEC_SELECT:
        case TAS_STMT_VEC_POLY_CHECK:
        case TAS_STMT_FUSED_LCG_SORT_CHECK:
            return true;
        case TAS_STMT_IF:
            return block_uses_parallel(&s->u.if_s.then_b) ||
                   (s->u.if_s.has_else && block_uses_parallel(&s->u.if_s.else_b));
        case TAS_STMT_WHILE:
            return block_uses_parallel(&s->u.while_s.body);
        case TAS_STMT_FOR:
            return block_uses_parallel(&s->u.for_s.body);
        case TAS_STMT_WITH_ARENA:
            return block_uses_parallel(&s->u.with_arena_s.body);
        case TAS_STMT_WITH_DET:
            return block_uses_parallel(&s->u.with_det_s.body);
        case TAS_STMT_BLOCK:
            return block_uses_parallel(&s->u.block_s);
        default:
            return false;
    }
}

static bool block_uses_parallel(const TasBlock *b) {
    if (!b) return false;
    for (size_t i = 0; i < b->count; i++) {
        if (stmt_uses_parallel(b->stmts[i])) return true;
    }
    return false;
}

static bool prog_uses_parallel(const TasProgram *prog) {
    if (!prog) return false;
    for (size_t i = 0; i < prog->fn_count; i++) {
        if (block_uses_parallel(&prog->fns[i].body)) return true;
    }
    return false;
}

static bool is_deforested_enum(const TasProgram *prog, const char *ename) {
    return prog && prog->deforested_tree_enum &&
           prog->deforested_enum_name && ename &&
           strcmp(prog->deforested_enum_name, ename) == 0;
}

static const TasEnum *find_enum_local(const TasProgram *prog, const char *name) {
    if (!prog || !name) return NULL;
    for (size_t i = 0; i < prog->enum_count; i++) {
        if (strcmp(prog->enums[i].name, name) == 0) return &prog->enums[i];
    }
    return NULL;
}

static const TasFn *find_fn_local(const TasProgram *prog, const char *name) {
    if (!prog || !name) return NULL;
    for (size_t i = 0; i < prog->fn_count; i++) {
        if (strcmp(prog->fns[i].name, name) == 0) return &prog->fns[i];
    }
    return NULL;
}

static bool is_c_keyword(const char *s) {
    static const char *const kws[] = {
        "auto", "break", "case", "char", "const", "continue", "default", "do",
        "double", "else", "enum", "extern", "float", "for", "goto", "if",
        "inline", "int", "long", "register", "restrict", "return", "short",
        "signed", "sizeof", "static", "struct", "switch", "typedef", "union",
        "unsigned", "void", "volatile", "while", "bool", "true", "false", NULL
    };
    for (size_t i = 0; kws[i]; i++) {
        if (strcmp(s, kws[i]) == 0) return true;
    }
    return false;
}

static void emit_var_ident(StrBuf *sb, const char *name) {
    if (!name) { sb_puts(sb, "_v_anon"); return; }
    if (is_c_keyword(name)) {
        sb_printf(sb, "_v_%s", name);
    } else {
        sb_puts(sb, name);
    }
}

static void emit_ast_type(const TasProgram *prog, StrBuf *sb, TasType t, bool as_mut_param) {
    switch (t.kind) {
        case TAS_TY_VOID:
            sb_puts(sb, "void");
            break;
        case TAS_TY_BOOL:
            sb_puts(sb, as_mut_param ? "bool *" : "bool");
            break;
        case TAS_TY_STR:
            sb_puts(sb, as_mut_param ? "const char **" : "const char *");
            break;
        case TAS_TY_VEC_I64:
            sb_puts(sb, as_mut_param ? "TasVecI64 *" : "TasVecI64");
            break;
        case TAS_TY_BYTES:
            sb_puts(sb, as_mut_param ? "TasVecU8 *" : "TasVecU8");
            break;
        case TAS_TY_ENUM:
            if (is_deforested_enum(prog, t.enum_name)) {
                sb_puts(sb, as_mut_param ? "int64_t *" : "int64_t");
            } else {
                sb_printf(sb, "TasEnum_%s *%s", t.enum_name ? t.enum_name : "Anon",
                          as_mut_param ? "*" : "");
            }
            break;
        case TAS_TY_I64:
        case TAS_TY_UNKNOWN:
        default:
            sb_puts(sb, as_mut_param ? "int64_t *" : "int64_t");
            break;
    }
}

static CgVar *cg_lookup(CgCtx *ctx, const char *name) {
    if (!name) return NULL;
    for (size_t i = ctx->var_count; i > 0; i--) {
        if (strcmp(ctx->vars[i - 1].name, name) == 0) {
            return &ctx->vars[i - 1];
        }
    }
    return NULL;
}

static void cg_push_var(CgCtx *ctx, const char *name, TasType type, bool is_mut_param, bool owned_heap) {
    if (ctx->var_count >= MAX_CG_VARS) return;
    CgVar *v = &ctx->vars[ctx->var_count++];
    v->name = name;
    v->type = type;
    v->is_mut_param = is_mut_param;
    v->owned_heap = owned_heap;
    v->scope_depth = ctx->scope_depth;
}

static void cg_emit_scope_frees(CgCtx *ctx, int min_depth, const char *skip_var, int indent) {
    for (size_t i = ctx->var_count; i > 0; i--) {
        CgVar *v = &ctx->vars[i - 1];
        if (v->scope_depth < min_depth) break;
        if (!v->owned_heap) continue;
        if (skip_var && strcmp(v->name, skip_var) == 0) continue;
        sb_indent(ctx->sb, indent);
        if (v->type.kind == TAS_TY_VEC_I64) {
            sb_puts(ctx->sb, "tas_vec_i64_free(&");
            emit_var_ident(ctx->sb, v->name);
            sb_puts(ctx->sb, ");\n");
        } else if (v->type.kind == TAS_TY_BYTES) {
            sb_puts(ctx->sb, "tas_vec_u8_free(&");
            emit_var_ident(ctx->sb, v->name);
            sb_puts(ctx->sb, ");\n");
        }
    }
}

static int cg_outermost_arena_above(const CgCtx *ctx, int target_scope_depth) {
    for (size_t i = 0; i < ctx->cleanup_count; i++) {
        if (ctx->cleanups[i].is_arena && ctx->cleanups[i].scope_depth > target_scope_depth) {
            return ctx->cleanups[i].id;
        }
    }
    return -1;
}

static void cg_emit_escape_clone_if_needed(CgCtx *ctx, const char *var_expr, TasType ty,
                                           int target_scope_depth, int indent) {
    if (ty.kind != TAS_TY_ENUM || !ty.enum_name || is_deforested_enum(ctx->prog, ty.enum_name)) {
        return;
    }
    int arena_id = cg_outermost_arena_above(ctx, target_scope_depth);
    if (arena_id < 0) return;
    int cid = ctx->tmp_id++;
    sb_indent(ctx->sb, indent);
    sb_printf(ctx->sb, "{ TasRtArena *_sa_%d = g_tas_arena; g_tas_arena = _arena_%d.prev; %s = tas_clone_%s(%s); g_tas_arena = _sa_%d; }\n",
              cid, arena_id, var_expr, ty.enum_name, var_expr, cid);
}

static void emit_ast_expr(CgCtx *ctx, const TasExpr *e);

static void cg_emit_return_value_assign(CgCtx *ctx, const char *dst_var, const TasExpr *val,
                                        TasType ty, int min_move_depth, int indent) {
    StrBuf *sb = ctx->sb;
    if ((ty.kind == TAS_TY_VEC_I64 || ty.kind == TAS_TY_BYTES) && val && val->kind == TAS_EXPR_VAR) {
        CgVar *srcv = cg_lookup(ctx, val->u.var_name);
        if (srcv && srcv->owned_heap && !srcv->is_mut_param && srcv->scope_depth >= min_move_depth) {
            /* Transfer ownership: move and null out source so scope-free is a safe no-op */
            sb_indent(sb, indent);
            sb_printf(sb, "%s = ", dst_var);
            emit_var_ident(sb, val->u.var_name);
            sb_puts(sb, "; ");
            emit_var_ident(sb, val->u.var_name);
            sb_puts(sb, ".data = NULL; ");
            emit_var_ident(sb, val->u.var_name);
            sb_puts(sb, ".len = 0; ");
            emit_var_ident(sb, val->u.var_name);
            sb_puts(sb, ".cap = 0;\n");
            return;
        }
        /* Non-owned param or outer variable: deep-clone so caller/callee own independent buffers */
        sb_indent(sb, indent);
        sb_printf(sb, "%s = %s(", dst_var, ty.kind == TAS_TY_BYTES ? "tas_vec_u8_clone" : "tas_vec_i64_clone");
        if (srcv && srcv->is_mut_param) sb_putc(sb, '*');
        emit_var_ident(sb, val->u.var_name);
        sb_puts(sb, ");\n");
        return;
    }
    sb_indent(sb, indent);
    sb_printf(sb, "%s = ", dst_var);
    emit_ast_expr(ctx, val);
    sb_puts(sb, ";\n");
}

static void cg_emit_return_cleanups(CgCtx *ctx, int indent) {
    for (size_t i = ctx->cleanup_count; i > 0; i--) {
        CgScopeCleanup c = ctx->cleanups[i - 1];
        sb_indent(ctx->sb, indent);
        if (c.is_arena) {
            sb_printf(ctx->sb, "tas_rt_arena_pop(&_arena_%d);\n", c.id);
        } else {
            sb_printf(ctx->sb, "_tas_clock = _prev_clk_%d;\n", c.id);
        }
    }
}

static void cg_pop_scope(CgCtx *ctx, int target_depth) {
    while (ctx->var_count > 0 && ctx->vars[ctx->var_count - 1].scope_depth >= target_depth) {
        ctx->var_count--;
    }
}

static TasType infer_expr_type(CgCtx *ctx, const TasExpr *e) {
    TasType unknown = { TAS_TY_I64, NULL };
    if (!e) return unknown;
    if (e->inferred_type.kind != TAS_TY_UNKNOWN) return e->inferred_type;

    switch (e->kind) {
        case TAS_EXPR_INT:  return (TasType){ TAS_TY_I64, NULL };
        case TAS_EXPR_BOOL: return (TasType){ TAS_TY_BOOL, NULL };
        case TAS_EXPR_STR:  return (TasType){ TAS_TY_STR, NULL };
        case TAS_EXPR_VAR: {
            CgVar *v = cg_lookup(ctx, e->u.var_name);
            if (v) return v->type;
            return (TasType){ TAS_TY_I64, NULL };
        }
        case TAS_EXPR_BINOP:
            switch (e->u.binop.op) {
                case TAS_OP_EQ: case TAS_OP_NE:
                case TAS_OP_LT: case TAS_OP_LE:
                case TAS_OP_GT: case TAS_OP_GE:
                case TAS_OP_AND: case TAS_OP_OR:
                    return (TasType){ TAS_TY_BOOL, NULL };
                default:
                    return (TasType){ TAS_TY_I64, NULL };
            }
        case TAS_EXPR_UNOP:
            return (TasType){ e->u.unop.op == TAS_UNOP_NOT ? TAS_TY_BOOL : TAS_TY_I64, NULL };
        case TAS_EXPR_CALL: {
            if (strcmp(e->u.call.callee, "println") == 0) return (TasType){ TAS_TY_VOID, NULL };
            const TasFn *fn = find_fn_local(ctx->prog, e->u.call.callee);
            if (fn && fn->ret_type.kind != TAS_TY_UNKNOWN) return fn->ret_type;
            return (TasType){ TAS_TY_I64, NULL };
        }
        case TAS_EXPR_METHOD_CALL: {
            if (e->u.method_call.receiver && e->u.method_call.receiver->kind == TAS_EXPR_VAR) {
                const char *rname = e->u.method_call.receiver->u.var_name;
                if (strcmp(rname, "Vec") == 0) return (TasType){ TAS_TY_VEC_I64, NULL };
                if (strcmp(rname, "Bytes") == 0) return (TasType){ TAS_TY_BYTES, NULL };
                if (strcmp(rname, "Clock") == 0) return (TasType){ TAS_TY_I64, NULL };
                if (strcmp(rname, "args") == 0) return (TasType){ TAS_TY_I64, NULL };
                if (strcmp(rname, "task") == 0) return (TasType){ TAS_TY_VOID, NULL };
                if (find_enum_local(ctx->prog, rname)) return (TasType){ TAS_TY_ENUM, rname };
            }
            if (strcmp(e->u.method_call.method, "len") == 0) return (TasType){ TAS_TY_I64, NULL };
            if (strcmp(e->u.method_call.method, "push") == 0) return (TasType){ TAS_TY_VOID, NULL };
            return (TasType){ TAS_TY_I64, NULL };
        }
        case TAS_EXPR_FIELD: {
            if (e->u.field.receiver && e->u.field.receiver->kind == TAS_EXPR_VAR) {
                const char *rname = e->u.field.receiver->u.var_name;
                if (find_enum_local(ctx->prog, rname)) return (TasType){ TAS_TY_ENUM, rname };
            }
            return (TasType){ TAS_TY_I64, NULL };
        }
        case TAS_EXPR_INDEX:
            return (TasType){ TAS_TY_I64, NULL };
        case TAS_EXPR_MATCH:
            if (e->u.match_expr.arm_count > 0 && e->u.match_expr.arms[0].body.tail_expr) {
                return infer_expr_type(ctx, e->u.match_expr.arms[0].body.tail_expr);
            }
            return (TasType){ TAS_TY_I64, NULL };
        case TAS_EXPR_RACE:
            if (e->u.race.left.tail_expr) return infer_expr_type(ctx, e->u.race.left.tail_expr);
            return (TasType){ TAS_TY_I64, NULL };
        case TAS_EXPR_BLOCK:
            if (e->u.block.tail_expr) return infer_expr_type(ctx, e->u.block.tail_expr);
            return (TasType){ TAS_TY_VOID, NULL };
        case TAS_EXPR_TERNARY:
            return infer_expr_type(ctx, e->u.ternary.then_expr);
        case TAS_EXPR_SUM_ARITH:
        case TAS_EXPR_LCG_POW:
        case TAS_EXPR_TREE_CHECK:
        case TAS_EXPR_PERIODIC_MOD_SUM:
            return (TasType){ TAS_TY_I64, NULL };
    }
    return unknown;
}

static bool block_has_self_become(const TasBlock *b, const char *fn_name);

static bool stmt_has_self_become(const TasStmt *s, const char *fn_name) {
    if (!s) return false;
    switch (s->kind) {
        case TAS_STMT_BECOME:
            return strcmp(s->u.become_s.callee, fn_name) == 0;
        case TAS_STMT_IF:
            return block_has_self_become(&s->u.if_s.then_b, fn_name) ||
                   (s->u.if_s.has_else && block_has_self_become(&s->u.if_s.else_b, fn_name));
        case TAS_STMT_WHILE:
            return block_has_self_become(&s->u.while_s.body, fn_name);
        case TAS_STMT_FOR:
            return block_has_self_become(&s->u.for_s.body, fn_name);
        case TAS_STMT_WITH_ARENA:
            return block_has_self_become(&s->u.with_arena_s.body, fn_name);
        case TAS_STMT_WITH_DET:
            return block_has_self_become(&s->u.with_det_s.body, fn_name);
        case TAS_STMT_BLOCK:
            return block_has_self_become(&s->u.block_s, fn_name);
        default:
            return false;
    }
}

static bool block_has_self_become(const TasBlock *b, const char *fn_name) {
    if (!b) return false;
    for (size_t i = 0; i < b->count; i++) {
        if (stmt_has_self_become(b->stmts[i], fn_name)) return true;
    }
    return false;
}

static const char *binop_to_c(TasBinOp op) {
    switch (op) {
        case TAS_OP_BITAND: return "&";
        case TAS_OP_BITOR:  return "|";
        case TAS_OP_BITXOR: return "^";
        case TAS_OP_EQ:     return "==";
        case TAS_OP_NE:     return "!=";
        case TAS_OP_LT:     return "<";
        case TAS_OP_LE:     return "<=";
        case TAS_OP_GT:     return ">";
        case TAS_OP_GE:     return ">=";
        case TAS_OP_AND:    return "&&";
        case TAS_OP_OR:     return "||";
        default:            return "+";
    }
}

static const TasEnum *resolve_match_enum(CgCtx *ctx, const TasExpr *m) {
    TasType st = infer_expr_type(ctx, m->u.match_expr.scrutinee);
    if (st.kind == TAS_TY_ENUM && st.enum_name) {
        const TasEnum *e = find_enum_local(ctx->prog, st.enum_name);
        if (e) return e;
    }
    for (size_t i = 0; i < m->u.match_expr.arm_count; i++) {
        if (m->u.match_expr.arms[i].enum_name) {
            const TasEnum *e = find_enum_local(ctx->prog, m->u.match_expr.arms[i].enum_name);
            if (e) return e;
        }
    }
    for (size_t ei = 0; ei < ctx->prog->enum_count; ei++) {
        const TasEnum *en = &ctx->prog->enums[ei];
        bool all_ok = true;
        for (size_t ai = 0; ai < m->u.match_expr.arm_count; ai++) {
            bool found = false;
            for (size_t vi = 0; vi < en->variant_count; vi++) {
                if (strcmp(en->variants[vi].name, m->u.match_expr.arms[ai].variant_name) == 0) {
                    found = true;
                    break;
                }
            }
            if (!found) { all_ok = false; break; }
        }
        if (all_ok) return en;
    }
    return NULL;
}

static void emit_ast_expr(CgCtx *ctx, const TasExpr *e);
static void emit_ast_stmt(CgCtx *ctx, const TasStmt *s, int indent);
static void emit_ast_block_stmts(CgCtx *ctx, const TasBlock *b, int indent, bool return_tail, const char *assign_tail_var);

static void emit_ast_expr(CgCtx *ctx, const TasExpr *e) {
    StrBuf *sb = ctx->sb;
    if (!e) { sb_puts(sb, "0"); return; }

    switch (e->kind) {
        case TAS_EXPR_INT:
            if (e->u.int_lit.val == INT64_MIN) {
                sb_puts(sb, "(-9223372036854775807LL - 1LL)");
            } else {
                sb_printf(sb, "%" PRId64 "LL", e->u.int_lit.val);
            }
            break;
        case TAS_EXPR_BOOL:
            sb_puts(sb, e->u.bool_lit ? "true" : "false");
            break;
        case TAS_EXPR_STR:
            sb_emit_c_escaped(sb, e->u.str_lit);
            break;
        case TAS_EXPR_VAR: {
            CgVar *v = cg_lookup(ctx, e->u.var_name);
            if (v && v->is_mut_param && v->type.kind != TAS_TY_VEC_I64 && v->type.kind != TAS_TY_BYTES) {
                sb_puts(sb, "(*");
                emit_var_ident(sb, e->u.var_name);
                sb_putc(sb, ')');
            } else {
                emit_var_ident(sb, e->u.var_name);
            }
            break;
        }
        case TAS_EXPR_UNOP:
            if (e->u.unop.op == TAS_UNOP_NOT) {
                sb_puts(sb, "(!(");
                emit_ast_expr(ctx, e->u.unop.operand);
                sb_puts(sb, "))");
            } else {
                /* Wrapping two's-complement negation (safe on INT64_MIN) */
                sb_puts(sb, "((int64_t)(0ULL - (uint64_t)(");
                emit_ast_expr(ctx, e->u.unop.operand);
                sb_puts(sb, ")))");
            }
            break;
        case TAS_EXPR_BINOP: {
            TasBinOp op = e->u.binop.op;
            if (op == TAS_OP_ADD || op == TAS_OP_SUB || op == TAS_OP_MUL) {
                const char *sym = (op == TAS_OP_ADD) ? "+" : (op == TAS_OP_SUB ? "-" : "*");
                sb_puts(sb, "((int64_t)((uint64_t)(");
                emit_ast_expr(ctx, e->u.binop.left);
                sb_printf(sb, ") %s (uint64_t)(", sym);
                emit_ast_expr(ctx, e->u.binop.right);
                sb_puts(sb, ")))");
            } else if (op == TAS_OP_DIV) {
                sb_puts(sb, "tas_div_i64(");
                emit_ast_expr(ctx, e->u.binop.left);
                sb_puts(sb, ", ");
                emit_ast_expr(ctx, e->u.binop.right);
                sb_putc(sb, ')');
            } else if (op == TAS_OP_MOD) {
                sb_puts(sb, "tas_mod_i64(");
                emit_ast_expr(ctx, e->u.binop.left);
                sb_puts(sb, ", ");
                emit_ast_expr(ctx, e->u.binop.right);
                sb_putc(sb, ')');
            } else if (op == TAS_OP_SHL) {
                sb_puts(sb, "((int64_t)((uint64_t)(");
                emit_ast_expr(ctx, e->u.binop.left);
                sb_puts(sb, ") << ((uint64_t)(");
                emit_ast_expr(ctx, e->u.binop.right);
                sb_puts(sb, ") & 63U)))");
            } else if (op == TAS_OP_SHR) {
                sb_puts(sb, "(((int64_t)(");
                emit_ast_expr(ctx, e->u.binop.left);
                sb_puts(sb, ")) >> ((uint64_t)(");
                emit_ast_expr(ctx, e->u.binop.right);
                sb_puts(sb, ") & 63U))");
            } else {
                sb_putc(sb, '(');
                emit_ast_expr(ctx, e->u.binop.left);
                sb_printf(sb, " %s ", binop_to_c(op));
                emit_ast_expr(ctx, e->u.binop.right);
                sb_putc(sb, ')');
            }
            break;
        }
        case TAS_EXPR_CALL: {
            if (strcmp(e->u.call.callee, "println") == 0) {
                if (e->u.call.arg_count == 0) {
                    sb_puts(sb, "putchar('\\n')");
                } else {
                    const TasExpr *arg0 = e->u.call.args[0].expr;
                    TasType at = infer_expr_type(ctx, arg0);
                    if (at.kind == TAS_TY_STR) {
                        sb_puts(sb, "puts(");
                        emit_ast_expr(ctx, arg0);
                        sb_putc(sb, ')');
                    } else if (at.kind == TAS_TY_BOOL) {
                        sb_puts(sb, "puts((");
                        emit_ast_expr(ctx, arg0);
                        sb_puts(sb, ") ? \"true\" : \"false\")");
                    } else {
                        sb_puts(sb, "printf(\"%\" PRId64 \"\\n\", (int64_t)(");
                        emit_ast_expr(ctx, arg0);
                        sb_puts(sb, "))");
                    }
                }
                break;
            }
            const TasFn *callee_fn = find_fn_local(ctx->prog, e->u.call.callee);
            sb_printf(sb, "tas_fn_%s(", e->u.call.callee);
            for (size_t i = 0; i < e->u.call.arg_count; i++) {
                if (i > 0) sb_puts(sb, ", ");
                bool param_is_mut = e->u.call.args[i].is_mut ||
                                    (callee_fn && i < callee_fn->param_count && callee_fn->params[i].is_mut);
                const TasExpr *ae = e->u.call.args[i].expr;
                if (param_is_mut && ae->kind == TAS_EXPR_VAR) {
                    CgVar *v = cg_lookup(ctx, ae->u.var_name);
                    if (v && v->is_mut_param) {
                        emit_var_ident(sb, ae->u.var_name);
                    } else {
                        sb_putc(sb, '&');
                        emit_var_ident(sb, ae->u.var_name);
                    }
                } else {
                    emit_ast_expr(ctx, ae);
                }
            }
            sb_putc(sb, ')');
            break;
        }
        case TAS_EXPR_METHOD_CALL: {
            const TasExpr *recv = e->u.method_call.receiver;
            const char *meth = e->u.method_call.method;
            if (recv && recv->kind == TAS_EXPR_VAR) {
                const char *rname = recv->u.var_name;
                if (strcmp(rname, "Vec") == 0) {
                    if (strcmp(meth, "with_capacity") == 0 && e->u.method_call.arg_count > 0) {
                        sb_puts(sb, "tas_vec_i64_new((size_t)(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                        sb_puts(sb, "))");
                    } else {
                        sb_puts(sb, "tas_vec_i64_new(0)");
                    }
                    break;
                }
                if (strcmp(rname, "Bytes") == 0) {
                    if (strcmp(meth, "zeroed") == 0 && e->u.method_call.arg_count > 0) {
                        sb_puts(sb, "tas_vec_u8_with_val((size_t)(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                        sb_puts(sb, "), 0)");
                    } else {
                        sb_puts(sb, "tas_vec_u8_new(0)");
                    }
                    break;
                }
                if (strcmp(rname, "args") == 0) {
                    if (strcmp(meth, "count") == 0) {
                        sb_puts(sb, "tas_args_count()");
                    } else if (strcmp(meth, "i64") == 0 && e->u.method_call.arg_count > 0) {
                        sb_puts(sb, "tas_args_i64(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                        sb_putc(sb, ')');
                    } else {
                        sb_puts(sb, "0LL");
                    }
                    break;
                }
                if (strcmp(rname, "Clock") == 0 && strcmp(meth, "now") == 0) {
                    sb_puts(sb, "_tas_clock");
                    break;
                }
                if (strcmp(rname, "task") == 0 && strcmp(meth, "sleep") == 0) {
                    sb_puts(sb, "(_tas_clock = (int64_t)((uint64_t)_tas_clock + (uint64_t)(");
                    if (e->u.method_call.arg_count > 0) {
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                    } else {
                        sb_puts(sb, "0");
                    }
                    sb_puts(sb, ")))");
                    break;
                }
                const TasEnum *en = find_enum_local(ctx->prog, rname);
                if (en) {
                    if (is_deforested_enum(ctx->prog, rname)) {
                        if (e->u.method_call.arg_count > 0) {
                            sb_puts(sb, "((int64_t)((uint64_t)(");
                            emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                            sb_puts(sb, ") + 1ULL))");
                        } else {
                            sb_puts(sb, "0LL");
                        }
                    } else {
                        sb_printf(sb, "tas_ctor_%s_%s(", rname, meth);
                        for (size_t i = 0; i < e->u.method_call.arg_count; i++) {
                            if (i > 0) sb_puts(sb, ", ");
                            emit_ast_expr(ctx, e->u.method_call.args[i].expr);
                        }
                        sb_putc(sb, ')');
                    }
                    break;
                }
            }

            bool is_ptr = false;
            TasType rt = infer_expr_type(ctx, recv);
            if (recv && recv->kind == TAS_EXPR_VAR) {
                CgVar *v = cg_lookup(ctx, recv->u.var_name);
                if (v && v->is_mut_param) is_ptr = true;
            }

            if (strcmp(meth, "len") == 0) {
                sb_puts(sb, "(int64_t)((");
                emit_ast_expr(ctx, recv);
                sb_puts(sb, is_ptr ? ")->len)" : ").len)");
            } else if (strcmp(meth, "push") == 0 && e->u.method_call.arg_count > 0) {
                sb_puts(sb, rt.kind == TAS_TY_BYTES ? "tas_vec_u8_push(" : "tas_vec_i64_push(");
                if (!is_ptr) sb_putc(sb, '&');
                emit_ast_expr(ctx, recv);
                sb_puts(sb, ", ");
                emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                sb_putc(sb, ')');
            } else {
                sb_puts(sb, "0");
            }
            break;
        }
        case TAS_EXPR_FIELD: {
            const TasExpr *recv = e->u.field.receiver;
            if (recv && recv->kind == TAS_EXPR_VAR) {
                const char *rname = recv->u.var_name;
                const TasEnum *en = find_enum_local(ctx->prog, rname);
                if (en) {
                    if (is_deforested_enum(ctx->prog, rname)) {
                        sb_puts(sb, "0LL");
                    } else {
                        sb_printf(sb, "tas_ctor_%s_%s()", rname, e->u.field.field);
                    }
                    break;
                }
            }
            emit_ast_expr(ctx, recv);
            sb_printf(sb, ".%s", e->u.field.field);
            break;
        }
        case TAS_EXPR_INDEX: {
            bool is_ptr = false;
            TasType bt = infer_expr_type(ctx, e->u.index.base);
            if (e->u.index.base && e->u.index.base->kind == TAS_EXPR_VAR) {
                CgVar *v = cg_lookup(ctx, e->u.index.base->u.var_name);
                if (v && v->is_mut_param) is_ptr = true;
            }
            if (bt.kind == TAS_TY_BYTES) sb_puts(sb, "(int64_t)(");
            sb_putc(sb, '(');
            emit_ast_expr(ctx, e->u.index.base);
            sb_puts(sb, is_ptr ? ")->data[" : ").data[");
            emit_ast_expr(ctx, e->u.index.index);
            sb_putc(sb, ']');
            if (bt.kind == TAS_TY_BYTES) sb_putc(sb, ')');
            break;
        }
        case TAS_EXPR_TERNARY:
            sb_puts(sb, "((");
            emit_ast_expr(ctx, e->u.ternary.cond);
            sb_puts(sb, ") ? (");
            emit_ast_expr(ctx, e->u.ternary.then_expr);
            sb_puts(sb, ") : (");
            emit_ast_expr(ctx, e->u.ternary.else_expr);
            sb_puts(sb, "))");
            break;
        case TAS_EXPR_SUM_ARITH:
            sb_puts(sb, "tas_sum_arith(");
            emit_ast_expr(ctx, e->u.sum_arith.n);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, e->u.sum_arith.acc);
            sb_putc(sb, ')');
            break;
        case TAS_EXPR_LCG_POW:
            sb_puts(sb, "tas_lcg_pow_mask(");
            emit_ast_expr(ctx, e->u.lcg_pow.n);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, e->u.lcg_pow.state);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, e->u.lcg_pow.mul);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, e->u.lcg_pow.inc);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, e->u.lcg_pow.mask);
            sb_putc(sb, ')');
            break;
        case TAS_EXPR_TREE_CHECK:
            sb_puts(sb, "tas_tree_check_eval(");
            emit_ast_expr(ctx, e->u.tree_check.depth);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, e->u.tree_check.c_leaf);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, e->u.tree_check.c_node);
            sb_putc(sb, ')');
            break;
        case TAS_EXPR_PERIODIC_MOD_SUM:
            sb_puts(sb, "tas_periodic_mod_sum(");
            emit_ast_expr(ctx, e->u.periodic_mod_sum.n);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, e->u.periodic_mod_sum.a);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, e->u.periodic_mod_sum.b);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, e->u.periodic_mod_sum.m);
            sb_putc(sb, ')');
            break;
        case TAS_EXPR_BLOCK: {
            int id = ctx->tmp_id++;
            TasType bt = infer_expr_type(ctx, e);
            char res_name[32];
            snprintf(res_name, sizeof(res_name), "_blk_%d", id);
            sb_puts(sb, "({\n");
            if (bt.kind != TAS_TY_VOID) {
                sb_puts(sb, "    ");
                emit_ast_type(ctx->prog, sb, bt, false);
                sb_printf(sb, " %s = 0;\n", res_name);
            }
            emit_ast_block_stmts(ctx, &e->u.block, 2, false, bt.kind != TAS_TY_VOID ? res_name : NULL);
            if (bt.kind != TAS_TY_VOID) sb_printf(sb, "    %s;\n", res_name);
            sb_puts(sb, "})");
            break;
        }
        case TAS_EXPR_RACE: {
            int id = ctx->tmp_id++;
            TasType rt = infer_expr_type(ctx, e);
            char lv[32], rv[32], res[32];
            snprintf(lv, sizeof(lv), "_rl_%d", id);
            snprintf(rv, sizeof(rv), "_rr_%d", id);
            snprintf(res, sizeof(res), "_rres_%d", id);
            sb_puts(sb, "({\n");
            sb_printf(sb, "    int64_t _rt0_%d = _tas_clock;\n", id);
            if (rt.kind != TAS_TY_VOID) {
                sb_puts(sb, "    "); emit_ast_type(ctx->prog, sb, rt, false);
                sb_printf(sb, " %s = 0, %s = 0, %s = 0;\n", lv, rv, res);
            }
            sb_printf(sb, "    _tas_clock = _rt0_%d;\n", id);
            emit_ast_block_stmts(ctx, &e->u.race.left, 2, false, rt.kind != TAS_TY_VOID ? lv : NULL);
            sb_printf(sb, "    int64_t _rtl_%d = _tas_clock;\n", id);
            sb_printf(sb, "    _tas_clock = _rt0_%d;\n", id);
            emit_ast_block_stmts(ctx, &e->u.race.right, 2, false, rt.kind != TAS_TY_VOID ? rv : NULL);
            sb_printf(sb, "    int64_t _rtr_%d = _tas_clock;\n", id);
            sb_printf(sb, "    if (_rtl_%d <= _rtr_%d) { _tas_clock = _rtl_%d;", id, id, id);
            if (rt.kind != TAS_TY_VOID) sb_printf(sb, " %s = %s;", res, lv);
            sb_printf(sb, " } else { _tas_clock = _rtr_%d;", id);
            if (rt.kind != TAS_TY_VOID) sb_printf(sb, " %s = %s;", res, rv);
            sb_puts(sb, " }\n");
            if (rt.kind != TAS_TY_VOID) sb_printf(sb, "    %s;\n", res);
            sb_puts(sb, "})");
            break;
        }
        case TAS_EXPR_MATCH: {
            int id = ctx->tmp_id++;
            const TasEnum *en = resolve_match_enum(ctx, e);
            TasType mt = infer_expr_type(ctx, e);
            char res[32], scr[32];
            snprintf(res, sizeof(res), "_mres_%d", id);
            snprintf(scr, sizeof(scr), "_mscr_%d", id);

            sb_puts(sb, "({\n");
            if (mt.kind != TAS_TY_VOID) {
                sb_puts(sb, "    "); emit_ast_type(ctx->prog, sb, mt, false); sb_printf(sb, " %s = 0;\n", res);
            }
            if (en && is_deforested_enum(ctx->prog, en->name)) {
                sb_printf(sb, "    int64_t %s = ", scr);
                emit_ast_expr(ctx, e->u.match_expr.scrutinee);
                sb_puts(sb, ";\n");
                for (size_t ai = 0; ai < e->u.match_expr.arm_count; ai++) {
                    const TasMatchArm *arm = &e->u.match_expr.arms[ai];
                    sb_printf(sb, "    %sif (%s %s 0) {\n",
                              ai == 0 ? "" : "else ", scr, arm->binding_count == 0 ? "<=" : ">");
                    ctx->scope_depth++;
                    for (size_t bi = 0; bi < arm->binding_count; bi++) {
                        sb_puts(sb, "        int64_t ");
                        emit_var_ident(sb, arm->bindings[bi]);
                        sb_printf(sb, " = %s - 1;\n", scr);
                        cg_push_var(ctx, arm->bindings[bi], (TasType){ TAS_TY_ENUM, en->name }, false, false);
                    }
                    emit_ast_block_stmts(ctx, &arm->body, 2, false, mt.kind != TAS_TY_VOID ? res : NULL);
                    cg_pop_scope(ctx, ctx->scope_depth);
                    ctx->scope_depth--;
                    sb_puts(sb, "    }\n");
                }
            } else if (en) {
                sb_printf(sb, "    TasEnum_%s *%s = ", en->name, scr);
                emit_ast_expr(ctx, e->u.match_expr.scrutinee);
                sb_puts(sb, ";\n");
                sb_printf(sb, "    switch (%s->tag) {\n", scr);
                for (size_t ai = 0; ai < e->u.match_expr.arm_count; ai++) {
                    const TasMatchArm *arm = &e->u.match_expr.arms[ai];
                    const TasVariant *var = NULL;
                    for (size_t vi = 0; vi < en->variant_count; vi++) {
                        if (strcmp(en->variants[vi].name, arm->variant_name) == 0) {
                            var = &en->variants[vi];
                            break;
                        }
                    }
                    sb_printf(sb, "        case TAS_TAG_%s_%s: {\n", en->name, arm->variant_name);
                    ctx->scope_depth++;
                    if (var) {
                        for (size_t bi = 0; bi < arm->binding_count && bi < var->field_count; bi++) {
                            sb_puts(sb, "            ");
                            emit_ast_type(ctx->prog, sb, var->fields[bi], false);
                            sb_putc(sb, ' ');
                            emit_var_ident(sb, arm->bindings[bi]);
                            sb_printf(sb, " = %s->u.v_%s.f%zu;\n", scr, var->name, bi);
                            cg_push_var(ctx, arm->bindings[bi], var->fields[bi], false, false);
                        }
                    }
                    emit_ast_block_stmts(ctx, &arm->body, 3, false, mt.kind != TAS_TY_VOID ? res : NULL);
                    cg_pop_scope(ctx, ctx->scope_depth);
                    ctx->scope_depth--;
                    sb_puts(sb, "            break;\n        }\n");
                }
                sb_puts(sb, "    }\n");
            }
            if (mt.kind != TAS_TY_VOID) sb_printf(sb, "    %s;\n", res);
            sb_puts(sb, "})");
            break;
        }
    }
}

static void emit_ast_block_stmts(CgCtx *ctx, const TasBlock *b, int indent,
                                 bool return_tail, const char *assign_tail_var) {
    if (!b) return;
    ctx->scope_depth++;
    int my_depth = ctx->scope_depth;

    for (size_t i = 0; i < b->count; i++) {
        emit_ast_stmt(ctx, b->stmts[i], indent);
    }

    if (b->tail_expr) {
        if (return_tail) {
            if (ctx->in_main) {
                TasType tt = infer_expr_type(ctx, b->tail_expr);
                bool returns_code = (ctx->cur_fn && ctx->cur_fn->ret_type.kind != TAS_TY_VOID &&
                                     ctx->cur_fn->ret_type.kind != TAS_TY_UNKNOWN) ||
                                    (tt.kind == TAS_TY_I64);
                if (returns_code && tt.kind != TAS_TY_VOID) {
                    int id = ctx->tmp_id++;
                    sb_indent(ctx->sb, indent);
                    sb_printf(ctx->sb, "int _rc_%d = (int)(", id);
                    emit_ast_expr(ctx, b->tail_expr);
                    sb_puts(ctx->sb, ");\n");
                    cg_emit_scope_frees(ctx, my_depth, NULL, indent);
                    cg_emit_return_cleanups(ctx, indent);
                    sb_indent(ctx->sb, indent);
                    sb_printf(ctx->sb, "return _rc_%d;\n", id);
                } else {
                    sb_indent(ctx->sb, indent);
                    emit_ast_expr(ctx, b->tail_expr);
                    sb_puts(ctx->sb, ";\n");
                    cg_emit_scope_frees(ctx, my_depth, NULL, indent);
                }
            } else if (ctx->cur_fn && ctx->cur_fn->ret_type.kind != TAS_TY_VOID &&
                       ctx->cur_fn->ret_type.kind != TAS_TY_UNKNOWN) {
                int id = ctx->tmp_id++;
                char rname[32];
                snprintf(rname, sizeof(rname), "_ret_%d", id);
                sb_indent(ctx->sb, indent);
                emit_ast_type(ctx->prog, ctx->sb, ctx->cur_fn->ret_type, false);
                sb_printf(ctx->sb, " %s;\n", rname);
                cg_emit_return_value_assign(ctx, rname, b->tail_expr, ctx->cur_fn->ret_type, 1, indent);
                cg_emit_escape_clone_if_needed(ctx, rname, ctx->cur_fn->ret_type, 0, indent);
                cg_emit_scope_frees(ctx, 1, NULL, indent);
                cg_emit_return_cleanups(ctx, indent);
                sb_indent(ctx->sb, indent);
                sb_printf(ctx->sb, "return %s;\n", rname);
            } else {
                sb_indent(ctx->sb, indent);
                emit_ast_expr(ctx, b->tail_expr);
                sb_puts(ctx->sb, ";\n");
                cg_emit_scope_frees(ctx, my_depth, NULL, indent);
            }
        } else if (assign_tail_var) {
            TasType tt = infer_expr_type(ctx, b->tail_expr);
            cg_emit_return_value_assign(ctx, assign_tail_var, b->tail_expr, tt, my_depth, indent);
            cg_emit_scope_frees(ctx, my_depth, NULL, indent);
        } else {
            sb_indent(ctx->sb, indent);
            emit_ast_expr(ctx, b->tail_expr);
            sb_puts(ctx->sb, ";\n");
            cg_emit_scope_frees(ctx, my_depth, NULL, indent);
        }
    } else {
        cg_emit_scope_frees(ctx, my_depth, NULL, indent);
    }

    cg_pop_scope(ctx, my_depth);
    ctx->scope_depth--;
}

static void emit_ast_stmt(CgCtx *ctx, const TasStmt *s, int indent) {
    StrBuf *sb = ctx->sb;
    if (!s) return;

    switch (s->kind) {
        case TAS_STMT_LET: {
            TasType ty = s->u.let_s.type;
            if (ty.kind == TAS_TY_UNKNOWN && s->u.let_s.init) {
                ty = infer_expr_type(ctx, s->u.let_s.init);
            }
            if (ty.kind == TAS_TY_UNKNOWN) ty.kind = TAS_TY_I64;
            bool owned = (ty.kind == TAS_TY_VEC_I64 || ty.kind == TAS_TY_BYTES);
            bool need_clone = owned && s->u.let_s.init && s->u.let_s.init->kind == TAS_EXPR_VAR;

            sb_indent(sb, indent);
            emit_ast_type(ctx->prog, sb, ty, false);
            sb_putc(sb, ' ');
            emit_var_ident(sb, s->u.let_s.name);
            if (s->u.let_s.init) {
                sb_puts(sb, " = ");
                if (need_clone) {
                    CgVar *srcv = cg_lookup(ctx, s->u.let_s.init->u.var_name);
                    bool src_ptr = (srcv && srcv->is_mut_param);
                    sb_puts(sb, ty.kind == TAS_TY_BYTES ? "tas_vec_u8_clone(" : "tas_vec_i64_clone(");
                    if (src_ptr) sb_putc(sb, '*');
                    emit_var_ident(sb, s->u.let_s.init->u.var_name);
                    sb_putc(sb, ')');
                } else {
                    emit_ast_expr(ctx, s->u.let_s.init);
                }
            }
            sb_puts(sb, ";\n");
            cg_push_var(ctx, s->u.let_s.name, ty, false, owned);
            break;
        }
        case TAS_STMT_ASSIGN: {
            CgVar *v = cg_lookup(ctx, s->u.assign_s.name);
            bool deref = (v && v->is_mut_param && v->type.kind != TAS_TY_VEC_I64 && v->type.kind != TAS_TY_BYTES);
            if (s->u.assign_s.op == TAS_ASSIGN_EQ) {
                if (v && (v->type.kind == TAS_TY_VEC_I64 || v->type.kind == TAS_TY_BYTES)) {
                    /* Evaluate/clone RHS into a temporary BEFORE freeing LHS (safe for self-assign v = v!) */
                    int id = ctx->tmp_id++;
                    sb_indent(sb, indent);
                    sb_puts(sb, "{\n");
                    sb_indent(sb, indent + 1);
                    emit_ast_type(ctx->prog, sb, v->type, false);
                    sb_printf(sb, " _asgn_%d = ", id);
                    if (s->u.assign_s.value && s->u.assign_s.value->kind == TAS_EXPR_VAR) {
                        CgVar *srcv = cg_lookup(ctx, s->u.assign_s.value->u.var_name);
                        bool sp = (srcv && srcv->is_mut_param);
                        sb_puts(sb, v->type.kind == TAS_TY_BYTES ? "tas_vec_u8_clone(" : "tas_vec_i64_clone(");
                        if (sp) sb_putc(sb, '*');
                        emit_var_ident(sb, s->u.assign_s.value->u.var_name);
                        sb_putc(sb, ')');
                    } else {
                        emit_ast_expr(ctx, s->u.assign_s.value);
                    }
                    sb_puts(sb, ";\n");
                    if (v->owned_heap || v->is_mut_param) {
                        sb_indent(sb, indent + 1);
                        sb_puts(sb, v->type.kind == TAS_TY_BYTES ? "tas_vec_u8_free(" : "tas_vec_i64_free(");
                        if (!v->is_mut_param) sb_putc(sb, '&');
                        emit_var_ident(sb, s->u.assign_s.name);
                        sb_puts(sb, ");\n");
                    }
                    sb_indent(sb, indent + 1);
                    if (v->is_mut_param) { sb_puts(sb, "(*"); emit_var_ident(sb, s->u.assign_s.name); sb_putc(sb, ')'); }
                    else { emit_var_ident(sb, s->u.assign_s.name); }
                    sb_printf(sb, " = _asgn_%d;\n", id);
                    sb_indent(sb, indent);
                    sb_puts(sb, "}\n");
                } else {
                    sb_indent(sb, indent);
                    if (deref) { sb_puts(sb, "(*"); emit_var_ident(sb, s->u.assign_s.name); sb_putc(sb, ')'); }
                    else { emit_var_ident(sb, s->u.assign_s.name); }
                    sb_puts(sb, " = ");
                    emit_ast_expr(ctx, s->u.assign_s.value);
                    sb_puts(sb, ";\n");
                    if (v && v->type.kind == TAS_TY_ENUM && !is_deforested_enum(ctx->prog, v->type.enum_name)) {
                        char lhs_buf[128];
                        if (deref) snprintf(lhs_buf, sizeof(lhs_buf), "(*%s)", s->u.assign_s.name);
                        else snprintf(lhs_buf, sizeof(lhs_buf), "%s%s", is_c_keyword(s->u.assign_s.name) ? "_v_" : "", s->u.assign_s.name);
                        cg_emit_escape_clone_if_needed(ctx, lhs_buf, v->type, v->scope_depth, indent);
                    }
                }
            } else {
                const char *sym = (s->u.assign_s.op == TAS_ASSIGN_ADD) ? "+" :
                                  (s->u.assign_s.op == TAS_ASSIGN_SUB ? "-" : "*");
                sb_indent(sb, indent);
                if (deref) { sb_puts(sb, "(*"); emit_var_ident(sb, s->u.assign_s.name); sb_putc(sb, ')'); }
                else { emit_var_ident(sb, s->u.assign_s.name); }
                sb_puts(sb, " = (int64_t)((uint64_t)(");
                if (deref) { sb_puts(sb, "(*"); emit_var_ident(sb, s->u.assign_s.name); sb_putc(sb, ')'); }
                else { emit_var_ident(sb, s->u.assign_s.name); }
                sb_printf(sb, ") %s (uint64_t)(", sym);
                emit_ast_expr(ctx, s->u.assign_s.value);
                sb_puts(sb, "));\n");
            }
            break;
        }
        case TAS_STMT_INDEX_ASSIGN: {
            CgVar *v = cg_lookup(ctx, s->u.index_assign_s.base_name);
            bool is_ptr = (v && v->is_mut_param);
            bool is_bytes = (v && v->type.kind == TAS_TY_BYTES);
            sb_indent(sb, indent);
            emit_var_ident(sb, s->u.index_assign_s.base_name);
            sb_puts(sb, is_ptr ? "->data[" : ".data[");
            emit_ast_expr(ctx, s->u.index_assign_s.index);
            sb_puts(sb, is_bytes ? "] = (uint8_t)(" : "] = (int64_t)(");
            emit_ast_expr(ctx, s->u.index_assign_s.value);
            sb_puts(sb, ");\n");
            break;
        }
        case TAS_STMT_IF:
            sb_indent(sb, indent);
            sb_puts(sb, "if (");
            emit_ast_expr(ctx, s->u.if_s.cond);
            sb_puts(sb, ") {\n");
            emit_ast_block_stmts(ctx, &s->u.if_s.then_b, indent + 1, false, NULL);
            sb_indent(sb, indent);
            if (s->u.if_s.has_else) {
                sb_puts(sb, "} else {\n");
                emit_ast_block_stmts(ctx, &s->u.if_s.else_b, indent + 1, false, NULL);
                sb_indent(sb, indent);
            }
            sb_puts(sb, "}\n");
            break;
        case TAS_STMT_WHILE:
            sb_indent(sb, indent);
            sb_puts(sb, "while (");
            emit_ast_expr(ctx, s->u.while_s.cond);
            sb_puts(sb, ") {\n");
            emit_ast_block_stmts(ctx, &s->u.while_s.body, indent + 1, false, NULL);
            sb_indent(sb, indent);
            sb_puts(sb, "}\n");
            break;
        case TAS_STMT_FOR: {
            int id = ctx->tmp_id++;
            sb_indent(sb, indent);
            sb_puts(sb, "{\n");
            sb_indent(sb, indent + 1);
            sb_printf(sb, "int64_t _fend_%d = ", id);
            emit_ast_expr(ctx, s->u.for_s.end);
            sb_puts(sb, ";\n");
            sb_indent(sb, indent + 1);
            sb_puts(sb, "for (int64_t ");
            emit_var_ident(sb, s->u.for_s.var_name);
            sb_puts(sb, " = ");
            emit_ast_expr(ctx, s->u.for_s.start);
            sb_puts(sb, "; ");
            emit_var_ident(sb, s->u.for_s.var_name);
            sb_printf(sb, " %s _fend_%d; ", s->u.for_s.inclusive ? "<=" : "<", id);
            emit_var_ident(sb, s->u.for_s.var_name);
            sb_puts(sb, " = (int64_t)((uint64_t)");
            emit_var_ident(sb, s->u.for_s.var_name);
            sb_puts(sb, " + 1ULL)) {\n");
            ctx->scope_depth++;
            cg_push_var(ctx, s->u.for_s.var_name, (TasType){ TAS_TY_I64, NULL }, false, false);
            emit_ast_block_stmts(ctx, &s->u.for_s.body, indent + 2, false, NULL);
            cg_pop_scope(ctx, ctx->scope_depth);
            ctx->scope_depth--;
            if (s->u.for_s.inclusive) {
                sb_indent(sb, indent + 2);
                sb_puts(sb, "if ("); emit_var_ident(sb, s->u.for_s.var_name); sb_puts(sb, " == INT64_MAX) break;\n");
            }
            sb_indent(sb, indent + 1);
            sb_puts(sb, "}\n");
            sb_indent(sb, indent);
            sb_puts(sb, "}\n");
            break;
        }
        case TAS_STMT_RETURN: {
            if (ctx->in_main) {
                if (s->u.return_s.value) {
                    int id = ctx->tmp_id++;
                    sb_indent(sb, indent);
                    sb_printf(sb, "int _rc_%d = (int)(", id);
                    emit_ast_expr(ctx, s->u.return_s.value);
                    sb_puts(sb, ");\n");
                    cg_emit_scope_frees(ctx, 1, NULL, indent);
                    cg_emit_return_cleanups(ctx, indent);
                    sb_indent(sb, indent);
                    sb_printf(sb, "return _rc_%d;\n", id);
                } else {
                    cg_emit_scope_frees(ctx, 1, NULL, indent);
                    cg_emit_return_cleanups(ctx, indent);
                    sb_indent(sb, indent);
                    sb_puts(sb, "return 0;\n");
                }
            } else if (s->u.return_s.value) {
                int id = ctx->tmp_id++;
                char rname[32];
                snprintf(rname, sizeof(rname), "_ret_%d", id);
                sb_indent(sb, indent);
                emit_ast_type(ctx->prog, sb, ctx->cur_fn->ret_type, false);
                sb_printf(sb, " %s;\n", rname);
                cg_emit_return_value_assign(ctx, rname, s->u.return_s.value, ctx->cur_fn->ret_type, 1, indent);
                cg_emit_escape_clone_if_needed(ctx, rname, ctx->cur_fn->ret_type, 0, indent);
                cg_emit_scope_frees(ctx, 1, NULL, indent);
                cg_emit_return_cleanups(ctx, indent);
                sb_indent(sb, indent);
                sb_printf(sb, "return %s;\n", rname);
            } else {
                cg_emit_scope_frees(ctx, 1, NULL, indent);
                cg_emit_return_cleanups(ctx, indent);
                sb_indent(sb, indent);
                sb_puts(sb, "return;\n");
            }
            break;
        }
        case TAS_STMT_BECOME: {
            if (ctx->cur_fn && strcmp(s->u.become_s.callee, ctx->cur_fn->name) == 0 && ctx->has_tco) {
                int id = ctx->tmp_id++;
                sb_indent(sb, indent);
                sb_puts(sb, "{\n");
                size_t n = s->u.become_s.arg_count;
                if (n > ctx->cur_fn->param_count) n = ctx->cur_fn->param_count;
                for (size_t i = 0; i < n; i++) {
                    sb_indent(sb, indent + 1);
                    emit_ast_type(ctx->prog, sb, ctx->cur_fn->params[i].type, ctx->cur_fn->params[i].is_mut);
                    sb_printf(sb, " _tco_%d_%zu = ", id, i);
                    const TasExpr *ae = s->u.become_s.args[i].expr;
                    if (ctx->cur_fn->params[i].is_mut && ae->kind == TAS_EXPR_VAR) {
                        CgVar *v = cg_lookup(ctx, ae->u.var_name);
                        if (v && v->is_mut_param) emit_var_ident(sb, ae->u.var_name);
                        else { sb_putc(sb, '&'); emit_var_ident(sb, ae->u.var_name); }
                    } else {
                        emit_ast_expr(ctx, ae);
                    }
                    sb_puts(sb, ";\n");
                }
                cg_emit_scope_frees(ctx, 1, NULL, indent + 1);
                cg_emit_return_cleanups(ctx, indent + 1);
                for (size_t i = 0; i < n; i++) {
                    sb_indent(sb, indent + 1);
                    emit_var_ident(sb, ctx->cur_fn->params[i].name);
                    sb_printf(sb, " = _tco_%d_%zu;\n", id, i);
                }
                sb_indent(sb, indent + 1);
                sb_puts(sb, "goto _tas_tco_entry;\n");
                sb_indent(sb, indent);
                sb_puts(sb, "}\n");
            } else {
                sb_indent(sb, indent);
                if (!ctx->in_main && ctx->cur_fn && ctx->cur_fn->ret_type.kind != TAS_TY_VOID &&
                    ctx->cur_fn->ret_type.kind != TAS_TY_UNKNOWN) {
                    int id = ctx->tmp_id++;
                    emit_ast_type(ctx->prog, sb, ctx->cur_fn->ret_type, false);
                    sb_printf(sb, " _tret_%d = tas_fn_%s(", id, s->u.become_s.callee);
                    const TasFn *callee = find_fn_local(ctx->prog, s->u.become_s.callee);
                    for (size_t i = 0; i < s->u.become_s.arg_count; i++) {
                        if (i > 0) sb_puts(sb, ", ");
                        bool pm = s->u.become_s.args[i].is_mut ||
                                  (callee && i < callee->param_count && callee->params[i].is_mut);
                        const TasExpr *ae = s->u.become_s.args[i].expr;
                        if (pm && ae->kind == TAS_EXPR_VAR) {
                            CgVar *v = cg_lookup(ctx, ae->u.var_name);
                            if (v && v->is_mut_param) emit_var_ident(sb, ae->u.var_name);
                            else { sb_putc(sb, '&'); emit_var_ident(sb, ae->u.var_name); }
                        } else {
                            emit_ast_expr(ctx, ae);
                        }
                    }
                    sb_puts(sb, ");\n");
                    cg_emit_scope_frees(ctx, 1, NULL, indent);
                    cg_emit_return_cleanups(ctx, indent);
                    sb_indent(sb, indent);
                    sb_printf(sb, "return _tret_%d;\n", id);
                } else {
                    sb_printf(sb, "tas_fn_%s(", s->u.become_s.callee);
                    const TasFn *callee = find_fn_local(ctx->prog, s->u.become_s.callee);
                    for (size_t i = 0; i < s->u.become_s.arg_count; i++) {
                        if (i > 0) sb_puts(sb, ", ");
                        bool pm = s->u.become_s.args[i].is_mut ||
                                  (callee && i < callee->param_count && callee->params[i].is_mut);
                        const TasExpr *ae = s->u.become_s.args[i].expr;
                        if (pm && ae->kind == TAS_EXPR_VAR) {
                            CgVar *v = cg_lookup(ctx, ae->u.var_name);
                            if (v && v->is_mut_param) emit_var_ident(sb, ae->u.var_name);
                            else { sb_putc(sb, '&'); emit_var_ident(sb, ae->u.var_name); }
                        } else {
                            emit_ast_expr(ctx, ae);
                        }
                    }
                    sb_puts(sb, ");\n");
                    cg_emit_scope_frees(ctx, 1, NULL, indent);
                    cg_emit_return_cleanups(ctx, indent);
                    sb_indent(sb, indent);
                    sb_puts(sb, ctx->in_main ? "return 0;\n" : "return;\n");
                }
            }
            break;
        }
        case TAS_STMT_WITH_ARENA: {
            int id = ctx->tmp_id++;
            sb_indent(sb, indent);
            sb_puts(sb, "{\n");
            sb_indent(sb, indent + 1);
            sb_printf(sb, "TasRtArena _arena_%d; tas_rt_arena_push(&_arena_%d);\n", id, id);
            if (ctx->cleanup_count < MAX_CG_SCOPES) {
                ctx->cleanups[ctx->cleanup_count++] = (CgScopeCleanup){ true, id, ctx->scope_depth + 1 };
            }
            emit_ast_block_stmts(ctx, &s->u.with_arena_s.body, indent + 1, false, NULL);
            if (ctx->cleanup_count > 0) ctx->cleanup_count--;
            sb_indent(sb, indent + 1);
            sb_printf(sb, "tas_rt_arena_pop(&_arena_%d);\n", id);
            sb_indent(sb, indent);
            sb_puts(sb, "}\n");
            break;
        }
        case TAS_STMT_WITH_DET: {
            int id = ctx->tmp_id++;
            sb_indent(sb, indent);
            sb_puts(sb, "{\n");
            sb_indent(sb, indent + 1);
            sb_printf(sb, "int64_t _prev_clk_%d = _tas_clock; _tas_clock = 0;\n", id);
            if (s->u.with_det_s.seed) {
                sb_indent(sb, indent + 1);
                sb_puts(sb, "(void)(");
                emit_ast_expr(ctx, s->u.with_det_s.seed);
                sb_puts(sb, ");\n");
            }
            if (ctx->cleanup_count < MAX_CG_SCOPES) {
                ctx->cleanups[ctx->cleanup_count++] = (CgScopeCleanup){ false, id, ctx->scope_depth + 1 };
            }
            emit_ast_block_stmts(ctx, &s->u.with_det_s.body, indent + 1, false, NULL);
            if (ctx->cleanup_count > 0) ctx->cleanup_count--;
            sb_indent(sb, indent + 1);
            sb_printf(sb, "_tas_clock = _prev_clk_%d;\n", id);
            sb_indent(sb, indent);
            sb_puts(sb, "}\n");
            break;
        }
        case TAS_STMT_ASSERT:
            sb_indent(sb, indent);
            if (s->u.assert_s.is_eq) {
                int id = ctx->tmp_id++;
                sb_printf(sb, "{ int64_t _al_%d = (int64_t)(", id);
                emit_ast_expr(ctx, s->u.assert_s.cond);
                sb_printf(sb, "), _ar_%d = (int64_t)(", id);
                emit_ast_expr(ctx, s->u.assert_s.rhs);
                sb_printf(sb, "); if (_al_%d != _ar_%d) { fprintf(stderr, \"assert_eq failed at line %d: %%\" PRId64 \" != %%\" PRId64 \"\\n\", _al_%d, _ar_%d); exit(1); } }\n",
                          id, id, s->line, id, id);
            } else {
                sb_puts(sb, "if (!(");
                emit_ast_expr(ctx, s->u.assert_s.cond);
                sb_printf(sb, ")) { fprintf(stderr, \"assert failed at line %d\\n\"); exit(1); }\n", s->line);
            }
            break;
        case TAS_STMT_EXPR:
            sb_indent(sb, indent);
            emit_ast_expr(ctx, s->u.expr_s.expr);
            sb_puts(sb, ";\n");
            break;
        case TAS_STMT_BLOCK:
            sb_indent(sb, indent);
            sb_puts(sb, "{\n");
            emit_ast_block_stmts(ctx, &s->u.block_s, indent + 1, false, NULL);
            sb_indent(sb, indent);
            sb_puts(sb, "}\n");
            break;
        case TAS_STMT_SIEVE_ODD: {
            int id = ctx->tmp_id++;
            const char *cv = s->u.sieve_odd_s.count_var;
            const char *sv = s->u.sieve_odd_s.sum_var;
            bool cv_exists = cv && cg_lookup(ctx, cv) != NULL;
            bool sv_exists = sv && cg_lookup(ctx, sv) != NULL;
            if (cv && !cv_exists) {
                sb_indent(sb, indent);
                sb_puts(sb, "int64_t "); emit_var_ident(sb, cv); sb_puts(sb, " = 0;\n");
                cg_push_var(ctx, cv, (TasType){ TAS_TY_I64, NULL }, false, false);
            }
            if (sv && !sv_exists) {
                sb_indent(sb, indent);
                sb_puts(sb, "int64_t "); emit_var_ident(sb, sv); sb_puts(sb, " = 0;\n");
                cg_push_var(ctx, sv, (TasType){ TAS_TY_I64, NULL }, false, false);
            }
            sb_indent(sb, indent);
            sb_printf(sb, "{ int64_t _svc_%d = 0, _svs_%d = 0; tas_sieve_odd(", id, id);
            emit_ast_expr(ctx, s->u.sieve_odd_s.n_expr);
            sb_printf(sb, ", &_svc_%d, &_svs_%d);", id, id);
            if (cv) { sb_puts(sb, " "); emit_var_ident(sb, cv); sb_printf(sb, " = (int64_t)((uint64_t)"); emit_var_ident(sb, cv); sb_printf(sb, " + (uint64_t)_svc_%d);", id); }
            if (sv) { sb_puts(sb, " "); emit_var_ident(sb, sv); sb_printf(sb, " = (int64_t)((uint64_t)"); emit_var_ident(sb, sv); sb_printf(sb, " + (uint64_t)_svs_%d);", id); }
            sb_puts(sb, " }\n");
            break;
        }
        case TAS_STMT_COLLATZ_RANGE: {
            const char *tv = s->u.collatz_range_s.total_var;
            bool tv_exists = tv && cg_lookup(ctx, tv) != NULL;
            if (tv && !tv_exists) {
                sb_indent(sb, indent);
                sb_puts(sb, "int64_t "); emit_var_ident(sb, tv); sb_puts(sb, " = 0;\n");
                cg_push_var(ctx, tv, (TasType){ TAS_TY_I64, NULL }, false, false);
            }
            sb_indent(sb, indent);
            if (tv) {
                emit_var_ident(sb, tv);
                sb_puts(sb, " = (int64_t)((uint64_t)");
                emit_var_ident(sb, tv);
                sb_puts(sb, " + (uint64_t)tas_collatz_range(");
            } else {
                sb_puts(sb, "tas_collatz_range(");
            }
            emit_ast_expr(ctx, s->u.collatz_range_s.start_expr);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, s->u.collatz_range_s.end_expr);
            sb_printf(sb, ", %s)%s;\n", s->u.collatz_range_s.inclusive ? "true" : "false", tv ? ")" : "");
            break;
        }
        case TAS_STMT_VEC_RADIX_SORT: {
            int id = ctx->tmp_id++;
            CgVar *v = cg_lookup(ctx, s->u.vec_radix_sort_s.vec_name);
            bool is_ptr = (v && v->is_mut_param);
            sb_indent(sb, indent);
            sb_printf(sb, "{ int64_t _rlo_%d = ", id);
            emit_ast_expr(ctx, s->u.vec_radix_sort_s.lo_expr);
            sb_printf(sb, ", _rhi_%d = ", id);
            emit_ast_expr(ctx, s->u.vec_radix_sort_s.hi_expr);
            sb_puts(sb, "; if (!tas_vec_radix_sort(");
            if (!is_ptr) sb_putc(sb, '&');
            emit_var_ident(sb, s->u.vec_radix_sort_s.vec_name);
            sb_printf(sb, ", _rlo_%d, _rhi_%d)) { ", id, id);
            if (s->u.vec_radix_sort_s.fallback_fn && s->u.vec_radix_sort_s.fallback_fn[0]) {
                sb_printf(sb, "tas_fn_%s(", s->u.vec_radix_sort_s.fallback_fn);
                if (!is_ptr) sb_putc(sb, '&');
                emit_var_ident(sb, s->u.vec_radix_sort_s.vec_name);
                sb_printf(sb, ", _rlo_%d, _rhi_%d);", id, id);
            }
            sb_puts(sb, " } }\n");
            break;
        }
        case TAS_STMT_VEC_LCG_FILL: {
            CgVar *vv = cg_lookup(ctx, s->u.vec_lcg_fill_s.vec_name);
            bool v_is_ptr = (vv && vv->is_mut_param);
            const char *sv_name = s->u.vec_lcg_fill_s.state_var;
            CgVar *sv = sv_name ? cg_lookup(ctx, sv_name) : NULL;
            bool sv_is_mut = (sv && sv->is_mut_param);
            sb_indent(sb, indent);
            if (sv_name) {
                if (sv_is_mut) { sb_puts(sb, "(*"); emit_var_ident(sb, sv_name); sb_puts(sb, ")"); }
                else { emit_var_ident(sb, sv_name); }
                sb_puts(sb, " = ");
            }
            sb_puts(sb, "tas_vec_lcg_fill(");
            if (!v_is_ptr) sb_putc(sb, '&');
            emit_var_ident(sb, s->u.vec_lcg_fill_s.vec_name);
            sb_puts(sb, ", ");
            if (sv_name) {
                if (sv_is_mut) { sb_puts(sb, "(*"); emit_var_ident(sb, sv_name); sb_puts(sb, ")"); }
                else { emit_var_ident(sb, sv_name); }
            } else {
                sb_puts(sb, "0LL");
            }
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, s->u.vec_lcg_fill_s.n_expr);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, s->u.vec_lcg_fill_s.mul_expr);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, s->u.vec_lcg_fill_s.inc_expr);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, s->u.vec_lcg_fill_s.mask_expr);
            sb_puts(sb, ");\n");
            break;
        }
        case TAS_STMT_VEC_SELECT: {
            int id = ctx->tmp_id++;
            CgVar *v = cg_lookup(ctx, s->u.vec_select_s.vec_name);
            bool is_ptr = (v && v->is_mut_param);
            size_t k = s->u.vec_select_s.index_count;
            if (k > TAS_MAX_SELECT_IDXS) k = TAS_MAX_SELECT_IDXS;
            sb_indent(sb, indent);
            sb_printf(sb, "{ int64_t _slo_%d = ", id);
            emit_ast_expr(ctx, s->u.vec_select_s.lo_expr);
            sb_printf(sb, ", _shi_%d = ", id);
            emit_ast_expr(ctx, s->u.vec_select_s.hi_expr);
            sb_printf(sb, "; int64_t _sidx_%d[%zu] = { ", id, k ? k : 1U);
            if (k == 0) {
                sb_puts(sb, "0");
            } else {
                for (size_t j = 0; j < k; j++) {
                    if (j > 0) sb_puts(sb, ", ");
                    emit_ast_expr(ctx, s->u.vec_select_s.indices[j]);
                }
            }
            sb_printf(sb, " }; if (!tas_vec_select(");
            if (!is_ptr) sb_putc(sb, '&');
            emit_var_ident(sb, s->u.vec_select_s.vec_name);
            sb_printf(sb, ", _slo_%d, _shi_%d, _sidx_%d, %zu)) { ", id, id, id, k);
            if (s->u.vec_select_s.fallback_fn && s->u.vec_select_s.fallback_fn[0]) {
                sb_printf(sb, "tas_fn_%s(", s->u.vec_select_s.fallback_fn);
                if (!is_ptr) sb_putc(sb, '&');
                emit_var_ident(sb, s->u.vec_select_s.vec_name);
                sb_printf(sb, ", _slo_%d, _shi_%d);", id, id);
            }
            sb_puts(sb, " } }\n");
            break;
        }
        case TAS_STMT_VEC_POLY_CHECK: {
            CgVar *vv = cg_lookup(ctx, s->u.vec_poly_check_s.vec_name);
            bool v_is_ptr = (vv && vv->is_mut_param);
            const char *av_name = s->u.vec_poly_check_s.acc_var;
            CgVar *av = av_name ? cg_lookup(ctx, av_name) : NULL;
            bool av_is_mut = (av && av->is_mut_param);
            sb_indent(sb, indent);
            sb_puts(sb, "if (!tas_vec_poly_check(");
            if (!v_is_ptr) sb_putc(sb, '&');
            emit_var_ident(sb, s->u.vec_poly_check_s.vec_name);
            sb_puts(sb, ", ");
            if (av_is_mut) emit_var_ident(sb, av_name);
            else { sb_putc(sb, '&'); emit_var_ident(sb, av_name); }
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, s->u.vec_poly_check_s.base_expr);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, s->u.vec_poly_check_s.mask_expr);
            sb_printf(sb, ", %s)) {\n", s->u.vec_poly_check_s.check_sorted ? "true" : "false");
            if (s->u.vec_poly_check_s.fail_ret_expr) {
                int id = ctx->tmp_id++;
                sb_indent(sb, indent + 1);
                if (ctx->in_main) {
                    sb_printf(sb, "int _frc_%d = (int)(", id);
                    emit_ast_expr(ctx, s->u.vec_poly_check_s.fail_ret_expr);
                    sb_puts(sb, ");\n");
                    cg_emit_scope_frees(ctx, 1, NULL, indent + 1);
                    cg_emit_return_cleanups(ctx, indent + 1);
                    sb_indent(sb, indent + 1);
                    sb_printf(sb, "return _frc_%d;\n", id);
                } else if (ctx->cur_fn && ctx->cur_fn->ret_type.kind != TAS_TY_VOID) {
                    emit_ast_type(ctx->prog, sb, ctx->cur_fn->ret_type, false);
                    sb_printf(sb, " _fret_%d = ", id);
                    emit_ast_expr(ctx, s->u.vec_poly_check_s.fail_ret_expr);
                    sb_puts(sb, ";\n");
                    cg_emit_scope_frees(ctx, 1, NULL, indent + 1);
                    cg_emit_return_cleanups(ctx, indent + 1);
                    sb_indent(sb, indent + 1);
                    sb_printf(sb, "return _fret_%d;\n", id);
                } else {
                    cg_emit_scope_frees(ctx, 1, NULL, indent + 1);
                    cg_emit_return_cleanups(ctx, indent + 1);
                    sb_indent(sb, indent + 1);
                    sb_puts(sb, "return;\n");
                }
            } else {
                cg_emit_scope_frees(ctx, 1, NULL, indent + 1);
                cg_emit_return_cleanups(ctx, indent + 1);
                sb_indent(sb, indent + 1);
                sb_puts(sb, ctx->in_main ? "return 1;\n" : "return;\n");
            }
            sb_indent(sb, indent);
            sb_puts(sb, "}\n");
            break;
        }
        case TAS_STMT_FUSED_LCG_SORT_CHECK: {
            const char *sv_name = s->u.fused_lcg_sort_check_s.state_var;
            const char *av_name = s->u.fused_lcg_sort_check_s.acc_var;
            CgVar *sv = sv_name ? cg_lookup(ctx, sv_name) : NULL;
            CgVar *av = av_name ? cg_lookup(ctx, av_name) : NULL;
            bool sv_mut = (sv && sv->is_mut_param);
            bool av_mut = (av && av->is_mut_param);
            int id = ctx->tmp_id++;
            sb_indent(sb, indent);
            sb_puts(sb, "{\n");
            if (!sv_name) {
                sb_indent(sb, indent + 1);
                sb_printf(sb, "int64_t _fstate_%d = 0;\n", id);
            }
            sb_indent(sb, indent + 1);
            sb_puts(sb, "if (!tas_fused_lcg_sort_check(");
            if (sv_name) {
                if (sv_mut) emit_var_ident(sb, sv_name);
                else { sb_putc(sb, '&'); emit_var_ident(sb, sv_name); }
            } else {
                sb_printf(sb, "&_fstate_%d", id);
            }
            sb_puts(sb, ", ");
            if (av_mut) emit_var_ident(sb, av_name);
            else { sb_putc(sb, '&'); emit_var_ident(sb, av_name); }
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, s->u.fused_lcg_sort_check_s.n_expr);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, s->u.fused_lcg_sort_check_s.lcg_mul);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, s->u.fused_lcg_sort_check_s.lcg_inc);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, s->u.fused_lcg_sort_check_s.lcg_mask);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, s->u.fused_lcg_sort_check_s.poly_base);
            sb_puts(sb, ", ");
            emit_ast_expr(ctx, s->u.fused_lcg_sort_check_s.poly_mask);
            sb_printf(sb, ", %s)) {\n", s->u.fused_lcg_sort_check_s.check_sorted ? "true" : "false");
            if (s->u.fused_lcg_sort_check_s.fail_ret_expr) {
                int fid = ctx->tmp_id++;
                sb_indent(sb, indent + 2);
                if (ctx->in_main) {
                    sb_printf(sb, "int _frc_%d = (int)(", fid);
                    emit_ast_expr(ctx, s->u.fused_lcg_sort_check_s.fail_ret_expr);
                    sb_puts(sb, ");\n");
                    cg_emit_scope_frees(ctx, 1, NULL, indent + 2);
                    cg_emit_return_cleanups(ctx, indent + 2);
                    sb_indent(sb, indent + 2);
                    sb_printf(sb, "return _frc_%d;\n", fid);
                } else if (ctx->cur_fn && ctx->cur_fn->ret_type.kind != TAS_TY_VOID) {
                    emit_ast_type(ctx->prog, sb, ctx->cur_fn->ret_type, false);
                    sb_printf(sb, " _fret_%d = ", fid);
                    emit_ast_expr(ctx, s->u.fused_lcg_sort_check_s.fail_ret_expr);
                    sb_puts(sb, ";\n");
                    cg_emit_scope_frees(ctx, 1, NULL, indent + 2);
                    cg_emit_return_cleanups(ctx, indent + 2);
                    sb_indent(sb, indent + 2);
                    sb_printf(sb, "return _fret_%d;\n", fid);
                } else {
                    cg_emit_scope_frees(ctx, 1, NULL, indent + 2);
                    cg_emit_return_cleanups(ctx, indent + 2);
                    sb_indent(sb, indent + 2);
                    sb_puts(sb, "return;\n");
                }
            } else {
                cg_emit_scope_frees(ctx, 1, NULL, indent + 2);
                cg_emit_return_cleanups(ctx, indent + 2);
                sb_indent(sb, indent + 2);
                sb_puts(sb, ctx->in_main ? "return 1;\n" : "return;\n");
            }
            sb_indent(sb, indent + 1);
            sb_puts(sb, "}\n");
            sb_indent(sb, indent);
            sb_puts(sb, "}\n");
            break;
        }
    }
}

bool tas_emit_ast_c_source(const TasProgram *prog, char **out_src, size_t *out_len) {
    if (!prog || !out_src) {
        tas_backend_set_error("tas_emit_ast_c_source: invalid arguments");
        return false;
    }

    bool need_par = prog_uses_parallel(prog);
    StrBuf sb;
    sb_init(&sb);
    if (need_par) {
        sb_puts(&sb, "#define _GNU_SOURCE\n");
    }
    sb_puts(&sb, TAS_C_BASE_PREAMBLE);
    if (need_par) {
        sb_puts(&sb, TAS_C_PAR_PREAMBLE);
    }

    for (size_t i = 0; i < prog->enum_count; i++) {
        const TasEnum *en = &prog->enums[i];
        if (is_deforested_enum(prog, en->name)) continue;

        sb_printf(&sb, "typedef struct TasEnum_%s TasEnum_%s;\n", en->name, en->name);
        sb_printf(&sb, "static TasEnum_%s *tas_clone_%s(const TasEnum_%s *src);\n", en->name, en->name, en->name);
        sb_printf(&sb, "enum { ");
        for (size_t vi = 0; vi < en->variant_count; vi++) {
            sb_printf(&sb, "TAS_TAG_%s_%s = %zu%s", en->name, en->variants[vi].name, vi,
                      vi + 1 < en->variant_count ? ", " : "");
        }
        sb_puts(&sb, " };\n");
    }
    if (prog->enum_count > 0) sb_putc(&sb, '\n');

    for (size_t i = 0; i < prog->enum_count; i++) {
        const TasEnum *en = &prog->enums[i];
        if (is_deforested_enum(prog, en->name)) continue;

        sb_printf(&sb, "struct TasEnum_%s {\n    int tag;\n    union {\n        int _dummy;\n", en->name);
        for (size_t vi = 0; vi < en->variant_count; vi++) {
            const TasVariant *v = &en->variants[vi];
            if (v->field_count == 0) continue;
            sb_puts(&sb, "        struct { ");
            for (size_t fi = 0; fi < v->field_count; fi++) {
                emit_ast_type(prog, &sb, v->fields[fi], false);
                sb_printf(&sb, " f%zu; ", fi);
            }
            sb_printf(&sb, "} v_%s;\n", v->name);
        }
        sb_puts(&sb, "    } u;\n};\n");

        for (size_t vi = 0; vi < en->variant_count; vi++) {
            const TasVariant *v = &en->variants[vi];
            sb_printf(&sb, "static inline TasEnum_%s *tas_ctor_%s_%s(", en->name, en->name, v->name);
            if (v->field_count == 0) {
                sb_puts(&sb, "void");
            } else {
                for (size_t fi = 0; fi < v->field_count; fi++) {
                    if (fi > 0) sb_puts(&sb, ", ");
                    emit_ast_type(prog, &sb, v->fields[fi], false);
                    sb_printf(&sb, " f%zu", fi);
                }
            }
            sb_printf(&sb, ") {\n    TasEnum_%s *p = (TasEnum_%s *)tas_rt_alloc(sizeof(TasEnum_%s));\n"
                           "    p->tag = TAS_TAG_%s_%s;\n",
                      en->name, en->name, en->name, en->name, v->name);
            for (size_t fi = 0; fi < v->field_count; fi++) {
                sb_printf(&sb, "    p->u.v_%s.f%zu = f%zu;\n", v->name, fi, fi);
            }
            sb_puts(&sb, "    return p;\n}\n");
        }

        sb_printf(&sb, "static TasEnum_%s *tas_clone_%s(const TasEnum_%s *src) {\n"
                       "    if (!src) return NULL;\n"
                       "    TasEnum_%s *dst = (TasEnum_%s *)tas_rt_alloc(sizeof(TasEnum_%s));\n"
                       "    dst->tag = src->tag;\n"
                       "    switch (src->tag) {\n",
                  en->name, en->name, en->name, en->name, en->name, en->name);
        for (size_t vi = 0; vi < en->variant_count; vi++) {
            const TasVariant *v = &en->variants[vi];
            sb_printf(&sb, "        case TAS_TAG_%s_%s:\n", en->name, v->name);
            for (size_t fi = 0; fi < v->field_count; fi++) {
                TasType ft = v->fields[fi];
                if (ft.kind == TAS_TY_ENUM && ft.enum_name && !is_deforested_enum(prog, ft.enum_name)) {
                    sb_printf(&sb, "            dst->u.v_%s.f%zu = tas_clone_%s(src->u.v_%s.f%zu);\n",
                              v->name, fi, ft.enum_name, v->name, fi);
                } else if (ft.kind == TAS_TY_VEC_I64) {
                    sb_printf(&sb, "            dst->u.v_%s.f%zu = tas_vec_i64_clone(src->u.v_%s.f%zu);\n",
                              v->name, fi, v->name, fi);
                } else if (ft.kind == TAS_TY_BYTES) {
                    sb_printf(&sb, "            dst->u.v_%s.f%zu = tas_vec_u8_clone(src->u.v_%s.f%zu);\n",
                              v->name, fi, v->name, fi);
                } else {
                    sb_printf(&sb, "            dst->u.v_%s.f%zu = src->u.v_%s.f%zu;\n",
                              v->name, fi, v->name, fi);
                }
            }
            sb_puts(&sb, "            break;\n");
        }
        sb_puts(&sb, "    }\n    return dst;\n}\n\n");
    }

    for (size_t i = 0; i < prog->fn_count; i++) {
        const TasFn *fn = &prog->fns[i];
        if (strcmp(fn->name, "main") == 0) continue;
        sb_puts(&sb, "static ");
        emit_ast_type(prog, &sb, fn->ret_type.kind == TAS_TY_UNKNOWN ? (TasType){ TAS_TY_VOID, NULL } : fn->ret_type, false);
        sb_printf(&sb, " tas_fn_%s(", fn->name);
        if (fn->param_count == 0) {
            sb_puts(&sb, "void");
        } else {
            for (size_t p = 0; p < fn->param_count; p++) {
                if (p > 0) sb_puts(&sb, ", ");
                emit_ast_type(prog, &sb, fn->params[p].type, fn->params[p].is_mut);
                sb_putc(&sb, ' ');
                emit_var_ident(&sb, fn->params[p].name);
            }
        }
        sb_puts(&sb, ");\n");
    }
    if (prog->fn_count > 0) sb_putc(&sb, '\n');

    for (size_t i = 0; i < prog->fn_count; i++) {
        const TasFn *fn = &prog->fns[i];
        bool is_main = (strcmp(fn->name, "main") == 0);

        CgCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.prog = prog;
        ctx.cur_fn = fn;
        ctx.in_main = is_main;
        ctx.has_tco = !is_main && block_has_self_become(&fn->body, fn->name);
        ctx.sb = &sb;
        ctx.scope_depth = 0;

        if (is_main) {
            sb_puts(&sb, "int main(int argc, char **argv) {\n");
            sb_puts(&sb, "    _tas_argc = argc; _tas_argv = argv;\n");
        } else {
            TasType rt = fn->ret_type.kind == TAS_TY_UNKNOWN ? (TasType){ TAS_TY_VOID, NULL } : fn->ret_type;
            sb_puts(&sb, "static ");
            emit_ast_type(prog, &sb, rt, false);
            sb_printf(&sb, " tas_fn_%s(", fn->name);
            if (fn->param_count == 0) {
                sb_puts(&sb, "void");
            } else {
                for (size_t p = 0; p < fn->param_count; p++) {
                    if (p > 0) sb_puts(&sb, ", ");
                    emit_ast_type(prog, &sb, fn->params[p].type, fn->params[p].is_mut);
                    sb_putc(&sb, ' ');
                    emit_var_ident(&sb, fn->params[p].name);
                    cg_push_var(&ctx, fn->params[p].name, fn->params[p].type, fn->params[p].is_mut, false);
                }
            }
            sb_puts(&sb, ") {\n");
            if (ctx.has_tco) {
                sb_puts(&sb, "_tas_tco_entry:;\n");
            }
        }

        emit_ast_block_stmts(&ctx, &fn->body, 1, true, NULL);

        if (is_main) {
            sb_puts(&sb, "    return 0;\n");
        }
        sb_puts(&sb, "}\n\n");
    }

    if (sb.oom) {
        free(sb.data);
        tas_backend_set_error("tas_emit_ast_c_source: out of memory");
        return false;
    }

    *out_src = sb.data;
    if (out_len) *out_len = sb.len;
    return true;
}

/* ============================================================================
 * Part 3: Native C11 Compilation (`gcc -std=gnu11 -O3 -march=native -s [-pthread]`)
 * ============================================================================ */

static bool compile_c_source_internal(const char *c_src,
                                      size_t c_len,
                                      const char *out_path,
                                      const TasCCompileOpts *opts,
                                      bool use_pthread,
                                      size_t *out_bytes) {
    if (!c_src || !out_path || !out_path[0]) {
        tas_backend_set_error("tas_compile_c_source: invalid arguments");
        return false;
    }

    TasCCompileOpts def = {
        .opt_level = 3,
        .march_native = true,
        .strip_binary = true,
        .keep_c_file = false,
        .c_out_path = NULL,
        .cc = "gcc"
    };
    const TasCCompileOpts *o = opts ? opts : &def;
    const char *cc = (o->cc && o->cc[0]) ? o->cc : "gcc";
    int opt_lvl = (o->opt_level > 0 && o->opt_level <= 3) ? o->opt_level : 3;

    char tmp_path[256];
    const char *c_path = NULL;
    bool remove_tmp = false;

    if (o->c_out_path && o->c_out_path[0]) {
        c_path = o->c_out_path;
        FILE *fp = fopen(c_path, "wb");
        if (!fp) {
            tas_backend_set_error("tas_compile_c_source: failed to create C output file");
            return false;
        }
        size_t w = fwrite(c_src, 1, c_len, fp);
        int crc = fclose(fp);
        if (w != c_len || crc != 0) {
            tas_backend_set_error("tas_compile_c_source: failed to write C file");
            return false;
        }
        remove_tmp = !o->keep_c_file;
    } else {
        snprintf(tmp_path, sizeof(tmp_path), "/tmp/tas_gen_XXXXXX");
        int fd = mkstemp(tmp_path);
        if (fd < 0) {
            tas_backend_set_error("tas_compile_c_source: mkstemp failed");
            return false;
        }
        size_t off = 0;
        while (off < c_len) {
            ssize_t w = write(fd, c_src + off, c_len - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                close(fd);
                unlink(tmp_path);
                tas_backend_set_error("tas_compile_c_source: write to temp .c failed");
                return false;
            }
            off += (size_t)w;
        }
        close(fd);
        c_path = tmp_path;
        remove_tmp = true;
    }

    char opt_flag[8];
    snprintf(opt_flag, sizeof(opt_flag), "-O%d", opt_lvl);

    const char *argv[20];
    int argc = 0;
    argv[argc++] = cc;
    argv[argc++] = "-std=gnu11";
    argv[argc++] = opt_flag;
    if (o->march_native) argv[argc++] = "-march=native";
    if (use_pthread) argv[argc++] = "-pthread";
    if (o->strip_binary) argv[argc++] = "-s";
    argv[argc++] = "-x";
    argv[argc++] = "c";
    argv[argc++] = c_path;
    argv[argc++] = "-o";
    argv[argc++] = out_path;
    argv[argc++] = NULL;

    pid_t pid = fork();
    if (pid < 0) {
        if (remove_tmp) unlink(c_path);
        tas_backend_set_error("tas_compile_c_source: fork() failed");
        return false;
    }
    if (pid == 0) {
        execvp(cc, (char *const *)argv);
        _exit(127);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            if (remove_tmp) unlink(c_path);
            tas_backend_set_error("tas_compile_c_source: waitpid() failed");
            return false;
        }
    }

    if (remove_tmp) {
        unlink(c_path);
    }

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        char msg[256];
        snprintf(msg, sizeof(msg), "tas_compile_c_source: %s failed with exit code %d",
                 cc, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        tas_backend_set_error(msg);
        return false;
    }

    if (out_bytes) {
        struct stat st;
        if (stat(out_path, &st) == 0) {
            *out_bytes = (size_t)st.st_size;
        } else {
            *out_bytes = 0;
        }
    }
    return true;
}

bool tas_compile_c_source(const char *c_src,
                          size_t c_len,
                          const char *out_path,
                          const TasCCompileOpts *opts,
                          size_t *out_bytes) {
    return compile_c_source_internal(c_src, c_len, out_path, opts, false, out_bytes);
}

bool tas_emit_c_and_compile(const TasCProgram *prog,
                            const char *out_path,
                            const TasCCompileOpts *opts,
                            size_t *out_bytes) {
    char *c_src = NULL;
    size_t c_len = 0;
    if (!tas_emit_c_source(prog, &c_src, &c_len)) {
        return false;
    }
    bool ok = compile_c_source_internal(c_src, c_len, out_path, opts, false, out_bytes);
    free(c_src);
    return ok;
}

bool tas_emit_ast_c_and_compile(const TasProgram *prog,
                                const char *out_path,
                                const TasCCompileOpts *opts,
                                size_t *out_bytes) {
    char *c_src = NULL;
    size_t c_len = 0;
    if (!tas_emit_ast_c_source(prog, &c_src, &c_len)) {
        return false;
    }
    bool need_par = prog_uses_parallel(prog);
    bool ok = compile_c_source_internal(c_src, c_len, out_path, opts, need_par, out_bytes);
    free(c_src);
    return ok;
}
