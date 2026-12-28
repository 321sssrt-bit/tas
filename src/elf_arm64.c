#include "backend.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static char g_backend_err[512] = "";

void tas_backend_set_error(const char *msg) {
    if (!msg) {
        g_backend_err[0] = '\0';
        return;
    }
    snprintf(g_backend_err, sizeof(g_backend_err), "%s", msg);
}

const char *tas_backend_last_error(void) {
    return g_backend_err;
}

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

/* Encode AArch64 ADR Xd, #pc_rel_bytes (signed 21-bit byte offset). */
static uint32_t enc_adr(uint32_t rd, int32_t offset) {
    uint32_t imm = (uint32_t)offset & 0x1FFFFFU;
    uint32_t immlo = imm & 0x3U;
    uint32_t immhi = (imm >> 2) & 0x7FFFFU;
    return (immlo << 29) | (0x10U << 24) | (immhi << 5) | (rd & 0x1FU);
}

/* Encode AArch64 MOVZ Xd, #imm16 (shift = 0). */
static uint32_t enc_movz(uint32_t rd, uint16_t imm16) {
    return 0xD2800000U | ((uint32_t)imm16 << 5) | (rd & 0x1FU);
}

/* Encode AArch64 MOVK Xd, #imm16, LSL #16. */
static uint32_t enc_movk16(uint32_t rd, uint16_t imm16) {
    return 0xF2A00000U | ((uint32_t)imm16 << 5) | (rd & 0x1FU);
}

/* Encode AArch64 LDP Wt, Wt2, [Xn, #signed_byte_offset] (4-byte scaled imm7). */
static uint32_t enc_ldp_w(uint32_t rt, uint32_t rt2, uint32_t rn, int32_t byte_off) {
    uint32_t imm7 = (uint32_t)(byte_off / 4) & 0x7FU;
    return 0x29400000U | (imm7 << 15) | ((rt2 & 0x1FU) << 10) | ((rn & 0x1FU) << 5) | (rt & 0x1FU);
}

/* Encode AArch64 unconditional B #signed_byte_offset (4-byte scaled imm26). */
static uint32_t enc_b(int32_t byte_off) {
    uint32_t imm26 = (uint32_t)(byte_off / 4) & 0x03FFFFFFU;
    return 0x14000000U | imm26;
}

/* Encode AArch64 conditional B.<cond> #signed_byte_offset (4-byte scaled imm19). */
static uint32_t enc_bcond(uint32_t cond, int32_t byte_off) {
    uint32_t imm19 = (uint32_t)(byte_off / 4) & 0x7FFFFU;
    return 0x54000000U | (imm19 << 5) | (cond & 0xFU);
}

/* Exact size prediction helper (shared with x64 via extern helper). */
extern size_t tas_elf_x64_predicted_size(TasElfMode mode, size_t payload_len, int exit_code);

size_t tas_elf_predicted_size(bool is_arm64, TasElfMode mode, size_t payload_len, int exit_code) {
    if (!is_arm64) {
        return tas_elf_x64_predicted_size(mode, payload_len, exit_code);
    }
    switch (mode) {
        case TAS_ELF_COMPACT:
            if (payload_len == 0) return 124U;
            return 140U + payload_len;
        case TAS_ELF_CLEAN:
            if (payload_len == 0) return 132U;
            return (payload_len > 0xFFFFU ? 192U : 188U) + payload_len;
        case TAS_ELF_GOLF:
            if (payload_len == 0) return 112U;
            return 124U + payload_len;
    }
    return 140U + payload_len;
}

