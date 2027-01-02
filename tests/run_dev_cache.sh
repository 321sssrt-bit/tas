#!/usr/bin/env bash
# Regression tests for `--with-tests`, `--test-file`, `--fast`, `--dev`, and `.tas-cache/`
# two-level incremental caching (cold==warm byte identity, invalidation, and safety).
set -euo pipefail

tas="$(realpath "${1:-build/tas-stage2}")"
repo_root="$(realpath "$(dirname "$0")/..")"
stdlib="$(realpath "$repo_root/stdlib/stdlib.tas")"
stdlib_darwin="$(realpath "$repo_root/stdlib/stdlib_darwin.tas")"
tmp="$(mktemp -d /tmp/tas_dev_cache_XXXXXX)"
trap 'rm -rf "$tmp"' EXIT

native() { env PATH=/nonexistent "$@"; }

proj="$tmp/proj"
mkdir -p "$proj/mod" "$proj/tests"

cat >"$proj/mod/types.tas" <<'TAS'
pub const SCALE: i64 = 10

pub struct Pair {
    a: i64,
    b: i64,
}

pub fn make_pair(x: i64) -> Pair {
    Pair { a: x, b: x * SCALE }
}

pub fn unused_helper(x: i64) -> i64 {
    x + 777
}
TAS

cat >"$proj/mod/work.tas" <<'TAS'
use "types.tas"

pub fn compute(x: i64) -> i64 {
    let p = make_pair(x)
    p.a + p.b + 100
}

pub fn oob_read(n: i64) -> i64 {
    var b = Bytes.zeroed(n)
    b[n]
}
TAS

cat >"$proj/main.tas" <<'TAS'
use "mod/work.tas"

fn main() -> i64 {
    println(compute(4))
    0
}
TAS

cat >"$proj/tests/all_test.tas" <<'TAS'
use "../mod/work.tas"

test "compute_basic" {
    assert_eq(compute(4), 144)
}

test "pair_scale" {
    let p = make_pair(3)
    assert_eq(p.b, 30)
}
TAS

cd "$proj"

# 1. Default build must NOT create .tas-cache
native "$tas" build --no-pe --stdlib "$stdlib" main.tas -o "$tmp/default_bin"
test ! -e "$proj/.tas-cache"
test "$(native "$tmp/default_bin")" = "144"
echo "  PASS  default build keeps cache disabled"

# 2. --with-tests + --test-file + --fast: cold no-cache == cold populated (byte-identical!)
native "$tas" build --dev --no-cache --stdlib "$stdlib" main.tas --test-file tests/all_test.tas -o "$tmp/cold_nocache"
test ! -e "$proj/.tas-cache"
native "$tas" build --dev --stdlib "$stdlib" main.tas --test-file tests/all_test.tas -o "$tmp/app"
test -d "$proj/.tas-cache"
cmp -s "$tmp/cold_nocache" "$tmp/app"
test "$(native "$tmp/app")" = "144"
test_out="$(native "$tmp/app" --test)"
grep -Fq "2/2 tests passed" <<<"$test_out"
env_out="$(env PATH=/nonexistent TAS_RUN_TESTS=1 "$tmp/app")"
test "$test_out" = "$env_out"
echo "  PASS  --dev/--with-tests dual dispatch (--test & TAS_RUN_TESTS=1) and cold byte-identity"

# 3. Up-to-date fast path & rebuild when output deleted
native "$tas" build --dev --stdlib "$stdlib" main.tas --test-file tests/all_test.tas -o "$tmp/app"
cmp -s "$tmp/cold_nocache" "$tmp/app"
rm -f "$tmp/app"
native "$tas" build --dev --stdlib "$stdlib" main.tas --test-file tests/all_test.tas -o "$tmp/app"
cmp -s "$tmp/cold_nocache" "$tmp/app"
echo "  PASS  up-to-date fast path and deleted-output rebuild"

# 4. Edit 1 line inside function body (exact same file byte size!) -> warm == cold byte-identical!
sed -i 's/p.a + p.b + 100/p.a + p.b + 200/' "$proj/mod/work.tas"
sed -i 's/assert_eq(compute(4), 144)/assert_eq(compute(4), 244)/' "$proj/tests/all_test.tas"
native "$tas" build --dev --stdlib "$stdlib" main.tas --test-file tests/all_test.tas -o "$tmp/app"
native "$tas" build --dev --no-cache --stdlib "$stdlib" main.tas --test-file tests/all_test.tas -o "$tmp/cold_edited"
cmp -s "$tmp/cold_edited" "$tmp/app"
test "$(native "$tmp/app")" = "244"
native "$tmp/app" --test >/dev/null
echo "  PASS  1-line same-size body edit: warm incremental ELF == cold ELF byte-identical"

