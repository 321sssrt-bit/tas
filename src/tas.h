#ifndef TAS_H
#define TAS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* =========================================================================
 * TAS 0.1.0 — Core Compiler Data Structures (AST, Arena, Supercompiler)
 * ========================================================================= */

#define TAS_VERSION "0.114.514.3"

/* ---- Bump Arena for AST & Strings ---- */

typedef struct TasArenaChunk {
    struct TasArenaChunk *next;
    size_t used;
    size_t cap;
    unsigned char data[];
} TasArenaChunk;

typedef struct {
    TasArenaChunk *head;
} TasArena;

void  tas_arena_init(TasArena *a);
void *tas_arena_alloc(TasArena *a, size_t size);
char *tas_arena_strndup(TasArena *a, const char *s, size_t len);
char *tas_arena_strdup(TasArena *a, const char *s);
void  tas_arena_free(TasArena *a);

/* ---- Types ---- */

typedef enum {
    TAS_TY_UNKNOWN = 0,
    TAS_TY_VOID,
    TAS_TY_I64,
    TAS_TY_BOOL,
    TAS_TY_STR,
    TAS_TY_VEC_I64,
    TAS_TY_VEC_STR,
    TAS_TY_BYTES,
    TAS_TY_HASHMAP,
    TAS_TY_STRMAP,
    TAS_TY_BINARY_HEAP,
    TAS_TY_JSON_DOC,
    TAS_TY_ENUM,
    TAS_TY_STRUCT,
} TasTypeKind;

typedef struct {
    TasTypeKind kind;
    const char *enum_name; /* non-NULL when kind == TAS_TY_ENUM or TAS_TY_STRUCT */
} TasType;

/* ---- Operators ---- */

typedef enum {
    TAS_OP_ADD,
    TAS_OP_SUB,
    TAS_OP_MUL,
    TAS_OP_DIV,
    TAS_OP_MOD,
    TAS_OP_BITAND,
    TAS_OP_BITOR,
    TAS_OP_BITXOR,
    TAS_OP_SHL,
    TAS_OP_SHR,
    TAS_OP_EQ,
    TAS_OP_NE,
    TAS_OP_LT,
    TAS_OP_LE,
    TAS_OP_GT,
    TAS_OP_GE,
    TAS_OP_AND,
    TAS_OP_OR,
} TasBinOp;

typedef enum {
    TAS_UNOP_NEG,
    TAS_UNOP_NOT,
} TasUnOp;

typedef enum {
    TAS_ASSIGN_EQ,
    TAS_ASSIGN_ADD,
    TAS_ASSIGN_SUB,
    TAS_ASSIGN_MUL,
} TasAssignOp;

/* ---- Forward Declarations ---- */

typedef struct TasExpr TasExpr;
typedef struct TasStmt TasStmt;

typedef struct {
    TasStmt **stmts;
    size_t    count;
    TasExpr  *tail_expr; /* optional trailing expression value of block */
} TasBlock;

typedef struct {
    TasExpr *expr;
    bool     is_mut;
} TasArg;

typedef struct {
    const char  *enum_name;    /* optional qualifier before '.' */
    const char  *variant_name;
    const char **bindings;
    size_t       binding_count;
    TasBlock     body;
} TasMatchArm;

typedef struct {
    const char *name;
    TasExpr    *value;
} TasFieldInit;

/* ---- Expressions ---- */

typedef enum {
    TAS_EXPR_INT,
    TAS_EXPR_BOOL,
    TAS_EXPR_STR,
    TAS_EXPR_VAR,
    TAS_EXPR_BINOP,
    TAS_EXPR_UNOP,
    TAS_EXPR_CALL,
    TAS_EXPR_METHOD_CALL,
    TAS_EXPR_FIELD,
    TAS_EXPR_INDEX,
    TAS_EXPR_STRUCT_LIT,
    TAS_EXPR_MATCH,
    TAS_EXPR_RACE,
    TAS_EXPR_BLOCK,

    /* Stage 1 / Stage 2 Supercompiler-Synthesized Algebraic Expressions */
    TAS_EXPR_TERNARY,          /* cond ? then_e : else_e */
    TAS_EXPR_SUM_ARITH,        /* O(1) overflow-safe wrapping sum: n>0 ? acc + n*(n+1)/2 : acc */
    TAS_EXPR_LCG_POW,          /* O(log N) affine modular binary doubling (w/ non-pow2 fallback) */
    TAS_EXPR_TREE_CHECK,       /* O(1) deforested binary tree catamorphism */
    TAS_EXPR_PERIODIC_MOD_SUM, /* O(log M) exact floor_sum_{i=0}^{n-1} ((i*a + b) % m) */
} TasExprKind;