/*
 * Build Linux AArch64 Static Micro-ELF-64 in 3 modes:
 *
 * 1) TAS_ELF_COMPACT (default, 140 + N bytes; 124 B empty):
 *    - [0x00..0x37] (56 B): Elf64_Ehdr
 *    - [0x38..0x3F] ( 8 B): Overlapped Ehdr tail == PT_LOAD Phdr head (PT_LOAD, PF_R|PF_X)
 *    - [0x40..0x6F] (48 B): PT_LOAD Phdr remainder; p_paddr [0x50..0x57] packs {u32 fd=1, u32 len}
 *    - [0x70..0x8B] (28 B): 7 AArch64 insns:
 *        0x70: adr  x1, #28          ; x1 = &payload (0x40008C)
 *        0x74: ldp  w0, w2, [x1,#-60]; w0 = 1 (stdout), w2 = len (from p_paddr 0x50)
 *        0x78: movz x8, #64          ; __NR_write
 *        0x7C: svc  #0
 *        0x80: movz x0, #exit_code
 *        0x84: movz x8, #94          ; __NR_exit_group
 *        0x88: svc  #0
 *    - [0x8C..end ] ( N B): .rodata stdout payload
 *
 * 2) TAS_ELF_CLEAN (strict gABI-compliant, 188 + N bytes; 132 B empty):
 *    - Separated 64 B Elf64_Ehdr (e_shnum=0, e_shentsize=0) + 56 B PT_LOAD Phdr (p_align=0x1000)
 *    - Full write-retry loop handling partial writes, EINTR (-4), and write errors (e.g. /dev/full -> rc=1)
 *
 * 3) TAS_ELF_GOLF (Linux 6.17 deep size-golf, 124 + N bytes; 112 B empty):
 *    - Exit stub (12 B) tucked inside unused e_shoff+e_flags [0x28..0x33]
 *    - {fd=1, len} packed in p_paddr [0x50..0x57]
 *    - Write stub + branch (20 B) at [0x68..0x7B] overlapping p_align [0x68..0x6F]
 *    - Payload at [0x7C..] -> total = 124 + N bytes!
 */
