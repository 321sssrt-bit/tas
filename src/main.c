#define _POSIX_C_SOURCE 200809L

#include "tas.h"
#include "backend.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

typedef enum {
    TARGET_DEFAULT = 0,
    TARGET_ARM64,
    TARGET_X64,
    TARGET_C,
} TasTarget;

static char *read_entire_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';
    *out_len = got;
    return buf;
}

static void default_out_path(const char *in_path, char *out_buf, size_t cap) {
    size_t len = strlen(in_path);
    if (len > 4 && strcmp(in_path + len - 4, ".tas") == 0) {
        size_t n = len - 4;
        if (n >= cap) n = cap - 1;
        memcpy(out_buf, in_path, n);
        out_buf[n] = '\0';
    } else {
        snprintf(out_buf, cap, "%s.out", in_path);
    }
}

static void print_usage(void) {
    fprintf(stderr,
            "TAS %s — Tool-Assisted Speedrun Systems Language\n"
            "Usage:\n"
            "  tas build <file.tas> [-o <output>] [--emit-c <out.c>] [--no-pe] [--glitchless|--no-deforest] [--target arm64|x64|c] [--elf-mode compact|clean|golf]\n"
            "  tas run   <file.tas> [--no-pe] [--glitchless|--no-deforest] [--unopt] [--target arm64|x64|c] [--elf-mode compact|clean|golf] [-- <args...>]\n"
            "  tas inspect <file.tas> [--no-pe] [--glitchless|--no-deforest] [--elf-mode compact|clean|golf]\n"
            "  tas diff  <file.tas> [--elf-mode compact|clean|golf]\n"
            "  tas test  <file.tas>\n"
            "  tas --version\n",
            TAS_VERSION);
}

static TasTarget resolve_target(TasTarget t) {
    if (t != TARGET_DEFAULT) return t;
#if defined(__aarch64__)
    return TARGET_ARM64;
#elif defined(__x86_64__)
    return TARGET_X64;
#else
    return TARGET_C;
#endif
}

static const char *elf_mode_name(TasElfMode m) {
    switch (m) {
        case TAS_ELF_COMPACT: return "compact";
        case TAS_ELF_CLEAN:   return "clean";
        case TAS_ELF_GOLF:    return "golf";
    }
    return "compact";
}

