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
#if defined(__aarch64__) && defined(__linux__)
#include <sys/auxv.h>
#include <asm/hwcap.h>
#ifndef AT_HWCAP2
#define AT_HWCAP2 26
#endif
#ifndef HWCAP2_SVE2
#define HWCAP2_SVE2 (1UL << 1)
#endif
#endif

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
    "#if defined(__linux__)\n"
    "#include <sys/mman.h>\n"
    "#include <fcntl.h>\n"
    "#include <sys/stat.h>\n"
    "#include <unistd.h>\n"
    "#endif\n"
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
    "static inline const char *tas_args_str(int64_t idx) {\n"
    "    if (idx < 0 || idx >= (int64_t)_tas_argc - 1) {\n"
    "        fprintf(stderr, \"args.str(%\" PRId64 \") out of range (argc=%d)\\n\", idx, _tas_argc);\n"
    "        exit(1);\n"
    "    }\n"
    "    return _tas_argv[idx + 1];\n"
    "}\n"
    "\n"
    "/* Unsigned & bitwise 64-bit primitives */\n"
    "static inline int64_t tas_ushr(int64_t a, int64_t n) {\n"
    "    return (int64_t)((uint64_t)a >> ((uint64_t)n & 63ULL));\n"
    "}\n"
    "static inline bool tas_ult(int64_t a, int64_t b) { return (uint64_t)a < (uint64_t)b; }\n"
    "static inline bool tas_ule(int64_t a, int64_t b) { return (uint64_t)a <= (uint64_t)b; }\n"
    "static inline bool tas_ugt(int64_t a, int64_t b) { return (uint64_t)a > (uint64_t)b; }\n"
    "static inline bool tas_uge(int64_t a, int64_t b) { return (uint64_t)a >= (uint64_t)b; }\n"
    "static inline int64_t tas_udiv(int64_t a, int64_t b) {\n"
    "    if (b == 0) { fprintf(stderr, \"unsigned division by zero\\n\"); exit(1); }\n"
    "    return (int64_t)((uint64_t)a / (uint64_t)b);\n"
    "}\n"
    "static inline int64_t tas_umod(int64_t a, int64_t b) {\n"
    "    if (b == 0) { fprintf(stderr, \"unsigned modulo by zero\\n\"); exit(1); }\n"
    "    return (int64_t)((uint64_t)a % (uint64_t)b);\n"
    "}\n"
    "static inline int64_t tas_umulh(int64_t a, int64_t b) {\n"
    "    return (int64_t)(((unsigned __int128)(uint64_t)a * (unsigned __int128)(uint64_t)b) >> 64);\n"
    "}\n"
    "static inline int64_t tas_clz(int64_t x) {\n"
    "    uint64_t u = (uint64_t)x;\n"
    "    return u == 0ULL ? 64LL : (int64_t)__builtin_clzll(u);\n"
    "}\n"
    "static inline int64_t tas_ctz(int64_t x) {\n"
    "    uint64_t u = (uint64_t)x;\n"
    "    return u == 0ULL ? 64LL : (int64_t)__builtin_ctzll(u);\n"
    "}\n"
    "\n"
    "/* Slab allocator for immutable dynamic strings (cleaned up at exit; zero ASan leaks) */\n"
    "typedef struct _TasStrSlab { struct _TasStrSlab *next; size_t used, cap; char buf[]; } _TasStrSlab;\n"
    "static _TasStrSlab *_tas_str_slabs = NULL;\n"
    "static bool _tas_str_slabs_atexit = false;\n"
    "static void _tas_str_slabs_free(void) {\n"
    "    _TasStrSlab *s = _tas_str_slabs;\n"
    "    while (s) { _TasStrSlab *nx = s->next; free(s); s = nx; }\n"
    "    _tas_str_slabs = NULL;\n"
    "}\n"
    "static char *_tas_alloc_str(size_t n) {\n"
    "    if (n == 0) n = 1;\n"
    "    if (!_tas_str_slabs || _tas_str_slabs->used + n > _tas_str_slabs->cap) {\n"
    "        size_t cap = n > 65536u ? n : 65536u;\n"
    "        _TasStrSlab *s = (_TasStrSlab *)malloc(sizeof(_TasStrSlab) + cap);\n"
    "        if (!s) abort();\n"
    "        s->next = _tas_str_slabs; s->used = 0; s->cap = cap; _tas_str_slabs = s;\n"
    "        if (!_tas_str_slabs_atexit) { _tas_str_slabs_atexit = true; atexit(_tas_str_slabs_free); }\n"
    "    }\n"
    "    char *p = _tas_str_slabs->buf + _tas_str_slabs->used;\n"
    "    _tas_str_slabs->used += n;\n"
    "    return p;\n"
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
    "typedef struct { const char **data; size_t len; size_t cap; } TasVecStr;\n"
    "typedef struct { uint8_t *data; size_t len; size_t cap; } TasVecU8;\n"
    "\n"
    "static inline bool tas_str_eq(const char *a, const char *b) {\n"
    "    if (!a) a = \"\";\n"
    "    if (!b) b = \"\";\n"
    "    if (a == b) return true;\n"
    "    return strcmp(a, b) == 0;\n"
    "}\n"
    "static inline int64_t tas_str_len(const char *s) {\n"
    "    return s ? (int64_t)strlen(s) : 0LL;\n"
    "}\n"
    "static inline int64_t tas_str_byte_at(const char *s, int64_t idx) {\n"
    "    if (!s) s = \"\";\n"
    "    size_t len = strlen(s);\n"
    "    if (idx < 0 || (size_t)idx >= len) {\n"
    "        fprintf(stderr, \"str.byte_at(%\" PRId64 \") out of bounds (len=%zu)\\n\", idx, len);\n"
    "        exit(1);\n"
    "    }\n"
    "    return (int64_t)(uint8_t)s[idx];\n"
    "}\n"
    "static inline const char *tas_str_slice(const char *s, int64_t lo, int64_t hi) {\n"
    "    if (!s) s = \"\";\n"
    "    int64_t len = (int64_t)strlen(s);\n"
    "    if (lo < 0) lo = 0; else if (lo > len) lo = len;\n"
    "    if (hi < 0) hi = 0; else if (hi > len) hi = len;\n"
    "    if (hi <= lo) return \"\";\n"
    "    size_t n = (size_t)(hi - lo);\n"
    "    char *out = _tas_alloc_str(n + 1u);\n"
    "    memcpy(out, s + lo, n);\n"
    "    out[n] = '\\0';\n"
    "    return out;\n"
    "}\n"
    "static inline const char *tas_str_concat(const char *a, const char *b) {\n"
    "    if (!a) a = \"\";\n"
    "    if (!b) b = \"\";\n"
    "    size_t la = strlen(a), lb = strlen(b);\n"
    "    char *out = _tas_alloc_str(la + lb + 1u);\n"
    "    if (la) memcpy(out, a, la);\n"
    "    if (lb) memcpy(out + la, b, lb);\n"
    "    out[la + lb] = '\\0';\n"
    "    return out;\n"
    "}\n"
    "static inline const char *tas_str_from_bytes(TasVecU8 b) {\n"
    "    char *out = _tas_alloc_str(b.len + 1u);\n"
    "    if (b.len > 0 && b.data) memcpy(out, b.data, b.len);\n"
    "    out[b.len] = '\\0';\n"
    "    return out;\n"
    "}\n"
    "static inline const char *tas_str_from_i64(int64_t x) {\n"
    "    char tmp[32];\n"
    "    int n = snprintf(tmp, sizeof(tmp), \"%\" PRId64, x);\n"
    "    if (n < 0) n = 0;\n"
    "    char *out = _tas_alloc_str((size_t)n + 1u);\n"
    "    memcpy(out, tmp, (size_t)n + 1u);\n"
    "    return out;\n"
    "}\n"
    "static inline bool tas_str_starts_with(const char *s, const char *p) {\n"
    "    if (!s) s = \"\";\n"
    "    if (!p) p = \"\";\n"
    "    size_t ls = strlen(s), lp = strlen(p);\n"
    "    return lp <= ls && (lp == 0 || memcmp(s, p, lp) == 0);\n"
    "}\n"
    "static inline bool tas_str_ends_with(const char *s, const char *p) {\n"
    "    if (!s) s = \"\";\n"
    "    if (!p) p = \"\";\n"
    "    size_t ls = strlen(s), lp = strlen(p);\n"
    "    return lp <= ls && (lp == 0 || memcmp(s + (ls - lp), p, lp) == 0);\n"
    "}\n"
    "\n"
    "static int64_t *_tas_vec_rec_ptr = NULL;\n"
    "static size_t   _tas_vec_rec_cap = 0;\n"
    "static bool     _tas_vec_rec_atexit = false;\n"
    "static void _tas_vec_rec_cleanup(void) {\n"
    "    free(_tas_vec_rec_ptr); _tas_vec_rec_ptr = NULL; _tas_vec_rec_cap = 0;\n"
    "}\n"
    "static inline void _tas_hint_hugepage(void *p, size_t bytes) {\n"
    "#if defined(__linux__) && defined(MADV_HUGEPAGE)\n"
    "    if (p && bytes >= (2u << 20)) {\n"
    "        uintptr_t a = ((uintptr_t)p + (2u << 20) - 1u) & ~((uintptr_t)(2u << 20) - 1u);\n"
    "        uintptr_t e = ((uintptr_t)p + bytes) & ~((uintptr_t)(2u << 20) - 1u);\n"
    "        if (e > a) madvise((void *)a, (size_t)(e - a), MADV_HUGEPAGE);\n"
    "    }\n"
    "#else\n"
    "    (void)p; (void)bytes;\n"
    "#endif\n"
    "}\n"
    "static inline void *_tas_alloc_aligned(size_t bytes) {\n"
    "    if (bytes == 0) return NULL;\n"
    "#if defined(__linux__) && defined(MADV_HUGEPAGE)\n"
    "    if (bytes >= (2u << 20)) {\n"
    "        void *p = NULL;\n"
    "        if (bytes <= SIZE_MAX - (2u << 20)) {\n"
    "            size_t sz = (bytes + (2u << 20) - 1u) & ~((size_t)(2u << 20) - 1u);\n"
    "            if (posix_memalign(&p, 2u << 20, sz) == 0) {\n"
    "                madvise(p, sz, MADV_HUGEPAGE);\n"
    "                return p;\n"
    "            }\n"
    "        }\n"
    "    }\n"
    "#endif\n"
    "    void *p = malloc(bytes);\n"
    "    if (!p) abort();\n"
    "    return p;\n"
    "}\n"
    "static inline TasVecI64 tas_vec_i64_new(size_t cap) {\n"
    "    TasVecI64 v = { NULL, 0, cap };\n"
    "    if ((int64_t)cap <= 0) { v.cap = 0; return v; }\n"
    "    if (cap > SIZE_MAX / sizeof(int64_t)) abort();\n"
    "    if (_tas_vec_rec_ptr && _tas_vec_rec_cap >= cap && _tas_vec_rec_cap <= cap * 2u) {\n"
    "        v.data = _tas_vec_rec_ptr; v.cap = _tas_vec_rec_cap;\n"
    "        _tas_vec_rec_ptr = NULL; _tas_vec_rec_cap = 0;\n"
    "        return v;\n"
    "    }\n"
    "    v.data = (int64_t *)_tas_alloc_aligned(cap * sizeof(int64_t));\n"
    "    return v;\n"
    "}\n"
    "static inline TasVecI64 tas_vec_i64_clone(TasVecI64 src) {\n"
    "    TasVecI64 v = { NULL, src.len, src.len };\n"
    "    if (src.len > 0) {\n"
    "        if (src.len > SIZE_MAX / sizeof(int64_t)) abort();\n"
    "        v.data = (int64_t *)malloc(src.len * sizeof(int64_t));\n"
    "        if (!v.data) abort();\n"
    "        memcpy(v.data, src.data, src.len * sizeof(int64_t));\n"
    "    }\n"
    "    return v;\n"
    "}\n"
    "static __attribute__((noinline)) void tas_vec_i64_grow(TasVecI64 *v, size_t need) {\n"
    "    if (need > SIZE_MAX / sizeof(int64_t)) abort();\n"
    "    size_t nc = v->cap ? v->cap : 16u;\n"
    "    while (nc < need) {\n"
    "        if (nc > (SIZE_MAX / sizeof(int64_t)) / 2u) { nc = need; break; }\n"
    "        nc *= 2u;\n"
    "    }\n"
    "    int64_t *nd = (int64_t *)realloc(v->data, nc * sizeof(int64_t));\n"
    "    if (!nd) abort();\n"
    "    v->data = nd;\n"
    "    v->cap = nc;\n"
    "}\n"
    "static inline void tas_vec_i64_reserve(TasVecI64 *v, size_t need) {\n"
    "    if (__builtin_expect(need > v->cap, 0)) tas_vec_i64_grow(v, need);\n"
    "}\n"
    "static inline TasVecI64 tas_vec_i64_with_val(size_t n, int64_t val) {\n"
    "    size_t alloc_n = n ? n : 1u;\n"
    "    if (alloc_n > SIZE_MAX / sizeof(int64_t)) abort();\n"
    "    int64_t *d = (int64_t *)malloc(alloc_n * sizeof(int64_t));\n"
    "    if (!d) abort();\n"
    "    TasVecI64 v = { d, n, n };\n"
    "    if (val == 0) { if (n > 0) memset(v.data, 0, n * sizeof(int64_t)); }\n"
    "    else { for (size_t i = 0; i < n; i++) v.data[i] = val; }\n"
    "    return v;\n"
    "}\n"
    "static inline void tas_vec_i64_push(TasVecI64 *v, int64_t x) {\n"
    "    if (__builtin_expect(v->len == v->cap, 0)) tas_vec_i64_grow(v, v->cap ? v->cap + 1u : 16u);\n"
    "    v->data[v->len++] = x;\n"
    "}\n"
    "static inline int64_t tas_vec_i64_pop(TasVecI64 *v) {\n"
    "    if (v->len == 0) { fprintf(stderr, \"Vec.pop() on empty Vec\\n\"); exit(1); }\n"
    "    return v->data[--v->len];\n"
    "}\n"
    "static inline void tas_vec_i64_clear(TasVecI64 *v) { v->len = 0; }\n"
    "static inline void tas_vec_i64_free(TasVecI64 *v) {\n"
    "    if (v->data) {\n"
    "        if (!_tas_vec_rec_ptr && v->cap >= 4096u && v->cap <= 4194304u) {\n"
    "            _tas_vec_rec_ptr = v->data; _tas_vec_rec_cap = v->cap;\n"
    "            if (!_tas_vec_rec_atexit) { _tas_vec_rec_atexit = true; atexit(_tas_vec_rec_cleanup); }\n"
    "        } else {\n"
    "            free(v->data);\n"
    "        }\n"
    "    }\n"
    "    v->data = NULL; v->len = 0; v->cap = 0;\n"
    "}\n"
    "\n"
    "static inline TasVecStr tas_vec_str_new(size_t cap) {\n"
    "    TasVecStr v = { NULL, 0, 0 };\n"
    "    if ((int64_t)cap > 0) {\n"
    "        if (cap > SIZE_MAX / sizeof(const char *)) abort();\n"
    "        v.data = (const char **)malloc(cap * sizeof(const char *));\n"
    "        if (!v.data) abort();\n"
    "        v.cap = cap;\n"
    "    }\n"
    "    return v;\n"
    "}\n"
    "static inline TasVecStr tas_vec_str_clone(TasVecStr src) {\n"
    "    TasVecStr v = { NULL, src.len, src.len };\n"
    "    if (src.len > 0) {\n"
    "        v.data = (const char **)malloc(src.len * sizeof(const char *));\n"
    "        if (!v.data) abort();\n"
    "        memcpy(v.data, src.data, src.len * sizeof(const char *));\n"
    "    }\n"
    "    return v;\n"
    "}\n"
    "static __attribute__((noinline)) void tas_vec_str_grow(TasVecStr *v) {\n"
    "    size_t nc = v->cap ? v->cap * 2u : 16u;\n"
    "    const char **nd = (const char **)realloc(v->data, nc * sizeof(const char *));\n"
    "    if (!nd) abort();\n"
    "    v->data = nd; v->cap = nc;\n"
    "}\n"
    "static inline void tas_vec_str_push(TasVecStr *v, const char *s) {\n"
    "    if (__builtin_expect(v->len == v->cap, 0)) tas_vec_str_grow(v);\n"
    "    v->data[v->len++] = s ? s : \"\";\n"
    "}\n"
    "static inline const char *tas_vec_str_pop(TasVecStr *v) {\n"
    "    if (v->len == 0) { fprintf(stderr, \"StrVec.pop() on empty StrVec\\n\"); exit(1); }\n"
    "    return v->data[--v->len];\n"
    "}\n"
    "static inline void tas_vec_str_clear(TasVecStr *v) { v->len = 0; }\n"
    "static inline void tas_vec_str_free(TasVecStr *v) {\n"
    "    free(v->data); v->data = NULL; v->len = 0; v->cap = 0;\n"
    "}\n"
    "\n"
    "static inline TasVecU8 tas_vec_u8_new(size_t cap) {\n"
    "    TasVecU8 v = { NULL, 0, 0 };\n"
    "    if ((int64_t)cap > 0) { v.data = (uint8_t *)malloc(cap); if (!v.data) abort(); v.cap = cap; }\n"
    "    return v;\n"
    "}\n"
    "static inline TasVecU8 tas_vec_u8_clone(TasVecU8 src) {\n"
    "    TasVecU8 v = { NULL, src.len, src.len };\n"
    "    if (src.len > 0) {\n"
    "        v.data = (uint8_t *)malloc(src.len);\n"
    "        if (!v.data) abort();\n"
    "        memcpy(v.data, src.data, src.len);\n"
    "    }\n"
    "    return v;\n"
    "}\n"
    "static inline TasVecU8 tas_vec_u8_with_val(size_t n, uint8_t val) {\n"
    "    if ((int64_t)n <= 0) return (TasVecU8){ NULL, 0, 0 };\n"
    "    uint8_t *p = (uint8_t *)calloc(n, 1);\n"
    "    if (!p) abort();\n"
    "    _tas_hint_hugepage(p, n);\n"
    "    if (val != 0) memset(p, val, n);\n"
    "    return (TasVecU8){ p, n, n };\n"
    "}\n"
    "static __attribute__((noinline)) void tas_vec_u8_grow_to(TasVecU8 *v, size_t need) {\n"
    "    size_t nc = v->cap ? v->cap : 16u;\n"
    "    while (nc < need) {\n"
    "        if (nc >= SIZE_MAX / 2u) { nc = need; break; }\n"
    "        nc *= 2u;\n"
    "    }\n"
    "    uint8_t *nd = (uint8_t *)realloc(v->data, nc);\n"
    "    if (!nd) abort();\n"
    "    v->data = nd; v->cap = nc;\n"
    "}\n"
    "static inline void tas_vec_u8_reserve(TasVecU8 *v, size_t need) {\n"
    "    if (__builtin_expect(need > v->cap, 0)) tas_vec_u8_grow_to(v, need);\n"
    "}\n"
    "static inline void tas_vec_u8_push(TasVecU8 *v, int64_t x) {\n"
    "    if (__builtin_expect(v->len == v->cap, 0)) tas_vec_u8_grow_to(v, v->len + 1u);\n"
    "    v->data[v->len++] = (uint8_t)(x & 255);\n"
    "}\n"
    "static inline void tas_vec_u8_push_u32_le(TasVecU8 *v, int64_t x) {\n"
    "    tas_vec_u8_reserve(v, v->len + 4u);\n"
    "    uint32_t u = (uint32_t)(uint64_t)x;\n"
    "    v->data[v->len++] = (uint8_t)u;\n"
    "    v->data[v->len++] = (uint8_t)(u >> 8);\n"
    "    v->data[v->len++] = (uint8_t)(u >> 16);\n"
    "    v->data[v->len++] = (uint8_t)(u >> 24);\n"
    "}\n"
    "static inline void tas_vec_u8_push_u64_le(TasVecU8 *v, int64_t x) {\n"
    "    tas_vec_u8_reserve(v, v->len + 8u);\n"
    "    uint64_t u = (uint64_t)x;\n"
    "    for (int k = 0; k < 8; k++) v->data[v->len++] = (uint8_t)(u >> (k * 8));\n"
    "}\n"
    "static inline void tas_vec_u8_push_bytes(TasVecU8 *v, TasVecU8 other) {\n"
    "    if (other.len == 0 || !other.data) return;\n"
    "    size_t n = other.len;\n"
    "    bool alias = (other.data == v->data);\n"
    "    tas_vec_u8_reserve(v, v->len + n);\n"
    "    if (alias) memcpy(v->data + v->len, v->data, n);\n"
    "    else memcpy(v->data + v->len, other.data, n);\n"
    "    v->len += n;\n"
    "}\n"
    "static inline void tas_vec_u8_push_str(TasVecU8 *v, const char *s) {\n"
    "    if (!s || !s[0]) return;\n"
    "    size_t n = strlen(s);\n"
    "    tas_vec_u8_reserve(v, v->len + n);\n"
    "    memcpy(v->data + v->len, s, n);\n"
    "    v->len += n;\n"
    "}\n"
    "static inline void tas_vec_u8_set_u32_le(TasVecU8 *v, int64_t off, int64_t x) {\n"
    "    if (off < 0 || (size_t)off + 4u > v->len) {\n"
    "        fprintf(stderr, \"Bytes.set_u32_le(%\" PRId64 \") out of bounds (len=%zu)\\n\", off, v->len);\n"
    "        exit(1);\n"
    "    }\n"
    "    uint32_t u = (uint32_t)(uint64_t)x;\n"
    "    size_t o = (size_t)off;\n"
    "    v->data[o + 0] = (uint8_t)u;\n"
    "    v->data[o + 1] = (uint8_t)(u >> 8);\n"
    "    v->data[o + 2] = (uint8_t)(u >> 16);\n"
    "    v->data[o + 3] = (uint8_t)(u >> 24);\n"
    "}\n"
    "static inline void tas_vec_u8_set_u64_le(TasVecU8 *v, int64_t off, int64_t x) {\n"
    "    if (off < 0 || (size_t)off + 8u > v->len) {\n"
    "        fprintf(stderr, \"Bytes.set_u64_le(%\" PRId64 \") out of bounds (len=%zu)\\n\", off, v->len);\n"
    "        exit(1);\n"
    "    }\n"
    "    uint64_t u = (uint64_t)x;\n"
    "    size_t o = (size_t)off;\n"
    "    for (int k = 0; k < 8; k++) v->data[o + (size_t)k] = (uint8_t)(u >> (k * 8));\n"
    "}\n"
    "static inline void tas_vec_u8_free(TasVecU8 *v) {\n"
    "    free(v->data); v->data = NULL; v->len = 0; v->cap = 0;\n"
    "}\n"
    "\n"
    "/* Scoped bump arena for `with Arena.new()` */\n"
    "typedef struct TasRtChunk { struct TasRtChunk *next; size_t used, cap; unsigned char data[]; } TasRtChunk;\n"
    "typedef struct TasRtArena { struct TasRtArena *prev; TasRtChunk *head; } TasRtArena;\n"
    "static TasRtArena *g_tas_arena = NULL;\n"
    "static int64_t _tas_clock __attribute__((unused)) = 0;\n"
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
 * Modular Phase 2 Standard Library C11 Runtime Preambles (emitted on demand)
 *   - 100% general, Glitchless 1-core ARM64 hardware-accelerated kernels
 *   - Portable C11 scalar fallbacks under #else when intrinsics unavailable
 *   - Zero memory leaks under ASan/LSan, zero UB under UBSan
 * ============================================================================ */

static const char *TAS_C_STD_IO_PREAMBLE =
    "\n/* ---- std.io ---- */\n"
    "static __attribute__((unused)) TasVecU8 tas_io_read_file(const char *path) {\n"
    "#if defined(__linux__)\n"
    "    int fd = open(path, O_RDONLY);\n"
    "    if (fd < 0) { perror(path); exit(1); }\n"
    "    struct stat st;\n"
    "    if (fstat(fd, &st) != 0 || st.st_size < 0) { close(fd); exit(1); }\n"
    "    size_t ulen = (size_t)st.st_size;\n"
    "    uint8_t *buf = (uint8_t *)malloc(ulen + 32u);\n"
    "    if (!buf) { close(fd); exit(1); }\n"
    "    _tas_hint_hugepage(buf, ulen + 32u);\n"
    "    size_t off = 0;\n"
    "    while (off < ulen) {\n"
    "        ssize_t r = read(fd, buf + off, ulen - off);\n"
    "        if (r <= 0) { close(fd); free(buf); exit(1); }\n"
    "        off += (size_t)r;\n"
    "    }\n"
    "    close(fd);\n"
    "    memset(buf + ulen, 0, 32u);\n"
    "    return (TasVecU8){ buf, ulen, ulen + 32u };\n"
    "#else\n"
    "    FILE *f = fopen(path, \"rb\");\n"
    "    if (!f) { perror(path); exit(1); }\n"
    "    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); exit(1); }\n"
    "    long sz = ftell(f);\n"
    "    if (sz < 0) { fclose(f); exit(1); }\n"
    "    rewind(f);\n"
    "    size_t ulen = (size_t)sz;\n"
    "    uint8_t *buf = (uint8_t *)malloc(ulen + 32u);\n"
    "    if (!buf) { fclose(f); exit(1); }\n"
    "    size_t rd = ulen ? fread(buf, 1, ulen, f) : 0u;\n"
    "    fclose(f);\n"
    "    if (rd != ulen) { free(buf); exit(1); }\n"
    "    memset(buf + ulen, 0, 32u);\n"
    "    return (TasVecU8){ buf, ulen, ulen + 32u };\n"
    "#endif\n"
    "}\n"
    "static __attribute__((unused)) bool tas_io_file_exists(const char *path) {\n"
    "    if (!path || !path[0]) return false;\n"
    "#if defined(__linux__)\n"
    "    return access(path, R_OK) == 0;\n"
    "#else\n"
    "    FILE *f = fopen(path, \"rb\");\n"
    "    if (!f) return false;\n"
    "    fclose(f);\n"
    "    return true;\n"
    "#endif\n"
    "}\n"
    "static __attribute__((unused)) const char *tas_io_read_file_str(const char *path) {\n"
    "    TasVecU8 b = tas_io_read_file(path);\n"
    "    char *out = _tas_alloc_str(b.len + 1u);\n"
    "    if (b.len > 0 && b.data) memcpy(out, b.data, b.len);\n"
    "    out[b.len] = '\\0';\n"
    "    tas_vec_u8_free(&b);\n"
    "    return out;\n"
    "}\n"
    "static __attribute__((unused)) bool tas_io_write_bytes(const char *path, TasVecU8 b) {\n"
    "    if (!path || !path[0]) return false;\n"
    "    FILE *f = fopen(path, \"wb\");\n"
    "    if (!f) return false;\n"
    "    size_t w = (b.len > 0 && b.data) ? fwrite(b.data, 1, b.len, f) : 0u;\n"
    "    int rc = fclose(f);\n"
    "    return (w == b.len) && (rc == 0);\n"
    "}\n"
    "static __attribute__((unused)) bool tas_io_write_exec(const char *path, TasVecU8 b) {\n"
    "    if (!tas_io_write_bytes(path, b)) return false;\n"
    "#if defined(__linux__)\n"
    "    return chmod(path, 0755) == 0;\n"
    "#else\n"
    "    return true;\n"
    "#endif\n"
    "}\n";

