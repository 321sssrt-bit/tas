#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct Tree {
    struct Tree *left;
    struct Tree *right;
} Tree;

typedef struct ArenaChunk {
    struct ArenaChunk *next;
    size_t used;
    size_t cap;
    Tree nodes[];
} ArenaChunk;

typedef struct {
    ArenaChunk *head;
} Arena;

static Arena arena_new(void) {
    Arena a = { NULL };
    return a;
}

static Tree *arena_alloc(Arena *a) {
    if (!a->head || a->head->used == a->head->cap) {
        size_t cap = a->head ? a->head->cap * 2 : 1024;
        if (cap > 65536) cap = 65536;
        ArenaChunk *c = (ArenaChunk *)malloc(sizeof(ArenaChunk) + cap * sizeof(Tree));
        if (!c) abort();
        c->next = a->head;
        c->used = 0;
        c->cap = cap;
        a->head = c;
    }
    return &a->head->nodes[a->head->used++];
}

static void arena_free(Arena *a) {
    ArenaChunk *c = a->head;
    while (c) {
        ArenaChunk *next = c->next;
        free(c);
        c = next;
    }
    a->head = NULL;
}

static Tree *make_tree(Arena *a, int64_t depth) {
    Tree *t = arena_alloc(a);
    if (depth <= 0) {
        t->left = NULL;
        t->right = NULL;
        return t;
    }
    t->left = make_tree(a, depth - 1);
    t->right = make_tree(a, depth - 1);
    return t;
}

static int64_t check_tree(const Tree *t) {
    if (!t->left) return 1;
    return 1 + check_tree(t->left) + check_tree(t->right);
}

int main(void) {
    const int64_t min_depth = 4;
    const int64_t max_depth = 18;
    int64_t total = 0;

    {
        Arena stretch_arena = arena_new();
        Tree *stretch = make_tree(&stretch_arena, max_depth + 1);
        total += check_tree(stretch);
        arena_free(&stretch_arena);
    }

    {
        Arena long_arena = arena_new();
        Tree *long_lived = make_tree(&long_arena, max_depth);
        for (int64_t depth = min_depth; depth <= max_depth; depth += 2) {
            int64_t iters = 1LL << (max_depth - depth + min_depth);
            int64_t sum = 0;
            for (int64_t i = 0; i < iters; i++) {
                Arena tmp_arena = arena_new();
                Tree *t = make_tree(&tmp_arena, depth);
                sum += check_tree(t);
                arena_free(&tmp_arena);
            }
            total += sum;
        }
        total += check_tree(long_lived);
        arena_free(&long_arena);
    }

    printf("%lld\n", (long long)total);
    return 0;
}