static int compile_file(const char *in_path, const char *out_path,
                        bool no_pe, bool glitchless, TasTarget target, TasElfMode elf_mode,
                        const char *emit_c_path,
                        bool verbose, size_t *out_bytes_ptr) {
    size_t src_len = 0;
    char *src = read_entire_file(in_path, &src_len);
    if (!src) {
        fprintf(stderr, "tas: cannot open '%s': %s\n", in_path, strerror(errno));
        return 1;
    }

    TasProgram *prog = tas_program_new();
    char err_buf[512] = {0};
    if (!tas_parse_source(src, src_len, prog, err_buf, sizeof(err_buf))) {
        fprintf(stderr, "tas: parse error in %s: %s\n", in_path, err_buf);
        tas_program_free(prog);
        free(src);
        return 1;
    }

    TasTrace trace;
    memset(&trace, 0, sizeof(trace));
    if (glitchless) {
        tas_scan_dynamic_effects(prog);
        no_pe = true;
    } else {
        tas_supercompile_stage12(prog, &trace);
    }

    TasTarget eff_target = resolve_target(target);
    bool use_pe = !no_pe && !prog->uses_args && !prog->uses_io && (eff_target != TARGET_C);

    size_t out_bytes = 0;
    int rc = 0;

    if (use_pe) {
        TasPEResult pe;
        bool ok = tas_supercompile_pe(prog, &trace, &pe);
        if (ok) {
            bool emit_ok = false;
            if (eff_target == TARGET_ARM64) {
                emit_ok = tas_emit_elf_arm64_ex(out_path, pe.stdout_buf, pe.stdout_len,
                                                pe.exit_code, elf_mode, &out_bytes);
            } else if (eff_target == TARGET_X64) {
                emit_ok = tas_emit_elf_x64_ex(out_path, pe.stdout_buf, pe.stdout_len,
                                              pe.exit_code, elf_mode, &out_bytes);
            }
            if (!emit_ok) {
                fprintf(stderr, "tas: ELF emit error: %s\n", tas_backend_last_error());
                rc = 1;
            } else if (verbose) {
                fprintf(stderr, "tas: built %s (%zu bytes, %s %s micro-ELF)\n",
                        out_path, out_bytes,
                        eff_target == TARGET_ARM64 ? "aarch64" : "x86-64",
                        elf_mode_name(elf_mode));
            }
            tas_pe_result_free(&pe);
            tas_program_free(prog);
            free(src);
            if (out_bytes_ptr) *out_bytes_ptr = out_bytes;
            return rc;
        }
        if (pe.assertion_failed) {
            fprintf(stderr, "tas: compile-time assertion failed in %s: %s\n", in_path, pe.error);
            tas_pe_result_free(&pe);
            tas_program_free(prog);
            free(src);
            return 1;
        }
        tas_pe_result_free(&pe);
        /* Otherwise cleanly fall back to C11 backend */
    }

    TasCCompileOpts opts;
    memset(&opts, 0, sizeof(opts));
    opts.opt_level = 3;
    opts.march_native = true;
    opts.strip_binary = true;
    opts.keep_c_file = (emit_c_path != NULL);
    opts.c_out_path = emit_c_path;
    opts.cc = NULL; /* auto-detect TAS_CC -> clang >= 15 -> gcc */

    if (emit_c_path && !out_path) {
        char *c_src = NULL;
        size_t c_len = 0;
        if (!tas_emit_ast_c_source(prog, &c_src, &c_len)) {
            fprintf(stderr, "tas: C11 emit error: %s\n", tas_backend_last_error());
            rc = 1;
        } else {
            FILE *cf = fopen(emit_c_path, "wb");
            if (!cf || fwrite(c_src, 1, c_len, cf) != c_len) {
                fprintf(stderr, "tas: cannot write '%s': %s\n", emit_c_path, strerror(errno));
                rc = 1;
            }
            if (cf) fclose(cf);
            free(c_src);
        }
        tas_program_free(prog);
        free(src);
        return rc;
    }

    if (!tas_emit_ast_c_and_compile(prog, out_path, &opts, &out_bytes)) {
        fprintf(stderr, "tas: C11 backend error: %s\n", tas_backend_last_error());
        rc = 1;
    } else if (verbose) {
        fprintf(stderr, "tas: built %s (%zu bytes, C11 -O3%s)\n",
                out_path, out_bytes, no_pe ? " --no-pe" : "");
    }

    tas_program_free(prog);
    free(src);
    if (out_bytes_ptr) *out_bytes_ptr = out_bytes;
    return rc;
}