bool tas_build_elf_arm64_ex(const uint8_t *payload,
                            size_t payload_len,
                            int exit_code,
                            TasElfMode mode,
                            uint8_t **out_buf,
                            size_t *out_bytes) {
    if (!out_buf) {
        tas_backend_set_error("tas_build_elf_arm64: out_buf is NULL");
        return false;
    }
    if (payload_len > 0 && !payload) {
        tas_backend_set_error("tas_build_elf_arm64: payload is NULL with non-zero length");
        return false;
    }
    if (payload_len > 0xFFFFFFFFULL) {
        tas_backend_set_error("tas_build_elf_arm64: payload exceeds 4 GiB limit");
        return false;
    }

    uint16_t status = (uint16_t)(exit_code & 0xFF);
    size_t total_size = tas_elf_predicted_size(true, mode, payload_len, exit_code);
    uint8_t *buf = (uint8_t *)calloc(1, total_size);
    if (!buf) {
        tas_backend_set_error("tas_build_elf_arm64: out of memory");
        return false;
    }

    /* Common e_ident */
    buf[0] = 0x7FU; buf[1] = 'E'; buf[2] = 'L'; buf[3] = 'F';
    buf[4] = 2; /* ELFCLASS64 */
    buf[5] = 1; /* ELFDATA2LSB */
    buf[6] = 1; /* EV_CURRENT */
    buf[7] = 0; /* ELFOSABI_NONE */

    if (mode == TAS_ELF_CLEAN) {
        uint32_t code[20];
        size_t n = 0;
        if (payload_len == 0) {
            code[n++] = enc_movz(0, status);
            code[n++] = enc_movz(8, 94);
            code[n++] = 0xD4000001U;
        } else {
            bool has_hi = payload_len > 0xFFFFU;
            size_t total_insns = has_hi ? 18U : 17U;
            code[n++] = enc_adr(1, (int32_t)(total_insns * 4U));           /* adr  x1, payload */
            code[n++] = enc_movz(2, (uint16_t)(payload_len & 0xFFFFU));    /* movz x2, #lo16 */
            if (has_hi) {
                code[n++] = enc_movk16(2, (uint16_t)((payload_len >> 16) & 0xFFFFU));
            }
            size_t loop_idx = n;
            code[n++] = enc_movz(0, 1);                                    /* mov  x0, #1 */
            code[n++] = enc_movz(8, 64);                                   /* mov  x8, #64 */
            code[n++] = 0xD4000001U;                                       /* svc  #0 */
            code[n++] = 0xF100001FU;                                       /* cmp  x0, #0 */
            code[n++] = enc_bcond(0xCU, 5 * 4);                            /* b.gt ok (+5 insns) */
            code[n++] = 0xB100101FU;                                       /* cmn  x0, #4 (-EINTR) */
            code[n] = enc_bcond(0x0U, (int32_t)((int)loop_idx - (int)n) * 4); /* b.eq loop */
            n++;
            code[n++] = enc_movz(0, 1);                                    /* mov  x0, #1 (error) */
            code[n++] = enc_b(5 * 4);                                      /* b    do_exit (+5 insns) */
            /* ok: */
            code[n++] = 0x8B000021U;                                       /* add  x1, x1, x0 */
            code[n++] = 0xEB000042U;                                       /* subs x2, x2, x0 */
            code[n] = enc_bcond(0x8U, (int32_t)((int)loop_idx - (int)n) * 4); /* b.hi loop */
            n++;
            code[n++] = enc_movz(0, status);                               /* mov  x0, #exit_code */
            /* do_exit: */
            code[n++] = enc_movz(8, 94);                                   /* mov  x8, #94 */
            code[n++] = 0xD4000001U;                                       /* svc  #0 */
        }

        put_u16(buf + 0x10, 2);
        put_u16(buf + 0x12, 183);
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

        uint8_t *cd = buf + TAS_ELF_CLEAN_HDR_SIZE;
        for (size_t i = 0; i < n; i++) put_u32(cd + i * 4U, code[i]);
        if (payload_len > 0) memcpy(cd + n * 4U, payload, payload_len);
    } else if (mode == TAS_ELF_GOLF) {
        uint64_t entry = (payload_len == 0) ? (TAS_ELF_BASE_VADDR + 0x28ULL)
                                            : (TAS_ELF_BASE_VADDR + 0x68ULL);
        put_u16(buf + 0x10, 2);
        put_u16(buf + 0x12, 183);
        put_u32(buf + 0x14, 1);
        put_u64(buf + 0x18, entry);
        put_u64(buf + 0x20, TAS_ELF_PHOFF);
        put_u16(buf + 0x34, 64);
        put_u16(buf + 0x36, 56);

        uint64_t paddr = (payload_len > 0) ? (1ULL | ((uint64_t)payload_len << 32))
                                           : TAS_ELF_BASE_VADDR;
        uint8_t *ph = buf + TAS_ELF_PHOFF;
        put_u32(ph + 0x00, 1);
        put_u32(ph + 0x04, 5);
        put_u64(ph + 0x08, 0);
        put_u64(ph + 0x10, TAS_ELF_BASE_VADDR);
        put_u64(ph + 0x18, paddr);
        put_u64(ph + 0x20, total_size);
        put_u64(ph + 0x28, total_size);
        put_u64(ph + 0x30, 0x1000ULL);

        /* Exit stub tucked inside e_shoff + e_flags [0x28..0x33] */
        put_u32(buf + 0x28, enc_movz(0, status));
        put_u32(buf + 0x2C, enc_movz(8, 94));
        put_u32(buf + 0x30, 0xD4000001U);

        if (payload_len > 0) {
            /* Write stub overlapping p_align [0x68..0x7B], payload at [0x7C..] */
            put_u32(buf + 0x68, enc_adr(1, 20));            /* 0x68 -> 0x7C */
            put_u32(buf + 0x6C, enc_ldp_w(0, 2, 1, -44));   /* [0x7C - 44 = 0x50] */
            put_u32(buf + 0x70, enc_movz(8, 64));           /* __NR_write */
            put_u32(buf + 0x74, 0xD4000001U);               /* svc #0 */
            put_u32(buf + 0x78, enc_b(0x28 - 0x78));        /* b 0x28 */
            memcpy(buf + 0x7C, payload, payload_len);
        }
    } else {
        /* TAS_ELF_COMPACT (default): 140 + N bytes (124 B empty), readelf 0 warnings */
        put_u16(buf + 0x10, 2);
        put_u16(buf + 0x12, 183);
        put_u32(buf + 0x14, 1);
        put_u64(buf + 0x18, TAS_ELF_BASE_VADDR + TAS_ELF_ARM64_CODE_OFF);
        put_u64(buf + 0x20, TAS_ELF_PHOFF);
        put_u64(buf + 0x28, 0);
        put_u32(buf + 0x30, 0);
        put_u16(buf + 0x34, 64);
        put_u16(buf + 0x36, 56);

        uint64_t paddr = (payload_len > 0) ? (1ULL | ((uint64_t)payload_len << 32))
                                           : TAS_ELF_BASE_VADDR;
        uint8_t *ph = buf + TAS_ELF_PHOFF;
        put_u32(ph + 0x00, 1);                  /* p_type = PT_LOAD */
        put_u32(ph + 0x04, 5);                  /* p_flags = PF_R | PF_X */
        put_u64(ph + 0x08, 0);                  /* p_offset = 0 */
        put_u64(ph + 0x10, TAS_ELF_BASE_VADDR); /* p_vaddr = 0x400000 */
        put_u64(ph + 0x18, paddr);              /* p_paddr = {fd=1, len} */
        put_u64(ph + 0x20, total_size);         /* p_filesz */
        put_u64(ph + 0x28, total_size);         /* p_memsz */
        put_u64(ph + 0x30, 0x1000ULL);          /* p_align = 4096 */

        uint8_t *cd = buf + TAS_ELF_ARM64_CODE_OFF;
        if (payload_len == 0) {
            put_u32(cd + 0x00, enc_movz(0, status));
            put_u32(cd + 0x04, enc_movz(8, 94));
            put_u32(cd + 0x08, 0xD4000001U);
        } else {
            put_u32(cd + 0x00, enc_adr(1, 28));             /* 0x70 -> 0x8C */
            put_u32(cd + 0x04, enc_ldp_w(0, 2, 1, -60));    /* [0x8C - 60 = 0x50] */
            put_u32(cd + 0x08, enc_movz(8, 64));            /* __NR_write */
            put_u32(cd + 0x0C, 0xD4000001U);                /* svc #0 */
            put_u32(cd + 0x10, enc_movz(0, status));        /* exit_code */
            put_u32(cd + 0x14, enc_movz(8, 94));            /* __NR_exit_group */
            put_u32(cd + 0x18, 0xD4000001U);                /* svc #0 */
            memcpy(cd + 0x1C, payload, payload_len);
        }
    }

    *out_buf = buf;
    if (out_bytes) *out_bytes = total_size;
    return true;
}

