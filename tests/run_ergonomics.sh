#!/usr/bin/env bash
set -euo pipefail
tas="${1:-build/tas-stage2}"
suite="${2:-tests/test_ergonomics.tas}"
tmp="$(mktemp -d /tmp/tas_ergonomics_XXXXXX)"
trap 'rm -rf "$tmp"' EXIT

native() { env PATH=/nonexistent "$@"; }
reject() {
    local expected="$1" rc=0
    shift
    native "$@" >"$tmp/out" 2>"$tmp/err" || rc=$?
    if [[ $rc != 1 ]] || ! grep -Fq "$expected" "$tmp/err"; then
        echo "FAIL: $* returned $rc, expected 1 and '$expected'" >&2
        cat "$tmp/err" >&2
        exit 1
    fi
}

native "$tas" test "$suite" -o "$tmp/tests"
native "$tmp/tests"
native "$tas" build "$suite" -o "$tmp/trap"
for idx in -1 1; do
    for op in load store field read; do
        reject 'index out of bounds' "$tmp/trap" "$idx" "$op"
    done
done
reject 'index out of bounds' "$tmp/trap" 0 pop
echo '  PASS  9 struct vector bounds traps'

bad() {
    printf '%s\n' "$2" >"$tmp/bad.tas"
    reject "$1" "$tas" check "$tmp/bad.tas"
}
bad 'i64 and str' 'fn main() -> i64 { let total = 7; total * 31 + "i" }'
bad 'str and i64' 'test "mix" { let s = "i" + 1 }'
for op in '%=' '&=' '|=' '^=' '<<=' '>>=' '>>>='; do
    bad 'requires i64' "test \"left\" { var x = 1.0; x $op 1 }"
    bad 'requires i64' "test \"right\" { var x = 1; x $op true }"
done
bad 'incompatible operands' 'test "shift" { let n = 1 >>> 2.0 }'
bad 'incompatible operands' 'test "not" { let n = ~false }'
bad 'requires else' 'test "if" { let n = if true { 1 } }'
bad 'incompatible branches' 'test "if" { let n = if true { 1 } else { "s" } }'
bad 'cannot index' 'test "for" { for x in 42 {} }'
bad 'unsupported interpolation' 'test "format" { let s = f"{Vec.new()}" }'
bad 'unmatched }' 'test "brace" { let s = f"broken}" }'
bad 'match pattern' 'test "literal" { let n = match 1 { "x" => 2, _ => 0 } }'
bad 'requires a final _' 'test "match" { let n = match "x" { "x" => 1 } }'
bad 'incompatible branches' 'test "match" { let n = match 0 { 0 => 1, _ => false } }'
bad 'flat value struct' 'struct A { v: Bytes } struct B { a: A } test "owned" { let v = Vec[B].new() }'
bad 'expected A, got B' 'struct A { x: i64 } struct B { x: i64 } test "nominal" { var v = Vec[A].new(); v.push(B { x: 2 }) }'
echo '  PASS  ergonomics diagnostics all rejected with rc=1'

# Instrument only the test runtime. Reuse the otherwise idle virtual clock
# slot for the net allocation count. These inputs stay below the 2 MiB
# aligned allocation threshold and use __tas_alloc / __tas_free exclusively.
cp -r stdlib "$tmp/stdlib"
sed -i '
/^pub fn __tas_alloc(bytes: i64)/a\    if bytes != 0 { __tas_clock_set(__tas_clock_now() + 1) }
/^pub fn __tas_free(p: i64)/a\    if p != 0 { __tas_clock_set(__tas_clock_now() - 1) }
' "$tmp/stdlib/rt_alloc.tas"
cat >"$tmp/leak.tas" <<'TAS'
fn make_big() -> Bytes { Bytes.zeroed(65536) }
fn make_raw(mut calls: i64) -> Bytes {
    calls += 1
    var b = Bytes.new()
    b.push_str("[7]")
    b
}
test "method argument and receiver lifetimes" {
    let raw = "{\"x\":42}"
    let before = Clock.now()
    {
        let control = make_big()
        assert_eq(Clock.now(), before + 1)
        assert_eq(control.len(), 65536)
    }
    for i in 0..200 { let crc = std.hash.crc32c(make_big()) }
    assert_eq(Clock.now(), before)
    for i in 0..200 { assert std.json.parse(raw).is_valid() }
    assert_eq(Clock.now(), before)
    var calls = 0
    assert_eq(std.json.parse(make_raw(mut calls)).at_i64(0), 7)
    assert_eq(calls, 1)
    assert_eq(Clock.now(), before)
}
TAS
native "$tas" test --no-pe --stdlib "$tmp/stdlib/stdlib.tas" "$tmp/leak.tas" -o "$tmp/leak"
native "$tmp/leak"

bad 'outside loop' 'fn main() -> i64 { break }'
bad 'outside loop' 'fn main() -> i64 { let a = if true { continue } else { 1 }; a }'

# Keep the wide loads and checked unrolling on the same trap contract.
cat >"$tmp/guards.tas" <<'TAS'
fn main() -> i64 {
    let mode = args.i64(0)
    var b = Vec[f64].zeroed(8)
    var a = Vec[f64].zeroed(4)
    var p = args.i64(1)
    if mode == 0 {
        var x = 0.0
        var y = 0.0
        for i in 0..4 {
            let t = a[i]
            x += t * b[p]
            y += t * b[p + 1]
            p += 2
        }
        return (x + y) as i64
    }
    var v = Bytes.zeroed(args.i64(2))
    if mode == 1 {
        let stop = args.i64(3)
        while p <= stop { v[p] = 1; p += 2 }
    } else {
        for i in 0..v.len() {
            if i == 1 { v = Bytes.zeroed(1) }
            if i > 0 { v[i] = 1 }
        }
    }
    0
}
TAS
for opt in --no-pe --glitchless; do
    native "$tas" build "$opt" "$tmp/guards.tas" -o "$tmp/guards"
    native "$tmp/guards" 0 0
    native "$tmp/guards" 1 0 33 32
    reject 'index out of bounds' "$tmp/guards" 0 -1
    reject 'index out of bounds' "$tmp/guards" 0 1
    reject 'index out of bounds' "$tmp/guards" 1 -1 32 31
    reject 'index out of bounds' "$tmp/guards" 1 0 32 32
    reject 'index out of bounds' "$tmp/guards" 1 0 32 34
    reject 'index out of bounds' "$tmp/guards" 2 0 5
done
echo '  PASS  12 additional traps for column loads, stride loops and changed lengths'