static int cmd_inspect(const char *in_path, bool no_pe, bool glitchless, TasElfMode elf_mode) {
    size_t src_len = 0;
    char *src = read_entire_file(in_path, &src_len);
    if (!src) {
        fprintf(stderr, "tas: cannot open '%s': %s\n", in_path, strerror(errno));
        return 1;
    }

    TasProgram *prog = tas_program_new();
    char err_buf[512] = {0};
    if (!tas_parse_source(src, src_len, prog, err_buf, sizeof(err_buf))) {
        fprintf(stderr, "tas: parse error in %s: %s\n", in_path, err_buf);
        tas_program_free(prog);
        free(src);
        return 1;
    }

    TasTrace trace;
    memset(&trace, 0, sizeof(trace));
    if (glitchless) {
        tas_scan_dynamic_effects(prog);
        no_pe = true;
    } else {
        tas_supercompile_stage12(prog, &trace);
    }

    printf("TAS %s Supercompiler Inspection: %s\n", TAS_VERSION, in_path);
    printf("  AST      : %zu enum(s), %zu fn(s), %zu test(s)%s%s\n",
           prog->enum_count, prog->fn_count, prog->test_count,
           prog->uses_args ? " [dynamic CLI args]" : "",
           prog->uses_io ? " [std.io]" : "");

    TasPEResult pe;
    memset(&pe, 0, sizeof(pe));
    bool pe_ok = false;
    if (!no_pe) {
        pe_ok = tas_supercompile_pe(prog, &trace, &pe);
    }

    printf("  Passes   : %zu optimization(s) applied\n", trace.count);
    for (size_t i = 0; i < trace.count; i++) {
        const TasTraceEntry *e = &trace.entries[i];
        printf("    [Stage %d] %-20s %s\n", e->stage, e->pass_name, e->detail);
    }

    if (no_pe) {
        printf("  Stage 3  : disabled (--no-pe)\n");
        printf("  Stage 4  : C11 native backend (-O3, auto clang+SVE2 / gcc)\n");
    } else if (pe_ok) {
        size_t arm64_compact = tas_elf_predicted_size(true, TAS_ELF_COMPACT, pe.stdout_len, pe.exit_code);
        size_t arm64_clean   = tas_elf_predicted_size(true, TAS_ELF_CLEAN,   pe.stdout_len, pe.exit_code);
        size_t arm64_golf    = tas_elf_predicted_size(true, TAS_ELF_GOLF,    pe.stdout_len, pe.exit_code);
        size_t x64_sz        = tas_elf_predicted_size(false, elf_mode,       pe.stdout_len, pe.exit_code);
        printf("  Residual : stdout=%zu B, exit_code=%d, preview=\"",
               pe.stdout_len, pe.exit_code);
        for (size_t i = 0; i < pe.stdout_len && i < 64; i++) {
            unsigned char c = pe.stdout_buf[i];
            if (c == '\n') printf("\\n");
            else if (c == '\r') printf("\\r");
            else if (c == '\t') printf("\\t");
            else if (c >= 0x20 && c < 0x7F) putchar(c);
            else printf("\\x%02x", c);
        }
        printf("\"\n");
        printf("  Stage 4  : Micro-ELF (arm64 compact=%zu B, clean=%zu B, golf=%zu B; x64 %s=%zu B)\n",
               arm64_compact, arm64_clean, arm64_golf, elf_mode_name(elf_mode), x64_sz);
    } else {
        printf("  Stage 3  : %s\n", pe.error);
        printf("  Stage 4  : %s\n", pe.assertion_failed ? "ABORT (assertion failed)" : "C11 native backend");
    }

    int rc = pe.assertion_failed ? 1 : 0;
    tas_pe_result_free(&pe);
    tas_program_free(prog);
    free(src);
    return rc;
}

static int cmd_test(const char *in_path) {
    size_t src_len = 0;
    char *src = read_entire_file(in_path, &src_len);
    if (!src) {
        fprintf(stderr, "tas: cannot open '%s': %s\n", in_path, strerror(errno));
        return 1;
    }

    TasProgram *prog = tas_program_new();
    char err_buf[512] = {0};
    if (!tas_parse_source(src, src_len, prog, err_buf, sizeof(err_buf))) {
        fprintf(stderr, "tas: parse error in %s: %s\n", in_path, err_buf);
        tas_program_free(prog);
        free(src);
        return 1;
    }

    int rc = tas_run_tests(prog, in_path, true);
    tas_program_free(prog);
    free(src);
    return rc;
}

static int cmd_run_unopt(const char *in_path) {
    size_t src_len = 0;
    char *src = read_entire_file(in_path, &src_len);
    if (!src) {
        fprintf(stderr, "tas: cannot open '%s': %s\n", in_path, strerror(errno));
        return 1;
    }

    TasProgram *prog = tas_program_new();
    char err_buf[512] = {0};
    if (!tas_parse_source(src, src_len, prog, err_buf, sizeof(err_buf))) {
        fprintf(stderr, "tas: parse error in %s: %s\n", in_path, err_buf);
        tas_program_free(prog);
        free(src);
        return 1;
    }

    /* Deliberately skip Stage 1 & Stage 2: run pure unoptimized reference AST interpreter */
    TasTrace trace;
    memset(&trace, 0, sizeof(trace));
    TasPEResult pe;
    bool ok = tas_supercompile_pe(prog, &trace, &pe);
    int rc = 1;
    if (!ok) {
        fprintf(stderr, "tas: unopt evaluation failed in %s: %s\n", in_path, pe.error);
    } else {
        if (pe.stdout_len > 0) {
            (void)fwrite(pe.stdout_buf, 1, pe.stdout_len, stdout);
            fflush(stdout);
        }
        rc = pe.exit_code & 0xFF;
    }
    tas_pe_result_free(&pe);
    tas_program_free(prog);
    free(src);
    return rc;
}