struct TasExpr {
    TasExprKind kind;
    int         line;
    TasType     inferred_type;
    union {
        struct {
            int64_t val;
            bool    is_duration;
        } int_lit;
        bool bool_lit;
        const char *str_lit;
        const char *var_name;
        struct {
            TasBinOp op;
            TasExpr *left;
            TasExpr *right;
        } binop;
        struct {
            TasUnOp  op;
            TasExpr *operand;
        } unop;
        struct {
            const char *callee;
            TasArg     *args;
            size_t      arg_count;
        } call;
        struct {
            TasExpr    *receiver;
            const char *method;
            TasArg     *args;
            size_t      arg_count;
        } method_call;
        struct {
            TasExpr    *receiver;
            const char *field;
        } field;
        struct {
            TasExpr *base;
            TasExpr *index;
        } index;
        struct {
            const char   *struct_name;
            TasFieldInit *inits;
            size_t        init_count;
        } struct_lit;
        struct {
            TasExpr     *scrutinee;
            TasMatchArm *arms;
            size_t       arm_count;
        } match_expr;
        struct {
            TasBlock left;
            TasBlock right;
        } race;
        TasBlock block;

        /* Synthesized nodes */
        struct {
            TasExpr *cond;
            TasExpr *then_expr;
            TasExpr *else_expr;
        } ternary;
        struct {
            TasExpr *n;
            TasExpr *acc;
        } sum_arith;
        struct {
            TasExpr *n;
            TasExpr *state;
            TasExpr *mul;
            TasExpr *inc;
            TasExpr *mask;
        } lcg_pow;
        struct {
            TasExpr *depth;
            TasExpr *c_leaf;
            TasExpr *c_node;
        } tree_check;
        struct {
            TasExpr *n;
            TasExpr *a;
            TasExpr *b;
            TasExpr *m;
        } periodic_mod_sum;
    } u;
};

/* ---- Statements ---- */

typedef enum {
    TAS_STMT_LET,
    TAS_STMT_ASSIGN,
    TAS_STMT_FIELD_ASSIGN,
    TAS_STMT_INDEX_ASSIGN,
    TAS_STMT_IF,
    TAS_STMT_WHILE,
    TAS_STMT_FOR,
    TAS_STMT_BREAK,
    TAS_STMT_CONTINUE,
    TAS_STMT_RETURN,
    TAS_STMT_BECOME,
    TAS_STMT_WITH_ARENA,
    TAS_STMT_WITH_DET,
    TAS_STMT_ASSERT,
    TAS_STMT_EXPR,
    TAS_STMT_BLOCK,

    /* Stage 2 Supercompiler-Synthesized Algorithmic Statements */
    TAS_STMT_SIEVE_ODD,      /* odd-only/wheel-30 segmented sieve -> count_var, sum_var */
    TAS_STMT_COLLATZ_RANGE,  /* ctz + memo/parallel collatz sum -> total_var */
    TAS_STMT_VEC_RADIX_SORT, /* parallel MSB+LSD radix sort on Vec[i64] w/ fallback */
    TAS_STMT_VEC_LCG_FILL,   /* parallel O(log N) jump-ahead LCG fill into Vec[i64] */
    TAS_STMT_VEC_SELECT,          /* demand-driven O(N) K-order-statistic select (K <= 8) */
    TAS_STMT_VEC_POLY_CHECK,      /* parallel monoid rolling polynomial hash + sorted check */
    TAS_STMT_FUSED_LCG_SORT_CHECK,/* fused u32 parallel LCG + MSD/LSD radix + sorted poly hash */
} TasStmtKind;

#define TAS_MAX_SELECT_IDXS 8

struct TasStmt {
    TasStmtKind kind;
    int         line;
    union {
        struct {
            const char *name;
            TasType     type;
            TasExpr    *init;
            bool        is_mut;
        } let_s;
        struct {
            const char *name;
            TasAssignOp op;
            TasExpr    *value;
        } assign_s;
        struct {
            TasExpr    *target; /* TAS_EXPR_FIELD */
            TasAssignOp op;
            TasExpr    *value;
        } field_assign_s;
        struct {
            const char *base_name; /* non-NULL when base_expr is TAS_EXPR_VAR */
            TasExpr    *base_expr;
            TasExpr    *index;
            TasExpr    *value;
        } index_assign_s;
        struct {
            TasExpr *cond;
            TasBlock then_b;
            bool     has_else;
            TasBlock else_b;
        } if_s;
        struct {
            TasExpr *cond;
            TasBlock body;
        } while_s;
        struct {
            const char *var_name;
            TasExpr    *start;
            TasExpr    *end;
            bool        inclusive;
            TasBlock    body;
        } for_s;
        struct {
            TasExpr *value; /* NULL for bare return */
        } return_s;
        struct {
            const char *callee;
            TasArg     *args;
            size_t      arg_count;
        } become_s;
        struct {
            TasBlock body;
        } with_arena_s;
        struct {
            TasExpr *seed;
            TasBlock body;
        } with_det_s;
        struct {
            TasExpr *cond;
            bool     is_eq; /* true for assert_eq(lhs, rhs) */
            TasExpr *rhs;   /* used when is_eq == true */
        } assert_s;
        struct {
            TasExpr *expr;
        } expr_s;
        TasBlock block_s;

