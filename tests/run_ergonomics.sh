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

# Negative tests: char literals
bad 'empty char literal' 'test "empty" { let x = '\'''\'' }'
bad 'single character' 'test "multi" { let x = '\''ab'\'' }'
bad 'unknown escape in char literal' 'test "esc" { let x = '\''\q'\'' }'
bad 'invalid hex escape in char literal' 'test "hex" { let x = '\''\xZZ'\'' }'
bad 'invalid hex escape in char literal' 'test "hexshort" { let x = '\''\x4'\'' }'
bad 'unescaped newline in char literal' $'test "nl" { let x = \'\n\' }'
bad 'non-ASCII byte in char literal' "$(printf 'test "nonascii" { let x = '\''\xc3\xa9'\'' }')"
bad 'unterminated char literal' 'test "unterm" { let x = '\''a'

# Negative tests: top-level const
bad 'cyclic const dependency' 'const A = B
const B = A
fn main() -> i64 { A }'
bad 'division by zero in const' 'const D = 1 / 0
fn main() -> i64 { D }'
bad 'modulo by zero in const' 'const M = 1 % 0
fn main() -> i64 { M }'
bad 'INT64_MIN / -1' 'const O = (-9223372036854775807 - 1) / -1
fn main() -> i64 { O }'
bad 'INT64_MIN % -1' 'const O = (-9223372036854775807 - 1) % -1
fn main() -> i64 { O }'
bad 'unsupported expression in const' 'fn f() -> i64 { 1 }
const X = f()
fn main() -> i64 { X }'
bad 'cannot assign to const' 'const X = 1
test "assign" { X = 2 }'
bad 'duplicate const declaration' 'const X = 1
const X = 2
fn main() -> i64 { X }'
bad 'const collides with function name' 'fn foo() -> i64 { 1 }
const foo = 2
fn main() -> i64 { foo() }'
bad 'const collides with struct name' 'struct Foo { x: i64 }
const Foo = 2
fn main() -> i64 { 0 }'
bad 'const is only allowed at top level' 'fn main() -> i64 { const X = 1; X }'
bad 'f64 binary operations are not supported in const expressions' 'const X = 1.5 + 2.5
fn main() -> i64 { 0 }'
bad 'match pattern cannot use local variable' 'const K = 1
test "shadow_match" { let K = 2; let r = match 1 { K => 10, _ => 0 } }'

# Negative tests: struct impl
bad 'cannot call mut self method on immutable or temporary value' 'struct P { x: i64 }
impl P { fn inc(mut self) { self.x += 1 } }
test "imm" { let p = P { x: 1 }; p.inc() }'
bad 'cannot call mut self method on immutable or temporary value' 'struct P { x: i64 }
impl P { fn new(x: i64) -> P { P { x: x } } fn inc(mut self) { self.x += 1 } }
test "tmp" { P.new(1).inc() }'
bad 'cannot call mut self method on immutable or temporary value' 'struct C { x: i64 }
struct O { inner: C }
impl C { fn inc(mut self) { self.x += 1 } }
fn make_o() -> O { O { inner: C { x: 0 } } }
test "tmpfield" { make_o().inner.inc() }'
bad 'cannot mutate field of immutable self' 'struct P { x: i64 }
impl P { fn bad(self) { self.x = 1 } }
test "ro" { let p = P { x: 0 }; p.bad() }'
bad 'cannot call mut self method on immutable or temporary value' 'struct P { x: i64 }
impl P { fn inc(mut self) { self.x += 1 } fn bad(self) { self.inc() } }
test "ro_mut_call" { let p = P { x: 0 }; p.bad() }'
bad 'associated function cannot be called on instance' 'struct P { x: i64 }
impl P { fn new() -> P { P { x: 0 } } }
test "assoc_on_inst" { let p = P.new(); let q = p.new() }'
bad 'instance method cannot be called on type' 'struct P { x: i64 }
impl P { fn dist2(self) -> i64 { self.x * self.x } }
test "inst_on_type" { let p = P { x: 2 }; let d = P.dist2(p) }'
bad 'duplicate method' 'struct P { x: i64 }
impl P { fn f(self) -> i64 { 1 } fn f(self) -> i64 { 2 } }'
bad 'duplicate method' 'struct P { x: i64 }
impl P { fn f(self) -> i64 { 1 } }
impl P { fn f(self) -> i64 { 2 } }'
bad 'impl target must be a struct' 'enum E { A, B }
impl E { fn f(self) -> i64 { 1 } }'
bad 'impl target must be a struct' 'impl i64 { fn f(self) -> i64 { 1 } }'
bad 'impl target must be a struct' 'impl Ghost { fn f(self) -> i64 { 1 } }'
bad 'impl target must be a struct' 'enum E { A }
impl E {}'
bad 'impl target must be a struct' 'impl i64 {}'
bad 'impl target must be a struct' 'impl NoSuchType {}'
bad 'duplicate parameter self' 'struct P { x: i64 }
impl P { fn m(self, self: i64) -> i64 { 1 } }'
echo '  PASS  37 char literal, const, and impl diagnostics all rejected with rc=1'

# Leak check for structs owning Vec/Bytes under instrumented allocator.
cat >"$tmp/bag_leak.tas" <<'TAS'
struct Bag { data: Vec[i64], buf: Bytes, count: i64 }
impl Bag {
    pub fn new() -> Bag {
        var v = Vec[i64].new()
        v.push(10)
        v.push(20)
        var b = Bytes.new()
        b.push('A')
        Bag { data: v, buf: b, count: 2 }
    }
    pub fn push(mut self, x: i64) {
        self.data.push(x)
        self.buf.push(x & 255)
        self.count += 1
    }
    pub fn sum(self) -> i64 {
        var s = 0
        for x in self.data { s += x }
        for b in self.buf { s += b }
        s
    }
}
fn make_shadowed_bag() -> Bag {
    let b = Bag.new()
    {
        var b = Bag.new()
        b.push(99)
        return b
    }
}
fn discard_bag() {
    Bag.new()
}
test "owned struct lifetimes release all allocations" {
    let before = Clock.now()
    for i in 0..200 {
        assert_eq(Bag.new().sum(), 95)
        assert_eq(Bag.new().count, 2)
        var b1 = Bag.new()
        var b2 = b1
        b2.push(i)
        b1 = b1
        assert_eq(b1.sum(), 95)
        var v = Vec[i64].new()
        v.push(7)
        let s1 = Bag { data: v, buf: Bytes.new(), count: 1 }
        let s2 = Bag { data: v, buf: Bytes.new(), count: 2 }
        assert_eq(s1.sum() + s2.sum(), 14)
        let sh = make_shadowed_bag()
        assert_eq(sh.sum(), 293)
    }
    assert_eq(Clock.now(), before)
    // P0-A: discarded owned tail expressions in statement blocks and void fns
    for i in 0..20 { Bag.new() }
    for i in 0..20 { { let b = Bag.new(); b } }
    for i in 0..20 { if true { let b = Bag.new(); b } }
    for i in 0..20 { match i & 1 { 0 => Bag.new(), _ => Bag.new() } }
    for i in 0..20 { discard_bag() }
    {
        let outer = Bag.new()
        let with_outer = Clock.now()
        for i in 0..20 { { outer } }
        assert_eq(Clock.now(), with_outer)
    }
    assert_eq(Clock.now(), before)
    // P0-B: field and index assignment to rvalue owned struct
    for i in 0..20 {
        var v = Vec[i64].new()
        v.push(2)
        Bag.new().data = v
    }
    assert_eq(Clock.now(), before)
    Bag.new().data[0] = 99
    assert_eq(Clock.now(), before)
}
TAS
native "$tas" test --no-pe --stdlib "$tmp/stdlib/stdlib.tas" "$tmp/bag_leak.tas" -o "$tmp/bag_leak"
native "$tmp/bag_leak"

# Stage 3 PE vs --glitchless equivalence for closed programs using const and impl.
cat >"$tmp/pe_const.tas" <<'TAS'
const BASE = 40
const EXTRA = BASE + 2
const FLAG = EXTRA == 42
const MSG = "const-" + "ok"
fn main() -> i64 {
    println(EXTRA)
    println(FLAG)
    println(MSG)
    EXTRA - 42
}
TAS
native "$tas" build "$tmp/pe_const.tas" -o "$tmp/pe_const_pe"
native "$tas" build --glitchless "$tmp/pe_const.tas" -o "$tmp/pe_const_gl"
native "$tmp/pe_const_pe" >"$tmp/pe_const_pe.out"
native "$tmp/pe_const_gl" >"$tmp/pe_const_gl.out"
cmp "$tmp/pe_const_pe.out" "$tmp/pe_const_gl.out"
printf '42\ntrue\nconst-ok\n' >"$tmp/pe_const.exp"
cmp "$tmp/pe_const_pe.out" "$tmp/pe_const.exp"

cat >"$tmp/pe_impl.tas" <<'TAS'
const STEP = 3
struct Acc { v: i64 }
impl Acc {
    pub fn new(v: i64) -> Acc { Acc { v: v } }
    pub fn add(mut self, d: i64) { self.v += d }
    pub fn get(self) -> i64 { self.v }
}
fn main() -> i64 {
    var a = Acc.new(10)
    a.add(STEP)
    a.add('A')
    println(a.get())
    0
}
TAS
native "$tas" build "$tmp/pe_impl.tas" -o "$tmp/pe_impl_pe"
native "$tas" build --glitchless "$tmp/pe_impl.tas" -o "$tmp/pe_impl_gl"
native "$tmp/pe_impl_pe" >"$tmp/pe_impl_pe.out"
native "$tmp/pe_impl_gl" >"$tmp/pe_impl_gl.out"
cmp "$tmp/pe_impl_pe.out" "$tmp/pe_impl_gl.out"
printf '78\n' >"$tmp/pe_impl.exp"
cmp "$tmp/pe_impl_pe.out" "$tmp/pe_impl.exp"
echo '  PASS  Stage 3 PE vs --glitchless equivalence for const and impl'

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
