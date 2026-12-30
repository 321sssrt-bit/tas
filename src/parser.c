#define _XOPEN_SOURCE 700
#include "tas.h"

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    TasLexer    lx;
    TasTok      cur;
    TasTok      peek_tok;
    bool        has_peek;
    bool        no_struct_lit;
    TasProgram *prog;
    bool        had_error;
    char       *err_buf;
    size_t      err_cap;
} Parser;

static void parse_error(Parser *p, int line, const char *fmt, ...) {
    if (p->had_error) return;
    p->had_error = true;
    if (!p->err_buf || p->err_cap == 0) return;
    int n = snprintf(p->err_buf, p->err_cap, "line %d: ", line);
    if (n < 0 || (size_t)n >= p->err_cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p->err_buf + n, p->err_cap - (size_t)n, fmt, ap);
    va_end(ap);
}

static void next_tok(Parser *p) {
    if (p->has_peek) {
        p->cur = p->peek_tok;
        p->has_peek = false;
    } else {
        p->cur = tas_lexer_next(&p->lx);
        if (p->lx.error[0] != '\0' && !p->had_error) {
            p->had_error = true;
            if (p->err_buf && p->err_cap > 0) {
                snprintf(p->err_buf, p->err_cap, "%s", p->lx.error);
            }
        }
    }
}

static TasTok peek_next(Parser *p) {
    if (!p->has_peek) {
        p->peek_tok = tas_lexer_next(&p->lx);
        p->has_peek = true;
    }
    return p->peek_tok;
}

static void skip_newlines(Parser *p) {
    while (p->cur.kind == TOK_NEWLINE) {
        next_tok(p);
    }
}

static void skip_stmt_seps(Parser *p) {
    while (p->cur.kind == TOK_NEWLINE || p->cur.kind == TOK_SEMI) {
        next_tok(p);
    }
}

static bool match_tok(Parser *p, TasTokKind kind) {
    if (p->cur.kind == kind) {
        next_tok(p);
        return true;
    }
    return false;
}

static bool expect_tok(Parser *p, TasTokKind kind, const char *what) {
    if (p->cur.kind == kind) {
        next_tok(p);
        return true;
    }
    parse_error(p, p->cur.line, "expected %s, got '%.*s'",
                what, (int)p->cur.len, p->cur.start ? p->cur.start : "<eof>");
    return false;
}

static char *tok_text(Parser *p, TasTok t) {
    return tas_arena_strndup(&p->prog->arena, t.start, t.len);
}

static int hex_digit_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static char *unescape_string(Parser *p, TasTok t) {
    /* t.start includes surrounding quotes */
    const char *s = t.start + 1;
    size_t raw_len = t.len >= 2 ? t.len - 2 : 0;
    char *buf = (char *)tas_arena_alloc(&p->prog->arena, raw_len + 1);
    size_t out = 0;
    for (size_t i = 0; i < raw_len; i++) {
        if (s[i] == '\\' && i + 1 < raw_len) {
            i++;
            switch (s[i]) {
                case 'n':  buf[out++] = '\n'; break;
                case 't':  buf[out++] = '\t'; break;
                case 'r':  buf[out++] = '\r'; break;
                case '"':  buf[out++] = '"';  break;
                case '\\': buf[out++] = '\\'; break;
                case '0':  buf[out++] = '\0'; break;
                case 'x':
                    if (i + 2 < raw_len) {
                        int h1 = hex_digit_val(s[i + 1]);
                        int h2 = hex_digit_val(s[i + 2]);
                        if (h1 >= 0 && h2 >= 0) {
                            buf[out++] = (char)((h1 << 4) | h2);
                            i += 2;
                            break;
                        }
                    }
                    buf[out++] = 'x';
                    break;
                default:   buf[out++] = s[i]; break;
            }
        } else {
            buf[out++] = s[i];
        }
    }
    buf[out] = '\0';
    return buf;
}

/* Forward declarations */
static TasExpr  *parse_expr(Parser *p);
static TasBlock  parse_block(Parser *p);
static TasStmt  *parse_if_stmt(Parser *p);

/* ---- Type Parsing ---- */

static TasType parse_type(Parser *p) {
    TasType ty;
    ty.kind = TAS_TY_UNKNOWN;
    ty.enum_name = NULL;

    /* Slice type: [i64] or [str] */
    if (match_tok(p, TOK_LBRACKET)) {
        TasType inner = parse_type(p);
        expect_tok(p, TOK_RBRACKET, "']'");
        if (inner.kind == TAS_TY_STR) {
            ty.kind = TAS_TY_VEC_STR;
        } else {
            ty.kind = TAS_TY_VEC_I64;
        }
        return ty;
    }

    if (p->cur.kind != TOK_IDENT) {
        parse_error(p, p->cur.line, "expected type name");
        return ty;
    }
    TasTok name_tok = p->cur;
    next_tok(p);

    /* Consume any dotted qualification */
    while (p->cur.kind == TOK_DOT) {
        next_tok(p);
        if (p->cur.kind == TOK_IDENT) {
            name_tok = p->cur;
            next_tok(p);
        }
    }

    /* Optional generic args: Vec[i64], Vec[str], or Vec<i64> */
    TasType first_arg = { TAS_TY_UNKNOWN, NULL };
    if (p->cur.kind == TOK_LBRACKET || p->cur.kind == TOK_LT) {
        TasTokKind close_tok = (p->cur.kind == TOK_LBRACKET) ? TOK_RBRACKET : TOK_GT;
        next_tok(p);
        first_arg = parse_type(p);
        while (match_tok(p, TOK_COMMA)) {
            (void)parse_type(p);
        }
        expect_tok(p, close_tok, close_tok == TOK_RBRACKET ? "']'" : "'>'");
    }

    if (name_tok.len == 3 && memcmp(name_tok.start, "i64", 3) == 0) {
        ty.kind = TAS_TY_I64;
    } else if (name_tok.len == 4 && memcmp(name_tok.start, "bool", 4) == 0) {
        ty.kind = TAS_TY_BOOL;
    } else if (name_tok.len == 3 && memcmp(name_tok.start, "str", 3) == 0) {
        ty.kind = TAS_TY_STR;
    } else if (name_tok.len == 3 && memcmp(name_tok.start, "Vec", 3) == 0) {
        ty.kind = (first_arg.kind == TAS_TY_STR) ? TAS_TY_VEC_STR : TAS_TY_VEC_I64;
    } else if (name_tok.len == 6 && memcmp(name_tok.start, "StrVec", 6) == 0) {
        ty.kind = TAS_TY_VEC_STR;
    } else if (name_tok.len == 5 && memcmp(name_tok.start, "Bytes", 5) == 0) {
        ty.kind = TAS_TY_BYTES;
    } else if (name_tok.len == 7 && memcmp(name_tok.start, "HashMap", 7) == 0) {
        ty.kind = TAS_TY_HASHMAP;
    } else if (name_tok.len == 6 && memcmp(name_tok.start, "StrMap", 6) == 0) {
        ty.kind = TAS_TY_STRMAP;
    } else if (name_tok.len == 10 && memcmp(name_tok.start, "BinaryHeap", 10) == 0) {
        ty.kind = TAS_TY_BINARY_HEAP;
    } else if (name_tok.len == 7 && memcmp(name_tok.start, "JsonDoc", 7) == 0) {
        ty.kind = TAS_TY_JSON_DOC;
    } else if (name_tok.len == 4 && memcmp(name_tok.start, "void", 4) == 0) {
        ty.kind = TAS_TY_VOID;
    } else {
        ty.kind = TAS_TY_ENUM;
        ty.enum_name = tok_text(p, name_tok);
    }
    return ty;
}