static const char *TAS_C_STD_STRMAP_PREAMBLE =
    "\n/* ---- StrMap (str -> i64 open-addressing hash map) ---- */\n"
    "typedef struct { const char *key; int64_t val; uint8_t state; } TasStrMapSlot;\n"
    "typedef struct { TasStrMapSlot *slots; size_t cap; size_t len; } TasStrMap;\n"
    "static inline size_t _tas_strmap_hash(const char *s) {\n"
    "    uint64_t h = 14695981039346656037ULL;\n"
    "    if (s) { for (const unsigned char *p = (const unsigned char *)s; *p; p++) { h ^= (uint64_t)*p; h *= 1099511628211ULL; } }\n"
    "    return (size_t)h;\n"
    "}\n"
    "static void _tas_strmap_rehash(TasStrMap *m, size_t new_cap) {\n"
    "    size_t cap = 16u;\n"
    "    while (cap < new_cap) cap *= 2u;\n"
    "    TasStrMapSlot *ns = (TasStrMapSlot *)calloc(cap, sizeof(TasStrMapSlot));\n"
    "    if (!ns) abort();\n"
    "    size_t mask = cap - 1u;\n"
    "    for (size_t i = 0; i < m->cap; i++) {\n"
    "        if (m->slots[i].state == 1u) {\n"
    "            size_t idx = _tas_strmap_hash(m->slots[i].key) & mask;\n"
    "            while (ns[idx].state == 1u) idx = (idx + 1u) & mask;\n"
    "            ns[idx] = m->slots[i];\n"
    "        }\n"
    "    }\n"
    "    free(m->slots);\n"
    "    m->slots = ns; m->cap = cap;\n"
    "}\n"
    "static inline TasStrMap tas_strmap_new(void) { return (TasStrMap){ NULL, 0, 0 }; }\n"
    "static inline TasStrMap tas_strmap_with_capacity(int64_t cap) {\n"
    "    TasStrMap m = { NULL, 0, 0 };\n"
    "    if (cap > 0) _tas_strmap_rehash(&m, (size_t)cap * 2u);\n"
    "    return m;\n"
    "}\n"
    "static inline TasStrMap tas_strmap_clone(TasStrMap src) {\n"
    "    TasStrMap dst = { NULL, src.cap, src.len };\n"
    "    if (src.cap > 0 && src.slots) {\n"
    "        dst.slots = (TasStrMapSlot *)malloc(src.cap * sizeof(TasStrMapSlot));\n"
    "        if (!dst.slots) abort();\n"
    "        memcpy(dst.slots, src.slots, src.cap * sizeof(TasStrMapSlot));\n"
    "    }\n"
    "    return dst;\n"
    "}\n"
    "static inline void tas_strmap_free(TasStrMap *m) {\n"
    "    free(m->slots); m->slots = NULL; m->cap = 0; m->len = 0;\n"
    "}\n"
    "static inline void tas_strmap_insert(TasStrMap *m, const char *k, int64_t v) {\n"
    "    if (!k) k = \"\";\n"
    "    if (m->cap == 0 || (m->len + 1u) * 10u >= m->cap * 7u) {\n"
    "        _tas_strmap_rehash(m, m->cap ? m->cap * 2u : 16u);\n"
    "    }\n"
    "    size_t mask = m->cap - 1u;\n"
    "    size_t idx = _tas_strmap_hash(k) & mask;\n"
    "    for (;;) {\n"
    "        if (m->slots[idx].state == 0u) {\n"
    "            m->slots[idx].key = k; m->slots[idx].val = v; m->slots[idx].state = 1u;\n"
    "            m->len++;\n"
    "            return;\n"
    "        }\n"
    "        if (strcmp(m->slots[idx].key, k) == 0) { m->slots[idx].val = v; return; }\n"
    "        idx = (idx + 1u) & mask;\n"
    "    }\n"
    "}\n"
    "static inline bool tas_strmap_has(const TasStrMap *m, const char *k) {\n"
    "    if (!k) k = \"\";\n"
    "    if (m->cap == 0) return false;\n"
    "    size_t mask = m->cap - 1u;\n"
    "    size_t idx = _tas_strmap_hash(k) & mask;\n"
    "    for (;;) {\n"
    "        if (m->slots[idx].state == 0u) return false;\n"
    "        if (strcmp(m->slots[idx].key, k) == 0) return true;\n"
    "        idx = (idx + 1u) & mask;\n"
    "    }\n"
    "}\n"
    "static inline int64_t tas_strmap_get_or(const TasStrMap *m, const char *k, int64_t def) {\n"
    "    if (!k) k = \"\";\n"
    "    if (m->cap == 0) return def;\n"
    "    size_t mask = m->cap - 1u;\n"
    "    size_t idx = _tas_strmap_hash(k) & mask;\n"
    "    for (;;) {\n"
    "        if (m->slots[idx].state == 0u) return def;\n"
    "        if (strcmp(m->slots[idx].key, k) == 0) return m->slots[idx].val;\n"
    "        idx = (idx + 1u) & mask;\n"
    "    }\n"
    "}\n";

static const char *TAS_C_STD_CRC32C_PREAMBLE =
    "\n/* ---- std.hash.crc32c (8-way 512B ARM64 __crc32cd + pmull folding / scalar fallback) ---- */\n"
    "#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)\n"
    "#include <arm_acle.h>\n"
    "#if defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_NEON)\n"
    "#include <arm_neon.h>\n"
    "#endif\n"
    "static inline uint64_t _tas_crc_rd64(const uint8_t *p) { uint64_t w; memcpy(&w, p, 8u); return w; }\n"
    "static __attribute__((unused)) int64_t tas_crc32c(TasVecU8 b) {\n"
    "    if (!b.data || b.len == 0) return 0;\n"
    "    const uint8_t *p = b.data;\n"
    "    size_t len = b.len;\n"
    "    uint32_t crc = 0xFFFFFFFFu;\n"
    "    while (len > 0 && ((uintptr_t)p & 7u) != 0) {\n"
    "        crc = __crc32cb(crc, *p++);\n"
    "        len--;\n"
    "    }\n"
    "#if defined(__ARM_FEATURE_CRYPTO)\n"
    "    /* Precomputed Castagnoli (0x82F63B78) shift constants for m*512*8 - 33 bits (m=1..7) */\n"
    "    const uint32_t k1 = 0xdd7e3b0cu, k2 = 0x170076fau, k3 = 0x9ef68d35u;\n"
    "    const uint32_t k4 = 0xa51b6135u, k5 = 0x22c3799fu, k6 = 0x359674f7u, k7 = 0x96a1f19bu;\n"
    "    while (len >= 4096u) {\n"
    "        uint32_t c0 = crc, c1 = 0u, c2 = 0u, c3 = 0u, c4 = 0u, c5 = 0u, c6 = 0u, c7 = 0u;\n"
    "        const uint8_t *p0 = p,         *p1 = p + 512u,  *p2 = p + 1024u, *p3 = p + 1536u;\n"
    "        const uint8_t *p4 = p + 2048u, *p5 = p + 2560u, *p6 = p + 3072u, *p7 = p + 3584u;\n"
    "        for (size_t i = 0; i < 512u; i += 16u) {\n"
    "            c0 = __crc32cd(c0, _tas_crc_rd64(p0 + i));     c1 = __crc32cd(c1, _tas_crc_rd64(p1 + i));\n"
    "            c2 = __crc32cd(c2, _tas_crc_rd64(p2 + i));     c3 = __crc32cd(c3, _tas_crc_rd64(p3 + i));\n"
    "            c4 = __crc32cd(c4, _tas_crc_rd64(p4 + i));     c5 = __crc32cd(c5, _tas_crc_rd64(p5 + i));\n"
    "            c6 = __crc32cd(c6, _tas_crc_rd64(p6 + i));     c7 = __crc32cd(c7, _tas_crc_rd64(p7 + i));\n"
    "            c0 = __crc32cd(c0, _tas_crc_rd64(p0 + i + 8)); c1 = __crc32cd(c1, _tas_crc_rd64(p1 + i + 8));\n"
    "            c2 = __crc32cd(c2, _tas_crc_rd64(p2 + i + 8)); c3 = __crc32cd(c3, _tas_crc_rd64(p3 + i + 8));\n"
    "            c4 = __crc32cd(c4, _tas_crc_rd64(p4 + i + 8)); c5 = __crc32cd(c5, _tas_crc_rd64(p5 + i + 8));\n"
    "            c6 = __crc32cd(c6, _tas_crc_rd64(p6 + i + 8)); c7 = __crc32cd(c7, _tas_crc_rd64(p7 + i + 8));\n"
    "        }\n"
    "        uint64_t f = (uint64_t)vmull_p64((poly64_t)c0, (poly64_t)k7)\n"
    "                   ^ (uint64_t)vmull_p64((poly64_t)c1, (poly64_t)k6)\n"
    "                   ^ (uint64_t)vmull_p64((poly64_t)c2, (poly64_t)k5)\n"
    "                   ^ (uint64_t)vmull_p64((poly64_t)c3, (poly64_t)k4)\n"
    "                   ^ (uint64_t)vmull_p64((poly64_t)c4, (poly64_t)k3)\n"
    "                   ^ (uint64_t)vmull_p64((poly64_t)c5, (poly64_t)k2)\n"
    "                   ^ (uint64_t)vmull_p64((poly64_t)c6, (poly64_t)k1);\n"
    "        crc = __crc32cd(0u, f) ^ c7;\n"
    "        p += 4096u;\n"
    "        len -= 4096u;\n"
    "    }\n"
    "#endif\n"
    "    while (len >= 8u) {\n"
    "        crc = __crc32cd(crc, _tas_crc_rd64(p));\n"
    "        p += 8u; len -= 8u;\n"
    "    }\n"
    "    if (len >= 4u) { uint32_t w; memcpy(&w, p, 4u); crc = __crc32cw(crc, w); p += 4u; len -= 4u; }\n"
    "    if (len >= 2u) { uint16_t w; memcpy(&w, p, 2u); crc = __crc32ch(crc, w); p += 2u; len -= 2u; }\n"
    "    if (len >= 1u) { crc = __crc32cb(crc, *p); }\n"
    "    return (int64_t)(uint64_t)(crc ^ 0xFFFFFFFFu);\n"
    "}\n"
    "#else\n"
    "static __attribute__((unused)) int64_t tas_crc32c(TasVecU8 b) {\n"
    "    if (!b.data || b.len == 0) return 0;\n"
    "    static uint32_t tbl[256];\n"
    "    static bool inited = false;\n"
    "    if (!inited) {\n"
    "        for (uint32_t i = 0; i < 256u; i++) {\n"
    "            uint32_t c = i;\n"
    "            for (int k = 0; k < 8; k++) c = (c & 1u) ? ((c >> 1) ^ 0x82F63B78u) : (c >> 1);\n"
    "            tbl[i] = c;\n"
    "        }\n"
    "        inited = true;\n"
    "    }\n"
    "    uint32_t crc = 0xFFFFFFFFu;\n"
    "    for (size_t i = 0; i < b.len; i++) {\n"
    "        crc = tbl[(crc ^ b.data[i]) & 0xFFu] ^ (crc >> 8);\n"
    "    }\n"
    "    return (int64_t)(uint64_t)(crc ^ 0xFFFFFFFFu);\n"
    "}\n"
    "#endif\n";

static const char *TAS_C_STD_SHA256_PREAMBLE =
    "\n/* ---- std.crypto.sha256_hex / sha256_bytes (ARMv8 Crypto SHA2 / scalar FIPS 180-4 fallback) ---- */\n"
    "#if defined(__aarch64__) && defined(__ARM_FEATURE_SHA2)\n"
    "#include <arm_neon.h>\n"
    "#endif\n"
    "static const uint32_t _TAS_SHA256_K[64] = {\n"
    "    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,\n"
    "    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,\n"
    "    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,\n"
    "    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,\n"
    "    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,\n"
    "    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,\n"
    "    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,\n"
    "    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u\n"
    "};\n"
    "#if defined(__aarch64__) && defined(__ARM_FEATURE_SHA2)\n"
    "static void _tas_sha256_blocks(uint32_t state[8], const uint8_t *data, size_t nblocks) {\n"
    "    if (nblocks == 0) return;\n"
    "    uint32x4_t s0 = vld1q_u32(state), s1 = vld1q_u32(state + 4);\n"
    "    const uint32_t *K = _TAS_SHA256_K;\n"
    "    const uint32x4_t k0 = vld1q_u32(K + 0), k1 = vld1q_u32(K + 4);\n"
    "    const uint32x4_t k2 = vld1q_u32(K + 8), k3 = vld1q_u32(K + 12);\n"
    "    uint32x4_t m0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 0)));\n"
    "    uint32x4_t m1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 16)));\n"
    "    uint32x4_t m2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 32)));\n"
    "    uint32x4_t m3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 48)));\n"
    "    data += 64;\n"
    "    for (;;) {\n"
    "        if (nblocks > 4u) __builtin_prefetch(data + 256, 0, 1);\n"
    "        uint32x4_t abcd = s0, efgh = s1;\n"
    "        uint32x4_t t0 = vaddq_u32(m0, k0);\n"
    "        uint32x4_t t1 = vaddq_u32(m1, k1);\n"
    "        uint32x4_t t2 = vaddq_u32(m2, k2);\n"
    "        uint32x4_t t3 = vaddq_u32(m3, k3);\n"
    "        uint32x4_t old;\n"
    "#define _TAS_SHA_STEP(t, ma, mb, mc, md, kn) do { \\\n"
    "    ma = vsha256su0q_u32(ma, mb); \\\n"
    "    old = abcd; abcd = vsha256hq_u32(abcd, efgh, t); efgh = vsha256h2q_u32(efgh, old, t); \\\n"
    "    ma = vsha256su1q_u32(ma, mc, md); \\\n"
    "    t = vaddq_u32(ma, vld1q_u32(K + (kn))); \\\n"
    "} while (0)\n"
    "        _TAS_SHA_STEP(t0, m0, m1, m2, m3, 16); _TAS_SHA_STEP(t1, m1, m2, m3, m0, 20);\n"
    "        _TAS_SHA_STEP(t2, m2, m3, m0, m1, 24); _TAS_SHA_STEP(t3, m3, m0, m1, m2, 28);\n"
    "        _TAS_SHA_STEP(t0, m0, m1, m2, m3, 32); _TAS_SHA_STEP(t1, m1, m2, m3, m0, 36);\n"
    "        _TAS_SHA_STEP(t2, m2, m3, m0, m1, 40); _TAS_SHA_STEP(t3, m3, m0, m1, m2, 44);\n"
    "        _TAS_SHA_STEP(t0, m0, m1, m2, m3, 48); _TAS_SHA_STEP(t1, m1, m2, m3, m0, 52);\n"
    "        _TAS_SHA_STEP(t2, m2, m3, m0, m1, 56); _TAS_SHA_STEP(t3, m3, m0, m1, m2, 60);\n"
    "#undef _TAS_SHA_STEP\n"
    "        nblocks--;\n"
    "        if (__builtin_expect(nblocks > 0, 1)) {\n"
    "            m0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 0)));\n"
    "            old = abcd; abcd = vsha256hq_u32(abcd, efgh, t0); efgh = vsha256h2q_u32(efgh, old, t0);\n"
    "            m1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 16)));\n"
    "            old = abcd; abcd = vsha256hq_u32(abcd, efgh, t1); efgh = vsha256h2q_u32(efgh, old, t1);\n"
    "            m2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 32)));\n"
    "            old = abcd; abcd = vsha256hq_u32(abcd, efgh, t2); efgh = vsha256h2q_u32(efgh, old, t2);\n"
    "            m3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 48)));\n"
    "            old = abcd; abcd = vsha256hq_u32(abcd, efgh, t3); efgh = vsha256h2q_u32(efgh, old, t3);\n"
    "            data += 64;\n"
    "            s0 = vaddq_u32(s0, abcd); s1 = vaddq_u32(s1, efgh);\n"
    "        } else {\n"
    "            old = abcd; abcd = vsha256hq_u32(abcd, efgh, t0); efgh = vsha256h2q_u32(efgh, old, t0);\n"
    "            old = abcd; abcd = vsha256hq_u32(abcd, efgh, t1); efgh = vsha256h2q_u32(efgh, old, t1);\n"
    "            old = abcd; abcd = vsha256hq_u32(abcd, efgh, t2); efgh = vsha256h2q_u32(efgh, old, t2);\n"
    "            old = abcd; abcd = vsha256hq_u32(abcd, efgh, t3); efgh = vsha256h2q_u32(efgh, old, t3);\n"
    "            s0 = vaddq_u32(s0, abcd); s1 = vaddq_u32(s1, efgh);\n"
    "            break;\n"
    "        }\n"
    "    }\n"
    "    vst1q_u32(state, s0); vst1q_u32(state + 4, s1);\n"
    "}\n"
    "#else\n"
    "static inline uint32_t _tas_rotr32(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }\n"
    "static void _tas_sha256_blocks(uint32_t st[8], const uint8_t *data, size_t nblocks) {\n"
    "    while (nblocks--) {\n"
    "        uint32_t w[64];\n"
    "        for (int i = 0; i < 16; i++) {\n"
    "            w[i] = ((uint32_t)data[i*4] << 24) | ((uint32_t)data[i*4+1] << 16) |\n"
    "                   ((uint32_t)data[i*4+2] << 8) | (uint32_t)data[i*4+3];\n"
    "        }\n"
    "        data += 64;\n"
    "        for (int i = 16; i < 64; i++) {\n"
    "            uint32_t s0 = _tas_rotr32(w[i-15], 7) ^ _tas_rotr32(w[i-15], 18) ^ (w[i-15] >> 3);\n"
    "            uint32_t s1 = _tas_rotr32(w[i-2], 17) ^ _tas_rotr32(w[i-2], 19) ^ (w[i-2] >> 10);\n"
    "            w[i] = w[i-16] + s0 + w[i-7] + s1;\n"
    "        }\n"
    "        uint32_t a=st[0],b=st[1],c=st[2],d=st[3],e=st[4],f=st[5],g=st[6],h=st[7];\n"
    "        for (int i = 0; i < 64; i++) {\n"
    "            uint32_t S1 = _tas_rotr32(e, 6) ^ _tas_rotr32(e, 11) ^ _tas_rotr32(e, 25);\n"
    "            uint32_t ch = (e & f) ^ ((~e) & g);\n"
    "            uint32_t t1 = h + S1 + ch + _TAS_SHA256_K[i] + w[i];\n"
    "            uint32_t S0 = _tas_rotr32(a, 2) ^ _tas_rotr32(a, 13) ^ _tas_rotr32(a, 22);\n"
    "            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);\n"
    "            uint32_t t2 = S0 + maj;\n"
    "            h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;\n"
    "        }\n"
    "        st[0]+=a; st[1]+=b; st[2]+=c; st[3]+=d; st[4]+=e; st[5]+=f; st[6]+=g; st[7]+=h;\n"
    "    }\n"
    "}\n"
    "#endif\n"
    "static void _tas_sha256_digest(TasVecU8 b, uint8_t out[32]) {\n"
    "    uint32_t st[8] = {\n"
    "        0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,\n"
    "        0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u\n"
    "    };\n"
    "    size_t full = b.len >> 6;\n"
    "    if (full) _tas_sha256_blocks(st, b.data, full);\n"
    "    uint8_t tail[128];\n"
    "    size_t rem = b.len & 63u;\n"
    "    if (rem) memcpy(tail, b.data + (full << 6), rem);\n"
    "    tail[rem++] = 0x80u;\n"
    "    size_t pblk = (rem > 56u) ? 2u : 1u;\n"
    "    size_t tlen = pblk * 64u;\n"
    "    memset(tail + rem, 0, tlen - 8u - rem);\n"
    "    uint64_t bits = (uint64_t)b.len * 8ULL;\n"
    "    for (int i = 0; i < 8; i++) tail[tlen - 1 - i] = (uint8_t)(bits >> (i * 8));\n"
    "    _tas_sha256_blocks(st, tail, pblk);\n"
    "    for (int i = 0; i < 32; i++) out[i] = (uint8_t)(st[i/4] >> (24 - 8*(i%4)));\n"
    "}\n"
    "static __attribute__((unused)) void tas_sha256_into(TasVecU8 src, TasVecU8 dst) {\n"
    "    if (dst.len != 32 || !dst.data) { fprintf(stderr, \"tas: index out of bounds\\n\"); exit(1); }\n"
    "    _tas_sha256_digest(src, dst.data);\n"
    "}\n"
    "static __attribute__((unused)) TasVecU8 tas_sha256_bytes(TasVecU8 b) {\n"
    "    TasVecU8 out = tas_vec_u8_new(32);\n"
    "    _tas_sha256_digest(b, out.data);\n"
    "    out.len = 32;\n"
    "    return out;\n"
    "}\n"
    "static __attribute__((unused)) const char *tas_sha256_hex(TasVecU8 b) {\n"
    "    uint8_t digest[32];\n"
    "    _tas_sha256_digest(b, digest);\n"
    "    static const char HEX[16] = \"0123456789abcdef\";\n"
    "    char *out = _tas_alloc_str(65u);\n"
    "    for (int i = 0; i < 32; i++) {\n"
    "        out[2*i] = HEX[digest[i] >> 4];\n"
    "        out[2*i+1] = HEX[digest[i] & 15u];\n"
    "    }\n"
    "    out[64] = '\\0';\n"
    "    return out;\n"
    "}\n";

