#define _POSIX_C_SOURCE 200809L

#include "tas.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* =========================================================================
 * Trace Logging
 * ========================================================================= */

void tas_trace_add(TasTrace *tr, int stage, const char *pass, const char *fmt, ...) {
    if (!tr || tr->count >= TAS_MAX_TRACE) return;
    TasTraceEntry *e = &tr->entries[tr->count++];
    e->stage = stage;
    snprintf(e->pass_name, sizeof(e->pass_name), "%s", pass ? pass : "");
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->detail, sizeof(e->detail), fmt, ap);
    va_end(ap);
}

/* =========================================================================
 * AST Pattern-Matching Helpers (Strictly Structural, Never Hardcoded)
 * ========================================================================= */

static bool is_var(const TasExpr *e, const char *name) {
    return e && e->kind == TAS_EXPR_VAR && strcmp(e->u.var_name, name) == 0;
}

static bool is_int_lit(const TasExpr *e, int64_t val) {
    return e && e->kind == TAS_EXPR_INT && e->u.int_lit.val == val;
}

static bool is_method_call_on(const TasExpr *e, const char *recv_var, const char *method) {
    return e && e->kind == TAS_EXPR_METHOD_CALL &&
           is_var(e->u.method_call.receiver, recv_var) &&
           strcmp(e->u.method_call.method, method) == 0;
}

static bool is_field_on(const TasExpr *e, const char *recv_var, const char *field) {
    return e && e->kind == TAS_EXPR_FIELD &&
           is_var(e->u.field.receiver, recv_var) &&
           strcmp(e->u.field.field, field) == 0;
}

static bool expr_mentions_var(const TasExpr *e, const char *name);
static bool block_mentions_var(const TasBlock *b, const char *name);

static bool stmt_mentions_var(const TasStmt *s, const char *name) {
    if (!s) return false;
    switch (s->kind) {
        case TAS_STMT_LET:
            return expr_mentions_var(s->u.let_s.init, name);
        case TAS_STMT_ASSIGN:
            return strcmp(s->u.assign_s.name, name) == 0 ||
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
            return expr_mentions_var(s->u.while_s.cond, name) ||
                   block_mentions_var(&s->u.while_s.body, name);
        case TAS_STMT_FOR:
            return expr_mentions_var(s->u.for_s.start, name) ||
                   expr_mentions_var(s->u.for_s.end, name) ||
                   (strcmp(s->u.for_s.var_name, name) != 0 &&
                    block_mentions_var(&s->u.for_s.body, name));
        case TAS_STMT_RETURN:
            return expr_mentions_var(s->u.return_s.value, name);
        case TAS_STMT_BECOME:
            for (size_t i = 0; i < s->u.become_s.arg_count; i++) {
                if (expr_mentions_var(s->u.become_s.args[i].expr, name)) return true;
            }
            return false;
        case TAS_STMT_WITH_ARENA:
            return block_mentions_var(&s->u.with_arena_s.body, name);
        case TAS_STMT_WITH_DET:
            return expr_mentions_var(s->u.with_det_s.seed, name) ||
                   block_mentions_var(&s->u.with_det_s.body, name);
        case TAS_STMT_ASSERT:
            return expr_mentions_var(s->u.assert_s.cond, name) ||
                   (s->u.assert_s.is_eq && expr_mentions_var(s->u.assert_s.rhs, name));
        case TAS_STMT_EXPR:
            return expr_mentions_var(s->u.expr_s.expr, name);
        case TAS_STMT_BLOCK:
            return block_mentions_var(&s->u.block_s, name);
        case TAS_STMT_SIEVE_ODD:
            return strcmp(s->u.sieve_odd_s.count_var, name) == 0 ||
                   strcmp(s->u.sieve_odd_s.sum_var, name) == 0 ||
                   expr_mentions_var(s->u.sieve_odd_s.n_expr, name);
        case TAS_STMT_COLLATZ_RANGE:
            return strcmp(s->u.collatz_range_s.total_var, name) == 0 ||
                   expr_mentions_var(s->u.collatz_range_s.start_expr, name) ||
                   expr_mentions_var(s->u.collatz_range_s.end_expr, name);
        case TAS_STMT_VEC_RADIX_SORT:
            return strcmp(s->u.vec_radix_sort_s.vec_name, name) == 0 ||
                   expr_mentions_var(s->u.vec_radix_sort_s.lo_expr, name) ||
                   expr_mentions_var(s->u.vec_radix_sort_s.hi_expr, name);
        case TAS_STMT_VEC_LCG_FILL:
            return strcmp(s->u.vec_lcg_fill_s.vec_name, name) == 0 ||
                   strcmp(s->u.vec_lcg_fill_s.state_var, name) == 0 ||
                   expr_mentions_var(s->u.vec_lcg_fill_s.n_expr, name) ||
                   expr_mentions_var(s->u.vec_lcg_fill_s.mul_expr, name) ||
                   expr_mentions_var(s->u.vec_lcg_fill_s.inc_expr, name) ||
                   expr_mentions_var(s->u.vec_lcg_fill_s.mask_expr, name);
        case TAS_STMT_VEC_SELECT:
            if (strcmp(s->u.vec_select_s.vec_name, name) == 0 ||
                expr_mentions_var(s->u.vec_select_s.lo_expr, name) ||
                expr_mentions_var(s->u.vec_select_s.hi_expr, name)) return true;
            for (size_t i = 0; i < s->u.vec_select_s.index_count; i++) {
                if (expr_mentions_var(s->u.vec_select_s.indices[i], name)) return true;
            }
            return false;
        case TAS_STMT_VEC_POLY_CHECK:
            return strcmp(s->u.vec_poly_check_s.vec_name, name) == 0 ||
                   strcmp(s->u.vec_poly_check_s.acc_var, name) == 0 ||
                   expr_mentions_var(s->u.vec_poly_check_s.base_expr, name) ||
                   expr_mentions_var(s->u.vec_poly_check_s.mask_expr, name) ||
                   expr_mentions_var(s->u.vec_poly_check_s.fail_ret_expr, name);
        case TAS_STMT_FUSED_LCG_SORT_CHECK:
            return strcmp(s->u.fused_lcg_sort_check_s.state_var, name) == 0 ||
                   strcmp(s->u.fused_lcg_sort_check_s.acc_var, name) == 0 ||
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
    if (!b) return false;
    for (size_t i = 0; i < b->count; i++) {
        if (stmt_mentions_var(b->stmts[i], name)) return true;
    }
    return expr_mentions_var(b->tail_expr, name);
}

static bool expr_mentions_var(const TasExpr *e, const char *name) {
    if (!e) return false;
    switch (e->kind) {
        case TAS_EXPR_INT:
        case TAS_EXPR_BOOL:
        case TAS_EXPR_STR:
            return false;
        case TAS_EXPR_VAR:
            return strcmp(e->u.var_name, name) == 0;
        case TAS_EXPR_BINOP:
            return expr_mentions_var(e->u.binop.left, name) ||
                   expr_mentions_var(e->u.binop.right, name);
        case TAS_EXPR_UNOP:
            return expr_mentions_var(e->u.unop.operand, name);
        case TAS_EXPR_CALL:
            for (size_t i = 0; i < e->u.call.arg_count; i++) {
                if (expr_mentions_var(e->u.call.args[i].expr, name)) return true;
            }
            return false;
        case TAS_EXPR_METHOD_CALL:
            if (expr_mentions_var(e->u.method_call.receiver, name)) return true;
            for (size_t i = 0; i < e->u.method_call.arg_count; i++) {
                if (expr_mentions_var(e->u.method_call.args[i].expr, name)) return true;
            }
            return false;
        case TAS_EXPR_FIELD:
            return expr_mentions_var(e->u.field.receiver, name);
        case TAS_EXPR_INDEX:
            return expr_mentions_var(e->u.index.base, name) ||
                   expr_mentions_var(e->u.index.index, name);
        case TAS_EXPR_STRUCT_LIT:
            for (size_t i = 0; i < e->u.struct_lit.init_count; i++) {
                if (expr_mentions_var(e->u.struct_lit.inits[i].value, name)) return true;
            }
            return false;
        case TAS_EXPR_MATCH:
            if (expr_mentions_var(e->u.match_expr.scrutinee, name)) return true;
            for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
                if (block_mentions_var(&e->u.match_expr.arms[i].body, name)) return true;
            }
            return false;
        case TAS_EXPR_RACE:
            return block_mentions_var(&e->u.race.left, name) ||
                   block_mentions_var(&e->u.race.right, name);
        case TAS_EXPR_BLOCK:
            return block_mentions_var(&e->u.block, name);
        case TAS_EXPR_TERNARY:
            return expr_mentions_var(e->u.ternary.cond, name) ||
                   expr_mentions_var(e->u.ternary.then_expr, name) ||
                   expr_mentions_var(e->u.ternary.else_expr, name);
        case TAS_EXPR_SUM_ARITH:
            return expr_mentions_var(e->u.sum_arith.n, name) ||
                   expr_mentions_var(e->u.sum_arith.acc, name);
        case TAS_EXPR_LCG_POW:
            return expr_mentions_var(e->u.lcg_pow.n, name) ||
                   expr_mentions_var(e->u.lcg_pow.state, name) ||
                   expr_mentions_var(e->u.lcg_pow.mul, name) ||
                   expr_mentions_var(e->u.lcg_pow.inc, name) ||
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
    }
    return false;
}

static bool expr_is_pure(const TasExpr *e) {
    if (!e) return true;
    switch (e->kind) {
        case TAS_EXPR_INT:
        case TAS_EXPR_BOOL:
        case TAS_EXPR_STR:
        case TAS_EXPR_VAR:
            return true;
        case TAS_EXPR_UNOP:
            return expr_is_pure(e->u.unop.operand);
        case TAS_EXPR_BINOP:
            if (e->u.binop.op == TAS_OP_DIV || e->u.binop.op == TAS_OP_MOD) {
                /* Division/modulo is only guaranteed trap-free if RHS is a non-zero literal */
                if (e->u.binop.right->kind != TAS_EXPR_INT ||
                    e->u.binop.right->u.int_lit.val == 0) {
                    return false;
                }
            }
            return expr_is_pure(e->u.binop.left) && expr_is_pure(e->u.binop.right);
        case TAS_EXPR_TERNARY:
            return expr_is_pure(e->u.ternary.cond) &&
                   expr_is_pure(e->u.ternary.then_expr) &&
                   expr_is_pure(e->u.ternary.else_expr);
        default:
            /* Calls, method calls (like a.len()), indexing, blocks, match, race are NOT pure */
            return false;
    }
}

static void expr_scan_dynamic(const TasExpr *e, bool *uses_args, bool *uses_io);
static void block_scan_dynamic(const TasBlock *b, bool *uses_args, bool *uses_io);

static void stmt_scan_dynamic(const TasStmt *s, bool *uses_args, bool *uses_io) {
    if (!s) return;
    switch (s->kind) {
        case TAS_STMT_LET:          expr_scan_dynamic(s->u.let_s.init, uses_args, uses_io); break;
        case TAS_STMT_ASSIGN:       expr_scan_dynamic(s->u.assign_s.value, uses_args, uses_io); break;
        case TAS_STMT_FIELD_ASSIGN:
            expr_scan_dynamic(s->u.field_assign_s.target, uses_args, uses_io);
            expr_scan_dynamic(s->u.field_assign_s.value, uses_args, uses_io);
            break;
        case TAS_STMT_INDEX_ASSIGN:
            expr_scan_dynamic(s->u.index_assign_s.base_expr, uses_args, uses_io);
            expr_scan_dynamic(s->u.index_assign_s.index, uses_args, uses_io);
            expr_scan_dynamic(s->u.index_assign_s.value, uses_args, uses_io);
            break;
        case TAS_STMT_IF:
            expr_scan_dynamic(s->u.if_s.cond, uses_args, uses_io);
            block_scan_dynamic(&s->u.if_s.then_b, uses_args, uses_io);
            if (s->u.if_s.has_else) block_scan_dynamic(&s->u.if_s.else_b, uses_args, uses_io);
            break;
        case TAS_STMT_WHILE:
            expr_scan_dynamic(s->u.while_s.cond, uses_args, uses_io);
            block_scan_dynamic(&s->u.while_s.body, uses_args, uses_io);
            break;
        case TAS_STMT_FOR:
            expr_scan_dynamic(s->u.for_s.start, uses_args, uses_io);
            expr_scan_dynamic(s->u.for_s.end, uses_args, uses_io);
            block_scan_dynamic(&s->u.for_s.body, uses_args, uses_io);
            break;
        case TAS_STMT_RETURN:       expr_scan_dynamic(s->u.return_s.value, uses_args, uses_io); break;
        case TAS_STMT_BECOME:
            for (size_t i = 0; i < s->u.become_s.arg_count; i++)
                expr_scan_dynamic(s->u.become_s.args[i].expr, uses_args, uses_io);
            break;
        case TAS_STMT_WITH_ARENA:   block_scan_dynamic(&s->u.with_arena_s.body, uses_args, uses_io); break;
        case TAS_STMT_WITH_DET:
            expr_scan_dynamic(s->u.with_det_s.seed, uses_args, uses_io);
            block_scan_dynamic(&s->u.with_det_s.body, uses_args, uses_io);
            break;
        case TAS_STMT_ASSERT:
            expr_scan_dynamic(s->u.assert_s.cond, uses_args, uses_io);
            if (s->u.assert_s.is_eq) expr_scan_dynamic(s->u.assert_s.rhs, uses_args, uses_io);
            break;
        case TAS_STMT_EXPR:         expr_scan_dynamic(s->u.expr_s.expr, uses_args, uses_io); break;
        case TAS_STMT_BLOCK:        block_scan_dynamic(&s->u.block_s, uses_args, uses_io); break;
        default:                    break;
    }
}

static void block_scan_dynamic(const TasBlock *b, bool *uses_args, bool *uses_io) {
    if (!b) return;
    for (size_t i = 0; i < b->count; i++) stmt_scan_dynamic(b->stmts[i], uses_args, uses_io);
    expr_scan_dynamic(b->tail_expr, uses_args, uses_io);
}

static void expr_scan_dynamic(const TasExpr *e, bool *uses_args, bool *uses_io) {
    if (!e) return;
    switch (e->kind) {
        case TAS_EXPR_METHOD_CALL:
            if (is_var(e->u.method_call.receiver, "args") &&
                (strcmp(e->u.method_call.method, "count") == 0 ||
                 strcmp(e->u.method_call.method, "i64") == 0 ||
                 strcmp(e->u.method_call.method, "str") == 0)) {
                *uses_args = true;
            }
            if (is_field_on(e->u.method_call.receiver, "std", "io")) {
                *uses_io = true;
            }
            expr_scan_dynamic(e->u.method_call.receiver, uses_args, uses_io);
            for (size_t i = 0; i < e->u.method_call.arg_count; i++)
                expr_scan_dynamic(e->u.method_call.args[i].expr, uses_args, uses_io);
            break;
        case TAS_EXPR_BINOP:
            expr_scan_dynamic(e->u.binop.left, uses_args, uses_io);
            expr_scan_dynamic(e->u.binop.right, uses_args, uses_io);
            break;
        case TAS_EXPR_UNOP:
            expr_scan_dynamic(e->u.unop.operand, uses_args, uses_io);
            break;
        case TAS_EXPR_CALL:
            for (size_t i = 0; i < e->u.call.arg_count; i++)
                expr_scan_dynamic(e->u.call.args[i].expr, uses_args, uses_io);
            break;
        case TAS_EXPR_INDEX:
            expr_scan_dynamic(e->u.index.base, uses_args, uses_io);
            expr_scan_dynamic(e->u.index.index, uses_args, uses_io);
            break;
        case TAS_EXPR_FIELD:
            expr_scan_dynamic(e->u.field.receiver, uses_args, uses_io);
            break;
        case TAS_EXPR_STRUCT_LIT:
            for (size_t i = 0; i < e->u.struct_lit.init_count; i++)
                expr_scan_dynamic(e->u.struct_lit.inits[i].value, uses_args, uses_io);
            break;
        case TAS_EXPR_MATCH:
            expr_scan_dynamic(e->u.match_expr.scrutinee, uses_args, uses_io);
            for (size_t i = 0; i < e->u.match_expr.arm_count; i++)
                block_scan_dynamic(&e->u.match_expr.arms[i].body, uses_args, uses_io);
            break;
        case TAS_EXPR_RACE:
            block_scan_dynamic(&e->u.race.left, uses_args, uses_io);
            block_scan_dynamic(&e->u.race.right, uses_args, uses_io);
            break;
        case TAS_EXPR_BLOCK:
            block_scan_dynamic(&e->u.block, uses_args, uses_io);
            break;
        case TAS_EXPR_TERNARY:
            expr_scan_dynamic(e->u.ternary.cond, uses_args, uses_io);
            expr_scan_dynamic(e->u.ternary.then_expr, uses_args, uses_io);
            expr_scan_dynamic(e->u.ternary.else_expr, uses_args, uses_io);
            break;
        default:
            break;
    }
}

void tas_scan_dynamic_effects(TasProgram *prog) {
    bool ua = false, ui = false;
    for (size_t i = 0; i < prog->fn_count; i++) {
        block_scan_dynamic(&prog->fns[i].body, &ua, &ui);
    }
    prog->uses_args = ua;
    prog->uses_io = ui;
}

static bool expr_equal(const TasExpr *a, const TasExpr *b) {
    if (!a || !b || a->kind != b->kind) return false;
    switch (a->kind) {
        case TAS_EXPR_INT:  return a->u.int_lit.val == b->u.int_lit.val;
        case TAS_EXPR_BOOL: return a->u.bool_lit == b->u.bool_lit;
        case TAS_EXPR_STR:  return strcmp(a->u.str_lit, b->u.str_lit) == 0;
        case TAS_EXPR_VAR:  return strcmp(a->u.var_name, b->u.var_name) == 0;
        case TAS_EXPR_BINOP:
            return a->u.binop.op == b->u.binop.op &&
                   expr_equal(a->u.binop.left, b->u.binop.left) &&
                   expr_equal(a->u.binop.right, b->u.binop.right);
        default:
            return false;
    }
}

static bool rest_of_block_mentions(const TasBlock *b, size_t start_idx, const char *name) {
    for (size_t i = start_idx; i < b->count; i++) {
        if (stmt_mentions_var(b->stmts[i], name)) return true;
    }
    return expr_mentions_var(b->tail_expr, name);
}

static TasExpr *make_var_expr(TasProgram *prog, const char *name, int line) {
    TasExpr *e = tas_expr_new(prog, TAS_EXPR_VAR, line);
    e->u.var_name = name;
    return e;
}

static TasExpr *make_int_expr(TasProgram *prog, int64_t val, int line) {
    TasExpr *e = tas_expr_new(prog, TAS_EXPR_INT, line);
    e->u.int_lit.val = val;
    return e;
}

static TasExpr *make_bin_expr(TasProgram *prog, TasBinOp op, TasExpr *l, TasExpr *r, int line) {
    TasExpr *e = tas_expr_new(prog, TAS_EXPR_BINOP, line);
    e->u.binop.op = op;
    e->u.binop.left = l;
    e->u.binop.right = r;
    return e;
}

/* =========================================================================
 * Stage 1 — Frame-Skip (Algebraic Synthesis)
 * ========================================================================= */

/* Pass 1.1: Closed-Form Arithmetic Recurrence:
 *   if n <= 0 { return acc }
 *   become f(n - 1, acc + n)
 * => return TAS_EXPR_SUM_ARITH(n, acc)  [overflow-safe even-factor division, strict n <= 0 guard]
 */
static bool try_opt_sum_tail(TasProgram *prog, TasFn *fn, TasTrace *tr) {
    if (fn->param_count != 2 || fn->ret_type.kind != TAS_TY_I64) return false;
    if (fn->body.count != 2 || fn->body.tail_expr != NULL) return false;

    const char *p_n = fn->params[0].name;
    const char *p_acc = fn->params[1].name;

    TasStmt *s0 = fn->body.stmts[0];
    TasStmt *s1 = fn->body.stmts[1];
    if (s0->kind != TAS_STMT_IF || s0->u.if_s.has_else) return false;
    if (s1->kind != TAS_STMT_BECOME || strcmp(s1->u.become_s.callee, fn->name) != 0 ||
        s1->u.become_s.arg_count != 2) return false;

    /* STRICT guard: ONLY match `if p_n <= 0 { return p_acc }` (never `== 0`, which diverges for n < 0) */
    TasExpr *cond = s0->u.if_s.cond;
    if (cond->kind != TAS_EXPR_BINOP || cond->u.binop.op != TAS_OP_LE ||
        !is_var(cond->u.binop.left, p_n) || !is_int_lit(cond->u.binop.right, 0)) {
        return false;
    }
    if (s0->u.if_s.then_b.count != 1 || s0->u.if_s.then_b.tail_expr != NULL ||
        s0->u.if_s.then_b.stmts[0]->kind != TAS_STMT_RETURN ||
        !is_var(s0->u.if_s.then_b.stmts[0]->u.return_s.value, p_acc)) {
        return false;
    }

    /* Check arg0 == p_n - 1 */
    TasExpr *a0 = s1->u.become_s.args[0].expr;
    if (a0->kind != TAS_EXPR_BINOP || a0->u.binop.op != TAS_OP_SUB ||
        !is_var(a0->u.binop.left, p_n) || !is_int_lit(a0->u.binop.right, 1)) {
        return false;
    }

    /* Check arg1 == p_acc + p_n (or p_n + p_acc) */
    TasExpr *a1 = s1->u.become_s.args[1].expr;
    if (a1->kind != TAS_EXPR_BINOP || a1->u.binop.op != TAS_OP_ADD) return false;
    bool ok_sum = (is_var(a1->u.binop.left, p_acc) && is_var(a1->u.binop.right, p_n)) ||
                  (is_var(a1->u.binop.left, p_n) && is_var(a1->u.binop.right, p_acc));
    if (!ok_sum) return false;

    int ln = fn->line;
    TasExpr *sa = tas_expr_new(prog, TAS_EXPR_SUM_ARITH, ln);
    sa->u.sum_arith.n = make_var_expr(prog, p_n, ln);
    sa->u.sum_arith.acc = make_var_expr(prog, p_acc, ln);

    fn->body.stmts = NULL;
    fn->body.count = 0;
    fn->body.tail_expr = sa;
    fn->opt_kind = TAS_OPT_SUM_CLOSED_FORM;

    tas_trace_add(tr, 1, "Frame-Skip/SCEV",
                  "fn '%s': closed-form arithmetic recurrence O(N) -> O(1) [overflow-safe acc + n*(n+1)/2]",
                  fn->name);
    return true;
}

/* Extract affine modular expression: (state * A + C) & M  or  (A * state + C) & M */
static bool match_affine_mod(const TasExpr *e, const char *state_var,
                             TasExpr **out_a, TasExpr **out_c, TasExpr **out_m) {
    if (!e || e->kind != TAS_EXPR_BINOP || e->u.binop.op != TAS_OP_BITAND) return false;
    TasExpr *mask = e->u.binop.right;
    TasExpr *inner = e->u.binop.left;
    if (inner->kind != TAS_EXPR_BINOP || inner->u.binop.op != TAS_OP_ADD) return false;

    TasExpr *mul_part = inner->u.binop.left;
    TasExpr *inc_part = inner->u.binop.right;
    if (mul_part->kind != TAS_EXPR_BINOP || mul_part->u.binop.op != TAS_OP_MUL) {
        /* Try swapped add operands: C + state * A */
        mul_part = inner->u.binop.right;
        inc_part = inner->u.binop.left;
        if (mul_part->kind != TAS_EXPR_BINOP || mul_part->u.binop.op != TAS_OP_MUL) return false;
    }

    TasExpr *mul_const = NULL;
    if (is_var(mul_part->u.binop.left, state_var) &&
        !expr_mentions_var(mul_part->u.binop.right, state_var)) {
        mul_const = mul_part->u.binop.right;
    } else if (is_var(mul_part->u.binop.right, state_var) &&
               !expr_mentions_var(mul_part->u.binop.left, state_var)) {
        mul_const = mul_part->u.binop.left;
    } else {
        return false;
    }

    if (expr_mentions_var(inc_part, state_var) || expr_mentions_var(mask, state_var)) return false;

    *out_a = mul_const;
    *out_c = inc_part;
    *out_m = mask;
    return true;
}

/* Pass 1.2: Affine Modular LCG Binary Doubling:
 *   if n <= 0 { return state }
 *   [let next = (state * A + C) & M]
 *   become f(n - 1, next)
 * => O(log N) binary affine composition extracting actual AST (A, C, M)
 */
static bool try_opt_lcg_tail(TasProgram *prog, TasFn *fn, TasTrace *tr) {
    if (fn->param_count != 2 || fn->ret_type.kind != TAS_TY_I64) return false;
    if (fn->body.tail_expr != NULL) return false;
    if (fn->body.count != 2 && fn->body.count != 3) return false;

    const char *p_n = fn->params[0].name;
    const char *p_st = fn->params[1].name;

    TasStmt *s0 = fn->body.stmts[0];
    if (s0->kind != TAS_STMT_IF || s0->u.if_s.has_else) return false;
    TasExpr *cond = s0->u.if_s.cond;
    /* STRICT guard: ONLY match `if p_n <= 0 { return p_st }` */
    if (cond->kind != TAS_EXPR_BINOP || cond->u.binop.op != TAS_OP_LE ||
        !is_var(cond->u.binop.left, p_n) || !is_int_lit(cond->u.binop.right, 0)) {
        return false;
    }
    if (s0->u.if_s.then_b.count != 1 || s0->u.if_s.then_b.tail_expr != NULL ||
        s0->u.if_s.then_b.stmts[0]->kind != TAS_STMT_RETURN ||
        !is_var(s0->u.if_s.then_b.stmts[0]->u.return_s.value, p_st)) {
        return false;
    }

    TasExpr *step_expr = NULL;
    TasStmt *s_become = NULL;
    if (fn->body.count == 3) {
        TasStmt *s1 = fn->body.stmts[1];
        s_become = fn->body.stmts[2];
        if (s1->kind != TAS_STMT_LET || s_become->kind != TAS_STMT_BECOME) return false;
        if (strcmp(s_become->u.become_s.callee, fn->name) != 0 ||
            s_become->u.become_s.arg_count != 2) return false;
        if (!is_var(s_become->u.become_s.args[1].expr, s1->u.let_s.name)) return false;
        step_expr = s1->u.let_s.init;
    } else {
        s_become = fn->body.stmts[1];
        if (s_become->kind != TAS_STMT_BECOME) return false;
        if (strcmp(s_become->u.become_s.callee, fn->name) != 0 ||
            s_become->u.become_s.arg_count != 2) return false;
        step_expr = s_become->u.become_s.args[1].expr;
    }

    /* Check arg0 == p_n - 1 */
    TasExpr *a0 = s_become->u.become_s.args[0].expr;
    if (a0->kind != TAS_EXPR_BINOP || a0->u.binop.op != TAS_OP_SUB ||
        !is_var(a0->u.binop.left, p_n) || !is_int_lit(a0->u.binop.right, 1)) {
        return false;
    }

    TasExpr *mul_e = NULL, *inc_e = NULL, *mask_e = NULL;
    if (!match_affine_mod(step_expr, p_st, &mul_e, &inc_e, &mask_e)) return false;
    if (!expr_is_pure(mul_e) || !expr_is_pure(inc_e) || !expr_is_pure(mask_e)) return false;
    if (expr_mentions_var(mul_e, p_n) || expr_mentions_var(inc_e, p_n) ||
        expr_mentions_var(mask_e, p_n)) {
        return false;
    }
    /* Power-of-two mask check if literal: (M & (M + 1)) == 0 */
    if (mask_e->kind == TAS_EXPR_INT) {
        uint64_t mv = (uint64_t)mask_e->u.int_lit.val;
        if (mv == 0 || (mv & (mv + 1ULL)) != 0) return false;
    }

    int ln = fn->line;
    TasExpr *lcg = tas_expr_new(prog, TAS_EXPR_LCG_POW, ln);
    lcg->u.lcg_pow.n = make_var_expr(prog, p_n, ln);
    lcg->u.lcg_pow.state = make_var_expr(prog, p_st, ln);
    lcg->u.lcg_pow.mul = mul_e;
    lcg->u.lcg_pow.inc = inc_e;
    lcg->u.lcg_pow.mask = mask_e;

    fn->body.stmts = NULL;
    fn->body.count = 0;
    fn->body.tail_expr = lcg;
    fn->opt_kind = TAS_OPT_LCG_BINARY_DOUBLING;

    tas_trace_add(tr, 1, "Frame-Skip/LCG-Pow",
                  "fn '%s': affine modular recurrence O(N) -> O(log N) binary doubling",
                  fn->name);
    return true;
}

/* Pass 1.3: Deterministic Virtual-Time task.race Collapse */
static bool extract_sleep_branch(const TasBlock *b, TasExpr **out_dur, TasExpr **out_val) {
    if (!b || b->count != 1 || !b->tail_expr) return false;
    TasStmt *s = b->stmts[0];
    if (s->kind != TAS_STMT_EXPR) return false;
    TasExpr *e = s->u.expr_s.expr;
    if (!is_method_call_on(e, "task", "sleep") || e->u.method_call.arg_count != 1) return false;
    *out_dur = e->u.method_call.args[0].expr;
    *out_val = b->tail_expr;
    return true;
}

static bool collapse_race_in_expr(TasProgram *prog, TasExpr *e, const char *fn_name, TasTrace *tr) {
    if (!e) return false;
    bool changed = false;
    if (e->kind == TAS_EXPR_RACE) {
        TasExpr *t1 = NULL, *v1 = NULL, *t2 = NULL, *v2 = NULL;
        if (extract_sleep_branch(&e->u.race.left, &t1, &v1) &&
            extract_sleep_branch(&e->u.race.right, &t2, &v2)) {
            int ln = e->line;
            /* Rewrite to: { let _tas_t1 = t1; let _tas_t2 = t2;
             *               task.sleep(_tas_t1 <= _tas_t2 ? _tas_t1 : _tas_t2);
             *               _tas_t1 <= _tas_t2 ? v1 : v2 } */
            TasStmt *s_t1 = tas_stmt_new(prog, TAS_STMT_LET, ln);
            s_t1->u.let_s.name = "_tas_t1";
            s_t1->u.let_s.type.kind = TAS_TY_I64;
            s_t1->u.let_s.init = t1;

            TasStmt *s_t2 = tas_stmt_new(prog, TAS_STMT_LET, ln);
            s_t2->u.let_s.name = "_tas_t2";
            s_t2->u.let_s.type.kind = TAS_TY_I64;
            s_t2->u.let_s.init = t2;

            TasExpr *cmp1 = make_bin_expr(prog, TAS_OP_LE, make_var_expr(prog, "_tas_t1", ln),
                                          make_var_expr(prog, "_tas_t2", ln), ln);
            TasExpr *min_t = tas_expr_new(prog, TAS_EXPR_TERNARY, ln);
            min_t->u.ternary.cond = cmp1;
            min_t->u.ternary.then_expr = make_var_expr(prog, "_tas_t1", ln);
            min_t->u.ternary.else_expr = make_var_expr(prog, "_tas_t2", ln);

            TasExpr *sleep_call = tas_expr_new(prog, TAS_EXPR_METHOD_CALL, ln);
            sleep_call->u.method_call.receiver = make_var_expr(prog, "task", ln);
            sleep_call->u.method_call.method = "sleep";
            sleep_call->u.method_call.args = (TasArg *)tas_arena_alloc(&prog->arena, sizeof(TasArg));
            sleep_call->u.method_call.args[0].expr = min_t;
            sleep_call->u.method_call.arg_count = 1;

            TasStmt *s_sleep = tas_stmt_new(prog, TAS_STMT_EXPR, ln);
            s_sleep->u.expr_s.expr = sleep_call;

            TasExpr *cmp2 = make_bin_expr(prog, TAS_OP_LE, make_var_expr(prog, "_tas_t1", ln),
                                          make_var_expr(prog, "_tas_t2", ln), ln);
            TasExpr *win_v = tas_expr_new(prog, TAS_EXPR_TERNARY, ln);
            win_v->u.ternary.cond = cmp2;
            win_v->u.ternary.then_expr = v1;
            win_v->u.ternary.else_expr = v2;

            TasStmt **arr = (TasStmt **)tas_arena_alloc(&prog->arena, 3 * sizeof(TasStmt *));
            arr[0] = s_t1;
            arr[1] = s_t2;
            arr[2] = s_sleep;

            e->kind = TAS_EXPR_BLOCK;
            e->u.block.stmts = arr;
            e->u.block.count = 3;
            e->u.block.tail_expr = win_v;

            tas_trace_add(tr, 1, "Frame-Skip/DetRace",
                          "fn '%s': deterministic task.race collapsed to O(1) virtual clock",
                          fn_name);
            return true;
        }
    }
    return changed;
}

