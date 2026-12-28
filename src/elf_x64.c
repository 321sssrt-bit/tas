#include "backend.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* Defined in elf_arm64.c */
extern void tas_backend_set_error(const char *msg);

static void put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void put_u64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)((v >> (i * 8)) & 0xFFU);
    }
}

static size_t emit_x64_exit_stub(uint8_t *code, uint8_t status) {
    size_t n = 0;
    /* xor eax, eax; mov al, 231 (__NR_exit_group) */
    code[n++] = 0x31; code[n++] = 0xC0;
    code[n++] = 0xB0; code[n++] = 0xE7;
    if (status == 0) {
        code[n++] = 0x31; code[n++] = 0xFF; /* xor edi, edi */
    } else if (status <= 127U) {
        code[n++] = 0x6A; code[n++] = status; code[n++] = 0x5F; /* push imm8; pop rdi */
    } else {
        code[n++] = 0xBF; put_u32(code + n, (uint32_t)status); n += 4;
    }
    code[n++] = 0x0F; code[n++] = 0x05; /* syscall */
    return n;
}

static size_t build_x64_compact_code(uint8_t *code, uint32_t payload_vaddr,
                                     size_t payload_len, uint8_t status) {
    size_t n = 0;
    if (payload_len > 0) {
        /* Linux x86-64 ELF_PLAT_INIT zeroes rax; mov al, 1 -> rax = 1 (__NR_write) */
        code[n++] = 0xB0; code[n++] = 0x01;       /* mov al, 1 (2 B) */
        code[n++] = 0x89; code[n++] = 0xC7;       /* mov edi, eax (2 B) */
        code[n++] = 0xBE; put_u32(code + n, payload_vaddr); n += 4; /* mov esi, imm32 (5 B) */
        if (payload_len <= 127U) {
            code[n++] = 0x6A; code[n++] = (uint8_t)payload_len; code[n++] = 0x5A; /* (3 B) */
        } else {
            code[n++] = 0xBA; put_u32(code + n, (uint32_t)payload_len); n += 4;   /* (5 B) */
        }
        code[n++] = 0x0F; code[n++] = 0x05;       /* syscall (2 B) */
    }
    n += emit_x64_exit_stub(code + n, status);    /* 8 B for rc==0 */
    return n;
}

static size_t build_x64_clean_code(uint8_t *code, uint32_t payload_vaddr,
                                   size_t payload_len, uint8_t status) {
    size_t n = 0;
    if (payload_len > 0) {
        /* mov esi, payload_vaddr; mov edx, payload_len */
        code[n++] = 0xBE; put_u32(code + n, payload_vaddr); n += 4;
        code[n++] = 0xBA; put_u32(code + n, (uint32_t)payload_len); n += 4;
        size_t loop_pos = n;
        /* mov eax, 1; mov edi, 1; syscall */
        code[n++] = 0xB8; put_u32(code + n, 1); n += 4;
        code[n++] = 0xBF; put_u32(code + n, 1); n += 4;
        code[n++] = 0x0F; code[n++] = 0x05;
        /* test rax, rax; jg ok */
        code[n++] = 0x48; code[n++] = 0x85; code[n++] = 0xC0;
        code[n++] = 0x7F; size_t jg_patch = n++;
        /* cmp rax, -4 (-EINTR); je loop */
        code[n++] = 0x48; code[n++] = 0x83; code[n++] = 0xF8; code[n++] = 0xFC;
        code[n++] = 0x74;
        code[n] = (uint8_t)((int8_t)((int)loop_pos - (int)(n + 1)));
        n++;
        /* mov edi, 1; jmp do_exit */
        code[n++] = 0xBF; put_u32(code + n, 1); n += 4;
        code[n++] = 0xEB; size_t jmp_patch = n++;
        /* ok: add rsi, rax; sub rdx, rax; jg loop */
        code[jg_patch] = (uint8_t)(n - (jg_patch + 1));
        code[n++] = 0x48; code[n++] = 0x01; code[n++] = 0xC6;
        code[n++] = 0x48; code[n++] = 0x29; code[n++] = 0xC2;
        code[n++] = 0x7F;
        code[n] = (uint8_t)((int8_t)((int)loop_pos - (int)(n + 1)));
        n++;
        /* mov edi, status */
        code[n++] = 0xBF; put_u32(code + n, (uint32_t)status); n += 4;
        /* do_exit: mov eax, 231 (__NR_exit_group); syscall */
        code[jmp_patch] = (uint8_t)(n - (jmp_patch + 1));
        code[n++] = 0xB8; put_u32(code + n, 231); n += 4;
        code[n++] = 0x0F; code[n++] = 0x05;
    } else {
        code[n++] = 0xBF; put_u32(code + n, (uint32_t)status); n += 4;
        code[n++] = 0xB8; put_u32(code + n, 231); n += 4;
        code[n++] = 0x0F; code[n++] = 0x05;
    }
    return n;
}

