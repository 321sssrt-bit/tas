#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static const char B64_ENC[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int8_t B64_DEC[256];

static void b64_init_dec(void) {
    for (int i = 0; i < 256; i++) B64_DEC[i] = -1;
    for (int i = 0; i < 64; i++) B64_DEC[(unsigned char)B64_ENC[i]] = (int8_t)i;
}

static uint8_t *b64_encode(const uint8_t *src, size_t len, size_t *out_len) {
    size_t olen = ((len + 2u) / 3u) * 4u;
    uint8_t *dst = (uint8_t *)malloc(olen + 1u);
    if (!dst) return NULL;
    size_t i = 0, j = 0;
    while (i + 3u <= len) {
        uint32_t v = ((uint32_t)src[i] << 16) | ((uint32_t)src[i + 1] << 8) | src[i + 2];
        dst[j++] = (uint8_t)B64_ENC[(v >> 18) & 63u];
        dst[j++] = (uint8_t)B64_ENC[(v >> 12) & 63u];
        dst[j++] = (uint8_t)B64_ENC[(v >> 6) & 63u];
        dst[j++] = (uint8_t)B64_ENC[v & 63u];
        i += 3u;
    }
    if (i < len) {
        uint32_t v = (uint32_t)src[i] << 16;
        if (i + 1u < len) v |= (uint32_t)src[i + 1] << 8;
        dst[j++] = (uint8_t)B64_ENC[(v >> 18) & 63u];
        dst[j++] = (uint8_t)B64_ENC[(v >> 12) & 63u];
        dst[j++] = (i + 1u < len) ? (uint8_t)B64_ENC[(v >> 6) & 63u] : (uint8_t)'=';
        dst[j++] = (uint8_t)'=';
    }
    dst[j] = '\0';
    *out_len = j;
    return dst;
}

static uint8_t *b64_decode(const uint8_t *src, size_t len, size_t *out_len) {
    if (len == 0) {
        *out_len = 0;
        return (uint8_t *)malloc(1);
    }
    if ((len & 3u) != 0) return NULL;
    size_t pad = 0;
    if (src[len - 1] == '=') pad++;
    if (len >= 2 && src[len - 2] == '=') pad++;
    size_t olen = (len / 4u) * 3u - pad;
    uint8_t *dst = (uint8_t *)malloc(olen + 1u);
    if (!dst) return NULL;

    size_t j = 0;
    size_t full_end = pad ? (len - 4u) : len;
    for (size_t i = 0; i < full_end; i += 4u) {
        int8_t a = B64_DEC[src[i]];
        int8_t b = B64_DEC[src[i + 1]];
        int8_t c = B64_DEC[src[i + 2]];
        int8_t d = B64_DEC[src[i + 3]];
        if ((a | b | c | d) < 0) { free(dst); return NULL; }
        uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) | ((uint32_t)c << 6) | (uint32_t)d;
        dst[j++] = (uint8_t)(v >> 16);
        dst[j++] = (uint8_t)(v >> 8);
        dst[j++] = (uint8_t)v;
    }
    if (pad) {
        size_t i = full_end;
        int8_t a = B64_DEC[src[i]];
        int8_t b = B64_DEC[src[i + 1]];
        if ((a | b) < 0) { free(dst); return NULL; }
        if (pad == 2) {
            uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12);
            dst[j++] = (uint8_t)(v >> 16);
        } else {
            int8_t c = B64_DEC[src[i + 2]];
            if (c < 0) { free(dst); return NULL; }
            uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) | ((uint32_t)c << 6);
            dst[j++] = (uint8_t)(v >> 16);
            dst[j++] = (uint8_t)(v >> 8);
        }
    }
    *out_len = j;
    return dst;
}

int main(void) {
    b64_init_dec();
    const size_t n = 33554432u;
    uint8_t *b = (uint8_t *)calloc(n, 1);
    if (!b) return 1;

    for (size_t i = 0; i < n; i += 4096) {
        b[i] = (uint8_t)((i * 13u + 5u) & 255u);
    }

    size_t enc_len = 0;
    uint8_t *enc = b64_encode(b, n, &enc_len);
    free(b);
    if (!enc) return 1;

    size_t dec_len = 0;
    uint8_t *dec = b64_decode(enc, enc_len, &dec_len);
    free(enc);
    if (!dec) return 1;

    int64_t sum = (int64_t)dec_len;
    for (size_t j = 0; j < dec_len; j += 4096) {
        sum += dec[j];
    }
    printf("%lld\n", (long long)sum);
    free(dec);
    return 0;
}