/* ---- Argument List Parsing ---- */

static void parse_arg_list(Parser *p, TasArg **out_args, size_t *out_count) {
    TasArg tmp[64];
    size_t n = 0;
    skip_newlines(p);
    if (p->cur.kind != TOK_RPAREN && p->cur.kind != TOK_EOF) {
        for (;;) {
            skip_newlines(p);
            if (p->cur.kind == TOK_RPAREN) break;
            bool is_mut = match_tok(p, TOK_MUT);
            TasExpr *e = parse_expr(p);
            if (p->had_error) return;
            if (n >= 64) {
                parse_error(p, p->cur.line, "too many call arguments (max 64)");
                return;
            }
            tmp[n].expr = e;
            tmp[n].is_mut = is_mut;
            n++;
            skip_newlines(p);
            if (!match_tok(p, TOK_COMMA)) break;
        }
    }
    skip_newlines(p);
    expect_tok(p, TOK_RPAREN, "')'");
    if (n > 0) {
        TasArg *arr = (TasArg *)tas_arena_alloc(&p->prog->arena, n * sizeof(TasArg));
        memcpy(arr, tmp, n * sizeof(TasArg));
        *out_args = arr;
    } else {
        *out_args = NULL;
    }
    *out_count = n;
}

/* ---- Expression Parsing (Precedence Climbing) ---- */

static TasExpr *parse_primary(Parser *p) {
    int line = p->cur.line;
    if (p->cur.kind == TOK_INT || p->cur.kind == TOK_DURATION) {
        TasExpr *e = tas_expr_new(p->prog, TAS_EXPR_INT, line);
        e->u.int_lit.val = p->cur.int_val;
        e->u.int_lit.is_duration = (p->cur.kind == TOK_DURATION);
        next_tok(p);
        return e;
    }
    if (p->cur.kind == TOK_TRUE || p->cur.kind == TOK_FALSE) {
        TasExpr *e = tas_expr_new(p->prog, TAS_EXPR_BOOL, line);
        e->u.bool_lit = (p->cur.kind == TOK_TRUE);
        next_tok(p);
        return e;
    }
    if (p->cur.kind == TOK_STR) {
        TasExpr *e = tas_expr_new(p->prog, TAS_EXPR_STR, line);
        e->u.str_lit = unescape_string(p, p->cur);
        next_tok(p);
        return e;
    }
    if (p->cur.kind == TOK_LPAREN) {
        next_tok(p);
        skip_newlines(p);
        bool saved_no_sl = p->no_struct_lit;
        p->no_struct_lit = false;
        TasExpr *e = parse_expr(p);
        p->no_struct_lit = saved_no_sl;
        skip_newlines(p);
        expect_tok(p, TOK_RPAREN, "')'");
        return e;
    }
    if (p->cur.kind == TOK_LBRACE) {
        TasExpr *e = tas_expr_new(p->prog, TAS_EXPR_BLOCK, line);
        e->u.block = parse_block(p);
        return e;
    }
    if (p->cur.kind == TOK_IDENT) {
        TasTok ident = p->cur;
        next_tok(p);
        /* Special form: task.race(block, block) */
        if (ident.len == 4 && memcmp(ident.start, "task", 4) == 0 && p->cur.kind == TOK_DOT) {
            TasTok pk = peek_next(p);
            if (pk.kind == TOK_IDENT && pk.len == 4 && memcmp(pk.start, "race", 4) == 0) {
                next_tok(p); /* consume '.' */
                next_tok(p); /* consume 'race' */
                expect_tok(p, TOK_LPAREN, "'('");
                skip_newlines(p);
                TasBlock b1 = parse_block(p);
                skip_newlines(p);
                expect_tok(p, TOK_COMMA, "','");
                skip_newlines(p);
                TasBlock b2 = parse_block(p);
                skip_newlines(p);
                match_tok(p, TOK_COMMA);
                skip_newlines(p);
                expect_tok(p, TOK_RPAREN, "')'");
                TasExpr *e = tas_expr_new(p->prog, TAS_EXPR_RACE, line);
                e->u.race.left = b1;
                e->u.race.right = b2;
                return e;
            }
        }
        /* Struct literal: Name { field: expr, ... } */
        if (!p->no_struct_lit && p->cur.kind == TOK_LBRACE) {
            next_tok(p); /* consume '{' */
            size_t cap = 8, count = 0;
            TasFieldInit *inits = (TasFieldInit *)malloc(cap * sizeof(TasFieldInit));
            skip_stmt_seps(p);
            while (p->cur.kind != TOK_RBRACE && p->cur.kind != TOK_EOF && !p->had_error) {
                if (p->cur.kind != TOK_IDENT) {
                    parse_error(p, p->cur.line, "expected field name in struct literal");
                    break;
                }
                const char *fname = tok_text(p, p->cur);
                next_tok(p);
                expect_tok(p, TOK_COLON, "':'");
                skip_newlines(p);
                TasExpr *val = parse_expr(p);
                if (count == cap) {
                    cap *= 2;
                    inits = (TasFieldInit *)realloc(inits, cap * sizeof(TasFieldInit));
                }
                inits[count].name = fname;
                inits[count].value = val;
                count++;
                match_tok(p, TOK_COMMA);
                skip_stmt_seps(p);
            }
            expect_tok(p, TOK_RBRACE, "'}'");
            TasExpr *e = tas_expr_new(p->prog, TAS_EXPR_STRUCT_LIT, line);
            e->u.struct_lit.struct_name = tok_text(p, ident);
            if (count > 0) {
                e->u.struct_lit.inits = (TasFieldInit *)tas_arena_alloc(
                    &p->prog->arena, count * sizeof(TasFieldInit));
                memcpy(e->u.struct_lit.inits, inits, count * sizeof(TasFieldInit));
                e->u.struct_lit.init_count = count;
            }
            free(inits);
            return e;
        }
        TasExpr *e = tas_expr_new(p->prog, TAS_EXPR_VAR, line);
        e->u.var_name = tok_text(p, ident);
        return e;
    }

    parse_error(p, line, "unexpected token '%.*s' in expression",
                (int)p->cur.len, p->cur.start ? p->cur.start : "<eof>");
    return tas_expr_new(p->prog, TAS_EXPR_INT, line);
}

static TasExpr *parse_postfix(Parser *p) {
    TasExpr *e = parse_primary(p);
    while (!p->had_error) {
        int line = p->cur.line;
        if (p->cur.kind == TOK_LPAREN && e->kind == TAS_EXPR_VAR) {
            next_tok(p);
            TasExpr *call = tas_expr_new(p->prog, TAS_EXPR_CALL, line);
            call->u.call.callee = e->u.var_name;
            parse_arg_list(p, &call->u.call.args, &call->u.call.arg_count);
            e = call;
        } else if (p->cur.kind == TOK_DOT) {
            next_tok(p);
            if (p->cur.kind != TOK_IDENT) {
                parse_error(p, p->cur.line, "expected member name after '.'");
                return e;
            }
            const char *member = tok_text(p, p->cur);
            next_tok(p);
            if (p->cur.kind == TOK_LPAREN) {
                next_tok(p);
                TasExpr *mc = tas_expr_new(p->prog, TAS_EXPR_METHOD_CALL, line);
                mc->u.method_call.receiver = e;
                mc->u.method_call.method = member;
                parse_arg_list(p, &mc->u.method_call.args, &mc->u.method_call.arg_count);
                e = mc;
            } else {
                TasExpr *fld = tas_expr_new(p->prog, TAS_EXPR_FIELD, line);
                fld->u.field.receiver = e;
                fld->u.field.field = member;
                e = fld;
            }
        } else if (p->cur.kind == TOK_LBRACKET) {
            next_tok(p);
            skip_newlines(p);
            TasExpr *idx = parse_expr(p);
            skip_newlines(p);
            expect_tok(p, TOK_RBRACKET, "']'");
            TasExpr *ix = tas_expr_new(p->prog, TAS_EXPR_INDEX, line);
            ix->u.index.base = e;
            ix->u.index.index = idx;
            e = ix;
        } else {
            break;
        }
    }
    return e;
}

