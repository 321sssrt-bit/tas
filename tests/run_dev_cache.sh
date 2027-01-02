#!/usr/bin/env bash
# Regression tests for `--with-tests`, `--test-file`, `--fast`, `--dev`, and `.tas-cache/`
# two-level incremental caching (cold==warm byte identity, invalidation, and safety).
set -euo pipefail

tas="$(realpath "${1:-build/tas-stage2}")"
stdlib="$(realpath "stdlib/stdlib.tas")"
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
