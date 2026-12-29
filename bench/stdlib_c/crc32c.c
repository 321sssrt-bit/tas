#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static uint32_t crc32c_table[256];

static void crc32c_init(void) {
    const uint32_t poly = 0x82F63B78u;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) {
            c = (c & 1u) ? ((c >> 1) ^ poly) : (c >> 1);
        }
        crc32c_table[i] = c;
    }
}

static uint32_t crc32c_compute(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc = crc32c_table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return ~crc;
}

int main(void) {
    crc32c_init();
    const size_t n = 100000000u;
    uint8_t *b = (uint8_t *)calloc(n, 1);
    if (!b) return 1;

    for (size_t i = 0; i < n; i += 4096) {
        b[i] = (uint8_t)((i * 19u + 7u) & 255u);
    }

    uint32_t c = crc32c_compute(b, n);
    printf("%u\n", c);
    free(b);
    return 0;
}
