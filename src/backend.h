#ifndef TAS_BACKEND_H
#define TAS_BACKEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "tas.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * TAS Backend Interface
 *
 * Provides:
 *   1. Direct AArch64 static zero-libc Micro-ELF-64 emitter (`elf_arm64.c`)
 *      with 3 modes:
 *        - TAS_ELF_COMPACT (default): 112 B overlapped Ehdr+Phdr packing
 *          fd=1 & len in p_paddr + 28 B (7 insns w/ ldp) = 140 + N bytes
 *          (124 B empty; avg 151.4 B across 9 benchmarks; readelf 0 warnings)
 *        - TAS_ELF_CLEAN: strict gABI separated 120 B Ehdr+Phdr + write-retry
 *          loop checking EINTR/short-write/errors (/dev/full exits rc=1)
 *          = 188 + N bytes (132 B empty; 192 + N if N > 65535)
 *        - TAS_ELF_GOLF: Linux 6.17 deep overlapped layout (exit stub in
 *          e_shoff+e_flags, write stub overlapping p_align) = 124 + N bytes
 *          (112 B empty; avg 135.4 B across 9 benchmarks)
 *   2. Direct x86-64 static zero-libc Micro-ELF-64 emitter (`elf_x64.c`)
 *      - TAS_ELF_COMPACT: 134 + N bytes (for 0 < N <= 127, rc == 0)
 *      - TAS_ELF_CLEAN  : strict gABI 120 B header + write-retry loop
 *      - TAS_ELF_GOLF   : 120 + N bytes (for 0 < N <= 127, rc == 0)
 *   3. Fast, sound C11 code generator & native compiler (`codegen_c.c`)
 *      with wrapping i64 semantics, dynamic CLI args, fused u32 LCG+radix+hash,
 *      LUT wheel-30 parallel sieve, odd-only parallel Collatz, and conditional
 *      `-pthread` linking.
 * ============================================================================ */

typedef enum TasElfMode {
    TAS_ELF_COMPACT = 0,
    TAS_ELF_CLEAN,
    TAS_ELF_GOLF
} TasElfMode;

/* Constants describing the AArch64 Micro-ELF layouts (mirrored by showcase). */
#define TAS_ELF_BASE_VADDR        0x00400000ULL
#define TAS_ELF_PHOFF             0x38U   /* 56: overlapped Ehdr[0x38..0x3F] == Phdr[0..7] */
#define TAS_ELF_HDR_SIZE          0x70U   /* 112 bytes combined overlapped Ehdr + Phdr */
#define TAS_ELF_CLEAN_HDR_SIZE    0x78U   /* 120 bytes separated gABI Ehdr + Phdr */
#define TAS_ELF_ARM64_CODE_OFF    0x70U   /* compact e_entry = 0x00400070 */
#define TAS_ELF_ARM64_BASE_BYTES  140U    /* compact: 112 + 28 (add payload_len) */
#define TAS_ELF_ARM64_GOLF_BYTES  124U    /* golf: 0x7C (add payload_len) */
#define TAS_ELF_X64_BASE_BYTES    134U    /* compact x64: 112 + 22 (for 0 < N <= 127, rc == 0) */

/* Return last backend error message (static buffer, never NULL). */
const char *tas_backend_last_error(void);

/* Exact byte size prediction for `tas inspect` (matches emitter byte-for-byte). */
size_t tas_elf_predicted_size(bool is_arm64, TasElfMode mode, size_t payload_len, int exit_code);

/* ----------------------------------------------------------------------------
 * Micro-ELF-64 Emitters
 * ---------------------------------------------------------------------------- */

bool tas_build_elf_arm64_ex(const uint8_t *payload,
                            size_t payload_len,
                            int exit_code,
                            TasElfMode mode,
                            uint8_t **out_buf,
                            size_t *out_bytes);

bool tas_emit_elf_arm64_ex(const char *out_path,
                           const uint8_t *payload,
                           size_t payload_len,
                           int exit_code,
                           TasElfMode mode,
                           size_t *out_bytes);

/* Default compact-mode wrappers */
bool tas_build_elf_arm64(const uint8_t *payload,
                         size_t payload_len,
                         int exit_code,
                         uint8_t **out_buf,
                         size_t *out_bytes);

bool tas_emit_elf_arm64(const char *out_path,
                        const uint8_t *payload,
                        size_t payload_len,
                        int exit_code,
                        size_t *out_bytes);

bool tas_build_elf_x64_ex(const uint8_t *payload,
                          size_t payload_len,
                          int exit_code,
                          TasElfMode mode,
                          uint8_t **out_buf,
                          size_t *out_bytes);

bool tas_emit_elf_x64_ex(const char *out_path,
                         const uint8_t *payload,
                         size_t payload_len,
                         int exit_code,
                         TasElfMode mode,
                         size_t *out_bytes);

bool tas_build_elf_x64(const uint8_t *payload,
                       size_t payload_len,
                       int exit_code,
                       uint8_t **out_buf,
                       size_t *out_bytes);

bool tas_emit_elf_x64(const char *out_path,
                      const uint8_t *payload,
                      size_t payload_len,
                      int exit_code,
                      size_t *out_bytes);