static TasExpr *parse_unary(Parser *p) {
    int line = p->cur.line;
    if (match_tok(p, TOK_MINUS)) {
        TasExpr *e = tas_expr_new(p->prog, TAS_EXPR_UNOP, line);
        e->u.unop.op = TAS_UNOP_NEG;
        e->u.unop.operand = parse_unary(p);
        return e;
    }
    if (match_tok(p, TOK_BANG)) {
        TasExpr *e = tas_expr_new(p->prog, TAS_EXPR_UNOP, line);
        e->u.unop.op = TAS_UNOP_NOT;
        e->u.unop.operand = parse_unary(p);
        return e;
    }
    return parse_postfix(p);
}

static TasExpr *make_binop(Parser *p, int line, TasBinOp op, TasExpr *l, TasExpr *r) {
    TasExpr *e = tas_expr_new(p->prog, TAS_EXPR_BINOP, line);
    e->u.binop.op = op;
    e->u.binop.left = l;
    e->u.binop.right = r;
    return e;
}

static TasExpr *parse_mul(Parser *p) {
    TasExpr *l = parse_unary(p);
    while (p->cur.kind == TOK_STAR || p->cur.kind == TOK_SLASH || p->cur.kind == TOK_PERCENT) {
        int line = p->cur.line;
        TasBinOp op = (p->cur.kind == TOK_STAR) ? TAS_OP_MUL
                    : (p->cur.kind == TOK_SLASH) ? TAS_OP_DIV : TAS_OP_MOD;
        next_tok(p);
        skip_newlines(p);
        l = make_binop(p, line, op, l, parse_unary(p));
    }
    return l;
}

static TasExpr *parse_add(Parser *p) {
    TasExpr *l = parse_mul(p);
    while (p->cur.kind == TOK_PLUS || p->cur.kind == TOK_MINUS) {
        int line = p->cur.line;
        TasBinOp op = (p->cur.kind == TOK_PLUS) ? TAS_OP_ADD : TAS_OP_SUB;
        next_tok(p);
        skip_newlines(p);
        l = make_binop(p, line, op, l, parse_mul(p));
    }
    return l;
}

static TasExpr *parse_shift(Parser *p) {
    TasExpr *l = parse_add(p);
    while (p->cur.kind == TOK_SHL || p->cur.kind == TOK_SHR) {
        int line = p->cur.line;
        TasBinOp op = (p->cur.kind == TOK_SHL) ? TAS_OP_SHL : TAS_OP_SHR;
        next_tok(p);
        skip_newlines(p);
        l = make_binop(p, line, op, l, parse_add(p));
    }
    return l;
}

static TasExpr *parse_cmp(Parser *p) {
    TasExpr *l = parse_shift(p);
    while (p->cur.kind == TOK_LT || p->cur.kind == TOK_LE ||
           p->cur.kind == TOK_GT || p->cur.kind == TOK_GE) {
        int line = p->cur.line;
        TasBinOp op = (p->cur.kind == TOK_LT) ? TAS_OP_LT
                    : (p->cur.kind == TOK_LE) ? TAS_OP_LE
                    : (p->cur.kind == TOK_GT) ? TAS_OP_GT : TAS_OP_GE;
        next_tok(p);
        skip_newlines(p);
        l = make_binop(p, line, op, l, parse_shift(p));
    }
    return l;
}

static TasExpr *parse_eq(Parser *p) {
    TasExpr *l = parse_cmp(p);
    while (p->cur.kind == TOK_EQEQ || p->cur.kind == TOK_NE) {
        int line = p->cur.line;
        TasBinOp op = (p->cur.kind == TOK_EQEQ) ? TAS_OP_EQ : TAS_OP_NE;
        next_tok(p);
        skip_newlines(p);
        l = make_binop(p, line, op, l, parse_cmp(p));
    }
    return l;
}

static TasExpr *parse_bitand(Parser *p) {
    TasExpr *l = parse_eq(p);
    while (p->cur.kind == TOK_AMP) {
        int line = p->cur.line;
        next_tok(p);
        skip_newlines(p);
        l = make_binop(p, line, TAS_OP_BITAND, l, parse_eq(p));
    }
    return l;
}

static TasExpr *parse_bitxor(Parser *p) {
    TasExpr *l = parse_bitand(p);
    while (p->cur.kind == TOK_CARET) {
        int line = p->cur.line;
        next_tok(p);
        skip_newlines(p);
        l = make_binop(p, line, TAS_OP_BITXOR, l, parse_bitand(p));
    }
    return l;
}

static TasExpr *parse_bitor(Parser *p) {
    TasExpr *l = parse_bitxor(p);
    while (p->cur.kind == TOK_PIPE) {
        int line = p->cur.line;
        next_tok(p);
        skip_newlines(p);
        l = make_binop(p, line, TAS_OP_BITOR, l, parse_bitxor(p));
    }
    return l;
}

static TasExpr *parse_logic_and(Parser *p) {
    TasExpr *l = parse_bitor(p);
    while (p->cur.kind == TOK_ANDAND) {
        int line = p->cur.line;
        next_tok(p);
        skip_newlines(p);
        l = make_binop(p, line, TAS_OP_AND, l, parse_bitor(p));
    }
    return l;
}

static TasExpr *parse_logic_or(Parser *p) {
    TasExpr *l = parse_logic_and(p);
    while (p->cur.kind == TOK_OROR) {
        int line = p->cur.line;
        next_tok(p);
        skip_newlines(p);
        l = make_binop(p, line, TAS_OP_OR, l, parse_logic_and(p));
    }
    return l;
}

