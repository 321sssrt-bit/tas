#include "tas.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

void tas_lexer_init(TasLexer *lx, const char *src, size_t len) {
    lx->src = src;
    lx->pos = 0;
    lx->len = len;
    lx->line = 1;
    lx->error[0] = '\0';
}

static char peek(const TasLexer *lx, size_t off) {
    if (lx->pos + off >= lx->len) return '\0';
    return lx->src[lx->pos + off];
}

static char advance(TasLexer *lx) {
    if (lx->pos >= lx->len) return '\0';
    char c = lx->src[lx->pos++];
    if (c == '\n') lx->line++;
    return c;
}

static TasTok make_tok(TasTokKind kind, const char *start, size_t len, int line) {
    TasTok t;
    t.kind = kind;
    t.start = start;
    t.len = len;
    t.int_val = 0;
    t.line = line;
    return t;
}

static TasTokKind lookup_keyword(const char *s, size_t len) {
    switch (len) {
        case 2:
            if (memcmp(s, "fn", 2) == 0) return TOK_FN;
            if (memcmp(s, "if", 2) == 0) return TOK_IF;
            if (memcmp(s, "in", 2) == 0) return TOK_IN;
            break;
        case 3:
            if (memcmp(s, "pub", 3) == 0) return TOK_PUB;
            if (memcmp(s, "use", 3) == 0) return TOK_USE;
            if (memcmp(s, "let", 3) == 0) return TOK_LET;
            if (memcmp(s, "var", 3) == 0) return TOK_VAR;
            if (memcmp(s, "mut", 3) == 0) return TOK_MUT;
            if (memcmp(s, "for", 3) == 0) return TOK_FOR;
            break;
        case 4:
            if (memcmp(s, "enum", 4) == 0) return TOK_ENUM;
            if (memcmp(s, "test", 4) == 0) return TOK_TEST;
            if (memcmp(s, "else", 4) == 0) return TOK_ELSE;
            if (memcmp(s, "with", 4) == 0) return TOK_WITH;
            if (memcmp(s, "true", 4) == 0) return TOK_TRUE;
            break;
        case 5:
            if (memcmp(s, "while", 5) == 0) return TOK_WHILE;
            if (memcmp(s, "match", 5) == 0) return TOK_MATCH;
            if (memcmp(s, "false", 5) == 0) return TOK_FALSE;
            if (memcmp(s, "break", 5) == 0) return TOK_BREAK;
            break;
        case 6:
            if (memcmp(s, "return", 6) == 0) return TOK_RETURN;
            if (memcmp(s, "become", 6) == 0) return TOK_BECOME;
            if (memcmp(s, "assert", 6) == 0) return TOK_ASSERT;
            if (memcmp(s, "struct", 6) == 0) return TOK_STRUCT;
            break;
        case 8:
            if (memcmp(s, "continue", 8) == 0) return TOK_CONTINUE;
            break;
        case 9:
            if (memcmp(s, "assert_eq", 9) == 0) return TOK_ASSERT_EQ;
            break;
        default:
            break;
    }
    return TOK_IDENT;
}