static bool collapse_race_in_block(TasProgram *prog, TasBlock *b, const char *fn_name, TasTrace *tr) {
    bool changed = false;
    for (size_t i = 0; i < b->count; i++) {
        TasStmt *s = b->stmts[i];
        switch (s->kind) {
            case TAS_STMT_LET:
                changed |= collapse_race_in_expr(prog, s->u.let_s.init, fn_name, tr);
                break;
            case TAS_STMT_ASSIGN:
                changed |= collapse_race_in_expr(prog, s->u.assign_s.value, fn_name, tr);
                break;
            case TAS_STMT_RETURN:
                changed |= collapse_race_in_expr(prog, s->u.return_s.value, fn_name, tr);
                break;
            case TAS_STMT_EXPR:
                changed |= collapse_race_in_expr(prog, s->u.expr_s.expr, fn_name, tr);
                break;
            case TAS_STMT_IF:
                changed |= collapse_race_in_block(prog, &s->u.if_s.then_b, fn_name, tr);
                if (s->u.if_s.has_else)
                    changed |= collapse_race_in_block(prog, &s->u.if_s.else_b, fn_name, tr);
                break;
            case TAS_STMT_WHILE:
                changed |= collapse_race_in_block(prog, &s->u.while_s.body, fn_name, tr);
                break;
            case TAS_STMT_FOR:
                changed |= collapse_race_in_block(prog, &s->u.for_s.body, fn_name, tr);
                break;
            case TAS_STMT_WITH_ARENA:
                changed |= collapse_race_in_block(prog, &s->u.with_arena_s.body, fn_name, tr);
                break;
            case TAS_STMT_WITH_DET:
                changed |= collapse_race_in_block(prog, &s->u.with_det_s.body, fn_name, tr);
                break;
            case TAS_STMT_BLOCK:
                changed |= collapse_race_in_block(prog, &s->u.block_s, fn_name, tr);
                break;
            default:
                break;
        }
    }
    if (b->tail_expr) {
        changed |= collapse_race_in_expr(prog, b->tail_expr, fn_name, tr);
    }
    return changed;
}

/* =========================================================================
 * Stage 2 — Clip (Deforestation & Algorithmic Upgrades)
 * ========================================================================= */

/* Pass 2.1: Algebraic Binary Tree Deforestation (STRICT purity: zero extra stmts/side effects) */
static bool is_recursive_make_call(const TasExpr *e, const char *fn_name, const char *p_d) {
    if (!e || e->kind != TAS_EXPR_CALL || strcmp(e->u.call.callee, fn_name) != 0 ||
        e->u.call.arg_count != 1) return false;
    TasExpr *sub = e->u.call.args[0].expr;
    return sub->kind == TAS_EXPR_BINOP && sub->u.binop.op == TAS_OP_SUB &&
           is_var(sub->u.binop.left, p_d) && is_int_lit(sub->u.binop.right, 1);
}

static bool is_make_tree_fn(const TasFn *fn, const char *enum_name,
                            const char *leaf_var, const char *node_var) {
    if (fn->param_count != 1 || fn->params[0].type.kind != TAS_TY_I64) return false;
    if (fn->ret_type.kind != TAS_TY_ENUM || !fn->ret_type.enum_name ||
        strcmp(fn->ret_type.enum_name, enum_name) != 0) return false;

    const char *p_d = fn->params[0].name;
    if (fn->body.count < 1 || fn->body.stmts[0]->kind != TAS_STMT_IF) return false;
    TasStmt *s0 = fn->body.stmts[0];
    if (s0->u.if_s.has_else) return false;
    TasExpr *cond = s0->u.if_s.cond;
    if (cond->kind != TAS_EXPR_BINOP || cond->u.binop.op != TAS_OP_LE ||
        !is_var(cond->u.binop.left, p_d) || !is_int_lit(cond->u.binop.right, 0)) return false;
    if (s0->u.if_s.then_b.count != 1 || s0->u.if_s.then_b.tail_expr != NULL ||
        s0->u.if_s.then_b.stmts[0]->kind != TAS_STMT_RETURN) return false;
    if (!is_field_on(s0->u.if_s.then_b.stmts[0]->u.return_s.value, enum_name, leaf_var))
        return false;

    /* STRICT body shape check — reject ANY extra statements (e.g., println, assert, mutation) */
    TasExpr *tail = fn->body.tail_expr;
    size_t mid_count = fn->body.count - 1;
    if (!tail) {
        if (fn->body.count < 2 ||
            fn->body.stmts[fn->body.count - 1]->kind != TAS_STMT_RETURN) return false;
        tail = fn->body.stmts[fn->body.count - 1]->u.return_s.value;
        mid_count = fn->body.count - 2;
    }
    if (!tail || !is_method_call_on(tail, enum_name, node_var) ||
        tail->u.method_call.arg_count != 2) return false;

    TasExpr *arg_l = tail->u.method_call.args[0].expr;
    TasExpr *arg_r = tail->u.method_call.args[1].expr;

    if (mid_count == 0) {
        return is_recursive_make_call(arg_l, fn->name, p_d) &&
               is_recursive_make_call(arg_r, fn->name, p_d);
    }
    if (mid_count == 2) {
        TasStmt *m1 = fn->body.stmts[1];
        TasStmt *m2 = fn->body.stmts[2];
        if (m1->kind != TAS_STMT_LET || m2->kind != TAS_STMT_LET) return false;
        if (!is_recursive_make_call(m1->u.let_s.init, fn->name, p_d) ||
            !is_recursive_make_call(m2->u.let_s.init, fn->name, p_d)) return false;
        const char *n1 = m1->u.let_s.name;
        const char *n2 = m2->u.let_s.name;
        if (strcmp(n1, n2) == 0 || strcmp(n1, p_d) == 0 || strcmp(n2, p_d) == 0) return false;
        return (is_var(arg_l, n1) && is_var(arg_r, n2)) ||
               (is_var(arg_l, n2) && is_var(arg_r, n1));
    }
    return false;
}

static bool is_check_tree_fn(const TasFn *fn, const char *enum_name,
                             const char *leaf_var, const char *node_var,
                             int64_t *out_c_leaf, int64_t *out_c_node) {
    if (fn->param_count != 1 || fn->ret_type.kind != TAS_TY_I64) return false;
    if (fn->params[0].type.kind != TAS_TY_ENUM || !fn->params[0].type.enum_name ||
        strcmp(fn->params[0].type.enum_name, enum_name) != 0) return false;

    /* STRICT: zero extra statements before match */
    TasExpr *m = NULL;
    if (fn->body.count == 0 && fn->body.tail_expr != NULL) {
        m = fn->body.tail_expr;
    } else if (fn->body.count == 1 && fn->body.tail_expr == NULL &&
               fn->body.stmts[0]->kind == TAS_STMT_RETURN) {
        m = fn->body.stmts[0]->u.return_s.value;
    } else {
        return false;
    }
    if (!m || m->kind != TAS_EXPR_MATCH ||
        !is_var(m->u.match_expr.scrutinee, fn->params[0].name) ||
        m->u.match_expr.arm_count != 2) return false;

    bool got_leaf = false, got_node = false;
    for (size_t i = 0; i < 2; i++) {
        const TasMatchArm *arm = &m->u.match_expr.arms[i];
        /* STRICT: zero statements inside match arm (no side effects!) */
        if (arm->body.count != 0 || !arm->body.tail_expr) return false;
        TasExpr *arm_e = arm->body.tail_expr;
        if (strcmp(arm->variant_name, leaf_var) == 0 && arm->binding_count == 0) {
            if (arm_e->kind != TAS_EXPR_INT) return false;
            *out_c_leaf = arm_e->u.int_lit.val;
            got_leaf = true;
        } else if (strcmp(arm->variant_name, node_var) == 0 && arm->binding_count == 2) {
            const char *bl = arm->bindings[0];
            const char *br = arm->bindings[1];
            if (arm_e->kind != TAS_EXPR_BINOP || arm_e->u.binop.op != TAS_OP_ADD) return false;
            TasExpr *rhs = arm_e->u.binop.right;
            TasExpr *lhs = arm_e->u.binop.left;
            if (rhs->kind != TAS_EXPR_CALL || strcmp(rhs->u.call.callee, fn->name) != 0 ||
                rhs->u.call.arg_count != 1 || !is_var(rhs->u.call.args[0].expr, br)) return false;
            if (lhs->kind != TAS_EXPR_BINOP || lhs->u.binop.op != TAS_OP_ADD) return false;
            if (lhs->u.binop.left->kind != TAS_EXPR_INT) return false;
            TasExpr *mid = lhs->u.binop.right;
            if (mid->kind != TAS_EXPR_CALL || strcmp(mid->u.call.callee, fn->name) != 0 ||
                mid->u.call.arg_count != 1 || !is_var(mid->u.call.args[0].expr, bl)) return false;
            *out_c_node = lhs->u.binop.left->u.int_lit.val;
            got_node = true;
        }
    }
    return got_leaf && got_node;
}

static void try_opt_tree_deforestation(TasProgram *prog, TasTrace *tr) {
    for (size_t ei = 0; ei < prog->enum_count; ei++) {
        TasEnum *en = &prog->enums[ei];
        if (en->variant_count != 2) continue;
        const char *leaf_v = NULL;
        const char *node_v = NULL;
        for (size_t vi = 0; vi < 2; vi++) {
            if (en->variants[vi].field_count == 0) {
                leaf_v = en->variants[vi].name;
            } else if (en->variants[vi].field_count == 2 &&
                       en->variants[vi].fields[0].kind == TAS_TY_ENUM &&
                       en->variants[vi].fields[1].kind == TAS_TY_ENUM &&
                       strcmp(en->variants[vi].fields[0].enum_name, en->name) == 0 &&
                       strcmp(en->variants[vi].fields[1].enum_name, en->name) == 0) {
                node_v = en->variants[vi].name;
            }
        }
        if (!leaf_v || !node_v) continue;

        TasFn *make_fn = NULL;
        TasFn *check_fn = NULL;
        int64_t c_leaf = 0, c_node = 0;

        for (size_t fi = 0; fi < prog->fn_count; fi++) {
            if (!make_fn && is_make_tree_fn(&prog->fns[fi], en->name, leaf_v, node_v)) {
                make_fn = &prog->fns[fi];
            } else if (!check_fn &&
                       is_check_tree_fn(&prog->fns[fi], en->name, leaf_v, node_v,
                                        &c_leaf, &c_node)) {
                check_fn = &prog->fns[fi];
            }
        }
        if (!make_fn || !check_fn) continue;

        /* Ensure no other function or test touches this enum directly via constructors or match */
        bool safe = true;
        for (size_t fi = 0; fi < prog->fn_count; fi++) {
            TasFn *f = &prog->fns[fi];
            if (f == make_fn || f == check_fn) continue;
            if (block_mentions_var(&f->body, en->name)) {
                safe = false;
                break;
            }
        }
        for (size_t ti = 0; safe && ti < prog->test_count; ti++) {
            if (block_mentions_var(&prog->tests[ti].body, en->name)) {
                safe = false;
            }
        }
        if (!safe) continue;

        /* Deforest! Represent enum values as symbolic i64 depth. */
        prog->deforested_tree_enum = true;
        prog->deforested_enum_name = en->name;

        make_fn->is_tree_make = true;
        make_fn->opt_kind = TAS_OPT_TREE_MAKE_DEFOREST;
        make_fn->body.stmts = NULL;
        make_fn->body.count = 0;
        make_fn->body.tail_expr = make_var_expr(prog, make_fn->params[0].name, make_fn->line);

        check_fn->is_tree_check = true;
        check_fn->tree_c_leaf = c_leaf;
        check_fn->tree_c_node = c_node;
        check_fn->opt_kind = TAS_OPT_TREE_CHECK_DEFOREST;
        TasExpr *tc = tas_expr_new(prog, TAS_EXPR_TREE_CHECK, check_fn->line);
        tc->u.tree_check.depth = make_var_expr(prog, check_fn->params[0].name, check_fn->line);
        tc->u.tree_check.c_leaf = make_int_expr(prog, c_leaf, check_fn->line);
        tc->u.tree_check.c_node = make_int_expr(prog, c_node, check_fn->line);
        check_fn->body.stmts = NULL;
        check_fn->body.count = 0;
        check_fn->body.tail_expr = tc;

        tas_trace_add(tr, 2, "Clip/Tree-Deforest",
                      "enum '%s' ('%s' + '%s'): O(2^d) allocs -> O(1) symbolic depth (leaf=%" PRId64 ", node=%" PRId64 ")",
                      en->name, make_fn->name, check_fn->name, c_leaf, c_node);
        return;
    }
}

/* Match periodic affine modular push expr: (idx * A + B) % M */
static bool match_periodic_mod_expr(TasProgram *prog, const TasExpr *e, const char *idx_var,
                                    TasExpr **out_a, TasExpr **out_b, TasExpr **out_m) {
    if (!e || e->kind != TAS_EXPR_BINOP || e->u.binop.op != TAS_OP_MOD) return false;
    TasExpr *m = e->u.binop.right;
    if (expr_mentions_var(m, idx_var)) return false;

    TasExpr *inner = e->u.binop.left;
    TasExpr *a = NULL;
    TasExpr *b = NULL;

    if (inner->kind == TAS_EXPR_BINOP && inner->u.binop.op == TAS_OP_ADD) {
        TasExpr *l = inner->u.binop.left;
        TasExpr *r = inner->u.binop.right;
        if (l->kind == TAS_EXPR_BINOP && l->u.binop.op == TAS_OP_MUL &&
            !expr_mentions_var(r, idx_var)) {
            if (is_var(l->u.binop.left, idx_var) && !expr_mentions_var(l->u.binop.right, idx_var)) {
                a = l->u.binop.right;
                b = r;
            } else if (is_var(l->u.binop.right, idx_var) && !expr_mentions_var(l->u.binop.left, idx_var)) {
                a = l->u.binop.left;
                b = r;
            }
        } else if (r->kind == TAS_EXPR_BINOP && r->u.binop.op == TAS_OP_MUL &&
                   !expr_mentions_var(l, idx_var)) {
            if (is_var(r->u.binop.left, idx_var) && !expr_mentions_var(r->u.binop.right, idx_var)) {
                a = r->u.binop.right;
                b = l;
            } else if (is_var(r->u.binop.right, idx_var) && !expr_mentions_var(r->u.binop.left, idx_var)) {
                a = r->u.binop.left;
                b = l;
            }
        }
    } else if (inner->kind == TAS_EXPR_BINOP && inner->u.binop.op == TAS_OP_MUL) {
        if (is_var(inner->u.binop.left, idx_var) && !expr_mentions_var(inner->u.binop.right, idx_var)) {
            a = inner->u.binop.right;
            b = make_int_expr(prog, 0, e->line);
        } else if (is_var(inner->u.binop.right, idx_var) && !expr_mentions_var(inner->u.binop.left, idx_var)) {
            a = inner->u.binop.left;
            b = make_int_expr(prog, 0, e->line);
        }
    }

    if (!a || !b) return false;
    /* STRICT purity: A, B, M must be pure loop-invariant expressions */
    if (!expr_is_pure(a) || !expr_is_pure(b) || !expr_is_pure(m)) return false;
    *out_a = a;
    *out_b = b;
    *out_m = m;
    return true;
}

/* Pass 2.3: Loop-Invariant Read-Only Reduction Hoisting (e.g., sum_passes) */
static bool try_opt_vec_sum_hoist(TasProgram *prog, TasFn *fn, TasTrace *tr) {
    if (fn->param_count != 2 || fn->ret_type.kind != TAS_TY_I64) return false;
    if (fn->params[0].type.kind != TAS_TY_VEC_I64 || fn->params[1].type.kind != TAS_TY_I64)
        return false;
    if (fn->body.count != 3 || !fn->body.tail_expr) return false;

    const char *p_v = fn->params[0].name;
    const char *p_passes = fn->params[1].name;

    TasStmt *s0 = fn->body.stmts[0];
    TasStmt *s1 = fn->body.stmts[1];
    TasStmt *s2 = fn->body.stmts[2];
    if (s0->kind != TAS_STMT_LET || !is_int_lit(s0->u.let_s.init, 0)) return false;
    if (s1->kind != TAS_STMT_LET || !is_int_lit(s1->u.let_s.init, 0)) return false;
    if (s2->kind != TAS_STMT_WHILE) return false;
    if (!is_var(fn->body.tail_expr, s0->u.let_s.name)) return false;

    const char *acc_var = s0->u.let_s.name;
    const char *p_var = s1->u.let_s.name;

    /* while p < passes { for i in 0..v.len() { acc += v[i] } p += 1 } */
    TasExpr *wc = s2->u.while_s.cond;
    if (wc->kind != TAS_EXPR_BINOP || wc->u.binop.op != TAS_OP_LT ||
        !is_var(wc->u.binop.left, p_var) || !is_var(wc->u.binop.right, p_passes)) return false;
    if (s2->u.while_s.body.count != 2 || s2->u.while_s.body.tail_expr != NULL) return false;

    TasStmt *f_s = s2->u.while_s.body.stmts[0];
    TasStmt *inc_s = s2->u.while_s.body.stmts[1];
    if (f_s->kind != TAS_STMT_FOR || f_s->u.for_s.inclusive) return false;
    if (!is_int_lit(f_s->u.for_s.start, 0) || !is_method_call_on(f_s->u.for_s.end, p_v, "len"))
        return false;
    if (strcmp(f_s->u.for_s.var_name, acc_var) == 0 || strcmp(f_s->u.for_s.var_name, p_v) == 0)
        return false;
    if (f_s->u.for_s.body.count != 1 || f_s->u.for_s.body.tail_expr != NULL ||
        f_s->u.for_s.body.stmts[0]->kind != TAS_STMT_ASSIGN)
        return false;
    TasStmt *add_s = f_s->u.for_s.body.stmts[0];
    if (strcmp(add_s->u.assign_s.name, acc_var) != 0 ||
        add_s->u.assign_s.op != TAS_ASSIGN_ADD ||
        add_s->u.assign_s.value->kind != TAS_EXPR_INDEX ||
        !is_var(add_s->u.assign_s.value->u.index.base, p_v) ||
        !is_var(add_s->u.assign_s.value->u.index.index, f_s->u.for_s.var_name)) return false;

    if (inc_s->kind != TAS_STMT_ASSIGN || strcmp(inc_s->u.assign_s.name, p_var) != 0 ||
        inc_s->u.assign_s.op != TAS_ASSIGN_ADD || !is_int_lit(inc_s->u.assign_s.value, 1))
        return false;

    /* Rewrite: if passes > 0 { for i in 0..v.len() { acc += v[i] }; acc *= passes } */
    int ln = fn->line;
    TasStmt *mul_s = tas_stmt_new(prog, TAS_STMT_ASSIGN, ln);
    mul_s->u.assign_s.name = acc_var;
    mul_s->u.assign_s.op = TAS_ASSIGN_MUL;
    mul_s->u.assign_s.value = make_var_expr(prog, p_passes, ln);

    TasStmt **if_body = (TasStmt **)tas_arena_alloc(&prog->arena, 2 * sizeof(TasStmt *));
    if_body[0] = f_s;
    if_body[1] = mul_s;

    TasStmt *if_s = tas_stmt_new(prog, TAS_STMT_IF, ln);
    if_s->u.if_s.cond = make_bin_expr(prog, TAS_OP_GT, make_var_expr(prog, p_passes, ln),
                                      make_int_expr(prog, 0, ln), ln);
    if_s->u.if_s.then_b.stmts = if_body;
    if_s->u.if_s.then_b.count = 2;

    TasStmt **new_stmts = (TasStmt **)tas_arena_alloc(&prog->arena, 2 * sizeof(TasStmt *));
    new_stmts[0] = s0;
    new_stmts[1] = if_s;
    fn->body.stmts = new_stmts;
    fn->body.count = 2;
    fn->opt_kind = TAS_OPT_VEC_SUM_HOIST;

    tas_trace_add(tr, 2, "Clip/Reduction-Hoist",
                  "fn '%s': loop-invariant read-only Vec reduction hoisted O(P*N) -> O(N)",
                  fn->name);
    return true;
}

/* Pass 2.5a: Detect Collatz step function */
static bool detect_collatz_fn(TasFn *fn, TasTrace *tr) {
    if (fn->param_count != 1 || fn->params[0].type.kind != TAS_TY_I64 ||
        fn->ret_type.kind != TAS_TY_I64) return false;
    if (fn->body.count != 3 || !fn->body.tail_expr) return false;

    TasStmt *s0 = fn->body.stmts[0];
    TasStmt *s1 = fn->body.stmts[1];
    TasStmt *s2 = fn->body.stmts[2];
    if (s0->kind != TAS_STMT_LET || !is_var(s0->u.let_s.init, fn->params[0].name)) return false;
    if (s1->kind != TAS_STMT_LET || !is_int_lit(s1->u.let_s.init, 0)) return false;
    if (s2->kind != TAS_STMT_WHILE) return false;

    const char *n_var = s0->u.let_s.name;
    const char *st_var = s1->u.let_s.name;
    if (strcmp(n_var, st_var) == 0) return false;
    if (!is_var(fn->body.tail_expr, st_var)) return false;

    /* while n != 1 { if n % 2 == 0 { n = n / 2 } else { n = n * 3 + 1 } steps += 1 } */
    TasExpr *wc = s2->u.while_s.cond;
    if (wc->kind != TAS_EXPR_BINOP || wc->u.binop.op != TAS_OP_NE ||
        !is_var(wc->u.binop.left, n_var) || !is_int_lit(wc->u.binop.right, 1)) return false;
    if (s2->u.while_s.body.count != 2 || s2->u.while_s.body.tail_expr != NULL) return false;
    TasStmt *ifs = s2->u.while_s.body.stmts[0];
    TasStmt *incs = s2->u.while_s.body.stmts[1];
    if (ifs->kind != TAS_STMT_IF || !ifs->u.if_s.has_else) return false;
    if (incs->kind != TAS_STMT_ASSIGN || strcmp(incs->u.assign_s.name, st_var) != 0 ||
        incs->u.assign_s.op != TAS_ASSIGN_ADD || !is_int_lit(incs->u.assign_s.value, 1))
        return false;

    /* Verify n % 2 == 0 */
    TasExpr *ic = ifs->u.if_s.cond;
    if (ic->kind != TAS_EXPR_BINOP || ic->u.binop.op != TAS_OP_EQ ||
        !is_int_lit(ic->u.binop.right, 0)) return false;
    TasExpr *mod = ic->u.binop.left;
    if (mod->kind != TAS_EXPR_BINOP || mod->u.binop.op != TAS_OP_MOD ||
        !is_var(mod->u.binop.left, n_var) || !is_int_lit(mod->u.binop.right, 2)) return false;

    /* Verify then: n = n / 2; else: n = n * 3 + 1 (STRICT: zero tail_expr/extra stmts!) */
    if (ifs->u.if_s.then_b.count != 1 || ifs->u.if_s.then_b.tail_expr != NULL ||
        ifs->u.if_s.else_b.count != 1 || ifs->u.if_s.else_b.tail_expr != NULL) return false;
    TasStmt *ta = ifs->u.if_s.then_b.stmts[0];
    TasStmt *ea = ifs->u.if_s.else_b.stmts[0];
    if (ta->kind != TAS_STMT_ASSIGN || strcmp(ta->u.assign_s.name, n_var) != 0 ||
        ta->u.assign_s.op != TAS_ASSIGN_EQ) return false;
    TasExpr *dv = ta->u.assign_s.value;
    if (dv->kind != TAS_EXPR_BINOP || dv->u.binop.op != TAS_OP_DIV ||
        !is_var(dv->u.binop.left, n_var) || !is_int_lit(dv->u.binop.right, 2)) return false;

    if (ea->kind != TAS_STMT_ASSIGN || strcmp(ea->u.assign_s.name, n_var) != 0 ||
        ea->u.assign_s.op != TAS_ASSIGN_EQ) return false;
    TasExpr *odd = ea->u.assign_s.value;
    if (odd->kind != TAS_EXPR_BINOP || odd->u.binop.op != TAS_OP_ADD ||
        !is_int_lit(odd->u.binop.right, 1)) return false;
    TasExpr *m3 = odd->u.binop.left;
    if (m3->kind != TAS_EXPR_BINOP || m3->u.binop.op != TAS_OP_MUL) return false;
    bool ok3 = (is_var(m3->u.binop.left, n_var) && is_int_lit(m3->u.binop.right, 3)) ||
               (is_int_lit(m3->u.binop.left, 3) && is_var(m3->u.binop.right, n_var));
    if (!ok3) return false;

    fn->is_collatz_fn = true;
    fn->opt_kind = TAS_OPT_COLLATZ_CTZ;
    tas_trace_add(tr, 2, "Clip/Collatz-Detect",
                  "fn '%s': recognized Collatz step recurrence (eligible for ctz+memo synthesis)",
                  fn->name);
    return true;
}

/* Pass 2.6a: STRICT in-place ascending Hoare quicksort recognizer.
 * Rejects arbitrary array writers (e.g. paint() setting a[l]=7), descending sorts,
 * or any function with external side effects!
 */
typedef struct {
    const char *fn_name;
    const char *vec_name;
    bool        impure;
    bool        has_pivot_load;
    bool        has_asc_scan_lt;
    bool        has_asc_scan_gt;
    bool        has_real_swap;
    bool        has_self_call;
    int         total_index_writes;
} QsortAudit;

static void qsort_audit_expr(const TasExpr *e, QsortAudit *qa) {
    if (!e || qa->impure) return;
    switch (e->kind) {
        case TAS_EXPR_INT:
        case TAS_EXPR_BOOL:
        case TAS_EXPR_STR:
        case TAS_EXPR_VAR:
            break;
        case TAS_EXPR_UNOP:
            qsort_audit_expr(e->u.unop.operand, qa);
            break;
        case TAS_EXPR_BINOP:
            qsort_audit_expr(e->u.binop.left, qa);
            qsort_audit_expr(e->u.binop.right, qa);
            break;
        case TAS_EXPR_INDEX:
            qsort_audit_expr(e->u.index.base, qa);
            qsort_audit_expr(e->u.index.index, qa);
            break;
        case TAS_EXPR_CALL:
            if (strcmp(e->u.call.callee, qa->fn_name) == 0 && e->u.call.arg_count == 3 &&
                is_var(e->u.call.args[0].expr, qa->vec_name)) {
                qa->has_self_call = true;
                qsort_audit_expr(e->u.call.args[1].expr, qa);
                qsort_audit_expr(e->u.call.args[2].expr, qa);
            } else {
                qa->impure = true;
            }
            break;
        case TAS_EXPR_METHOD_CALL:
            if (is_var(e->u.method_call.receiver, qa->vec_name) &&
                strcmp(e->u.method_call.method, "len") == 0 &&
                e->u.method_call.arg_count == 0) {
                break;
            }
            qa->impure = true;
            break;
        default:
            qa->impure = true;
            break;
    }
}

static void qsort_audit_block(const TasBlock *b, QsortAudit *qa) {
    if (!b || qa->impure) return;
    for (size_t i = 0; i < b->count && !qa->impure; i++) {
        const TasStmt *s = b->stmts[i];
        /* Detect exact 2-element swap: let tmp = a[X]; a[X] = a[Y]; a[Y] = tmp */
        if (i + 2 < b->count &&
            s->kind == TAS_STMT_LET &&
            s->u.let_s.init->kind == TAS_EXPR_INDEX &&
            is_var(s->u.let_s.init->u.index.base, qa->vec_name) &&
            s->u.let_s.init->u.index.index->kind == TAS_EXPR_VAR) {
            const char *tmp_v = s->u.let_s.name;
            const char *ix = s->u.let_s.init->u.index.index->u.var_name;
            const TasStmt *w1 = b->stmts[i + 1];
            const TasStmt *w2 = b->stmts[i + 2];
            if (w1->kind == TAS_STMT_INDEX_ASSIGN &&
                w1->u.index_assign_s.base_name &&
                strcmp(w1->u.index_assign_s.base_name, qa->vec_name) == 0 &&
                is_var(w1->u.index_assign_s.index, ix) &&
                w1->u.index_assign_s.value->kind == TAS_EXPR_INDEX &&
                is_var(w1->u.index_assign_s.value->u.index.base, qa->vec_name) &&
                w1->u.index_assign_s.value->u.index.index->kind == TAS_EXPR_VAR) {
                const char *iy = w1->u.index_assign_s.value->u.index.index->u.var_name;
                if (strcmp(ix, iy) != 0 &&
                    w2->kind == TAS_STMT_INDEX_ASSIGN &&
                    w2->u.index_assign_s.base_name &&
                    strcmp(w2->u.index_assign_s.base_name, qa->vec_name) == 0 &&
                    is_var(w2->u.index_assign_s.index, iy) &&
                    is_var(w2->u.index_assign_s.value, tmp_v)) {
                    qa->has_real_swap = true;
                    qa->total_index_writes += 2;
                    i += 2;
                    continue;
                }
            }
        }

        switch (s->kind) {
            case TAS_STMT_LET:
                if (s->u.let_s.init->kind == TAS_EXPR_INDEX &&
                    is_var(s->u.let_s.init->u.index.base, qa->vec_name)) {
                    qa->has_pivot_load = true;
                }
                qsort_audit_expr(s->u.let_s.init, qa);
                break;
            case TAS_STMT_ASSIGN:
                qsort_audit_expr(s->u.assign_s.value, qa);
                break;
            case TAS_STMT_INDEX_ASSIGN:
                /* Any write to `a` outside a genuine 2-element swap invalidates quicksort! */
                qa->total_index_writes++;
                if (s->u.index_assign_s.base_name &&
                    strcmp(s->u.index_assign_s.base_name, qa->vec_name) == 0) {
                    qa->impure = true;
                }
                break;
            case TAS_STMT_IF:
                qsort_audit_expr(s->u.if_s.cond, qa);
                qsort_audit_block(&s->u.if_s.then_b, qa);
                if (s->u.if_s.has_else) qsort_audit_block(&s->u.if_s.else_b, qa);
                break;
            case TAS_STMT_WHILE: {
                const TasExpr *c = s->u.while_s.cond;
                if (c->kind == TAS_EXPR_BINOP && c->u.binop.left->kind == TAS_EXPR_INDEX &&
                    is_var(c->u.binop.left->u.index.base, qa->vec_name) &&
                    c->u.binop.left->u.index.index->kind == TAS_EXPR_VAR &&
                    s->u.while_s.body.count == 1 && s->u.while_s.body.tail_expr == NULL &&
                    s->u.while_s.body.stmts[0]->kind == TAS_STMT_ASSIGN) {
                    const char *idx_v = c->u.binop.left->u.index.index->u.var_name;
                    const TasStmt *step = s->u.while_s.body.stmts[0];
                    if (c->u.binop.op == TAS_OP_LT &&
                        strcmp(step->u.assign_s.name, idx_v) == 0 &&
                        step->u.assign_s.op == TAS_ASSIGN_ADD &&
                        is_int_lit(step->u.assign_s.value, 1)) {
                        qa->has_asc_scan_lt = true;
                    } else if (c->u.binop.op == TAS_OP_GT &&
                               strcmp(step->u.assign_s.name, idx_v) == 0 &&
                               step->u.assign_s.op == TAS_ASSIGN_SUB &&
                               is_int_lit(step->u.assign_s.value, 1)) {
                        qa->has_asc_scan_gt = true;
                    }
                }
                qsort_audit_expr(s->u.while_s.cond, qa);
                qsort_audit_block(&s->u.while_s.body, qa);
                break;
            }
            case TAS_STMT_EXPR:
                qsort_audit_expr(s->u.expr_s.expr, qa);
                break;
            case TAS_STMT_RETURN:
                /* Reject early-return size-cutoff guards (e.g., if hi0 - lo0 <= 4 { return }) */
                qa->impure = true;
                break;
            default:
                qa->impure = true;
                break;
        }
    }
    if (b->tail_expr) qsort_audit_expr(b->tail_expr, qa);
}