static TasExpr *parse_match_expr(Parser *p) {
    int line = p->cur.line;
    next_tok(p); /* consume 'match' */
    bool saved_no_sl = p->no_struct_lit;
    p->no_struct_lit = true;
    TasExpr *scrut = parse_logic_or(p);
    p->no_struct_lit = saved_no_sl;
    skip_newlines(p);
    expect_tok(p, TOK_LBRACE, "'{'");

    size_t arm_cap = 16;
    TasMatchArm *arms = (TasMatchArm *)malloc(arm_cap * sizeof(TasMatchArm));
    size_t arm_count = 0;

    skip_stmt_seps(p);
    while (p->cur.kind != TOK_RBRACE && p->cur.kind != TOK_EOF && !p->had_error) {
        TasMatchArm arm;
        memset(&arm, 0, sizeof(arm));

        if (p->cur.kind == TOK_IDENT) {
            arm.enum_name = tok_text(p, p->cur);
            next_tok(p);
        }
        expect_tok(p, TOK_DOT, "'.'");
        if (p->cur.kind != TOK_IDENT) {
            parse_error(p, p->cur.line, "expected variant name in match arm");
            break;
        }
        arm.variant_name = tok_text(p, p->cur);
        next_tok(p);

        if (match_tok(p, TOK_LPAREN)) {
            const char *binds[32];
            size_t bc = 0;
            if (p->cur.kind != TOK_RPAREN) {
                for (;;) {
                    if (p->cur.kind != TOK_IDENT) {
                        parse_error(p, p->cur.line, "expected binding identifier");
                        break;
                    }
                    if (bc >= 32) {
                        parse_error(p, p->cur.line, "too many match bindings (max 32)");
                        break;
                    }
                    binds[bc++] = tok_text(p, p->cur);
                    next_tok(p);
                    if (!match_tok(p, TOK_COMMA)) break;
                }
            }
            expect_tok(p, TOK_RPAREN, "')'");
            if (bc > 0) {
                arm.bindings = (const char **)tas_arena_alloc(&p->prog->arena,
                                                              bc * sizeof(const char *));
                memcpy(arm.bindings, binds, bc * sizeof(const char *));
                arm.binding_count = bc;
            }
        }

        expect_tok(p, TOK_FATARROW, "'=>'");
        skip_newlines(p);
        if (p->cur.kind == TOK_LBRACE) {
            arm.body = parse_block(p);
        } else {
            arm.body.stmts = NULL;
            arm.body.count = 0;
            arm.body.tail_expr = parse_expr(p);
        }
        if (arm_count == arm_cap) {
            arm_cap *= 2;
            arms = (TasMatchArm *)realloc(arms, arm_cap * sizeof(TasMatchArm));
        }
        arms[arm_count++] = arm;
        match_tok(p, TOK_COMMA);
        skip_stmt_seps(p);
    }
    expect_tok(p, TOK_RBRACE, "'}'");

    TasExpr *e = tas_expr_new(p->prog, TAS_EXPR_MATCH, line);
    e->u.match_expr.scrutinee = scrut;
    if (arm_count > 0) {
        e->u.match_expr.arms = (TasMatchArm *)tas_arena_alloc(&p->prog->arena,
                                                              arm_count * sizeof(TasMatchArm));
        memcpy(e->u.match_expr.arms, arms, arm_count * sizeof(TasMatchArm));
    }
    free(arms);
    e->u.match_expr.arm_count = arm_count;
    return e;
}

static TasExpr *parse_expr(Parser *p) {
    if (p->cur.kind == TOK_MATCH) {
        return parse_match_expr(p);
    }
    return parse_logic_or(p);
}

/* ---- Statement & Block Parsing ---- */

static TasStmt *parse_if_stmt(Parser *p) {
    int line = p->cur.line;
    next_tok(p); /* consume 'if' */
    bool saved_no_sl = p->no_struct_lit;
    p->no_struct_lit = true;
    TasExpr *cond = parse_expr(p);
    p->no_struct_lit = saved_no_sl;
    skip_newlines(p);
    TasBlock then_b = parse_block(p);

    TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_IF, line);
    s->u.if_s.cond = cond;
    s->u.if_s.then_b = then_b;

    /* Check for 'else' on same or following line */
    skip_newlines(p);
    if (p->cur.kind == TOK_ELSE) {
        next_tok(p);
        skip_newlines(p);
        s->u.if_s.has_else = true;
        if (p->cur.kind == TOK_IF) {
            TasStmt *elif = parse_if_stmt(p);
            TasStmt **arr = (TasStmt **)tas_arena_alloc(&p->prog->arena, sizeof(TasStmt *));
            arr[0] = elif;
            s->u.if_s.else_b.stmts = arr;
            s->u.if_s.else_b.count = 1;
            s->u.if_s.else_b.tail_expr = NULL;
        } else {
            s->u.if_s.else_b = parse_block(p);
        }
    }
    return s;
}