static const char *TAS_C_STD_BASE64_PREAMBLE =
    "\n/* ---- std.encoding.base64 (ARM64 NEON 1-reg TBL vld3/vst4 + vld4/vst3, strict RFC 4648) ---- */\n"
    "#if defined(__aarch64__) && defined(__ARM_NEON)\n"
    "#include <arm_neon.h>\n"
    "static inline uint8x16_t _tas_b64_enc_map1(uint8x16_t x, uint8x16_t v51, uint8x16_t v26, int8x16_t off_lut) {\n"
    "    uint8x16_t idx = vsubq_u8(vqsubq_u8(x, v51), vcgeq_u8(x, v26));\n"
    "    return vreinterpretq_u8_s8(vaddq_s8(vreinterpretq_s8_u8(x), vqtbl1q_s8(off_lut, idx)));\n"
    "}\n"
    "static inline uint8x16_t _tas_b64_dec_map1(uint8x16_t v, uint8x16_t lo_lut, uint8x16_t hi_lut,\n"
    "                                           int8x16_t roll_lut, uint8x16_t v0f, uint8x16_t v2f, uint8x16_t *err_acc) {\n"
    "    uint8x16_t hi = vshrq_n_u8(v, 4);\n"
    "    uint8x16_t lo = vandq_u8(v, v0f);\n"
    "    *err_acc = vorrq_u8(*err_acc, vandq_u8(vqtbl1q_u8(lo_lut, lo), vqtbl1q_u8(hi_lut, hi)));\n"
    "    uint8x16_t idx = vaddq_u8(hi, vceqq_u8(v, v2f));\n"
    "    return vreinterpretq_u8_s8(vaddq_s8(vreinterpretq_s8_u8(v), vqtbl1q_s8(roll_lut, idx)));\n"
    "}\n"
    "#endif\n"
    "static const char _TAS_B64_ENC[65] = \"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/\";\n"
    "static const int8_t _TAS_B64_DEC[256] = {\n"
    "    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,\n"
    "    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,\n"
    "    -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,\n"
    "    -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,\n"
    "    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,\n"
    "    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,\n"
    "    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,\n"
    "    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1\n"
    "};\n"
    "static __attribute__((unused)) TasVecU8 tas_base64_encode(TasVecU8 b) {\n"
    "    size_t len = b.len;\n"
    "    if (!b.data || len == 0) return (TasVecU8){ NULL, 0, 0 };\n"
    "    if (len > (SIZE_MAX - 64u) / 4u * 3u) abort();\n"
    "    size_t olen = ((len + 2u) / 3u) * 4u;\n"
    "    uint8_t *dst = (uint8_t *)malloc(olen + 32u);\n"
    "    if (!dst) abort();\n"
    "    _tas_hint_hugepage(dst, olen + 32u);\n"
    "    const uint8_t *src = b.data;\n"
    "    size_t i = 0, j = 0;\n"
    "#if defined(__aarch64__) && defined(__ARM_NEON)\n"
    "    static const int8_t OFF[16] = { 65, 71, -4,-4,-4,-4,-4,-4,-4,-4,-4,-4, -19, -16, 0, 0 };\n"
    "    const int8x16_t off_lut = vld1q_s8(OFF);\n"
    "    const uint8x16_t v51 = vdupq_n_u8(51u), v26 = vdupq_n_u8(26u), m3f = vdupq_n_u8(0x3Fu);\n"
    "    while (i + 48u <= len) {\n"
    "        uint8x16x3_t in = vld3q_u8(src + i);\n"
    "        uint8x16_t e0 = vshrq_n_u8(in.val[0], 2);\n"
    "        uint8x16_t e1 = vandq_u8(vorrq_u8(vshlq_n_u8(in.val[0], 4), vshrq_n_u8(in.val[1], 4)), m3f);\n"
    "        uint8x16_t e2 = vandq_u8(vorrq_u8(vshlq_n_u8(in.val[1], 2), vshrq_n_u8(in.val[2], 6)), m3f);\n"
    "        uint8x16_t e3 = vandq_u8(in.val[2], m3f);\n"
    "        uint8x16x4_t out;\n"
    "        out.val[0] = _tas_b64_enc_map1(e0, v51, v26, off_lut);\n"
    "        out.val[1] = _tas_b64_enc_map1(e1, v51, v26, off_lut);\n"
    "        out.val[2] = _tas_b64_enc_map1(e2, v51, v26, off_lut);\n"
    "        out.val[3] = _tas_b64_enc_map1(e3, v51, v26, off_lut);\n"
    "        vst4q_u8(dst + j, out);\n"
    "        i += 48u; j += 64u;\n"
    "    }\n"
    "#endif\n"
    "    while (i + 3u <= len) {\n"
    "        uint32_t v = ((uint32_t)src[i] << 16) | ((uint32_t)src[i+1] << 8) | src[i+2];\n"
    "        dst[j++] = (uint8_t)_TAS_B64_ENC[(v >> 18) & 63u];\n"
    "        dst[j++] = (uint8_t)_TAS_B64_ENC[(v >> 12) & 63u];\n"
    "        dst[j++] = (uint8_t)_TAS_B64_ENC[(v >>  6) & 63u];\n"
    "        dst[j++] = (uint8_t)_TAS_B64_ENC[v & 63u];\n"
    "        i += 3u;\n"
    "    }\n"
    "    if (i < len) {\n"
    "        uint32_t v = (uint32_t)src[i] << 16;\n"
    "        if (i + 1u < len) v |= (uint32_t)src[i+1] << 8;\n"
    "        dst[j++] = (uint8_t)_TAS_B64_ENC[(v >> 18) & 63u];\n"
    "        dst[j++] = (uint8_t)_TAS_B64_ENC[(v >> 12) & 63u];\n"
    "        dst[j++] = (i + 1u < len) ? (uint8_t)_TAS_B64_ENC[(v >> 6) & 63u] : (uint8_t)'=';\n"
    "        dst[j++] = (uint8_t)'=';\n"
    "    }\n"
    "    return (TasVecU8){ dst, j, olen + 32u };\n"
    "}\n"
    "static __attribute__((unused)) TasVecU8 tas_base64_decode(TasVecU8 b) {\n"
    "    size_t len = b.len;\n"
    "    if (!b.data || len == 0) return (TasVecU8){ NULL, 0, 0 };\n"
    "    if ((len & 3u) != 0) return (TasVecU8){ NULL, 0, 0 };\n"
    "    const uint8_t *src = b.data;\n"
    "    size_t pad = 0;\n"
    "    if (src[len - 1u] == '=') {\n"
    "        pad = 1u;\n"
    "        if (len >= 2u && src[len - 2u] == '=') pad = 2u;\n"
    "    } else if (len >= 2u && src[len - 2u] == '=') {\n"
    "        return (TasVecU8){ NULL, 0, 0 };\n"
    "    }\n"
    "    size_t olen = (len / 4u) * 3u - pad;\n"
    "    uint8_t *dst = (uint8_t *)malloc(olen + 32u);\n"
    "    if (!dst) abort();\n"
    "    _tas_hint_hugepage(dst, olen + 32u);\n"
    "    size_t full_end = pad ? (len - 4u) : len;\n"
    "    size_t i = 0, j = 0;\n"
    "#if defined(__aarch64__) && defined(__ARM_NEON)\n"
    "    static const uint8_t LO_LUT[16] = {\n"
    "        0x15,0x11,0x11,0x11,0x11,0x11,0x11,0x11, 0x11,0x11,0x13,0x1A,0x1B,0x1B,0x1B,0x1A };\n"
    "    static const uint8_t HI_LUT[16] = {\n"
    "        0x10,0x10,0x01,0x02,0x04,0x08,0x04,0x08, 0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10 };\n"
    "    static const int8_t ROLL_LUT[16] = { 0,16,19,4,-65,-65,-71,-71, 0,0,0,0,0,0,0,0 };\n"
    "    const uint8x16_t lo_lut = vld1q_u8(LO_LUT), hi_lut = vld1q_u8(HI_LUT);\n"
    "    const int8x16_t roll_lut = vld1q_s8(ROLL_LUT);\n"
    "    const uint8x16_t v0f = vdupq_n_u8(0x0Fu), v2f = vdupq_n_u8(0x2Fu);\n"
    "    uint8x16_t err_acc = vdupq_n_u8(0);\n"
    "    while (i + 256u <= full_end) {\n"
    "        for (int k = 0; k < 4; k++) {\n"
    "            uint8x16x4_t c4 = vld4q_u8(src + i);\n"
    "            uint8x16_t d0 = _tas_b64_dec_map1(c4.val[0], lo_lut, hi_lut, roll_lut, v0f, v2f, &err_acc);\n"
    "            uint8x16_t d1 = _tas_b64_dec_map1(c4.val[1], lo_lut, hi_lut, roll_lut, v0f, v2f, &err_acc);\n"
    "            uint8x16_t d2 = _tas_b64_dec_map1(c4.val[2], lo_lut, hi_lut, roll_lut, v0f, v2f, &err_acc);\n"
    "            uint8x16_t d3 = _tas_b64_dec_map1(c4.val[3], lo_lut, hi_lut, roll_lut, v0f, v2f, &err_acc);\n"
    "            uint8x16x3_t out3 = {{\n"
    "                vorrq_u8(vshlq_n_u8(d0, 2), vshrq_n_u8(d1, 4)),\n"
    "                vorrq_u8(vshlq_n_u8(d1, 4), vshrq_n_u8(d2, 2)),\n"
    "                vorrq_u8(vshlq_n_u8(d2, 6), d3)\n"
    "            }};\n"
    "            vst3q_u8(dst + j, out3);\n"
    "            i += 64u; j += 48u;\n"
    "        }\n"
    "        if (__builtin_expect(vmaxvq_u8(err_acc) != 0, 0)) { free(dst); return (TasVecU8){ NULL, 0, 0 }; }\n"
    "    }\n"
    "    while (i + 64u <= full_end) {\n"
    "        uint8x16x4_t c4 = vld4q_u8(src + i);\n"
    "        uint8x16_t d0 = _tas_b64_dec_map1(c4.val[0], lo_lut, hi_lut, roll_lut, v0f, v2f, &err_acc);\n"
    "        uint8x16_t d1 = _tas_b64_dec_map1(c4.val[1], lo_lut, hi_lut, roll_lut, v0f, v2f, &err_acc);\n"
    "        uint8x16_t d2 = _tas_b64_dec_map1(c4.val[2], lo_lut, hi_lut, roll_lut, v0f, v2f, &err_acc);\n"
    "        uint8x16_t d3 = _tas_b64_dec_map1(c4.val[3], lo_lut, hi_lut, roll_lut, v0f, v2f, &err_acc);\n"
    "        uint8x16x3_t out3 = {{\n"
    "            vorrq_u8(vshlq_n_u8(d0, 2), vshrq_n_u8(d1, 4)),\n"
    "            vorrq_u8(vshlq_n_u8(d1, 4), vshrq_n_u8(d2, 2)),\n"
    "            vorrq_u8(vshlq_n_u8(d2, 6), d3)\n"
    "        }};\n"
    "        vst3q_u8(dst + j, out3);\n"
    "        i += 64u; j += 48u;\n"
    "    }\n"
    "    if (__builtin_expect(vmaxvq_u8(err_acc) != 0, 0)) { free(dst); return (TasVecU8){ NULL, 0, 0 }; }\n"
    "#endif\n"
    "    for (; i < full_end; i += 4u) {\n"
    "        int8_t a=_TAS_B64_DEC[src[i]], b1=_TAS_B64_DEC[src[i+1]], c=_TAS_B64_DEC[src[i+2]], d=_TAS_B64_DEC[src[i+3]];\n"
    "        if ((a | b1 | c | d) < 0) { free(dst); return (TasVecU8){ NULL, 0, 0 }; }\n"
    "        uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b1 << 12) | ((uint32_t)c << 6) | (uint32_t)d;\n"
    "        dst[j++] = (uint8_t)(v >> 16); dst[j++] = (uint8_t)(v >> 8); dst[j++] = (uint8_t)v;\n"
    "    }\n"
    "    if (pad) {\n"
    "        int8_t a = _TAS_B64_DEC[src[full_end]], b1 = _TAS_B64_DEC[src[full_end + 1u]];\n"
    "        if ((a | b1) < 0) { free(dst); return (TasVecU8){ NULL, 0, 0 }; }\n"
    "        if (pad == 2u) {\n"
    "            if ((b1 & 0x0F) != 0) { free(dst); return (TasVecU8){ NULL, 0, 0 }; }\n"
    "            uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b1 << 12);\n"
    "            dst[j++] = (uint8_t)(v >> 16);\n"
    "        } else {\n"
    "            int8_t c = _TAS_B64_DEC[src[full_end + 2u]];\n"
    "            if (c < 0 || (c & 0x03) != 0) { free(dst); return (TasVecU8){ NULL, 0, 0 }; }\n"
    "            uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b1 << 12) | ((uint32_t)c << 6);\n"
    "            dst[j++] = (uint8_t)(v >> 16); dst[j++] = (uint8_t)(v >> 8);\n"
    "        }\n"
    "    }\n"
    "    return (TasVecU8){ dst, j, olen + 32u };\n"
    "}\n";

static const char *TAS_C_STD_SORT_PREAMBLE =
    "\n/* ---- std.sort.i64 (L1 IPS4o 7+12+12 + general 64-bit signed MSD/LSD, zero full-array sign flip) ---- */\n"
    "static void _tas_isort_i64(int64_t *a, size_t n) {\n"
    "    for (size_t i = 1; i < n; i++) {\n"
    "        int64_t x = a[i]; size_t j = i;\n"
    "        while (j > 0 && a[j - 1] > x) { a[j] = a[j - 1]; j--; }\n"
    "        a[j] = x;\n"
    "    }\n"
    "}\n"
    "static void _tas_lsd_12_12(int64_t *a, size_t n, int64_t *tmp) {\n"
    "    if (n <= 32u) { _tas_isort_i64(a, n); return; }\n"
    "    uint32_t c0[4096], c1[4096];\n"
    "    memset(c0, 0, sizeof(c0)); memset(c1, 0, sizeof(c1));\n"
    "    for (size_t i = 0; i < n; i++) {\n"
    "        uint64_t u = (uint64_t)a[i];\n"
    "        c0[u & 4095u]++;\n"
    "        c1[(u >> 12) & 4095u]++;\n"
    "    }\n"
    "    uint32_t p0 = 0, p1 = 0;\n"
    "    for (int k = 0; k < 4096; k++) {\n"
    "        uint32_t t0 = c0[k]; c0[k] = p0; p0 += t0;\n"
    "        uint32_t t1 = c1[k]; c1[k] = p1; p1 += t1;\n"
    "    }\n"
    "    for (size_t i = 0; i < n; i++) {\n"
    "        int64_t x = a[i];\n"
    "        tmp[c0[(uint64_t)x & 4095u]++] = x;\n"
    "    }\n"
    "    for (size_t i = 0; i < n; i++) {\n"
    "        int64_t x = tmp[i];\n"
    "        a[c1[((uint64_t)x >> 12) & 4095u]++] = x;\n"
    "    }\n"
    "}\n"
    "static void _tas_lsd_i64(int64_t *a, int64_t *tmp, size_t n, int max_byte) {\n"
    "    if (n <= 32u) { _tas_isort_i64(a, n); return; }\n"
    "    uint64_t f = (uint64_t)a[0], diff = 0;\n"
    "    for (size_t i = 1; i < n; i++) diff |= ((uint64_t)a[i] ^ f);\n"
    "    if (diff == 0) return;\n"
    "    if (max_byte <= 2 && (diff >> 24) == 0) { _tas_lsd_12_12(a, n, tmp); return; }\n"
    "    int64_t *src = a, *dst = tmp;\n"
    "    for (int b = 0; b <= max_byte; b++) {\n"
    "        unsigned sh = (unsigned)(b * 8);\n"
    "        if (((diff >> sh) & 0xFFu) == 0) continue;\n"
    "        unsigned xorm = (b == 7) ? 0x80u : 0u;\n"
    "        uint32_t cnt[256] = {0};\n"
    "        for (size_t i = 0; i < n; i++) cnt[(((uint64_t)src[i] >> sh) & 0xFFu) ^ xorm]++;\n"
    "        uint32_t pos = 0;\n"
    "        for (int k = 0; k < 256; k++) { uint32_t c = cnt[k]; cnt[k] = pos; pos += c; }\n"
    "        for (size_t i = 0; i < n; i++) {\n"
    "            int64_t v = src[i];\n"
    "            dst[cnt[(((uint64_t)v >> sh) & 0xFFu) ^ xorm]++] = v;\n"
    "        }\n"
    "        int64_t *sw = src; src = dst; dst = sw;\n"
    "    }\n"
    "    if (src != a) memcpy(a, src, n * sizeof(int64_t));\n"
    "}\n"
    "static void _tas_msd_i64(int64_t *a, size_t n, int byte_idx, int64_t *scratch, size_t scratch_cap) {\n"
    "    while (byte_idx >= 0) {\n"
    "        if (n <= 32u) { _tas_isort_i64(a, n); return; }\n"
    "        if (n <= scratch_cap) { _tas_lsd_i64(a, scratch, n, byte_idx); return; }\n"
    "        unsigned sh = (unsigned)(byte_idx * 8);\n"
    "        unsigned xorm = (byte_idx == 7) ? 0x80u : 0u;\n"
    "        size_t cnt[256] = {0};\n"
    "        for (size_t i = 0; i < n; i++) cnt[(((uint64_t)a[i] >> sh) & 0xFFu) ^ xorm]++;\n"
    "        int non_empty = 0;\n"
    "        for (int k = 0; k < 256; k++) if (cnt[k]) non_empty++;\n"
    "        if (non_empty <= 1) { byte_idx--; continue; }\n"
    "        size_t off[256], cur[256], end[256];\n"
    "        size_t p = 0;\n"
    "        for (int k = 0; k < 256; k++) { off[k] = p; cur[k] = p; p += cnt[k]; end[k] = p; }\n"
    "        for (int k = 0; k < 256; k++) {\n"
    "            while (cur[k] < end[k]) {\n"
    "                int64_t v = a[cur[k]];\n"
    "                unsigned b = (unsigned)((((uint64_t)v >> sh) & 0xFFu) ^ xorm);\n"
    "                if ((int)b == k) { cur[k]++; }\n"
    "                else {\n"
    "                    while ((int)b != k) {\n"
    "                        int64_t t = a[cur[b]];\n"
    "                        a[cur[b]++] = v;\n"
    "                        v = t;\n"
    "                        b = (unsigned)((((uint64_t)v >> sh) & 0xFFu) ^ xorm);\n"
    "                    }\n"
    "                    a[cur[k]++] = v;\n"
    "                }\n"
    "            }\n"
    "        }\n"
    "        if (byte_idx > 0) {\n"
    "            for (int k = 0; k < 256; k++) {\n"
    "                if (cnt[k] > 1u) _tas_msd_i64(a + off[k], cnt[k], byte_idx - 1, scratch, scratch_cap);\n"
    "            }\n"
    "        }\n"
    "        return;\n"
    "    }\n"
    "}\n"
    "/* L1-resident 128-way IPS4o (buf[128][32] = 32 KiB) + 2-pass 12+12 LSD for <=31 varying bits */\n"
    "static void _tas_ips4o_128_31bit(int64_t *a, size_t n) {\n"
    "    int64_t buf[128][32];\n"
    "    uint8_t bcnt[128]; memset(bcnt, 0, sizeof(bcnt));\n"
    "    uint32_t out_blk_cnt[128]; memset(out_blk_cnt, 0, sizeof(out_blk_cnt));\n"
    "    size_t max_blks = n >> 5;\n"
    "    uint8_t *owner = (uint8_t *)malloc(max_blks ? max_blks : 1u);\n"
    "    if (!owner) abort();\n"
    "    size_t wblk = 0;\n"
    "    for (size_t i = 0; i < n; i++) {\n"
    "        int64_t x = a[i];\n"
    "        uint8_t d = (uint8_t)(((uint64_t)x >> 24) & 0x7Fu);\n"
    "        uint8_t c = bcnt[d];\n"
    "        buf[d][c++] = x;\n"
    "        if (__builtin_expect(c == 32, 0)) {\n"
    "            memcpy(a + (wblk << 5), buf[d], 32u * sizeof(int64_t));\n"
    "            owner[wblk++] = d;\n"
    "            out_blk_cnt[d]++;\n"
    "            c = 0;\n"
    "        }\n"
    "        bcnt[d] = c;\n"
    "    }\n"
    "    size_t bstart[128], bend[128], bcur[128], boff = 0;\n"
    "    for (int d = 0; d < 128; d++) { bstart[d] = bcur[d] = boff; boff += out_blk_cnt[d]; bend[d] = boff; }\n"
    "    int64_t ba[32], bb[32];\n"
    "    for (int d = 0; d < 128; d++) {\n"
    "        while (bcur[d] < bend[d]) {\n"
    "            size_t pos = bcur[d];\n"
    "            uint8_t dst = owner[pos];\n"
    "            if (dst == (uint8_t)d) { bcur[d]++; continue; }\n"
    "            int64_t *cp = ba, *np = bb;\n"
    "            memcpy(cp, a + (pos << 5), 32u * sizeof(int64_t));\n"
    "            do {\n"
    "                size_t tgt = bcur[dst]++;\n"
    "                uint8_t ndst = owner[tgt];\n"
    "                memcpy(np, a + (tgt << 5), 32u * sizeof(int64_t));\n"
    "                memcpy(a + (tgt << 5), cp, 32u * sizeof(int64_t));\n"
    "                owner[tgt] = dst;\n"
    "                int64_t *sw = cp; cp = np; np = sw;\n"
    "                dst = ndst;\n"
    "            } while (dst != (uint8_t)d);\n"
    "            memcpy(a + (pos << 5), cp, 32u * sizeof(int64_t));\n"
    "            owner[pos] = (uint8_t)d;\n"
    "            bcur[d]++;\n"
    "        }\n"
    "    }\n"
    "    free(owner);\n"
    "    size_t fstart[128], fcnt[128], foff = 0, max_b = 0;\n"
    "    for (int d = 0; d < 128; d++) {\n"
    "        fstart[d] = foff;\n"
    "        fcnt[d] = ((size_t)out_blk_cnt[d] << 5) + (size_t)bcnt[d];\n"
    "        if (fcnt[d] > max_b) max_b = fcnt[d];\n"
    "        foff += fcnt[d];\n"
    "    }\n"
    "    for (int d = 127; d >= 0; d--) {\n"
    "        size_t full = (size_t)out_blk_cnt[d] << 5;\n"
    "        size_t soff = bstart[d] << 5;\n"
    "        if (full && fstart[d] != soff) memmove(a + fstart[d], a + soff, full * sizeof(int64_t));\n"
    "        if (bcnt[d]) memcpy(a + fstart[d] + full, buf[d], (size_t)bcnt[d] * sizeof(int64_t));\n"
    "    }\n"
    "    size_t scap = max_b < 65536u ? max_b : 65536u;\n"
    "    int64_t *scratch = (int64_t *)malloc((scap ? scap : 1u) * sizeof(int64_t));\n"
    "    if (!scratch) abort();\n"
    "    for (int d = 0; d < 128; d++) {\n"
    "        size_t sz = fcnt[d];\n"
    "        if (sz <= 1u) continue;\n"
    "        if (sz <= 65536u) _tas_lsd_12_12(a + fstart[d], sz, scratch);\n"
    "        else _tas_msd_i64(a + fstart[d], sz, 2, scratch, scap);\n"
    "    }\n"
    "    free(scratch);\n"
    "}\n"
    "static __attribute__((unused)) void tas_sort_i64(TasVecI64 *v) {\n"
    "    if (!v || !v->data || v->len <= 1u) return;\n"
    "    size_t n = v->len;\n"
    "    int64_t *a = v->data;\n"
    "    if (n <= 32u) { _tas_isort_i64(a, n); return; }\n"
    "    uint64_t first = (uint64_t)a[0], diff = 0;\n"
    "    bool sorted = true;\n"
    "    for (size_t i = 1; i < n; i++) {\n"
    "        if (a[i] < a[i - 1]) sorted = false;\n"
    "        diff |= ((uint64_t)a[i] ^ first);\n"
    "    }\n"
    "    if (sorted || diff == 0) return;\n"
    "    if ((diff >> 31) == 0 && n > 65536u) {\n"
    "        _tas_ips4o_128_31bit(a, n);\n"
    "        return;\n"
    "    }\n"
    "    int top_byte = 7;\n"
    "    while (top_byte > 0 && ((diff >> (top_byte * 8)) & 0xFFu) == 0) top_byte--;\n"
    "    size_t scap = n < 65536u ? n : 65536u;\n"
    "    int64_t *scratch = (int64_t *)malloc(scap * sizeof(int64_t));\n"
    "    if (!scratch) abort();\n"
    "    _tas_msd_i64(a, n, top_byte, scratch, scap);\n"
    "    free(scratch);\n"
    "}\n";