# 5. Failing test returns non-zero exit code
sed -i 's/assert_eq(compute(4), 244)/assert_eq(compute(4), 999)/' "$proj/tests/all_test.tas"
native "$tas" build --dev --stdlib "$stdlib" main.tas --test-file tests/all_test.tas -o "$tmp/app"
if native "$tmp/app" --test >/dev/null 2>&1; then
    echo "FAIL: failing test exited 0" >&2
    exit 1
fi
sed -i 's/assert_eq(compute(4), 999)/assert_eq(compute(4), 244)/' "$proj/tests/all_test.tas"
echo "  PASS  failing test exits non-zero under --with-tests"

# 6. Newly reachable function in an UNCHANGED file triggers stub fallback cleanly
sed -i 's/p.a + p.b + 200/p.a + p.b + unused_helper(0)/' "$proj/mod/work.tas"
sed -i 's/assert_eq(compute(4), 244)/assert_eq(compute(4), 821)/' "$proj/tests/all_test.tas"
native "$tas" build --dev --stdlib "$stdlib" main.tas --test-file tests/all_test.tas -o "$tmp/app"
native "$tas" build --dev --no-cache --stdlib "$stdlib" main.tas --test-file tests/all_test.tas -o "$tmp/cold_reach"
cmp -s "$tmp/cold_reach" "$tmp/app"
test "$(native "$tmp/app")" = "821"
native "$tmp/app" --test >/dev/null
echo "  PASS  newly reachable function in unchanged file falls back cleanly (warm == cold)"

# 7. Top-level const & struct layout change invalidates H_abi cleanly
cat >"$proj/mod/types.tas" <<'TAS'
pub const SCALE: i64 = 20

pub struct Pair {
    pad: i64,
    a: i64,
    b: i64,
}

pub fn make_pair(x: i64) -> Pair {
    Pair { pad: 5, a: x, b: x * SCALE }
}

pub fn unused_helper(x: i64) -> i64 {
    x + 777
}
TAS
sed -i 's/assert_eq(compute(4), 821)/assert_eq(compute(4), 861)/' "$proj/tests/all_test.tas"
sed -i 's/assert_eq(p.b, 30)/assert_eq(p.b, 60)/' "$proj/tests/all_test.tas"
native "$tas" build --dev --stdlib "$stdlib" main.tas --test-file tests/all_test.tas -o "$tmp/app"
native "$tas" build --dev --no-cache --stdlib "$stdlib" main.tas --test-file tests/all_test.tas -o "$tmp/cold_abi"
cmp -s "$tmp/cold_abi" "$tmp/app"
test "$(native "$tmp/app")" = "861"
native "$tmp/app" --test >/dev/null
echo "  PASS  struct/const ABI change invalidates H_abi (warm == cold)"

# 8. Cross-file signature change in types.tas MUST reject unchanged caller work.tas!
cp "$proj/mod/types.tas" "$tmp/types.bak"
sed -i 's/pub fn unused_helper(x: i64) -> i64/pub fn unused_helper(x: str) -> i64/' "$proj/mod/types.tas"
sed -i 's/x + 777/x.len()/' "$proj/mod/types.tas"
if native "$tas" build --dev --stdlib "$stdlib" main.tas --test-file tests/all_test.tas -o "$tmp/bad_sig" 2>"$tmp/sig.err"; then
    echo "FAIL: cross-file signature mismatch compiled cleanly!" >&2
    exit 1
fi
grep -Fq "expected str, got i64" "$tmp/sig.err"
mv "$tmp/types.bak" "$proj/mod/types.tas"
echo "  PASS  cross-file signature change invalidates cache and rejects unchanged caller"

# 9. Runtime memory safety (bounds check) preserved under --fast/--dev
cat >"$proj/tests/oob_test.tas" <<'TAS'
use "../mod/work.tas"
test "oob" {
    let _v = oob_read(4)
}
TAS
native "$tas" build --dev --stdlib "$stdlib" main.tas --test-file tests/oob_test.tas -o "$tmp/oob_app"
rc=0
native "$tmp/oob_app" --test >/dev/null 2>"$tmp/oob.err" || rc=$?
if [[ $rc -eq 0 ]] || ! grep -Fq "index out of bounds" "$tmp/oob.err"; then
    echo "FAIL: expected bounds trap under --dev, got rc=$rc" >&2
    cat "$tmp/oob.err" >&2
    exit 1
fi
echo "  PASS  runtime bounds check preserved under --dev/--fast"