static TasStmt *parse_stmt(Parser *p, bool *is_bare_expr) {
    *is_bare_expr = false;
    int line = p->cur.line;

    /* let [mut] x [: T] = expr  /  var x [: T] = expr */
    if (p->cur.kind == TOK_LET || p->cur.kind == TOK_VAR) {
        bool is_mut = (p->cur.kind == TOK_VAR);
        next_tok(p);
        if (!is_mut && match_tok(p, TOK_MUT)) is_mut = true;
        if (p->cur.kind != TOK_IDENT) {
            parse_error(p, p->cur.line, "expected variable name");
            return tas_stmt_new(p->prog, TAS_STMT_EXPR, line);
        }
        const char *name = tok_text(p, p->cur);
        next_tok(p);
        TasType ty = { TAS_TY_UNKNOWN, NULL };
        if (match_tok(p, TOK_COLON)) {
            ty = parse_type(p);
        }
        expect_tok(p, TOK_EQ, "'='");
        skip_newlines(p);
        TasExpr *init = parse_expr(p);
        TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_LET, line);
        s->u.let_s.name = name;
        s->u.let_s.type = ty;
        s->u.let_s.init = init;
        s->u.let_s.is_mut = is_mut;
        return s;
    }

    if (p->cur.kind == TOK_LBRACE) {
        TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_BLOCK, line);
        s->u.block_s = parse_block(p);
        return s;
    }

    if (p->cur.kind == TOK_IF) {
        return parse_if_stmt(p);
    }

    if (p->cur.kind == TOK_WHILE) {
        next_tok(p);
        bool saved_no_sl = p->no_struct_lit;
        p->no_struct_lit = true;
        TasExpr *cond = parse_expr(p);
        p->no_struct_lit = saved_no_sl;
        skip_newlines(p);
        TasBlock body = parse_block(p);
        TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_WHILE, line);
        s->u.while_s.cond = cond;
        s->u.while_s.body = body;
        return s;
    }

    if (p->cur.kind == TOK_FOR) {
        next_tok(p);
        if (p->cur.kind != TOK_IDENT) {
            parse_error(p, p->cur.line, "expected loop variable in 'for'");
            return tas_stmt_new(p->prog, TAS_STMT_EXPR, line);
        }
        const char *var = tok_text(p, p->cur);
        next_tok(p);
        expect_tok(p, TOK_IN, "'in'");
        bool saved_no_sl = p->no_struct_lit;
        p->no_struct_lit = true;
        TasExpr *start = parse_expr(p);
        bool inclusive = false;
        if (match_tok(p, TOK_DOTDOTEQ)) {
            inclusive = true;
        } else {
            expect_tok(p, TOK_DOTDOT, "'..' or '..='");
        }
        TasExpr *end = parse_expr(p);
        p->no_struct_lit = saved_no_sl;
        skip_newlines(p);
        TasBlock body = parse_block(p);
        TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_FOR, line);
        s->u.for_s.var_name = var;
        s->u.for_s.start = start;
        s->u.for_s.end = end;
        s->u.for_s.inclusive = inclusive;
        s->u.for_s.body = body;
        return s;
    }

    if (p->cur.kind == TOK_BREAK) {
        next_tok(p);
        return tas_stmt_new(p->prog, TAS_STMT_BREAK, line);
    }

    if (p->cur.kind == TOK_CONTINUE) {
        next_tok(p);
        return tas_stmt_new(p->prog, TAS_STMT_CONTINUE, line);
    }

    if (p->cur.kind == TOK_RETURN) {
        next_tok(p);
        TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_RETURN, line);
        if (p->cur.kind != TOK_NEWLINE && p->cur.kind != TOK_SEMI &&
            p->cur.kind != TOK_RBRACE && p->cur.kind != TOK_EOF) {
            s->u.return_s.value = parse_expr(p);
        }
        return s;
    }

    if (p->cur.kind == TOK_BECOME) {
        next_tok(p);
        if (p->cur.kind != TOK_IDENT) {
            parse_error(p, p->cur.line, "expected function name after 'become'");
            return tas_stmt_new(p->prog, TAS_STMT_EXPR, line);
        }
        const char *callee = tok_text(p, p->cur);
        next_tok(p);
        expect_tok(p, TOK_LPAREN, "'('");
        TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_BECOME, line);
        s->u.become_s.callee = callee;
        parse_arg_list(p, &s->u.become_s.args, &s->u.become_s.arg_count);
        return s;
    }

    if (p->cur.kind == TOK_WITH) {
        next_tok(p);
        if (p->cur.kind == TOK_IDENT && p->cur.len == 5 &&
            memcmp(p->cur.start, "Arena", 5) == 0) {
            next_tok(p);
            expect_tok(p, TOK_DOT, "'.'");
            expect_tok(p, TOK_IDENT, "'new'");
            expect_tok(p, TOK_LPAREN, "'('");
            expect_tok(p, TOK_RPAREN, "')'");
            skip_newlines(p);
            TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_WITH_ARENA, line);
            s->u.with_arena_s.body = parse_block(p);
            return s;
        }
        if (p->cur.kind == TOK_IDENT && p->cur.len == 4 &&
            memcmp(p->cur.start, "task", 4) == 0) {
            next_tok(p);
            expect_tok(p, TOK_DOT, "'.'");
            expect_tok(p, TOK_IDENT, "'deterministic'");
            expect_tok(p, TOK_LPAREN, "'('");
            if (p->cur.kind == TOK_IDENT && peek_next(p).kind == TOK_COLON) {
                next_tok(p); /* consume 'seed' */
                next_tok(p); /* consume ':' */
            }
            TasExpr *seed = parse_expr(p);
            expect_tok(p, TOK_RPAREN, "')'");
            skip_newlines(p);
            TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_WITH_DET, line);
            s->u.with_det_s.seed = seed;
            s->u.with_det_s.body = parse_block(p);
            return s;
        }
        parse_error(p, line, "unsupported 'with' handler");
        return tas_stmt_new(p->prog, TAS_STMT_EXPR, line);
    }

    if (p->cur.kind == TOK_ASSERT) {
        next_tok(p);
        TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_ASSERT, line);
        s->u.assert_s.cond = parse_expr(p);
        s->u.assert_s.is_eq = false;
        return s;
    }

    if (p->cur.kind == TOK_ASSERT_EQ) {
        next_tok(p);
        expect_tok(p, TOK_LPAREN, "'('");
        skip_newlines(p);
        TasExpr *lhs = parse_expr(p);
        skip_newlines(p);
        expect_tok(p, TOK_COMMA, "','");
        skip_newlines(p);
        TasExpr *rhs = parse_expr(p);
        skip_newlines(p);
        expect_tok(p, TOK_RPAREN, "')'");
        TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_ASSERT, line);
        s->u.assert_s.cond = lhs;
        s->u.assert_s.rhs = rhs;
        s->u.assert_s.is_eq = true;
        return s;
    }

    /* Otherwise parse an expression, then check for assignment / index assignment */
    TasExpr *e = parse_expr(p);
    if (e->kind == TAS_EXPR_VAR &&
        (p->cur.kind == TOK_EQ || p->cur.kind == TOK_PLUSEQ ||
         p->cur.kind == TOK_MINUSEQ || p->cur.kind == TOK_STAREQ)) {
        TasAssignOp op = (p->cur.kind == TOK_EQ) ? TAS_ASSIGN_EQ
                       : (p->cur.kind == TOK_PLUSEQ) ? TAS_ASSIGN_ADD
                       : (p->cur.kind == TOK_MINUSEQ) ? TAS_ASSIGN_SUB
                                                      : TAS_ASSIGN_MUL;
        next_tok(p);
        skip_newlines(p);
        TasExpr *val = parse_expr(p);
        TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_ASSIGN, line);
        s->u.assign_s.name = e->u.var_name;
        s->u.assign_s.op = op;
        s->u.assign_s.value = val;
        return s;
    }
    if (e->kind == TAS_EXPR_FIELD &&
        (p->cur.kind == TOK_EQ || p->cur.kind == TOK_PLUSEQ ||
         p->cur.kind == TOK_MINUSEQ || p->cur.kind == TOK_STAREQ)) {
        TasAssignOp op = (p->cur.kind == TOK_EQ) ? TAS_ASSIGN_EQ
                       : (p->cur.kind == TOK_PLUSEQ) ? TAS_ASSIGN_ADD
                       : (p->cur.kind == TOK_MINUSEQ) ? TAS_ASSIGN_SUB
                                                      : TAS_ASSIGN_MUL;
        next_tok(p);
        skip_newlines(p);
        TasExpr *val = parse_expr(p);
        TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_FIELD_ASSIGN, line);
        s->u.field_assign_s.target = e;
        s->u.field_assign_s.op = op;
        s->u.field_assign_s.value = val;
        return s;
    }
    if (e->kind == TAS_EXPR_INDEX &&
        (e->u.index.base->kind == TAS_EXPR_VAR || e->u.index.base->kind == TAS_EXPR_FIELD) &&
        p->cur.kind == TOK_EQ) {
        next_tok(p);
        skip_newlines(p);
        TasExpr *val = parse_expr(p);
        TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_INDEX_ASSIGN, line);
        s->u.index_assign_s.base_name = (e->u.index.base->kind == TAS_EXPR_VAR)
                                            ? e->u.index.base->u.var_name
                                            : NULL;
        s->u.index_assign_s.base_expr = e->u.index.base;
        s->u.index_assign_s.index = e->u.index.index;
        s->u.index_assign_s.value = val;
        return s;
    }

    *is_bare_expr = true;
    TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_EXPR, line);
    s->u.expr_s.expr = e;
    return s;
}

static TasBlock parse_block(Parser *p) {
    TasBlock blk = { NULL, 0, NULL };
    expect_tok(p, TOK_LBRACE, "'{'");

    size_t cap = 16;
    TasStmt **list = (TasStmt **)malloc(cap * sizeof(TasStmt *));
    size_t count = 0;

    skip_stmt_seps(p);
    while (p->cur.kind != TOK_RBRACE && p->cur.kind != TOK_EOF && !p->had_error) {
        bool is_bare_expr = false;
        TasStmt *s = parse_stmt(p, &is_bare_expr);
        bool had_semi = false;
        while (p->cur.kind == TOK_SEMI) {
            had_semi = true;
            next_tok(p);
        }
        skip_newlines(p);

        if (is_bare_expr && !had_semi && p->cur.kind == TOK_RBRACE) {
            blk.tail_expr = s->u.expr_s.expr;
            break;
        }
        if (count == cap) {
            cap *= 2;
            list = (TasStmt **)realloc(list, cap * sizeof(TasStmt *));
        }
        list[count++] = s;
        skip_stmt_seps(p);
    }
    expect_tok(p, TOK_RBRACE, "'}'");

    if (count > 0) {
        blk.stmts = (TasStmt **)tas_arena_alloc(&p->prog->arena, count * sizeof(TasStmt *));
        memcpy(blk.stmts, list, count * sizeof(TasStmt *));
        blk.count = count;
    }
    free(list);
    return blk;
}