size_t tas_elf_x64_predicted_size(TasElfMode mode, size_t payload_len, int exit_code) {
    uint8_t tmp[96];
    uint8_t status = (uint8_t)(exit_code & 0xFF);
    if (mode == TAS_ELF_CLEAN) {
        size_t clen = build_x64_clean_code(tmp, 0, payload_len, status);
        return TAS_ELF_CLEAN_HDR_SIZE + clen + payload_len;
    }
    if (mode == TAS_ELF_GOLF) {
        if (payload_len == 0 && status <= 127U) {
            return TAS_ELF_HDR_SIZE; /* 112 B: exit stub fits inside e_shoff+e_flags [0x28..0x33] */
        }
        /* Write stub at 0x68.. (overlapping 8 B of p_align) + jmp to exit stub at 0x28 (if fits) */
        size_t clen = build_x64_compact_code(tmp, 0, payload_len, status);
        /* Overlapping p_align saves 8 B; tucking 8-9 B exit stub in 0x28 saves 6 B net -> 120 + N */
        size_t exit_sz = emit_x64_exit_stub(tmp, status);
        size_t write_sz = clen - exit_sz;
        if (payload_len > 0 && exit_sz <= 12U) {
            return 0x68U + write_sz + 2U + payload_len; /* +2 B short jmp to 0x28 -> 120 + N! */
        }
        return 0x68U + clen + payload_len;
    }
    /* TAS_ELF_COMPACT: 112 B + 22 B = 134 + N (for 0 < N <= 127, rc == 0) */
    size_t clen = build_x64_compact_code(tmp, 0, payload_len, status);
    return TAS_ELF_HDR_SIZE + clen + payload_len;
}