# 10. Custom --cache-dir and inline tests with void main()
cat >"$proj/inline_void.tas" <<'TAS'
fn main() {
    println("hello-void")
}
test "inline_ok" {
    assert_eq(2 + 2, 4)
}
TAS
native "$tas" build --fast --with-tests --cache-dir "$tmp/custom-cache" --stdlib "$stdlib" "$proj/inline_void.tas" -o "$tmp/inline_app"
test -d "$tmp/custom-cache"
test "$(native "$tmp/inline_app")" = "hello-void"
native "$tmp/inline_app" --test | grep -Fq "1/1 tests passed"
echo "  PASS  --cache-dir and inline --with-tests with void main()"

# 11. [P0] par_hash_tokens newline sensitivity: `a \n - 1` -> `a - 1` MUST recompile!
nl_dir="$tmp/nl_proj"
mkdir -p "$nl_dir"
cat >"$nl_dir/main.tas" <<'TAS'
fn calc(a: i64) -> i64 {
    a
    - 1
}
fn main() -> i64 {
    println(calc(10))
    0
}
TAS
(
    cd "$nl_dir"
    native "$tas" build --dev --stdlib "$stdlib" main.tas -o "$tmp/nl_app"
    test "$(native "$tmp/nl_app")" = "-1"
    cat >"$nl_dir/main.tas" <<'TAS'
fn calc(a: i64) -> i64 {
    a - 1
}
fn main() -> i64 {
    println(calc(10))
    0
}
TAS
    native "$tas" build --dev --stdlib "$stdlib" main.tas -o "$tmp/nl_app"
    native "$tas" build --dev --no-cache --stdlib "$stdlib" main.tas -o "$tmp/nl_cold"
    cmp -s "$tmp/nl_cold" "$tmp/nl_app"
    test "$(native "$tmp/nl_app")" = "9"
)
echo "  PASS  [P0] par_hash_tokens newline change invalidates cache (a\\n-1 -> a - 1)"

# 12. [P0] Cross-directory cache key isolation (`cwd` binding with shared --cache-dir)
mkdir -p "$tmp/cwd_a" "$tmp/cwd_b" "$tmp/shared_cache"
cat >"$tmp/cwd_a/main.tas" <<'TAS'
fn main() -> i64 { println(111); 0 }
TAS
cat >"$tmp/cwd_b/main.tas" <<'TAS'
fn main() -> i64 { println(222); 0 }
TAS
(cd "$tmp/cwd_a" && native "$tas" build --dev --cache-dir "$tmp/shared_cache" --stdlib "$stdlib" main.tas -o "$tmp/cwd_a_bin")
(cd "$tmp/cwd_b" && native "$tas" build --dev --cache-dir "$tmp/shared_cache" --stdlib "$stdlib" main.tas -o "$tmp/cwd_b_bin")
test "$(native "$tmp/cwd_a_bin")" = "111"
test "$(native "$tmp/cwd_b_bin")" = "222"
(cd "$tmp/cwd_a" && native "$tas" build --dev --cache-dir "$tmp/shared_cache" --stdlib "$stdlib" main.tas -o "$tmp/cwd_a_bin")
test "$(native "$tmp/cwd_a_bin")" = "111"
echo "  PASS  [P0] cross-directory cache key isolation with shared --cache-dir"

# 13. [P0] Compiler swap invalidates slice pack + transactional corrupt-slice recovery + atomic writes
cp "$tas" "$tmp/tas_v2"
chmod +x "$tmp/tas_v2"
(
    cd "$nl_dir"
    rm -rf "$nl_dir/.tas-cache"
    native "$tas" build --dev --stdlib "$stdlib" main.tas -o "$tmp/c_v1"
    test -z "$(find "$nl_dir/.tas-cache" -name '*.tmp')"
    # Swap to a different compiler binary (different inode/stat_sig, identical frontend/ABI)
    native "$tmp/tas_v2" build --dev --stdlib "$stdlib" main.tas -o "$tmp/c_v2"
    test "$(find "$nl_dir/.tas-cache" -name 's_*.bin' | wc -l)" -eq 2
    # Corrupt payload of a cached slice inside s_*.bin, remove d_*.bin, and rebuild:
    # transactional validation must NOT pollute ElfImage and must recover byte-identically!
    sfile="$(find "$nl_dir/.tas-cache" -name 's_*.bin' | head -n 1)"
    rm -f "$nl_dir/.tas-cache"/d_*.bin
    python3 - "$sfile" <<'PY'
import sys
p = sys.argv[1]
b = bytearray(open(p, "rb").read())
# Flip bytes inside the last slice's payload (after 40B header) to corrupt reloc/callee metadata
assert len(b) > 64
for idx in range(len(b) - 8, len(b)):
    b[idx] ^= 0xFF
open(p, "wb").write(b)
PY
    native "$tas" build --dev --stdlib "$stdlib" main.tas -o "$tmp/c_rec"
    native "$tas" build --dev --no-cache --stdlib "$stdlib" main.tas -o "$tmp/c_nc"
    cmp -s "$tmp/c_nc" "$tmp/c_rec"
    test "$(native "$tmp/c_rec")" = "9"
    test -z "$(find "$nl_dir/.tas-cache" -name '*.tmp')"
)
echo "  PASS  [P0] compiler_sig invalidation, transactional slice recovery, and atomic rename"