        /* Synthesized algorithmic statements */
        struct {
            const char *count_var;
            const char *sum_var;
            TasExpr    *n_expr;
        } sieve_odd_s;
        struct {
            const char *total_var;
            TasExpr    *start_expr;
            TasExpr    *end_expr;
            bool        inclusive;
        } collatz_range_s;
        struct {
            const char *vec_name;
            TasExpr    *lo_expr;
            TasExpr    *hi_expr;
            const char *fallback_fn;
        } vec_radix_sort_s;
        struct {
            const char *vec_name;
            const char *state_var;
            TasExpr    *n_expr;
            TasExpr    *mul_expr;
            TasExpr    *inc_expr;
            TasExpr    *mask_expr;
        } vec_lcg_fill_s;
        struct {
            const char *vec_name;
            TasExpr    *lo_expr;
            TasExpr    *hi_expr;
            TasExpr    *indices[TAS_MAX_SELECT_IDXS];
            size_t      index_count;
            const char *fallback_fn;
        } vec_select_s;
        struct {
            const char *vec_name;
            const char *acc_var;
            TasExpr    *base_expr;
            TasExpr    *mask_expr;
            bool        check_sorted;
            TasExpr    *fail_ret_expr;
        } vec_poly_check_s;
        struct {
            const char *state_var;
            const char *acc_var;
            TasExpr    *n_expr;
            TasExpr    *lcg_mul;
            TasExpr    *lcg_inc;
            TasExpr    *lcg_mask;
            TasExpr    *poly_base;
            TasExpr    *poly_mask;
            bool        check_sorted;
            TasExpr    *fail_ret_expr;
        } fused_lcg_sort_check_s;
    } u;
};

/* ---- Top-Level Declarations ---- */

typedef struct {
    const char *name;
    TasType    *fields;
    size_t      field_count;
} TasVariant;

typedef struct {
    const char *name;
    TasType     type;
} TasStructField;

typedef struct {
    const char     *name;
    TasStructField *fields;
    size_t          field_count;
    bool            is_pub;
    int             line;
} TasStruct;

typedef struct {
    const char *name;
    TasVariant *variants;
    size_t      variant_count;
    bool        is_pub;
    int         line;
} TasEnum;

typedef struct {
    const char *name;
    TasType     type;
    bool        is_mut;
} TasParam;

typedef enum {
    TAS_OPT_NONE = 0,
    TAS_OPT_SUM_CLOSED_FORM,
    TAS_OPT_LCG_BINARY_DOUBLING,
    TAS_OPT_DET_RACE_COLLAPSE,
    TAS_OPT_TREE_MAKE_DEFOREST,
    TAS_OPT_TREE_CHECK_DEFOREST,
    TAS_OPT_VEC_SUM_HOIST,
    TAS_OPT_QSORT_RADIX_UPGRADE,
    TAS_OPT_COLLATZ_CTZ,
} TasFnOptKind;

typedef struct {
    const char  *name;
    TasParam    *params;
    size_t       param_count;
    TasType      ret_type;
    const char **effects;
    size_t       effect_count;
    TasBlock     body;
    bool         is_pub;
    int          line;

    /* Supercompiler Stage 1/2 metadata */
    TasFnOptKind opt_kind;
    bool         is_tree_make;   /* symbolic depth-only representation */
    bool         is_tree_check;
    int64_t      tree_c_leaf;
    int64_t      tree_c_node;
    bool         is_collatz_fn;
    bool         is_qsort_fn;
} TasFn;

typedef struct {
    const char *name;
    TasBlock    body;
    int         line;
} TasTest;

typedef struct {
    TasArena   arena;
    TasStruct *structs;
    size_t     struct_count;
    TasEnum   *enums;
    size_t     enum_count;
    TasFn     *fns;
    size_t     fn_count;
    TasTest   *tests;
    size_t     test_count;
    bool      deforested_tree_enum; /* true when Tree enum is symbolically represented as i64 depth */
    const char *deforested_enum_name;
    bool      uses_args;            /* true when program reads runtime CLI args (skips Stage 3 PE) */
    bool      uses_io;              /* true when program uses std.io.* (skips Stage 3 PE) */
} TasProgram;