static const char *TAS_C_STD_HASHMAP_PREAMBLE =
    "\n/* ---- HashMap (16-byte NEON SwissTable, compact 17B/slot non-pow2 groups) ---- */\n"
    "#if defined(__aarch64__) && defined(__ARM_NEON)\n"
    "#include <arm_neon.h>\n"
    "#endif\n"
    "typedef struct { int64_t key; int64_t val; } _TasMapSlot;\n"
    "typedef struct {\n"
    "    uint8_t     *ctrl;\n"
    "    _TasMapSlot *slots;\n"
    "    size_t       num_groups;\n"
    "    size_t       len;\n"
    "    size_t       growth_left;\n"
    "} TasHashMap;\n"
    "static inline uint64_t _tas_map_hash(int64_t k) {\n"
    "    uint64_t h = (uint64_t)k * 0x9E3779B97F4A7C15ULL;\n"
    "    h ^= h >> 30;\n"
    "    h *= 0xBF58476D1CE4E5B9ULL;\n"
    "    h ^= h >> 27;\n"
    "    return h;\n"
    "}\n"
    "static inline size_t _tas_map_group_idx(uint64_t h, size_t ng) {\n"
    "    return (size_t)(((uint64_t)(uint32_t)(h >> 32) * (uint64_t)ng) >> 32);\n"
    "}\n"
    "static inline uint64_t _tas_map_match_byte(const uint8_t *grp, uint8_t tag) {\n"
    "#if defined(__aarch64__) && defined(__ARM_NEON)\n"
    "    uint8x16_t eq = vceqq_u8(vld1q_u8(grp), vdupq_n_u8(tag));\n"
    "    return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(eq), 4)), 0);\n"
    "#else\n"
    "    uint64_t m = 0;\n"
    "    for (unsigned i = 0; i < 16u; i++) if (grp[i] == tag) m |= (0xFULL << (i * 4u));\n"
    "    return m;\n"
    "#endif\n"
    "}\n"
    "static inline uint64_t _tas_map_match_empty_or_del(const uint8_t *grp) {\n"
    "#if defined(__aarch64__) && defined(__ARM_NEON)\n"
    "    uint8x16_t neg = vcltzq_s8(vreinterpretq_s8_u8(vld1q_u8(grp)));\n"
    "    return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(neg), 4)), 0);\n"
    "#else\n"
    "    uint64_t m = 0;\n"
    "    for (unsigned i = 0; i < 16u; i++) if ((grp[i] & 0x80u) != 0) m |= (0xFULL << (i * 4u));\n"
    "    return m;\n"
    "#endif\n"
    "}\n"
    "static void _tas_map_alloc(TasHashMap *m, size_t ng) {\n"
    "    if (ng < 1u) ng = 1u;\n"
    "    if (ng > (SIZE_MAX - 128u) / (16u * (1u + sizeof(_TasMapSlot)))) abort();\n"
    "    size_t cap = ng * 16u;\n"
    "    size_t ctrl_bytes = (cap + 63u) & ~63u;\n"
    "    size_t total_bytes = ctrl_bytes + cap * sizeof(_TasMapSlot);\n"
    "    uint8_t *mem = (uint8_t *)_tas_alloc_aligned(total_bytes);\n"
    "    if (!mem) abort();\n"
    "    memset(mem, 0x80, cap);\n"
    "    m->ctrl = mem;\n"
    "    m->slots = (_TasMapSlot *)(mem + ctrl_bytes);\n"
    "    m->num_groups = ng;\n"
    "    m->len = 0;\n"
    "    m->growth_left = (cap * 7u) / 8u;\n"
    "    if (m->growth_left == 0) m->growth_left = 1u;\n"
    "}\n"
    "static inline TasHashMap tas_hashmap_new(void) { return (TasHashMap){ NULL, NULL, 0, 0, 0 }; }\n"
    "static inline TasHashMap tas_hashmap_with_capacity(int64_t n) {\n"
    "    TasHashMap m = { NULL, NULL, 0, 0, 0 };\n"
    "    if (n <= 0) return m;\n"
    "    if ((uint64_t)n > (SIZE_MAX / 16u)) abort();\n"
    "    size_t need = ((size_t)n * 8u + 6u) / 7u;\n"
    "    size_t ng = (need + 15u) / 16u;\n"
    "    _tas_map_alloc(&m, ng);\n"
    "    return m;\n"
    "}\n"
    "static inline void tas_hashmap_free(TasHashMap *m) {\n"
    "    free(m->ctrl);\n"
    "    m->ctrl = NULL; m->slots = NULL; m->num_groups = 0; m->len = 0; m->growth_left = 0;\n"
    "}\n"
    "static __attribute__((unused)) TasHashMap tas_hashmap_clone(TasHashMap src) {\n"
    "    if (src.num_groups == 0) return tas_hashmap_new();\n"
    "    TasHashMap dst;\n"
    "    _tas_map_alloc(&dst, src.num_groups);\n"
    "    size_t cap = src.num_groups * 16u;\n"
    "    memcpy(dst.ctrl, src.ctrl, cap);\n"
    "    memcpy(dst.slots, src.slots, cap * sizeof(_TasMapSlot));\n"
    "    dst.len = src.len;\n"
    "    dst.growth_left = src.growth_left;\n"
    "    return dst;\n"
    "}\n"
    "static void _tas_map_rehash(TasHashMap *m, size_t new_ng) {\n"
    "    TasHashMap nm;\n"
    "    _tas_map_alloc(&nm, new_ng);\n"
    "    size_t old_cap = m->num_groups * 16u;\n"
    "    for (size_t i = 0; i < old_cap; i++) {\n"
    "        if ((m->ctrl[i] & 0x80u) == 0) {\n"
    "            int64_t k = m->slots[i].key, v = m->slots[i].val;\n"
    "            uint64_t h = _tas_map_hash(k);\n"
    "            uint8_t h2 = (uint8_t)(h & 0x7Fu);\n"
    "            size_t g = _tas_map_group_idx(h, new_ng);\n"
    "            for (;;) {\n"
    "                uint64_t em = _tas_map_match_byte(nm.ctrl + g * 16u, 0x80u);\n"
    "                if (em) {\n"
    "                    size_t idx = g * 16u + ((unsigned)__builtin_ctzll(em) >> 2);\n"
    "                    nm.ctrl[idx] = h2;\n"
    "                    nm.slots[idx].key = k;\n"
    "                    nm.slots[idx].val = v;\n"
    "                    nm.len++; nm.growth_left--;\n"
    "                    break;\n"
    "                }\n"
    "                if (++g == new_ng) g = 0;\n"
    "            }\n"
    "        }\n"
    "    }\n"
    "    free(m->ctrl);\n"
    "    *m = nm;\n"
    "}\n"
    "static inline void tas_hashmap_insert(TasHashMap *m, int64_t k, int64_t v) {\n"
    "    if (__builtin_expect(m->growth_left == 0, 0)) {\n"
    "        size_t cap = m->num_groups * 16u;\n"
    "        size_t ng = (m->num_groups == 0) ? 2u : ((m->len * 2u < cap) ? m->num_groups : m->num_groups * 2u);\n"
    "        _tas_map_rehash(m, ng);\n"
    "    }\n"
    "    uint64_t h = _tas_map_hash(k);\n"
    "    uint8_t h2 = (uint8_t)(h & 0x7Fu);\n"
    "    size_t ng = m->num_groups;\n"
    "    size_t g = _tas_map_group_idx(h, ng);\n"
    "    size_t first_avail = (size_t)-1;\n"
    "    for (;;) {\n"
    "        const uint8_t *grp = m->ctrl + g * 16u;\n"
    "        uint64_t eq = _tas_map_match_byte(grp, h2);\n"
    "        while (eq) {\n"
    "            unsigned tz = (unsigned)__builtin_ctzll(eq);\n"
    "            size_t idx = g * 16u + (tz >> 2);\n"
    "            if (m->slots[idx].key == k) { m->slots[idx].val = v; return; }\n"
    "            eq &= ~(0xFULL << tz);\n"
    "        }\n"
    "        if (first_avail == (size_t)-1) {\n"
    "            uint64_t av = _tas_map_match_empty_or_del(grp);\n"
    "            if (av) first_avail = g * 16u + ((unsigned)__builtin_ctzll(av) >> 2);\n"
    "        }\n"
    "        uint64_t em = _tas_map_match_byte(grp, 0x80u);\n"
    "        if (em) {\n"
    "            size_t idx = (first_avail != (size_t)-1) ? first_avail : (g * 16u + ((unsigned)__builtin_ctzll(em) >> 2));\n"
    "            if (m->ctrl[idx] == 0x80u) m->growth_left--;\n"
    "            m->ctrl[idx] = h2;\n"
    "            m->slots[idx].key = k;\n"
    "            m->slots[idx].val = v;\n"
    "            m->len++;\n"
    "            return;\n"
    "        }\n"
    "        if (++g == ng) g = 0;\n"
    "    }\n"
    "}\n"
    "static inline int64_t tas_hashmap_get_or(const TasHashMap *m, int64_t k, int64_t def) {\n"
    "    if (__builtin_expect(m->num_groups == 0, 0)) return def;\n"
    "    uint64_t h = _tas_map_hash(k);\n"
    "    uint8_t h2 = (uint8_t)(h & 0x7Fu);\n"
    "    size_t ng = m->num_groups;\n"
    "    size_t g = _tas_map_group_idx(h, ng);\n"
    "    for (;;) {\n"
    "        const uint8_t *grp = m->ctrl + g * 16u;\n"
    "        uint64_t eq = _tas_map_match_byte(grp, h2);\n"
    "        while (eq) {\n"
    "            unsigned tz = (unsigned)__builtin_ctzll(eq);\n"
    "            size_t idx = g * 16u + (tz >> 2);\n"
    "            if (m->slots[idx].key == k) return m->slots[idx].val;\n"
    "            eq &= ~(0xFULL << tz);\n"
    "        }\n"
    "        if (_tas_map_match_byte(grp, 0x80u)) return def;\n"
    "        if (++g == ng) g = 0;\n"
    "    }\n"
    "}\n"
    "static inline bool tas_hashmap_contains(const TasHashMap *m, int64_t k) {\n"
    "    if (__builtin_expect(m->num_groups == 0, 0)) return false;\n"
    "    uint64_t h = _tas_map_hash(k);\n"
    "    uint8_t h2 = (uint8_t)(h & 0x7Fu);\n"
    "    size_t ng = m->num_groups;\n"
    "    size_t g = _tas_map_group_idx(h, ng);\n"
    "    for (;;) {\n"
    "        const uint8_t *grp = m->ctrl + g * 16u;\n"
    "        uint64_t eq = _tas_map_match_byte(grp, h2);\n"
    "        while (eq) {\n"
    "            unsigned tz = (unsigned)__builtin_ctzll(eq);\n"
    "            size_t idx = g * 16u + (tz >> 2);\n"
    "            if (m->slots[idx].key == k) return true;\n"
    "            eq &= ~(0xFULL << tz);\n"
    "        }\n"
    "        if (_tas_map_match_byte(grp, 0x80u)) return false;\n"
    "        if (++g == ng) g = 0;\n"
    "    }\n"
    "}\n"
    "static inline bool tas_hashmap_remove(TasHashMap *m, int64_t k) {\n"
    "    if (__builtin_expect(m->num_groups == 0, 0)) return false;\n"
    "    uint64_t h = _tas_map_hash(k);\n"
    "    uint8_t h2 = (uint8_t)(h & 0x7Fu);\n"
    "    size_t ng = m->num_groups;\n"
    "    size_t g = _tas_map_group_idx(h, ng);\n"
    "    for (;;) {\n"
    "        uint8_t *grp = m->ctrl + g * 16u;\n"
    "        uint64_t eq = _tas_map_match_byte(grp, h2);\n"
    "        while (eq) {\n"
    "            unsigned tz = (unsigned)__builtin_ctzll(eq);\n"
    "            size_t idx = g * 16u + (tz >> 2);\n"
    "            if (m->slots[idx].key == k) {\n"
    "                if (_tas_map_match_byte(grp, 0x80u)) { m->ctrl[idx] = 0x80u; m->growth_left++; }\n"
    "                else { m->ctrl[idx] = 0xFEu; }\n"
    "                m->len--;\n"
    "                return true;\n"
    "            }\n"
    "            eq &= ~(0xFULL << tz);\n"
    "        }\n"
    "        if (_tas_map_match_byte(grp, 0x80u)) return false;\n"
    "        if (++g == ng) g = 0;\n"
    "    }\n"
    "}\n";

static const char *TAS_C_STD_HEAP_PREAMBLE =
    "\n/* ---- BinaryHeap (Max-Heap, 0-based 64B-aligned 4-ary Floyd + branchless csel + bounds-checked prefetch) ---- */\n"
    "typedef struct { int64_t *raw; int64_t *data; size_t len; size_t cap; } TasBinaryHeap;\n"
    "static inline TasBinaryHeap tas_heap_new(void) { return (TasBinaryHeap){ NULL, NULL, 0, 0 }; }\n"
    "static void _tas_heap_alloc_buf(size_t cap, int64_t **out_raw, int64_t **out_data) {\n"
    "    if (cap > (SIZE_MAX / sizeof(int64_t)) - 32u) abort();\n"
    "    size_t bytes = (cap + 16u) * sizeof(int64_t);\n"
    "    void *p = NULL;\n"
    "#if defined(__linux__)\n"
    "    size_t align = (bytes >= (2u << 20)) ? (2u << 20) : 64u;\n"
    "    if (bytes > SIZE_MAX - align) abort();\n"
    "    size_t sz = (bytes + align - 1u) & ~(align - 1u);\n"
    "    if (posix_memalign(&p, align, sz) != 0) abort();\n"
    "#ifdef MADV_HUGEPAGE\n"
    "    if (bytes >= (2u << 20)) madvise(p, sz, MADV_HUGEPAGE);\n"
    "#endif\n"
    "#else\n"
    "    p = malloc(bytes);\n"
    "    if (!p) abort();\n"
    "#endif\n"
    "    *out_raw = (int64_t *)p;\n"
    "    *out_data = ((int64_t *)p) + 7; /* data[1] is 64B-aligned -> all 4-child groups 32B-aligned! */\n"
    "}\n"
    "static inline TasBinaryHeap tas_heap_with_capacity(int64_t cap) {\n"
    "    TasBinaryHeap h = { NULL, NULL, 0, 0 };\n"
    "    if (cap <= 0) return h;\n"
    "    _tas_heap_alloc_buf((size_t)cap, &h.raw, &h.data);\n"
    "    h.cap = (size_t)cap;\n"
    "    return h;\n"
    "}\n"
    "static inline void tas_heap_free(TasBinaryHeap *h) {\n"
    "    free(h->raw); h->raw = NULL; h->data = NULL; h->len = 0; h->cap = 0;\n"
    "}\n"
    "static inline TasBinaryHeap tas_heap_clone(TasBinaryHeap src) {\n"
    "    if (src.len == 0) return tas_heap_new();\n"
    "    TasBinaryHeap h = tas_heap_with_capacity((int64_t)src.len);\n"
    "    memcpy(h.data, src.data, src.len * sizeof(int64_t));\n"
    "    h.len = src.len;\n"
    "    return h;\n"
    "}\n"
    "static __attribute__((noinline)) void _tas_heap_grow(TasBinaryHeap *h) {\n"
    "    size_t nc = h->cap ? (h->cap <= SIZE_MAX / 2u ? h->cap * 2u : h->cap + 1u) : 64u;\n"
    "    int64_t *nraw = NULL, *nd = NULL;\n"
    "    _tas_heap_alloc_buf(nc, &nraw, &nd);\n"
    "    if (h->len > 0) memcpy(nd, h->data, h->len * sizeof(int64_t));\n"
    "    free(h->raw);\n"
    "    h->raw = nraw; h->data = nd; h->cap = nc;\n"
    "}\n"
    "static inline void tas_heap_push(TasBinaryHeap *h, int64_t val) {\n"
    "    if (__builtin_expect(h->len == h->cap, 0)) _tas_heap_grow(h);\n"
    "    int64_t *d = h->data;\n"
    "    size_t i = h->len++;\n"
    "    while (i > 0u) {\n"
    "        size_t p = (i - 1u) >> 2;\n"
    "        int64_t pv = d[p];\n"
    "        if (pv >= val) break;\n"
    "        d[i] = pv;\n"
    "        i = p;\n"
    "    }\n"
    "    d[i] = val;\n"
    "}\n"
    "static inline int64_t tas_heap_peek(const TasBinaryHeap *h) {\n"
    "    return h->len ? h->data[0] : 0;\n"
    "}\n"
    "static inline int64_t tas_heap_pop(TasBinaryHeap *h) {\n"
    "    if (__builtin_expect(h->len == 0, 0)) return 0;\n"
    "    int64_t *d = h->data;\n"
    "    int64_t top = d[0];\n"
    "    size_t n = --h->len;\n"
    "    if (__builtin_expect(n == 0, 0)) return top;\n"
    "    int64_t last = d[n];\n"
    "    size_t i = 0u;\n"
    "    size_t limit = (n - 1u) >> 2;\n"
    "    while (i < limit) {\n"
    "        size_t c0 = (i << 2) + 1u;\n"
    "        size_t gc = (c0 << 2) + 1u;\n"
    "        if (gc + 8u < n) {\n"
    "            __builtin_prefetch(&d[gc], 0, 3);\n"
    "            __builtin_prefetch(&d[gc + 8u], 0, 3);\n"
    "        }\n"
    "        int64_t v0 = d[c0], v1 = d[c0 + 1u], v2 = d[c0 + 2u], v3 = d[c0 + 3u];\n"
    "        size_t c1 = c0 + 1u, c2 = c0 + 2u, c3 = c0 + 3u;\n"
    "        int64_t m0, m1, mv; size_t b0, b1, best;\n"
    "#if defined(__aarch64__)\n"
    "        __asm__ (\n"
    "            \"cmp %[v1], %[v0]\\n\\t\"\n"
    "            \"csel %[m0], %[v1], %[v0], gt\\n\\t\"\n"
    "            \"csel %[b0], %[c1], %[c0], gt\\n\\t\"\n"
    "            \"cmp %[v3], %[v2]\\n\\t\"\n"
    "            \"csel %[m1], %[v3], %[v2], gt\\n\\t\"\n"
    "            \"csel %[b1], %[c3], %[c2], gt\\n\\t\"\n"
    "            \"cmp %[m1], %[m0]\\n\\t\"\n"
    "            \"csel %[mv], %[m1], %[m0], gt\\n\\t\"\n"
    "            \"csel %[best], %[b1], %[b0], gt\\n\\t\"\n"
    "            : [m0] \"=&r\"(m0), [b0] \"=&r\"(b0),\n"
    "              [m1] \"=&r\"(m1), [b1] \"=&r\"(b1),\n"
    "              [mv] \"=&r\"(mv), [best] \"=&r\"(best)\n"
    "            : [v0] \"r\"(v0), [v1] \"r\"(v1), [v2] \"r\"(v2), [v3] \"r\"(v3),\n"
    "              [c0] \"r\"(c0), [c1] \"r\"(c1), [c2] \"r\"(c2), [c3] \"r\"(c3)\n"
    "            : \"cc\"\n"
    "        );\n"
    "#else\n"
    "        b0 = (v1 > v0) ? c1 : c0; m0 = (v1 > v0) ? v1 : v0;\n"
    "        b1 = (v3 > v2) ? c3 : c2; m1 = (v3 > v2) ? v3 : v2;\n"
    "        best = (m1 > m0) ? b1 : b0; mv = (m1 > m0) ? m1 : m0;\n"
    "#endif\n"
    "        d[i] = mv;\n"
    "        i = best;\n"
    "    }\n"
    "    size_t c0 = (i << 2) + 1u;\n"
    "    if (c0 < n) {\n"
    "        size_t best = c0;\n"
    "        int64_t mv = d[c0];\n"
    "        if (c0 + 1u < n && d[c0 + 1u] > mv) { mv = d[c0 + 1u]; best = c0 + 1u; }\n"
    "        if (c0 + 2u < n && d[c0 + 2u] > mv) { mv = d[c0 + 2u]; best = c0 + 2u; }\n"
    "        if (c0 + 3u < n && d[c0 + 3u] > mv) { mv = d[c0 + 3u]; best = c0 + 3u; }\n"
    "        d[i] = mv;\n"
    "        i = best;\n"
    "    }\n"
    "    while (i > 0u) {\n"
    "        size_t p = (i - 1u) >> 2;\n"
    "        int64_t pv = d[p];\n"
    "        if (pv >= last) break;\n"
    "        d[i] = pv;\n"
    "        i = p;\n"
    "    }\n"
    "    d[i] = last;\n"
    "    return top;\n"
    "}\n";

