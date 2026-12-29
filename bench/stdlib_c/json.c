#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const uint8_t *buf;
    size_t len;
    size_t pos;
    int depth;
} JsonParser;

static void skip_ws(JsonParser *p) {
    while (p->pos < p->len) {
        uint8_t c = p->buf[p->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') p->pos++;
        else break;
    }
}

static int parse_string(JsonParser *p) {
    if (p->pos >= p->len || p->buf[p->pos] != '"') return 0;
    p->pos++;
    while (p->pos < p->len) {
        uint8_t c = p->buf[p->pos++];
        if (c == '"') return 1;
        if (c < 0x20u) return 0;
        if (c == '\\') {
            if (p->pos >= p->len) return 0;
            uint8_t e = p->buf[p->pos++];
            switch (e) {
                case '"': case '\\': case '/': case 'b':
                case 'f': case 'n': case 'r': case 't':
                    break;
                case 'u':
                    if (p->pos + 4u > p->len) return 0;
                    for (int k = 0; k < 4; k++) {
                        if (!isxdigit(p->buf[p->pos++])) return 0;
                    }
                    break;
                default:
                    return 0;
            }
        }
    }
    return 0;
}

static int parse_number(JsonParser *p) {
    if (p->pos < p->len && p->buf[p->pos] == '-') p->pos++;
    if (p->pos >= p->len) return 0;
    if (p->buf[p->pos] == '0') {
        p->pos++;
    } else if (p->buf[p->pos] >= '1' && p->buf[p->pos] <= '9') {
        while (p->pos < p->len && p->buf[p->pos] >= '0' && p->buf[p->pos] <= '9') p->pos++;
    } else {
        return 0;
    }
    if (p->pos < p->len && p->buf[p->pos] == '.') {
        p->pos++;
        if (p->pos >= p->len || p->buf[p->pos] < '0' || p->buf[p->pos] > '9') return 0;
        while (p->pos < p->len && p->buf[p->pos] >= '0' && p->buf[p->pos] <= '9') p->pos++;
    }
    if (p->pos < p->len && (p->buf[p->pos] == 'e' || p->buf[p->pos] == 'E')) {
        p->pos++;
        if (p->pos < p->len && (p->buf[p->pos] == '+' || p->buf[p->pos] == '-')) p->pos++;
        if (p->pos >= p->len || p->buf[p->pos] < '0' || p->buf[p->pos] > '9') return 0;
        while (p->pos < p->len && p->buf[p->pos] >= '0' && p->buf[p->pos] <= '9') p->pos++;
    }
    return 1;
}

static int parse_value(JsonParser *p, int64_t *root_len_out);

static int parse_array(JsonParser *p, int64_t *count_out) {
    p->pos++; /* '[' */
    if (++p->depth > 512) return 0;
    skip_ws(p);
    int64_t count = 0;
    if (p->pos < p->len && p->buf[p->pos] == ']') {
        p->pos++;
        p->depth--;
        if (count_out) *count_out = 0;
        return 1;
    }
    for (;;) {
        if (!parse_value(p, NULL)) return 0;
        count++;
        skip_ws(p);
        if (p->pos >= p->len) return 0;
        if (p->buf[p->pos] == ']') {
            p->pos++;
            p->depth--;
            if (count_out) *count_out = count;
            return 1;
        }
        if (p->buf[p->pos] != ',') return 0;
        p->pos++;
        skip_ws(p);
    }
}

static int parse_object(JsonParser *p, int64_t *count_out) {
    p->pos++; /* '{' */
    if (++p->depth > 512) return 0;
    skip_ws(p);
    int64_t count = 0;
    if (p->pos < p->len && p->buf[p->pos] == '}') {
        p->pos++;
        p->depth--;
        if (count_out) *count_out = 0;
        return 1;
    }
    for (;;) {
        if (!parse_string(p)) return 0;
        skip_ws(p);
        if (p->pos >= p->len || p->buf[p->pos] != ':') return 0;
        p->pos++;
        skip_ws(p);
        if (!parse_value(p, NULL)) return 0;
        count++;
        skip_ws(p);
        if (p->pos >= p->len) return 0;
        if (p->buf[p->pos] == '}') {
            p->pos++;
            p->depth--;
            if (count_out) *count_out = count;
            return 1;
        }
        if (p->buf[p->pos] != ',') return 0;
        p->pos++;
        skip_ws(p);
    }
}

static int parse_value(JsonParser *p, int64_t *root_len_out) {
    skip_ws(p);
    if (p->pos >= p->len) return 0;
    uint8_t c = p->buf[p->pos];
    if (c == '[') return parse_array(p, root_len_out);
    if (c == '{') return parse_object(p, root_len_out);
    if (c == '"') {
        if (root_len_out) *root_len_out = 0;
        return parse_string(p);
    }
    if (c == 't') {
        if (p->pos + 4u <= p->len && memcmp(p->buf + p->pos, "true", 4) == 0) {
            p->pos += 4u;
            if (root_len_out) *root_len_out = 0;
            return 1;
        }
        return 0;
    }
    if (c == 'f') {
        if (p->pos + 5u <= p->len && memcmp(p->buf + p->pos, "false", 5) == 0) {
            p->pos += 5u;
            if (root_len_out) *root_len_out = 0;
            return 1;
        }
        return 0;
    }
    if (c == 'n') {
        if (p->pos + 4u <= p->len && memcmp(p->buf + p->pos, "null", 4) == 0) {
            p->pos += 4u;
            if (root_len_out) *root_len_out = 0;
            return 1;
        }
        return 0;
    }
    if (root_len_out) *root_len_out = 0;
    return parse_number(p);
}

int main(int argc, char **argv) {
    const char *path = (argc >= 2) ? argv[1] : "/tmp/tas_std_bench/payload.json";
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        return 1;
    }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 1; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return 1; }
    rewind(f);

    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
    if (!buf) { fclose(f); return 1; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (rd != (size_t)sz) { free(buf); return 1; }
    buf[sz] = '\0';

    JsonParser p = { buf, (size_t)sz, 0, 0 };
    int64_t top_len = 0;
    int ok = parse_value(&p, &top_len);
    skip_ws(&p);
    if (!ok || p.pos != p.len) {
        free(buf);
        return 2;
    }

    printf("%lld\n", (long long)top_len);
    free(buf);
    return 0;
}