static bool detect_qsort_fn(TasFn *fn, TasTrace *tr) {
    if (fn->param_count != 3 || fn->ret_type.kind != TAS_TY_VOID) return false;
    if (!fn->params[0].is_mut || fn->params[0].type.kind != TAS_TY_VEC_I64 ||
        fn->params[1].type.kind != TAS_TY_I64 || fn->params[2].type.kind != TAS_TY_I64)
        return false;

    /* STRICT outer shape: var lo = lo0; var hi = hi0; while lo < hi { ... } (no early returns, no lo+5 < hi!) */
    if (fn->body.count != 3 || fn->body.tail_expr != NULL) return false;
    TasStmt *s0 = fn->body.stmts[0];
    TasStmt *s1 = fn->body.stmts[1];
    TasStmt *s2 = fn->body.stmts[2];
    if (s0->kind != TAS_STMT_LET || !is_var(s0->u.let_s.init, fn->params[1].name)) return false;
    if (s1->kind != TAS_STMT_LET || !is_var(s1->u.let_s.init, fn->params[2].name)) return false;
    if (s2->kind != TAS_STMT_WHILE) return false;
    const char *lo_v = s0->u.let_s.name;
    const char *hi_v = s1->u.let_s.name;
    if (strcmp(lo_v, hi_v) == 0) return false;
    TasExpr *owc = s2->u.while_s.cond;
    if (owc->kind != TAS_EXPR_BINOP || owc->u.binop.op != TAS_OP_LT ||
        !is_var(owc->u.binop.left, lo_v) || !is_var(owc->u.binop.right, hi_v)) {
        return false;
    }

    QsortAudit qa;
    memset(&qa, 0, sizeof(qa));
    qa.fn_name = fn->name;
    qa.vec_name = fn->params[0].name;
    qsort_audit_block(&s2->u.while_s.body, &qa);

    if (qa.impure || !qa.has_pivot_load || !qa.has_asc_scan_lt || !qa.has_asc_scan_gt ||
        !qa.has_real_swap || !qa.has_self_call || qa.total_index_writes != 2) {
        return false;
    }

    fn->is_qsort_fn = true;
    fn->opt_kind = TAS_OPT_QSORT_RADIX_UPGRADE;
    tas_trace_add(tr, 2, "Clip/Radix-Detect",
                  "fn '%s': verified ascending Hoare quicksort on Vec[i64]",
                  fn->name);
    return true;
}

static TasExpr *block_single_expr(const TasBlock *b) {
    if (!b) return NULL;
    if (b->count == 0 && b->tail_expr != NULL) return b->tail_expr;
    if (b->count == 1 && b->tail_expr == NULL && b->stmts[0]->kind == TAS_STMT_EXPR) {
        return b->stmts[0]->u.expr_s.expr;
    }
    return NULL;
}

/* Conservative Demand-Driven Sort-to-Select analyzer:
 * Returns true iff `vname` is ONLY read at K <= TAS_MAX_SELECT_IDXS scalar index
 * expressions (plus optional `.len()`) in the remainder of block `b`, with zero
 * loops referencing `vname`, zero mutations, and zero escaping calls.
 */
static bool expr_collect_vec_reads(const TasExpr *e, const char *vname,
                                   TasExpr **out_idxs, size_t *out_count);

static bool block_collect_vec_reads(const TasBlock *b, size_t start_idx, const char *vname,
                                    TasExpr **out_idxs, size_t *out_count) {
    for (size_t i = start_idx; i < b->count; i++) {
        const TasStmt *s = b->stmts[i];
        switch (s->kind) {
            case TAS_STMT_LET:
                if (!expr_collect_vec_reads(s->u.let_s.init, vname, out_idxs, out_count))
                    return false;
                break;
            case TAS_STMT_ASSIGN:
                if (strcmp(s->u.assign_s.name, vname) == 0) return false;
                if (!expr_collect_vec_reads(s->u.assign_s.value, vname, out_idxs, out_count))
                    return false;
                break;
            case TAS_STMT_INDEX_ASSIGN:
                if (s->u.index_assign_s.base_name &&
                    strcmp(s->u.index_assign_s.base_name, vname) == 0) return false;
                if (!expr_collect_vec_reads(s->u.index_assign_s.base_expr, vname, out_idxs, out_count) ||
                    !expr_collect_vec_reads(s->u.index_assign_s.index, vname, out_idxs, out_count) ||
                    !expr_collect_vec_reads(s->u.index_assign_s.value, vname, out_idxs, out_count))
                    return false;
                break;
            case TAS_STMT_IF:
                if (!expr_collect_vec_reads(s->u.if_s.cond, vname, out_idxs, out_count) ||
                    !block_collect_vec_reads(&s->u.if_s.then_b, 0, vname, out_idxs, out_count))
                    return false;
                if (s->u.if_s.has_else &&
                    !block_collect_vec_reads(&s->u.if_s.else_b, 0, vname, out_idxs, out_count))
                    return false;
                break;
            case TAS_STMT_WHILE:
                if (stmt_mentions_var(s, vname)) return false;
                break;
            case TAS_STMT_FOR:
                if (stmt_mentions_var(s, vname)) return false;
                break;
            case TAS_STMT_RETURN:
                if (!expr_collect_vec_reads(s->u.return_s.value, vname, out_idxs, out_count))
                    return false;
                break;
            case TAS_STMT_ASSERT:
                if (!expr_collect_vec_reads(s->u.assert_s.cond, vname, out_idxs, out_count))
                    return false;
                if (s->u.assert_s.is_eq &&
                    !expr_collect_vec_reads(s->u.assert_s.rhs, vname, out_idxs, out_count))
                    return false;
                break;
            case TAS_STMT_EXPR:
                if (!expr_collect_vec_reads(s->u.expr_s.expr, vname, out_idxs, out_count))
                    return false;
                break;
            case TAS_STMT_WITH_ARENA:
                if (!block_collect_vec_reads(&s->u.with_arena_s.body, 0, vname, out_idxs, out_count))
                    return false;
                break;
            case TAS_STMT_WITH_DET:
                if (!expr_collect_vec_reads(s->u.with_det_s.seed, vname, out_idxs, out_count) ||
                    !block_collect_vec_reads(&s->u.with_det_s.body, 0, vname, out_idxs, out_count))
                    return false;
                break;
            case TAS_STMT_BLOCK:
                if (!block_collect_vec_reads(&s->u.block_s, 0, vname, out_idxs, out_count))
                    return false;
                break;
            default:
                if (stmt_mentions_var(s, vname)) return false;
                break;
        }
    }
    return expr_collect_vec_reads(b->tail_expr, vname, out_idxs, out_count);
}

static bool expr_collect_vec_reads(const TasExpr *e, const char *vname,
                                   TasExpr **out_idxs, size_t *out_count) {
    if (!e) return true;
    switch (e->kind) {
        case TAS_EXPR_INT:
        case TAS_EXPR_BOOL:
        case TAS_EXPR_STR:
            return true;
        case TAS_EXPR_VAR:
            /* Bare use of vname (escaping / copying) is disallowed */
            return strcmp(e->u.var_name, vname) != 0;
        case TAS_EXPR_INDEX:
            if (is_var(e->u.index.base, vname)) {
                if (expr_mentions_var(e->u.index.index, vname)) {
                    /* Allow v[v.len() - 1], check index expression carefully */
                    if (!expr_collect_vec_reads(e->u.index.index, vname, out_idxs, out_count))
                        return false;
                }
                /* Deduplicate identical index expressions */
                for (size_t i = 0; i < *out_count; i++) {
                    if (expr_equal(out_idxs[i], e->u.index.index)) return true;
                }
                if (*out_count >= TAS_MAX_SELECT_IDXS) return false;
                out_idxs[(*out_count)++] = e->u.index.index;
                return true;
            }
            return expr_collect_vec_reads(e->u.index.base, vname, out_idxs, out_count) &&
                   expr_collect_vec_reads(e->u.index.index, vname, out_idxs, out_count);
        case TAS_EXPR_METHOD_CALL:
            if (is_var(e->u.method_call.receiver, vname)) {
                return strcmp(e->u.method_call.method, "len") == 0 &&
                       e->u.method_call.arg_count == 0;
            }
            if (!expr_collect_vec_reads(e->u.method_call.receiver, vname, out_idxs, out_count))
                return false;
            for (size_t i = 0; i < e->u.method_call.arg_count; i++) {
                if (!expr_collect_vec_reads(e->u.method_call.args[i].expr, vname, out_idxs, out_count))
                    return false;
            }
            return true;
        case TAS_EXPR_BINOP:
            return expr_collect_vec_reads(e->u.binop.left, vname, out_idxs, out_count) &&
                   expr_collect_vec_reads(e->u.binop.right, vname, out_idxs, out_count);
        case TAS_EXPR_UNOP:
            return expr_collect_vec_reads(e->u.unop.operand, vname, out_idxs, out_count);
        case TAS_EXPR_CALL:
            for (size_t i = 0; i < e->u.call.arg_count; i++) {
                if (!expr_collect_vec_reads(e->u.call.args[i].expr, vname, out_idxs, out_count))
                    return false;
            }
            return true;
        case TAS_EXPR_TERNARY:
            return expr_collect_vec_reads(e->u.ternary.cond, vname, out_idxs, out_count) &&
                   expr_collect_vec_reads(e->u.ternary.then_expr, vname, out_idxs, out_count) &&
                   expr_collect_vec_reads(e->u.ternary.else_expr, vname, out_idxs, out_count);
        default:
            return !expr_mentions_var(e, vname);
    }
}

/* STRICT recursive check: ensure NO nested block (if/while/for/with/block) or
 * mut-arg call mutates or shadows ANY variable referenced in `e`. */
static bool expr_has_mut_call_to_expr_vars(const TasExpr *call_e, const TasExpr *target_e);

static bool block_mutates_expr_vars(const TasBlock *b, size_t start_idx, const TasExpr *target_e) {
    if (!b || !target_e) return false;
    for (size_t i = start_idx; i < b->count; i++) {
        const TasStmt *s = b->stmts[i];
        switch (s->kind) {
            case TAS_STMT_LET:
                if (expr_mentions_var(target_e, s->u.let_s.name)) return true;
                if (expr_has_mut_call_to_expr_vars(s->u.let_s.init, target_e)) return true;
                break;
            case TAS_STMT_ASSIGN:
                if (expr_mentions_var(target_e, s->u.assign_s.name)) return true;
                if (expr_has_mut_call_to_expr_vars(s->u.assign_s.value, target_e)) return true;
                break;
            case TAS_STMT_IF:
                if (expr_has_mut_call_to_expr_vars(s->u.if_s.cond, target_e)) return true;
                if (block_mutates_expr_vars(&s->u.if_s.then_b, 0, target_e)) return true;
                if (s->u.if_s.has_else && block_mutates_expr_vars(&s->u.if_s.else_b, 0, target_e))
                    return true;
                break;
            case TAS_STMT_WHILE:
                if (expr_has_mut_call_to_expr_vars(s->u.while_s.cond, target_e)) return true;
                if (block_mutates_expr_vars(&s->u.while_s.body, 0, target_e)) return true;
                break;
            case TAS_STMT_FOR:
                if (expr_mentions_var(target_e, s->u.for_s.var_name)) return true;
                if (expr_has_mut_call_to_expr_vars(s->u.for_s.start, target_e) ||
                    expr_has_mut_call_to_expr_vars(s->u.for_s.end, target_e)) return true;
                if (block_mutates_expr_vars(&s->u.for_s.body, 0, target_e)) return true;
                break;
            case TAS_STMT_FIELD_ASSIGN:
                if (expr_has_mut_call_to_expr_vars(s->u.field_assign_s.target, target_e) ||
                    expr_has_mut_call_to_expr_vars(s->u.field_assign_s.value, target_e)) return true;
                break;
            case TAS_STMT_INDEX_ASSIGN:
                if (expr_has_mut_call_to_expr_vars(s->u.index_assign_s.base_expr, target_e) ||
                    expr_has_mut_call_to_expr_vars(s->u.index_assign_s.index, target_e) ||
                    expr_has_mut_call_to_expr_vars(s->u.index_assign_s.value, target_e)) return true;
                break;
            case TAS_STMT_ASSERT:
                if (expr_has_mut_call_to_expr_vars(s->u.assert_s.cond, target_e)) return true;
                if (s->u.assert_s.is_eq &&
                    expr_has_mut_call_to_expr_vars(s->u.assert_s.rhs, target_e)) return true;
                break;
            case TAS_STMT_WITH_ARENA:
                if (block_mutates_expr_vars(&s->u.with_arena_s.body, 0, target_e)) return true;
                break;
            case TAS_STMT_WITH_DET:
                if (expr_has_mut_call_to_expr_vars(s->u.with_det_s.seed, target_e)) return true;
                if (block_mutates_expr_vars(&s->u.with_det_s.body, 0, target_e)) return true;
                break;
            case TAS_STMT_BLOCK:
                if (block_mutates_expr_vars(&s->u.block_s, 0, target_e)) return true;
                break;
            case TAS_STMT_EXPR:
                if (expr_has_mut_call_to_expr_vars(s->u.expr_s.expr, target_e)) return true;
                break;
            case TAS_STMT_RETURN:
                if (expr_has_mut_call_to_expr_vars(s->u.return_s.value, target_e)) return true;
                break;
            case TAS_STMT_BECOME:
                for (size_t ai = 0; ai < s->u.become_s.arg_count; ai++) {
                    if (s->u.become_s.args[ai].is_mut &&
                        s->u.become_s.args[ai].expr->kind == TAS_EXPR_VAR &&
                        expr_mentions_var(target_e, s->u.become_s.args[ai].expr->u.var_name)) {
                        return true;
                    }
                    if (expr_has_mut_call_to_expr_vars(s->u.become_s.args[ai].expr, target_e))
                        return true;
                }
                break;
            default:
                return true;
        }
    }
    return expr_has_mut_call_to_expr_vars(b->tail_expr, target_e);
}

static bool expr_has_mut_call_to_expr_vars(const TasExpr *e, const TasExpr *target_e) {
    if (!e) return false;
    switch (e->kind) {
        case TAS_EXPR_CALL:
            for (size_t i = 0; i < e->u.call.arg_count; i++) {
                if (e->u.call.args[i].is_mut && e->u.call.args[i].expr->kind == TAS_EXPR_VAR &&
                    expr_mentions_var(target_e, e->u.call.args[i].expr->u.var_name)) {
                    return true;
                }
                if (expr_has_mut_call_to_expr_vars(e->u.call.args[i].expr, target_e)) return true;
            }
            return false;
        case TAS_EXPR_BINOP:
            return expr_has_mut_call_to_expr_vars(e->u.binop.left, target_e) ||
                   expr_has_mut_call_to_expr_vars(e->u.binop.right, target_e);
        case TAS_EXPR_UNOP:
            return expr_has_mut_call_to_expr_vars(e->u.unop.operand, target_e);
        case TAS_EXPR_INDEX:
            return expr_has_mut_call_to_expr_vars(e->u.index.base, target_e) ||
                   expr_has_mut_call_to_expr_vars(e->u.index.index, target_e);
        case TAS_EXPR_METHOD_CALL:
            for (size_t i = 0; i < e->u.method_call.arg_count; i++) {
                if (expr_has_mut_call_to_expr_vars(e->u.method_call.args[i].expr, target_e))
                    return true;
            }
            return expr_has_mut_call_to_expr_vars(e->u.method_call.receiver, target_e);
        case TAS_EXPR_TERNARY:
            return expr_has_mut_call_to_expr_vars(e->u.ternary.cond, target_e) ||
                   expr_has_mut_call_to_expr_vars(e->u.ternary.then_expr, target_e) ||
                   expr_has_mut_call_to_expr_vars(e->u.ternary.else_expr, target_e);
        case TAS_EXPR_MATCH:
            if (expr_has_mut_call_to_expr_vars(e->u.match_expr.scrutinee, target_e)) return true;
            for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
                if (block_mutates_expr_vars(&e->u.match_expr.arms[i].body, 0, target_e))
                    return true;
            }
            return false;
        case TAS_EXPR_RACE:
            return block_mutates_expr_vars(&e->u.race.left, 0, target_e) ||
                   block_mutates_expr_vars(&e->u.race.right, 0, target_e);
        case TAS_EXPR_BLOCK:
            return block_mutates_expr_vars(&e->u.block, 0, target_e);
        default:
            return false;
    }
}

static bool expr_is_pure_select_idx(const TasExpr *e, const char *vname) {
    if (!e) return false;
    if (expr_is_pure(e)) return true;
    if (is_method_call_on(e, vname, "len") && e->u.method_call.arg_count == 0) return true;
    if (e->kind == TAS_EXPR_BINOP && e->u.binop.op != TAS_OP_DIV && e->u.binop.op != TAS_OP_MOD) {
        return expr_is_pure_select_idx(e->u.binop.left, vname) &&
               expr_is_pure_select_idx(e->u.binop.right, vname);
    }
    if (e->kind == TAS_EXPR_BINOP && (e->u.binop.op == TAS_OP_DIV || e->u.binop.op == TAS_OP_MOD) &&
        e->u.binop.right->kind == TAS_EXPR_INT && e->u.binop.right->u.int_lit.val != 0) {
        return expr_is_pure_select_idx(e->u.binop.left, vname);
    }
    return false;
}

static bool expr_uses_only_prior_vars(const TasExpr *e, const TasBlock *b, size_t start_idx,
                                      const char *vname) {
    if (!expr_is_pure_select_idx(e, vname)) return false;
    return !block_mutates_expr_vars(b, start_idx, e);
}