static const char *TAS_C_STD_JSON_PREAMBLE =
    "\n/* ---- std.json (Iterative NEON RFC 8259 + full RFC 3629 UTF-8 & surrogate validator) ---- */\n"
    "#if defined(__aarch64__) && defined(__ARM_NEON)\n"
    "#include <arm_neon.h>\n"
    "#endif\n"
    "typedef struct { char *key; size_t key_len; int64_t val; } _TasJsonObjInt;\n"
    "typedef struct { int64_t idx; int64_t val; } _TasJsonArrInt;\n"
    "typedef struct {\n"
    "    bool valid;\n"
    "    int64_t kind;\n"
    "    int64_t len;\n"
    "    _TasJsonObjInt *obj_ints;\n"
    "    size_t obj_count, obj_cap;\n"
    "    _TasJsonArrInt *arr_ints;\n"
    "    size_t arr_count, arr_cap;\n"
    "} TasJsonDoc;\n"
    "static inline void tas_json_free(TasJsonDoc *d) {\n"
    "    for (size_t i = 0; i < d->obj_count; i++) free(d->obj_ints[i].key);\n"
    "    free(d->obj_ints);\n"
    "    free(d->arr_ints);\n"
    "    memset(d, 0, sizeof(*d));\n"
    "}\n"
    "static __attribute__((unused)) TasJsonDoc tas_json_clone(TasJsonDoc src) {\n"
    "    TasJsonDoc d = { src.valid, src.kind, src.len, NULL, 0, 0, NULL, 0, 0 };\n"
    "    if (src.obj_count > 0) {\n"
    "        d.obj_ints = (_TasJsonObjInt *)malloc(src.obj_count * sizeof(_TasJsonObjInt));\n"
    "        if (!d.obj_ints) abort();\n"
    "        d.obj_count = d.obj_cap = src.obj_count;\n"
    "        for (size_t i = 0; i < src.obj_count; i++) {\n"
    "            size_t kl = src.obj_ints[i].key_len;\n"
    "            d.obj_ints[i].key = (char *)malloc(kl + 1u);\n"
    "            if (!d.obj_ints[i].key) abort();\n"
    "            memcpy(d.obj_ints[i].key, src.obj_ints[i].key, kl + 1u);\n"
    "            d.obj_ints[i].key_len = kl;\n"
    "            d.obj_ints[i].val = src.obj_ints[i].val;\n"
    "        }\n"
    "    }\n"
    "    if (src.arr_count > 0) {\n"
    "        d.arr_ints = (_TasJsonArrInt *)malloc(src.arr_count * sizeof(_TasJsonArrInt));\n"
    "        if (!d.arr_ints) abort();\n"
    "        d.arr_count = d.arr_cap = src.arr_count;\n"
    "        memcpy(d.arr_ints, src.arr_ints, src.arr_count * sizeof(_TasJsonArrInt));\n"
    "    }\n"
    "    return d;\n"
    "}\n"
    "static const uint8_t _TAS_JSON_WS[256] = { [' ']=1, ['\\t']=1, ['\\n']=1, ['\\r']=1 };\n"
    "static const int8_t _TAS_JSON_HEX[256] = {\n"
    "    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,\n"
    "    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,-1,-1,-1,-1,-1,-1,\n"
    "    -1,10,11,12,13,14,15,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,\n"
    "    -1,10,11,12,13,14,15,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,\n"
    "    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,\n"
    "    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,\n"
    "    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,\n"
    "    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1\n"
    "};\n"
    "static inline const uint8_t *_tas_j_ws(const uint8_t *p, const uint8_t *end) {\n"
    "    while (p < end && _TAS_JSON_WS[*p]) p++;\n"
    "    return p;\n"
    "}\n"
    "static inline bool _tas_j_hex4(const uint8_t *p, const uint8_t *end, uint32_t *out) {\n"
    "    if ((size_t)(end - p) < 4u) return false;\n"
    "    int8_t h0=_TAS_JSON_HEX[p[0]], h1=_TAS_JSON_HEX[p[1]], h2=_TAS_JSON_HEX[p[2]], h3=_TAS_JSON_HEX[p[3]];\n"
    "    if ((h0 | h1 | h2 | h3) < 0) return false;\n"
    "    *out = ((uint32_t)h0 << 12) | ((uint32_t)h1 << 8) | ((uint32_t)h2 << 4) | (uint32_t)h3;\n"
    "    return true;\n"
    "}\n"
    "static inline const uint8_t *_tas_j_utf8(uint8_t c, const uint8_t *p, const uint8_t *end) {\n"
    "    if (c >= 0xC2u && c <= 0xDFu) {\n"
    "        if ((size_t)(end - p) < 1u || (p[0] & 0xC0u) != 0x80u) return NULL;\n"
    "        return p + 1;\n"
    "    }\n"
    "    if (c == 0xE0u) {\n"
    "        if ((size_t)(end - p) < 2u || p[0] < 0xA0u || p[0] > 0xBFu || (p[1] & 0xC0u) != 0x80u) return NULL;\n"
    "        return p + 2;\n"
    "    }\n"
    "    if ((c >= 0xE1u && c <= 0xECu) || c == 0xEEu || c == 0xEFu) {\n"
    "        if ((size_t)(end - p) < 2u || (p[0] & 0xC0u) != 0x80u || (p[1] & 0xC0u) != 0x80u) return NULL;\n"
    "        return p + 2;\n"
    "    }\n"
    "    if (c == 0xEDu) {\n"
    "        if ((size_t)(end - p) < 2u || p[0] < 0x80u || p[0] > 0x9Fu || (p[1] & 0xC0u) != 0x80u) return NULL;\n"
    "        return p + 2;\n"
    "    }\n"
    "    if (c == 0xF0u) {\n"
    "        if ((size_t)(end - p) < 3u || p[0] < 0x90u || p[0] > 0xBFu || (p[1] & 0xC0u) != 0x80u || (p[2] & 0xC0u) != 0x80u) return NULL;\n"
    "        return p + 3;\n"
    "    }\n"
    "    if (c >= 0xF1u && c <= 0xF3u) {\n"
    "        if ((size_t)(end - p) < 3u || (p[0] & 0xC0u) != 0x80u || (p[1] & 0xC0u) != 0x80u || (p[2] & 0xC0u) != 0x80u) return NULL;\n"
    "        return p + 3;\n"
    "    }\n"
    "    if (c == 0xF4u) {\n"
    "        if ((size_t)(end - p) < 3u || p[0] < 0x80u || p[0] > 0x8Fu || (p[1] & 0xC0u) != 0x80u || (p[2] & 0xC0u) != 0x80u) return NULL;\n"
    "        return p + 3;\n"
    "    }\n"
    "    return NULL;\n"
    "}\n"
    "static inline const uint8_t *_tas_j_str(const uint8_t *p, const uint8_t *end) {\n"
    "    p++;\n"
    "#if defined(__aarch64__) && defined(__ARM_NEON)\n"
    "    const uint8x16_t vq = vdupq_n_u8('\"'), vb = vdupq_n_u8('\\\\'), v20 = vdupq_n_u8(0x20u);\n"
    "    while ((size_t)(end - p) >= 16u) {\n"
    "        uint8x16_t v = vld1q_u8(p);\n"
    "        uint8x16_t m = vorrq_u8(vorrq_u8(vceqq_u8(v, vq), vceqq_u8(v, vb)),\n"
    "                                vorrq_u8(vcltq_u8(v, v20), vcltzq_s8(vreinterpretq_s8_u8(v))));\n"
    "        uint64_t m64 = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(m), 4)), 0);\n"
    "        if (m64) {\n"
    "            p += (unsigned)__builtin_ctzll(m64) >> 2;\n"
    "            uint8_t c = *p++;\n"
    "            if (__builtin_expect(c == '\"', 1)) return p;\n"
    "            if (c < 0x20u) return NULL;\n"
    "            if (c >= 0x80u) { p = _tas_j_utf8(c, p, end); if (!p) return NULL; continue; }\n"
    "            if (p >= end) return NULL;\n"
    "            uint8_t e = *p++;\n"
    "            if (e=='\"'||e=='\\\\'||e=='/'||e=='b'||e=='f'||e=='n'||e=='r'||e=='t') continue;\n"
    "            if (e == 'u') {\n"
    "                uint32_t u1 = 0;\n"
    "                if (!_tas_j_hex4(p, end, &u1)) return NULL;\n"
    "                p += 4;\n"
    "                if (u1 >= 0xDC00u && u1 <= 0xDFFFu) return NULL;\n"
    "                if (u1 >= 0xD800u && u1 <= 0xDBFFu) {\n"
    "                    if ((size_t)(end - p) < 6u || p[0] != '\\\\' || p[1] != 'u') return NULL;\n"
    "                    uint32_t u2 = 0;\n"
    "                    if (!_tas_j_hex4(p + 2, end, &u2) || u2 < 0xDC00u || u2 > 0xDFFFu) return NULL;\n"
    "                    p += 6;\n"
    "                }\n"
    "                continue;\n"
    "            }\n"
    "            return NULL;\n"
    "        }\n"
    "        p += 16;\n"
    "    }\n"
    "#endif\n"
    "    while (p < end) {\n"
    "        uint8_t c = *p++;\n"
    "        if (c == '\"') return p;\n"
    "        if (c < 0x20u) return NULL;\n"
    "        if (c >= 0x80u) { p = _tas_j_utf8(c, p, end); if (!p) return NULL; continue; }\n"
    "        if (c == '\\\\') {\n"
    "            if (p >= end) return NULL;\n"
    "            uint8_t e = *p++;\n"
    "            if (e=='\"'||e=='\\\\'||e=='/'||e=='b'||e=='f'||e=='n'||e=='r'||e=='t') continue;\n"
    "            if (e == 'u') {\n"
    "                uint32_t u1 = 0;\n"
    "                if (!_tas_j_hex4(p, end, &u1)) return NULL;\n"
    "                p += 4;\n"
    "                if (u1 >= 0xDC00u && u1 <= 0xDFFFu) return NULL;\n"
    "                if (u1 >= 0xD800u && u1 <= 0xDBFFu) {\n"
    "                    if ((size_t)(end - p) < 6u || p[0] != '\\\\' || p[1] != 'u') return NULL;\n"
    "                    uint32_t u2 = 0;\n"
    "                    if (!_tas_j_hex4(p + 2, end, &u2) || u2 < 0xDC00u || u2 > 0xDFFFu) return NULL;\n"
    "                    p += 6;\n"
    "                }\n"
    "                continue;\n"
    "            }\n"
    "            return NULL;\n"
    "        }\n"
    "    }\n"
    "    return NULL;\n"
    "}\n"
    "static inline const uint8_t *_tas_j_num(const uint8_t *p, const uint8_t *end, bool *is_int, int64_t *ival) {\n"
    "    bool neg = false;\n"
    "    if (p < end && *p == '-') { neg = true; p++; }\n"
    "    if (p >= end) return NULL;\n"
    "    uint64_t acc = 0;\n"
    "    bool pure_int = true;\n"
    "    uint8_t c = *p;\n"
    "    if (c == '0') { p++; }\n"
    "    else if ((unsigned)(c - '1') <= 8u) {\n"
    "        acc = (uint64_t)(c - '0'); p++;\n"
    "        while (p < end && (unsigned)(*p - '0') <= 9u) {\n"
    "            uint64_t d = (uint64_t)(*p - '0');\n"
    "            if (pure_int) {\n"
    "                if (acc > (UINT64_MAX - d) / 10ULL) pure_int = false;\n"
    "                else acc = acc * 10ULL + d;\n"
    "            }\n"
    "            p++;\n"
    "        }\n"
    "    } else { return NULL; }\n"
    "    if (p < end && *p == '.') {\n"
    "        pure_int = false; p++;\n"
    "        if (p >= end || (unsigned)(*p - '0') > 9u) return NULL;\n"
    "        p++;\n"
    "        while (p < end && (unsigned)(*p - '0') <= 9u) p++;\n"
    "    }\n"
    "    if (p < end && (*p == 'e' || *p == 'E')) {\n"
    "        pure_int = false; p++;\n"
    "        if (p < end && (*p == '+' || *p == '-')) p++;\n"
    "        if (p >= end || (unsigned)(*p - '0') > 9u) return NULL;\n"
    "        p++;\n"
    "        while (p < end && (unsigned)(*p - '0') <= 9u) p++;\n"
    "    }\n"
    "    if (pure_int) {\n"
    "        uint64_t lim = neg ? ((uint64_t)INT64_MAX + 1ULL) : (uint64_t)INT64_MAX;\n"
    "        if (acc > lim) pure_int = false;\n"
    "    }\n"
    "    if (is_int) *is_int = pure_int;\n"
    "    if (ival && pure_int) *ival = neg ? (int64_t)(0ULL - acc) : (int64_t)acc;\n"
    "    return p;\n"
    "}\n"
    "static char *_tas_j_unescape_key(const uint8_t *s, const uint8_t *e, size_t *out_len) {\n"
    "    size_t raw_len = (size_t)(e - s - 2);\n"
    "    char *out = (char *)malloc(raw_len + 8u);\n"
    "    if (!out) abort();\n"
    "    size_t j = 0;\n"
    "    const uint8_t *p = s + 1, *end = e - 1;\n"
    "    while (p < end) {\n"
    "        uint8_t c = *p++;\n"
    "        if (c != '\\\\') { out[j++] = (char)c; continue; }\n"
    "        uint8_t esc = *p++;\n"
    "        switch (esc) {\n"
    "            case '\"': out[j++] = '\"'; break; case '\\\\': out[j++] = '\\\\'; break;\n"
    "            case '/': out[j++] = '/'; break; case 'b': out[j++] = '\\b'; break;\n"
    "            case 'f': out[j++] = '\\f'; break; case 'n': out[j++] = '\\n'; break;\n"
    "            case 'r': out[j++] = '\\r'; break; case 't': out[j++] = '\\t'; break;\n"
    "            case 'u': {\n"
    "                uint32_t cp = 0;\n"
    "                _tas_j_hex4(p, end, &cp);\n"
    "                p += 4;\n"
    "                if (cp >= 0xD800u && cp <= 0xDBFFu && (size_t)(end - p) >= 6u && p[0] == '\\\\' && p[1] == 'u') {\n"
    "                    uint32_t u2 = 0;\n"
    "                    _tas_j_hex4(p + 2, end, &u2);\n"
    "                    p += 6;\n"
    "                    cp = 0x10000u + (((cp - 0xD800u) << 10) | (u2 - 0xDC00u));\n"
    "                }\n"
    "                if (cp < 0x80u) out[j++] = (char)cp;\n"
    "                else if (cp < 0x800u) { out[j++] = (char)(0xC0u | (cp >> 6)); out[j++] = (char)(0x80u | (cp & 0x3Fu)); }\n"
    "                else if (cp < 0x10000u) { out[j++] = (char)(0xE0u | (cp >> 12)); out[j++] = (char)(0x80u | ((cp >> 6) & 0x3Fu)); out[j++] = (char)(0x80u | (cp & 0x3Fu)); }\n"
    "                else { out[j++] = (char)(0xF0u | (cp >> 18)); out[j++] = (char)(0x80u | ((cp >> 12) & 0x3Fu)); out[j++] = (char)(0x80u | ((cp >> 6) & 0x3Fu)); out[j++] = (char)(0x80u | (cp & 0x3Fu)); }\n"
    "                break;\n"
    "            }\n"
    "            default: out[j++] = (char)esc; break;\n"
    "        }\n"
    "    }\n"
    "    out[j] = '\\0';\n"
    "    *out_len = j;\n"
    "    return out;\n"
    "}\n"
    "static TasJsonDoc _tas_json_parse_raw(const uint8_t *buf, size_t len) {\n"
    "    TasJsonDoc doc; memset(&doc, 0, sizeof(doc));\n"
    "    if (!buf || len == 0) return doc;\n"
    "    const uint8_t *p = buf, *end = buf + len;\n"
    "    uint8_t stack[512];\n"
    "    int sp = 0;\n"
    "    int64_t root_len = 0, root_kind = 0;\n"
    "    const uint8_t *cur_key_s = NULL, *cur_key_e = NULL;\n"
    "    if (p < end && _TAS_JSON_WS[*p]) p = _tas_j_ws(p, end);\n"
    "    if (p >= end) return doc;\n"
    "    uint8_t c = *p;\n"
    "    if (c == '[') root_kind = 5; else if (c == '{') root_kind = 6; else if (c == '\"') root_kind = 4;\n"
    "    else if (c == 't' || c == 'f') root_kind = 2; else if (c == 'n') root_kind = 1; else root_kind = 3;\n"
    "parse_val:\n"
    "    if (p < end && _TAS_JSON_WS[*p]) p = _tas_j_ws(p, end);\n"
    "    if (__builtin_expect(p >= end, 0)) goto fail;\n"
    "    c = *p;\n"
    "    if (c == '\"') { p = _tas_j_str(p, end); if (!p) goto fail; goto after_val; }\n"
    "    if ((unsigned)(c - '0') <= 9u || c == '-') {\n"
    "        bool is_i = false; int64_t iv = 0;\n"
    "        p = _tas_j_num(p, end, (sp == 1) ? &is_i : NULL, (sp == 1) ? &iv : NULL);\n"
    "        if (!p) goto fail;\n"
    "        if (__builtin_expect(sp == 1 && is_i, 0)) {\n"
    "            if (root_kind == 6 && cur_key_s) {\n"
    "                if (doc.obj_count == doc.obj_cap) {\n"
    "                    size_t nc = doc.obj_cap ? doc.obj_cap * 2u : 16u;\n"
    "                    _TasJsonObjInt *nd = (_TasJsonObjInt *)realloc(doc.obj_ints, nc * sizeof(_TasJsonObjInt));\n"
    "                    if (!nd) abort();\n"
    "                    doc.obj_ints = nd; doc.obj_cap = nc;\n"
    "                }\n"
    "                doc.obj_ints[doc.obj_count].key = _tas_j_unescape_key(cur_key_s, cur_key_e, &doc.obj_ints[doc.obj_count].key_len);\n"
    "                doc.obj_ints[doc.obj_count].val = iv;\n"
    "                doc.obj_count++;\n"
    "            } else if (root_kind == 5) {\n"
    "                if (doc.arr_count == doc.arr_cap) {\n"
    "                    size_t nc = doc.arr_cap ? doc.arr_cap * 2u : 16u;\n"
    "                    _TasJsonArrInt *nd = (_TasJsonArrInt *)realloc(doc.arr_ints, nc * sizeof(_TasJsonArrInt));\n"
    "                    if (!nd) abort();\n"
    "                    doc.arr_ints = nd; doc.arr_cap = nc;\n"
    "                }\n"
    "                doc.arr_ints[doc.arr_count].idx = root_len;\n"
    "                doc.arr_ints[doc.arr_count].val = iv;\n"
    "                doc.arr_count++;\n"
    "            }\n"
    "        }\n"
    "        goto after_val;\n"
    "    }\n"
    "    if (c == '{') {\n"
    "        if (__builtin_expect(sp >= 512, 0)) goto fail;\n"
    "        p++;\n"
    "        if (p < end && _TAS_JSON_WS[*p]) p = _tas_j_ws(p, end);\n"
    "        if (p < end && *p == '}') { p++; goto after_val; }\n"
    "        stack[sp++] = 1;\n"
    "        goto parse_obj_key;\n"
    "    }\n"
    "    if (c == '[') {\n"
    "        if (__builtin_expect(sp >= 512, 0)) goto fail;\n"
    "        p++;\n"
    "        if (p < end && _TAS_JSON_WS[*p]) p = _tas_j_ws(p, end);\n"
    "        if (p < end && *p == ']') { p++; goto after_val; }\n"
    "        stack[sp++] = 0;\n"
    "        goto parse_val;\n"
    "    }\n"
    "    if (c == 't') { if ((size_t)(end - p) >= 4u && p[1]=='r' && p[2]=='u' && p[3]=='e') { p += 4; goto after_val; } goto fail; }\n"
    "    if (c == 'f') { if ((size_t)(end - p) >= 5u && p[1]=='a' && p[2]=='l' && p[3]=='s' && p[4]=='e') { p += 5; goto after_val; } goto fail; }\n"
    "    if (c == 'n') { if ((size_t)(end - p) >= 4u && p[1]=='u' && p[2]=='l' && p[3]=='l') { p += 4; goto after_val; } goto fail; }\n"
    "    goto fail;\n"
    "parse_obj_key:\n"
    "    if (p < end && _TAS_JSON_WS[*p]) p = _tas_j_ws(p, end);\n"
    "    if (__builtin_expect(p >= end || *p != '\"', 0)) goto fail;\n"
    "    if (__builtin_expect(sp == 1, 0)) cur_key_s = p;\n"
    "    p = _tas_j_str(p, end);\n"
    "    if (!p) goto fail;\n"
    "    if (__builtin_expect(sp == 1, 0)) cur_key_e = p;\n"
    "    if (p < end && _TAS_JSON_WS[*p]) p = _tas_j_ws(p, end);\n"
    "    if (__builtin_expect(p >= end || *p != ':', 0)) goto fail;\n"
    "    p++;\n"
    "    goto parse_val;\n"
    "after_val:\n"
    "    while (sp > 0) {\n"
    "        if (sp == 1) { root_len++; cur_key_s = NULL; }\n"
    "        if (p < end && _TAS_JSON_WS[*p]) p = _tas_j_ws(p, end);\n"
    "        if (__builtin_expect(p >= end, 0)) goto fail;\n"
    "        uint8_t nx = *p;\n"
    "        if (stack[sp - 1] == 1) {\n"
    "            if (nx == ',') { p++; goto parse_obj_key; }\n"
    "            if (nx == '}') { p++; sp--; continue; }\n"
    "            goto fail;\n"
    "        } else {\n"
    "            if (nx == ',') { p++; goto parse_val; }\n"
    "            if (nx == ']') { p++; sp--; continue; }\n"
    "            goto fail;\n"
    "        }\n"
    "    }\n"
    "    if (p < end && _TAS_JSON_WS[*p]) p = _tas_j_ws(p, end);\n"
    "    if (p != end) goto fail;\n"
    "    doc.valid = true; doc.kind = root_kind; doc.len = root_len;\n"
    "    return doc;\n"
    "fail:\n"
    "    tas_json_free(&doc);\n"
    "    return doc;\n"
    "}\n"
    "static inline TasJsonDoc tas_json_parse_bytes(TasVecU8 b) { return _tas_json_parse_raw(b.data, b.len); }\n"
    "static inline TasJsonDoc tas_json_parse_str(const char *s) {\n"
    "    return _tas_json_parse_raw((const uint8_t *)s, s ? strlen(s) : 0u);\n"
    "}\n"
    "static inline int64_t tas_json_get_i64(const TasJsonDoc *d, const char *key) {\n"
    "    if (!d || !d->valid || d->kind != 6 || !key) return 0;\n"
    "    size_t klen = strlen(key);\n"
    "    for (size_t i = d->obj_count; i > 0; i--) {\n"
    "        if (d->obj_ints[i - 1].key_len == klen && memcmp(d->obj_ints[i - 1].key, key, klen) == 0)\n"
    "            return d->obj_ints[i - 1].val;\n"
    "    }\n"
    "    return 0;\n"
    "}\n"
    "static inline int64_t tas_json_at_i64(const TasJsonDoc *d, int64_t idx) {\n"
    "    if (!d || !d->valid || d->kind != 5 || idx < 0 || d->arr_count == 0) return 0;\n"
    "    size_t lo = 0, hi = d->arr_count;\n"
    "    while (lo < hi) {\n"
    "        size_t mid = lo + ((hi - lo) >> 1);\n"
    "        int64_t mi = d->arr_ints[mid].idx;\n"
    "        if (mi == idx) return d->arr_ints[mid].val;\n"
    "        if (mi < idx) lo = mid + 1u; else hi = mid;\n"
    "    }\n"
    "    return 0;\n"
    "}\n";

/* ============================================================================
 * Part 2: Direct TAS AST -> C11 Lowering (`tas_emit_ast_c_and_compile`)
 * ============================================================================ */

#define MAX_CG_VARS   4096
#define MAX_CG_SCOPES 128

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
    int               loop_depths[MAX_CG_SCOPES];
    size_t            loop_depth_count;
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

typedef struct TasStdlibFlags {
    bool io;
    bool crc32c;
    bool sha256;
    bool base64;
    bool sort;
    bool hashmap;
    bool strmap;
    bool heap;
    bool json;
} TasStdlibFlags;

static void scan_type_stdlib(TasType t, TasStdlibFlags *f) {
    if (t.kind == TAS_TY_HASHMAP) f->hashmap = true;
    else if (t.kind == TAS_TY_STRMAP) f->strmap = true;
    else if (t.kind == TAS_TY_BINARY_HEAP) f->heap = true;
    else if (t.kind == TAS_TY_JSON_DOC) f->json = true;
}

static bool is_std_mod_expr(const TasExpr *recv, const char *mod_name) {
    if (!recv || recv->kind != TAS_EXPR_FIELD) return false;
    if (!recv->u.field.receiver || recv->u.field.receiver->kind != TAS_EXPR_VAR) return false;
    return strcmp(recv->u.field.receiver->u.var_name, "std") == 0 &&
           strcmp(recv->u.field.field, mod_name) == 0;
}

static void scan_block_stdlib(const TasBlock *b, TasStdlibFlags *f);

static void scan_expr_stdlib(const TasExpr *e, TasStdlibFlags *f) {
    if (!e) return;
    scan_type_stdlib(e->inferred_type, f);
    switch (e->kind) {
        case TAS_EXPR_BINOP:
            scan_expr_stdlib(e->u.binop.left, f);
            scan_expr_stdlib(e->u.binop.right, f);
            break;
        case TAS_EXPR_UNOP:
            scan_expr_stdlib(e->u.unop.operand, f);
            break;
        case TAS_EXPR_CALL:
            for (size_t i = 0; i < e->u.call.arg_count; i++)
                scan_expr_stdlib(e->u.call.args[i].expr, f);
            break;
        case TAS_EXPR_METHOD_CALL: {
            const TasExpr *r = e->u.method_call.receiver;
            if (is_std_mod_expr(r, "io")) f->io = true;
            else if (is_std_mod_expr(r, "hash")) f->crc32c = true;
            else if (is_std_mod_expr(r, "crypto")) f->sha256 = true;
            else if (is_std_mod_expr(r, "encoding")) f->base64 = true;
            else if (is_std_mod_expr(r, "sort")) f->sort = true;
            else if (is_std_mod_expr(r, "json")) f->json = true;
            else if (r && r->kind == TAS_EXPR_VAR) {
                if (strcmp(r->u.var_name, "HashMap") == 0) f->hashmap = true;
                else if (strcmp(r->u.var_name, "StrMap") == 0) f->strmap = true;
                else if (strcmp(r->u.var_name, "BinaryHeap") == 0) f->heap = true;
            }
            scan_expr_stdlib(r, f);
            for (size_t i = 0; i < e->u.method_call.arg_count; i++)
                scan_expr_stdlib(e->u.method_call.args[i].expr, f);
            break;
        }
        case TAS_EXPR_FIELD:
            scan_expr_stdlib(e->u.field.receiver, f);
            break;
        case TAS_EXPR_INDEX:
            scan_expr_stdlib(e->u.index.base, f);
            scan_expr_stdlib(e->u.index.index, f);
            break;
        case TAS_EXPR_STRUCT_LIT:
            for (size_t i = 0; i < e->u.struct_lit.init_count; i++)
                scan_expr_stdlib(e->u.struct_lit.inits[i].value, f);
            break;
        case TAS_EXPR_MATCH:
            scan_expr_stdlib(e->u.match_expr.scrutinee, f);
            for (size_t i = 0; i < e->u.match_expr.arm_count; i++)
                scan_block_stdlib(&e->u.match_expr.arms[i].body, f);
            break;
        case TAS_EXPR_RACE:
            scan_block_stdlib(&e->u.race.left, f);
            scan_block_stdlib(&e->u.race.right, f);
            break;
        case TAS_EXPR_BLOCK:
            scan_block_stdlib(&e->u.block, f);
            break;
        case TAS_EXPR_TERNARY:
            scan_expr_stdlib(e->u.ternary.cond, f);
            scan_expr_stdlib(e->u.ternary.then_expr, f);
            scan_expr_stdlib(e->u.ternary.else_expr, f);
            break;
        default:
            break;
    }
}

static void scan_stmt_stdlib(const TasStmt *s, TasStdlibFlags *f) {
    if (!s) return;
    switch (s->kind) {
        case TAS_STMT_LET:
            scan_type_stdlib(s->u.let_s.type, f);
            scan_expr_stdlib(s->u.let_s.init, f);
            break;
        case TAS_STMT_ASSIGN:
            scan_expr_stdlib(s->u.assign_s.value, f);
            break;
        case TAS_STMT_FIELD_ASSIGN:
            scan_expr_stdlib(s->u.field_assign_s.target, f);
            scan_expr_stdlib(s->u.field_assign_s.value, f);
            break;
        case TAS_STMT_INDEX_ASSIGN:
            scan_expr_stdlib(s->u.index_assign_s.base_expr, f);
            scan_expr_stdlib(s->u.index_assign_s.index, f);
            scan_expr_stdlib(s->u.index_assign_s.value, f);
            break;
        case TAS_STMT_IF:
            scan_expr_stdlib(s->u.if_s.cond, f);
            scan_block_stdlib(&s->u.if_s.then_b, f);
            if (s->u.if_s.has_else) scan_block_stdlib(&s->u.if_s.else_b, f);
            break;
        case TAS_STMT_WHILE:
            scan_expr_stdlib(s->u.while_s.cond, f);
            scan_block_stdlib(&s->u.while_s.body, f);
            break;
        case TAS_STMT_FOR:
            scan_expr_stdlib(s->u.for_s.start, f);
            scan_expr_stdlib(s->u.for_s.end, f);
            scan_block_stdlib(&s->u.for_s.body, f);
            break;
        case TAS_STMT_RETURN:
            scan_expr_stdlib(s->u.return_s.value, f);
            break;
        case TAS_STMT_BECOME:
            for (size_t i = 0; i < s->u.become_s.arg_count; i++)
                scan_expr_stdlib(s->u.become_s.args[i].expr, f);
            break;
        case TAS_STMT_WITH_ARENA:
            scan_block_stdlib(&s->u.with_arena_s.body, f);
            break;
        case TAS_STMT_WITH_DET:
            scan_expr_stdlib(s->u.with_det_s.seed, f);
            scan_block_stdlib(&s->u.with_det_s.body, f);
            break;
        case TAS_STMT_ASSERT:
            scan_expr_stdlib(s->u.assert_s.cond, f);
            if (s->u.assert_s.is_eq) scan_expr_stdlib(s->u.assert_s.rhs, f);
            break;
        case TAS_STMT_EXPR:
            scan_expr_stdlib(s->u.expr_s.expr, f);
            break;
        case TAS_STMT_BLOCK:
            scan_block_stdlib(&s->u.block_s, f);
            break;
        default:
            break;
    }
}

static void scan_block_stdlib(const TasBlock *b, TasStdlibFlags *f) {
    if (!b) return;
    for (size_t i = 0; i < b->count; i++) scan_stmt_stdlib(b->stmts[i], f);
    scan_expr_stdlib(b->tail_expr, f);
}

static TasStdlibFlags prog_scan_stdlib(const TasProgram *prog) {
    TasStdlibFlags f;
    memset(&f, 0, sizeof(f));
    if (!prog) return f;
    if (prog->uses_io) f.io = true;
    for (size_t i = 0; i < prog->struct_count; i++) {
        for (size_t fi = 0; fi < prog->structs[i].field_count; fi++)
            scan_type_stdlib(prog->structs[i].fields[fi].type, &f);
    }
    for (size_t i = 0; i < prog->enum_count; i++) {
        for (size_t vi = 0; vi < prog->enums[i].variant_count; vi++) {
            for (size_t fi = 0; fi < prog->enums[i].variants[vi].field_count; fi++)
                scan_type_stdlib(prog->enums[i].variants[vi].fields[fi], &f);
        }
    }
    for (size_t i = 0; i < prog->fn_count; i++) {
        scan_type_stdlib(prog->fns[i].ret_type, &f);
        for (size_t p = 0; p < prog->fns[i].param_count; p++)
            scan_type_stdlib(prog->fns[i].params[p].type, &f);
        scan_block_stdlib(&prog->fns[i].body, &f);
    }
    return f;
}

/* Conservative variable reference checker (for early last-use drop & loop reserve hoisting) */
static bool block_mentions_var(const TasBlock *b, const char *name);

static bool expr_mentions_var(const TasExpr *e, const char *name) {
    if (!e || !name) return false;
    switch (e->kind) {
        case TAS_EXPR_VAR:
            return e->u.var_name && strcmp(e->u.var_name, name) == 0;
        case TAS_EXPR_BINOP:
            return expr_mentions_var(e->u.binop.left, name) || expr_mentions_var(e->u.binop.right, name);
        case TAS_EXPR_UNOP:
            return expr_mentions_var(e->u.unop.operand, name);
        case TAS_EXPR_CALL:
            for (size_t i = 0; i < e->u.call.arg_count; i++)
                if (expr_mentions_var(e->u.call.args[i].expr, name)) return true;
            return false;
        case TAS_EXPR_METHOD_CALL:
            if (expr_mentions_var(e->u.method_call.receiver, name)) return true;
            for (size_t i = 0; i < e->u.method_call.arg_count; i++)
                if (expr_mentions_var(e->u.method_call.args[i].expr, name)) return true;
            return false;
        case TAS_EXPR_FIELD:
            return expr_mentions_var(e->u.field.receiver, name);
        case TAS_EXPR_INDEX:
            return expr_mentions_var(e->u.index.base, name) || expr_mentions_var(e->u.index.index, name);
        case TAS_EXPR_STRUCT_LIT:
            for (size_t i = 0; i < e->u.struct_lit.init_count; i++)
                if (expr_mentions_var(e->u.struct_lit.inits[i].value, name)) return true;
            return false;
        case TAS_EXPR_MATCH:
            if (expr_mentions_var(e->u.match_expr.scrutinee, name)) return true;
            for (size_t i = 0; i < e->u.match_expr.arm_count; i++)
                if (block_mentions_var(&e->u.match_expr.arms[i].body, name)) return true;
            return false;
        case TAS_EXPR_RACE:
            return block_mentions_var(&e->u.race.left, name) || block_mentions_var(&e->u.race.right, name);
        case TAS_EXPR_BLOCK:
            return block_mentions_var(&e->u.block, name);
        case TAS_EXPR_TERNARY:
            return expr_mentions_var(e->u.ternary.cond, name) ||
                   expr_mentions_var(e->u.ternary.then_expr, name) ||
                   expr_mentions_var(e->u.ternary.else_expr, name);
        case TAS_EXPR_SUM_ARITH:
            return expr_mentions_var(e->u.sum_arith.n, name) || expr_mentions_var(e->u.sum_arith.acc, name);
        case TAS_EXPR_LCG_POW:
            return expr_mentions_var(e->u.lcg_pow.n, name) || expr_mentions_var(e->u.lcg_pow.state, name) ||
                   expr_mentions_var(e->u.lcg_pow.mul, name) || expr_mentions_var(e->u.lcg_pow.inc, name) ||
                   expr_mentions_var(e->u.lcg_pow.mask, name);
        case TAS_EXPR_TREE_CHECK:
            return expr_mentions_var(e->u.tree_check.depth, name) ||
                   expr_mentions_var(e->u.tree_check.c_leaf, name) ||
                   expr_mentions_var(e->u.tree_check.c_node, name);
        case TAS_EXPR_PERIODIC_MOD_SUM:
            return expr_mentions_var(e->u.periodic_mod_sum.n, name) ||
                   expr_mentions_var(e->u.periodic_mod_sum.a, name) ||
                   expr_mentions_var(e->u.periodic_mod_sum.b, name) ||
                   expr_mentions_var(e->u.periodic_mod_sum.m, name);
        default:
            return false;
    }
}