bool tas_emit_elf_arm64_ex(const char *out_path,
                           const uint8_t *payload,
                           size_t payload_len,
                           int exit_code,
                           TasElfMode mode,
                           size_t *out_bytes) {
    if (!out_path || !out_path[0]) {
        tas_backend_set_error("tas_emit_elf_arm64: out_path is empty");
        return false;
    }

    uint8_t *buf = NULL;
    size_t total_size = 0;
    if (!tas_build_elf_arm64_ex(payload, payload_len, exit_code, mode, &buf, &total_size)) {
        return false;
    }

    FILE *fp = fopen(out_path, "wb");
    if (!fp) {
        char msg[384];
        snprintf(msg, sizeof(msg), "tas_emit_elf_arm64: failed to open '%s': %s",
                 out_path, strerror(errno));
        tas_backend_set_error(msg);
        free(buf);
        return false;
    }

    size_t written = fwrite(buf, 1, total_size, fp);
    int close_rc = fclose(fp);
    free(buf);

    if (written != total_size || close_rc != 0) {
        tas_backend_set_error("tas_emit_elf_arm64: short write or close failure");
        return false;
    }

    if (chmod(out_path, 0755) != 0) {
        char msg[384];
        snprintf(msg, sizeof(msg), "tas_emit_elf_arm64: chmod(0755) failed on '%s': %s",
                 out_path, strerror(errno));
        tas_backend_set_error(msg);
        return false;
    }

    if (out_bytes) *out_bytes = total_size;
    return true;
}

bool tas_build_elf_arm64(const uint8_t *payload,
                         size_t payload_len,
                         int exit_code,
                         uint8_t **out_buf,
                         size_t *out_bytes) {
    return tas_build_elf_arm64_ex(payload, payload_len, exit_code, TAS_ELF_COMPACT, out_buf, out_bytes);
}

bool tas_emit_elf_arm64(const char *out_path,
                        const uint8_t *payload,
                        size_t payload_len,
                        int exit_code,
                        size_t *out_bytes) {
    return tas_emit_elf_arm64_ex(out_path, payload, payload_len, exit_code, TAS_ELF_COMPACT, out_bytes);
}