/* ---- Top-Level Declaration Parsing ---- */

static void parse_struct(Parser *p, bool is_pub, TasStruct *out) {
    memset(out, 0, sizeof(*out));
    out->is_pub = is_pub;
    out->line = p->cur.line;
    next_tok(p); /* consume 'struct' */
    if (p->cur.kind != TOK_IDENT) {
        parse_error(p, p->cur.line, "expected struct name");
        return;
    }
    out->name = tok_text(p, p->cur);
    next_tok(p);
    skip_newlines(p);
    expect_tok(p, TOK_LBRACE, "'{'");

    size_t fcap = 16, fc = 0;
    TasStructField *fields = (TasStructField *)malloc(fcap * sizeof(TasStructField));
    skip_stmt_seps(p);
    while (p->cur.kind != TOK_RBRACE && p->cur.kind != TOK_EOF && !p->had_error) {
        if (p->cur.kind != TOK_IDENT) {
            parse_error(p, p->cur.line, "expected struct field name");
            break;
        }
        const char *fname = tok_text(p, p->cur);
        next_tok(p);
        expect_tok(p, TOK_COLON, "':'");
        TasType fty = parse_type(p);
        if (fc == fcap) {
            fcap *= 2;
            fields = (TasStructField *)realloc(fields, fcap * sizeof(TasStructField));
        }
        fields[fc].name = fname;
        fields[fc].type = fty;
        fc++;
        match_tok(p, TOK_COMMA);
        skip_stmt_seps(p);
    }
    expect_tok(p, TOK_RBRACE, "'}'");
    if (fc > 0) {
        out->fields = (TasStructField *)tas_arena_alloc(&p->prog->arena,
                                                        fc * sizeof(TasStructField));
        memcpy(out->fields, fields, fc * sizeof(TasStructField));
        out->field_count = fc;
    }
    free(fields);
}

static void parse_enum(Parser *p, bool is_pub, TasEnum *out) {
    memset(out, 0, sizeof(*out));
    out->is_pub = is_pub;
    out->line = p->cur.line;
    next_tok(p); /* consume 'enum' */
    if (p->cur.kind != TOK_IDENT) {
        parse_error(p, p->cur.line, "expected enum name");
        return;
    }
    out->name = tok_text(p, p->cur);
    next_tok(p);
    skip_newlines(p);
    expect_tok(p, TOK_LBRACE, "'{'");

    size_t vcap = 16, vc = 0;
    TasVariant *vars = (TasVariant *)malloc(vcap * sizeof(TasVariant));
    skip_stmt_seps(p);
    while (p->cur.kind != TOK_RBRACE && p->cur.kind != TOK_EOF && !p->had_error) {
        TasVariant v;
        memset(&v, 0, sizeof(v));
        if (p->cur.kind != TOK_IDENT) {
            parse_error(p, p->cur.line, "expected enum variant name");
            break;
        }
        v.name = tok_text(p, p->cur);
        next_tok(p);
        if (match_tok(p, TOK_LPAREN)) {
            TasType fields[32];
            size_t fc = 0;
            if (p->cur.kind != TOK_RPAREN) {
                for (;;) {
                    if (fc >= 32) {
                        parse_error(p, p->cur.line, "too many enum variant fields (max 32)");
                        break;
                    }
                    fields[fc++] = parse_type(p);
                    if (!match_tok(p, TOK_COMMA)) break;
                }
            }
            expect_tok(p, TOK_RPAREN, "')'");
            if (fc > 0) {
                v.fields = (TasType *)tas_arena_alloc(&p->prog->arena, fc * sizeof(TasType));
                memcpy(v.fields, fields, fc * sizeof(TasType));
                v.field_count = fc;
            }
        }
        if (vc == vcap) {
            vcap *= 2;
            vars = (TasVariant *)realloc(vars, vcap * sizeof(TasVariant));
        }
        vars[vc++] = v;
        match_tok(p, TOK_COMMA);
        skip_stmt_seps(p);
    }
    expect_tok(p, TOK_RBRACE, "'}'");
    if (vc > 0) {
        out->variants = (TasVariant *)tas_arena_alloc(&p->prog->arena, vc * sizeof(TasVariant));
        memcpy(out->variants, vars, vc * sizeof(TasVariant));
        out->variant_count = vc;
    }
    free(vars);
}

static void parse_fn(Parser *p, bool is_pub, TasFn *out) {
    memset(out, 0, sizeof(*out));
    out->is_pub = is_pub;
    out->line = p->cur.line;
    out->ret_type.kind = TAS_TY_VOID;
    next_tok(p); /* consume 'fn' */
    if (p->cur.kind != TOK_IDENT) {
        parse_error(p, p->cur.line, "expected function name");
        return;
    }
    out->name = tok_text(p, p->cur);
    next_tok(p);
    expect_tok(p, TOK_LPAREN, "'('");

    TasParam params[64];
    size_t pc = 0;
    skip_newlines(p);
    if (p->cur.kind != TOK_RPAREN) {
        for (;;) {
            skip_newlines(p);
            if (p->cur.kind == TOK_RPAREN) break;
            TasParam pr;
            memset(&pr, 0, sizeof(pr));
            pr.is_mut = match_tok(p, TOK_MUT);
            if (p->cur.kind != TOK_IDENT) {
                parse_error(p, p->cur.line, "expected parameter name");
                break;
            }
            pr.name = tok_text(p, p->cur);
            next_tok(p);
            expect_tok(p, TOK_COLON, "':'");
            pr.type = parse_type(p);
            if (pc >= 64) {
                parse_error(p, p->cur.line, "too many function parameters (max 64)");
                return;
            }
            params[pc++] = pr;
            skip_newlines(p);
            if (!match_tok(p, TOK_COMMA)) break;
        }
    }
    expect_tok(p, TOK_RPAREN, "')'");
    if (pc > 0) {
        out->params = (TasParam *)tas_arena_alloc(&p->prog->arena, pc * sizeof(TasParam));
        memcpy(out->params, params, pc * sizeof(TasParam));
        out->param_count = pc;
    }

    if (match_tok(p, TOK_ARROW)) {
        out->ret_type = parse_type(p);
    }

    if (match_tok(p, TOK_WITH)) {
        const char *effs[16];
        size_t ec = 0;
        for (;;) {
            if (p->cur.kind != TOK_IDENT) {
                parse_error(p, p->cur.line, "expected effect name after 'with'");
                break;
            }
            const char *start = p->cur.start;
            const char *end = p->cur.start + p->cur.len;
            next_tok(p);
            while (p->cur.kind == TOK_DOT) {
                next_tok(p);
                if (p->cur.kind == TOK_IDENT) {
                    end = p->cur.start + p->cur.len;
                    next_tok(p);
                }
            }
            if (ec < 16) {
                effs[ec++] = tas_arena_strndup(&p->prog->arena, start, (size_t)(end - start));
            }
            if (!match_tok(p, TOK_PLUS)) break;
        }
        if (ec > 0) {
            out->effects = (const char **)tas_arena_alloc(&p->prog->arena,
                                                          ec * sizeof(const char *));
            memcpy(out->effects, effs, ec * sizeof(const char *));
            out->effect_count = ec;
        }
    }

    skip_newlines(p);
    out->body = parse_block(p);
}