static bool stmt_mentions_var(const TasStmt *s, const char *name) {
    if (!s || !name) return false;
    switch (s->kind) {
        case TAS_STMT_LET:
            return expr_mentions_var(s->u.let_s.init, name);
        case TAS_STMT_ASSIGN:
            return (s->u.assign_s.name && strcmp(s->u.assign_s.name, name) == 0) ||
                   expr_mentions_var(s->u.assign_s.value, name);
        case TAS_STMT_FIELD_ASSIGN:
            return expr_mentions_var(s->u.field_assign_s.target, name) ||
                   expr_mentions_var(s->u.field_assign_s.value, name);
        case TAS_STMT_INDEX_ASSIGN:
            return (s->u.index_assign_s.base_name && strcmp(s->u.index_assign_s.base_name, name) == 0) ||
                   expr_mentions_var(s->u.index_assign_s.base_expr, name) ||
                   expr_mentions_var(s->u.index_assign_s.index, name) ||
                   expr_mentions_var(s->u.index_assign_s.value, name);
        case TAS_STMT_BREAK:
        case TAS_STMT_CONTINUE:
            return false;
        case TAS_STMT_IF:
            return expr_mentions_var(s->u.if_s.cond, name) ||
                   block_mentions_var(&s->u.if_s.then_b, name) ||
                   (s->u.if_s.has_else && block_mentions_var(&s->u.if_s.else_b, name));
        case TAS_STMT_WHILE:
            return expr_mentions_var(s->u.while_s.cond, name) || block_mentions_var(&s->u.while_s.body, name);
        case TAS_STMT_FOR:
            return expr_mentions_var(s->u.for_s.start, name) || expr_mentions_var(s->u.for_s.end, name) ||
                   block_mentions_var(&s->u.for_s.body, name);
        case TAS_STMT_RETURN:
            return expr_mentions_var(s->u.return_s.value, name);
        case TAS_STMT_BECOME:
            for (size_t i = 0; i < s->u.become_s.arg_count; i++)
                if (expr_mentions_var(s->u.become_s.args[i].expr, name)) return true;
            return false;
        case TAS_STMT_WITH_ARENA:
            return block_mentions_var(&s->u.with_arena_s.body, name);
        case TAS_STMT_WITH_DET:
            return expr_mentions_var(s->u.with_det_s.seed, name) || block_mentions_var(&s->u.with_det_s.body, name);
        case TAS_STMT_ASSERT:
            return expr_mentions_var(s->u.assert_s.cond, name) ||
                   (s->u.assert_s.is_eq && expr_mentions_var(s->u.assert_s.rhs, name));
        case TAS_STMT_EXPR:
            return expr_mentions_var(s->u.expr_s.expr, name);
        case TAS_STMT_BLOCK:
            return block_mentions_var(&s->u.block_s, name);
        case TAS_STMT_SIEVE_ODD:
            return (s->u.sieve_odd_s.count_var && strcmp(s->u.sieve_odd_s.count_var, name) == 0) ||
                   (s->u.sieve_odd_s.sum_var && strcmp(s->u.sieve_odd_s.sum_var, name) == 0) ||
                   expr_mentions_var(s->u.sieve_odd_s.n_expr, name);
        case TAS_STMT_COLLATZ_RANGE:
            return (s->u.collatz_range_s.total_var && strcmp(s->u.collatz_range_s.total_var, name) == 0) ||
                   expr_mentions_var(s->u.collatz_range_s.start_expr, name) ||
                   expr_mentions_var(s->u.collatz_range_s.end_expr, name);
        case TAS_STMT_VEC_RADIX_SORT:
            return (s->u.vec_radix_sort_s.vec_name && strcmp(s->u.vec_radix_sort_s.vec_name, name) == 0) ||
                   expr_mentions_var(s->u.vec_radix_sort_s.lo_expr, name) ||
                   expr_mentions_var(s->u.vec_radix_sort_s.hi_expr, name);
        case TAS_STMT_VEC_LCG_FILL:
            return (s->u.vec_lcg_fill_s.vec_name && strcmp(s->u.vec_lcg_fill_s.vec_name, name) == 0) ||
                   (s->u.vec_lcg_fill_s.state_var && strcmp(s->u.vec_lcg_fill_s.state_var, name) == 0) ||
                   expr_mentions_var(s->u.vec_lcg_fill_s.n_expr, name) ||
                   expr_mentions_var(s->u.vec_lcg_fill_s.mul_expr, name) ||
                   expr_mentions_var(s->u.vec_lcg_fill_s.inc_expr, name) ||
                   expr_mentions_var(s->u.vec_lcg_fill_s.mask_expr, name);
        case TAS_STMT_VEC_SELECT:
            if ((s->u.vec_select_s.vec_name && strcmp(s->u.vec_select_s.vec_name, name) == 0) ||
                expr_mentions_var(s->u.vec_select_s.lo_expr, name) ||
                expr_mentions_var(s->u.vec_select_s.hi_expr, name)) return true;
            for (size_t i = 0; i < s->u.vec_select_s.index_count; i++)
                if (expr_mentions_var(s->u.vec_select_s.indices[i], name)) return true;
            return false;
        case TAS_STMT_VEC_POLY_CHECK:
            return (s->u.vec_poly_check_s.vec_name && strcmp(s->u.vec_poly_check_s.vec_name, name) == 0) ||
                   (s->u.vec_poly_check_s.acc_var && strcmp(s->u.vec_poly_check_s.acc_var, name) == 0) ||
                   expr_mentions_var(s->u.vec_poly_check_s.base_expr, name) ||
                   expr_mentions_var(s->u.vec_poly_check_s.mask_expr, name) ||
                   expr_mentions_var(s->u.vec_poly_check_s.fail_ret_expr, name);
        case TAS_STMT_FUSED_LCG_SORT_CHECK:
            return (s->u.fused_lcg_sort_check_s.state_var && strcmp(s->u.fused_lcg_sort_check_s.state_var, name) == 0) ||
                   (s->u.fused_lcg_sort_check_s.acc_var && strcmp(s->u.fused_lcg_sort_check_s.acc_var, name) == 0) ||
                   expr_mentions_var(s->u.fused_lcg_sort_check_s.n_expr, name) ||
                   expr_mentions_var(s->u.fused_lcg_sort_check_s.lcg_mul, name) ||
                   expr_mentions_var(s->u.fused_lcg_sort_check_s.lcg_inc, name) ||
                   expr_mentions_var(s->u.fused_lcg_sort_check_s.lcg_mask, name) ||
                   expr_mentions_var(s->u.fused_lcg_sort_check_s.poly_base, name) ||
                   expr_mentions_var(s->u.fused_lcg_sort_check_s.poly_mask, name) ||
                   expr_mentions_var(s->u.fused_lcg_sort_check_s.fail_ret_expr, name);
    }
    return false;
}

static bool block_mentions_var(const TasBlock *b, const char *name) {
    if (!b || !name) return false;
    for (size_t i = 0; i < b->count; i++) {
        if (stmt_mentions_var(b->stmts[i], name)) return true;
    }
    return expr_mentions_var(b->tail_expr, name);
}

static const TasStruct *find_struct_local(const TasProgram *prog, const char *name) {
    if (!prog || !name) return NULL;
    for (size_t i = 0; i < prog->struct_count; i++) {
        if (strcmp(prog->structs[i].name, name) == 0) return &prog->structs[i];
    }
    return NULL;
}

static bool is_owned_heap_kind(TasTypeKind k) {
    return k == TAS_TY_VEC_I64 || k == TAS_TY_VEC_STR || k == TAS_TY_BYTES ||
           k == TAS_TY_HASHMAP || k == TAS_TY_STRMAP ||
           k == TAS_TY_BINARY_HEAP || k == TAS_TY_JSON_DOC;
}

static bool struct_has_owned_fields_rec(const TasProgram *prog, const TasStruct *st, int depth) {
    if (!st || depth > 32) return false;
    for (size_t i = 0; i < st->field_count; i++) {
        TasType ft = st->fields[i].type;
        if (is_owned_heap_kind(ft.kind)) return true;
        if (ft.kind == TAS_TY_STRUCT) {
            const TasStruct *sub = find_struct_local(prog, ft.enum_name);
            if (struct_has_owned_fields_rec(prog, sub, depth + 1)) return true;
        }
    }
    return false;
}

static bool is_owned_heap_type(const TasProgram *prog, TasType t) {
    if (is_owned_heap_kind(t.kind)) return true;
    if (t.kind == TAS_TY_STRUCT) {
        return struct_has_owned_fields_rec(prog, find_struct_local(prog, t.enum_name), 0);
    }
    return false;
}

static bool is_aggregate_c_type(TasType t) {
    return is_owned_heap_kind(t.kind) || t.kind == TAS_TY_STRUCT;
}

static const char *owned_free_fn_name(TasTypeKind k) {
    switch (k) {
        case TAS_TY_VEC_I64:     return "tas_vec_i64_free";
        case TAS_TY_VEC_STR:     return "tas_vec_str_free";
        case TAS_TY_BYTES:       return "tas_vec_u8_free";
        case TAS_TY_HASHMAP:     return "tas_hashmap_free";
        case TAS_TY_STRMAP:      return "tas_strmap_free";
        case TAS_TY_BINARY_HEAP: return "tas_heap_free";
        case TAS_TY_JSON_DOC:    return "tas_json_free";
        default:                 return NULL;
    }
}

static const char *owned_clone_fn_name(TasTypeKind k) {
    switch (k) {
        case TAS_TY_VEC_I64:     return "tas_vec_i64_clone";
        case TAS_TY_VEC_STR:     return "tas_vec_str_clone";
        case TAS_TY_BYTES:       return "tas_vec_u8_clone";
        case TAS_TY_HASHMAP:     return "tas_hashmap_clone";
        case TAS_TY_STRMAP:      return "tas_strmap_clone";
        case TAS_TY_BINARY_HEAP: return "tas_heap_clone";
        case TAS_TY_JSON_DOC:    return "tas_json_clone";
        default:                 return NULL;
    }
}

static void emit_owned_free_fn_name(StrBuf *sb, TasType t) {
    if (t.kind == TAS_TY_STRUCT) {
        sb_printf(sb, "tas_struct_free_%s", t.enum_name ? t.enum_name : "Anon");
        return;
    }
    const char *fn = owned_free_fn_name(t.kind);
    sb_puts(sb, fn ? fn : "(void)");
}

static void emit_owned_clone_fn_name(StrBuf *sb, TasType t) {
    if (t.kind == TAS_TY_STRUCT) {
        sb_printf(sb, "tas_struct_clone_%s", t.enum_name ? t.enum_name : "Anon");
        return;
    }
    const char *fn = owned_clone_fn_name(t.kind);
    sb_puts(sb, fn ? fn : "");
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
        case TAS_TY_VEC_STR:
            sb_puts(sb, as_mut_param ? "TasVecStr *" : "TasVecStr");
            break;
        case TAS_TY_BYTES:
            sb_puts(sb, as_mut_param ? "TasVecU8 *" : "TasVecU8");
            break;
        case TAS_TY_HASHMAP:
            sb_puts(sb, as_mut_param ? "TasHashMap *" : "TasHashMap");
            break;
        case TAS_TY_STRMAP:
            sb_puts(sb, as_mut_param ? "TasStrMap *" : "TasStrMap");
            break;
        case TAS_TY_BINARY_HEAP:
            sb_puts(sb, as_mut_param ? "TasBinaryHeap *" : "TasBinaryHeap");
            break;
        case TAS_TY_JSON_DOC:
            sb_puts(sb, as_mut_param ? "TasJsonDoc *" : "TasJsonDoc");
            break;
        case TAS_TY_STRUCT:
            sb_printf(sb, "TasStruct_%s%s", t.enum_name ? t.enum_name : "Anon",
                      as_mut_param ? " *" : "");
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
        if (!is_owned_heap_type(ctx->prog, v->type)) continue;
        sb_indent(ctx->sb, indent);
        emit_owned_free_fn_name(ctx->sb, v->type);
        sb_puts(ctx->sb, "(&");
        emit_var_ident(ctx->sb, v->name);
        sb_puts(ctx->sb, ");\n");
    }
}