# 14. [P0] rt_str_view bounds check traps on out-of-bounds indices
cat >"$tmp/str_view_oob.tas" <<'TAS'
fn main() -> i64 {
    let s = "hello"
    let bad = rt_str_view(s, 0, 99)
    println(bad)
    0
}
TAS
native "$tas" build --no-pe --stdlib "$stdlib" "$tmp/str_view_oob.tas" -o "$tmp/str_view_oob"
rc=0
native "$tmp/str_view_oob" >/dev/null 2>"$tmp/sv.err" || rc=$?
if [[ $rc -eq 0 ]] || ! grep -Fq "index out of bounds" "$tmp/sv.err"; then
    echo "FAIL: expected rt_str_view bounds trap, got rc=$rc" >&2
    cat "$tmp/sv.err" >&2
    exit 1
fi
echo "  PASS  [P0] rt_str_view traps on out-of-bounds slice"

# 15. [P1] Linker rejects undefined relocation symbols in both ELF and Mach-O
cat >"$tmp/undef_reloc.tas" <<TAS
use "$repo_root/compiler/elf_emit.tas"
use "$repo_root/compiler/macho_emit.tas"

fn main() -> i64 {
    var img1 = elf_image_new()
    let _s1 = elf_sym_define(mut img1, "_start", ELF_SEC_TEXT(), 0)
    a64_emit(mut img1.text, a64_bl(0))
    let u1 = elf_sym_intern(mut img1, "definitely_missing_elf_sym")
    elf_add_reloc(mut img1, 0, ELF_REL_CALL26(), u1, 0)
    let out1 = elf_image_link(mut img1)
    assert_eq(out1.len(), 0)

    var img2 = elf_image_new()
    let _s2 = elf_sym_define(mut img2, "_start", ELF_SEC_TEXT(), 0)
    a64_emit(mut img2.text, a64_bl(0))
    let u2 = elf_sym_intern(mut img2, "definitely_missing_macho_sym")
    elf_add_reloc(mut img2, 0, ELF_REL_CALL26(), u2, 0)
    let out2 = macho_image_link(mut img2)
    assert_eq(out2.len(), 0)
    0
}
TAS
native "$tas" build --no-pe --stdlib "$stdlib" "$tmp/undef_reloc.tas" -o "$tmp/undef_reloc"
native "$tmp/undef_reloc" 2>"$tmp/undef.err"
grep -Fq "undefined symbol: definitely_missing_elf_sym" "$tmp/undef.err"
grep -Fq "undefined symbol: definitely_missing_macho_sym" "$tmp/undef.err"
echo "  PASS  [P1] elf_image_link & macho_image_link reject undefined relocation symbols"

# 16. [P1] macOS ARM64 cross-compilation (including rt_os_exe_path in rt_darwin.tas)
native "$tas" build --target macos-arm64 --stdlib "$stdlib_darwin" "$repo_root/compiler/main.tas" -o "$tmp/tas-darwin"
python3 - "$tmp/tas-darwin" <<'PY'
import sys
b = open(sys.argv[1], "rb").read(4)
assert b == b"\xcf\xfa\xed\xfe", f"bad Mach-O magic: {b!r}"
PY
echo "  PASS  [P1] --target macos-arm64 cross-compilation with rt_os_exe_path succeeded"

# 17. `tas test --dev` single-process incremental build + direct execve test runner
native "$tas" build --dev --stdlib "$stdlib" main.tas --test-file tests/all_test.tas -o "$tmp/devtest_app"
native "$tas" test --dev --stdlib "$stdlib" main.tas --test-file tests/all_test.tas -o "$tmp/devtest_app" | grep -Fq "2/2 tests passed"
sed -i 's/assert_eq(compute(4), 861)/assert_eq(compute(4), 12345)/' "$proj/tests/all_test.tas"
if native "$tas" test --dev --stdlib "$stdlib" main.tas --test-file tests/all_test.tas -o "$tmp/devtest_app" >/dev/null 2>&1; then
    echo "FAIL: tas test --dev passed on modified failing test!" >&2
    exit 1
fi
sed -i 's/assert_eq(compute(4), 12345)/assert_eq(compute(4), 861)/' "$proj/tests/all_test.tas"
native "$tas" test --dev --stdlib "$stdlib" main.tas --test-file tests/all_test.tas -o "$tmp/devtest_app" | grep -Fq "2/2 tests passed"
echo "  PASS  tas test --dev incremental check + execve detects test edits and failures"