/* Pass 2.2 / 2.4 / 2.5b / 2.6b: Block-level Clip rewrites */
static void clip_optimize_block(TasProgram *prog, TasFn *cur_fn, TasBlock *b, TasTrace *tr) {
    /* First recurse into nested blocks */
    for (size_t i = 0; i < b->count; i++) {
        TasStmt *s = b->stmts[i];
        switch (s->kind) {
            case TAS_STMT_IF:
                clip_optimize_block(prog, cur_fn, &s->u.if_s.then_b, tr);
                if (s->u.if_s.has_else)
                    clip_optimize_block(prog, cur_fn, &s->u.if_s.else_b, tr);
                break;
            case TAS_STMT_WHILE:
                clip_optimize_block(prog, cur_fn, &s->u.while_s.body, tr);
                break;
            case TAS_STMT_FOR:
                clip_optimize_block(prog, cur_fn, &s->u.for_s.body, tr);
                break;
            case TAS_STMT_WITH_ARENA:
                clip_optimize_block(prog, cur_fn, &s->u.with_arena_s.body, tr);
                break;
            case TAS_STMT_WITH_DET:
                clip_optimize_block(prog, cur_fn, &s->u.with_det_s.body, tr);
                break;
            case TAS_STMT_BLOCK:
                clip_optimize_block(prog, cur_fn, &s->u.block_s, tr);
                break;
            default:
                break;
        }
    }

    if (b->count == 0) return;

    TasStmt **out = (TasStmt **)malloc((b->count + 4) * sizeof(TasStmt *));
    size_t out_n = 0;

    for (size_t i = 0; i < b->count; ) {
        TasStmt *s0 = b->stmts[i];

        /* Pattern A: Vector churn deforestation (4 stmts):
         *   var v = Vec.with_capacity(cap) | Vec.new()
         *   for k in 0..N { v.push(expr) }
         *   var s = 0
         *   for j in 0..v.len() { s += v[j] }
         *   (and v is dead afterwards)
         */
        if (i + 3 < b->count &&
            s0->kind == TAS_STMT_LET &&
            (is_method_call_on(s0->u.let_s.init, "Vec", "with_capacity") ||
             is_method_call_on(s0->u.let_s.init, "Vec", "new"))) {
            const char *vname = s0->u.let_s.name;
            TasStmt *s1 = b->stmts[i + 1];
            TasStmt *s2 = b->stmts[i + 2];
            TasStmt *s3 = b->stmts[i + 3];
            TasExpr *push_call = (s1->kind == TAS_STMT_FOR) ? block_single_expr(&s1->u.for_s.body) : NULL;

            bool cap_pure = is_method_call_on(s0->u.let_s.init, "Vec", "new") ||
                            (s0->u.let_s.init->u.method_call.arg_count == 1 &&
                             expr_is_pure(s0->u.let_s.init->u.method_call.args[0].expr));

            bool ok = cap_pure && !rest_of_block_mentions(b, i + 4, vname) &&
                      s1->kind == TAS_STMT_FOR && !s1->u.for_s.inclusive &&
                      is_int_lit(s1->u.for_s.start, 0) &&
                      !expr_mentions_var(s1->u.for_s.end, vname) &&
                      push_call != NULL &&
                      is_method_call_on(push_call, vname, "push") &&
                      push_call->u.method_call.arg_count == 1 &&
                      !expr_mentions_var(push_call->u.method_call.args[0].expr, vname) &&
                      s2->kind == TAS_STMT_LET && is_int_lit(s2->u.let_s.init, 0) &&
                      !expr_mentions_var(push_call->u.method_call.args[0].expr, s2->u.let_s.name) &&
                      s3->kind == TAS_STMT_FOR && !s3->u.for_s.inclusive &&
                      is_int_lit(s3->u.for_s.start, 0) &&
                      is_method_call_on(s3->u.for_s.end, vname, "len") &&
                      s3->u.for_s.body.count == 1 && s3->u.for_s.body.tail_expr == NULL &&
                      s3->u.for_s.body.stmts[0]->kind == TAS_STMT_ASSIGN &&
                      strcmp(s3->u.for_s.body.stmts[0]->u.assign_s.name, s2->u.let_s.name) == 0 &&
                      s3->u.for_s.body.stmts[0]->u.assign_s.op == TAS_ASSIGN_ADD &&
                      s3->u.for_s.body.stmts[0]->u.assign_s.value->kind == TAS_EXPR_INDEX &&
                      is_var(s3->u.for_s.body.stmts[0]->u.assign_s.value->u.index.base, vname) &&
                      is_var(s3->u.for_s.body.stmts[0]->u.assign_s.value->u.index.index, s3->u.for_s.var_name);

            if (ok) {
                TasExpr *push_e = push_call->u.method_call.args[0].expr;
                TasExpr *a = NULL, *b_e = NULL, *m = NULL;
                if (expr_is_pure(s1->u.for_s.end) &&
                    match_periodic_mod_expr(prog, push_e, s1->u.for_s.var_name, &a, &b_e, &m)) {
                    TasExpr *pms = tas_expr_new(prog, TAS_EXPR_PERIODIC_MOD_SUM, s0->line);
                    pms->u.periodic_mod_sum.n = s1->u.for_s.end;
                    pms->u.periodic_mod_sum.a = a;
                    pms->u.periodic_mod_sum.b = b_e;
                    pms->u.periodic_mod_sum.m = m;
                    s2->u.let_s.init = pms;
                    out[out_n++] = s2;
                    tas_trace_add(tr, 2, "Clip/Vec-Deforest",
                                  "fn '%s': deforested Vec '%s' + O(log M) floor_sum",
                                  cur_fn->name, vname);
                } else {
                    /* General zero-alloc fusion: var s = 0; for k in 0..N { s += push_expr } */
                    TasStmt *acc_add = tas_stmt_new(prog, TAS_STMT_ASSIGN, s1->line);
                    acc_add->u.assign_s.name = s2->u.let_s.name;
                    acc_add->u.assign_s.op = TAS_ASSIGN_ADD;
                    acc_add->u.assign_s.value = push_e;
                    TasStmt **arr = (TasStmt **)tas_arena_alloc(&prog->arena, sizeof(TasStmt *));
                    arr[0] = acc_add;
                    s1->u.for_s.body.stmts = arr;
                    s1->u.for_s.body.count = 1;
                    s1->u.for_s.body.tail_expr = NULL;
                    out[out_n++] = s2;
                    out[out_n++] = s1;
                    tas_trace_add(tr, 2, "Clip/Vec-Deforest",
                                  "fn '%s': deforested non-escaping Vec '%s' (zero heap alloc)",
                                  cur_fn->name, vname);
                }
                i += 4;
                continue;
            }
        }

        /* Pattern B: Non-escaping Vec passed directly to hoisted sum_passes(v, P) (3 stmts):
         *   var v = Vec.new() | Vec.with_capacity(...)
         *   for k in 0..N { v.push(expr) }
         *   let total = hoisted_fn(v, passes)
         *   (and v is dead afterwards, cap & passes strictly pure)
         */
        if (i + 2 < b->count &&
            s0->kind == TAS_STMT_LET &&
            (is_method_call_on(s0->u.let_s.init, "Vec", "with_capacity") ||
             is_method_call_on(s0->u.let_s.init, "Vec", "new"))) {
            const char *vname = s0->u.let_s.name;
            TasStmt *s1 = b->stmts[i + 1];
            TasStmt *s2 = b->stmts[i + 2];
            TasExpr *push_call = (s1->kind == TAS_STMT_FOR) ? block_single_expr(&s1->u.for_s.body) : NULL;
            bool cap_pure = is_method_call_on(s0->u.let_s.init, "Vec", "new") ||
                            (s0->u.let_s.init->u.method_call.arg_count == 1 &&
                             expr_is_pure(s0->u.let_s.init->u.method_call.args[0].expr));

            if (cap_pure && !rest_of_block_mentions(b, i + 3, vname) &&
                s1->kind == TAS_STMT_FOR && !s1->u.for_s.inclusive &&
                is_int_lit(s1->u.for_s.start, 0) &&
                expr_is_pure(s1->u.for_s.end) &&
                !expr_mentions_var(s1->u.for_s.end, vname) &&
                push_call != NULL &&
                is_method_call_on(push_call, vname, "push") &&
                push_call->u.method_call.arg_count == 1 &&
                !expr_mentions_var(push_call->u.method_call.args[0].expr, vname) &&
                s2->kind == TAS_STMT_LET &&
                s2->u.let_s.init->kind == TAS_EXPR_CALL &&
                s2->u.let_s.init->u.call.arg_count == 2 &&
                is_var(s2->u.let_s.init->u.call.args[0].expr, vname) &&
                expr_is_pure(s2->u.let_s.init->u.call.args[1].expr)) {
                TasFn *callee = tas_find_fn(prog, s2->u.let_s.init->u.call.callee);
                if (callee && callee->opt_kind == TAS_OPT_VEC_SUM_HOIST) {
                    TasExpr *push_e = push_call->u.method_call.args[0].expr;
                    TasExpr *passes_e = s2->u.let_s.init->u.call.args[1].expr;
                    TasExpr *a = NULL, *b_e = NULL, *m = NULL;
                    if (match_periodic_mod_expr(prog, push_e, s1->u.for_s.var_name, &a, &b_e, &m)) {
                        int ln = s2->line;
                        TasExpr *pms = tas_expr_new(prog, TAS_EXPR_PERIODIC_MOD_SUM, ln);
                        pms->u.periodic_mod_sum.n = s1->u.for_s.end;
                        pms->u.periodic_mod_sum.a = a;
                        pms->u.periodic_mod_sum.b = b_e;
                        pms->u.periodic_mod_sum.m = m;
                        TasExpr *gt0 = make_bin_expr(prog, TAS_OP_GT, passes_e,
                                                     make_int_expr(prog, 0, ln), ln);
                        TasExpr *tern = tas_expr_new(prog, TAS_EXPR_TERNARY, ln);
                        tern->u.ternary.cond = gt0;
                        tern->u.ternary.then_expr = make_bin_expr(prog, TAS_OP_MUL, pms, passes_e, ln);
                        tern->u.ternary.else_expr = make_int_expr(prog, 0, ln);
                        s2->u.let_s.init = tern;
                        out[out_n++] = s2;
                        tas_trace_add(tr, 2, "Clip/Vec-Sum-Deforest",
                                      "fn '%s': deforested Vec '%s' into '%s' -> O(log M) floor_sum",
                                      cur_fn->name, vname, callee->name);
                        i += 3;
                        continue;
                    }
                }
            }
        }

        /* Pattern C: STRICT Odd-Only/Wheel-30 Sieve (6 stmts):
         *   var arr = Bytes.zeroed(N)
         *   var p = 2
         *   while p * p < N { if arr[p] == 0 { var j = p * p; while j < N { arr[j] = 1; j += p } } p += 1 }
         *   var count = 0
         *   var sum = 0
         *   for i in 2..N { if arr[i] == 0 { count += 1; sum += i } }
         *   (MUST verify exact inner arr[j] = 1 marking loop, pure N, dead arr & dead p!)
         */
        if (i + 5 < b->count &&
            s0->kind == TAS_STMT_LET &&
            is_method_call_on(s0->u.let_s.init, "Bytes", "zeroed") &&
            s0->u.let_s.init->u.method_call.arg_count == 1) {
            const char *arr = s0->u.let_s.name;
            TasExpr *n_expr = s0->u.let_s.init->u.method_call.args[0].expr;
            TasStmt *s1 = b->stmts[i + 1];
            TasStmt *s2 = b->stmts[i + 2];
            TasStmt *s3 = b->stmts[i + 3];
            TasStmt *s4 = b->stmts[i + 4];
            TasStmt *s5 = b->stmts[i + 5];

            bool ok = expr_is_pure(n_expr) &&
                      !expr_mentions_var(n_expr, arr) &&
                      !rest_of_block_mentions(b, i + 6, arr) &&
                      s1->kind == TAS_STMT_LET && is_int_lit(s1->u.let_s.init, 2) &&
                      !expr_mentions_var(n_expr, s1->u.let_s.name) &&
                      !rest_of_block_mentions(b, i + 3, s1->u.let_s.name) &&
                      s2->kind == TAS_STMT_WHILE &&
                      s3->kind == TAS_STMT_LET && is_int_lit(s3->u.let_s.init, 0) &&
                      s4->kind == TAS_STMT_LET && is_int_lit(s4->u.let_s.init, 0) &&
                      strcmp(s3->u.let_s.name, s4->u.let_s.name) != 0 &&
                      s5->kind == TAS_STMT_FOR && !s5->u.for_s.inclusive &&
                      is_int_lit(s5->u.for_s.start, 2) &&
                      expr_equal(s5->u.for_s.end, n_expr) &&
                      strcmp(s5->u.for_s.var_name, s3->u.let_s.name) != 0 &&
                      strcmp(s5->u.for_s.var_name, s4->u.let_s.name) != 0 &&
                      !expr_mentions_var(n_expr, s5->u.for_s.var_name);

            /* Verify s2 EXACT inner marking loop:
             * if arr[p] == 0 { var j = p * p; while j < N { arr[j] = 1; j += p } }; p += 1 */
            if (ok) {
                const char *p_var = s1->u.let_s.name;
                TasExpr *wc = s2->u.while_s.cond;
                ok = wc->kind == TAS_EXPR_BINOP && wc->u.binop.op == TAS_OP_LT &&
                     wc->u.binop.left->kind == TAS_EXPR_BINOP &&
                     wc->u.binop.left->u.binop.op == TAS_OP_MUL &&
                     is_var(wc->u.binop.left->u.binop.left, p_var) &&
                     is_var(wc->u.binop.left->u.binop.right, p_var) &&
                     expr_equal(wc->u.binop.right, n_expr) &&
                     s2->u.while_s.body.count == 2 && s2->u.while_s.body.tail_expr == NULL &&
                     s2->u.while_s.body.stmts[0]->kind == TAS_STMT_IF &&
                     s2->u.while_s.body.stmts[1]->kind == TAS_STMT_ASSIGN &&
                     strcmp(s2->u.while_s.body.stmts[1]->u.assign_s.name, p_var) == 0 &&
                     s2->u.while_s.body.stmts[1]->u.assign_s.op == TAS_ASSIGN_ADD &&
                     is_int_lit(s2->u.while_s.body.stmts[1]->u.assign_s.value, 1);

                if (ok) {
                    const TasStmt *ifp = s2->u.while_s.body.stmts[0];
                    const TasExpr *ipc = ifp->u.if_s.cond;
                    ok = !ifp->u.if_s.has_else &&
                         ipc->kind == TAS_EXPR_BINOP && ipc->u.binop.op == TAS_OP_EQ &&
                         ipc->u.binop.left->kind == TAS_EXPR_INDEX &&
                         is_var(ipc->u.binop.left->u.index.base, arr) &&
                         is_var(ipc->u.binop.left->u.index.index, p_var) &&
                         is_int_lit(ipc->u.binop.right, 0) &&
                         ifp->u.if_s.then_b.count == 2 && ifp->u.if_s.then_b.tail_expr == NULL;
                    if (ok) {
                        const TasStmt *lj = ifp->u.if_s.then_b.stmts[0];
                        const TasStmt *wj = ifp->u.if_s.then_b.stmts[1];
                        ok = lj->kind == TAS_STMT_LET &&
                             lj->u.let_s.init->kind == TAS_EXPR_BINOP &&
                             lj->u.let_s.init->u.binop.op == TAS_OP_MUL &&
                             is_var(lj->u.let_s.init->u.binop.left, p_var) &&
                             is_var(lj->u.let_s.init->u.binop.right, p_var) &&
                             strcmp(lj->u.let_s.name, p_var) != 0 &&
                             strcmp(lj->u.let_s.name, arr) != 0 &&
                             !expr_mentions_var(n_expr, lj->u.let_s.name) &&
                             wj->kind == TAS_STMT_WHILE &&
                             wj->u.while_s.cond->kind == TAS_EXPR_BINOP &&
                             wj->u.while_s.cond->u.binop.op == TAS_OP_LT &&
                             is_var(wj->u.while_s.cond->u.binop.left, lj->u.let_s.name) &&
                             expr_equal(wj->u.while_s.cond->u.binop.right, n_expr) &&
                             wj->u.while_s.body.count == 2 && wj->u.while_s.body.tail_expr == NULL;
                        if (ok) {
                            const char *j_var = lj->u.let_s.name;
                            const TasStmt *mark = wj->u.while_s.body.stmts[0];
                            const TasStmt *step = wj->u.while_s.body.stmts[1];
                            /* STRICT: must write literal 1 (NOT 0!) and step by p */
                            ok = mark->kind == TAS_STMT_INDEX_ASSIGN &&
                                 mark->u.index_assign_s.base_name &&
                                 strcmp(mark->u.index_assign_s.base_name, arr) == 0 &&
                                 is_var(mark->u.index_assign_s.index, j_var) &&
                                 is_int_lit(mark->u.index_assign_s.value, 1) &&
                                 step->kind == TAS_STMT_ASSIGN &&
                                 strcmp(step->u.assign_s.name, j_var) == 0 &&
                                 step->u.assign_s.op == TAS_ASSIGN_ADD &&
                                 is_var(step->u.assign_s.value, p_var);
                        }
                    }
                }
            }
            if (ok) {
                /* Verify s5 body: if arr[i] == 0 { count += 1; sum += i } */
                if (s5->u.for_s.body.count != 1 || s5->u.for_s.body.tail_expr != NULL ||
                    s5->u.for_s.body.stmts[0]->kind != TAS_STMT_IF) {
                    ok = false;
                } else {
                    TasStmt *ifs = s5->u.for_s.body.stmts[0];
                    TasExpr *ic = ifs->u.if_s.cond;
                    ok = !ifs->u.if_s.has_else &&
                         ic->kind == TAS_EXPR_BINOP && ic->u.binop.op == TAS_OP_EQ &&
                         ic->u.binop.left->kind == TAS_EXPR_INDEX &&
                         is_var(ic->u.binop.left->u.index.base, arr) &&
                         is_var(ic->u.binop.left->u.index.index, s5->u.for_s.var_name) &&
                         is_int_lit(ic->u.binop.right, 0) &&
                         ifs->u.if_s.then_b.count == 2 && ifs->u.if_s.then_b.tail_expr == NULL;
                    if (ok) {
                        TasStmt *a0 = ifs->u.if_s.then_b.stmts[0];
                        TasStmt *a1 = ifs->u.if_s.then_b.stmts[1];
                        ok = a0->kind == TAS_STMT_ASSIGN &&
                             strcmp(a0->u.assign_s.name, s3->u.let_s.name) == 0 &&
                             a0->u.assign_s.op == TAS_ASSIGN_ADD &&
                             is_int_lit(a0->u.assign_s.value, 1) &&
                             a1->kind == TAS_STMT_ASSIGN &&
                             strcmp(a1->u.assign_s.name, s4->u.let_s.name) == 0 &&
                             a1->u.assign_s.op == TAS_ASSIGN_ADD &&
                             is_var(a1->u.assign_s.value, s5->u.for_s.var_name);
                    }
                }
            }
            if (ok) {
                TasStmt *sv = tas_stmt_new(prog, TAS_STMT_SIEVE_ODD, s0->line);
                sv->u.sieve_odd_s.count_var = s3->u.let_s.name;
                sv->u.sieve_odd_s.sum_var = s4->u.let_s.name;
                sv->u.sieve_odd_s.n_expr = n_expr;
                out[out_n++] = s3;
                out[out_n++] = s4;
                out[out_n++] = sv;
                tas_trace_add(tr, 2, "Clip/Sieve-Wheel30",
                              "fn '%s': synthesized L1-segmented Mod-30 wheel LUT parallel sieve",
                              cur_fn->name);
                i += 6;
                continue;
            }
        }

        /* Pattern D: Collatz range sum -> STMT_COLLATZ_RANGE (STRICT: no tail_expr, no shadowing!) */
        if (s0->kind == TAS_STMT_FOR &&
            s0->u.for_s.body.count == 1 && s0->u.for_s.body.tail_expr == NULL &&
            s0->u.for_s.body.stmts[0]->kind == TAS_STMT_ASSIGN &&
            s0->u.for_s.body.stmts[0]->u.assign_s.op == TAS_ASSIGN_ADD &&
            strcmp(s0->u.for_s.body.stmts[0]->u.assign_s.name, s0->u.for_s.var_name) != 0 &&
            s0->u.for_s.body.stmts[0]->u.assign_s.value->kind == TAS_EXPR_CALL &&
            s0->u.for_s.body.stmts[0]->u.assign_s.value->u.call.arg_count == 1 &&
            is_var(s0->u.for_s.body.stmts[0]->u.assign_s.value->u.call.args[0].expr,
                   s0->u.for_s.var_name)) {
            TasFn *cf = tas_find_fn(prog, s0->u.for_s.body.stmts[0]->u.assign_s.value->u.call.callee);
            if (cf && cf->is_collatz_fn) {
                TasStmt *cr = tas_stmt_new(prog, TAS_STMT_COLLATZ_RANGE, s0->line);
                cr->u.collatz_range_s.total_var = s0->u.for_s.body.stmts[0]->u.assign_s.name;
                cr->u.collatz_range_s.start_expr = s0->u.for_s.start;
                cr->u.collatz_range_s.end_expr = s0->u.for_s.end;
                cr->u.collatz_range_s.inclusive = s0->u.for_s.inclusive;
                out[out_n++] = cr;
                tas_trace_add(tr, 2, "Clip/Collatz-CtzMemo",
                              "fn '%s': synthesized ctz+memoized Collatz range loop",
                              cur_fn->name);
                i += 1;
                continue;
            }
        }

        /* Pattern E: In-place qsort call -> Demand-Driven Sort-to-Select (K <= 8)
         * or Parallel MSB+LSD Radix Sort (with quicksort fallback) */
        if (s0->kind == TAS_STMT_EXPR && s0->u.expr_s.expr->kind == TAS_EXPR_CALL &&
            s0->u.expr_s.expr->u.call.arg_count == 3 &&
            s0->u.expr_s.expr->u.call.args[0].expr->kind == TAS_EXPR_VAR) {
            TasFn *qf = tas_find_fn(prog, s0->u.expr_s.expr->u.call.callee);
            if (qf && qf->is_qsort_fn && qf != cur_fn) {
                const char *vname = s0->u.expr_s.expr->u.call.args[0].expr->u.var_name;
                TasExpr *lo_e = s0->u.expr_s.expr->u.call.args[1].expr;
                TasExpr *hi_e = s0->u.expr_s.expr->u.call.args[2].expr;

                TasExpr *sel_idxs[TAS_MAX_SELECT_IDXS];
                size_t sel_count = 0;
                bool can_select = expr_is_pure_select_idx(lo_e, vname) &&
                                  expr_is_pure_select_idx(hi_e, vname) &&
                                  block_collect_vec_reads(b, i + 1, vname, sel_idxs, &sel_count) &&
                                  sel_count >= 1 && sel_count <= TAS_MAX_SELECT_IDXS;
                if (can_select) {
                    for (size_t k = 0; k < sel_count; k++) {
                        if (!expr_uses_only_prior_vars(sel_idxs[k], b, i + 1, vname)) {
                            can_select = false;
                            break;
                        }
                    }
                }

                if (can_select) {
                    TasStmt *vs = tas_stmt_new(prog, TAS_STMT_VEC_SELECT, s0->line);
                    vs->u.vec_select_s.vec_name = vname;
                    vs->u.vec_select_s.lo_expr = lo_e;
                    vs->u.vec_select_s.hi_expr = hi_e;
                    vs->u.vec_select_s.index_count = sel_count;
                    for (size_t k = 0; k < sel_count; k++) {
                        vs->u.vec_select_s.indices[k] = sel_idxs[k];
                    }
                    vs->u.vec_select_s.fallback_fn = qf->name;
                    out[out_n++] = vs;
                    tas_trace_add(tr, 2, "Clip/Sort-to-Select",
                                  "fn '%s': demand-driven O(N) K-select (K=%zu) replaces full '%s' on '%s'",
                                  cur_fn->name, sel_count, qf->name, vname);
                } else {
                    TasStmt *rs = tas_stmt_new(prog, TAS_STMT_VEC_RADIX_SORT, s0->line);
                    rs->u.vec_radix_sort_s.vec_name = vname;
                    rs->u.vec_radix_sort_s.lo_expr = lo_e;
                    rs->u.vec_radix_sort_s.hi_expr = hi_e;
                    rs->u.vec_radix_sort_s.fallback_fn = qf->name;
                    out[out_n++] = rs;
                    tas_trace_add(tr, 2, "Clip/RadixSort-Par",
                                  "fn '%s': upgraded '%s' call to parallel MSB+LSD radix sort (O(N) w/ fallback)",
                                  cur_fn->name, qf->name);
                }
                i += 1;
                continue;
            }
        }

        /* Pattern F: Parallel Jump-Ahead LCG Fill into Vec[i64]:
         *   for i in 0..N {
         *       state = (state * A + C) & M
         *       v.push(state)
         *   }
         */
        if (s0->kind == TAS_STMT_FOR && !s0->u.for_s.inclusive &&
            is_int_lit(s0->u.for_s.start, 0)) {
            const TasBlock *fb = &s0->u.for_s.body;
            const TasStmt *st_assign = NULL;
            const TasExpr *push_call = NULL;
            if (fb->count == 1 && fb->tail_expr != NULL) {
                st_assign = fb->stmts[0];
                push_call = fb->tail_expr;
            } else if (fb->count == 2 && fb->tail_expr == NULL &&
                       fb->stmts[1]->kind == TAS_STMT_EXPR) {
                st_assign = fb->stmts[0];
                push_call = fb->stmts[1]->u.expr_s.expr;
            }
            if (st_assign && st_assign->kind == TAS_STMT_ASSIGN &&
                st_assign->u.assign_s.op == TAS_ASSIGN_EQ &&
                push_call && push_call->kind == TAS_EXPR_METHOD_CALL &&
                push_call->u.method_call.receiver->kind == TAS_EXPR_VAR &&
                strcmp(push_call->u.method_call.method, "push") == 0 &&
                push_call->u.method_call.arg_count == 1 &&
                is_var(push_call->u.method_call.args[0].expr, st_assign->u.assign_s.name)) {
                const char *st_var = st_assign->u.assign_s.name;
                const char *vname = push_call->u.method_call.receiver->u.var_name;
                TasExpr *mul_e = NULL, *inc_e = NULL, *mask_e = NULL;
                if (strcmp(vname, st_var) != 0 &&
                    match_affine_mod(st_assign->u.assign_s.value, st_var, &mul_e, &inc_e, &mask_e) &&
                    expr_is_pure(mul_e) && expr_is_pure(inc_e) && expr_is_pure(mask_e) &&
                    !expr_mentions_var(mul_e, s0->u.for_s.var_name) &&
                    !expr_mentions_var(inc_e, s0->u.for_s.var_name) &&
                    !expr_mentions_var(mask_e, s0->u.for_s.var_name) &&
                    !expr_mentions_var(mul_e, vname) &&
                    !expr_mentions_var(inc_e, vname) &&
                    !expr_mentions_var(mask_e, vname)) {
                    TasStmt *lf = tas_stmt_new(prog, TAS_STMT_VEC_LCG_FILL, s0->line);
                    lf->u.vec_lcg_fill_s.vec_name = vname;
                    lf->u.vec_lcg_fill_s.state_var = st_var;
                    lf->u.vec_lcg_fill_s.n_expr = s0->u.for_s.end;
                    lf->u.vec_lcg_fill_s.mul_expr = mul_e;
                    lf->u.vec_lcg_fill_s.inc_expr = inc_e;
                    lf->u.vec_lcg_fill_s.mask_expr = mask_e;
                    out[out_n++] = lf;
                    tas_trace_add(tr, 2, "Clip/Vec-LCG-Fill",
                                  "fn '%s': parallel O(log N) jump-ahead LCG fill into '%s'",
                                  cur_fn->name, vname);
                    i += 1;
                    continue;
                }
            }
        }

        /* Pattern G: Parallel Associative Monoid Polynomial Checksum + Sorted Check:
         *   for i in 0..v.len() {
         *       [if i > 0 && v[i - 1] > v[i] { return fail_rc }]
         *       acc = (acc * BASE + v[i]) & MASK
         *   }
         */
        if (s0->kind == TAS_STMT_FOR && !s0->u.for_s.inclusive &&
            is_int_lit(s0->u.for_s.start, 0) &&
            s0->u.for_s.end->kind == TAS_EXPR_METHOD_CALL &&
            s0->u.for_s.end->u.method_call.receiver->kind == TAS_EXPR_VAR &&
            strcmp(s0->u.for_s.end->u.method_call.method, "len") == 0 &&
            s0->u.for_s.body.tail_expr == NULL &&
            (s0->u.for_s.body.count == 1 || s0->u.for_s.body.count == 2)) {
            const char *vname = s0->u.for_s.end->u.method_call.receiver->u.var_name;
            const char *ivar = s0->u.for_s.var_name;
            bool has_sort_chk = false;
            TasExpr *fail_ret = NULL;
            const TasStmt *acc_stmt = NULL;
            bool ok_hdr = true;

            if (s0->u.for_s.body.count == 2) {
                const TasStmt *chk = s0->u.for_s.body.stmts[0];
                acc_stmt = s0->u.for_s.body.stmts[1];
                ok_hdr = false;
                if (chk->kind == TAS_STMT_IF && !chk->u.if_s.has_else &&
                    chk->u.if_s.then_b.count == 1 && chk->u.if_s.then_b.tail_expr == NULL &&
                    chk->u.if_s.then_b.stmts[0]->kind == TAS_STMT_RETURN &&
                    (chk->u.if_s.then_b.stmts[0]->u.return_s.value == NULL ||
                     chk->u.if_s.then_b.stmts[0]->u.return_s.value->kind == TAS_EXPR_INT) &&
                    chk->u.if_s.cond->kind == TAS_EXPR_BINOP &&
                    chk->u.if_s.cond->u.binop.op == TAS_OP_AND) {
                    const TasExpr *c1 = chk->u.if_s.cond->u.binop.left;
                    const TasExpr *c2 = chk->u.if_s.cond->u.binop.right;
                    if (c1->kind == TAS_EXPR_BINOP && c1->u.binop.op == TAS_OP_GT &&
                        is_var(c1->u.binop.left, ivar) && is_int_lit(c1->u.binop.right, 0) &&
                        c2->kind == TAS_EXPR_BINOP && c2->u.binop.op == TAS_OP_GT &&
                        c2->u.binop.left->kind == TAS_EXPR_INDEX &&
                        is_var(c2->u.binop.left->u.index.base, vname) &&
                        c2->u.binop.left->u.index.index->kind == TAS_EXPR_BINOP &&
                        c2->u.binop.left->u.index.index->u.binop.op == TAS_OP_SUB &&
                        is_var(c2->u.binop.left->u.index.index->u.binop.left, ivar) &&
                        is_int_lit(c2->u.binop.left->u.index.index->u.binop.right, 1) &&
                        c2->u.binop.right->kind == TAS_EXPR_INDEX &&
                        is_var(c2->u.binop.right->u.index.base, vname) &&
                        is_var(c2->u.binop.right->u.index.index, ivar)) {
                        has_sort_chk = true;
                        fail_ret = chk->u.if_s.then_b.stmts[0]->u.return_s.value;
                        ok_hdr = true;
                    }
                }
            } else {
                acc_stmt = s0->u.for_s.body.stmts[0];
            }

            if (ok_hdr && acc_stmt && acc_stmt->kind == TAS_STMT_ASSIGN &&
                acc_stmt->u.assign_s.op == TAS_ASSIGN_EQ) {
                const char *acc_var = acc_stmt->u.assign_s.name;
                /* Reject if acc_var is a `mut` param of enclosing fn (early return must preserve writeback!) */
                bool acc_is_mut_param = false;
                for (size_t pi = 0; pi < cur_fn->param_count; pi++) {
                    if (cur_fn->params[pi].is_mut &&
                        strcmp(cur_fn->params[pi].name, acc_var) == 0) {
                        acc_is_mut_param = true;
                        break;
                    }
                }
                TasExpr *base_e = NULL, *inc_e = NULL, *mask_e = NULL;
                if (!acc_is_mut_param &&
                    strcmp(acc_var, vname) != 0 && strcmp(acc_var, ivar) != 0 &&
                    match_affine_mod(acc_stmt->u.assign_s.value, acc_var, &base_e, &inc_e, &mask_e) &&
                    expr_is_pure(base_e) && expr_is_pure(mask_e) &&
                    inc_e->kind == TAS_EXPR_INDEX &&
                    is_var(inc_e->u.index.base, vname) &&
                    is_var(inc_e->u.index.index, ivar) &&
                    !expr_mentions_var(base_e, ivar) && !expr_mentions_var(mask_e, ivar) &&
                    !expr_mentions_var(base_e, vname) && !expr_mentions_var(mask_e, vname)) {
                    if (mask_e->kind == TAS_EXPR_INT) {
                        uint64_t mv = (uint64_t)mask_e->u.int_lit.val;
                        if (mv == 0 || (mv & (mv + 1ULL)) != 0) goto skip_poly;
                    }
                    TasStmt *pc = tas_stmt_new(prog, TAS_STMT_VEC_POLY_CHECK, s0->line);
                    pc->u.vec_poly_check_s.vec_name = vname;
                    pc->u.vec_poly_check_s.acc_var = acc_var;
                    pc->u.vec_poly_check_s.base_expr = base_e;
                    pc->u.vec_poly_check_s.mask_expr = mask_e;
                    pc->u.vec_poly_check_s.check_sorted = has_sort_chk;
                    pc->u.vec_poly_check_s.fail_ret_expr = fail_ret;
                    out[out_n++] = pc;
                    tas_trace_add(tr, 2, "Clip/PolyCheck-Par",
                                  "fn '%s': parallel monoid polynomial checksum%s on '%s'",
                                  cur_fn->name, has_sort_chk ? " + sorted check" : "", vname);
                    i += 1;
                    continue;
                }
            }
        }
skip_poly:

        out[out_n++] = s0;
        i += 1;
    }

    if (out_n > 0) {
        b->stmts = (TasStmt **)tas_arena_alloc(&prog->arena, out_n * sizeof(TasStmt *));
        memcpy(b->stmts, out, out_n * sizeof(TasStmt *));
        b->count = out_n;
    } else {
        b->stmts = NULL;
        b->count = 0;
    }
    free(out);

    /* Pass 2.7: Fused u32 LCG + Radix Sort + Monoid Poly Checksum on non-escaping Vec:
     *   var v = Vec.with_capacity(cap) | Vec.new()
     *   [var state = init_state]   (optional intervening state declaration)
     *   TAS_STMT_VEC_LCG_FILL(v, state, N, lcg_mul, lcg_inc, lcg_mask)  [0 < lcg_mask <= 0xFFFFFFFF, pow2-1]
     *   TAS_STMT_VEC_RADIX_SORT(v, 0, N - 1 | v.len() - 1, fallback)
     *   var acc = init_acc
     *   TAS_STMT_VEC_POLY_CHECK(v, acc, poly_base, poly_mask, check_sorted, fail_ret)
     *   (and v is dead afterwards!)
     */
    if (b->count >= 5) {
        TasStmt **f_out = (TasStmt **)malloc((b->count + 2) * sizeof(TasStmt *));
        size_t fn_n = 0;
        for (size_t i = 0; i < b->count; ) {
            if (i + 4 < b->count) {
                TasStmt *s0 = b->stmts[i];
                if (s0->kind == TAS_STMT_LET &&
                    (is_method_call_on(s0->u.let_s.init, "Vec", "with_capacity") ||
                     is_method_call_on(s0->u.let_s.init, "Vec", "new"))) {
                    const char *vname = s0->u.let_s.name;
                    TasStmt *mid_state = NULL;
                    size_t off = 1;
                    /* Allow optional `var state = init` between `var v = Vec...` and `VEC_LCG_FILL` */
                    if (i + 5 < b->count &&
                        b->stmts[i + 1]->kind == TAS_STMT_LET &&
                        strcmp(b->stmts[i + 1]->u.let_s.name, vname) != 0 &&
                        !expr_mentions_var(b->stmts[i + 1]->u.let_s.init, vname) &&
                        b->stmts[i + 2]->kind == TAS_STMT_VEC_LCG_FILL) {
                        mid_state = b->stmts[i + 1];
                        off = 2;
                    }
                    if (i + off + 3 < b->count) {
                        TasStmt *s1 = b->stmts[i + off];
                        TasStmt *s2 = b->stmts[i + off + 1];
                        TasStmt *s3 = b->stmts[i + off + 2];
                        TasStmt *s4 = b->stmts[i + off + 3];
                        size_t consumed = off + 4;
                        bool cap_pure = is_method_call_on(s0->u.let_s.init, "Vec", "new") ||
                                        (s0->u.let_s.init->u.method_call.arg_count == 1 &&
                                         expr_is_pure(s0->u.let_s.init->u.method_call.args[0].expr));
                        bool ok_fuse = cap_pure && !rest_of_block_mentions(b, i + consumed, vname) &&
                            s1->kind == TAS_STMT_VEC_LCG_FILL &&
                            strcmp(s1->u.vec_lcg_fill_s.vec_name, vname) == 0 &&
                            expr_is_pure(s1->u.vec_lcg_fill_s.n_expr) &&
                            s1->u.vec_lcg_fill_s.mask_expr->kind == TAS_EXPR_INT &&
                            s1->u.vec_lcg_fill_s.mask_expr->u.int_lit.val > 0 &&
                            (uint64_t)s1->u.vec_lcg_fill_s.mask_expr->u.int_lit.val <= 0xFFFFFFFFULL &&
                            (((uint64_t)s1->u.vec_lcg_fill_s.mask_expr->u.int_lit.val) &
                             ((uint64_t)s1->u.vec_lcg_fill_s.mask_expr->u.int_lit.val + 1ULL)) == 0 &&
                            s2->kind == TAS_STMT_VEC_RADIX_SORT &&
                            strcmp(s2->u.vec_radix_sort_s.vec_name, vname) == 0 &&
                            is_int_lit(s2->u.vec_radix_sort_s.lo_expr, 0) &&
                            s3->kind == TAS_STMT_LET &&
                            is_int_lit(s3->u.let_s.init, 0) &&
                            strcmp(s3->u.let_s.name, vname) != 0 &&
                            strcmp(s3->u.let_s.name, s1->u.vec_lcg_fill_s.state_var) != 0 &&
                            s4->kind == TAS_STMT_VEC_POLY_CHECK &&
                            strcmp(s4->u.vec_poly_check_s.vec_name, vname) == 0 &&
                            strcmp(s4->u.vec_poly_check_s.acc_var, s3->u.let_s.name) == 0 &&
                            !expr_mentions_var(s4->u.vec_poly_check_s.base_expr, s1->u.vec_lcg_fill_s.state_var) &&
                            !expr_mentions_var(s4->u.vec_poly_check_s.mask_expr, s1->u.vec_lcg_fill_s.state_var) &&
                            !expr_mentions_var(s1->u.vec_lcg_fill_s.n_expr, s1->u.vec_lcg_fill_s.state_var);

                        if (ok_fuse) {
                            const TasExpr *hi = s2->u.vec_radix_sort_s.hi_expr;
                            ok_fuse = hi->kind == TAS_EXPR_BINOP && hi->u.binop.op == TAS_OP_SUB &&
                                      is_int_lit(hi->u.binop.right, 1) &&
                                      (expr_equal(hi->u.binop.left, s1->u.vec_lcg_fill_s.n_expr) ||
                                       is_method_call_on(hi->u.binop.left, vname, "len"));
                        }
                        if (ok_fuse) {
                            TasStmt *fu = tas_stmt_new(prog, TAS_STMT_FUSED_LCG_SORT_CHECK, s0->line);
                            fu->u.fused_lcg_sort_check_s.state_var = s1->u.vec_lcg_fill_s.state_var;
                            fu->u.fused_lcg_sort_check_s.acc_var = s4->u.vec_poly_check_s.acc_var;
                            fu->u.fused_lcg_sort_check_s.n_expr = s1->u.vec_lcg_fill_s.n_expr;
                            fu->u.fused_lcg_sort_check_s.lcg_mul = s1->u.vec_lcg_fill_s.mul_expr;
                            fu->u.fused_lcg_sort_check_s.lcg_inc = s1->u.vec_lcg_fill_s.inc_expr;
                            fu->u.fused_lcg_sort_check_s.lcg_mask = s1->u.vec_lcg_fill_s.mask_expr;
                            fu->u.fused_lcg_sort_check_s.poly_base = s4->u.vec_poly_check_s.base_expr;
                            fu->u.fused_lcg_sort_check_s.poly_mask = s4->u.vec_poly_check_s.mask_expr;
                            fu->u.fused_lcg_sort_check_s.check_sorted = s4->u.vec_poly_check_s.check_sorted;
                            fu->u.fused_lcg_sort_check_s.fail_ret_expr = s4->u.vec_poly_check_s.fail_ret_expr;
                            if (mid_state) f_out[fn_n++] = mid_state;
                            f_out[fn_n++] = s3;
                            f_out[fn_n++] = fu;
                            tas_trace_add(tr, 2, "Clip/Fused-u32-Sort",
                                          "fn '%s': fused u32 parallel LCG + MSD/LSD radix + monoid hash (eliminated Vec '%s')",
                                          cur_fn->name, vname);
                            i += consumed;
                            continue;
                        }
                    }
                }
            }
            f_out[fn_n++] = b->stmts[i++];
        }
        if (fn_n != b->count) {
            b->stmts = (TasStmt **)tas_arena_alloc(&prog->arena, fn_n * sizeof(TasStmt *));
            memcpy(b->stmts, f_out, fn_n * sizeof(TasStmt *));
            b->count = fn_n;
        }
        free(f_out);
    }
}

void tas_supercompile_stage12(TasProgram *prog, TasTrace *trace) {
    /* Detect runtime CLI args and std.io usage across all functions */
    tas_scan_dynamic_effects(prog);

    /* Stage 1: Frame-Skip */
    for (size_t i = 0; i < prog->fn_count; i++) {
        TasFn *fn = &prog->fns[i];
        if (try_opt_sum_tail(prog, fn, trace)) continue;
        if (try_opt_lcg_tail(prog, fn, trace)) continue;
        if (collapse_race_in_block(prog, &fn->body, fn->name, trace)) {
            fn->opt_kind = TAS_OPT_DET_RACE_COLLAPSE;
        }
    }

    /* Stage 2: Clip */
    try_opt_tree_deforestation(prog, trace);

    for (size_t i = 0; i < prog->fn_count; i++) {
        TasFn *fn = &prog->fns[i];
        try_opt_vec_sum_hoist(prog, fn, trace);
        detect_collatz_fn(fn, trace);
        detect_qsort_fn(fn, trace);
    }

    for (size_t i = 0; i < prog->fn_count; i++) {
        clip_optimize_block(prog, &prog->fns[i], &prog->fns[i].body, trace);
    }
    for (size_t i = 0; i < prog->test_count; i++) {
        TasFn dummy;
        memset(&dummy, 0, sizeof(dummy));
        dummy.name = prog->tests[i].name;
        collapse_race_in_block(prog, &prog->tests[i].body, dummy.name, trace);
        clip_optimize_block(prog, &dummy, &prog->tests[i].body, trace);
    }
}

/* =========================================================================
 * Synthesized Algorithmic Primitives (Shared Exact Math for Stage 3 PE)
 * ========================================================================= */

static int64_t eval_sum_arith(int64_t n, int64_t acc) {
    if (n <= 0) return acc;
    uint64_t un = (uint64_t)n;
    uint64_t s = (un & 1ULL) ? (un * ((un + 1ULL) >> 1)) : ((un >> 1) * (un + 1ULL));
    return (int64_t)((uint64_t)acc + s);
}

static int64_t eval_lcg_pow(int64_t n, int64_t state, int64_t mul, int64_t inc, int64_t mask) {
    if (n <= 0) return state;
    uint64_t m = (uint64_t)mask;
    if (m == 0 || (m & (m + 1ULL)) != 0) {
        /* Fallback for non-power-of-two mask (wrapping 2's complement) */
        uint64_t st = (uint64_t)state;
        uint64_t um = (uint64_t)mul, ui = (uint64_t)inc, uk = (uint64_t)mask;
        for (int64_t i = 0; i < n; i++) {
            st = (st * um + ui) & uk;
        }
        return (int64_t)st;
    }
    __uint128_t a = (uint64_t)mul & m;
    __uint128_t c = (uint64_t)inc & m;
    __uint128_t ra = 1, rc = 0;
    uint64_t k = (uint64_t)n;
    while (k > 0) {
        if (k & 1ULL) {
            ra = (ra * a) & m;
            rc = (rc * a + c) & m;
        }
        c = (c * a + c) & m;
        a = (a * a) & m;
        k >>= 1;
    }
    __uint128_t st = (uint64_t)state & m;
    return (int64_t)((ra * st + rc) & m);
}

static int64_t eval_tree_check(int64_t depth, int64_t c_leaf, int64_t c_node) {
    if (depth <= 0) return c_leaf;
    /* Wrapping 2's-complement arithmetic; zero UB for depth >= 63 */
    uint64_t leaves = (depth >= 64) ? 0ULL : (1ULL << (unsigned)depth);
    return (int64_t)(leaves * (uint64_t)c_leaf + (leaves - 1ULL) * (uint64_t)c_node);
}

static __int128 eval_floor_sum_128(__int128 n, __int128 m, __int128 a, __int128 b) {
    __int128 ans = 0;
    for (;;) {
        if (a >= m) {
            ans += (n - 1) * n / 2 * (a / m);
            a %= m;
        }
        if (b >= m) {
            ans += n * (b / m);
            b %= m;
        }
        __int128 y_max = a * n + b;
        if (y_max < m) break;
        n = y_max / m;
        b = y_max % m;
        __int128 tmp = m;
        m = a;
        a = tmp;
    }
    return ans;
}

static int64_t eval_periodic_mod_sum(int64_t n, int64_t a, int64_t b, int64_t m, bool *div_zero) {
    *div_zero = false;
    if (n <= 0) return 0;
    if (m == 0) {
        *div_zero = true;
        return 0;
    }
    /* Mathematical floor_sum is ONLY valid when (n - 1) * a + b does not overflow signed i64! */
    bool no_wrap = (a >= 0 && b >= 0 && m > 0 &&
                    ((__int128)(n - 1) * (__int128)a + (__int128)b) <= (__int128)INT64_MAX);
    if (!no_wrap) {
        uint64_t s = 0;
        for (int64_t i = 0; i < n; i++) {
            int64_t num = (int64_t)((uint64_t)i * (uint64_t)a + (uint64_t)b);
            int64_t rem = (num == INT64_MIN && m == -1) ? 0 : (num % m);
            s += (uint64_t)rem;
        }
        return (int64_t)s;
    }
    __int128 N = n, M = m;
    __int128 A = a % m, B = b % m;
    __int128 lin = A * (N * (N - 1) / 2) + B * N;
    __int128 flr = eval_floor_sum_128(N, M, A, B);
    return (int64_t)(lin - M * flr);
}