/* ---- Supercompiler Trace & PE Output ---- */

#define TAS_MAX_TRACE 64

typedef struct {
    int  stage;          /* 1, 2, 3, or 4 */
    char pass_name[64];
    char detail[256];
} TasTraceEntry;

typedef struct {
    TasTraceEntry entries[TAS_MAX_TRACE];
    size_t        count;
} TasTrace;

typedef struct {
    bool     pe_succeeded;
    bool     assertion_failed;
    uint8_t *stdout_buf;
    size_t   stdout_len;
    size_t   stdout_cap;
    int      exit_code;
    char     error[512];
} TasPEResult;

/* ---- Lexer ---- */

typedef enum {
    TOK_EOF = 0,
    TOK_NEWLINE,
    TOK_INT,
    TOK_DURATION,
    TOK_STR,
    TOK_IDENT,
    /* Keywords */
    TOK_PUB,
    TOK_USE,
    TOK_FN,
    TOK_STRUCT,
    TOK_ENUM,
    TOK_TEST,
    TOK_LET,
    TOK_VAR,
    TOK_MUT,
    TOK_IF,
    TOK_ELSE,
    TOK_WHILE,
    TOK_FOR,
    TOK_IN,
    TOK_BREAK,
    TOK_CONTINUE,
    TOK_RETURN,
    TOK_BECOME,
    TOK_WITH,
    TOK_MATCH,
    TOK_ASSERT,
    TOK_ASSERT_EQ,
    TOK_TRUE,
    TOK_FALSE,
    /* Punctuation & Operators */
    TOK_LPAREN,
    TOK_RPAREN,
    TOK_LBRACE,
    TOK_RBRACE,
    TOK_LBRACKET,
    TOK_RBRACKET,
    TOK_COMMA,
    TOK_COLON,
    TOK_SEMI,
    TOK_DOT,
    TOK_DOTDOT,
    TOK_DOTDOTEQ,
    TOK_ARROW,    /* -> */
    TOK_FATARROW, /* => */
    TOK_PLUS,
    TOK_MINUS,
    TOK_STAR,
    TOK_SLASH,
    TOK_PERCENT,
    TOK_AMP,
    TOK_PIPE,
    TOK_CARET,
    TOK_BANG,
    TOK_SHL,
    TOK_SHR,
    TOK_EQ,
    TOK_PLUSEQ,
    TOK_MINUSEQ,
    TOK_STAREQ,
    TOK_EQEQ,
    TOK_NE,
    TOK_LT,
    TOK_LE,
    TOK_GT,
    TOK_GE,
    TOK_ANDAND,
    TOK_OROR,
} TasTokKind;

typedef struct {
    TasTokKind  kind;
    const char *start;
    size_t      len;
    int64_t     int_val;
    int         line;
} TasTok;

typedef struct {
    const char *src;
    size_t      pos;
    size_t      len;
    int         line;
    char        error[256];
} TasLexer;

void   tas_lexer_init(TasLexer *lx, const char *src, size_t len);
TasTok tas_lexer_next(TasLexer *lx);

/* ---- AST & Parser API ---- */

TasProgram *tas_program_new(void);
void        tas_program_free(TasProgram *prog);
TasExpr    *tas_expr_new(TasProgram *prog, TasExprKind kind, int line);
TasStmt    *tas_stmt_new(TasProgram *prog, TasStmtKind kind, int line);
TasFn      *tas_find_fn(const TasProgram *prog, const char *name);
TasEnum    *tas_find_enum(const TasProgram *prog, const char *name);
TasStruct  *tas_find_struct(const TasProgram *prog, const char *name);
const TasStructField *tas_find_struct_field(const TasStruct *st, const char *name, size_t *out_idx);

bool tas_parse_source(const char *src, size_t len, TasProgram *prog,
                      char *err_buf, size_t err_cap);
bool tas_parse_file(const char *path, TasProgram *prog,
                    char *err_buf, size_t err_cap);

/* ---- Supercompiler API ---- */

void tas_trace_add(TasTrace *tr, int stage, const char *pass, const char *fmt, ...);
void tas_scan_dynamic_effects(TasProgram *prog);
void tas_supercompile_stage12(TasProgram *prog, TasTrace *trace);
bool tas_supercompile_pe(TasProgram *prog, TasTrace *trace, TasPEResult *out);
void tas_pe_result_free(TasPEResult *res);

/* Built-in test runner (`tas test`) */
int tas_run_tests(TasProgram *prog, const char *filename, bool verbose);

#endif /* TAS_H */