TasTok tas_lexer_next(TasLexer *lx) {
    for (;;) {
        char c = peek(lx, 0);
        if (c == ' ' || c == '\t' || c == '\r') {
            advance(lx);
            continue;
        }
        /* Line comment */
        if (c == '/' && peek(lx, 1) == '/') {
            while (lx->pos < lx->len && peek(lx, 0) != '\n') {
                advance(lx);
            }
            continue;
        }
        /* Block comment (supports nesting) */
        if (c == '/' && peek(lx, 1) == '*') {
            advance(lx);
            advance(lx);
            int depth = 1;
            while (lx->pos < lx->len && depth > 0) {
                if (peek(lx, 0) == '/' && peek(lx, 1) == '*') {
                    advance(lx);
                    advance(lx);
                    depth++;
                } else if (peek(lx, 0) == '*' && peek(lx, 1) == '/') {
                    advance(lx);
                    advance(lx);
                    depth--;
                } else {
                    advance(lx);
                }
            }
            continue;
        }
        break;
    }

    int line = lx->line;
    if (lx->pos >= lx->len) {
        return make_tok(TOK_EOF, lx->src + lx->pos, 0, line);
    }

    const char *start = lx->src + lx->pos;
    char c = advance(lx);

    if (c == '\n') {
        return make_tok(TOK_NEWLINE, start, 1, line);
    }

    /* Identifiers and keywords */
    if (isalpha((unsigned char)c) || c == '_') {
        while (lx->pos < lx->len) {
            char ch = peek(lx, 0);
            if (isalnum((unsigned char)ch) || ch == '_') {
                advance(lx);
            } else {
                break;
            }
        }
        size_t len = (size_t)((lx->src + lx->pos) - start);
        return make_tok(lookup_keyword(start, len), start, len, line);
    }

    /* Integer & Duration literals (decimal w/ `_`, hex `0x...`, optional `.ms`) */
    if (isdigit((unsigned char)c)) {
        uint64_t val = 0;
        if (c == '0' && (peek(lx, 0) == 'x' || peek(lx, 0) == 'X')) {
            advance(lx);
            while (lx->pos < lx->len) {
                char ch = peek(lx, 0);
                if (ch == '_') {
                    advance(lx);
                } else if (isxdigit((unsigned char)ch)) {
                    advance(lx);
                    uint64_t d = (ch >= '0' && ch <= '9') ? (uint64_t)(ch - '0')
                               : (ch >= 'a' && ch <= 'f') ? (uint64_t)(10 + ch - 'a')
                                                          : (uint64_t)(10 + ch - 'A');
                    val = (val << 4) | d;
                } else {
                    break;
                }
            }
        } else {
            val = (uint64_t)(c - '0');
            while (lx->pos < lx->len) {
                char ch = peek(lx, 0);
                if (ch == '_') {
                    advance(lx);
                } else if (isdigit((unsigned char)ch)) {
                    advance(lx);
                    val = val * 10ULL + (uint64_t)(ch - '0');
                } else {
                    break;
                }
            }
        }
        TasTokKind kind = TOK_INT;
        if (peek(lx, 0) == '.' && peek(lx, 1) == 'm' && peek(lx, 2) == 's' &&
            !(isalnum((unsigned char)peek(lx, 3)) || peek(lx, 3) == '_')) {
            advance(lx);
            advance(lx);
            advance(lx);
            kind = TOK_DURATION;
        }
        size_t len = (size_t)((lx->src + lx->pos) - start);
        TasTok t = make_tok(kind, start, len, line);
        t.int_val = (int64_t)val;
        return t;
    }

    /* String literals */
    if (c == '"') {
        while (lx->pos < lx->len) {
            char ch = advance(lx);
            if (ch == '\\' && lx->pos < lx->len) {
                advance(lx);
            } else if (ch == '"') {
                size_t len = (size_t)((lx->src + lx->pos) - start);
                return make_tok(TOK_STR, start, len, line);
            }
        }
        snprintf(lx->error, sizeof(lx->error), "line %d: unterminated string literal", line);
        return make_tok(TOK_EOF, start, 0, line);
    }

    /* Multi-character & single-character operators */
    switch (c) {
        case '(': return make_tok(TOK_LPAREN, start, 1, line);
        case ')': return make_tok(TOK_RPAREN, start, 1, line);
        case '{': return make_tok(TOK_LBRACE, start, 1, line);
        case '}': return make_tok(TOK_RBRACE, start, 1, line);
        case '[': return make_tok(TOK_LBRACKET, start, 1, line);
        case ']': return make_tok(TOK_RBRACKET, start, 1, line);
        case ',': return make_tok(TOK_COMMA, start, 1, line);
        case ':': return make_tok(TOK_COLON, start, 1, line);
        case ';': return make_tok(TOK_SEMI, start, 1, line);
        case '^': return make_tok(TOK_CARET, start, 1, line);
        case '%': return make_tok(TOK_PERCENT, start, 1, line);
        case '/': return make_tok(TOK_SLASH, start, 1, line);
        case '.':
            if (peek(lx, 0) == '.') {
                advance(lx);
                if (peek(lx, 0) == '=') {
                    advance(lx);
                    return make_tok(TOK_DOTDOTEQ, start, 3, line);
                }
                return make_tok(TOK_DOTDOT, start, 2, line);
            }
            return make_tok(TOK_DOT, start, 1, line);
        case '+':
            if (peek(lx, 0) == '=') {
                advance(lx);
                return make_tok(TOK_PLUSEQ, start, 2, line);
            }
            return make_tok(TOK_PLUS, start, 1, line);
        case '-':
            if (peek(lx, 0) == '>') {
                advance(lx);
                return make_tok(TOK_ARROW, start, 2, line);
            }
            if (peek(lx, 0) == '=') {
                advance(lx);
                return make_tok(TOK_MINUSEQ, start, 2, line);
            }
            return make_tok(TOK_MINUS, start, 1, line);
        case '*':
            if (peek(lx, 0) == '=') {
                advance(lx);
                return make_tok(TOK_STAREQ, start, 2, line);
            }
            return make_tok(TOK_STAR, start, 1, line);
        case '=':
            if (peek(lx, 0) == '=') {
                advance(lx);
                return make_tok(TOK_EQEQ, start, 2, line);
            }
            if (peek(lx, 0) == '>') {
                advance(lx);
                return make_tok(TOK_FATARROW, start, 2, line);
            }
            return make_tok(TOK_EQ, start, 1, line);
        case '!':
            if (peek(lx, 0) == '=') {
                advance(lx);
                return make_tok(TOK_NE, start, 2, line);
            }
            return make_tok(TOK_BANG, start, 1, line);
        case '<':
            if (peek(lx, 0) == '=') {
                advance(lx);
                return make_tok(TOK_LE, start, 2, line);
            }
            if (peek(lx, 0) == '<') {
                advance(lx);
                return make_tok(TOK_SHL, start, 2, line);
            }
            return make_tok(TOK_LT, start, 1, line);
        case '>':
            if (peek(lx, 0) == '=') {
                advance(lx);
                return make_tok(TOK_GE, start, 2, line);
            }
            if (peek(lx, 0) == '>') {
                advance(lx);
                return make_tok(TOK_SHR, start, 2, line);
            }
            return make_tok(TOK_GT, start, 1, line);
        case '&':
            if (peek(lx, 0) == '&') {
                advance(lx);
                return make_tok(TOK_ANDAND, start, 2, line);
            }
            return make_tok(TOK_AMP, start, 1, line);
        case '|':
            if (peek(lx, 0) == '|') {
                advance(lx);
                return make_tok(TOK_OROR, start, 2, line);
            }
            return make_tok(TOK_PIPE, start, 1, line);
        default:
            snprintf(lx->error, sizeof(lx->error),
                     "line %d: unexpected character '%c' (0x%02x)",
                     line, isprint((unsigned char)c) ? c : '?', (unsigned char)c);
            return make_tok(TOK_EOF, start, 0, line);
    }
}