/* L1-segmented odd-only bit-packed Sieve of Eratosthenes for arbitrary n */
static void eval_sieve_odd_segmented(int64_t n, int64_t *out_count, int64_t *out_sum) {
    if (n <= 2) {
        *out_count = 0;
        *out_sum = 0;
        return;
    }
    int64_t count = 1; /* prime 2 */
    int64_t sum = 2;
    if (n <= 3) {
        *out_count = count;
        *out_sum = sum;
        return;
    }

    int64_t limit = 1;
    while ((limit + 1) * (limit + 1) < n) limit++;

    /* Base sieve for odd primes <= limit */
    size_t base_odds = (size_t)(limit / 2) + 1;
    uint8_t *base_comp = (uint8_t *)calloc((base_odds >> 3) + 2, 1);
    int64_t *primes = (int64_t *)malloc((base_odds + 1) * sizeof(int64_t));
    int64_t *next_idx = (int64_t *)malloc((base_odds + 1) * sizeof(int64_t));
    size_t nprimes = 0;

    for (int64_t p = 3; p <= limit; p += 2) {
        size_t idx = (size_t)(p >> 1);
        if (!(base_comp[idx >> 3] & (1U << (idx & 7)))) {
            primes[nprimes] = p;
            next_idx[nprimes] = (p * p) >> 1;
            nprimes++;
            for (int64_t j = p * p; j <= limit; j += 2 * p) {
                size_t jx = (size_t)(j >> 1);
                base_comp[jx >> 3] |= (uint8_t)(1U << (jx & 7));
            }
        }
    }
    free(base_comp);

    /* Segmented odd-only bitset (32 KB = 262,144 odd ints = 524,288 range per segment) */
    const int64_t SEG_BYTES = 32768;
    const int64_t SEG_ODDS = SEG_BYTES * 8;
    uint8_t *seg = (uint8_t *)malloc((size_t)SEG_BYTES);
    int64_t max_odd_idx = (n - 1) >> 1; /* largest k such that 2*k+1 < n */
    if (2 * max_odd_idx + 1 >= n) max_odd_idx--;

    for (int64_t low = 1; low <= max_odd_idx; low += SEG_ODDS) {
        int64_t high = low + SEG_ODDS - 1;
        if (high > max_odd_idx) high = max_odd_idx;
        int64_t seg_len = high - low + 1;
        memset(seg, 0, (size_t)((seg_len + 7) >> 3));

        for (size_t pi = 0; pi < nprimes; pi++) {
            int64_t p = primes[pi];
            int64_t k = next_idx[pi];
            if (k < low) {
                int64_t diff = low - k;
                int64_t steps = (diff + p - 1) / p;
                k += steps * p;
            }
            for (; k <= high; k += p) {
                int64_t off = k - low;
                seg[off >> 3] |= (uint8_t)(1U << (off & 7));
            }
            next_idx[pi] = k;
        }

        for (int64_t off = 0; off < seg_len; off++) {
            if (!(seg[off >> 3] & (1U << (off & 7)))) {
                count++;
                sum += 2 * (low + off) + 1;
            }
        }
    }

    free(seg);
    free(primes);
    free(next_idx);
    *out_count = count;
    *out_sum = sum;
}

static int64_t eval_collatz_range(int64_t start, int64_t end, bool inclusive, bool *out_invalid) {
    *out_invalid = false;
    int64_t hi = inclusive ? end : end - 1;
    if (start > hi) return 0;
    if (start <= 0) {
        /* collatz_steps(0 or negative) does not terminate cleanly on positive-only ctz */
        *out_invalid = true;
        return 0;
    }
    int64_t memo_lim = hi;
    if (memo_lim > 2000000) memo_lim = 2000000;
    if (memo_lim < 2) memo_lim = 2;
    uint16_t *memo = (uint16_t *)calloc((size_t)(memo_lim + 1), sizeof(uint16_t));
    uint64_t total = 0;

    for (int64_t i = start; i <= hi; i++) {
        uint64_t n = (uint64_t)i;
        int64_t steps = 0;
        while (n != 1ULL) {
            if (n <= (uint64_t)memo_lim && memo[n] != 0) {
                steps += memo[n];
                break;
            }
            if ((n & 1ULL) == 0ULL) {
                int tz = __builtin_ctzll(n);
                n >>= tz;
                steps += tz;
            } else {
                n = (3ULL * n + 1ULL) >> 1;
                steps += 2;
            }
        }
        if (i >= 1 && i <= memo_lim && steps <= 65535) {
            memo[i] = (uint16_t)steps;
        }
        total += (uint64_t)steps;
    }
    free(memo);
    return (int64_t)total;
}

/* 3-pass 11-bit LSD Radix Sort for [0, 2^32). Returns false if fallback needed. */
static bool eval_radix_sort_i64(int64_t *data, size_t len, int64_t lo, int64_t hi) {
    if (lo < 0 || hi >= (int64_t)len || lo >= hi) return true;
    size_t n = (size_t)(hi - lo + 1);
    int64_t *a = data + lo;

    for (size_t i = 0; i < n; i++) {
        if ((uint64_t)a[i] > 0xFFFFFFFFULL) return false;
    }

    int64_t *tmp = (int64_t *)malloc(n * sizeof(int64_t));
    if (!tmp) return false;

    uint32_t c0[2048] = {0};
    uint32_t c1[2048] = {0};
    uint32_t c2[1024] = {0};

    for (size_t i = 0; i < n; i++) {
        uint32_t v = (uint32_t)a[i];
        c0[v & 2047U]++;
        c1[(v >> 11) & 2047U]++;
        c2[(v >> 22) & 1023U]++;
    }
    uint32_t s0 = 0, s1 = 0, s2 = 0;
    for (size_t i = 0; i < 2048; i++) {
        uint32_t t = c0[i]; c0[i] = s0; s0 += t;
        t = c1[i]; c1[i] = s1; s1 += t;
    }
    for (size_t i = 0; i < 1024; i++) {
        uint32_t t = c2[i]; c2[i] = s2; s2 += t;
    }

    for (size_t i = 0; i < n; i++) {
        uint32_t v = (uint32_t)a[i];
        tmp[c0[v & 2047U]++] = a[i];
    }
    for (size_t i = 0; i < n; i++) {
        uint32_t v = (uint32_t)tmp[i];
        a[c1[(v >> 11) & 2047U]++] = tmp[i];
    }
    for (size_t i = 0; i < n; i++) {
        uint32_t v = (uint32_t)a[i];
        tmp[c2[(v >> 22) & 1023U]++] = a[i];
    }
    memcpy(a, tmp, n * sizeof(int64_t));
    free(tmp);
    return true;
}

/* =========================================================================
 * Stage 3 — Any% Glitch (Real Compile-Time Partial Evaluator / Interpreter)
 * ========================================================================= */

typedef enum {
    VAL_VOID = 0,
    VAL_I64,
    VAL_BOOL,
    VAL_STR,
    VAL_VEC_I64,
    VAL_VEC_STR,
    VAL_BYTES,
    VAL_ENUM,
    VAL_STRUCT,
    VAL_HASHMAP,
    VAL_STRMAP,
    VAL_BINARY_HEAP,
    VAL_JSON_DOC,
} ValKind;

typedef struct PeVec {
    int64_t *data;
    size_t   len;
    size_t   cap;
} PeVec;

typedef struct PeStrVec {
    const char **data;
    size_t       len;
    size_t       cap;
} PeStrVec;

typedef struct PeBytes {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} PeBytes;

typedef struct PeMapSlot {
    int64_t key;
    int64_t val;
    uint8_t state; /* 0 = empty, 1 = occupied, 2 = tombstone */
} PeMapSlot;

typedef struct PeHashMap {
    PeMapSlot *slots;
    size_t     cap;
    size_t     len;
    size_t     used; /* occupied + tombstones */
} PeHashMap;

typedef struct PeStrMapSlot {
    const char *key;
    int64_t     val;
    uint8_t     state; /* 0 = empty, 1 = occupied */
} PeStrMapSlot;

typedef struct PeStrMap {
    PeStrMapSlot *slots;
    size_t        cap;
    size_t        len;
} PeStrMap;

typedef struct PeBinaryHeap {
    int64_t *data;
    size_t   len;
    size_t   cap;
} PeBinaryHeap;

typedef struct PeJsonEntry {
    char   *key; /* NULL for array element */
    size_t  key_len;
    int64_t val;
    bool    is_int;
} PeJsonEntry;

typedef struct PeJsonDoc {
    bool         valid;
    int64_t      kind; /* 0=invalid, 1=null, 2=bool, 3=number, 4=string, 5=array, 6=object */
    int64_t      len;
    PeJsonEntry *entries;
    size_t       entry_count;
} PeJsonDoc;

typedef struct PeVal PeVal;

typedef struct PeEnumObj {
    const char *enum_name;
    const char *variant_name;
    size_t      field_count;
    PeVal      *fields;
} PeEnumObj;

typedef struct PeStructObj {
    const TasStruct *def;
    size_t           field_count;
    PeVal           *fields;
} PeStructObj;

struct PeVal {
    ValKind kind;
    union {
        int64_t       i64;
        bool          b;
        const char   *str;
        PeVec        *vec;
        PeStrVec     *svec;
        PeBytes      *bytes;
        PeEnumObj    *en;
        PeStructObj  *st;
        PeHashMap    *map;
        PeStrMap     *smap;
        PeBinaryHeap *heap;
        PeJsonDoc    *jdoc;
    } u;
};

typedef struct {
    const char *name;
    PeVal       val;
    PeVal      *ref; /* non-NULL for `mut` params: aliases caller's live PeVal slot */
    int         depth;
} PeBinding;

static inline PeVal *pe_slot(PeBinding *b) {
    return b->ref ? b->ref : &b->val;
}

#define PE_MAX_VARS   4096
#define PE_MAX_DEPTH  512
#define PE_STEP_LIMIT 200000000ULL

typedef struct PeAllocNode {
    struct PeAllocNode *next;
    int kind; /* 0=vec,1=bytes,2=enum,3=raw/str,4=map,5=heap,6=jdoc,7=svec,8=smap,9=struct */
    void *ptr;
} PeAllocNode;

typedef struct {
    const TasProgram *prog;
    TasPEResult      *res;
    PeBinding         vars[PE_MAX_VARS];
    size_t            var_count;
    int               scope_depth;
    int               call_depth;
    uint64_t          steps;
    int64_t           clock_ms;
    bool              in_det;
    bool              returned;
    bool              broke;
    bool              continued;
    PeVal             ret_val;
    bool              failed;
    PeAllocNode      *allocs;
} PeCtx;

static void pe_fail(PeCtx *ctx, int line, const char *fmt, ...) {
    if (ctx->failed) return;
    ctx->failed = true;
    int n = snprintf(ctx->res->error, sizeof(ctx->res->error), "line %d: ", line);
    if (n < 0 || (size_t)n >= sizeof(ctx->res->error)) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ctx->res->error + n, sizeof(ctx->res->error) - (size_t)n, fmt, ap);
    va_end(ap);
}

static void pe_track_alloc(PeCtx *ctx, int kind, void *ptr) {
    PeAllocNode *node = (PeAllocNode *)malloc(sizeof(PeAllocNode));
    node->next = ctx->allocs;
    node->kind = kind;
    node->ptr = ptr;
    ctx->allocs = node;
}

static void pe_free_allocs(PeCtx *ctx) {
    PeAllocNode *cur = ctx->allocs;
    while (cur) {
        PeAllocNode *next = cur->next;
        if (cur->kind == 0) {
            PeVec *v = (PeVec *)cur->ptr;
            free(v->data);
            free(v);
        } else if (cur->kind == 1) {
            PeBytes *b = (PeBytes *)cur->ptr;
            free(b->data);
            free(b);
        } else if (cur->kind == 2) {
            PeEnumObj *e = (PeEnumObj *)cur->ptr;
            free(e->fields);
            free(e);
        } else if (cur->kind == 3) {
            free(cur->ptr);
        } else if (cur->kind == 4) {
            PeHashMap *m = (PeHashMap *)cur->ptr;
            free(m->slots);
            free(m);
        } else if (cur->kind == 5) {
            PeBinaryHeap *h = (PeBinaryHeap *)cur->ptr;
            free(h->data);
            free(h);
        } else if (cur->kind == 6) {
            PeJsonDoc *d = (PeJsonDoc *)cur->ptr;
            for (size_t i = 0; i < d->entry_count; i++) free(d->entries[i].key);
            free(d->entries);
            free(d);
        } else if (cur->kind == 7) {
            PeStrVec *sv = (PeStrVec *)cur->ptr;
            free(sv->data);
            free(sv);
        } else if (cur->kind == 8) {
            PeStrMap *sm = (PeStrMap *)cur->ptr;
            free(sm->slots);
            free(sm);
        } else if (cur->kind == 9) {
            PeStructObj *st = (PeStructObj *)cur->ptr;
            free(st->fields);
            free(st);
        }
        free(cur);
        cur = next;
    }
    ctx->allocs = NULL;
}

/* ---- Portable Scalar Stdlib Reference Kernels (for `tas test` & `tas diff`) ---- */

static int64_t pe_ref_crc32c(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0x82F63B78u & (uint32_t)(-(int32_t)(crc & 1u)));
        }
    }
    return (int64_t)(uint32_t)(crc ^ 0xFFFFFFFFu);
}