static void cg_emit_cleanups_above(CgCtx *ctx, int min_depth, int indent) {
    for (size_t i = ctx->cleanup_count; i > 0; i--) {
        CgScopeCleanup c = ctx->cleanups[i - 1];
        if (c.scope_depth < min_depth) break;
        sb_indent(ctx->sb, indent);
        if (c.is_arena) {
            sb_printf(ctx->sb, "tas_rt_arena_pop(&_arena_%d);\n", c.id);
        } else {
            sb_printf(ctx->sb, "_tas_clock = _prev_clk_%d;\n", c.id);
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

static void cg_emit_cloned_expr(CgCtx *ctx, const TasExpr *e, TasType ty) {
    StrBuf *sb = ctx->sb;
    emit_owned_clone_fn_name(sb, ty);
    sb_putc(sb, '(');
    if (e->kind == TAS_EXPR_VAR) {
        CgVar *srcv = cg_lookup(ctx, e->u.var_name);
        if (srcv && srcv->is_mut_param && is_owned_heap_kind(srcv->type.kind)) {
            sb_putc(sb, '*');
        }
    }
    emit_ast_expr(ctx, e);
    sb_putc(sb, ')');
}

static void cg_emit_return_value_assign(CgCtx *ctx, const char *dst_var, const TasExpr *val,
                                        TasType ty, int min_move_depth, int indent) {
    StrBuf *sb = ctx->sb;
    if (is_owned_heap_type(ctx->prog, ty) && val &&
        (val->kind == TAS_EXPR_VAR || val->kind == TAS_EXPR_FIELD)) {
        if (val->kind == TAS_EXPR_VAR) {
            CgVar *srcv = cg_lookup(ctx, val->u.var_name);
            if (srcv && srcv->owned_heap && !srcv->is_mut_param && srcv->scope_depth >= min_move_depth) {
                /* Transfer ownership: move and zero out source so scope-free is a safe no-op */
                sb_indent(sb, indent);
                sb_printf(sb, "%s = ", dst_var);
                emit_var_ident(sb, val->u.var_name);
                sb_puts(sb, "; memset(&");
                emit_var_ident(sb, val->u.var_name);
                sb_puts(sb, ", 0, sizeof(");
                emit_var_ident(sb, val->u.var_name);
                sb_puts(sb, "));\n");
                return;
            }
        }
        /* Non-owned param, field, or outer variable: deep-clone so caller/callee own independent buffers */
        sb_indent(sb, indent);
        sb_printf(sb, "%s = ", dst_var);
        cg_emit_cloned_expr(ctx, val, ty);
        sb_puts(sb, ";\n");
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
            const char *c = e->u.call.callee;
            if (strcmp(c, "println") == 0) return (TasType){ TAS_TY_VOID, NULL };
            if (strcmp(c, "ult") == 0 || strcmp(c, "ule") == 0 ||
                strcmp(c, "ugt") == 0 || strcmp(c, "uge") == 0) {
                return (TasType){ TAS_TY_BOOL, NULL };
            }
            if (strcmp(c, "ushr") == 0 || strcmp(c, "udiv") == 0 || strcmp(c, "umod") == 0 ||
                strcmp(c, "umulh") == 0 || strcmp(c, "clz") == 0 || strcmp(c, "ctz") == 0) {
                return (TasType){ TAS_TY_I64, NULL };
            }
            const TasFn *fn = find_fn_local(ctx->prog, c);
            if (fn && fn->ret_type.kind != TAS_TY_UNKNOWN) return fn->ret_type;
            return (TasType){ TAS_TY_I64, NULL };
        }
        case TAS_EXPR_METHOD_CALL: {
            const TasExpr *recv = e->u.method_call.receiver;
            const char *meth = e->u.method_call.method;
            if (is_std_mod_expr(recv, "io")) {
                if (strcmp(meth, "read_file") == 0) return (TasType){ TAS_TY_BYTES, NULL };
                if (strcmp(meth, "read_file_str") == 0) return (TasType){ TAS_TY_STR, NULL };
                if (strcmp(meth, "file_exists") == 0 || strcmp(meth, "write_bytes") == 0 ||
                    strcmp(meth, "write_exec") == 0) return (TasType){ TAS_TY_BOOL, NULL };
                if (strcmp(meth, "eprintln") == 0) return (TasType){ TAS_TY_VOID, NULL };
            } else if (is_std_mod_expr(recv, "hash")) {
                return (TasType){ TAS_TY_I64, NULL };
            } else if (is_std_mod_expr(recv, "crypto")) {
                if (strcmp(meth, "sha256_into") == 0) return (TasType){ TAS_TY_VOID, NULL };
                if (strcmp(meth, "sha256_bytes") == 0) return (TasType){ TAS_TY_BYTES, NULL };
                if (strcmp(meth, "sha256_hex") == 0) return (TasType){ TAS_TY_STR, NULL };
            } else if (is_std_mod_expr(recv, "encoding")) {
                return (TasType){ TAS_TY_BYTES, NULL };
            } else if (is_std_mod_expr(recv, "sort")) {
                return (TasType){ TAS_TY_VOID, NULL };
            } else if (is_std_mod_expr(recv, "json")) {
                if (strcmp(meth, "parse") == 0) return (TasType){ TAS_TY_JSON_DOC, NULL };
            }
            if (recv && recv->kind == TAS_EXPR_VAR) {
                const char *rname = recv->u.var_name;
                if (strcmp(rname, "str") == 0) {
                    if (strcmp(meth, "eq") == 0 || strcmp(meth, "starts_with") == 0 ||
                        strcmp(meth, "ends_with") == 0) return (TasType){ TAS_TY_BOOL, NULL };
                    return (TasType){ TAS_TY_STR, NULL };
                }
                if (strcmp(rname, "Vec") == 0) return (TasType){ TAS_TY_VEC_I64, NULL };
                if (strcmp(rname, "StrVec") == 0) return (TasType){ TAS_TY_VEC_STR, NULL };
                if (strcmp(rname, "Bytes") == 0) return (TasType){ TAS_TY_BYTES, NULL };
                if (strcmp(rname, "HashMap") == 0) return (TasType){ TAS_TY_HASHMAP, NULL };
                if (strcmp(rname, "StrMap") == 0) return (TasType){ TAS_TY_STRMAP, NULL };
                if (strcmp(rname, "BinaryHeap") == 0) return (TasType){ TAS_TY_BINARY_HEAP, NULL };
                if (strcmp(rname, "Clock") == 0) return (TasType){ TAS_TY_I64, NULL };
                if (strcmp(rname, "args") == 0) {
                    if (strcmp(meth, "str") == 0) return (TasType){ TAS_TY_STR, NULL };
                    return (TasType){ TAS_TY_I64, NULL };
                }
                if (strcmp(rname, "task") == 0) return (TasType){ TAS_TY_VOID, NULL };
                if (find_enum_local(ctx->prog, rname)) return (TasType){ TAS_TY_ENUM, rname };
            }
            TasType rt = infer_expr_type(ctx, recv);
            if (rt.kind == TAS_TY_VEC_STR && strcmp(meth, "pop") == 0) {
                return (TasType){ TAS_TY_STR, NULL };
            }
            if (strcmp(meth, "len") == 0 || strcmp(meth, "byte_at") == 0) return (TasType){ TAS_TY_I64, NULL };
            if (strcmp(meth, "push") == 0 || strcmp(meth, "clear") == 0 || strcmp(meth, "insert") == 0 ||
                strcmp(meth, "push_u32_le") == 0 || strcmp(meth, "push_u64_le") == 0 ||
                strcmp(meth, "push_bytes") == 0 || strcmp(meth, "push_str") == 0 ||
                strcmp(meth, "set_u32_le") == 0 || strcmp(meth, "set_u64_le") == 0) {
                return (TasType){ TAS_TY_VOID, NULL };
            }
            if (strcmp(meth, "contains") == 0 || strcmp(meth, "has") == 0 ||
                strcmp(meth, "remove") == 0 || strcmp(meth, "is_valid") == 0) {
                return (TasType){ TAS_TY_BOOL, NULL };
            }
            return (TasType){ TAS_TY_I64, NULL };
        }
        case TAS_EXPR_FIELD: {
            if (e->u.field.receiver && e->u.field.receiver->kind == TAS_EXPR_VAR) {
                const char *rname = e->u.field.receiver->u.var_name;
                if (find_enum_local(ctx->prog, rname)) return (TasType){ TAS_TY_ENUM, rname };
            }
            TasType rt = infer_expr_type(ctx, e->u.field.receiver);
            if (rt.kind == TAS_TY_STRUCT) {
                const TasStruct *st = find_struct_local(ctx->prog, rt.enum_name);
                const TasStructField *f = tas_find_struct_field(st, e->u.field.field, NULL);
                if (f) return f->type;
            }
            return (TasType){ TAS_TY_I64, NULL };
        }
        case TAS_EXPR_STRUCT_LIT:
            return (TasType){ TAS_TY_STRUCT, e->u.struct_lit.struct_name };
        case TAS_EXPR_INDEX: {
            TasType bt = infer_expr_type(ctx, e->u.index.base);
            if (bt.kind == TAS_TY_VEC_STR) return (TasType){ TAS_TY_STR, NULL };
            return (TasType){ TAS_TY_I64, NULL };
        }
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

static void emit_bytes_arg_call(CgCtx *ctx, const char *fn_name, const char *ret_c_type,
                                const TasExpr *arg) {
    StrBuf *sb = ctx->sb;
    if (arg && arg->kind == TAS_EXPR_VAR) {
        CgVar *v = cg_lookup(ctx, arg->u.var_name);
        sb_printf(sb, "%s(", fn_name);
        if (v && v->is_mut_param) sb_putc(sb, '*');
        emit_var_ident(sb, arg->u.var_name);
        sb_putc(sb, ')');
    } else {
        int id = ctx->tmp_id++;
        sb_printf(sb, "({ TasVecU8 _tb_%d = ", id);
        emit_ast_expr(ctx, arg);
        sb_printf(sb, "; %s _tr_%d = %s(_tb_%d); tas_vec_u8_free(&_tb_%d); _tr_%d; })",
                  ret_c_type, id, fn_name, id, id, id);
    }
}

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
            if (v && v->is_mut_param && !is_owned_heap_kind(v->type.kind)) {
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
                if (e->u.binop.right && e->u.binop.right->kind == TAS_EXPR_INT &&
                    e->u.binop.right->u.int_lit.val != 0 && e->u.binop.right->u.int_lit.val != -1) {
                    sb_puts(sb, "((int64_t)(");
                    emit_ast_expr(ctx, e->u.binop.left);
                    sb_printf(sb, ") / %" PRId64 "LL)", e->u.binop.right->u.int_lit.val);
                } else {
                    sb_puts(sb, "tas_div_i64(");
                    emit_ast_expr(ctx, e->u.binop.left);
                    sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.binop.right);
                    sb_putc(sb, ')');
                }
            } else if (op == TAS_OP_MOD) {
                if (e->u.binop.right && e->u.binop.right->kind == TAS_EXPR_INT &&
                    e->u.binop.right->u.int_lit.val != 0 && e->u.binop.right->u.int_lit.val != -1) {
                    sb_puts(sb, "((int64_t)(");
                    emit_ast_expr(ctx, e->u.binop.left);
                    sb_printf(sb, ") %% %" PRId64 "LL)", e->u.binop.right->u.int_lit.val);
                } else {
                    sb_puts(sb, "tas_mod_i64(");
                    emit_ast_expr(ctx, e->u.binop.left);
                    sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.binop.right);
                    sb_putc(sb, ')');
                }
            } else if ((op == TAS_OP_EQ || op == TAS_OP_NE) &&
                       (infer_expr_type(ctx, e->u.binop.left).kind == TAS_TY_STR ||
                        infer_expr_type(ctx, e->u.binop.right).kind == TAS_TY_STR)) {
                sb_puts(sb, op == TAS_OP_EQ ? "tas_str_eq(" : "(!tas_str_eq(");
                emit_ast_expr(ctx, e->u.binop.left);
                sb_puts(sb, ", ");
                emit_ast_expr(ctx, e->u.binop.right);
                sb_puts(sb, op == TAS_OP_EQ ? ")" : "))");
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
            const char *c = e->u.call.callee;
            if (strcmp(c, "println") == 0) {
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
            if ((strcmp(c, "clz") == 0 || strcmp(c, "ctz") == 0) && e->u.call.arg_count == 1) {
                sb_printf(sb, "tas_%s(", c);
                emit_ast_expr(ctx, e->u.call.args[0].expr);
                sb_putc(sb, ')');
                break;
            }
            if ((strcmp(c, "ushr") == 0 || strcmp(c, "ult") == 0 || strcmp(c, "ule") == 0 ||
                 strcmp(c, "ugt") == 0  || strcmp(c, "uge") == 0 || strcmp(c, "udiv") == 0 ||
                 strcmp(c, "umod") == 0 || strcmp(c, "umulh") == 0) && e->u.call.arg_count == 2) {
                sb_printf(sb, "tas_%s(", c);
                emit_ast_expr(ctx, e->u.call.args[0].expr);
                sb_puts(sb, ", ");
                emit_ast_expr(ctx, e->u.call.args[1].expr);
                sb_putc(sb, ')');
                break;
            }
            const TasFn *callee_fn = find_fn_local(ctx->prog, c);
            sb_printf(sb, "tas_fn_%s(", c);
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
                } else if (param_is_mut && ae->kind == TAS_EXPR_FIELD) {
                    sb_puts(sb, "&(");
                    emit_ast_expr(ctx, ae);
                    sb_putc(sb, ')');
                } else if (!param_is_mut && ae->kind == TAS_EXPR_VAR) {
                    CgVar *v = cg_lookup(ctx, ae->u.var_name);
                    if (v && v->is_mut_param && is_owned_heap_kind(v->type.kind)) {
                        sb_puts(sb, "(*");
                        emit_var_ident(sb, ae->u.var_name);
                        sb_putc(sb, ')');
                    } else {
                        emit_ast_expr(ctx, ae);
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
            if (is_std_mod_expr(recv, "io")) {
                if (strcmp(meth, "read_file") == 0 && e->u.method_call.arg_count > 0) {
                    sb_puts(sb, "tas_io_read_file(");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                    sb_putc(sb, ')');
                    break;
                }
                if (strcmp(meth, "read_file_str") == 0 && e->u.method_call.arg_count > 0) {
                    sb_puts(sb, "tas_io_read_file_str(");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                    sb_putc(sb, ')');
                    break;
                }
                if (strcmp(meth, "file_exists") == 0 && e->u.method_call.arg_count > 0) {
                    sb_puts(sb, "tas_io_file_exists(");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                    sb_putc(sb, ')');
                    break;
                }
                if ((strcmp(meth, "write_bytes") == 0 || strcmp(meth, "write_exec") == 0) &&
                    e->u.method_call.arg_count >= 2) {
                    const char *cfn = strcmp(meth, "write_exec") == 0 ? "tas_io_write_exec" : "tas_io_write_bytes";
                    const TasExpr *arg_b = e->u.method_call.args[1].expr;
                    if (arg_b->kind == TAS_EXPR_VAR || arg_b->kind == TAS_EXPR_FIELD) {
                        bool is_mp = false;
                        if (arg_b->kind == TAS_EXPR_VAR) {
                            CgVar *v = cg_lookup(ctx, arg_b->u.var_name);
                            if (v && v->is_mut_param) is_mp = true;
                        }
                        sb_printf(sb, "%s(", cfn);
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                        sb_puts(sb, ", ");
                        if (is_mp) sb_putc(sb, '*');
                        emit_ast_expr(ctx, arg_b);
                        sb_putc(sb, ')');
                    } else {
                        int id = ctx->tmp_id++;
                        sb_printf(sb, "({ TasVecU8 _tb_%d = ", id);
                        emit_ast_expr(ctx, arg_b);
                        sb_printf(sb, "; bool _tr_%d = %s(", id, cfn);
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                        sb_printf(sb, ", _tb_%d); tas_vec_u8_free(&_tb_%d); _tr_%d; })", id, id, id);
                    }
                    break;
                }
                if (strcmp(meth, "eprintln") == 0 && e->u.method_call.arg_count > 0) {
                    const TasExpr *arg0 = e->u.method_call.args[0].expr;
                    TasType at = infer_expr_type(ctx, arg0);
                    if (at.kind == TAS_TY_STR) {
                        sb_puts(sb, "fprintf(stderr, \"%s\\n\", ");
                        emit_ast_expr(ctx, arg0);
                        sb_putc(sb, ')');
                    } else if (at.kind == TAS_TY_BOOL) {
                        sb_puts(sb, "fprintf(stderr, \"%s\\n\", (");
                        emit_ast_expr(ctx, arg0);
                        sb_puts(sb, ") ? \"true\" : \"false\")");
                    } else {
                        sb_puts(sb, "fprintf(stderr, \"%\" PRId64 \"\\n\", (int64_t)(");
                        emit_ast_expr(ctx, arg0);
                        sb_puts(sb, "))");
                    }
                    break;
                }
            }
            if (is_std_mod_expr(recv, "hash") && strcmp(meth, "crc32c") == 0 && e->u.method_call.arg_count > 0) {
                emit_bytes_arg_call(ctx, "tas_crc32c", "int64_t", e->u.method_call.args[0].expr);
                break;
            }
            if (is_std_mod_expr(recv, "crypto") && strcmp(meth, "sha256_into") == 0 && e->u.method_call.arg_count == 2) {
                const TasExpr *src = e->u.method_call.args[0].expr;
                const TasExpr *dst = e->u.method_call.args[1].expr;
                CgVar *sv = src->kind == TAS_EXPR_VAR ? cg_lookup(ctx, src->u.var_name) : NULL;
                CgVar *dv = dst->kind == TAS_EXPR_VAR ? cg_lookup(ctx, dst->u.var_name) : NULL;
                int id = ctx->tmp_id++;
                sb_printf(sb, "({ TasVecU8 _src_%d = ", id);
                if (sv && sv->is_mut_param) sb_putc(sb, '*');
                emit_ast_expr(ctx, src);
                sb_printf(sb, "; tas_sha256_into(_src_%d, ", id);
                if (dv && dv->is_mut_param) sb_putc(sb, '*');
                emit_ast_expr(ctx, dst);
                sb_puts(sb, "); ");
                if (src->kind != TAS_EXPR_VAR && src->kind != TAS_EXPR_FIELD)
                    sb_printf(sb, "tas_vec_u8_free(&_src_%d); ", id);
                sb_puts(sb, "})");
                break;
            }
            if (is_std_mod_expr(recv, "crypto") && strcmp(meth, "sha256_bytes") == 0 && e->u.method_call.arg_count > 0) {
                emit_bytes_arg_call(ctx, "tas_sha256_bytes", "TasVecU8", e->u.method_call.args[0].expr);
                break;
            }
            if (is_std_mod_expr(recv, "crypto") && strcmp(meth, "sha256_hex") == 0 && e->u.method_call.arg_count > 0) {
                emit_bytes_arg_call(ctx, "tas_sha256_hex", "const char *", e->u.method_call.args[0].expr);
                break;
            }
            if (is_std_mod_expr(recv, "encoding") && e->u.method_call.arg_count > 0) {
                if (strcmp(meth, "base64_encode") == 0) {
                    emit_bytes_arg_call(ctx, "tas_base64_encode", "TasVecU8", e->u.method_call.args[0].expr);
                    break;
                }
                if (strcmp(meth, "base64_decode") == 0) {
                    emit_bytes_arg_call(ctx, "tas_base64_decode", "TasVecU8", e->u.method_call.args[0].expr);
                    break;
                }
            }
            if (is_std_mod_expr(recv, "sort") && strcmp(meth, "i64") == 0 && e->u.method_call.arg_count > 0) {
                const TasExpr *ae = e->u.method_call.args[0].expr;
                bool is_p = false;
                if (ae && ae->kind == TAS_EXPR_VAR) {
                    CgVar *v = cg_lookup(ctx, ae->u.var_name);
                    if (v && v->is_mut_param) is_p = true;
                }
                sb_puts(sb, "tas_sort_i64(");
                if (!is_p) sb_putc(sb, '&');
                emit_ast_expr(ctx, ae);
                sb_putc(sb, ')');
                break;
            }
            if (is_std_mod_expr(recv, "json") && strcmp(meth, "parse") == 0 && e->u.method_call.arg_count > 0) {
                const TasExpr *ae = e->u.method_call.args[0].expr;
                TasType at = infer_expr_type(ctx, ae);
                if (at.kind == TAS_TY_STR) {
                    sb_puts(sb, "tas_json_parse_str(");
                    emit_ast_expr(ctx, ae);
                    sb_putc(sb, ')');
                } else {
                    emit_bytes_arg_call(ctx, "tas_json_parse_bytes", "TasJsonDoc", ae);
                }
                break;
            }
            if (recv && recv->kind == TAS_EXPR_VAR) {
                const char *rname = recv->u.var_name;
                if (strcmp(rname, "str") == 0) {
                    if (strcmp(meth, "slice") == 0 && e->u.method_call.arg_count >= 3) {
                        sb_puts(sb, "tas_str_slice(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_puts(sb, ", ");
                        emit_ast_expr(ctx, e->u.method_call.args[1].expr); sb_puts(sb, ", ");
                        emit_ast_expr(ctx, e->u.method_call.args[2].expr); sb_putc(sb, ')');
                    } else if (strcmp(meth, "eq") == 0 && e->u.method_call.arg_count >= 2) {
                        sb_puts(sb, "tas_str_eq(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_puts(sb, ", ");
                        emit_ast_expr(ctx, e->u.method_call.args[1].expr); sb_putc(sb, ')');
                    } else if (strcmp(meth, "concat") == 0 && e->u.method_call.arg_count >= 2) {
                        sb_puts(sb, "tas_str_concat(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_puts(sb, ", ");
                        emit_ast_expr(ctx, e->u.method_call.args[1].expr); sb_putc(sb, ')');
                    } else if (strcmp(meth, "from_bytes") == 0 && e->u.method_call.arg_count >= 1) {
                        emit_bytes_arg_call(ctx, "tas_str_from_bytes", "const char *", e->u.method_call.args[0].expr);
                    } else if (strcmp(meth, "from_i64") == 0 && e->u.method_call.arg_count >= 1) {
                        sb_puts(sb, "tas_str_from_i64(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_putc(sb, ')');
                    } else if (strcmp(meth, "starts_with") == 0 && e->u.method_call.arg_count >= 2) {
                        sb_puts(sb, "tas_str_starts_with(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_puts(sb, ", ");
                        emit_ast_expr(ctx, e->u.method_call.args[1].expr); sb_putc(sb, ')');
                    } else if (strcmp(meth, "ends_with") == 0 && e->u.method_call.arg_count >= 2) {
                        sb_puts(sb, "tas_str_ends_with(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_puts(sb, ", ");
                        emit_ast_expr(ctx, e->u.method_call.args[1].expr); sb_putc(sb, ')');
                    } else {
                        sb_puts(sb, "\"\"");
                    }
                    break;
                }
                if (strcmp(rname, "Vec") == 0) {
                    if (strcmp(meth, "with_capacity") == 0 && e->u.method_call.arg_count > 0) {
                        sb_puts(sb, "tas_vec_i64_new((size_t)(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                        sb_puts(sb, "))");
                    } else if (strcmp(meth, "zeroed") == 0 && e->u.method_call.arg_count > 0) {
                        sb_puts(sb, "tas_vec_i64_with_val((size_t)(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                        sb_puts(sb, "), 0LL)");
                    } else {
                        sb_puts(sb, "tas_vec_i64_new(0)");
                    }
                    break;
                }
                if (strcmp(rname, "StrVec") == 0) {
                    if (strcmp(meth, "with_capacity") == 0 && e->u.method_call.arg_count > 0) {
                        sb_puts(sb, "tas_vec_str_new((size_t)(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                        sb_puts(sb, "))");
                    } else {
                        sb_puts(sb, "tas_vec_str_new(0)");
                    }
                    break;
                }
                if (strcmp(rname, "Bytes") == 0) {
                    if (strcmp(meth, "zeroed") == 0 && e->u.method_call.arg_count > 0) {
                        sb_puts(sb, "tas_vec_u8_with_val((size_t)(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                        sb_puts(sb, "), 0)");
                    } else if (strcmp(meth, "with_capacity") == 0 && e->u.method_call.arg_count > 0) {
                        sb_puts(sb, "tas_vec_u8_new((size_t)(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                        sb_puts(sb, "))");
                    } else {
                        sb_puts(sb, "tas_vec_u8_new(0)");
                    }
                    break;
                }
                if (strcmp(rname, "HashMap") == 0) {
                    if (strcmp(meth, "with_capacity") == 0 && e->u.method_call.arg_count > 0) {
                        sb_puts(sb, "tas_hashmap_with_capacity(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                        sb_putc(sb, ')');
                    } else {
                        sb_puts(sb, "tas_hashmap_new()");
                    }
                    break;
                }
                if (strcmp(rname, "StrMap") == 0) {
                    if (strcmp(meth, "with_capacity") == 0 && e->u.method_call.arg_count > 0) {
                        sb_puts(sb, "tas_strmap_with_capacity(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                        sb_putc(sb, ')');
                    } else {
                        sb_puts(sb, "tas_strmap_new()");
                    }
                    break;
                }
                if (strcmp(rname, "BinaryHeap") == 0) {
                    if (strcmp(meth, "with_capacity") == 0 && e->u.method_call.arg_count > 0) {
                        sb_puts(sb, "tas_heap_with_capacity(");
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                        sb_putc(sb, ')');
                    } else {
                        sb_puts(sb, "tas_heap_new()");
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
                    } else if (strcmp(meth, "str") == 0 && e->u.method_call.arg_count > 0) {
                        sb_puts(sb, "tas_args_str(");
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

            if (rt.kind == TAS_TY_STR) {
                if (strcmp(meth, "len") == 0) {
                    sb_puts(sb, "tas_str_len("); emit_ast_expr(ctx, recv); sb_putc(sb, ')');
                } else if (strcmp(meth, "byte_at") == 0 && e->u.method_call.arg_count >= 1) {
                    sb_puts(sb, "tas_str_byte_at("); emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_putc(sb, ')');
                } else {
                    sb_puts(sb, "0");
                }
            } else if (rt.kind == TAS_TY_HASHMAP) {
                if (strcmp(meth, "insert") == 0 && e->u.method_call.arg_count >= 2) {
                    sb_puts(sb, "tas_hashmap_insert(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[1].expr); sb_putc(sb, ')');
                } else if (strcmp(meth, "get") == 0 && e->u.method_call.arg_count >= 1) {
                    sb_puts(sb, "tas_hashmap_get_or(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_puts(sb, ", 0LL)");
                } else if (strcmp(meth, "get_or") == 0 && e->u.method_call.arg_count >= 2) {
                    sb_puts(sb, "tas_hashmap_get_or(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[1].expr); sb_putc(sb, ')');
                } else if ((strcmp(meth, "contains") == 0 || strcmp(meth, "has") == 0) &&
                           e->u.method_call.arg_count >= 1) {
                    sb_puts(sb, "tas_hashmap_contains(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_putc(sb, ')');
                } else if (strcmp(meth, "remove") == 0 && e->u.method_call.arg_count >= 1) {
                    sb_puts(sb, "tas_hashmap_remove(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_putc(sb, ')');
                } else if (strcmp(meth, "len") == 0) {
                    sb_puts(sb, "(int64_t)(("); emit_ast_expr(ctx, recv);
                    sb_puts(sb, is_ptr ? ")->len)" : ").len)");
                } else {
                    sb_puts(sb, "0");
                }
            } else if (rt.kind == TAS_TY_STRMAP) {
                if (strcmp(meth, "insert") == 0 && e->u.method_call.arg_count >= 2) {
                    sb_puts(sb, "tas_strmap_insert(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[1].expr); sb_putc(sb, ')');
                } else if (strcmp(meth, "get") == 0 && e->u.method_call.arg_count >= 1) {
                    sb_puts(sb, "tas_strmap_get_or(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_puts(sb, ", 0LL)");
                } else if (strcmp(meth, "get_or") == 0 && e->u.method_call.arg_count >= 2) {
                    sb_puts(sb, "tas_strmap_get_or(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[1].expr); sb_putc(sb, ')');
                } else if ((strcmp(meth, "has") == 0 || strcmp(meth, "contains") == 0) &&
                           e->u.method_call.arg_count >= 1) {
                    sb_puts(sb, "tas_strmap_has(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_putc(sb, ')');
                } else if (strcmp(meth, "len") == 0) {
                    sb_puts(sb, "(int64_t)(("); emit_ast_expr(ctx, recv);
                    sb_puts(sb, is_ptr ? ")->len)" : ").len)");
                } else {
                    sb_puts(sb, "0");
                }
            } else if (rt.kind == TAS_TY_BINARY_HEAP) {
                if (strcmp(meth, "push") == 0 && e->u.method_call.arg_count >= 1) {
                    sb_puts(sb, "tas_heap_push(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_putc(sb, ')');
                } else if (strcmp(meth, "pop") == 0) {
                    sb_puts(sb, "tas_heap_pop(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_putc(sb, ')');
                } else if (strcmp(meth, "peek") == 0) {
                    sb_puts(sb, "tas_heap_peek(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_putc(sb, ')');
                } else if (strcmp(meth, "len") == 0) {
                    sb_puts(sb, "(int64_t)(("); emit_ast_expr(ctx, recv);
                    sb_puts(sb, is_ptr ? ")->len)" : ").len)");
                } else {
                    sb_puts(sb, "0");
                }
            } else if (rt.kind == TAS_TY_JSON_DOC) {
                bool rval = (!recv || recv->kind != TAS_EXPR_VAR);
                if (rval) {
                    int id = ctx->tmp_id++;
                    if (strcmp(meth, "is_valid") == 0) {
                        sb_printf(sb, "({ TasJsonDoc _jd_%d = ", id); emit_ast_expr(ctx, recv);
                        sb_printf(sb, "; bool _jr_%d = _jd_%d.valid; tas_json_free(&_jd_%d); _jr_%d; })", id, id, id, id);
                    } else if (strcmp(meth, "len") == 0) {
                        sb_printf(sb, "({ TasJsonDoc _jd_%d = ", id); emit_ast_expr(ctx, recv);
                        sb_printf(sb, "; int64_t _jr_%d = _jd_%d.len; tas_json_free(&_jd_%d); _jr_%d; })", id, id, id, id);
                    } else if (strcmp(meth, "kind") == 0) {
                        sb_printf(sb, "({ TasJsonDoc _jd_%d = ", id); emit_ast_expr(ctx, recv);
                        sb_printf(sb, "; int64_t _jr_%d = _jd_%d.kind; tas_json_free(&_jd_%d); _jr_%d; })", id, id, id, id);
                    } else if (strcmp(meth, "get_i64") == 0 && e->u.method_call.arg_count >= 1) {
                        sb_printf(sb, "({ TasJsonDoc _jd_%d = ", id); emit_ast_expr(ctx, recv);
                        sb_printf(sb, "; int64_t _jr_%d = tas_json_get_i64(&_jd_%d, ", id, id);
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                        sb_printf(sb, "); tas_json_free(&_jd_%d); _jr_%d; })", id, id);
                    } else if (strcmp(meth, "at_i64") == 0 && e->u.method_call.arg_count >= 1) {
                        sb_printf(sb, "({ TasJsonDoc _jd_%d = ", id); emit_ast_expr(ctx, recv);
                        sb_printf(sb, "; int64_t _jr_%d = tas_json_at_i64(&_jd_%d, ", id, id);
                        emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                        sb_printf(sb, "); tas_json_free(&_jd_%d); _jr_%d; })", id, id);
                    } else {
                        sb_puts(sb, "0");
                    }
                } else if (strcmp(meth, "is_valid") == 0) {
                    sb_puts(sb, "(("); emit_ast_expr(ctx, recv);
                    sb_puts(sb, is_ptr ? ")->valid)" : ").valid)");
                } else if (strcmp(meth, "len") == 0) {
                    sb_puts(sb, "(("); emit_ast_expr(ctx, recv);
                    sb_puts(sb, is_ptr ? ")->len)" : ").len)");
                } else if (strcmp(meth, "kind") == 0) {
                    sb_puts(sb, "(("); emit_ast_expr(ctx, recv);
                    sb_puts(sb, is_ptr ? ")->kind)" : ").kind)");
                } else if (strcmp(meth, "get_i64") == 0 && e->u.method_call.arg_count >= 1) {
                    sb_puts(sb, "tas_json_get_i64(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_putc(sb, ')');
                } else if (strcmp(meth, "at_i64") == 0 && e->u.method_call.arg_count >= 1) {
                    sb_puts(sb, "tas_json_at_i64(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_putc(sb, ')');
                } else {
                    sb_puts(sb, "0");
                }
            } else if (rt.kind == TAS_TY_VEC_STR) {
                if (strcmp(meth, "push") == 0 && e->u.method_call.arg_count > 0) {
                    sb_puts(sb, "tas_vec_str_push(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_putc(sb, ')');
                } else if (strcmp(meth, "pop") == 0) {
                    sb_puts(sb, "tas_vec_str_pop(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_putc(sb, ')');
                } else if (strcmp(meth, "clear") == 0) {
                    sb_puts(sb, "tas_vec_str_clear(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_putc(sb, ')');
                } else if (strcmp(meth, "len") == 0) {
                    sb_puts(sb, "(int64_t)(("); emit_ast_expr(ctx, recv);
                    sb_puts(sb, is_ptr ? ")->len)" : ").len)");
                } else {
                    sb_puts(sb, "0");
                }
            } else if (rt.kind == TAS_TY_BYTES) {
                if (strcmp(meth, "len") == 0) {
                    sb_puts(sb, "(int64_t)(("); emit_ast_expr(ctx, recv);
                    sb_puts(sb, is_ptr ? ")->len)" : ").len)");
                } else if (strcmp(meth, "push") == 0 && e->u.method_call.arg_count > 0) {
                    sb_puts(sb, "tas_vec_u8_push(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_putc(sb, ')');
                } else if (strcmp(meth, "push_u32_le") == 0 && e->u.method_call.arg_count > 0) {
                    sb_puts(sb, "tas_vec_u8_push_u32_le(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_putc(sb, ')');
                } else if (strcmp(meth, "push_u64_le") == 0 && e->u.method_call.arg_count > 0) {
                    sb_puts(sb, "tas_vec_u8_push_u64_le(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_putc(sb, ')');
                } else if (strcmp(meth, "push_bytes") == 0 && e->u.method_call.arg_count > 0) {
                    const TasExpr *ob = e->u.method_call.args[0].expr;
                    if (ob->kind == TAS_EXPR_VAR || ob->kind == TAS_EXPR_FIELD) {
                        bool ob_mp = false;
                        if (ob->kind == TAS_EXPR_VAR) {
                            CgVar *ov = cg_lookup(ctx, ob->u.var_name);
                            if (ov && ov->is_mut_param) ob_mp = true;
                        }
                        sb_puts(sb, "tas_vec_u8_push_bytes(");
                        if (!is_ptr) sb_putc(sb, '&');
                        emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                        if (ob_mp) sb_putc(sb, '*');
                        emit_ast_expr(ctx, ob); sb_putc(sb, ')');
                    } else {
                        int id = ctx->tmp_id++;
                        sb_printf(sb, "({ TasVecU8 _pb_%d = ", id);
                        emit_ast_expr(ctx, ob);
                        sb_puts(sb, "; tas_vec_u8_push_bytes(");
                        if (!is_ptr) sb_putc(sb, '&');
                        emit_ast_expr(ctx, recv);
                        sb_printf(sb, ", _pb_%d); tas_vec_u8_free(&_pb_%d); })", id, id);
                    }
                } else if (strcmp(meth, "push_str") == 0 && e->u.method_call.arg_count > 0) {
                    sb_puts(sb, "tas_vec_u8_push_str(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_putc(sb, ')');
                } else if (strcmp(meth, "set_u32_le") == 0 && e->u.method_call.arg_count >= 2) {
                    sb_puts(sb, "tas_vec_u8_set_u32_le(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[1].expr); sb_putc(sb, ')');
                } else if (strcmp(meth, "set_u64_le") == 0 && e->u.method_call.arg_count >= 2) {
                    sb_puts(sb, "tas_vec_u8_set_u64_le(");
                    if (!is_ptr) sb_putc(sb, '&');
                    emit_ast_expr(ctx, recv); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[0].expr); sb_puts(sb, ", ");
                    emit_ast_expr(ctx, e->u.method_call.args[1].expr); sb_putc(sb, ')');
                } else {
                    sb_puts(sb, "0");
                }
            } else if (strcmp(meth, "len") == 0) {
                sb_puts(sb, "(int64_t)((");
                emit_ast_expr(ctx, recv);
                sb_puts(sb, is_ptr ? ")->len)" : ").len)");
            } else if (strcmp(meth, "push") == 0 && e->u.method_call.arg_count > 0) {
                sb_puts(sb, "tas_vec_i64_push(");
                if (!is_ptr) sb_putc(sb, '&');
                emit_ast_expr(ctx, recv);
                sb_puts(sb, ", ");
                emit_ast_expr(ctx, e->u.method_call.args[0].expr);
                sb_putc(sb, ')');
            } else if (strcmp(meth, "pop") == 0) {
                sb_puts(sb, "tas_vec_i64_pop(");
                if (!is_ptr) sb_putc(sb, '&');
                emit_ast_expr(ctx, recv);
                sb_putc(sb, ')');
            } else if (strcmp(meth, "clear") == 0) {
                sb_puts(sb, "tas_vec_i64_clear(");
                if (!is_ptr) sb_putc(sb, '&');
                emit_ast_expr(ctx, recv);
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
            sb_putc(sb, '(');
            emit_ast_expr(ctx, recv);
            sb_puts(sb, ").");
            emit_var_ident(sb, e->u.field.field);
            break;
        }
        case TAS_EXPR_STRUCT_LIT: {
            const char *sname = e->u.struct_lit.struct_name;
            const TasStruct *st = find_struct_local(ctx->prog, sname);
            int id = ctx->tmp_id++;
            sb_printf(sb, "({ TasStruct_%s _sl_%d = tas_struct_default_%s(); ", sname, id, sname);
            for (size_t i = 0; i < e->u.struct_lit.init_count; i++) {
                const char *fn = e->u.struct_lit.inits[i].name;
                const TasExpr *fv = e->u.struct_lit.inits[i].value;
                const TasStructField *sf = tas_find_struct_field(st, fn, NULL);
                TasType fty = sf ? sf->type : infer_expr_type(ctx, fv);
                sb_printf(sb, "_sl_%d.", id);
                emit_var_ident(sb, fn);
                sb_puts(sb, " = ");
                if (is_owned_heap_type(ctx->prog, fty) &&
                    (fv->kind == TAS_EXPR_VAR || fv->kind == TAS_EXPR_FIELD)) {
                    cg_emit_cloned_expr(ctx, fv, fty);
                } else {
                    emit_ast_expr(ctx, fv);
                }
                sb_puts(sb, "; ");
            }
            sb_printf(sb, "_sl_%d; })", id);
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
                sb_printf(sb, " %s = %s;\n", res_name, is_aggregate_c_type(bt) ? "{0}" : "0");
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
                const char *z = is_aggregate_c_type(rt) ? "{0}" : "0";
                sb_puts(sb, "    "); emit_ast_type(ctx->prog, sb, rt, false);
                sb_printf(sb, " %s = %s, %s = %s, %s = %s;\n", lv, z, rv, z, res, z);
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
                sb_puts(sb, "    "); emit_ast_type(ctx->prog, sb, mt, false);
                sb_printf(sb, " %s = %s;\n", res, is_aggregate_c_type(mt) ? "{0}" : "0");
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
    size_t start_var_idx = ctx->var_count;

    for (size_t i = 0; i < b->count; i++) {
        emit_ast_stmt(ctx, b->stmts[i], indent);

        /* Sound early last-use drop: if a local owned variable declared directly in this
           block is never referenced in any subsequent statement or tail_expr, free it
           immediately after its last-use statement (reducing Peak RSS on pipelines like
           base64 encode -> decode without altering semantics). */
        if (i + 1 < b->count &&
            b->stmts[i]->kind != TAS_STMT_RETURN &&
            b->stmts[i]->kind != TAS_STMT_BECOME &&
            b->stmts[i]->kind != TAS_STMT_BREAK &&
            b->stmts[i]->kind != TAS_STMT_CONTINUE) {
            for (size_t vi = ctx->var_count; vi > start_var_idx; vi--) {
                CgVar *v = &ctx->vars[vi - 1];
                if (v->scope_depth != my_depth || !v->owned_heap) continue;
                bool used_later = expr_mentions_var(b->tail_expr, v->name);
                for (size_t k = i + 1; !used_later && k < b->count; k++) {
                    if (stmt_mentions_var(b->stmts[k], v->name)) used_later = true;
                }
                if (!used_later && is_owned_heap_type(ctx->prog, v->type)) {
                    sb_indent(ctx->sb, indent);
                    emit_owned_free_fn_name(ctx->sb, v->type);
                    sb_puts(ctx->sb, "(&");
                    emit_var_ident(ctx->sb, v->name);
                    sb_puts(ctx->sb, ");\n");
                    v->owned_heap = false; /* already freed; skip redundant scope-exit free */
                }
            }
        }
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
            bool owned = is_owned_heap_type(ctx->prog, ty);
            bool need_clone = owned && s->u.let_s.init &&
                              (s->u.let_s.init->kind == TAS_EXPR_VAR || s->u.let_s.init->kind == TAS_EXPR_FIELD);

            sb_indent(sb, indent);
            emit_ast_type(ctx->prog, sb, ty, false);
            sb_putc(sb, ' ');
            emit_var_ident(sb, s->u.let_s.name);
            if (s->u.let_s.init) {
                sb_puts(sb, " = ");
                if (need_clone) {
                    cg_emit_cloned_expr(ctx, s->u.let_s.init, ty);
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
            bool deref = (v && v->is_mut_param && !is_owned_heap_kind(v->type.kind));
            if (s->u.assign_s.op == TAS_ASSIGN_EQ) {
                if (v && is_owned_heap_type(ctx->prog, v->type)) {
                    /* Evaluate/clone RHS into a temporary BEFORE freeing LHS (safe for self-assign v = v!) */
                    int id = ctx->tmp_id++;
                    sb_indent(sb, indent);
                    sb_puts(sb, "{\n");
                    sb_indent(sb, indent + 1);
                    emit_ast_type(ctx->prog, sb, v->type, false);
                    sb_printf(sb, " _asgn_%d = ", id);
                    if (s->u.assign_s.value &&
                        (s->u.assign_s.value->kind == TAS_EXPR_VAR || s->u.assign_s.value->kind == TAS_EXPR_FIELD)) {
                        cg_emit_cloned_expr(ctx, s->u.assign_s.value, v->type);
                    } else {
                        emit_ast_expr(ctx, s->u.assign_s.value);
                    }
                    sb_puts(sb, ";\n");
                    if (v->owned_heap || v->is_mut_param) {
                        sb_indent(sb, indent + 1);
                        emit_owned_free_fn_name(sb, v->type);
                        sb_putc(sb, '(');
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
        case TAS_STMT_FIELD_ASSIGN: {
            TasType ft = infer_expr_type(ctx, s->u.field_assign_s.target);
            if (s->u.field_assign_s.op == TAS_ASSIGN_EQ) {
                if (is_owned_heap_type(ctx->prog, ft)) {
                    int id = ctx->tmp_id++;
                    sb_indent(sb, indent);
                    sb_puts(sb, "{\n");
                    sb_indent(sb, indent + 1);
                    emit_ast_type(ctx->prog, sb, ft, false);
                    sb_printf(sb, " _fasgn_%d = ", id);
                    if (s->u.field_assign_s.value &&
                        (s->u.field_assign_s.value->kind == TAS_EXPR_VAR ||
                         s->u.field_assign_s.value->kind == TAS_EXPR_FIELD)) {
                        cg_emit_cloned_expr(ctx, s->u.field_assign_s.value, ft);
                    } else {
                        emit_ast_expr(ctx, s->u.field_assign_s.value);
                    }
                    sb_puts(sb, ";\n");
                    sb_indent(sb, indent + 1);
                    emit_owned_free_fn_name(sb, ft);
                    sb_puts(sb, "(&(");
                    emit_ast_expr(ctx, s->u.field_assign_s.target);
                    sb_puts(sb, "));\n");
                    sb_indent(sb, indent + 1);
                    emit_ast_expr(ctx, s->u.field_assign_s.target);
                    sb_printf(sb, " = _fasgn_%d;\n", id);
                    sb_indent(sb, indent);
                    sb_puts(sb, "}\n");
                } else {
                    sb_indent(sb, indent);
                    emit_ast_expr(ctx, s->u.field_assign_s.target);
                    sb_puts(sb, " = ");
                    emit_ast_expr(ctx, s->u.field_assign_s.value);
                    sb_puts(sb, ";\n");
                }
            } else {
                const char *sym = (s->u.field_assign_s.op == TAS_ASSIGN_ADD) ? "+" :
                                  (s->u.field_assign_s.op == TAS_ASSIGN_SUB ? "-" : "*");
                sb_indent(sb, indent);
                emit_ast_expr(ctx, s->u.field_assign_s.target);
                sb_puts(sb, " = (int64_t)((uint64_t)(");
                emit_ast_expr(ctx, s->u.field_assign_s.target);
                sb_printf(sb, ") %s (uint64_t)(", sym);
                emit_ast_expr(ctx, s->u.field_assign_s.value);
                sb_puts(sb, "));\n");
            }
            break;
        }
        case TAS_STMT_INDEX_ASSIGN: {
            bool is_ptr = false;
            TasType bt = { TAS_TY_VEC_I64, NULL };
            if (s->u.index_assign_s.base_expr) {
                bt = infer_expr_type(ctx, s->u.index_assign_s.base_expr);
                if (s->u.index_assign_s.base_expr->kind == TAS_EXPR_VAR) {
                    CgVar *v = cg_lookup(ctx, s->u.index_assign_s.base_expr->u.var_name);
                    if (v && v->is_mut_param) is_ptr = true;
                }
            } else if (s->u.index_assign_s.base_name) {
                CgVar *v = cg_lookup(ctx, s->u.index_assign_s.base_name);
                if (v) { bt = v->type; is_ptr = v->is_mut_param; }
            }
            sb_indent(sb, indent);
            sb_putc(sb, '(');
            if (s->u.index_assign_s.base_expr) {
                emit_ast_expr(ctx, s->u.index_assign_s.base_expr);
            } else {
                emit_var_ident(sb, s->u.index_assign_s.base_name);
            }
            sb_puts(sb, is_ptr ? ")->data[" : ").data[");
            emit_ast_expr(ctx, s->u.index_assign_s.index);
            if (bt.kind == TAS_TY_BYTES) {
                sb_puts(sb, "] = (uint8_t)(");
                emit_ast_expr(ctx, s->u.index_assign_s.value);
                sb_puts(sb, ");\n");
            } else if (bt.kind == TAS_TY_VEC_STR) {
                sb_puts(sb, "] = (");
                emit_ast_expr(ctx, s->u.index_assign_s.value);
                sb_puts(sb, ");\n");
            } else {
                sb_puts(sb, "] = (int64_t)(");
                emit_ast_expr(ctx, s->u.index_assign_s.value);
                sb_puts(sb, ");\n");
            }
            break;
        }
        case TAS_STMT_BREAK:
            if (ctx->loop_depth_count > 0) {
                int ld = ctx->loop_depths[ctx->loop_depth_count - 1];
                cg_emit_scope_frees(ctx, ld, NULL, indent);
                cg_emit_cleanups_above(ctx, ld, indent);
            }
            sb_indent(sb, indent);
            sb_puts(sb, "break;\n");
            break;
        case TAS_STMT_CONTINUE:
            if (ctx->loop_depth_count > 0) {
                int ld = ctx->loop_depths[ctx->loop_depth_count - 1];
                cg_emit_scope_frees(ctx, ld, NULL, indent);
                cg_emit_cleanups_above(ctx, ld, indent);
            }
            sb_indent(sb, indent);
            sb_puts(sb, "continue;\n");
            break;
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
            if (ctx->loop_depth_count < MAX_CG_SCOPES) {
                ctx->loop_depths[ctx->loop_depth_count++] = ctx->scope_depth + 1;
            }
            emit_ast_block_stmts(ctx, &s->u.while_s.body, indent + 1, false, NULL);
            if (ctx->loop_depth_count > 0) ctx->loop_depth_count--;
            sb_indent(sb, indent);
            sb_puts(sb, "}\n");
            break;
        case TAS_STMT_FOR: {
            /* General counted-loop capacity hoisting:
               `for iv in start..end { v.push(expr) }` -> reserve once before loop,
               direct stores into `v.data`, update `v.len` once after loop. */
            const TasExpr *single_expr = NULL;
            if (s->u.for_s.body.count == 1 && !s->u.for_s.body.tail_expr &&
                s->u.for_s.body.stmts[0]->kind == TAS_STMT_EXPR) {
                single_expr = s->u.for_s.body.stmts[0]->u.expr_s.expr;
            } else if (s->u.for_s.body.count == 0 && s->u.for_s.body.tail_expr) {
                single_expr = s->u.for_s.body.tail_expr;
            }
            if (!s->u.for_s.inclusive && single_expr && single_expr->kind == TAS_EXPR_METHOD_CALL) {
                const TasExpr *mc = single_expr;
                if (mc->u.method_call.receiver && mc->u.method_call.receiver->kind == TAS_EXPR_VAR &&
                    strcmp(mc->u.method_call.method, "push") == 0 && mc->u.method_call.arg_count == 1) {
                    const char *vname = mc->u.method_call.receiver->u.var_name;
                    CgVar *vv = cg_lookup(ctx, vname);
                    if (vv && vv->type.kind == TAS_TY_VEC_I64 &&
                        strcmp(vname, s->u.for_s.var_name) != 0 &&
                        !expr_mentions_var(mc->u.method_call.args[0].expr, vname)) {
                        int id = ctx->tmp_id++;
                        bool vp = vv->is_mut_param;
                        sb_indent(sb, indent);
                        sb_puts(sb, "{\n");
                        sb_indent(sb, indent + 1);
                        sb_printf(sb, "int64_t _fstart_%d = ", id);
                        emit_ast_expr(ctx, s->u.for_s.start);
                        sb_printf(sb, ", _fend_%d = ", id);
                        emit_ast_expr(ctx, s->u.for_s.end);
                        sb_puts(sb, ";\n");
                        sb_indent(sb, indent + 1);
                        sb_printf(sb, "if (_fend_%d > _fstart_%d) {\n", id, id);
                        sb_indent(sb, indent + 2);
                        sb_printf(sb, "size_t _fcnt_%d = (size_t)((uint64_t)_fend_%d - (uint64_t)_fstart_%d);\n", id, id, id);
                        sb_indent(sb, indent + 2);
                        sb_puts(sb, "tas_vec_i64_reserve(");
                        if (!vp) sb_putc(sb, '&');
                        emit_var_ident(sb, vname);
                        sb_puts(sb, ", ");
                        emit_var_ident(sb, vname);
                        sb_printf(sb, "%slen + _fcnt_%d);\n", vp ? "->" : ".", id);
                        sb_indent(sb, indent + 2);
                        sb_printf(sb, "int64_t * restrict _fdst_%d = ", id);
                        emit_var_ident(sb, vname);
                        sb_puts(sb, vp ? "->data + " : ".data + ");
                        emit_var_ident(sb, vname);
                        sb_puts(sb, vp ? "->len;\n" : ".len;\n");
                        sb_indent(sb, indent + 2);
                        sb_printf(sb, "size_t _fk_%d = 0;\n", id);
                        sb_indent(sb, indent + 2);
                        sb_puts(sb, "for (int64_t ");
                        emit_var_ident(sb, s->u.for_s.var_name);
                        sb_printf(sb, " = _fstart_%d; ", id);
                        emit_var_ident(sb, s->u.for_s.var_name);
                        sb_printf(sb, " < _fend_%d; ", id);
                        emit_var_ident(sb, s->u.for_s.var_name);
                        sb_puts(sb, "++) {\n");
                        ctx->scope_depth++;
                        cg_push_var(ctx, s->u.for_s.var_name, (TasType){ TAS_TY_I64, NULL }, false, false);
                        sb_indent(sb, indent + 3);
                        sb_printf(sb, "_fdst_%d[_fk_%d++] = ", id, id);
                        emit_ast_expr(ctx, mc->u.method_call.args[0].expr);
                        sb_puts(sb, ";\n");
                        cg_pop_scope(ctx, ctx->scope_depth);
                        ctx->scope_depth--;
                        sb_indent(sb, indent + 2);
                        sb_puts(sb, "}\n");
                        sb_indent(sb, indent + 2);
                        emit_var_ident(sb, vname);
                        sb_printf(sb, "%slen += _fcnt_%d;\n", vp ? "->" : ".", id);
                        sb_indent(sb, indent + 1);
                        sb_puts(sb, "}\n");
                        sb_indent(sb, indent);
                        sb_puts(sb, "}\n");
                        break;
                    }
                }
            }
            int id = ctx->tmp_id++;
            sb_indent(sb, indent);
            sb_puts(sb, "{\n");
            sb_indent(sb, indent + 1);
            sb_printf(sb, "int64_t _fend_%d = ", id);
            emit_ast_expr(ctx, s->u.for_s.end);
            sb_puts(sb, ";\n");
            if (!s->u.for_s.inclusive) {
                sb_indent(sb, indent + 1);
                sb_puts(sb, "for (int64_t ");
                emit_var_ident(sb, s->u.for_s.var_name);
                sb_puts(sb, " = ");
                emit_ast_expr(ctx, s->u.for_s.start);
                sb_puts(sb, "; ");
                emit_var_ident(sb, s->u.for_s.var_name);
                sb_printf(sb, " < _fend_%d; ", id);
                emit_var_ident(sb, s->u.for_s.var_name);
                sb_puts(sb, "++) {\n");
            } else {
                sb_indent(sb, indent + 1);
                sb_printf(sb, "int64_t _fst_%d = ", id);
                emit_ast_expr(ctx, s->u.for_s.start);
                sb_puts(sb, ";\n");
                sb_indent(sb, indent + 1);
                sb_printf(sb, "bool _fgo_%d = (_fst_%d <= _fend_%d);\n", id, id, id);
                sb_indent(sb, indent + 1);
                sb_puts(sb, "for (int64_t ");
                emit_var_ident(sb, s->u.for_s.var_name);
                sb_printf(sb, " = _fst_%d; _fgo_%d; _fgo_%d = (", id, id, id);
                emit_var_ident(sb, s->u.for_s.var_name);
                sb_printf(sb, " < _fend_%d), ", id);
                emit_var_ident(sb, s->u.for_s.var_name);
                sb_printf(sb, " = _fgo_%d ? (int64_t)((uint64_t)", id);
                emit_var_ident(sb, s->u.for_s.var_name);
                sb_puts(sb, " + 1ULL) : ");
                emit_var_ident(sb, s->u.for_s.var_name);
                sb_puts(sb, ") {\n");
            }
            ctx->scope_depth++;
            cg_push_var(ctx, s->u.for_s.var_name, (TasType){ TAS_TY_I64, NULL }, false, false);
            if (ctx->loop_depth_count < MAX_CG_SCOPES) {
                ctx->loop_depths[ctx->loop_depth_count++] = ctx->scope_depth + 1;
            }
            emit_ast_block_stmts(ctx, &s->u.for_s.body, indent + 2, false, NULL);
            if (ctx->loop_depth_count > 0) ctx->loop_depth_count--;
            cg_pop_scope(ctx, ctx->scope_depth);
            ctx->scope_depth--;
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
                TasType lt = infer_expr_type(ctx, s->u.assert_s.cond);
                TasType rt = infer_expr_type(ctx, s->u.assert_s.rhs);
                if (lt.kind == TAS_TY_STR || rt.kind == TAS_TY_STR) {
                    sb_printf(sb, "{ const char *_al_%d = (", id);
                    emit_ast_expr(ctx, s->u.assert_s.cond);
                    sb_printf(sb, "), *_ar_%d = (", id);
                    emit_ast_expr(ctx, s->u.assert_s.rhs);
                    sb_printf(sb, "); if (!tas_str_eq(_al_%d, _ar_%d)) { fprintf(stderr, \"assert_eq failed at line %d: '%%s' != '%%s'\\n\", _al_%d ? _al_%d : \"(null)\", _ar_%d ? _ar_%d : \"(null)\"); exit(1); } }\n",
                              id, id, s->line, id, id, id, id);
                } else {
                    sb_printf(sb, "{ int64_t _al_%d = (int64_t)(", id);
                    emit_ast_expr(ctx, s->u.assert_s.cond);
                    sb_printf(sb, "), _ar_%d = (int64_t)(", id);
                    emit_ast_expr(ctx, s->u.assert_s.rhs);
                    sb_printf(sb, "); if (_al_%d != _ar_%d) { fprintf(stderr, \"assert_eq failed at line %d: %%\" PRId64 \" != %%\" PRId64 \"\\n\", _al_%d, _ar_%d); exit(1); } }\n",
                              id, id, s->line, id, id);
                }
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

static void emit_struct_def_topo(const TasProgram *prog, size_t idx, uint8_t *state, StrBuf *sb) {
    if (idx >= prog->struct_count || state[idx] != 0) return;
    state[idx] = 1; /* visiting */
    const TasStruct *st = &prog->structs[idx];
    for (size_t fi = 0; fi < st->field_count; fi++) {
        if (st->fields[fi].type.kind == TAS_TY_STRUCT && st->fields[fi].type.enum_name) {
            for (size_t j = 0; j < prog->struct_count; j++) {
                if (strcmp(prog->structs[j].name, st->fields[fi].type.enum_name) == 0) {
                    emit_struct_def_topo(prog, j, state, sb);
                    break;
                }
            }
        }
    }
    state[idx] = 2; /* emitted */

    sb_printf(sb, "typedef struct TasStruct_%s {\n", st->name);
    if (st->field_count == 0) {
        sb_puts(sb, "    int _dummy;\n");
    } else {
        for (size_t fi = 0; fi < st->field_count; fi++) {
            sb_puts(sb, "    ");
            emit_ast_type(prog, sb, st->fields[fi].type, false);
            sb_putc(sb, ' ');
            emit_var_ident(sb, st->fields[fi].name);
            sb_puts(sb, ";\n");
        }
    }
    sb_printf(sb, "} TasStruct_%s;\n", st->name);

    sb_printf(sb, "static inline TasStruct_%s tas_struct_default_%s(void) {\n"
                  "    TasStruct_%s s = {0};\n", st->name, st->name, st->name);
    for (size_t fi = 0; fi < st->field_count; fi++) {
        TasType ft = st->fields[fi].type;
        if (ft.kind == TAS_TY_STR) {
            sb_puts(sb, "    s."); emit_var_ident(sb, st->fields[fi].name); sb_puts(sb, " = \"\";\n");
        } else if (ft.kind == TAS_TY_STRUCT) {
            sb_puts(sb, "    s."); emit_var_ident(sb, st->fields[fi].name);
            sb_printf(sb, " = tas_struct_default_%s();\n", ft.enum_name);
        }
    }
    sb_puts(sb, "    return s;\n}\n");

    sb_printf(sb, "static inline TasStruct_%s tas_struct_clone_%s(TasStruct_%s src) {\n"
                  "    TasStruct_%s dst = src;\n", st->name, st->name, st->name, st->name);
    for (size_t fi = 0; fi < st->field_count; fi++) {
        TasType ft = st->fields[fi].type;
        if (is_owned_heap_type(prog, ft)) {
            sb_puts(sb, "    dst."); emit_var_ident(sb, st->fields[fi].name); sb_puts(sb, " = ");
            emit_owned_clone_fn_name(sb, ft); sb_puts(sb, "(src.");
            emit_var_ident(sb, st->fields[fi].name); sb_puts(sb, ");\n");
        }
    }
    sb_puts(sb, "    return dst;\n}\n");

    sb_printf(sb, "static inline void tas_struct_free_%s(TasStruct_%s *s) {\n"
                  "    if (!s) return;\n", st->name, st->name);
    for (size_t fi = 0; fi < st->field_count; fi++) {
        TasType ft = st->fields[fi].type;
        if (is_owned_heap_type(prog, ft)) {
            sb_puts(sb, "    "); emit_owned_free_fn_name(sb, ft); sb_puts(sb, "(&s->");
            emit_var_ident(sb, st->fields[fi].name); sb_puts(sb, ");\n");
        }
    }
    sb_puts(sb, "    memset(s, 0, sizeof(*s));\n}\n\n");
}

bool tas_emit_ast_c_source(const TasProgram *prog, char **out_src, size_t *out_len) {
    if (!prog || !out_src) {
        tas_backend_set_error("tas_emit_ast_c_source: invalid arguments");
        return false;
    }

    bool need_par = prog_uses_parallel(prog);
    TasStdlibFlags std_f = prog_scan_stdlib(prog);
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "#define _GNU_SOURCE\n");
    sb_puts(&sb, "#if defined(__clang__)\n"
                 "#pragma clang diagnostic push\n"
                 "#pragma clang diagnostic ignored \"-Wunused-function\"\n"
                 "#endif\n");
    sb_puts(&sb, TAS_C_BASE_PREAMBLE);
    if (need_par) {
        sb_puts(&sb, TAS_C_PAR_PREAMBLE);
    }
    if (std_f.io)      sb_puts(&sb, TAS_C_STD_IO_PREAMBLE);
    if (std_f.strmap)  sb_puts(&sb, TAS_C_STD_STRMAP_PREAMBLE);
    if (std_f.crc32c)  sb_puts(&sb, TAS_C_STD_CRC32C_PREAMBLE);
    if (std_f.sha256)  sb_puts(&sb, TAS_C_STD_SHA256_PREAMBLE);
    if (std_f.base64)  sb_puts(&sb, TAS_C_STD_BASE64_PREAMBLE);
    if (std_f.sort)    sb_puts(&sb, TAS_C_STD_SORT_PREAMBLE);
    if (std_f.hashmap) sb_puts(&sb, TAS_C_STD_HASHMAP_PREAMBLE);
    if (std_f.heap)    sb_puts(&sb, TAS_C_STD_HEAP_PREAMBLE);
    if (std_f.json)    sb_puts(&sb, TAS_C_STD_JSON_PREAMBLE);
    sb_puts(&sb, "#if defined(__clang__)\n"
                 "#pragma clang diagnostic pop\n"
                 "#endif\n");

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

    if (prog->struct_count > 0) {
        uint8_t *st_state = (uint8_t *)calloc(prog->struct_count, 1);
        for (size_t i = 0; i < prog->struct_count; i++) {
            emit_struct_def_topo(prog, i, st_state, &sb);
        }
        free(st_state);
    }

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
                } else if (is_owned_heap_type(prog, ft)) {
                    sb_printf(&sb, "            dst->u.v_%s.f%zu = ", v->name, fi);
                    emit_owned_clone_fn_name(&sb, ft);
                    sb_printf(&sb, "(src->u.v_%s.f%zu);\n", v->name, fi);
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

/* Probe whether `clang` is on PATH with major version >= 15 (no shell needed). */
static bool tas_probe_clang_ge15(void) {
    static int cached = -1;
    if (cached >= 0) return cached != 0;

    int pipefd[2];
    if (pipe(pipefd) != 0) { cached = 0; return false; }

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        cached = 0;
        return false;
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        char *const args[] = { "clang", "--version", NULL };
        execvp("clang", args);
        _exit(127);
    }

    close(pipefd[1]);
    char buf[256];
    size_t total = 0;
    while (total + 1 < sizeof(buf)) {
        ssize_t n = read(pipefd[0], buf + total, sizeof(buf) - 1 - total);
        if (n <= 0) break;
        total += (size_t)n;
    }
    buf[total] = '\0';
    close(pipefd[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

    bool ok = false;
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        const char *vp = strstr(buf, "version ");
        if (vp) {
            int major = atoi(vp + 8);
            if (major >= 15) ok = true;
        }
    }
    cached = ok ? 1 : 0;
    return ok;
}

static const char *tas_select_cc(const char *opt_cc, bool *out_is_clang) {
    const char *cc = NULL;
    if (opt_cc && opt_cc[0]) {
        cc = opt_cc;
    } else {
        const char *env_cc = getenv("TAS_CC");
        if (env_cc && env_cc[0]) {
            cc = env_cc;
        } else if (tas_probe_clang_ge15()) {
            cc = "clang";
        } else {
            cc = "gcc";
        }
    }
    if (out_is_clang) {
        *out_is_clang = (strstr(cc, "clang") != NULL);
    }
    return cc;
}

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
        .cc = NULL
    };
    const TasCCompileOpts *o = opts ? opts : &def;
    bool is_clang = false;
    const char *cc = tas_select_cc(o->cc, &is_clang);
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
    if (is_clang) argv[argc++] = "-Wno-parentheses-equality";
    if (o->march_native) {
#if defined(__aarch64__) && defined(__linux__)
        unsigned long hwcap = getauxval(AT_HWCAP);
        unsigned long hwcap2 = getauxval(AT_HWCAP2);
        bool has_crc_crypto = (hwcap & (HWCAP_CRC32 | HWCAP_PMULL | HWCAP_SHA2 | HWCAP_ASIMD)) ==
                              (HWCAP_CRC32 | HWCAP_PMULL | HWCAP_SHA2 | HWCAP_ASIMD);
        bool has_sve2 = (hwcap2 & HWCAP2_SVE2) != 0;
        if (has_crc_crypto && has_sve2 && is_clang) {
            /* Clang >= 15 + SVE2 unlocks vector multiply-high & wider SIMD on Cortex-X925! */
            argv[argc++] = "-march=armv8.2-a+crc+crypto+sve2";
        } else if (has_crc_crypto) {
            /* GCC 13 -march=native on Cortex-X925 omits +crc/+crypto; pass explicit ISA! */
            argv[argc++] = "-march=armv8.2-a+crc+crypto";
        } else if (hwcap & HWCAP_CRC32) {
            argv[argc++] = "-march=armv8-a+crc";
        } else {
            argv[argc++] = "-march=native";
        }
#else
        (void)is_clang;
        argv[argc++] = "-march=native";
#endif
    }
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