static bool run_bin_capture(const char *bin_path, char *const *child_argv,
                            uint8_t **out_buf, size_t *out_len, int *out_rc) {
    int pipefd[2];
    if (pipe(pipefd) != 0) return false;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        execv(bin_path, child_argv);
        _exit(127);
    }
    close(pipefd[1]);

    size_t cap = 256, len = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    for (;;) {
        if (len + 256 > cap) {
            cap *= 2;
            buf = (uint8_t *)realloc(buf, cap);
        }
        ssize_t r = read(pipefd[0], buf + len, cap - len);
        if (r > 0) {
            len += (size_t)r;
        } else if (r == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
    close(pipefd[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    int rc = WIFEXITED(status) ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1);

    *out_buf = buf;
    *out_len = len;
    *out_rc = rc;
    return true;
}

static bool bytes_eq(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen) {
    return alen == blen && (alen == 0 || memcmp(a, b, alen) == 0);
}

static int cmd_diff(const char *in_path, TasElfMode elf_mode) {
    size_t src_len = 0;
    char *src = read_entire_file(in_path, &src_len);
    if (!src) {
        fprintf(stderr, "tas diff: cannot open '%s': %s\n", in_path, strerror(errno));
        return 1;
    }

    char err_buf[512] = {0};

    /* 1. Unoptimized reference AST interpreter */
    TasProgram *prog_unopt = tas_program_new();
    if (!tas_parse_source(src, src_len, prog_unopt, err_buf, sizeof(err_buf))) {
        fprintf(stderr, "tas diff: parse error in %s: %s\n", in_path, err_buf);
        tas_program_free(prog_unopt);
        free(src);
        return 1;
    }
    TasTrace tr_unopt;
    memset(&tr_unopt, 0, sizeof(tr_unopt));
    TasPEResult pe_unopt;
    bool ok_unopt = tas_supercompile_pe(prog_unopt, &tr_unopt, &pe_unopt);
    if (!ok_unopt) {
        fprintf(stderr, "tas diff: unopt AST failed in %s: %s\n", in_path, pe_unopt.error);
        tas_pe_result_free(&pe_unopt);
        tas_program_free(prog_unopt);
        free(src);
        return 1;
    }
    int unopt_rc = pe_unopt.exit_code & 0xFF;

    /* 2. Stage 1+2 supercompiled AST interpreter */
    TasProgram *prog_opt = tas_program_new();
    (void)tas_parse_source(src, src_len, prog_opt, err_buf, sizeof(err_buf));
    TasTrace tr_opt;
    memset(&tr_opt, 0, sizeof(tr_opt));
    tas_supercompile_stage12(prog_opt, &tr_opt);
    TasPEResult pe_opt;
    bool ok_opt = tas_supercompile_pe(prog_opt, &tr_opt, &pe_opt);
    if (!ok_opt) {
        fprintf(stderr, "tas diff: stage12 AST failed in %s: %s\n", in_path, pe_opt.error);
        tas_pe_result_free(&pe_unopt);
        tas_pe_result_free(&pe_opt);
        tas_program_free(prog_unopt);
        tas_program_free(prog_opt);
        free(src);
        return 1;
    }
    int opt_rc = pe_opt.exit_code & 0xFF;

    /* 3. Compiled --no-pe C11 native binary */
    char bin_c[128], bin_elf[128];
    snprintf(bin_c, sizeof(bin_c), "/tmp/tas_diff_c_%ld", (long)getpid());
    snprintf(bin_elf, sizeof(bin_elf), "/tmp/tas_diff_elf_%ld", (long)getpid());

    int rc = 0;
    uint8_t *c_out = NULL, *elf_out = NULL;
    size_t c_len = 0, elf_len = 0;
    int c_rc = -1, elf_rc = -1;

    if (compile_file(in_path, bin_c, true, false, TARGET_C, elf_mode, NULL, false, NULL) != 0) {
        fprintf(stderr, "tas diff: --no-pe C11 build failed for %s\n", in_path);
        rc = 1;
        goto cleanup;
    }
    {
        char *av[2] = { bin_c, NULL };
        if (!run_bin_capture(bin_c, av, &c_out, &c_len, &c_rc)) {
            fprintf(stderr, "tas diff: failed to run C11 binary for %s\n", in_path);
            rc = 1;
            goto cleanup;
        }
    }

    /* 4. Compiled Micro-ELF native binary */
    if (compile_file(in_path, bin_elf, false, false, TARGET_DEFAULT, elf_mode, NULL, false, NULL) != 0) {
        fprintf(stderr, "tas diff: Micro-ELF build failed for %s\n", in_path);
        rc = 1;
        goto cleanup;
    }
    {
        char *av[2] = { bin_elf, NULL };
        if (!run_bin_capture(bin_elf, av, &elf_out, &elf_len, &elf_rc)) {
            fprintf(stderr, "tas diff: failed to run Micro-ELF binary for %s\n", in_path);
            rc = 1;
            goto cleanup;
        }
    }

    bool m_opt = (unopt_rc == opt_rc) &&
                 bytes_eq(pe_unopt.stdout_buf, pe_unopt.stdout_len, pe_opt.stdout_buf, pe_opt.stdout_len);
    bool m_c   = (unopt_rc == c_rc) &&
                 bytes_eq(pe_unopt.stdout_buf, pe_unopt.stdout_len, c_out, c_len);
    bool m_elf = (unopt_rc == elf_rc) &&
                 bytes_eq(pe_unopt.stdout_buf, pe_unopt.stdout_len, elf_out, elf_len);

    if (m_opt && m_c && m_elf) {
        printf("  DIFF PASS  %s (4-way exact: unopt == stage12 == c11 == elf, stdout=%zu B, rc=%d)\n",
               in_path, pe_unopt.stdout_len, unopt_rc);
    } else {
        fprintf(stderr, "  DIFF FAIL  %s:\n"
                        "    unopt  : rc=%d len=%zu\n"
                        "    stage12: rc=%d len=%zu (%s)\n"
                        "    c11    : rc=%d len=%zu (%s)\n"
                        "    elf    : rc=%d len=%zu (%s)\n",
                in_path,
                unopt_rc, pe_unopt.stdout_len,
                opt_rc, pe_opt.stdout_len, m_opt ? "OK" : "MISMATCH",
                c_rc, c_len, m_c ? "OK" : "MISMATCH",
                elf_rc, elf_len, m_elf ? "OK" : "MISMATCH");
        rc = 1;
    }

cleanup:
    unlink(bin_c);
    unlink(bin_elf);
    free(c_out);
    free(elf_out);
    tas_pe_result_free(&pe_unopt);
    tas_pe_result_free(&pe_opt);
    tas_program_free(prog_unopt);
    tas_program_free(prog_opt);
    free(src);
    return rc;
}

static int cmd_run(const char *in_path, bool no_pe, bool glitchless, bool unopt,
                   TasTarget target, TasElfMode elf_mode,
                   int extra_argc, char **extra_argv) {
    if (unopt) {
        return cmd_run_unopt(in_path);
    }
    char tmp_path[128];
    snprintf(tmp_path, sizeof(tmp_path), "/tmp/tas_run_%ld", (long)getpid());
    if (compile_file(in_path, tmp_path, no_pe, glitchless, target, elf_mode, NULL, false, NULL) != 0) {
        unlink(tmp_path);
        return 1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "tas: fork failed: %s\n", strerror(errno));
        unlink(tmp_path);
        return 1;
    }
    if (pid == 0) {
        char **argv_child = (char **)malloc(((size_t)extra_argc + 2) * sizeof(char *));
        argv_child[0] = tmp_path;
        for (int i = 0; i < extra_argc; i++) argv_child[i + 1] = extra_argv[i];
        argv_child[extra_argc + 1] = NULL;
        execv(tmp_path, argv_child);
        fprintf(stderr, "tas: exec failed for '%s': %s\n", tmp_path, strerror(errno));
        _exit(127);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    unlink(tmp_path);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage();
        return 1;
    }

    const char *cmd = NULL;
    const char *in_path = NULL;
    const char *out_path = NULL;
    const char *emit_c_path = NULL;
    bool no_pe = false;
    bool glitchless = false;
    bool unopt = false;
    TasTarget target = TARGET_DEFAULT;
    TasElfMode elf_mode = TAS_ELF_COMPACT;
    int extra_argc = 0;
    char **extra_argv = NULL;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--") == 0) {
            extra_argc = argc - (i + 1);
            extra_argv = &argv[i + 1];
            break;
        } else if (strcmp(arg, "--version") == 0 || strcmp(arg, "-V") == 0) {
            printf("tas %s (aarch64-linux-elf / x86_64-linux-elf / c11)\n", TAS_VERSION);
            return 0;
        } else if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage();
            return 0;
        } else if (strcmp(arg, "--no-pe") == 0) {
            no_pe = true;
        } else if (strcmp(arg, "--glitchless") == 0 || strcmp(arg, "--no-deforest") == 0) {
            glitchless = true;
            no_pe = true;
        } else if (strcmp(arg, "--unopt") == 0) {
            unopt = true;
        } else if (strcmp(arg, "--release") == 0) {
            /* Default is already release-level optimization */
        } else if (strcmp(arg, "-o") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "tas: missing argument after -o\n");
                return 1;
            }
            out_path = argv[++i];
        } else if (strcmp(arg, "--emit-c") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "tas: missing argument after --emit-c\n");
                return 1;
            }
            emit_c_path = argv[++i];
            no_pe = true;
        } else if (strcmp(arg, "--target") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "tas: missing argument after --target\n");
                return 1;
            }
            const char *t = argv[++i];
            if (strcmp(t, "arm64") == 0 || strcmp(t, "aarch64") == 0) target = TARGET_ARM64;
            else if (strcmp(t, "x64") == 0 || strcmp(t, "x86_64") == 0) target = TARGET_X64;
            else if (strcmp(t, "c") == 0 || strcmp(t, "c11") == 0) target = TARGET_C;
            else {
                fprintf(stderr, "tas: unknown target '%s' (expected arm64, x64, or c)\n", t);
                return 1;
            }
        } else if (strcmp(arg, "--elf-mode") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "tas: missing argument after --elf-mode\n");
                return 1;
            }
            const char *m = argv[++i];
            if (strcmp(m, "compact") == 0) elf_mode = TAS_ELF_COMPACT;
            else if (strcmp(m, "clean") == 0) elf_mode = TAS_ELF_CLEAN;
            else if (strcmp(m, "golf") == 0) elf_mode = TAS_ELF_GOLF;
            else {
                fprintf(stderr, "tas: unknown --elf-mode '%s' (expected compact, clean, or golf)\n", m);
                return 1;
            }
        } else if (!cmd && (strcmp(arg, "build") == 0 || strcmp(arg, "run") == 0 ||
                            strcmp(arg, "inspect") == 0 || strcmp(arg, "test") == 0 ||
                            strcmp(arg, "diff") == 0)) {
            cmd = arg;
        } else if (arg[0] == '-') {
            fprintf(stderr, "tas: unknown option '%s'\n", arg);
            return 1;
        } else if (!in_path) {
            in_path = arg;
        } else {
            fprintf(stderr, "tas: unexpected argument '%s'\n", arg);
            return 1;
        }
    }

    if (!cmd || !in_path) {
        print_usage();
        return 1;
    }

    if (strcmp(cmd, "build") == 0) {
        char default_out[512];
        if (!out_path && !emit_c_path) {
            default_out_path(in_path, default_out, sizeof(default_out));
            out_path = default_out;
        }
        return compile_file(in_path, out_path, no_pe, glitchless, target, elf_mode, emit_c_path, false, NULL);
    }
    if (strcmp(cmd, "run") == 0) {
        return cmd_run(in_path, no_pe, glitchless, unopt, target, elf_mode, extra_argc, extra_argv);
    }
    if (strcmp(cmd, "inspect") == 0) {
        return cmd_inspect(in_path, no_pe, glitchless, elf_mode);
    }
    if (strcmp(cmd, "diff") == 0) {
        return cmd_diff(in_path, elf_mode);
    }
    if (strcmp(cmd, "test") == 0) {
        return cmd_test(in_path);
    }

    print_usage();
    return 1;
}