bool tas_build_elf_x64_ex(const uint8_t *payload,
                          size_t payload_len,
                          int exit_code,
                          TasElfMode mode,
                          uint8_t **out_buf,
                          size_t *out_bytes) {
    if (!out_buf) {
        tas_backend_set_error("tas_build_elf_x64: out_buf is NULL");
        return false;
    }
    if (payload_len > 0 && !payload) {
        tas_backend_set_error("tas_build_elf_x64: payload is NULL with non-zero length");
        return false;
    }
    if (payload_len > 0xFFFFFFFFULL) {
        tas_backend_set_error("tas_build_elf_x64: payload exceeds 4 GiB limit");
        return false;
    }

    uint8_t status = (uint8_t)(exit_code & 0xFF);
    size_t total_size = tas_elf_x64_predicted_size(mode, payload_len, exit_code);
    uint8_t *buf = (uint8_t *)calloc(1, total_size);
    if (!buf) {
        tas_backend_set_error("tas_build_elf_x64: out of memory");
        return false;
    }

    buf[0] = 0x7FU; buf[1] = 'E'; buf[2] = 'L'; buf[3] = 'F';
    buf[4] = 2; buf[5] = 1; buf[6] = 1; buf[7] = 0;

    if (mode == TAS_ELF_CLEAN) {
        uint8_t tmp[96];
        size_t clen = build_x64_clean_code(tmp, 0, payload_len, status);
        uint32_t payload_va = (uint32_t)(TAS_ELF_BASE_VADDR + TAS_ELF_CLEAN_HDR_SIZE + clen);
        build_x64_clean_code(tmp, payload_va, payload_len, status);

        put_u16(buf + 0x10, 2);
        put_u16(buf + 0x12, 62);
        put_u32(buf + 0x14, 1);
        put_u64(buf + 0x18, TAS_ELF_BASE_VADDR + TAS_ELF_CLEAN_HDR_SIZE);
        put_u64(buf + 0x20, 64);
        put_u64(buf + 0x28, 0);
        put_u32(buf + 0x30, 0);
        put_u16(buf + 0x34, 64);
        put_u16(buf + 0x36, 56);
        put_u16(buf + 0x38, 1);
        put_u16(buf + 0x3A, 0);
        put_u16(buf + 0x3C, 0);
        put_u16(buf + 0x3E, 0);

        uint8_t *ph = buf + 64;
        put_u32(ph + 0x00, 1);
        put_u32(ph + 0x04, 5);
        put_u64(ph + 0x08, 0);
        put_u64(ph + 0x10, TAS_ELF_BASE_VADDR);
        put_u64(ph + 0x18, TAS_ELF_BASE_VADDR);
        put_u64(ph + 0x20, total_size);
        put_u64(ph + 0x28, total_size);
        put_u64(ph + 0x30, 0x1000ULL);

        memcpy(buf + TAS_ELF_CLEAN_HDR_SIZE, tmp, clen);
        if (payload_len > 0) memcpy(buf + TAS_ELF_CLEAN_HDR_SIZE + clen, payload, payload_len);
    } else if (mode == TAS_ELF_GOLF) {
        uint8_t exit_code_buf[16];
        size_t exit_sz = emit_x64_exit_stub(exit_code_buf, status);
        bool tuck_exit = (exit_sz <= 12U);
        uint64_t entry = (payload_len == 0 && tuck_exit)
                             ? (TAS_ELF_BASE_VADDR + 0x28ULL)
                             : (TAS_ELF_BASE_VADDR + 0x68ULL);

        put_u16(buf + 0x10, 2);
        put_u16(buf + 0x12, 62);
        put_u32(buf + 0x14, 1);
        put_u64(buf + 0x18, entry);
        put_u64(buf + 0x20, TAS_ELF_PHOFF);
        put_u16(buf + 0x34, 64);
        put_u16(buf + 0x36, 56);

        uint8_t *ph = buf + TAS_ELF_PHOFF;
        put_u32(ph + 0x00, 1);
        put_u32(ph + 0x04, 5);
        put_u64(ph + 0x08, 0);
        put_u64(ph + 0x10, TAS_ELF_BASE_VADDR);
        put_u64(ph + 0x18, TAS_ELF_BASE_VADDR);
        put_u64(ph + 0x20, total_size);
        put_u64(ph + 0x28, total_size);
        put_u64(ph + 0x30, 0x1000ULL);

        if (tuck_exit) {
            memcpy(buf + 0x28, exit_code_buf, exit_sz);
        }
        if (payload_len > 0) {
            uint8_t tmp[64];
            size_t full_clen = build_x64_compact_code(tmp, 0, payload_len, status);
            size_t write_sz = full_clen - exit_sz;
            if (tuck_exit) {
                uint32_t payload_va = (uint32_t)(TAS_ELF_BASE_VADDR + 0x68U + write_sz + 2U);
                build_x64_compact_code(tmp, payload_va, payload_len, status);
                memcpy(buf + 0x68, tmp, write_sz);
                size_t jmp_pos = 0x68U + write_sz;
                buf[jmp_pos] = 0xEB; /* short jmp to 0x28 */
                buf[jmp_pos + 1] = (uint8_t)((int8_t)(0x28 - (int)(jmp_pos + 2U)));
                memcpy(buf + jmp_pos + 2U, payload, payload_len);
            } else {
                uint32_t payload_va = (uint32_t)(TAS_ELF_BASE_VADDR + 0x68U + full_clen);
                build_x64_compact_code(tmp, payload_va, payload_len, status);
                memcpy(buf + 0x68, tmp, full_clen);
                memcpy(buf + 0x68U + full_clen, payload, payload_len);
            }
        } else if (!tuck_exit) {
            memcpy(buf + 0x68, exit_code_buf, exit_sz);
        }
    } else {
        /* TAS_ELF_COMPACT: 112 B overlapped header + compact code = 134 + N */
        uint8_t tmp[64];
        size_t clen = build_x64_compact_code(tmp, 0, payload_len, status);
        uint32_t payload_va = (uint32_t)(TAS_ELF_BASE_VADDR + TAS_ELF_HDR_SIZE + clen);
        build_x64_compact_code(tmp, payload_va, payload_len, status);

        put_u16(buf + 0x10, 2);
        put_u16(buf + 0x12, 62);
        put_u32(buf + 0x14, 1);
        put_u64(buf + 0x18, TAS_ELF_BASE_VADDR + TAS_ELF_HDR_SIZE);
        put_u64(buf + 0x20, TAS_ELF_PHOFF);
        put_u64(buf + 0x28, 0);
        put_u32(buf + 0x30, 0);
        put_u16(buf + 0x34, 64);
        put_u16(buf + 0x36, 56);

        uint8_t *ph = buf + TAS_ELF_PHOFF;
        put_u32(ph + 0x00, 1);
        put_u32(ph + 0x04, 5);
        put_u64(ph + 0x08, 0);
        put_u64(ph + 0x10, TAS_ELF_BASE_VADDR);
        put_u64(ph + 0x18, TAS_ELF_BASE_VADDR);
        put_u64(ph + 0x20, total_size);
        put_u64(ph + 0x28, total_size);
        put_u64(ph + 0x30, 0x1000ULL);

        memcpy(buf + TAS_ELF_HDR_SIZE, tmp, clen);
        if (payload_len > 0) memcpy(buf + TAS_ELF_HDR_SIZE + clen, payload, payload_len);
    }

    *out_buf = buf;
    if (out_bytes) *out_bytes = total_size;
    return true;
}