static void parse_test(Parser *p, TasTest *out) {
    memset(out, 0, sizeof(*out));
    out->line = p->cur.line;
    next_tok(p); /* consume 'test' */
    if (p->cur.kind != TOK_STR) {
        parse_error(p, p->cur.line, "expected test name string");
        return;
    }
    out->name = unescape_string(p, p->cur);
    next_tok(p);
    skip_newlines(p);
    out->body = parse_block(p);
}

/* ---- Post-Parse Struct Type Resolution ---- */

static void resolve_type_ref(const TasProgram *prog, TasType *ty) {
    if (ty && ty->kind == TAS_TY_ENUM && ty->enum_name &&
        tas_find_struct(prog, ty->enum_name) != NULL) {
        ty->kind = TAS_TY_STRUCT;
    }
}

static void resolve_block_types(const TasProgram *prog, TasBlock *b);

static void resolve_expr_types(const TasProgram *prog, TasExpr *e) {
    if (!e) return;
    resolve_type_ref(prog, &e->inferred_type);
    switch (e->kind) {
        case TAS_EXPR_BINOP:
            resolve_expr_types(prog, e->u.binop.left);
            resolve_expr_types(prog, e->u.binop.right);
            break;
        case TAS_EXPR_UNOP:
            resolve_expr_types(prog, e->u.unop.operand);
            break;
        case TAS_EXPR_CALL:
            for (size_t i = 0; i < e->u.call.arg_count; i++)
                resolve_expr_types(prog, e->u.call.args[i].expr);
            break;
        case TAS_EXPR_METHOD_CALL:
            resolve_expr_types(prog, e->u.method_call.receiver);
            for (size_t i = 0; i < e->u.method_call.arg_count; i++)
                resolve_expr_types(prog, e->u.method_call.args[i].expr);
            break;
        case TAS_EXPR_FIELD:
            resolve_expr_types(prog, e->u.field.receiver);
            break;
        case TAS_EXPR_INDEX:
            resolve_expr_types(prog, e->u.index.base);
            resolve_expr_types(prog, e->u.index.index);
            break;
        case TAS_EXPR_STRUCT_LIT:
            for (size_t i = 0; i < e->u.struct_lit.init_count; i++)
                resolve_expr_types(prog, e->u.struct_lit.inits[i].value);
            break;
        case TAS_EXPR_MATCH:
            resolve_expr_types(prog, e->u.match_expr.scrutinee);
            for (size_t i = 0; i < e->u.match_expr.arm_count; i++)
                resolve_block_types(prog, &e->u.match_expr.arms[i].body);
            break;
        case TAS_EXPR_RACE:
            resolve_block_types(prog, &e->u.race.left);
            resolve_block_types(prog, &e->u.race.right);
            break;
        case TAS_EXPR_BLOCK:
            resolve_block_types(prog, &e->u.block);
            break;
        default:
            break;
    }
}

static void resolve_stmt_types(const TasProgram *prog, TasStmt *s) {
    if (!s) return;
    switch (s->kind) {
        case TAS_STMT_LET:
            resolve_type_ref(prog, &s->u.let_s.type);
            resolve_expr_types(prog, s->u.let_s.init);
            break;
        case TAS_STMT_ASSIGN:
            resolve_expr_types(prog, s->u.assign_s.value);
            break;
        case TAS_STMT_FIELD_ASSIGN:
            resolve_expr_types(prog, s->u.field_assign_s.target);
            resolve_expr_types(prog, s->u.field_assign_s.value);
            break;
        case TAS_STMT_INDEX_ASSIGN:
            resolve_expr_types(prog, s->u.index_assign_s.base_expr);
            resolve_expr_types(prog, s->u.index_assign_s.index);
            resolve_expr_types(prog, s->u.index_assign_s.value);
            break;
        case TAS_STMT_IF:
            resolve_expr_types(prog, s->u.if_s.cond);
            resolve_block_types(prog, &s->u.if_s.then_b);
            if (s->u.if_s.has_else) resolve_block_types(prog, &s->u.if_s.else_b);
            break;
        case TAS_STMT_WHILE:
            resolve_expr_types(prog, s->u.while_s.cond);
            resolve_block_types(prog, &s->u.while_s.body);
            break;
        case TAS_STMT_FOR:
            resolve_expr_types(prog, s->u.for_s.start);
            resolve_expr_types(prog, s->u.for_s.end);
            resolve_block_types(prog, &s->u.for_s.body);
            break;
        case TAS_STMT_RETURN:
            resolve_expr_types(prog, s->u.return_s.value);
            break;
        case TAS_STMT_BECOME:
            for (size_t i = 0; i < s->u.become_s.arg_count; i++)
                resolve_expr_types(prog, s->u.become_s.args[i].expr);
            break;
        case TAS_STMT_WITH_ARENA:
            resolve_block_types(prog, &s->u.with_arena_s.body);
            break;
        case TAS_STMT_WITH_DET:
            resolve_expr_types(prog, s->u.with_det_s.seed);
            resolve_block_types(prog, &s->u.with_det_s.body);
            break;
        case TAS_STMT_ASSERT:
            resolve_expr_types(prog, s->u.assert_s.cond);
            if (s->u.assert_s.is_eq) resolve_expr_types(prog, s->u.assert_s.rhs);
            break;
        case TAS_STMT_EXPR:
            resolve_expr_types(prog, s->u.expr_s.expr);
            break;
        case TAS_STMT_BLOCK:
            resolve_block_types(prog, &s->u.block_s);
            break;
        default:
            break;
    }
}

static void resolve_block_types(const TasProgram *prog, TasBlock *b) {
    if (!b) return;
    for (size_t i = 0; i < b->count; i++) resolve_stmt_types(prog, b->stmts[i]);
    resolve_expr_types(prog, b->tail_expr);
}

static void tas_resolve_types(TasProgram *prog) {
    for (size_t i = 0; i < prog->struct_count; i++) {
        for (size_t fi = 0; fi < prog->structs[i].field_count; fi++) {
            resolve_type_ref(prog, &prog->structs[i].fields[fi].type);
        }
    }
    for (size_t i = 0; i < prog->enum_count; i++) {
        for (size_t vi = 0; vi < prog->enums[i].variant_count; vi++) {
            for (size_t fi = 0; fi < prog->enums[i].variants[vi].field_count; fi++) {
                resolve_type_ref(prog, &prog->enums[i].variants[vi].fields[fi]);
            }
        }
    }
    for (size_t i = 0; i < prog->fn_count; i++) {
        resolve_type_ref(prog, &prog->fns[i].ret_type);
        for (size_t pi = 0; pi < prog->fns[i].param_count; pi++) {
            resolve_type_ref(prog, &prog->fns[i].params[pi].type);
        }
        resolve_block_types(prog, &prog->fns[i].body);
    }
    for (size_t i = 0; i < prog->test_count; i++) {
        resolve_block_types(prog, &prog->tests[i].body);
    }
}

/* ---- Multi-file Unit Loader ---- */

typedef struct {
    TasStruct *structs; size_t sc, scap;
    TasEnum   *enums;   size_t ec, ecap;
    TasFn     *fns;     size_t fc, fcap;
    TasTest   *tests;   size_t tc, tcap;
    char     **loaded;  size_t lc, lcap;
} ParseUnitState;

static void pus_free(ParseUnitState *st) {
    free(st->structs);
    free(st->enums);
    free(st->fns);
    free(st->tests);
    for (size_t i = 0; i < st->lc; i++) free(st->loaded[i]);
    free(st->loaded);
}