/* ----------------------------------------------------------------------------
 * C11 Backend (`--no-pe` & dynamic programs)
 * ---------------------------------------------------------------------------- */

typedef struct TasCCompileOpts {
    int opt_level;        /* 0..3; default 3 if <= 0 */
    bool march_native;    /* pass -march=native (default true) */
    bool strip_binary;    /* pass -s to strip symbols (default true) */
    bool keep_c_file;     /* if true and c_out_path != NULL, preserve generated .c */
    const char *c_out_path; /* optional path to write generated .c file */
    const char *cc;       /* compiler command, default "gcc" */
} TasCCompileOpts;

/* Structured backend C-IR (lightweight, zero-dependency, owned by caller). */
typedef enum TasCTypeKind {
    TAS_CTYPE_VOID = 0,
    TAS_CTYPE_I64,
    TAS_CTYPE_U64,
    TAS_CTYPE_I32,
    TAS_CTYPE_U8,
    TAS_CTYPE_BOOL,
    TAS_CTYPE_F64,
    TAS_CTYPE_STR,
    TAS_CTYPE_VEC_I64,
    TAS_CTYPE_VEC_U8,
    TAS_CTYPE_STRUCT_PTR
} TasCTypeKind;

typedef struct TasCType {
    TasCTypeKind kind;
    const char *struct_name;
} TasCType;

typedef struct TasCField {
    const char *name;
    TasCType type;
} TasCField;

typedef struct TasCStruct {
    const char *name;
    const TasCField *fields;
    size_t field_count;
} TasCStruct;

typedef struct TasCParam {
    const char *name;
    TasCType type;
} TasCParam;

typedef enum TasCExprKind {
    TAS_CE_INT = 0,
    TAS_CE_UINT,
    TAS_CE_FLOAT,
    TAS_CE_BOOL,
    TAS_CE_STR,
    TAS_CE_VAR,
    TAS_CE_UNARY,
    TAS_CE_BINARY,
    TAS_CE_CALL,
    TAS_CE_INDEX,
    TAS_CE_FIELD,
    TAS_CE_VEC_NEW,
    TAS_CE_VEC_WITH_VAL,
    TAS_CE_VEC_LEN,
    TAS_CE_ALLOC_STRUCT,
    TAS_CE_IS_NULL,
    TAS_CE_NULL,
    TAS_CE_LCG_POW,
    TAS_CE_TREE_CHECKSUM,
    TAS_CE_RAW
} TasCExprKind;

typedef struct TasCExpr TasCExpr;
typedef struct TasCStmt TasCStmt;

struct TasCExpr {
    TasCExprKind kind;
    TasCType type;
    int64_t int_val;
    uint64_t uint_val;
    double float_val;
    bool bool_val;
    const char *text;
    const TasCExpr *lhs;
    const TasCExpr *rhs;
    const TasCExpr *const *args;
    size_t arg_count;
};

typedef enum TasCStmtKind {
    TAS_CS_LET = 0,
    TAS_CS_ASSIGN,
    TAS_CS_EXPR,
    TAS_CS_IF,
    TAS_CS_WHILE,
    TAS_CS_FOR_RANGE,
    TAS_CS_RETURN,
    TAS_CS_BREAK,
    TAS_CS_CONTINUE,
    TAS_CS_PRINT_I64,
    TAS_CS_PRINT_STR,
    TAS_CS_VEC_PUSH,
    TAS_CS_VEC_FREE,
    TAS_CS_ASSERT,
    TAS_CS_RAW
} TasCStmtKind;

struct TasCStmt {
    TasCStmtKind kind;
    const char *name;
    const char *op;
    TasCType type;
    bool newline;
    const TasCExpr *expr;
    const TasCExpr *lhs;
    const TasCExpr *rhs;
    const TasCStmt *const *body;
    size_t body_count;
    const TasCStmt *const *else_body;
    size_t else_count;
};

typedef struct TasCFunc {
    const char *name;
    TasCType ret_type;
    const TasCParam *params;
    size_t param_count;
    const TasCStmt *const *body;
    size_t body_count;
    bool is_main;
    bool is_inline;
} TasCFunc;

typedef struct TasCProgram {
    const TasCStruct *structs;
    size_t struct_count;
    const TasCFunc *funcs;
    size_t func_count;
    const char *raw_preamble;
    const char *raw_program;
} TasCProgram;

bool tas_emit_c_source(const TasCProgram *prog, char **out_src, size_t *out_len);

bool tas_compile_c_source(const char *c_src,
                          size_t c_len,
                          const char *out_path,
                          const TasCCompileOpts *opts,
                          size_t *out_bytes);

bool tas_emit_c_and_compile(const TasCProgram *prog,
                            const char *out_path,
                            const TasCCompileOpts *opts,
                            size_t *out_bytes);

/* Direct TAS AST -> C11 lowering (after Stage 1+2 supercompilation). */
bool tas_emit_ast_c_source(const TasProgram *prog,
                           char **out_src,
                           size_t *out_len);

bool tas_emit_ast_c_and_compile(const TasProgram *prog,
                                const char *out_path,
                                const TasCCompileOpts *opts,
                                size_t *out_bytes);

#ifdef __cplusplus
}
#endif

#endif /* TAS_BACKEND_H */
