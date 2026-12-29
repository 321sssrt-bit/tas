#include "tas.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    TasLexer    lx;
    TasTok      cur;
    TasTok      peek_tok;
    bool        has_peek;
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

    /* Slice type: [i64] */
    if (match_tok(p, TOK_LBRACKET)) {
        TasType inner = parse_type(p);
        expect_tok(p, TOK_RBRACKET, "']'");
        if (inner.kind == TAS_TY_I64) {
            ty.kind = TAS_TY_VEC_I64;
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

    /* Optional generic args: Vec[i64] or Vec<i64> */
    if (p->cur.kind == TOK_LBRACKET || p->cur.kind == TOK_LT) {
        TasTokKind close_tok = (p->cur.kind == TOK_LBRACKET) ? TOK_RBRACKET : TOK_GT;
        next_tok(p);
        parse_type(p);
        while (match_tok(p, TOK_COMMA)) {
            parse_type(p);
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
        ty.kind = TAS_TY_VEC_I64;
    } else if (name_tok.len == 5 && memcmp(name_tok.start, "Bytes", 5) == 0) {
        ty.kind = TAS_TY_BYTES;
    } else if (name_tok.len == 7 && memcmp(name_tok.start, "HashMap", 7) == 0) {
        ty.kind = TAS_TY_HASHMAP;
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
        TasExpr *e = parse_expr(p);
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
    TasExpr *scrut = parse_logic_or(p);
    skip_newlines(p);
    expect_tok(p, TOK_LBRACE, "'{'");

    TasMatchArm arms[32];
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
            const char *binds[16];
            size_t bc = 0;
            if (p->cur.kind != TOK_RPAREN) {
                for (;;) {
                    if (p->cur.kind != TOK_IDENT) {
                        parse_error(p, p->cur.line, "expected binding identifier");
                        break;
                    }
                    if (bc >= 16) {
                        parse_error(p, p->cur.line, "too many match bindings (max 16)");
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
        if (arm_count >= 32) {
            parse_error(p, p->cur.line, "too many match arms (max 32)");
            break;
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
    TasExpr *cond = parse_expr(p);
    skip_newlines(p);
    TasBlock then_b = parse_block(p);

    TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_IF, line);
    s->u.if_s.cond = cond;
    s->u.if_s.then_b = then_b;

    /* Check for 'else' possibly on same line */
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
        TasExpr *cond = parse_expr(p);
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
        TasExpr *start = parse_expr(p);
        bool inclusive = false;
        if (match_tok(p, TOK_DOTDOTEQ)) {
            inclusive = true;
        } else {
            expect_tok(p, TOK_DOTDOT, "'..' or '..='");
        }
        TasExpr *end = parse_expr(p);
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
    if (e->kind == TAS_EXPR_INDEX && e->u.index.base->kind == TAS_EXPR_VAR &&
        p->cur.kind == TOK_EQ) {
        next_tok(p);
        skip_newlines(p);
        TasExpr *val = parse_expr(p);
        TasStmt *s = tas_stmt_new(p->prog, TAS_STMT_INDEX_ASSIGN, line);
        s->u.index_assign_s.base_name = e->u.index.base->u.var_name;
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

    TasVariant vars[32];
    size_t vc = 0;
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
            TasType fields[16];
            size_t fc = 0;
            if (p->cur.kind != TOK_RPAREN) {
                for (;;) {
                    if (fc >= 16) {
                        parse_error(p, p->cur.line, "too many enum variant fields (max 16)");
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
        if (vc >= 32) {
            parse_error(p, p->cur.line, "too many enum variants (max 32)");
            break;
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

    TasParam params[32];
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
            if (pc >= 32) {
                parse_error(p, p->cur.line, "too many function parameters (max 32)");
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

bool tas_parse_source(const char *src, size_t len, TasProgram *prog,
                      char *err_buf, size_t err_cap) {
    Parser p;
    memset(&p, 0, sizeof(p));
    tas_lexer_init(&p.lx, src, len);
    p.prog = prog;
    p.err_buf = err_buf;
    p.err_cap = err_cap;
    if (err_buf && err_cap > 0) err_buf[0] = '\0';

    next_tok(&p);

    TasEnum enums[32];
    size_t ec = 0;
    TasFn fns[128];
    size_t fc = 0;
    TasTest tests[128];
    size_t tc = 0;

    skip_stmt_seps(&p);
    while (p.cur.kind != TOK_EOF && !p.had_error) {
        if (p.cur.kind == TOK_USE) {
            /* Optional top-level import: use std.<module>[.<item>] */
            next_tok(&p);
            if (!expect_tok(&p, TOK_IDENT, "module name after 'use'")) break;
            while (match_tok(&p, TOK_DOT)) {
                if (!expect_tok(&p, TOK_IDENT, "identifier after '.'")) break;
            }
            skip_stmt_seps(&p);
            continue;
        }
        bool is_pub = match_tok(&p, TOK_PUB);
        if (p.cur.kind == TOK_ENUM) {
            if (ec < 32) parse_enum(&p, is_pub, &enums[ec++]);
            else { parse_error(&p, p.cur.line, "too many enums"); break; }
        } else if (p.cur.kind == TOK_FN) {
            if (fc < 128) parse_fn(&p, is_pub, &fns[fc++]);
            else { parse_error(&p, p.cur.line, "too many functions"); break; }
        } else if (p.cur.kind == TOK_TEST) {
            if (tc < 128) parse_test(&p, &tests[tc++]);
            else { parse_error(&p, p.cur.line, "too many tests"); break; }
        } else {
            parse_error(&p, p.cur.line, "unexpected top-level token '%.*s'",
                        (int)p.cur.len, p.cur.start ? p.cur.start : "<eof>");
            break;
        }
        skip_stmt_seps(&p);
    }

    if (p.had_error) return false;

    if (ec > 0) {
        prog->enums = (TasEnum *)tas_arena_alloc(&prog->arena, ec * sizeof(TasEnum));
        memcpy(prog->enums, enums, ec * sizeof(TasEnum));
        prog->enum_count = ec;
    }
    if (fc > 0) {
        prog->fns = (TasFn *)tas_arena_alloc(&prog->arena, fc * sizeof(TasFn));
        memcpy(prog->fns, fns, fc * sizeof(TasFn));
        prog->fn_count = fc;
    }
    if (tc > 0) {
        prog->tests = (TasTest *)tas_arena_alloc(&prog->arena, tc * sizeof(TasTest));
        memcpy(prog->tests, tests, tc * sizeof(TasTest));
        prog->test_count = tc;
    }
    return true;
}
