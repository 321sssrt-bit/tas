#include "tas.h"

#include <stdlib.h>
#include <string.h>

#define TAS_ARENA_DEFAULT_CHUNK (64 * 1024)

void tas_arena_init(TasArena *a) {
    a->head = NULL;
}

void *tas_arena_alloc(TasArena *a, size_t size) {
    if (size == 0) size = 1;
    size = (size + 7U) & ~(size_t)7U;

    TasArenaChunk *c = a->head;
    if (!c || c->used + size > c->cap) {
        size_t cap = size > TAS_ARENA_DEFAULT_CHUNK ? size : TAS_ARENA_DEFAULT_CHUNK;
        c = (TasArenaChunk *)malloc(sizeof(TasArenaChunk) + cap);
        if (!c) return NULL;
        c->next = a->head;
        c->used = 0;
        c->cap = cap;
        a->head = c;
    }
    void *ptr = c->data + c->used;
    c->used += size;
    memset(ptr, 0, size);
    return ptr;
}

char *tas_arena_strndup(TasArena *a, const char *s, size_t len) {
    char *out = (char *)tas_arena_alloc(a, len + 1);
    if (!out) return NULL;
    if (len > 0) memcpy(out, s, len);
    out[len] = '\0';
    return out;
}

char *tas_arena_strdup(TasArena *a, const char *s) {
    if (!s) return NULL;
    return tas_arena_strndup(a, s, strlen(s));
}

void tas_arena_free(TasArena *a) {
    TasArenaChunk *c = a->head;
    while (c) {
        TasArenaChunk *next = c->next;
        free(c);
        c = next;
    }
    a->head = NULL;
}

TasProgram *tas_program_new(void) {
    TasProgram *prog = (TasProgram *)calloc(1, sizeof(TasProgram));
    if (!prog) return NULL;
    tas_arena_init(&prog->arena);
    return prog;
}

void tas_program_free(TasProgram *prog) {
    if (!prog) return;
    tas_arena_free(&prog->arena);
    free(prog);
}

TasExpr *tas_expr_new(TasProgram *prog, TasExprKind kind, int line) {
    TasExpr *e = (TasExpr *)tas_arena_alloc(&prog->arena, sizeof(TasExpr));
    if (!e) return NULL;
    e->kind = kind;
    e->line = line;
    return e;
}

TasStmt *tas_stmt_new(TasProgram *prog, TasStmtKind kind, int line) {
    TasStmt *s = (TasStmt *)tas_arena_alloc(&prog->arena, sizeof(TasStmt));
    if (!s) return NULL;
    s->kind = kind;
    s->line = line;
    return s;
}

TasFn *tas_find_fn(const TasProgram *prog, const char *name) {
    if (!prog || !name) return NULL;
    for (size_t i = 0; i < prog->fn_count; i++) {
        if (strcmp(prog->fns[i].name, name) == 0) {
            return &prog->fns[i];
        }
    }
    return NULL;
}

TasEnum *tas_find_enum(const TasProgram *prog, const char *name) {
    if (!prog || !name) return NULL;
    for (size_t i = 0; i < prog->enum_count; i++) {
        if (strcmp(prog->enums[i].name, name) == 0) {
            return &prog->enums[i];
        }
    }
    return NULL;
}

TasStruct *tas_find_struct(const TasProgram *prog, const char *name) {
    if (!prog || !name) return NULL;
    for (size_t i = 0; i < prog->struct_count; i++) {
        if (strcmp(prog->structs[i].name, name) == 0) {
            return &prog->structs[i];
        }
    }
    return NULL;
}

const TasStructField *tas_find_struct_field(const TasStruct *st, const char *name, size_t *out_idx) {
    if (!st || !name) return NULL;
    for (size_t i = 0; i < st->field_count; i++) {
        if (strcmp(st->fields[i].name, name) == 0) {
            if (out_idx) *out_idx = i;
            return &st->fields[i];
        }
    }
    return NULL;
}