bool tas_emit_elf_x64_ex(const char *out_path,
                         const uint8_t *payload,
                         size_t payload_len,
                         int exit_code,
                         TasElfMode mode,
                         size_t *out_bytes) {
    if (!out_path || !out_path[0]) {
        tas_backend_set_error("tas_emit_elf_x64: out_path is empty");
        return false;
    }

    uint8_t *buf = NULL;
    size_t total_size = 0;
    if (!tas_build_elf_x64_ex(payload, payload_len, exit_code, mode, &buf, &total_size)) {
        return false;
    }

    FILE *fp = fopen(out_path, "wb");
    if (!fp) {
        char msg[384];
        snprintf(msg, sizeof(msg), "tas_emit_elf_x64: failed to open '%s': %s",
                 out_path, strerror(errno));
        tas_backend_set_error(msg);
        free(buf);
        return false;
    }

    size_t written = fwrite(buf, 1, total_size, fp);
    int close_rc = fclose(fp);
    free(buf);

    if (written != total_size || close_rc != 0) {
        tas_backend_set_error("tas_emit_elf_x64: short write or close failure");
        return false;
    }

    if (chmod(out_path, 0755) != 0) {
        char msg[384];
        snprintf(msg, sizeof(msg), "tas_emit_elf_x64: chmod(0755) failed on '%s': %s",
                 out_path, strerror(errno));
        tas_backend_set_error(msg);
        return false;
    }

    if (out_bytes) *out_bytes = total_size;
    return true;
}

bool tas_build_elf_x64(const uint8_t *payload,
                       size_t payload_len,
                       int exit_code,
                       uint8_t **out_buf,
                       size_t *out_bytes) {
    return tas_build_elf_x64_ex(payload, payload_len, exit_code, TAS_ELF_COMPACT, out_buf, out_bytes);
}

bool tas_emit_elf_x64(const char *out_path,
                      const uint8_t *payload,
                      size_t payload_len,
                      int exit_code,
                      size_t *out_bytes) {
    return tas_emit_elf_x64_ex(out_path, payload, payload_len, exit_code, TAS_ELF_COMPACT, out_bytes);
}