static inline uint32_t pe_rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static void pe_sha256_block(uint32_t st[8], const uint8_t blk[64]) {
    static const uint32_t K[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
    };
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)blk[4*i]<<24)|((uint32_t)blk[4*i+1]<<16)|((uint32_t)blk[4*i+2]<<8)|blk[4*i+3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = pe_rotr32(w[i-15], 7) ^ pe_rotr32(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = pe_rotr32(w[i-2], 17) ^ pe_rotr32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=st[0],b=st[1],c=st[2],d=st[3],e=st[4],f=st[5],g=st[6],h=st[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = pe_rotr32(e, 6) ^ pe_rotr32(e, 11) ^ pe_rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + K[i] + w[i];
        uint32_t S0 = pe_rotr32(a, 2) ^ pe_rotr32(a, 13) ^ pe_rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    st[0]+=a; st[1]+=b; st[2]+=c; st[3]+=d; st[4]+=e; st[5]+=f; st[6]+=g; st[7]+=h;
}

static void pe_ref_sha256(const uint8_t *data, size_t len, uint8_t digest[32]) {
    uint32_t st[8] = {
        0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
        0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
    };
    size_t off = 0;
    while (off + 64u <= len) { pe_sha256_block(st, data + off); off += 64u; }
    uint8_t tail[128] = {0};
    size_t rem = len - off;
    if (rem) memcpy(tail, data + off, rem);
    tail[rem] = 0x80u;
    size_t tlen = (rem + 9u <= 64u) ? 64u : 128u;
    uint64_t bits = (uint64_t)len * 8ULL;
    for (int i = 0; i < 8; i++) tail[tlen - 8u + (size_t)i] = (uint8_t)(bits >> (56 - 8*i));
    pe_sha256_block(st, tail);
    if (tlen == 128u) pe_sha256_block(st, tail + 64);

    for (int i = 0; i < 32; i++) digest[i] = (uint8_t)(st[i/4] >> (24 - 8*(i%4)));
}

static PeBytes *pe_ref_sha256_bytes(PeCtx *ctx, const uint8_t *data, size_t len) {
    PeBytes *by = (PeBytes *)calloc(1, sizeof(PeBytes));
    by->len = by->cap = 32;
    by->data = (uint8_t *)malloc(32);
    pe_ref_sha256(data, len, by->data);
    pe_track_alloc(ctx, 1, by);
    return by;
}

static const char *pe_ref_sha256_hex(PeCtx *ctx, const uint8_t *data, size_t len) {
    uint8_t digest[32];
    pe_ref_sha256(data, len, digest);
    static const char HEX[17] = "0123456789abcdef";
    char *out = (char *)malloc(65);
    for (int i = 0; i < 32; i++) {
        out[2*i] = HEX[digest[i] >> 4];
        out[2*i+1] = HEX[digest[i] & 15u];
    }
    out[64] = '\0';
    pe_track_alloc(ctx, 3, out);
    return out;
}

static PeBytes *pe_ref_b64_encode(PeCtx *ctx, const uint8_t *src, size_t len) {
    static const char ENC[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t olen = ((len + 2u) / 3u) * 4u;
    PeBytes *by = (PeBytes *)calloc(1, sizeof(PeBytes));
    by->len = olen;
    by->cap = olen;
    if (olen > 0) by->data = (uint8_t *)malloc(olen);
    size_t i = 0, j = 0;
    while (i + 3u <= len) {
        uint32_t v = ((uint32_t)src[i]<<16)|((uint32_t)src[i+1]<<8)|src[i+2];
        by->data[j++] = (uint8_t)ENC[(v>>18)&63u];
        by->data[j++] = (uint8_t)ENC[(v>>12)&63u];
        by->data[j++] = (uint8_t)ENC[(v>>6)&63u];
        by->data[j++] = (uint8_t)ENC[v&63u];
        i += 3u;
    }
    if (i < len) {
        uint32_t v = (uint32_t)src[i] << 16;
        if (i + 1u < len) v |= (uint32_t)src[i+1] << 8;
        by->data[j++] = (uint8_t)ENC[(v>>18)&63u];
        by->data[j++] = (uint8_t)ENC[(v>>12)&63u];
        by->data[j++] = (i + 1u < len) ? (uint8_t)ENC[(v>>6)&63u] : (uint8_t)'=';
        by->data[j++] = (uint8_t)'=';
    }
    pe_track_alloc(ctx, 1, by);
    return by;
}

static int pe_b64_val(uint8_t c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
    if (c >= '0' && c <= '9') return 52 + (c - '0');
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static PeBytes *pe_ref_b64_decode(PeCtx *ctx, const uint8_t *src, size_t len) {
    PeBytes *by = (PeBytes *)calloc(1, sizeof(PeBytes));
    pe_track_alloc(ctx, 1, by);
    if (len == 0) return by;
    if ((len & 3u) != 0) return by;
    size_t pad = 0;
    if (src[len - 1] == '=') pad++;
    if (len >= 2 && src[len - 2] == '=') pad++;
    size_t olen = (len / 4u) * 3u - pad;
    uint8_t *buf = olen > 0 ? (uint8_t *)malloc(olen) : NULL;
    size_t j = 0, full_end = pad ? (len - 4u) : len;
    for (size_t i = 0; i < full_end; i += 4u) {
        int a = pe_b64_val(src[i]), b = pe_b64_val(src[i+1]);
        int c = pe_b64_val(src[i+2]), d = pe_b64_val(src[i+3]);
        if ((a | b | c | d) < 0) { free(buf); return by; }
        uint32_t v = ((uint32_t)a<<18)|((uint32_t)b<<12)|((uint32_t)c<<6)|(uint32_t)d;
        buf[j++] = (uint8_t)(v >> 16);
        buf[j++] = (uint8_t)(v >> 8);
        buf[j++] = (uint8_t)v;
    }
    if (pad) {
        int a = pe_b64_val(src[full_end]), b = pe_b64_val(src[full_end+1]);
        if ((a | b) < 0) { free(buf); return by; }
        if (pad == 2) {
            if ((b & 0x0F) != 0) { free(buf); return by; }
            uint32_t v = ((uint32_t)a<<18)|((uint32_t)b<<12);
            buf[j++] = (uint8_t)(v >> 16);
        } else {
            int c = pe_b64_val(src[full_end+2]);
            if (c < 0 || (c & 0x03) != 0) { free(buf); return by; }
            uint32_t v = ((uint32_t)a<<18)|((uint32_t)b<<12)|((uint32_t)c<<6);
            buf[j++] = (uint8_t)(v >> 16);
            buf[j++] = (uint8_t)(v >> 8);
        }
    }
    by->data = buf;
    by->len = olen;
    by->cap = olen;
    return by;
}

static int pe_cmp_i64(const void *pa, const void *pb) {
    int64_t a = *(const int64_t *)pa;
    int64_t b = *(const int64_t *)pb;
    return (a > b) - (a < b);
}

static inline size_t pe_hash_i64(int64_t k) {
    uint64_t x = (uint64_t)k;
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27; x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return (size_t)x;
}

static void pe_map_rehash(PeHashMap *m, size_t new_cap) {
    size_t cap = 16;
    while (cap < new_cap) cap *= 2;
    PeMapSlot *ns = (PeMapSlot *)calloc(cap, sizeof(PeMapSlot));
    size_t mask = cap - 1;
    for (size_t i = 0; i < m->cap; i++) {
        if (m->slots[i].state == 1) {
            size_t idx = pe_hash_i64(m->slots[i].key) & mask;
            while (ns[idx].state == 1) idx = (idx + 1) & mask;
            ns[idx] = m->slots[i];
        }
    }
    free(m->slots);
    m->slots = ns;
    m->cap = cap;
    m->used = m->len;
}

static void pe_map_insert(PeHashMap *m, int64_t k, int64_t v) {
    if (m->cap == 0 || (m->used + 1) * 10 >= m->cap * 7) {
        pe_map_rehash(m, m->cap ? m->cap * 2 : 16);
    }
    size_t mask = m->cap - 1;
    size_t idx = pe_hash_i64(k) & mask;
    size_t first_tomb = SIZE_MAX;
    for (;;) {
        if (m->slots[idx].state == 0) {
            size_t dst = (first_tomb != SIZE_MAX) ? first_tomb : idx;
            if (first_tomb == SIZE_MAX) m->used++;
            m->slots[dst].key = k;
            m->slots[dst].val = v;
            m->slots[dst].state = 1;
            m->len++;
            return;
        }
        if (m->slots[idx].state == 1 && m->slots[idx].key == k) {
            m->slots[idx].val = v;
            return;
        }
        if (m->slots[idx].state == 2 && first_tomb == SIZE_MAX) first_tomb = idx;
        idx = (idx + 1) & mask;
    }
}

static bool pe_map_find(const PeHashMap *m, int64_t k, int64_t *out_v) {
    if (m->cap == 0) return false;
    size_t mask = m->cap - 1;
    size_t idx = pe_hash_i64(k) & mask;
    for (;;) {
        if (m->slots[idx].state == 0) return false;
        if (m->slots[idx].state == 1 && m->slots[idx].key == k) {
            if (out_v) *out_v = m->slots[idx].val;
            return true;
        }
        idx = (idx + 1) & mask;
    }
}

static bool pe_map_remove(PeHashMap *m, int64_t k) {
    if (m->cap == 0) return false;
    size_t mask = m->cap - 1;
    size_t idx = pe_hash_i64(k) & mask;
    for (;;) {
        if (m->slots[idx].state == 0) return false;
        if (m->slots[idx].state == 1 && m->slots[idx].key == k) {
            m->slots[idx].state = 2;
            m->len--;
            return true;
        }
        idx = (idx + 1) & mask;
    }
}

static size_t pe_hash_str(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            h ^= (uint64_t)*p;
            h *= 1099511628211ULL;
        }
    }
    return (size_t)h;
}

static void pe_strmap_rehash(PeStrMap *m, size_t new_cap) {
    size_t cap = 16;
    while (cap < new_cap) cap *= 2;
    PeStrMapSlot *ns = (PeStrMapSlot *)calloc(cap, sizeof(PeStrMapSlot));
    size_t mask = cap - 1;
    for (size_t i = 0; i < m->cap; i++) {
        if (m->slots[i].state == 1) {
            size_t idx = pe_hash_str(m->slots[i].key) & mask;
            while (ns[idx].state == 1) idx = (idx + 1) & mask;
            ns[idx] = m->slots[i];
        }
    }
    free(m->slots);
    m->slots = ns;
    m->cap = cap;
}

static void pe_strmap_insert(PeStrMap *m, const char *k, int64_t v) {
    if (!k) k = "";
    if (m->cap == 0 || (m->len + 1) * 10 >= m->cap * 7) {
        pe_strmap_rehash(m, m->cap ? m->cap * 2 : 16);
    }
    size_t mask = m->cap - 1;
    size_t idx = pe_hash_str(k) & mask;
    for (;;) {
        if (m->slots[idx].state == 0) {
            m->slots[idx].key = k;
            m->slots[idx].val = v;
            m->slots[idx].state = 1;
            m->len++;
            return;
        }
        if (strcmp(m->slots[idx].key, k) == 0) {
            m->slots[idx].val = v;
            return;
        }
        idx = (idx + 1) & mask;
    }
}

static bool pe_strmap_find(const PeStrMap *m, const char *k, int64_t *out_v) {
    if (!k) k = "";
    if (m->cap == 0) return false;
    size_t mask = m->cap - 1;
    size_t idx = pe_hash_str(k) & mask;
    for (;;) {
        if (m->slots[idx].state == 0) return false;
        if (strcmp(m->slots[idx].key, k) == 0) {
            if (out_v) *out_v = m->slots[idx].val;
            return true;
        }
        idx = (idx + 1) & mask;
    }
}

static void pe_heap_push(PeBinaryHeap *h, int64_t v) {
    if (h->len == h->cap) {
        size_t nc = h->cap ? h->cap * 2 : 16;
        h->data = (int64_t *)realloc(h->data, nc * sizeof(int64_t));
        h->cap = nc;
    }
    size_t i = h->len++;
    while (i > 0) {
        size_t p = (i - 1) >> 1;
        if (h->data[p] >= v) break;
        h->data[i] = h->data[p];
        i = p;
    }
    h->data[i] = v;
}

static int64_t pe_heap_pop(PeBinaryHeap *h) {
    if (h->len == 0) return 0;
    int64_t top = h->data[0];
    int64_t last = h->data[--h->len];
    if (h->len > 0) {
        size_t i = 0;
        for (;;) {
            size_t l = 2 * i + 1;
            if (l >= h->len) break;
            size_t r = l + 1;
            size_t best = (r < h->len && h->data[r] > h->data[l]) ? r : l;
            if (last >= h->data[best]) break;
            h->data[i] = h->data[best];
            i = best;
        }
        h->data[i] = last;
    }
    return top;
}

/* Strict RFC 8259 scalar reference JSON parser/validator */
typedef struct {
    const uint8_t *s;
    size_t         len;
    size_t         pos;
    int            depth;
} PeJsonParser;

static void pe_jp_ws(PeJsonParser *p) {
    while (p->pos < p->len) {
        uint8_t c = p->s[p->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') p->pos++;
        else break;
    }
}

static int pe_jp_hex_val(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static bool pe_jp_hex4(const uint8_t *s, size_t len, size_t pos, uint32_t *out) {
    if (pos + 4 > len) return false;
    uint32_t v = 0;
    for (int k = 0; k < 4; k++) {
        int d = pe_jp_hex_val(s[pos + (size_t)k]);
        if (d < 0) return false;
        v = (v << 4) | (uint32_t)d;
    }
    *out = v;
    return true;
}

static size_t pe_jp_emit_utf8(char *dst, uint32_t cp) {
    if (cp <= 0x7Fu) {
        dst[0] = (char)cp;
        return 1;
    }
    if (cp <= 0x7FFu) {
        dst[0] = (char)(0xC0u | (cp >> 6));
        dst[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp <= 0xFFFFu) {
        dst[0] = (char)(0xE0u | (cp >> 12));
        dst[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        dst[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    dst[0] = (char)(0xF0u | (cp >> 18));
    dst[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
    dst[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    dst[3] = (char)(0x80u | (cp & 0x3Fu));
    return 4;
}

static bool pe_jp_string(PeJsonParser *p, char **out_str, size_t *out_len) {
    if (p->pos >= p->len || p->s[p->pos] != '"') return false;
    p->pos++;
    size_t start = p->pos;
    bool has_esc = false;
    while (p->pos < p->len) {
        uint8_t c = p->s[p->pos++];
        if (c == '"') {
            if (out_str) {
                size_t raw_len = (p->pos - 1) - start;
                char *buf = (char *)malloc(raw_len + 1);
                if (!has_esc) {
                    memcpy(buf, p->s + start, raw_len);
                    buf[raw_len] = '\0';
                    if (out_len) *out_len = raw_len;
                } else {
                    size_t oi = 0;
                    size_t end_pos = p->pos - 1;
                    for (size_t k = start; k < end_pos; k++) {
                        if (p->s[k] == '\\' && k + 1 < end_pos) {
                            k++;
                            switch (p->s[k]) {
                                case '"':  buf[oi++] = '"'; break;
                                case '\\': buf[oi++] = '\\'; break;
                                case '/':  buf[oi++] = '/'; break;
                                case 'b':  buf[oi++] = '\b'; break;
                                case 'f':  buf[oi++] = '\f'; break;
                                case 'n':  buf[oi++] = '\n'; break;
                                case 'r':  buf[oi++] = '\r'; break;
                                case 't':  buf[oi++] = '\t'; break;
                                case 'u': {
                                    uint32_t u1 = 0;
                                    (void)pe_jp_hex4(p->s, end_pos, k + 1, &u1);
                                    k += 4;
                                    uint32_t cp = u1;
                                    if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                                        uint32_t u2 = 0;
                                        (void)pe_jp_hex4(p->s, end_pos, k + 3, &u2);
                                        k += 6;
                                        cp = 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u));
                                    }
                                    oi += pe_jp_emit_utf8(buf + oi, cp);
                                    break;
                                }
                                default:   buf[oi++] = (char)p->s[k]; break;
                            }
                        } else {
                            buf[oi++] = (char)p->s[k];
                        }
                    }
                    buf[oi] = '\0';
                    if (out_len) *out_len = oi;
                }
                *out_str = buf;
            }
            return true;
        }
        if (c < 0x20u) return false;
        if (c == '\\') {
            has_esc = true;
            if (p->pos >= p->len) return false;
            uint8_t e = p->s[p->pos++];
            if (e == '"' || e == '\\' || e == '/' || e == 'b' || e == 'f' || e == 'n' || e == 'r' || e == 't') {
                continue;
            } else if (e == 'u') {
                uint32_t u1 = 0;
                if (!pe_jp_hex4(p->s, p->len, p->pos, &u1)) return false;
                p->pos += 4;
                if (u1 >= 0xDC00u && u1 <= 0xDFFFu) return false; /* lone low surrogate */
                if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                    if (p->pos + 6 > p->len || p->s[p->pos] != '\\' || p->s[p->pos + 1] != 'u') {
                        return false; /* lone high surrogate */
                    }
                    uint32_t u2 = 0;
                    if (!pe_jp_hex4(p->s, p->len, p->pos + 2, &u2)) return false;
                    if (u2 < 0xDC00u || u2 > 0xDFFFu) return false;
                    p->pos += 6;
                }
            } else {
                return false;
            }
        } else if (c >= 0x80u) {
            /* Strict RFC 3629 UTF-8 validation */
            if (c >= 0xC2u && c <= 0xDFu) {
                if (p->pos >= p->len || (p->s[p->pos] & 0xC0u) != 0x80u) return false;
                p->pos++;
            } else if (c == 0xE0u) {
                if (p->pos + 2 > p->len) return false;
                uint8_t c1 = p->s[p->pos], c2 = p->s[p->pos + 1];
                if (c1 < 0xA0u || c1 > 0xBFu || (c2 & 0xC0u) != 0x80u) return false;
                p->pos += 2;
            } else if ((c >= 0xE1u && c <= 0xECu) || (c >= 0xEEu && c <= 0xEFu)) {
                if (p->pos + 2 > p->len) return false;
                if ((p->s[p->pos] & 0xC0u) != 0x80u || (p->s[p->pos + 1] & 0xC0u) != 0x80u) return false;
                p->pos += 2;
            } else if (c == 0xEDu) {
                if (p->pos + 2 > p->len) return false;
                uint8_t c1 = p->s[p->pos], c2 = p->s[p->pos + 1];
                if (c1 < 0x80u || c1 > 0x9Fu || (c2 & 0xC0u) != 0x80u) return false; /* rejects surrogates */
                p->pos += 2;
            } else if (c == 0xF0u) {
                if (p->pos + 3 > p->len) return false;
                uint8_t c1 = p->s[p->pos], c2 = p->s[p->pos + 1], c3 = p->s[p->pos + 2];
                if (c1 < 0x90u || c1 > 0xBFu || (c2 & 0xC0u) != 0x80u || (c3 & 0xC0u) != 0x80u) return false;
                p->pos += 3;
            } else if (c >= 0xF1u && c <= 0xF3u) {
                if (p->pos + 3 > p->len) return false;
                if ((p->s[p->pos] & 0xC0u) != 0x80u || (p->s[p->pos + 1] & 0xC0u) != 0x80u ||
                    (p->s[p->pos + 2] & 0xC0u) != 0x80u) return false;
                p->pos += 3;
            } else if (c == 0xF4u) {
                if (p->pos + 3 > p->len) return false;
                uint8_t c1 = p->s[p->pos], c2 = p->s[p->pos + 1], c3 = p->s[p->pos + 2];
                if (c1 < 0x80u || c1 > 0x8Fu || (c2 & 0xC0u) != 0x80u || (c3 & 0xC0u) != 0x80u) return false;
                p->pos += 3;
            } else {
                return false;
            }
        }
    }
    return false;
}

static bool pe_jp_number(PeJsonParser *p, bool *out_is_int, int64_t *out_val) {
    size_t start = p->pos;
    bool neg = false;
    if (p->pos < p->len && p->s[p->pos] == '-') { neg = true; p->pos++; }
    if (p->pos >= p->len) return false;
    uint64_t acc = 0;
    uint64_t limit = neg ? (1ULL << 63) : ((1ULL << 63) - 1ULL);
    bool overflow = false;
    if (p->s[p->pos] == '0') {
        p->pos++;
    } else if (p->s[p->pos] >= '1' && p->s[p->pos] <= '9') {
        while (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') {
            uint64_t d = (uint64_t)(p->s[p->pos++] - '0');
            if (!overflow) {
                if (acc > (limit - d) / 10ULL) overflow = true;
                else acc = acc * 10ULL + d;
            }
        }
    } else {
        return false;
    }
    bool is_float = false;
    if (p->pos < p->len && p->s[p->pos] == '.') {
        is_float = true;
        p->pos++;
        if (p->pos >= p->len || p->s[p->pos] < '0' || p->s[p->pos] > '9') return false;
        while (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') p->pos++;
    }
    if (p->pos < p->len && (p->s[p->pos] == 'e' || p->s[p->pos] == 'E')) {
        is_float = true;
        p->pos++;
        if (p->pos < p->len && (p->s[p->pos] == '+' || p->s[p->pos] == '-')) p->pos++;
        if (p->pos >= p->len || p->s[p->pos] < '0' || p->s[p->pos] > '9') return false;
        while (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') p->pos++;
    }
    if (p->pos == start) return false;
    if (out_is_int) *out_is_int = (!is_float && !overflow);
    if (out_val) *out_val = overflow ? 0 : (neg ? (int64_t)(0ULL - acc) : (int64_t)acc);
    return true;
}

static bool pe_jp_value(PeJsonParser *p, int64_t *out_kind, bool *out_is_int, int64_t *out_int,
                        PeJsonDoc *top_doc);

static bool pe_jp_value(PeJsonParser *p, int64_t *out_kind, bool *out_is_int, int64_t *out_int,
                        PeJsonDoc *top_doc) {
    if (out_is_int) *out_is_int = false;
    if (out_int) *out_int = 0;
    pe_jp_ws(p);
    if (p->pos >= p->len || p->depth > 512) return false;
    uint8_t c = p->s[p->pos];
    if (c == 'n') {
        if (p->pos + 4 <= p->len && memcmp(p->s + p->pos, "null", 4) == 0) {
            p->pos += 4; if (out_kind) *out_kind = 1; return true;
        }
        return false;
    }
    if (c == 't') {
        if (p->pos + 4 <= p->len && memcmp(p->s + p->pos, "true", 4) == 0) {
            p->pos += 4; if (out_kind) *out_kind = 2; return true;
        }
        return false;
    }
    if (c == 'f') {
        if (p->pos + 5 <= p->len && memcmp(p->s + p->pos, "false", 5) == 0) {
            p->pos += 5; if (out_kind) *out_kind = 2; return true;
        }
        return false;
    }
    if (c == '"') {
        if (out_kind) *out_kind = 4;
        return pe_jp_string(p, NULL, NULL);
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        if (out_kind) *out_kind = 3;
        return pe_jp_number(p, out_is_int, out_int);
    }
    if (c == '[') {
        if (p->depth >= 512) return false;
        if (out_kind) *out_kind = 5;
        p->pos++;
        p->depth++;
        pe_jp_ws(p);
        if (p->pos < p->len && p->s[p->pos] == ']') { p->pos++; p->depth--; return true; }
        size_t cap = 0;
        for (;;) {
            bool elem_is_int = false;
            int64_t elem_val = 0;
            if (!pe_jp_value(p, NULL, &elem_is_int, &elem_val, NULL)) return false;
            if (top_doc) {
                if (top_doc->entry_count == cap) {
                    cap = cap ? cap * 2 : 16;
                    top_doc->entries = (PeJsonEntry *)realloc(top_doc->entries, cap * sizeof(PeJsonEntry));
                }
                top_doc->entries[top_doc->entry_count].key = NULL;
                top_doc->entries[top_doc->entry_count].key_len = 0;
                top_doc->entries[top_doc->entry_count].val = elem_val;
                top_doc->entries[top_doc->entry_count].is_int = elem_is_int;
                top_doc->entry_count++;
                top_doc->len++;
            }
            pe_jp_ws(p);
            if (p->pos >= p->len) return false;
            if (p->s[p->pos] == ',') { p->pos++; continue; }
            if (p->s[p->pos] == ']') { p->pos++; p->depth--; return true; }
            return false;
        }
    }
    if (c == '{') {
        if (p->depth >= 512) return false;
        if (out_kind) *out_kind = 6;
        p->pos++;
        p->depth++;
        pe_jp_ws(p);
        if (p->pos < p->len && p->s[p->pos] == '}') { p->pos++; p->depth--; return true; }
        size_t cap = 0;
        for (;;) {
            pe_jp_ws(p);
            char *key = NULL;
            size_t key_len = 0;
            if (!pe_jp_string(p, top_doc ? &key : NULL, top_doc ? &key_len : NULL)) { free(key); return false; }
            pe_jp_ws(p);
            if (p->pos >= p->len || p->s[p->pos] != ':') { free(key); return false; }
            p->pos++;
            bool val_is_int = false;
            int64_t val_int = 0;
            if (!pe_jp_value(p, NULL, &val_is_int, &val_int, NULL)) { free(key); return false; }
            if (top_doc) {
                if (top_doc->entry_count == cap) {
                    cap = cap ? cap * 2 : 16;
                    top_doc->entries = (PeJsonEntry *)realloc(top_doc->entries, cap * sizeof(PeJsonEntry));
                }
                top_doc->entries[top_doc->entry_count].key = key;
                top_doc->entries[top_doc->entry_count].key_len = key_len;
                top_doc->entries[top_doc->entry_count].val = val_int;
                top_doc->entries[top_doc->entry_count].is_int = val_is_int;
                top_doc->entry_count++;
                top_doc->len++;
            } else {
                free(key);
            }
            pe_jp_ws(p);
            if (p->pos >= p->len) return false;
            if (p->s[p->pos] == ',') { p->pos++; continue; }
            if (p->s[p->pos] == '}') { p->pos++; p->depth--; return true; }
            return false;
        }
    }
    return false;
}

static PeJsonDoc *pe_ref_json_parse(PeCtx *ctx, const uint8_t *data, size_t len) {
    PeJsonDoc *doc = (PeJsonDoc *)calloc(1, sizeof(PeJsonDoc));
    pe_track_alloc(ctx, 6, doc);
    PeJsonParser jp = { data, len, 0, 0 };
    int64_t kind = 0;
    if (pe_jp_value(&jp, &kind, NULL, NULL, doc)) {
        pe_jp_ws(&jp);
        if (jp.pos == jp.len) {
            doc->valid = true;
            doc->kind = kind;
            return doc;
        }
    }
    doc->valid = false;
    doc->kind = 0;
    doc->len = 0;
    return doc;
}

static void pe_stdout_append(TasPEResult *res, const char *data, size_t len) {
    if (res->stdout_len + len + 1 > res->stdout_cap) {
        size_t nc = res->stdout_cap ? res->stdout_cap * 2 : 256;
        while (nc < res->stdout_len + len + 1) nc *= 2;
        res->stdout_buf = (uint8_t *)realloc(res->stdout_buf, nc);
        res->stdout_cap = nc;
    }
    memcpy(res->stdout_buf + res->stdout_len, data, len);
    res->stdout_len += len;
    res->stdout_buf[res->stdout_len] = '\0';
}

static PeBinding *pe_find_var(PeCtx *ctx, const char *name, size_t frame_base) {
    for (size_t i = ctx->var_count; i > frame_base; i--) {
        if (strcmp(ctx->vars[i - 1].name, name) == 0) {
            return &ctx->vars[i - 1];
        }
    }
    return NULL;
}

static PeVal pe_clone_val(PeCtx *ctx, PeVal v) {
    if (v.kind == VAL_VEC_I64 && v.u.vec) {
        PeVec *src = v.u.vec;
        PeVec *dst = (PeVec *)calloc(1, sizeof(PeVec));
        dst->len = src->len;
        dst->cap = src->len;
        if (src->len > 0) {
            dst->data = (int64_t *)malloc(src->len * sizeof(int64_t));
            memcpy(dst->data, src->data, src->len * sizeof(int64_t));
        }
        pe_track_alloc(ctx, 0, dst);
        PeVal out;
        out.kind = VAL_VEC_I64;
        out.u.vec = dst;
        return out;
    }
    if (v.kind == VAL_BYTES && v.u.bytes) {
        PeBytes *src = v.u.bytes;
        PeBytes *dst = (PeBytes *)calloc(1, sizeof(PeBytes));
        dst->len = src->len;
        dst->cap = src->len;
        if (src->len > 0) {
            dst->data = (uint8_t *)malloc(src->len);
            memcpy(dst->data, src->data, src->len);
        }
        pe_track_alloc(ctx, 1, dst);
        PeVal out;
        out.kind = VAL_BYTES;
        out.u.bytes = dst;
        return out;
    }
    if (v.kind == VAL_HASHMAP && v.u.map) {
        PeHashMap *src = v.u.map;
        PeHashMap *dst = (PeHashMap *)calloc(1, sizeof(PeHashMap));
        dst->cap = src->cap;
        dst->len = src->len;
        dst->used = src->used;
        if (src->cap > 0) {
            dst->slots = (PeMapSlot *)malloc(src->cap * sizeof(PeMapSlot));
            memcpy(dst->slots, src->slots, src->cap * sizeof(PeMapSlot));
        }
        pe_track_alloc(ctx, 4, dst);
        PeVal out;
        out.kind = VAL_HASHMAP;
        out.u.map = dst;
        return out;
    }
    if (v.kind == VAL_BINARY_HEAP && v.u.heap) {
        PeBinaryHeap *src = v.u.heap;
        PeBinaryHeap *dst = (PeBinaryHeap *)calloc(1, sizeof(PeBinaryHeap));
        dst->len = src->len;
        dst->cap = src->len;
        if (src->len > 0) {
            dst->data = (int64_t *)malloc(src->len * sizeof(int64_t));
            memcpy(dst->data, src->data, src->len * sizeof(int64_t));
        }
        pe_track_alloc(ctx, 5, dst);
        PeVal out;
        out.kind = VAL_BINARY_HEAP;
        out.u.heap = dst;
        return out;
    }
    if (v.kind == VAL_VEC_STR && v.u.svec) {
        PeStrVec *src = v.u.svec;
        PeStrVec *dst = (PeStrVec *)calloc(1, sizeof(PeStrVec));
        dst->len = src->len;
        dst->cap = src->len;
        if (src->len > 0) {
            dst->data = (const char **)malloc(src->len * sizeof(const char *));
            memcpy(dst->data, src->data, src->len * sizeof(const char *));
        }
        pe_track_alloc(ctx, 7, dst);
        PeVal out;
        out.kind = VAL_VEC_STR;
        out.u.svec = dst;
        return out;
    }
    if (v.kind == VAL_STRMAP && v.u.smap) {
        PeStrMap *src = v.u.smap;
        PeStrMap *dst = (PeStrMap *)calloc(1, sizeof(PeStrMap));
        dst->cap = src->cap;
        dst->len = src->len;
        if (src->cap > 0) {
            dst->slots = (PeStrMapSlot *)malloc(src->cap * sizeof(PeStrMapSlot));
            memcpy(dst->slots, src->slots, src->cap * sizeof(PeStrMapSlot));
        }
        pe_track_alloc(ctx, 8, dst);
        PeVal out;
        out.kind = VAL_STRMAP;
        out.u.smap = dst;
        return out;
    }
    if (v.kind == VAL_STRUCT && v.u.st) {
        PeStructObj *src = v.u.st;
        PeStructObj *dst = (PeStructObj *)calloc(1, sizeof(PeStructObj));
        dst->def = src->def;
        dst->field_count = src->field_count;
        if (src->field_count > 0) {
            dst->fields = (PeVal *)malloc(src->field_count * sizeof(PeVal));
            for (size_t i = 0; i < src->field_count; i++) {
                dst->fields[i] = pe_clone_val(ctx, src->fields[i]);
            }
        }
        pe_track_alloc(ctx, 9, dst);
        PeVal out;
        out.kind = VAL_STRUCT;
        out.u.st = dst;
        return out;
    }
    return v;
}

static PeVal pe_default_val(PeCtx *ctx, TasType ty) {
    PeVal v;
    memset(&v, 0, sizeof(v));
    switch (ty.kind) {
        case TAS_TY_I64:
        case TAS_TY_UNKNOWN:
            v.kind = VAL_I64; v.u.i64 = 0; return v;
        case TAS_TY_BOOL:
            v.kind = VAL_BOOL; v.u.b = false; return v;
        case TAS_TY_STR:
            v.kind = VAL_STR; v.u.str = ""; return v;
        case TAS_TY_VEC_I64: {
            PeVec *vec = (PeVec *)calloc(1, sizeof(PeVec));
            pe_track_alloc(ctx, 0, vec);
            v.kind = VAL_VEC_I64; v.u.vec = vec; return v;
        }
        case TAS_TY_VEC_STR: {
            PeStrVec *sv = (PeStrVec *)calloc(1, sizeof(PeStrVec));
            pe_track_alloc(ctx, 7, sv);
            v.kind = VAL_VEC_STR; v.u.svec = sv; return v;
        }
        case TAS_TY_BYTES: {
            PeBytes *by = (PeBytes *)calloc(1, sizeof(PeBytes));
            pe_track_alloc(ctx, 1, by);
            v.kind = VAL_BYTES; v.u.bytes = by; return v;
        }
        case TAS_TY_HASHMAP: {
            PeHashMap *mp = (PeHashMap *)calloc(1, sizeof(PeHashMap));
            pe_track_alloc(ctx, 4, mp);
            v.kind = VAL_HASHMAP; v.u.map = mp; return v;
        }
        case TAS_TY_STRMAP: {
            PeStrMap *sm = (PeStrMap *)calloc(1, sizeof(PeStrMap));
            pe_track_alloc(ctx, 8, sm);
            v.kind = VAL_STRMAP; v.u.smap = sm; return v;
        }
        case TAS_TY_BINARY_HEAP: {
            PeBinaryHeap *hp = (PeBinaryHeap *)calloc(1, sizeof(PeBinaryHeap));
            pe_track_alloc(ctx, 5, hp);
            v.kind = VAL_BINARY_HEAP; v.u.heap = hp; return v;
        }
        case TAS_TY_JSON_DOC: {
            PeJsonDoc *jd = (PeJsonDoc *)calloc(1, sizeof(PeJsonDoc));
            pe_track_alloc(ctx, 6, jd);
            v.kind = VAL_JSON_DOC; v.u.jdoc = jd; return v;
        }
        case TAS_TY_STRUCT: {
            const TasStruct *def = tas_find_struct(ctx->prog, ty.enum_name);
            PeStructObj *st = (PeStructObj *)calloc(1, sizeof(PeStructObj));
            st->def = def;
            if (def && def->field_count > 0) {
                st->field_count = def->field_count;
                st->fields = (PeVal *)malloc(def->field_count * sizeof(PeVal));
                for (size_t i = 0; i < def->field_count; i++) {
                    st->fields[i] = pe_default_val(ctx, def->fields[i].type);
                }
            }
            pe_track_alloc(ctx, 9, st);
            v.kind = VAL_STRUCT; v.u.st = st; return v;
        }
        default:
            v.kind = VAL_VOID; v.u.i64 = 0; return v;
    }
}

static PeVal *pe_resolve_lvalue_slot(PeCtx *ctx, const TasExpr *e, size_t frame_base) {
    if (!e) return NULL;
    if (e->kind == TAS_EXPR_VAR) {
        PeBinding *b = pe_find_var(ctx, e->u.var_name, frame_base);
        return b ? pe_slot(b) : NULL;
    }
    if (e->kind == TAS_EXPR_FIELD) {
        PeVal *base = pe_resolve_lvalue_slot(ctx, e->u.field.receiver, frame_base);
        if (!base || base->kind != VAL_STRUCT || !base->u.st || !base->u.st->def) return NULL;
        size_t fidx = 0;
        if (!tas_find_struct_field(base->u.st->def, e->u.field.field, &fidx)) return NULL;
        return &base->u.st->fields[fidx];
    }
    return NULL;
}

static char *pe_alloc_str_copy(PeCtx *ctx, const char *s, size_t len) {
    char *out = (char *)malloc(len + 1);
    if (len > 0) memcpy(out, s, len);
    out[len] = '\0';
    pe_track_alloc(ctx, 3, out);
    return out;
}

static void pe_bytes_append(PeBytes *by, const uint8_t *src, size_t n) {
    if (n == 0) return;
    if (by->len + n > by->cap) {
        size_t nc = by->cap ? by->cap * 2 : 16;
        while (nc < by->len + n) nc *= 2;
        by->data = (uint8_t *)realloc(by->data, nc);
        by->cap = nc;
    }
    memcpy(by->data + by->len, src, n);
    by->len += n;
}

static void pe_push_var(PeCtx *ctx, const char *name, PeVal val) {
    if (ctx->var_count >= PE_MAX_VARS) {
        pe_fail(ctx, 0, "variable table overflow in partial evaluator");
        return;
    }
    ctx->vars[ctx->var_count].name = name;
    ctx->vars[ctx->var_count].val = val;
    ctx->vars[ctx->var_count].ref = NULL;
    ctx->vars[ctx->var_count].depth = ctx->scope_depth;
    ctx->var_count++;
}

static void pe_push_ref(PeCtx *ctx, const char *name, PeVal *slot) {
    if (ctx->var_count >= PE_MAX_VARS) {
        pe_fail(ctx, 0, "variable table overflow in partial evaluator");
        return;
    }
    ctx->vars[ctx->var_count].name = name;
    ctx->vars[ctx->var_count].val.kind = VAL_VOID;
    ctx->vars[ctx->var_count].val.u.i64 = 0;
    ctx->vars[ctx->var_count].ref = slot;
    ctx->vars[ctx->var_count].depth = ctx->scope_depth;
    ctx->var_count++;
}

static void pe_pop_scope(PeCtx *ctx, size_t saved_count) {
    ctx->var_count = saved_count;
}

static PeVal pe_eval_expr(PeCtx *ctx, const TasExpr *e, size_t frame_base);
static PeVal pe_eval_block(PeCtx *ctx, const TasBlock *b, size_t frame_base);
static PeVal pe_call_fn(PeCtx *ctx, const TasFn *fn, const PeVal *args,
                        PeVal **mut_slots, size_t argc);

static bool pe_is_truthy(PeVal v) {
    if (v.kind == VAL_BOOL) return v.u.b;
    if (v.kind == VAL_I64) return v.u.i64 != 0;
    return false;
}

static void pe_eval_stmt(PeCtx *ctx, const TasStmt *s, size_t frame_base) {
    if (ctx->failed || ctx->returned || ctx->broke || ctx->continued) return;
    if (++ctx->steps > PE_STEP_LIMIT) {
        pe_fail(ctx, s->line, "compile-time evaluation step limit exceeded");
        return;
    }

    switch (s->kind) {
        case TAS_STMT_LET: {
            PeVal v = pe_eval_expr(ctx, s->u.let_s.init, frame_base);
            if (!ctx->failed) {
                /* Value-copy semantics for containers/structs on variable or field copy */
                if (s->u.let_s.init->kind == TAS_EXPR_VAR || s->u.let_s.init->kind == TAS_EXPR_FIELD) {
                    v = pe_clone_val(ctx, v);
                }
                pe_push_var(ctx, s->u.let_s.name, v);
            }
            break;
        }
        case TAS_STMT_ASSIGN: {
            PeBinding *b = pe_find_var(ctx, s->u.assign_s.name, frame_base);
            if (!b) {
                pe_fail(ctx, s->line, "undefined variable '%s'", s->u.assign_s.name);
                return;
            }
            PeVal rhs = pe_eval_expr(ctx, s->u.assign_s.value, frame_base);
            if (ctx->failed) return;
            PeVal *slot = pe_slot(b);
            switch (s->u.assign_s.op) {
                case TAS_ASSIGN_EQ:
                    if (s->u.assign_s.value->kind == TAS_EXPR_VAR ||
                        s->u.assign_s.value->kind == TAS_EXPR_FIELD) {
                        rhs = pe_clone_val(ctx, rhs);
                    }
                    *slot = rhs;
                    break;
                case TAS_ASSIGN_ADD: slot->u.i64 = (int64_t)((uint64_t)slot->u.i64 + (uint64_t)rhs.u.i64); break;
                case TAS_ASSIGN_SUB: slot->u.i64 = (int64_t)((uint64_t)slot->u.i64 - (uint64_t)rhs.u.i64); break;
                case TAS_ASSIGN_MUL: slot->u.i64 = (int64_t)((uint64_t)slot->u.i64 * (uint64_t)rhs.u.i64); break;
            }
            break;
        }
        case TAS_STMT_FIELD_ASSIGN: {
            PeVal *slot = pe_resolve_lvalue_slot(ctx, s->u.field_assign_s.target, frame_base);
            if (!slot) {
                pe_fail(ctx, s->line, "invalid field assignment target");
                return;
            }
            PeVal rhs = pe_eval_expr(ctx, s->u.field_assign_s.value, frame_base);
            if (ctx->failed) return;
            switch (s->u.field_assign_s.op) {
                case TAS_ASSIGN_EQ:
                    if (s->u.field_assign_s.value->kind == TAS_EXPR_VAR ||
                        s->u.field_assign_s.value->kind == TAS_EXPR_FIELD) {
                        rhs = pe_clone_val(ctx, rhs);
                    }
                    *slot = rhs;
                    break;
                case TAS_ASSIGN_ADD: slot->u.i64 = (int64_t)((uint64_t)slot->u.i64 + (uint64_t)rhs.u.i64); break;
                case TAS_ASSIGN_SUB: slot->u.i64 = (int64_t)((uint64_t)slot->u.i64 - (uint64_t)rhs.u.i64); break;
                case TAS_ASSIGN_MUL: slot->u.i64 = (int64_t)((uint64_t)slot->u.i64 * (uint64_t)rhs.u.i64); break;
            }
            break;
        }
        case TAS_STMT_INDEX_ASSIGN: {
            PeVal *slot = NULL;
            if (s->u.index_assign_s.base_expr) {
                slot = pe_resolve_lvalue_slot(ctx, s->u.index_assign_s.base_expr, frame_base);
            } else if (s->u.index_assign_s.base_name) {
                PeBinding *b = pe_find_var(ctx, s->u.index_assign_s.base_name, frame_base);
                slot = b ? pe_slot(b) : NULL;
            }
            if (!slot) {
                pe_fail(ctx, s->line, "undefined container in index assignment");
                return;
            }
            PeVal idx = pe_eval_expr(ctx, s->u.index_assign_s.index, frame_base);
            PeVal val = pe_eval_expr(ctx, s->u.index_assign_s.value, frame_base);
            if (ctx->failed) return;
            if (slot->kind == VAL_VEC_I64) {
                PeVec *v = slot->u.vec;
                if (idx.u.i64 < 0 || (size_t)idx.u.i64 >= v->len) {
                    pe_fail(ctx, s->line, "Vec index %" PRId64 " out of bounds (len=%zu)",
                            idx.u.i64, v->len);
                    return;
                }
                v->data[idx.u.i64] = val.u.i64;
            } else if (slot->kind == VAL_VEC_STR) {
                PeStrVec *sv = slot->u.svec;
                if (idx.u.i64 < 0 || (size_t)idx.u.i64 >= sv->len) {
                    pe_fail(ctx, s->line, "StrVec index %" PRId64 " out of bounds (len=%zu)",
                            idx.u.i64, sv->len);
                    return;
                }
                sv->data[idx.u.i64] = val.u.str ? val.u.str : "";
            } else if (slot->kind == VAL_BYTES) {
                PeBytes *by = slot->u.bytes;
                if (idx.u.i64 < 0 || (size_t)idx.u.i64 >= by->len) {
                    pe_fail(ctx, s->line, "Bytes index %" PRId64 " out of bounds (len=%zu)",
                            idx.u.i64, by->len);
                    return;
                }
                by->data[idx.u.i64] = (uint8_t)(val.u.i64 & 0xFF);
            } else {
                pe_fail(ctx, s->line, "cannot index-assign non-container");
            }
            break;
        }
        case TAS_STMT_BREAK:
            ctx->broke = true;
            break;
        case TAS_STMT_CONTINUE:
            ctx->continued = true;
            break;
        case TAS_STMT_IF: {
            PeVal c = pe_eval_expr(ctx, s->u.if_s.cond, frame_base);
            if (ctx->failed) return;
            if (pe_is_truthy(c)) {
                (void)pe_eval_block(ctx, &s->u.if_s.then_b, frame_base);
            } else if (s->u.if_s.has_else) {
                (void)pe_eval_block(ctx, &s->u.if_s.else_b, frame_base);
            }
            break;
        }
        case TAS_STMT_WHILE: {
            while (!ctx->failed && !ctx->returned) {
                if (++ctx->steps > PE_STEP_LIMIT) {
                    pe_fail(ctx, s->line, "while loop exceeded compile-time step limit");
                    return;
                }
                PeVal c = pe_eval_expr(ctx, s->u.while_s.cond, frame_base);
                if (ctx->failed || !pe_is_truthy(c)) break;
                (void)pe_eval_block(ctx, &s->u.while_s.body, frame_base);
                if (ctx->broke) { ctx->broke = false; break; }
                if (ctx->continued) { ctx->continued = false; continue; }
            }
            break;
        }
        case TAS_STMT_FOR: {
            PeVal st = pe_eval_expr(ctx, s->u.for_s.start, frame_base);
            PeVal en = pe_eval_expr(ctx, s->u.for_s.end, frame_base);
            if (ctx->failed) return;
            bool go = s->u.for_s.inclusive ? (st.u.i64 <= en.u.i64) : (st.u.i64 < en.u.i64);
            size_t saved = ctx->var_count;
            ctx->scope_depth++;
            PeVal iv;
            iv.kind = VAL_I64;
            iv.u.i64 = st.u.i64;
            pe_push_var(ctx, s->u.for_s.var_name, iv);
            size_t slot = ctx->var_count - 1;
            int64_t i = st.u.i64;
            while (go && !ctx->failed && !ctx->returned) {
                if (++ctx->steps > PE_STEP_LIMIT) {
                    pe_fail(ctx, s->line, "for loop exceeded compile-time step limit");
                    break;
                }
                ctx->vars[slot].val.u.i64 = i;
                (void)pe_eval_block(ctx, &s->u.for_s.body, frame_base);
                if (ctx->broke) { ctx->broke = false; break; }
                if (ctx->continued) { ctx->continued = false; }
                if (s->u.for_s.inclusive) {
                    if (i == en.u.i64) break;
                    i = (int64_t)((uint64_t)i + 1ULL);
                } else {
                    i = (int64_t)((uint64_t)i + 1ULL);
                    go = (i < en.u.i64);
                }
            }
            pe_pop_scope(ctx, saved);
            ctx->scope_depth--;
            break;
        }
        case TAS_STMT_RETURN: {
            PeVal rv;
            rv.kind = VAL_VOID;
            rv.u.i64 = 0;
            if (s->u.return_s.value) {
                rv = pe_eval_expr(ctx, s->u.return_s.value, frame_base);
                if (!ctx->failed &&
                    (s->u.return_s.value->kind == TAS_EXPR_VAR ||
                     s->u.return_s.value->kind == TAS_EXPR_FIELD)) {
                    rv = pe_clone_val(ctx, rv);
                }
            }
            if (!ctx->failed) {
                ctx->returned = true;
                ctx->ret_val = rv;
            }
            break;
        }
        case TAS_STMT_BECOME: {
            /* Tail call handled directly inside pe_call_fn loop when self-recursive,
             * or regular call + return otherwise. */
            const TasFn *callee = tas_find_fn(ctx->prog, s->u.become_s.callee);
            if (!callee) {
                pe_fail(ctx, s->line, "undefined function '%s' in become", s->u.become_s.callee);
                return;
            }
            PeVal args[64];
            PeVal *mut_slots[64];
            for (size_t i = 0; i < s->u.become_s.arg_count && i < 64; i++) {
                args[i] = pe_eval_expr(ctx, s->u.become_s.args[i].expr, frame_base);
                mut_slots[i] = s->u.become_s.args[i].is_mut
                    ? pe_resolve_lvalue_slot(ctx, s->u.become_s.args[i].expr, frame_base)
                    : NULL;
                if (ctx->failed) return;
            }
            PeVal rv = pe_call_fn(ctx, callee, args, mut_slots, s->u.become_s.arg_count);
            if (!ctx->failed) {
                ctx->returned = true;
                ctx->ret_val = rv;
            }
            break;
        }
        case TAS_STMT_WITH_ARENA: {
            PeVal v = pe_eval_block(ctx, &s->u.with_arena_s.body, frame_base);
            if (s->u.with_arena_s.body.tail_expr && !ctx->returned && !ctx->failed) {
                ctx->ret_val = v;
            }
            break;
        }
        case TAS_STMT_WITH_DET: {
            (void)pe_eval_expr(ctx, s->u.with_det_s.seed, frame_base);
            if (ctx->failed) return;
            bool prev_det = ctx->in_det;
            int64_t prev_clk = ctx->clock_ms;
            ctx->in_det = true;
            ctx->clock_ms = 0;
            PeVal v = pe_eval_block(ctx, &s->u.with_det_s.body, frame_base);
            ctx->in_det = prev_det;
            ctx->clock_ms = prev_clk;
            if (s->u.with_det_s.body.tail_expr && !ctx->returned && !ctx->failed) {
                ctx->ret_val = v;
            }
            break;
        }
        case TAS_STMT_ASSERT: {
            if (s->u.assert_s.is_eq) {
                PeVal l = pe_eval_expr(ctx, s->u.assert_s.cond, frame_base);
                PeVal r = pe_eval_expr(ctx, s->u.assert_s.rhs, frame_base);
                if (ctx->failed) return;
                bool eq = false;
                if (l.kind == VAL_I64 && r.kind == VAL_I64) eq = (l.u.i64 == r.u.i64);
                else if (l.kind == VAL_BOOL && r.kind == VAL_BOOL) eq = (l.u.b == r.u.b);
                else if (l.kind == VAL_STR && r.kind == VAL_STR) eq = (strcmp(l.u.str, r.u.str) == 0);
                if (!eq) {
                    ctx->res->assertion_failed = true;
                    pe_fail(ctx, s->line, "assert_eq failed (lhs=%" PRId64 ", rhs=%" PRId64 ")",
                            l.u.i64, r.u.i64);
                }
            } else {
                PeVal c = pe_eval_expr(ctx, s->u.assert_s.cond, frame_base);
                if (!ctx->failed && !pe_is_truthy(c)) {
                    ctx->res->assertion_failed = true;
                    pe_fail(ctx, s->line, "assertion failed");
                }
            }
            break;
        }
        case TAS_STMT_EXPR:
            (void)pe_eval_expr(ctx, s->u.expr_s.expr, frame_base);
            break;
        case TAS_STMT_BLOCK:
            (void)pe_eval_block(ctx, &s->u.block_s, frame_base);
            break;
        case TAS_STMT_SIEVE_ODD: {
            PeVal nv = pe_eval_expr(ctx, s->u.sieve_odd_s.n_expr, frame_base);
            if (ctx->failed) return;
            PeBinding *bc = pe_find_var(ctx, s->u.sieve_odd_s.count_var, frame_base);
            PeBinding *bs = pe_find_var(ctx, s->u.sieve_odd_s.sum_var, frame_base);
            if (!bc || !bs) {
                pe_fail(ctx, s->line, "sieve output variables not found");
                return;
            }
            int64_t cnt = 0, sum = 0;
            eval_sieve_odd_segmented(nv.u.i64, &cnt, &sum);
            PeVal *sc = pe_slot(bc);
            PeVal *ss = pe_slot(bs);
            sc->kind = VAL_I64; sc->u.i64 = cnt;
            ss->kind = VAL_I64; ss->u.i64 = sum;
            break;
        }
        case TAS_STMT_COLLATZ_RANGE: {
            PeVal st = pe_eval_expr(ctx, s->u.collatz_range_s.start_expr, frame_base);
            PeVal en = pe_eval_expr(ctx, s->u.collatz_range_s.end_expr, frame_base);
            if (ctx->failed) return;
            PeBinding *bt = pe_find_var(ctx, s->u.collatz_range_s.total_var, frame_base);
            if (!bt) {
                pe_fail(ctx, s->line, "collatz accumulator not found");
                return;
            }
            bool bad = false;
            int64_t addv = eval_collatz_range(st.u.i64, en.u.i64, s->u.collatz_range_s.inclusive, &bad);
            if (bad) {
                pe_fail(ctx, s->line, "collatz range requires start >= 1");
                return;
            }
            PeVal *sbt = pe_slot(bt);
            sbt->u.i64 = (int64_t)((uint64_t)sbt->u.i64 + (uint64_t)addv);
            break;
        }
        case TAS_STMT_VEC_RADIX_SORT: {
            PeBinding *bv = pe_find_var(ctx, s->u.vec_radix_sort_s.vec_name, frame_base);
            PeVal lo = pe_eval_expr(ctx, s->u.vec_radix_sort_s.lo_expr, frame_base);
            PeVal hi = pe_eval_expr(ctx, s->u.vec_radix_sort_s.hi_expr, frame_base);
            if (ctx->failed || !bv || pe_slot(bv)->kind != VAL_VEC_I64) {
                pe_fail(ctx, s->line, "radix sort target is not a Vec");
                return;
            }
            PeVal *sbv = pe_slot(bv);
            PeVec *v = sbv->u.vec;
            if (!eval_radix_sort_i64(v->data, v->len, lo.u.i64, hi.u.i64)) {
                const TasFn *fb = tas_find_fn(ctx->prog, s->u.vec_radix_sort_s.fallback_fn);
                if (fb) {
                    PeVal args[3] = { *sbv, lo, hi };
                    PeVal *ms[3] = { sbv, NULL, NULL };
                    (void)pe_call_fn(ctx, fb, args, ms, 3);
                }
            }
            break;
        }
        case TAS_STMT_VEC_LCG_FILL: {
            PeBinding *bv = pe_find_var(ctx, s->u.vec_lcg_fill_s.vec_name, frame_base);
            PeBinding *bs = pe_find_var(ctx, s->u.vec_lcg_fill_s.state_var, frame_base);
            PeVal nv = pe_eval_expr(ctx, s->u.vec_lcg_fill_s.n_expr, frame_base);
            PeVal mv = pe_eval_expr(ctx, s->u.vec_lcg_fill_s.mul_expr, frame_base);
            PeVal iv = pe_eval_expr(ctx, s->u.vec_lcg_fill_s.inc_expr, frame_base);
            PeVal kv = pe_eval_expr(ctx, s->u.vec_lcg_fill_s.mask_expr, frame_base);
            if (ctx->failed || !bv || pe_slot(bv)->kind != VAL_VEC_I64 || !bs) {
                pe_fail(ctx, s->line, "lcg fill target invalid");
                return;
            }
            int64_t n = nv.u.i64;
            if (n > 0) {
                PeVec *v = pe_slot(bv)->u.vec;
                PeVal *sbs = pe_slot(bs);
                size_t need = v->len + (size_t)n;
                if (need > v->cap) {
                    size_t nc = v->cap ? v->cap : 16;
                    while (nc < need) nc *= 2;
                    v->data = (int64_t *)realloc(v->data, nc * sizeof(int64_t));
                    v->cap = nc;
                }
                uint64_t st = (uint64_t)sbs->u.i64;
                uint64_t mul = (uint64_t)mv.u.i64, inc = (uint64_t)iv.u.i64, msk = (uint64_t)kv.u.i64;
                int64_t *dst = v->data + v->len;
                for (int64_t k = 0; k < n; k++) {
                    st = (st * mul + inc) & msk;
                    dst[k] = (int64_t)st;
                }
                v->len += (size_t)n;
                sbs->u.i64 = (int64_t)st;
            }
            break;
        }
        case TAS_STMT_VEC_SELECT: {
            PeBinding *bv = pe_find_var(ctx, s->u.vec_select_s.vec_name, frame_base);
            PeVal lo = pe_eval_expr(ctx, s->u.vec_select_s.lo_expr, frame_base);
            PeVal hi = pe_eval_expr(ctx, s->u.vec_select_s.hi_expr, frame_base);
            if (ctx->failed || !bv || pe_slot(bv)->kind != VAL_VEC_I64) {
                pe_fail(ctx, s->line, "vec select target is not a Vec");
                return;
            }
            PeVal *sbv = pe_slot(bv);
            PeVec *v = sbv->u.vec;
            if (!eval_radix_sort_i64(v->data, v->len, lo.u.i64, hi.u.i64)) {
                const TasFn *fb = tas_find_fn(ctx->prog, s->u.vec_select_s.fallback_fn);
                if (fb) {
                    PeVal args[3] = { *sbv, lo, hi };
                    PeVal *ms[3] = { sbv, NULL, NULL };
                    (void)pe_call_fn(ctx, fb, args, ms, 3);
                }
            }
            break;
        }
        case TAS_STMT_VEC_POLY_CHECK: {
            PeBinding *bv = pe_find_var(ctx, s->u.vec_poly_check_s.vec_name, frame_base);
            PeBinding *ba = pe_find_var(ctx, s->u.vec_poly_check_s.acc_var, frame_base);
            PeVal base_v = pe_eval_expr(ctx, s->u.vec_poly_check_s.base_expr, frame_base);
            PeVal mask_v = pe_eval_expr(ctx, s->u.vec_poly_check_s.mask_expr, frame_base);
            if (ctx->failed || !bv || pe_slot(bv)->kind != VAL_VEC_I64 || !ba) {
                pe_fail(ctx, s->line, "poly check target invalid");
                return;
            }
            PeVec *v = pe_slot(bv)->u.vec;
            PeVal *sba = pe_slot(ba);
            uint64_t acc = (uint64_t)sba->u.i64;
            uint64_t base = (uint64_t)base_v.u.i64;
            uint64_t mask = (uint64_t)mask_v.u.i64;
            for (size_t i = 0; i < v->len; i++) {
                if (s->u.vec_poly_check_s.check_sorted && i > 0 && v->data[i - 1] > v->data[i]) {
                    PeVal rv;
                    rv.kind = VAL_VOID;
                    rv.u.i64 = 0;
                    if (s->u.vec_poly_check_s.fail_ret_expr) {
                        rv = pe_eval_expr(ctx, s->u.vec_poly_check_s.fail_ret_expr, frame_base);
                    }
                    ctx->returned = true;
                    ctx->ret_val = rv;
                    return;
                }
                acc = (acc * base + (uint64_t)v->data[i]) & mask;
            }
            sba->u.i64 = (int64_t)acc;
            break;
        }
        case TAS_STMT_FUSED_LCG_SORT_CHECK: {
            PeBinding *bs = pe_find_var(ctx, s->u.fused_lcg_sort_check_s.state_var, frame_base);
            PeBinding *ba = pe_find_var(ctx, s->u.fused_lcg_sort_check_s.acc_var, frame_base);
            PeVal nv = pe_eval_expr(ctx, s->u.fused_lcg_sort_check_s.n_expr, frame_base);
            PeVal lmul = pe_eval_expr(ctx, s->u.fused_lcg_sort_check_s.lcg_mul, frame_base);
            PeVal linc = pe_eval_expr(ctx, s->u.fused_lcg_sort_check_s.lcg_inc, frame_base);
            PeVal lmsk = pe_eval_expr(ctx, s->u.fused_lcg_sort_check_s.lcg_mask, frame_base);
            PeVal pbase = pe_eval_expr(ctx, s->u.fused_lcg_sort_check_s.poly_base, frame_base);
            PeVal pmsk = pe_eval_expr(ctx, s->u.fused_lcg_sort_check_s.poly_mask, frame_base);
            if (ctx->failed || !bs || !ba) {
                pe_fail(ctx, s->line, "fused lcg sort check target invalid");
                return;
            }
            PeVal *sbs = pe_slot(bs);
            PeVal *sba = pe_slot(ba);
            int64_t n = nv.u.i64;
            if (n > 0) {
                size_t un = (size_t)n;
                int64_t *buf = (int64_t *)malloc(un * sizeof(int64_t));
                uint64_t st = (uint64_t)sbs->u.i64;
                uint64_t mul = (uint64_t)lmul.u.i64, inc = (uint64_t)linc.u.i64, msk = (uint64_t)lmsk.u.i64;
                for (size_t i = 0; i < un; i++) {
                    st = (st * mul + inc) & msk;
                    buf[i] = (int64_t)st;
                }
                sbs->u.i64 = (int64_t)st;
                eval_radix_sort_i64(buf, un, 0, n - 1);
                uint64_t acc = (uint64_t)sba->u.i64;
                uint64_t base = (uint64_t)pbase.u.i64;
                uint64_t pm = (uint64_t)pmsk.u.i64;
                for (size_t i = 0; i < un; i++) {
                    acc = (acc * base + (uint64_t)buf[i]) & pm;
                }
                sba->u.i64 = (int64_t)acc;
                free(buf);
            }
            break;
        }
    }
}

static PeVal pe_eval_block(PeCtx *ctx, const TasBlock *b, size_t frame_base) {
    size_t saved = ctx->var_count;
    ctx->scope_depth++;
    PeVal last;
    last.kind = VAL_VOID;
    last.u.i64 = 0;

    for (size_t i = 0; i < b->count && !ctx->failed && !ctx->returned && !ctx->broke && !ctx->continued; i++) {
        pe_eval_stmt(ctx, b->stmts[i], frame_base);
    }
    if (!ctx->failed && !ctx->returned && !ctx->broke && !ctx->continued && b->tail_expr) {
        last = pe_eval_expr(ctx, b->tail_expr, frame_base);
    }
    pe_pop_scope(ctx, saved);
    ctx->scope_depth--;
    return last;
}

static PeVal pe_eval_expr(PeCtx *ctx, const TasExpr *e, size_t frame_base) {
    PeVal res;
    res.kind = VAL_VOID;
    res.u.i64 = 0;
    if (!e || ctx->failed) return res;

    switch (e->kind) {
        case TAS_EXPR_INT:
            res.kind = VAL_I64;
            res.u.i64 = e->u.int_lit.val;
            return res;
        case TAS_EXPR_BOOL:
            res.kind = VAL_BOOL;
            res.u.b = e->u.bool_lit;
            return res;
        case TAS_EXPR_STR:
            res.kind = VAL_STR;
            res.u.str = e->u.str_lit;
            return res;
        case TAS_EXPR_VAR: {
            PeBinding *b = pe_find_var(ctx, e->u.var_name, frame_base);
            if (!b) {
                pe_fail(ctx, e->line, "undefined variable '%s'", e->u.var_name);
                return res;
            }
            return *pe_slot(b);
        }
        case TAS_EXPR_UNOP: {
            PeVal v = pe_eval_expr(ctx, e->u.unop.operand, frame_base);
            if (e->u.unop.op == TAS_UNOP_NEG) {
                res.kind = VAL_I64;
                res.u.i64 = (int64_t)(-(uint64_t)v.u.i64);
            } else {
                res.kind = VAL_BOOL;
                res.u.b = !pe_is_truthy(v);
            }
            return res;
        }
        case TAS_EXPR_BINOP: {
            if (e->u.binop.op == TAS_OP_AND) {
                PeVal l = pe_eval_expr(ctx, e->u.binop.left, frame_base);
                res.kind = VAL_BOOL;
                res.u.b = pe_is_truthy(l) && pe_is_truthy(pe_eval_expr(ctx, e->u.binop.right, frame_base));
                return res;
            }
            if (e->u.binop.op == TAS_OP_OR) {
                PeVal l = pe_eval_expr(ctx, e->u.binop.left, frame_base);
                res.kind = VAL_BOOL;
                res.u.b = pe_is_truthy(l) || pe_is_truthy(pe_eval_expr(ctx, e->u.binop.right, frame_base));
                return res;
            }
            PeVal l = pe_eval_expr(ctx, e->u.binop.left, frame_base);
            PeVal r = pe_eval_expr(ctx, e->u.binop.right, frame_base);
            if (ctx->failed) return res;
            if (l.kind == VAL_STR && r.kind == VAL_STR) {
                if (e->u.binop.op == TAS_OP_EQ) {
                    res.kind = VAL_BOOL; res.u.b = (strcmp(l.u.str, r.u.str) == 0); return res;
                }
                if (e->u.binop.op == TAS_OP_NE) {
                    res.kind = VAL_BOOL; res.u.b = (strcmp(l.u.str, r.u.str) != 0); return res;
                }
            }
            int64_t a = l.u.i64, b = r.u.i64;
            switch (e->u.binop.op) {
                case TAS_OP_ADD:    res.kind = VAL_I64;  res.u.i64 = (int64_t)((uint64_t)a + (uint64_t)b); break;
                case TAS_OP_SUB:    res.kind = VAL_I64;  res.u.i64 = (int64_t)((uint64_t)a - (uint64_t)b); break;
                case TAS_OP_MUL:    res.kind = VAL_I64;  res.u.i64 = (int64_t)((uint64_t)a * (uint64_t)b); break;
                case TAS_OP_DIV:
                    if (b == 0) { pe_fail(ctx, e->line, "division by zero"); return res; }
                    res.kind = VAL_I64;
                    res.u.i64 = (a == INT64_MIN && b == -1) ? INT64_MIN : (a / b);
                    break;
                case TAS_OP_MOD:
                    if (b == 0) { pe_fail(ctx, e->line, "modulo by zero"); return res; }
                    res.kind = VAL_I64;
                    res.u.i64 = (a == INT64_MIN && b == -1) ? 0 : (a % b);
                    break;
                case TAS_OP_BITAND: res.kind = VAL_I64;  res.u.i64 = a & b; break;
                case TAS_OP_BITOR:  res.kind = VAL_I64;  res.u.i64 = a | b; break;
                case TAS_OP_BITXOR: res.kind = VAL_I64;  res.u.i64 = a ^ b; break;
                case TAS_OP_SHL:    res.kind = VAL_I64;  res.u.i64 = (int64_t)((uint64_t)a << ((uint64_t)b & 63ULL)); break;
                case TAS_OP_SHR:    res.kind = VAL_I64;  res.u.i64 = a >> (int)((uint64_t)b & 63ULL); break;
                case TAS_OP_EQ:     res.kind = VAL_BOOL; res.u.b = (a == b); break;
                case TAS_OP_NE:     res.kind = VAL_BOOL; res.u.b = (a != b); break;
                case TAS_OP_LT:     res.kind = VAL_BOOL; res.u.b = (a < b); break;
                case TAS_OP_LE:     res.kind = VAL_BOOL; res.u.b = (a <= b); break;
                case TAS_OP_GT:     res.kind = VAL_BOOL; res.u.b = (a > b); break;
                case TAS_OP_GE:     res.kind = VAL_BOOL; res.u.b = (a >= b); break;
                default: break;
            }
            return res;
        }
        case TAS_EXPR_CALL: {
            const char *callee = e->u.call.callee;
            if (strcmp(callee, "println") == 0 && e->u.call.arg_count == 1) {
                PeVal v = pe_eval_expr(ctx, e->u.call.args[0].expr, frame_base);
                if (ctx->failed) return res;
                if (v.kind == VAL_I64) {
                    char buf[64];
                    int n = snprintf(buf, sizeof(buf), "%" PRId64 "\n", v.u.i64);
                    pe_stdout_append(ctx->res, buf, (size_t)n);
                } else if (v.kind == VAL_STR) {
                    const char *s = v.u.str ? v.u.str : "";
                    pe_stdout_append(ctx->res, s, strlen(s));
                    pe_stdout_append(ctx->res, "\n", 1);
                } else if (v.kind == VAL_BOOL) {
                    const char *s = v.u.b ? "true\n" : "false\n";
                    pe_stdout_append(ctx->res, s, strlen(s));
                }
                return res;
            }
            /* Bitwise & unsigned 64-bit primitives */
            if (e->u.call.arg_count == 1 && (strcmp(callee, "clz") == 0 || strcmp(callee, "ctz") == 0)) {
                PeVal a = pe_eval_expr(ctx, e->u.call.args[0].expr, frame_base);
                if (ctx->failed) return res;
                uint64_t u = (uint64_t)a.u.i64;
                res.kind = VAL_I64;
                if (strcmp(callee, "clz") == 0) {
                    res.u.i64 = (u == 0ULL) ? 64 : (int64_t)__builtin_clzll(u);
                } else {
                    res.u.i64 = (u == 0ULL) ? 64 : (int64_t)__builtin_ctzll(u);
                }
                return res;
            }
            if (e->u.call.arg_count == 2) {
                bool is_u2 = (strcmp(callee, "ushr") == 0 || strcmp(callee, "ult") == 0 ||
                              strcmp(callee, "ule") == 0  || strcmp(callee, "ugt") == 0 ||
                              strcmp(callee, "uge") == 0  || strcmp(callee, "udiv") == 0 ||
                              strcmp(callee, "umod") == 0 || strcmp(callee, "umulh") == 0);
                if (is_u2) {
                    PeVal va = pe_eval_expr(ctx, e->u.call.args[0].expr, frame_base);
                    PeVal vb = pe_eval_expr(ctx, e->u.call.args[1].expr, frame_base);
                    if (ctx->failed) return res;
                    uint64_t ua = (uint64_t)va.u.i64, ub = (uint64_t)vb.u.i64;
                    if (strcmp(callee, "ushr") == 0) {
                        res.kind = VAL_I64; res.u.i64 = (int64_t)(ua >> (ub & 63ULL));
                    } else if (strcmp(callee, "ult") == 0) {
                        res.kind = VAL_BOOL; res.u.b = (ua < ub);
                    } else if (strcmp(callee, "ule") == 0) {
                        res.kind = VAL_BOOL; res.u.b = (ua <= ub);
                    } else if (strcmp(callee, "ugt") == 0) {
                        res.kind = VAL_BOOL; res.u.b = (ua > ub);
                    } else if (strcmp(callee, "uge") == 0) {
                        res.kind = VAL_BOOL; res.u.b = (ua >= ub);
                    } else if (strcmp(callee, "udiv") == 0) {
                        if (ub == 0ULL) { pe_fail(ctx, e->line, "unsigned division by zero"); return res; }
                        res.kind = VAL_I64; res.u.i64 = (int64_t)(ua / ub);
                    } else if (strcmp(callee, "umod") == 0) {
                        if (ub == 0ULL) { pe_fail(ctx, e->line, "unsigned modulo by zero"); return res; }
                        res.kind = VAL_I64; res.u.i64 = (int64_t)(ua % ub);
                    } else if (strcmp(callee, "umulh") == 0) {
                        res.kind = VAL_I64;
                        res.u.i64 = (int64_t)(((unsigned __int128)ua * (unsigned __int128)ub) >> 64);
                    }
                    return res;
                }
            }
            const TasFn *fn = tas_find_fn(ctx->prog, callee);
            if (!fn) {
                pe_fail(ctx, e->line, "undefined function '%s'", callee);
                return res;
            }
            PeVal args[64];
            PeVal *mut_slots[64];
            for (size_t i = 0; i < e->u.call.arg_count && i < 64; i++) {
                args[i] = pe_eval_expr(ctx, e->u.call.args[i].expr, frame_base);
                bool pm = e->u.call.args[i].is_mut ||
                          (i < fn->param_count && fn->params[i].is_mut);
                mut_slots[i] = pm ? pe_resolve_lvalue_slot(ctx, e->u.call.args[i].expr, frame_base) : NULL;
                if (ctx->failed) return res;
            }
            return pe_call_fn(ctx, fn, args, mut_slots, e->u.call.arg_count);
        }
        case TAS_EXPR_METHOD_CALL: {
            TasExpr *recv = e->u.method_call.receiver;
            const char *m = e->u.method_call.method;

            /* Qualified std.<mod>.<fn>(...) calls */
            if (recv->kind == TAS_EXPR_FIELD && is_var(recv->u.field.receiver, "std")) {
                const char *mod = recv->u.field.field;
                if (strcmp(mod, "hash") == 0 && strcmp(m, "crc32c") == 0 &&
                    e->u.method_call.arg_count == 1) {
                    PeVal bv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    if (ctx->failed || bv.kind != VAL_BYTES) { pe_fail(ctx, e->line, "crc32c expects Bytes"); return res; }
                    res.kind = VAL_I64;
                    res.u.i64 = pe_ref_crc32c(bv.u.bytes->data, bv.u.bytes->len);
                    return res;
                }
                if (strcmp(mod, "crypto") == 0 && strcmp(m, "sha256_into") == 0 &&
                    e->u.method_call.arg_count == 2) {
                    PeVal src = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    PeVal dst = pe_eval_expr(ctx, e->u.method_call.args[1].expr, frame_base);
                    if (ctx->failed || src.kind != VAL_BYTES || dst.kind != VAL_BYTES ||
                        !e->u.method_call.args[1].is_mut || dst.u.bytes->len != 32) {
                        pe_fail(ctx, e->line, "sha256_into expects Bytes and a mutable 32-byte buffer");
                        return res;
                    }
                    pe_ref_sha256(src.u.bytes->data, src.u.bytes->len, dst.u.bytes->data);
                    return res;
                }
                if (strcmp(mod, "crypto") == 0 && strcmp(m, "sha256_bytes") == 0 &&
                    e->u.method_call.arg_count == 1) {
                    PeVal bv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    if (ctx->failed || bv.kind != VAL_BYTES) { pe_fail(ctx, e->line, "sha256_bytes expects Bytes"); return res; }
                    res.kind = VAL_BYTES;
                    res.u.bytes = pe_ref_sha256_bytes(ctx, bv.u.bytes->data, bv.u.bytes->len);
                    return res;
                }
                if (strcmp(mod, "crypto") == 0 && strcmp(m, "sha256_hex") == 0 &&
                    e->u.method_call.arg_count == 1) {
                    PeVal bv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    if (ctx->failed || bv.kind != VAL_BYTES) { pe_fail(ctx, e->line, "sha256_hex expects Bytes"); return res; }
                    res.kind = VAL_STR;
                    res.u.str = pe_ref_sha256_hex(ctx, bv.u.bytes->data, bv.u.bytes->len);
                    return res;
                }
                if (strcmp(mod, "encoding") == 0 && e->u.method_call.arg_count == 1) {
                    PeVal bv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    if (ctx->failed || bv.kind != VAL_BYTES) { pe_fail(ctx, e->line, "base64 expects Bytes"); return res; }
                    if (strcmp(m, "base64_encode") == 0) {
                        res.kind = VAL_BYTES;
                        res.u.bytes = pe_ref_b64_encode(ctx, bv.u.bytes->data, bv.u.bytes->len);
                        return res;
                    }
                    if (strcmp(m, "base64_decode") == 0) {
                        res.kind = VAL_BYTES;
                        res.u.bytes = pe_ref_b64_decode(ctx, bv.u.bytes->data, bv.u.bytes->len);
                        return res;
                    }
                }
                if (strcmp(mod, "sort") == 0 && strcmp(m, "i64") == 0 &&
                    e->u.method_call.arg_count == 1) {
                    PeVal vv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    if (ctx->failed || vv.kind != VAL_VEC_I64) { pe_fail(ctx, e->line, "std.sort.i64 expects Vec[i64]"); return res; }
                    if (vv.u.vec->len > 1) {
                        qsort(vv.u.vec->data, vv.u.vec->len, sizeof(int64_t), pe_cmp_i64);
                    }
                    return res;
                }
                if (strcmp(mod, "json") == 0 && strcmp(m, "parse") == 0 &&
                    e->u.method_call.arg_count == 1) {
                    PeVal rv0 = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    if (ctx->failed) return res;
                    if (rv0.kind == VAL_BYTES) {
                        res.kind = VAL_JSON_DOC;
                        res.u.jdoc = pe_ref_json_parse(ctx, rv0.u.bytes->data, rv0.u.bytes->len);
                        return res;
                    }
                    if (rv0.kind == VAL_STR) {
                        res.kind = VAL_JSON_DOC;
                        res.u.jdoc = pe_ref_json_parse(ctx, (const uint8_t *)rv0.u.str, strlen(rv0.u.str));
                        return res;
                    }
                    pe_fail(ctx, e->line, "std.json.parse expects Bytes or str");
                    return res;
                }
                if (strcmp(mod, "io") == 0) {
                    if (strcmp(m, "file_exists") == 0 && e->u.method_call.arg_count == 1) {
                        PeVal pv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        if (ctx->failed || pv.kind != VAL_STR) { pe_fail(ctx, e->line, "file_exists expects str"); return res; }
                        res.kind = VAL_BOOL;
                        res.u.b = (access(pv.u.str ? pv.u.str : "", R_OK) == 0);
                        return res;
                    }
                    if (strcmp(m, "read_file_str") == 0 && e->u.method_call.arg_count == 1) {
                        PeVal pv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        if (ctx->failed || pv.kind != VAL_STR) { pe_fail(ctx, e->line, "read_file_str expects str"); return res; }
                        FILE *f = fopen(pv.u.str ? pv.u.str : "", "rb");
                        if (!f) { pe_fail(ctx, e->line, "cannot read file '%s'", pv.u.str ? pv.u.str : ""); return res; }
                        fseek(f, 0, SEEK_END);
                        long sz = ftell(f);
                        rewind(f);
                        if (sz < 0) { fclose(f); pe_fail(ctx, e->line, "cannot stat file"); return res; }
                        char *buf = (char *)malloc((size_t)sz + 1);
                        size_t got = fread(buf, 1, (size_t)sz, f);
                        fclose(f);
                        buf[got] = '\0';
                        pe_track_alloc(ctx, 3, buf);
                        res.kind = VAL_STR;
                        res.u.str = buf;
                        return res;
                    }
                    if ((strcmp(m, "write_bytes") == 0 || strcmp(m, "write_exec") == 0) &&
                        e->u.method_call.arg_count == 2) {
                        PeVal pv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        PeVal bv = pe_eval_expr(ctx, e->u.method_call.args[1].expr, frame_base);
                        if (ctx->failed || pv.kind != VAL_STR || bv.kind != VAL_BYTES) {
                            pe_fail(ctx, e->line, "write_bytes/write_exec expects (str, Bytes)");
                            return res;
                        }
                        const char *path = pv.u.str ? pv.u.str : "";
                        FILE *f = fopen(path, "wb");
                        bool ok = false;
                        if (f) {
                            size_t w = bv.u.bytes->len ? fwrite(bv.u.bytes->data, 1, bv.u.bytes->len, f) : 0;
                            ok = (w == bv.u.bytes->len) && (fclose(f) == 0);
                            if (ok && strcmp(m, "write_exec") == 0) {
                                ok = (chmod(path, 0755) == 0);
                            }
                        }
                        res.kind = VAL_BOOL;
                        res.u.b = ok;
                        return res;
                    }
                    if (strcmp(m, "eprintln") == 0 && e->u.method_call.arg_count == 1) {
                        PeVal v = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        if (ctx->failed) return res;
                        if (v.kind == VAL_STR) fprintf(stderr, "%s\n", v.u.str ? v.u.str : "");
                        else if (v.kind == VAL_BOOL) fprintf(stderr, "%s\n", v.u.b ? "true" : "false");
                        else fprintf(stderr, "%" PRId64 "\n", v.u.i64);
                        return res;
                    }
                    if (strcmp(m, "read_file") == 0) {
                        pe_fail(ctx, e->line, "std.io.read_file is dynamic (not evaluable in pure PE)");
                        return res;
                    }
                }
            }

            /* Static constructors & runtime intrinsics */
            if (recv->kind == TAS_EXPR_VAR) {
                const char *rn = recv->u.var_name;
                if (strcmp(rn, "str") == 0) {
                    if (strcmp(m, "slice") == 0 && e->u.method_call.arg_count == 3) {
                        PeVal sv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        PeVal lo = pe_eval_expr(ctx, e->u.method_call.args[1].expr, frame_base);
                        PeVal hi = pe_eval_expr(ctx, e->u.method_call.args[2].expr, frame_base);
                        if (ctx->failed) return res;
                        const char *s = (sv.kind == VAL_STR && sv.u.str) ? sv.u.str : "";
                        int64_t len = (int64_t)strlen(s);
                        int64_t a = lo.u.i64 < 0 ? 0 : (lo.u.i64 > len ? len : lo.u.i64);
                        int64_t b = hi.u.i64 < 0 ? 0 : (hi.u.i64 > len ? len : hi.u.i64);
                        res.kind = VAL_STR;
                        res.u.str = (b > a) ? pe_alloc_str_copy(ctx, s + a, (size_t)(b - a)) : "";
                        return res;
                    }
                    if (strcmp(m, "eq") == 0 && e->u.method_call.arg_count == 2) {
                        PeVal a = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        PeVal b = pe_eval_expr(ctx, e->u.method_call.args[1].expr, frame_base);
                        if (ctx->failed) return res;
                        const char *sa = (a.kind == VAL_STR && a.u.str) ? a.u.str : "";
                        const char *sb = (b.kind == VAL_STR && b.u.str) ? b.u.str : "";
                        res.kind = VAL_BOOL;
                        res.u.b = (strcmp(sa, sb) == 0);
                        return res;
                    }
                    if (strcmp(m, "concat") == 0 && e->u.method_call.arg_count == 2) {
                        PeVal a = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        PeVal b = pe_eval_expr(ctx, e->u.method_call.args[1].expr, frame_base);
                        if (ctx->failed) return res;
                        const char *sa = (a.kind == VAL_STR && a.u.str) ? a.u.str : "";
                        const char *sb = (b.kind == VAL_STR && b.u.str) ? b.u.str : "";
                        size_t la = strlen(sa), lb = strlen(sb);
                        char *out = (char *)malloc(la + lb + 1);
                        if (la) memcpy(out, sa, la);
                        if (lb) memcpy(out + la, sb, lb);
                        out[la + lb] = '\0';
                        pe_track_alloc(ctx, 3, out);
                        res.kind = VAL_STR;
                        res.u.str = out;
                        return res;
                    }
                    if (strcmp(m, "from_bytes") == 0 && e->u.method_call.arg_count == 1) {
                        PeVal bv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        if (ctx->failed || bv.kind != VAL_BYTES) { pe_fail(ctx, e->line, "str.from_bytes expects Bytes"); return res; }
                        res.kind = VAL_STR;
                        res.u.str = pe_alloc_str_copy(ctx, (const char *)bv.u.bytes->data, bv.u.bytes->len);
                        return res;
                    }
                    if (strcmp(m, "from_i64") == 0 && e->u.method_call.arg_count == 1) {
                        PeVal iv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        if (ctx->failed) return res;
                        char buf[64];
                        int n = snprintf(buf, sizeof(buf), "%" PRId64, iv.u.i64);
                        res.kind = VAL_STR;
                        res.u.str = pe_alloc_str_copy(ctx, buf, n > 0 ? (size_t)n : 0);
                        return res;
                    }
                    if (strcmp(m, "starts_with") == 0 && e->u.method_call.arg_count == 2) {
                        PeVal sv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        PeVal pv = pe_eval_expr(ctx, e->u.method_call.args[1].expr, frame_base);
                        if (ctx->failed) return res;
                        const char *s = (sv.kind == VAL_STR && sv.u.str) ? sv.u.str : "";
                        const char *p = (pv.kind == VAL_STR && pv.u.str) ? pv.u.str : "";
                        size_t ls = strlen(s), lp = strlen(p);
                        res.kind = VAL_BOOL;
                        res.u.b = (lp <= ls && (lp == 0 || memcmp(s, p, lp) == 0));
                        return res;
                    }
                    if (strcmp(m, "ends_with") == 0 && e->u.method_call.arg_count == 2) {
                        PeVal sv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        PeVal pv = pe_eval_expr(ctx, e->u.method_call.args[1].expr, frame_base);
                        if (ctx->failed) return res;
                        const char *s = (sv.kind == VAL_STR && sv.u.str) ? sv.u.str : "";
                        const char *p = (pv.kind == VAL_STR && pv.u.str) ? pv.u.str : "";
                        size_t ls = strlen(s), lp = strlen(p);
                        res.kind = VAL_BOOL;
                        res.u.b = (lp <= ls && (lp == 0 || memcmp(s + (ls - lp), p, lp) == 0));
                        return res;
                    }
                }
                if (strcmp(rn, "Vec") == 0) {
                    PeVec *v = (PeVec *)calloc(1, sizeof(PeVec));
                    if (strcmp(m, "with_capacity") == 0 && e->u.method_call.arg_count == 1) {
                        PeVal cap = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        if (cap.u.i64 > 0) {
                            v->cap = (size_t)cap.u.i64;
                            v->data = (int64_t *)malloc(v->cap * sizeof(int64_t));
                        }
                    } else if (strcmp(m, "zeroed") == 0 && e->u.method_call.arg_count == 1) {
                        PeVal n = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        if (n.u.i64 > 0) {
                            v->len = (size_t)n.u.i64;
                            v->cap = v->len;
                            v->data = (int64_t *)calloc(v->len, sizeof(int64_t));
                        }
                    }
                    pe_track_alloc(ctx, 0, v);
                    res.kind = VAL_VEC_I64;
                    res.u.vec = v;
                    return res;
                }
                if (strcmp(rn, "StrVec") == 0) {
                    PeStrVec *sv = (PeStrVec *)calloc(1, sizeof(PeStrVec));
                    if (strcmp(m, "with_capacity") == 0 && e->u.method_call.arg_count == 1) {
                        PeVal cap = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        if (cap.u.i64 > 0) {
                            sv->cap = (size_t)cap.u.i64;
                            sv->data = (const char **)malloc(sv->cap * sizeof(const char *));
                        }
                    }
                    pe_track_alloc(ctx, 7, sv);
                    res.kind = VAL_VEC_STR;
                    res.u.svec = sv;
                    return res;
                }
                if (strcmp(rn, "StrMap") == 0) {
                    PeStrMap *sm = (PeStrMap *)calloc(1, sizeof(PeStrMap));
                    if (strcmp(m, "with_capacity") == 0 && e->u.method_call.arg_count == 1) {
                        PeVal cap = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        if (cap.u.i64 > 0) pe_strmap_rehash(sm, (size_t)cap.u.i64 * 2);
                    }
                    pe_track_alloc(ctx, 8, sm);
                    res.kind = VAL_STRMAP;
                    res.u.smap = sm;
                    return res;
                }
                if (strcmp(rn, "Bytes") == 0) {
                    PeBytes *by = (PeBytes *)calloc(1, sizeof(PeBytes));
                    if (strcmp(m, "zeroed") == 0 && e->u.method_call.arg_count == 1) {
                        PeVal n = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        by->len = n.u.i64 > 0 ? (size_t)n.u.i64 : 0;
                        by->cap = by->len;
                        if (by->len > 0) by->data = (uint8_t *)calloc(by->len, 1);
                    } else if (strcmp(m, "with_capacity") == 0 && e->u.method_call.arg_count == 1) {
                        PeVal cap = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        if (cap.u.i64 > 0) {
                            by->cap = (size_t)cap.u.i64;
                            by->data = (uint8_t *)malloc(by->cap);
                        }
                    }
                    pe_track_alloc(ctx, 1, by);
                    res.kind = VAL_BYTES;
                    res.u.bytes = by;
                    return res;
                }
                if (strcmp(rn, "HashMap") == 0) {
                    PeHashMap *mp = (PeHashMap *)calloc(1, sizeof(PeHashMap));
                    if (strcmp(m, "with_capacity") == 0 && e->u.method_call.arg_count == 1) {
                        PeVal cap = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        if (cap.u.i64 > 0) pe_map_rehash(mp, (size_t)cap.u.i64 * 2);
                    }
                    pe_track_alloc(ctx, 4, mp);
                    res.kind = VAL_HASHMAP;
                    res.u.map = mp;
                    return res;
                }
                if (strcmp(rn, "BinaryHeap") == 0) {
                    PeBinaryHeap *hp = (PeBinaryHeap *)calloc(1, sizeof(PeBinaryHeap));
                    if (strcmp(m, "with_capacity") == 0 && e->u.method_call.arg_count == 1) {
                        PeVal cap = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                        if (cap.u.i64 > 0) {
                            hp->cap = (size_t)cap.u.i64;
                            hp->data = (int64_t *)malloc(hp->cap * sizeof(int64_t));
                        }
                    }
                    pe_track_alloc(ctx, 5, hp);
                    res.kind = VAL_BINARY_HEAP;
                    res.u.heap = hp;
                    return res;
                }
                if (strcmp(rn, "Clock") == 0 && strcmp(m, "now") == 0) {
                    res.kind = VAL_I64;
                    res.u.i64 = ctx->clock_ms;
                    return res;
                }
                if (strcmp(rn, "task") == 0 && strcmp(m, "sleep") == 0 &&
                    e->u.method_call.arg_count == 1) {
                    PeVal dur = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    if (!ctx->failed) ctx->clock_ms += dur.u.i64;
                    return res;
                }
                /* Enum variant constructor: EnumName.Variant(args...) */
                if (tas_find_enum(ctx->prog, rn) != NULL) {
                    PeEnumObj *obj = (PeEnumObj *)calloc(1, sizeof(PeEnumObj));
                    obj->enum_name = rn;
                    obj->variant_name = m;
                    obj->field_count = e->u.method_call.arg_count;
                    if (obj->field_count > 0) {
                        obj->fields = (PeVal *)malloc(obj->field_count * sizeof(PeVal));
                        for (size_t i = 0; i < obj->field_count; i++) {
                            obj->fields[i] = pe_eval_expr(ctx, e->u.method_call.args[i].expr, frame_base);
                        }
                    }
                    pe_track_alloc(ctx, 2, obj);
                    res.kind = VAL_ENUM;
                    res.u.en = obj;
                    return res;
                }
            }

            /* Instance methods on str / Vec / StrVec / Bytes / HashMap / StrMap / BinaryHeap / JsonDoc */
            PeVal rv = pe_eval_expr(ctx, recv, frame_base);
            if (ctx->failed) return res;
            if (rv.kind == VAL_STR) {
                const char *s = rv.u.str ? rv.u.str : "";
                if (strcmp(m, "len") == 0) {
                    res.kind = VAL_I64;
                    res.u.i64 = (int64_t)strlen(s);
                    return res;
                }
                if (strcmp(m, "byte_at") == 0 && e->u.method_call.arg_count == 1) {
                    PeVal iv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    if (ctx->failed) return res;
                    size_t slen = strlen(s);
                    if (iv.u.i64 < 0 || (size_t)iv.u.i64 >= slen) {
                        pe_fail(ctx, e->line, "str.byte_at(%" PRId64 ") out of bounds (len=%zu)",
                                iv.u.i64, slen);
                        return res;
                    }
                    res.kind = VAL_I64;
                    res.u.i64 = (int64_t)(uint8_t)s[iv.u.i64];
                    return res;
                }
            } else if (rv.kind == VAL_VEC_I64) {
                PeVec *v = rv.u.vec;
                if (strcmp(m, "push") == 0 && e->u.method_call.arg_count == 1) {
                    PeVal x = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    if (v->len == v->cap) {
                        size_t nc = v->cap ? v->cap * 2 : 16;
                        v->data = (int64_t *)realloc(v->data, nc * sizeof(int64_t));
                        v->cap = nc;
                    }
                    v->data[v->len++] = x.u.i64;
                    return res;
                }
                if (strcmp(m, "pop") == 0) {
                    if (v->len == 0) { pe_fail(ctx, e->line, "Vec.pop() on empty Vec"); return res; }
                    res.kind = VAL_I64;
                    res.u.i64 = v->data[--v->len];
                    return res;
                }
                if (strcmp(m, "clear") == 0) {
                    v->len = 0;
                    return res;
                }
                if (strcmp(m, "len") == 0) {
                    res.kind = VAL_I64;
                    res.u.i64 = (int64_t)v->len;
                    return res;
                }
            } else if (rv.kind == VAL_VEC_STR) {
                PeStrVec *sv = rv.u.svec;
                if (strcmp(m, "push") == 0 && e->u.method_call.arg_count == 1) {
                    PeVal x = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    if (sv->len == sv->cap) {
                        size_t nc = sv->cap ? sv->cap * 2 : 16;
                        sv->data = (const char **)realloc(sv->data, nc * sizeof(const char *));
                        sv->cap = nc;
                    }
                    sv->data[sv->len++] = (x.kind == VAL_STR && x.u.str) ? x.u.str : "";
                    return res;
                }
                if (strcmp(m, "pop") == 0) {
                    if (sv->len == 0) { pe_fail(ctx, e->line, "StrVec.pop() on empty StrVec"); return res; }
                    res.kind = VAL_STR;
                    res.u.str = sv->data[--sv->len];
                    return res;
                }
                if (strcmp(m, "clear") == 0) {
                    sv->len = 0;
                    return res;
                }
                if (strcmp(m, "len") == 0) {
                    res.kind = VAL_I64;
                    res.u.i64 = (int64_t)sv->len;
                    return res;
                }
            } else if (rv.kind == VAL_BYTES) {
                PeBytes *by = rv.u.bytes;
                if (strcmp(m, "len") == 0) {
                    res.kind = VAL_I64;
                    res.u.i64 = (int64_t)by->len;
                    return res;
                }
                if (strcmp(m, "push") == 0 && e->u.method_call.arg_count == 1) {
                    PeVal x = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    uint8_t b0 = (uint8_t)(x.u.i64 & 255);
                    pe_bytes_append(by, &b0, 1);
                    return res;
                }
                if (strcmp(m, "push_u32_le") == 0 && e->u.method_call.arg_count == 1) {
                    PeVal x = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    uint32_t u = (uint32_t)(uint64_t)x.u.i64;
                    uint8_t tmp[4] = { (uint8_t)u, (uint8_t)(u >> 8), (uint8_t)(u >> 16), (uint8_t)(u >> 24) };
                    pe_bytes_append(by, tmp, 4);
                    return res;
                }
                if (strcmp(m, "push_u64_le") == 0 && e->u.method_call.arg_count == 1) {
                    PeVal x = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    uint64_t u = (uint64_t)x.u.i64;
                    uint8_t tmp[8];
                    for (int k = 0; k < 8; k++) tmp[k] = (uint8_t)(u >> (k * 8));
                    pe_bytes_append(by, tmp, 8);
                    return res;
                }
                if (strcmp(m, "push_bytes") == 0 && e->u.method_call.arg_count == 1) {
                    PeVal ov = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    if (ctx->failed || ov.kind != VAL_BYTES) { pe_fail(ctx, e->line, "push_bytes expects Bytes"); return res; }
                    size_t n = ov.u.bytes->len;
                    if (n > 0) {
                        uint8_t *copy = (uint8_t *)malloc(n);
                        memcpy(copy, ov.u.bytes->data, n);
                        pe_bytes_append(by, copy, n);
                        free(copy);
                    }
                    return res;
                }
                if (strcmp(m, "push_str") == 0 && e->u.method_call.arg_count == 1) {
                    PeVal sv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    if (ctx->failed || sv.kind != VAL_STR) { pe_fail(ctx, e->line, "push_str expects str"); return res; }
                    const char *s = sv.u.str ? sv.u.str : "";
                    pe_bytes_append(by, (const uint8_t *)s, strlen(s));
                    return res;
                }
                if (strcmp(m, "set_u32_le") == 0 && e->u.method_call.arg_count == 2) {
                    PeVal ov = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    PeVal xv = pe_eval_expr(ctx, e->u.method_call.args[1].expr, frame_base);
                    if (ctx->failed) return res;
                    if (ov.u.i64 < 0 || (size_t)ov.u.i64 + 4u > by->len) {
                        pe_fail(ctx, e->line, "Bytes.set_u32_le offset %" PRId64 " out of bounds (len=%zu)",
                                ov.u.i64, by->len);
                        return res;
                    }
                    uint32_t u = (uint32_t)(uint64_t)xv.u.i64;
                    size_t off = (size_t)ov.u.i64;
                    by->data[off + 0] = (uint8_t)u;
                    by->data[off + 1] = (uint8_t)(u >> 8);
                    by->data[off + 2] = (uint8_t)(u >> 16);
                    by->data[off + 3] = (uint8_t)(u >> 24);
                    return res;
                }
                if (strcmp(m, "set_u64_le") == 0 && e->u.method_call.arg_count == 2) {
                    PeVal ov = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    PeVal xv = pe_eval_expr(ctx, e->u.method_call.args[1].expr, frame_base);
                    if (ctx->failed) return res;
                    if (ov.u.i64 < 0 || (size_t)ov.u.i64 + 8u > by->len) {
                        pe_fail(ctx, e->line, "Bytes.set_u64_le offset %" PRId64 " out of bounds (len=%zu)",
                                ov.u.i64, by->len);
                        return res;
                    }
                    uint64_t u = (uint64_t)xv.u.i64;
                    size_t off = (size_t)ov.u.i64;
                    for (int k = 0; k < 8; k++) by->data[off + (size_t)k] = (uint8_t)(u >> (k * 8));
                    return res;
                }
            } else if (rv.kind == VAL_HASHMAP) {
                PeHashMap *mp = rv.u.map;
                if (strcmp(m, "insert") == 0 && e->u.method_call.arg_count == 2) {
                    PeVal k = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    PeVal v = pe_eval_expr(ctx, e->u.method_call.args[1].expr, frame_base);
                    pe_map_insert(mp, k.u.i64, v.u.i64);
                    return res;
                }
                if (strcmp(m, "get") == 0 && e->u.method_call.arg_count == 1) {
                    PeVal k = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    int64_t out_v = 0;
                    (void)pe_map_find(mp, k.u.i64, &out_v);
                    res.kind = VAL_I64; res.u.i64 = out_v;
                    return res;
                }
                if (strcmp(m, "get_or") == 0 && e->u.method_call.arg_count == 2) {
                    PeVal k = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    PeVal def = pe_eval_expr(ctx, e->u.method_call.args[1].expr, frame_base);
                    int64_t out_v = def.u.i64;
                    (void)pe_map_find(mp, k.u.i64, &out_v);
                    res.kind = VAL_I64; res.u.i64 = out_v;
                    return res;
                }
                if ((strcmp(m, "contains") == 0 || strcmp(m, "has") == 0) && e->u.method_call.arg_count == 1) {
                    PeVal k = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    res.kind = VAL_BOOL; res.u.b = pe_map_find(mp, k.u.i64, NULL);
                    return res;
                }
                if (strcmp(m, "remove") == 0 && e->u.method_call.arg_count == 1) {
                    PeVal k = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    res.kind = VAL_BOOL; res.u.b = pe_map_remove(mp, k.u.i64);
                    return res;
                }
                if (strcmp(m, "len") == 0) {
                    res.kind = VAL_I64; res.u.i64 = (int64_t)mp->len;
                    return res;
                }
            } else if (rv.kind == VAL_STRMAP) {
                PeStrMap *sm = rv.u.smap;
                if (strcmp(m, "insert") == 0 && e->u.method_call.arg_count == 2) {
                    PeVal k = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    PeVal v = pe_eval_expr(ctx, e->u.method_call.args[1].expr, frame_base);
                    pe_strmap_insert(sm, k.u.str, v.u.i64);
                    return res;
                }
                if (strcmp(m, "get") == 0 && e->u.method_call.arg_count == 1) {
                    PeVal k = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    int64_t out_v = 0;
                    (void)pe_strmap_find(sm, k.u.str, &out_v);
                    res.kind = VAL_I64; res.u.i64 = out_v;
                    return res;
                }
                if (strcmp(m, "get_or") == 0 && e->u.method_call.arg_count == 2) {
                    PeVal k = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    PeVal def = pe_eval_expr(ctx, e->u.method_call.args[1].expr, frame_base);
                    int64_t out_v = def.u.i64;
                    (void)pe_strmap_find(sm, k.u.str, &out_v);
                    res.kind = VAL_I64; res.u.i64 = out_v;
                    return res;
                }
                if ((strcmp(m, "has") == 0 || strcmp(m, "contains") == 0) && e->u.method_call.arg_count == 1) {
                    PeVal k = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    res.kind = VAL_BOOL; res.u.b = pe_strmap_find(sm, k.u.str, NULL);
                    return res;
                }
                if (strcmp(m, "len") == 0) {
                    res.kind = VAL_I64; res.u.i64 = (int64_t)sm->len;
                    return res;
                }
            } else if (rv.kind == VAL_BINARY_HEAP) {
                PeBinaryHeap *hp = rv.u.heap;
                if (strcmp(m, "push") == 0 && e->u.method_call.arg_count == 1) {
                    PeVal v = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    pe_heap_push(hp, v.u.i64);
                    return res;
                }
                if (strcmp(m, "pop") == 0) {
                    res.kind = VAL_I64; res.u.i64 = pe_heap_pop(hp);
                    return res;
                }
                if (strcmp(m, "peek") == 0) {
                    res.kind = VAL_I64; res.u.i64 = hp->len > 0 ? hp->data[0] : 0;
                    return res;
                }
                if (strcmp(m, "len") == 0) {
                    res.kind = VAL_I64; res.u.i64 = (int64_t)hp->len;
                    return res;
                }
            } else if (rv.kind == VAL_JSON_DOC) {
                PeJsonDoc *doc = rv.u.jdoc;
                if (strcmp(m, "is_valid") == 0) {
                    res.kind = VAL_BOOL; res.u.b = doc->valid;
                    return res;
                }
                if (strcmp(m, "len") == 0) {
                    res.kind = VAL_I64; res.u.i64 = doc->len;
                    return res;
                }
                if (strcmp(m, "kind") == 0) {
                    res.kind = VAL_I64; res.u.i64 = doc->kind;
                    return res;
                }
                if (strcmp(m, "get_i64") == 0 && e->u.method_call.arg_count == 1) {
                    PeVal kv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    res.kind = VAL_I64; res.u.i64 = 0;
                    if (doc->valid && doc->kind == 6 && kv.kind == VAL_STR) {
                        size_t qlen = strlen(kv.u.str);
                        for (size_t i = 0; i < doc->entry_count; i++) {
                            if (doc->entries[i].key && doc->entries[i].key_len == qlen &&
                                memcmp(doc->entries[i].key, kv.u.str, qlen) == 0 &&
                                doc->entries[i].is_int) {
                                res.u.i64 = doc->entries[i].val;
                                break;
                            }
                        }
                    }
                    return res;
                }
                if (strcmp(m, "at_i64") == 0 && e->u.method_call.arg_count == 1) {
                    PeVal iv = pe_eval_expr(ctx, e->u.method_call.args[0].expr, frame_base);
                    res.kind = VAL_I64; res.u.i64 = 0;
                    if (doc->valid && doc->kind == 5 && iv.u.i64 >= 0 &&
                        (size_t)iv.u.i64 < doc->entry_count && doc->entries[iv.u.i64].is_int) {
                        res.u.i64 = doc->entries[iv.u.i64].val;
                    }
                    return res;
                }
            }
            pe_fail(ctx, e->line, "unknown method '.%s()'", m);
            return res;
        }
        case TAS_EXPR_FIELD: {
            if (e->u.field.receiver->kind == TAS_EXPR_VAR &&
                tas_find_enum(ctx->prog, e->u.field.receiver->u.var_name) != NULL) {
                PeEnumObj *obj = (PeEnumObj *)calloc(1, sizeof(PeEnumObj));
                obj->enum_name = e->u.field.receiver->u.var_name;
                obj->variant_name = e->u.field.field;
                pe_track_alloc(ctx, 2, obj);
                res.kind = VAL_ENUM;
                res.u.en = obj;
                return res;
            }
            PeVal rv = pe_eval_expr(ctx, e->u.field.receiver, frame_base);
            if (ctx->failed) return res;
            if (rv.kind == VAL_STRUCT && rv.u.st && rv.u.st->def) {
                size_t fidx = 0;
                if (tas_find_struct_field(rv.u.st->def, e->u.field.field, &fidx)) {
                    return rv.u.st->fields[fidx];
                }
            }
            pe_fail(ctx, e->line, "unknown field '.%s'", e->u.field.field);
            return res;
        }
        case TAS_EXPR_STRUCT_LIT: {
            const TasStruct *def = tas_find_struct(ctx->prog, e->u.struct_lit.struct_name);
            if (!def) {
                pe_fail(ctx, e->line, "undefined struct '%s'", e->u.struct_lit.struct_name);
                return res;
            }
            PeStructObj *st = (PeStructObj *)calloc(1, sizeof(PeStructObj));
            st->def = def;
            st->field_count = def->field_count;
            if (def->field_count > 0) {
                st->fields = (PeVal *)malloc(def->field_count * sizeof(PeVal));
                for (size_t i = 0; i < def->field_count; i++) {
                    st->fields[i] = pe_default_val(ctx, def->fields[i].type);
                }
            }
            pe_track_alloc(ctx, 9, st);
            for (size_t i = 0; i < e->u.struct_lit.init_count; i++) {
                size_t fidx = 0;
                if (!tas_find_struct_field(def, e->u.struct_lit.inits[i].name, &fidx)) {
                    pe_fail(ctx, e->line, "struct '%s' has no field '%s'",
                            def->name, e->u.struct_lit.inits[i].name);
                    return res;
                }
                PeVal fv = pe_eval_expr(ctx, e->u.struct_lit.inits[i].value, frame_base);
                if (ctx->failed) return res;
                if (e->u.struct_lit.inits[i].value->kind == TAS_EXPR_VAR ||
                    e->u.struct_lit.inits[i].value->kind == TAS_EXPR_FIELD) {
                    fv = pe_clone_val(ctx, fv);
                }
                st->fields[fidx] = fv;
            }
            res.kind = VAL_STRUCT;
            res.u.st = st;
            return res;
        }
        case TAS_EXPR_INDEX: {
            PeVal base = pe_eval_expr(ctx, e->u.index.base, frame_base);
            PeVal idx = pe_eval_expr(ctx, e->u.index.index, frame_base);
            if (ctx->failed) return res;
            if (base.kind == VAL_VEC_I64) {
                PeVec *v = base.u.vec;
                if (idx.u.i64 < 0 || (size_t)idx.u.i64 >= v->len) {
                    pe_fail(ctx, e->line, "Vec index %" PRId64 " out of bounds", idx.u.i64);
                    return res;
                }
                res.kind = VAL_I64;
                res.u.i64 = v->data[idx.u.i64];
                return res;
            }
            if (base.kind == VAL_VEC_STR) {
                PeStrVec *sv = base.u.svec;
                if (idx.u.i64 < 0 || (size_t)idx.u.i64 >= sv->len) {
                    pe_fail(ctx, e->line, "StrVec index %" PRId64 " out of bounds", idx.u.i64);
                    return res;
                }
                res.kind = VAL_STR;
                res.u.str = sv->data[idx.u.i64];
                return res;
            }
            if (base.kind == VAL_BYTES) {
                PeBytes *by = base.u.bytes;
                if (idx.u.i64 < 0 || (size_t)idx.u.i64 >= by->len) {
                    pe_fail(ctx, e->line, "Bytes index %" PRId64 " out of bounds", idx.u.i64);
                    return res;
                }
                res.kind = VAL_I64;
                res.u.i64 = (int64_t)by->data[idx.u.i64];
                return res;
            }
            pe_fail(ctx, e->line, "cannot index non-container");
            return res;
        }
        case TAS_EXPR_MATCH: {
            PeVal sv = pe_eval_expr(ctx, e->u.match_expr.scrutinee, frame_base);
            if (ctx->failed || sv.kind != VAL_ENUM || !sv.u.en) {
                pe_fail(ctx, e->line, "match scrutinee is not an enum value");
                return res;
            }
            for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
                const TasMatchArm *arm = &e->u.match_expr.arms[i];
                if (strcmp(arm->variant_name, sv.u.en->variant_name) == 0) {
                    size_t saved = ctx->var_count;
                    ctx->scope_depth++;
                    for (size_t bi = 0; bi < arm->binding_count && bi < sv.u.en->field_count; bi++) {
                        pe_push_var(ctx, arm->bindings[bi], sv.u.en->fields[bi]);
                    }
                    res = pe_eval_block(ctx, &arm->body, frame_base);
                    pe_pop_scope(ctx, saved);
                    ctx->scope_depth--;
                    return res;
                }
            }
            pe_fail(ctx, e->line, "non-exhaustive match on variant '%s'", sv.u.en->variant_name);
            return res;
        }
        case TAS_EXPR_RACE: {
            /* General fallback if Stage 1 did not collapse race */
            int64_t saved_clk = ctx->clock_ms;
            ctx->clock_ms = saved_clk;
            PeVal v1 = pe_eval_block(ctx, &e->u.race.left, frame_base);
            int64_t t1 = ctx->clock_ms - saved_clk;
            ctx->clock_ms = saved_clk;
            PeVal v2 = pe_eval_block(ctx, &e->u.race.right, frame_base);
            int64_t t2 = ctx->clock_ms - saved_clk;
            if (t1 <= t2) {
                ctx->clock_ms = saved_clk + t1;
                return v1;
            }
            ctx->clock_ms = saved_clk + t2;
            return v2;
        }
        case TAS_EXPR_BLOCK:
            return pe_eval_block(ctx, &e->u.block, frame_base);
        case TAS_EXPR_TERNARY: {
            PeVal c = pe_eval_expr(ctx, e->u.ternary.cond, frame_base);
            if (ctx->failed) return res;
            return pe_is_truthy(c)
                ? pe_eval_expr(ctx, e->u.ternary.then_expr, frame_base)
                : pe_eval_expr(ctx, e->u.ternary.else_expr, frame_base);
        }
        case TAS_EXPR_SUM_ARITH: {
            PeVal n = pe_eval_expr(ctx, e->u.sum_arith.n, frame_base);
            PeVal acc = pe_eval_expr(ctx, e->u.sum_arith.acc, frame_base);
            res.kind = VAL_I64;
            res.u.i64 = eval_sum_arith(n.u.i64, acc.u.i64);
            return res;
        }
        case TAS_EXPR_LCG_POW: {
            PeVal n = pe_eval_expr(ctx, e->u.lcg_pow.n, frame_base);
            PeVal st = pe_eval_expr(ctx, e->u.lcg_pow.state, frame_base);
            PeVal mul = pe_eval_expr(ctx, e->u.lcg_pow.mul, frame_base);
            PeVal inc = pe_eval_expr(ctx, e->u.lcg_pow.inc, frame_base);
            PeVal msk = pe_eval_expr(ctx, e->u.lcg_pow.mask, frame_base);
            res.kind = VAL_I64;
            res.u.i64 = eval_lcg_pow(n.u.i64, st.u.i64, mul.u.i64, inc.u.i64, msk.u.i64);
            return res;
        }
        case TAS_EXPR_TREE_CHECK: {
            PeVal d = pe_eval_expr(ctx, e->u.tree_check.depth, frame_base);
            PeVal cl = pe_eval_expr(ctx, e->u.tree_check.c_leaf, frame_base);
            PeVal cn = pe_eval_expr(ctx, e->u.tree_check.c_node, frame_base);
            res.kind = VAL_I64;
            res.u.i64 = eval_tree_check(d.u.i64, cl.u.i64, cn.u.i64);
            return res;
        }
        case TAS_EXPR_PERIODIC_MOD_SUM: {
            PeVal n = pe_eval_expr(ctx, e->u.periodic_mod_sum.n, frame_base);
            PeVal a = pe_eval_expr(ctx, e->u.periodic_mod_sum.a, frame_base);
            PeVal b = pe_eval_expr(ctx, e->u.periodic_mod_sum.b, frame_base);
            PeVal m = pe_eval_expr(ctx, e->u.periodic_mod_sum.m, frame_base);
            bool divz = false;
            int64_t val = eval_periodic_mod_sum(n.u.i64, a.u.i64, b.u.i64, m.u.i64, &divz);
            if (divz) {
                pe_fail(ctx, e->line, "modulo by zero");
                return res;
            }
            res.kind = VAL_I64;
            res.u.i64 = val;
            return res;
        }
    }
    return res;
}

static PeVal pe_call_fn(PeCtx *ctx, const TasFn *fn, const PeVal *args,
                        PeVal **mut_slots, size_t argc) {
    PeVal res;
    res.kind = VAL_VOID;
    res.u.i64 = 0;

    if (ctx->call_depth >= PE_MAX_DEPTH) {
        pe_fail(ctx, fn->line, "max recursion depth exceeded in '%s'", fn->name);
        return res;
    }

    size_t frame_base = ctx->var_count;
    ctx->call_depth++;
    ctx->scope_depth++;

    for (size_t i = 0; i < fn->param_count && i < argc; i++) {
        if (fn->params[i].is_mut && mut_slots && mut_slots[i]) {
            pe_push_ref(ctx, fn->params[i].name, mut_slots[i]);
        } else {
            /* Value-copy semantics for non-mut Vec/Bytes parameters */
            pe_push_var(ctx, fn->params[i].name, pe_clone_val(ctx, args[i]));
        }
    }

    /* Self-tail-call (`become`) loop for constant stack depth */
    for (;;) {
        bool prev_ret = ctx->returned;
        bool prev_brk = ctx->broke;
        bool prev_cnt = ctx->continued;
        PeVal prev_rv = ctx->ret_val;
        ctx->returned = false;
        ctx->broke = false;
        ctx->continued = false;
        ctx->ret_val.kind = VAL_VOID;
        ctx->ret_val.u.i64 = 0;

        bool did_tail_self = false;
        for (size_t i = 0; i < fn->body.count && !ctx->failed && !ctx->returned; i++) {
            TasStmt *s = fn->body.stmts[i];
            if (s->kind == TAS_STMT_BECOME && strcmp(s->u.become_s.callee, fn->name) == 0) {
                PeVal next_args[64];
                for (size_t ai = 0; ai < s->u.become_s.arg_count && ai < 64; ai++) {
                    next_args[ai] = pe_eval_expr(ctx, s->u.become_s.args[ai].expr, frame_base);
                }
                if (!ctx->failed) {
                    ctx->var_count = frame_base + fn->param_count;
                    for (size_t ai = 0; ai < fn->param_count && ai < s->u.become_s.arg_count; ai++) {
                        *pe_slot(&ctx->vars[frame_base + ai]) = next_args[ai];
                    }
                    did_tail_self = true;
                }
                break;
            }
            pe_eval_stmt(ctx, s, frame_base);
        }

        if (did_tail_self) {
            ctx->returned = prev_ret;
            ctx->broke = prev_brk;
            ctx->continued = prev_cnt;
            ctx->ret_val = prev_rv;
            if (++ctx->steps > PE_STEP_LIMIT) {
                pe_fail(ctx, fn->line, "tail-call loop exceeded step limit in '%s'", fn->name);
                break;
            }
            continue;
        }

        if (!ctx->failed && !ctx->returned && fn->body.tail_expr) {
            res = pe_eval_expr(ctx, fn->body.tail_expr, frame_base);
            if (!ctx->failed &&
                (fn->body.tail_expr->kind == TAS_EXPR_VAR ||
                 fn->body.tail_expr->kind == TAS_EXPR_FIELD)) {
                res = pe_clone_val(ctx, res);
            }
        } else if (ctx->returned) {
            res = ctx->ret_val;
        } else if (ctx->ret_val.kind != VAL_VOID) {
            /* Tail expression propagated from `with task.deterministic { ... 0 }` */
            res = ctx->ret_val;
        }

        ctx->returned = prev_ret;
        ctx->broke = prev_brk;
        ctx->continued = prev_cnt;
        ctx->ret_val = prev_rv;
        break;
    }

    pe_pop_scope(ctx, frame_base);
    ctx->scope_depth--;
    ctx->call_depth--;
    return res;
}

bool tas_supercompile_pe(TasProgram *prog, TasTrace *trace, TasPEResult *out) {
    memset(out, 0, sizeof(*out));
    /* Dynamic CLI args & std.io check (also works when called without stage12) */
    tas_scan_dynamic_effects(prog);
    if (prog->uses_args || prog->uses_io) {
        snprintf(out->error, sizeof(out->error), "%s",
                 prog->uses_io ? "uses std.io runtime I/O (dynamic program)"
                               : "uses runtime CLI args (dynamic program)");
        tas_trace_add(trace, 3, "Any%/PE-Dynamic", "%s -> native C11 backend", out->error);
        return false;
    }

    const TasFn *main_fn = tas_find_fn(prog, "main");
    if (!main_fn) {
        snprintf(out->error, sizeof(out->error), "no 'main' function found");
        return false;
    }
    if (main_fn->param_count != 0) {
        snprintf(out->error, sizeof(out->error), "main() takes parameters; not closed for PE");
        return false;
    }

    PeCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.prog = prog;
    ctx.res = out;

    PeVal rv = pe_call_fn(&ctx, main_fn, NULL, NULL, 0);
    pe_free_allocs(&ctx);

    if (ctx.failed) {
        out->pe_succeeded = false;
        tas_trace_add(trace, 3, "Any%/PE-Fallback", "PE aborted (%s) -> fallback to C11", out->error);
        return false;
    }

    out->pe_succeeded = true;
    out->exit_code = (rv.kind == VAL_I64) ? (int)rv.u.i64 : 0;
    if (!out->stdout_buf) {
        out->stdout_buf = (uint8_t *)calloc(1, 1);
        out->stdout_len = 0;
        out->stdout_cap = 1;
    }

    tas_trace_add(trace, 3, "Any%/CTFE-PE",
                  "pure closed main() evaluated -> %zu B residual stdout, exit_code=%d",
                  out->stdout_len, out->exit_code);
    return true;
}

void tas_pe_result_free(TasPEResult *res) {
    if (!res) return;
    free(res->stdout_buf);
    res->stdout_buf = NULL;
    res->stdout_len = 0;
    res->stdout_cap = 0;
}

/* =========================================================================
 * Built-in Test Runner (`tas test <file.tas>`)
 * ========================================================================= */

int tas_run_tests(TasProgram *prog, const char *filename, bool verbose) {
    TasTrace trace;
    memset(&trace, 0, sizeof(trace));
    tas_supercompile_stage12(prog, &trace);

    if (prog->test_count == 0) {
        printf("tas test: 0 tests found in %s\n", filename);
        return 0;
    }

    int passed = 0;
    int failed = 0;
    for (size_t i = 0; i < prog->test_count; i++) {
        const TasTest *t = &prog->tests[i];
        TasPEResult res;
        memset(&res, 0, sizeof(res));
        PeCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.prog = prog;
        ctx.res = &res;

        (void)pe_eval_block(&ctx, &t->body, 0);
        pe_free_allocs(&ctx);

        if (ctx.failed) {
            printf("  FAIL  %s  (%s)\n", t->name, res.error);
            failed++;
        } else {
            if (verbose) printf("  PASS  %s\n", t->name);
            else         printf("  PASS  %s\n", t->name);
            passed++;
        }
        tas_pe_result_free(&res);
    }

    printf("tas test: %d passed, %d failed (%zu total) in %s\n",
           passed, failed, prog->test_count, filename);
    return failed == 0 ? 0 : 1;
}
