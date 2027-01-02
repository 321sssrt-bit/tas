#!/usr/bin/env bash
set -euo pipefail

# TAS Route B — Zero-Toolchain Self-Hosting Fixpoint & Native Test Runner
# Usage:
#   bash bootstrap/verify_selfhost.sh [selfhost|test-native]

MODE="${1:-selfhost}"
STAGE0="${TAS_STAGE0:-./build/tas}"
STAGE1="./build/tas-stage1"
STAGE2="./build/tas-stage2"
STAGE3="./build/tas-stage3"

if [ ! -x "$STAGE0" ]; then
    echo "error: Stage-0 seed compiler '$STAGE0' not found or not executable; run 'make' first." >&2
    exit 1
fi

run_selfhost() {
    echo "=== [1/4] Building Stage-1 compiler ($STAGE1) via Stage-0 C seed ==="
    "$STAGE0" build --glitchless compiler/main.tas -o "$STAGE1"

    echo "=== [2/4] Building Stage-2 native compiler ($STAGE2) under PATH=/nonexistent ==="
    env PATH=/nonexistent "$STAGE1" build compiler/main.tas -o "$STAGE2"

    echo "=== [3/4] Building Stage-3 native compiler ($STAGE3) under PATH=/nonexistent ==="
    env PATH=/nonexistent "$STAGE2" build compiler/main.tas -o "$STAGE3"

    echo "=== [4/4] Verifying byte-identical fixpoint & zero-libc static ELF-64 ==="
    if ! cmp -s "$STAGE2" "$STAGE3"; then
        echo "FAIL: $STAGE2 and $STAGE3 differ!" >&2
        ls -la "$STAGE2" "$STAGE3" >&2
        exit 1
    fi

    sz="$(wc -c < "$STAGE2" | tr -d ' ')"
    echo "  PASS  cmp $STAGE2 $STAGE3 byte-identical ($sz bytes)"

    ver="$(env PATH=/nonexistent "$STAGE2" --version)"
    echo "  PASS  version: $ver"

    if command -v file >/dev/null 2>&1; then
        finfo="$(LC_ALL=C file "$STAGE2")"
        case "$finfo" in
            *"ELF 64-bit"*"ARM aarch64"*"statically linked"*)
                echo "  PASS  file: static zero-libc ARM aarch64 ELF-64"
                ;;
            *)
                echo "FAIL: unexpected binary format: $finfo" >&2
                exit 1
                ;;
        esac
    fi

    if command -v ldd >/dev/null 2>&1; then
        ldd_out="$(LC_ALL=C ldd "$STAGE2" 2>&1 || true)"
        case "$ldd_out" in
            *"not a dynamic executable"*|*"statically linked"*)
                echo "  PASS  ldd: zero dynamic library dependencies"
                ;;
            *)
                echo "FAIL: $STAGE2 is dynamically linked: $ldd_out" >&2
                exit 1
                ;;
        esac
    fi
}

run_native_tests() {
    TMPDIR="$(mktemp -d /tmp/tas_native_tests_XXXXXX)"
    trap 'rm -rf "$TMPDIR"' EXIT

    local suites=(
        "tests/core_tests.tas"
        "tests/perturbed_tests.tas"
        "tests/adversarial_tests.tas"
        "tests/stdlib_tests.tas"
        "tests/stage0_ext_tests.tas"
        "tests/native_f64_tests.tas"
        "tests/test_io_fmt_date_csv.tas"
        "tests/test_regex_bigint_json.tas"
        "tests/test_math_rand_time.tas"
        "tests/test_str_coll_svg.tas"
        "tests/test_vec32_simd_sort_heap.tas"
    )

    echo "=== Running all ${#suites[@]} native test suites + backend smoke test under PATH=/nonexistent ==="
    for suite in "${suites[@]}"; do
        local base
        base="$(basename "$suite" .tas)"
        local bin="$TMPDIR/${base}_native"
        echo "--- Native test suite: $suite ---"
        env PATH=/nonexistent "$STAGE2" test "$suite" -o "$bin"
        if [[ "$suite" == tests/test_io_fmt_date_csv.tas ]]; then
            (cd "$TMPDIR" && env PATH=/nonexistent "$bin")
        else
            env PATH=/nonexistent "$bin"
        fi
    done

    echo "--- Native backend smoke test: compiler/backend_smoke_test.tas ---"
    local smoke_bin="$TMPDIR/backend_smoke_native"
    local smoke_elf="$TMPDIR/smoke_loop_elf"
    env PATH=/nonexistent "$STAGE2" build compiler/backend_smoke_test.tas -o "$smoke_bin"
    env PATH=/nonexistent "$smoke_bin" "$smoke_elf"

    set +e
    env PATH=/nonexistent "$smoke_elf"
    local smoke_rc=$?
    set -e
    if [ "$smoke_rc" -ne 45 ]; then
        echo "FAIL: emitted smoke loop ELF exited with $smoke_rc (expected 45)" >&2
        exit 1
    fi
    echo "  PASS  emitted native loop ELF executed under PATH=/nonexistent (rc=45)"
    bash tests/run_native_safety.sh "$STAGE2"
    bash tests/run_dev_cache.sh "$STAGE2"
    echo "=== All native zero-toolchain tests PASSED ==="
}

case "$MODE" in
    selfhost)
        run_selfhost
        ;;
    test-native)
        run_selfhost
        run_native_tests
        ;;
    *)
        echo "Usage: $0 [selfhost|test-native]" >&2
        exit 1
        ;;
esac