static bool pus_has_loaded(const ParseUnitState *st, const char *canon) {
    for (size_t i = 0; i < st->lc; i++) {
        if (strcmp(st->loaded[i], canon) == 0) return true;
    }
    return false;
}

static void pus_mark_loaded(ParseUnitState *st, const char *canon) {
    if (st->lc == st->lcap) {
        st->lcap = st->lcap ? st->lcap * 2 : 16;
        st->loaded = (char **)realloc(st->loaded, st->lcap * sizeof(char *));
    }
    size_t n = strlen(canon);
    char *copy = (char *)malloc(n + 1);
    memcpy(copy, canon, n + 1);
    st->loaded[st->lc++] = copy;
}

static char *read_file_for_parser(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';
    *out_len = got;
    return buf;
}

static bool parse_source_into_unit(const char *src, size_t len, const char *cur_file,
                                   TasProgram *prog, ParseUnitState *st,
                                   char *err_buf, size_t err_cap);

static bool parse_file_into_unit(const char *path, TasProgram *prog, ParseUnitState *st,
                                 char *err_buf, size_t err_cap) {
    char resolved[PATH_MAX];
    const char *canon = realpath(path, resolved) ? resolved : path;
    if (pus_has_loaded(st, canon)) return true;

    size_t len = 0;
    char *src = read_file_for_parser(path, &len);
    if (!src) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "cannot open '%s': %s", path, strerror(errno));
        }
        return false;
    }
    pus_mark_loaded(st, canon);
    bool ok = parse_source_into_unit(src, len, canon, prog, st, err_buf, err_cap);
    free(src);
    return ok;
}

static bool parse_source_into_unit(const char *src, size_t len, const char *cur_file,
                                   TasProgram *prog, ParseUnitState *st,
                                   char *err_buf, size_t err_cap) {
    Parser p;
    memset(&p, 0, sizeof(p));
    tas_lexer_init(&p.lx, src, len);
    p.prog = prog;
    p.err_buf = err_buf;
    p.err_cap = err_cap;

    next_tok(&p);
    skip_stmt_seps(&p);
    while (p.cur.kind != TOK_EOF && !p.had_error) {
        if (p.cur.kind == TOK_USE) {
            next_tok(&p);
            if (p.cur.kind == TOK_STR) {
                char *rel = unescape_string(&p, p.cur);
                next_tok(&p);
                char joined[PATH_MAX];
                if (rel[0] == '/' || !cur_file) {
                    snprintf(joined, sizeof(joined), "%s", rel);
                } else {
                    const char *slash = strrchr(cur_file, '/');
                    if (slash) {
                        size_t dlen = (size_t)(slash - cur_file);
                        if (dlen >= sizeof(joined) - 2) dlen = sizeof(joined) - 2;
                        snprintf(joined, sizeof(joined), "%.*s/%s", (int)dlen, cur_file, rel);
                    } else {
                        snprintf(joined, sizeof(joined), "%s", rel);
                    }
                }
                if (!parse_file_into_unit(joined, prog, st, err_buf, err_cap)) {
                    return false;
                }
                skip_stmt_seps(&p);
                continue;
            }
            /* Optional top-level stdlib import: use std.<module>[.<item>] */
            if (!expect_tok(&p, TOK_IDENT, "module name or path string after 'use'")) break;
            while (match_tok(&p, TOK_DOT)) {
                if (!expect_tok(&p, TOK_IDENT, "identifier after '.'")) break;
            }
            skip_stmt_seps(&p);
            continue;
        }
        bool is_pub = match_tok(&p, TOK_PUB);
        if (p.cur.kind == TOK_STRUCT) {
            if (st->sc == st->scap) {
                st->scap = st->scap ? st->scap * 2 : 16;
                st->structs = (TasStruct *)realloc(st->structs, st->scap * sizeof(TasStruct));
            }
            parse_struct(&p, is_pub, &st->structs[st->sc++]);
        } else if (p.cur.kind == TOK_ENUM) {
            if (st->ec == st->ecap) {
                st->ecap = st->ecap ? st->ecap * 2 : 16;
                st->enums = (TasEnum *)realloc(st->enums, st->ecap * sizeof(TasEnum));
            }
            parse_enum(&p, is_pub, &st->enums[st->ec++]);
        } else if (p.cur.kind == TOK_FN) {
            if (st->fc == st->fcap) {
                st->fcap = st->fcap ? st->fcap * 2 : 32;
                st->fns = (TasFn *)realloc(st->fns, st->fcap * sizeof(TasFn));
            }
            parse_fn(&p, is_pub, &st->fns[st->fc++]);
        } else if (p.cur.kind == TOK_TEST) {
            if (st->tc == st->tcap) {
                st->tcap = st->tcap ? st->tcap * 2 : 32;
                st->tests = (TasTest *)realloc(st->tests, st->tcap * sizeof(TasTest));
            }
            parse_test(&p, &st->tests[st->tc++]);
        } else {
            parse_error(&p, p.cur.line, "unexpected top-level token '%.*s'",
                        (int)p.cur.len, p.cur.start ? p.cur.start : "<eof>");
            break;
        }
        skip_stmt_seps(&p);
    }

    return !p.had_error;
}

static void pus_commit_to_prog(ParseUnitState *st, TasProgram *prog) {
    if (st->sc > 0) {
        prog->structs = (TasStruct *)tas_arena_alloc(&prog->arena, st->sc * sizeof(TasStruct));
        memcpy(prog->structs, st->structs, st->sc * sizeof(TasStruct));
        prog->struct_count = st->sc;
    }
    if (st->ec > 0) {
        prog->enums = (TasEnum *)tas_arena_alloc(&prog->arena, st->ec * sizeof(TasEnum));
        memcpy(prog->enums, st->enums, st->ec * sizeof(TasEnum));
        prog->enum_count = st->ec;
    }
    if (st->fc > 0) {
        prog->fns = (TasFn *)tas_arena_alloc(&prog->arena, st->fc * sizeof(TasFn));
        memcpy(prog->fns, st->fns, st->fc * sizeof(TasFn));
        prog->fn_count = st->fc;
    }
    if (st->tc > 0) {
        prog->tests = (TasTest *)tas_arena_alloc(&prog->arena, st->tc * sizeof(TasTest));
        memcpy(prog->tests, st->tests, st->tc * sizeof(TasTest));
        prog->test_count = st->tc;
    }
    tas_resolve_types(prog);
}

bool tas_parse_source(const char *src, size_t len, TasProgram *prog,
                      char *err_buf, size_t err_cap) {
    if (err_buf && err_cap > 0) err_buf[0] = '\0';
    ParseUnitState st;
    memset(&st, 0, sizeof(st));
    bool ok = parse_source_into_unit(src, len, NULL, prog, &st, err_buf, err_cap);
    if (ok) pus_commit_to_prog(&st, prog);
    pus_free(&st);
    return ok;
}

bool tas_parse_file(const char *path, TasProgram *prog,
                    char *err_buf, size_t err_cap) {
    if (err_buf && err_cap > 0) err_buf[0] = '\0';
    ParseUnitState st;
    memset(&st, 0, sizeof(st));
    bool ok = parse_file_into_unit(path, prog, &st, err_buf, err_cap);
    if (ok) pus_commit_to_prog(&st, prog);
    pus_free(&st);
    return ok;
}
