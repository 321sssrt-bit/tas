#!/usr/bin/env bash
# Check diagnostics, traps (including unused loads), and standalone installations.
set -euo pipefail
tas="$(realpath "${1:-build/tas-stage2}")"
tmp="$(mktemp -d /tmp/tas_native_safety_XXXXXX)"
trap 'rm -rf "$tmp"' EXIT
src="$tmp/case.tas"
exe="$tmp/program"

reject() {
    local pattern="$1" rc=0
    shift
    "$@" >"$tmp/out" 2>"$tmp/err" || rc=$?
    if [[ $rc != 1 ]] || ! grep -Fq "$pattern" "$tmp/err"; then
        echo "FAIL: $* exited $rc, expected rc=1 with '$pattern' on stderr" >&2
        cat "$src" "$tmp/err" >&2
        exit 1
    fi
}

bad() {
    printf '%s\n' "$2" >"$src"
    for cmd in build check test; do
        reject "$1" "$tas" "$cmd" "$src" -o "$tmp/unexpected"
        test ! -e "$tmp/unexpected"
    done
}

bad 'i64 and str' 'fn main() -> i64 { let total = 42; total * 31 + "i" }'
bad 'expected i64, got str' 'fn main() -> i64 { let x: i64 = "bad"; 0 }'
bad 'assignment' 'fn main() -> i64 { var x = 1; x = "bad"; 0 }'
bad 'expected 1 arguments' 'fn f(x: i64) -> i64 { x } fn main() -> i64 { f() }'
bad 'expected i64, got str' 'fn f(x: i64) -> i64 { x } fn main() -> i64 { f("bad") }'
bad 'undefined variable missing' 'fn main() -> i64 { missing }'
bad 'undefined function' 'fn main() -> i64 { missing() }'
bad 'undefined variable x' 'fn main() -> i64 { if true { let x = 1 }; x }'
bad 'return' 'fn main() -> i64 { return "bad" }'
bad 'return' 'fn f() -> bool { 2 } fn main() -> i64 { 0 }'
bad 'return' 'fn f(b: bool) -> str { if b { return "yes" } }'
bad 'return' 'fn main() -> i64 { with task.deterministic(seed: 0) { "bad" } }'
bad 'invalid unary' 'fn main() -> i64 { let b = !1; 0 }'
for expr in '"s" - 1' 'true + 1' '1 && true' 'true || 1' 'true == 1' '1 != "a"' '"a" < 0' 'true > false' '1 <= false' '0 >= "x"'; do
    bad 'incompatible operands' "fn main() -> i64 { let x = $expr; 0 }"
done
bad 'expected i64' 'struct P { x: i64 } fn main() -> i64 { let p = P { x: "bad" }; 0 }'
bad 'assignment' 'struct P { x: i64 } fn main() -> i64 { var p = P { x: 1 }; p.x = true; 0 }'
bad 'unknown field' 'struct P { x: i64 } fn main() -> i64 { let p = P { x: 1 }; p.y }'
bad 'expected i64' 'test "push" { var v = Vec.new(); v.push("bad") }'
bad 'expected i64' 'test "index" { var b = Bytes.zeroed(2); b["x"] = 1 }'
bad 'expected str' 'test "map" { var m = StrMap.new(); m.insert(1, 2) }'
bad 'expected i64' 'test "intrinsic" { let x = __tas_load_i64("a") }'
bad 'undefined function' 'test "intrinsic" { __tas_unknown() }'
bad 'undefined function' 'fn main() -> i64 { 0 } test "unused" { missing() }'
bad 'mut argument mismatch' 'test "cursor" { var p = 0; let b = Bytes.new(); std.json.skip_ws(b, p) }'
bad 'expected str' 'test "pattern" { let r = std.regex.compile(3) }'
bad 'expected 2 arguments' 'test "arity" { let s = std.fmt.hex(0) }'
bad 'undefined function' 'test "private" { let n = std.bigint.base() }'
echo '  PASS  type diagnostics on build, check and test'

bounds() {
    local init="$1" value="$2" idx operation
    for idx in 'v.len()' '-1'; do
        for operation in "let unused = v[$idx]" "v[$idx] = $value"; do
            printf 'fn main() -> i64 { %s; %s; 0 }\n' "$init" "$operation" >"$src"
            "$tas" build "$src" -o "$exe"
            reject 'index out of bounds' "$exe"
            printf 'test "bounds" { %s; %s }\n' "$init" "$operation" >"$src"
            "$tas" test "$src" -o "$exe"
            reject 'index out of bounds' "$exe"
        done
    done
}
bounds 'var v = Vec.zeroed(1)' 7
bounds 'var v = Vec[f64].zeroed(1)' 1.5
bounds 'var v = StrVec.with_capacity(4); v.push("ok")' '"x"'
bounds 'var v = Bytes.zeroed(1)' 42
echo '  PASS  32 native out-of-bounds traps'

# The limit may be stale, inclusive, or paired with a negative start.
for body in \
    'for i in 0..=v.len() { v[i] = 0 }' \
    'for i in -1..v.len() { let unused = v[i] }' \
    'for i in 0..v.len() { let unused = v.pop(); v[i] = 1 }' \
    'let n = v.len(); let last = v.pop(); for i in 0..n { let unused = v[i] }' \
    'for i in 0..v.len() { let unused = v[i + 1] }'; do
    printf 'fn main() -> i64 { var v = Vec.zeroed(3); %s; 0 }\n' "$body" >"$src"
    "$tas" build --no-pe "$src" -o "$exe"
    reject 'index out of bounds' "$exe"
done
echo '  PASS  counted-loop bounds after mutation and at both endpoints'

bad 'mut argument mismatch' 'fn main() -> i64 { var b = Bytes.zeroed(32); std.crypto.sha256_into(b, b); 0 }'
for size in 31 33; do
    printf 'fn main() -> i64 { var b = Bytes.zeroed(%s); std.crypto.sha256_into(b, mut b); 0 }\n' "$size" >"$src"
    "$tas" build --no-pe "$src" -o "$exe"
    reject 'index out of bounds' "$exe"
done

for body in \
    'var v = VecU32.zeroed(2); let unused = v.get(-1)' \
    'var v = VecU32.zeroed(2); let unused = v.get(2)' \
    'var v = VecU32.zeroed(2); v.set(-1, 1)' \
    'var v = VecU32.zeroed(2); v.set(2, 1)' \
    'var v = VecI32.zeroed(2); let unused = v.get(-1)' \
    'var v = VecI32.zeroed(2); let unused = v.get(2)' \
    'var v = VecI32.zeroed(2); v.set(-1, 1)' \
    'var v = VecI32.zeroed(2); v.set(2, 1)' \
    'let b = Bytes.zeroed(15); let unused = std.simd.load_u8x16(b, 0)' \
    'let b = Bytes.zeroed(16); let unused = std.simd.load_u8x16(b, 1)' \
    'let b = Bytes.zeroed(16); let unused = std.simd.load_u8x16(b, -1)' \
    'var b = Bytes.zeroed(16); std.simd.store_u8x16(mut b, 1, std.simd.splat_u8(1))' \
    'let a = std.simd.splat_u8(1); let unused = std.simd.ext_u8x16(a, a, 16)' \
    'let a = std.simd.splat_u8(1); let unused = std.simd.extract_i64(a, 2)' \
    'var b = Bytes.zeroed(16); std.simd.bytes_fill(mut b, 8, 9, 1)' \
    'let b = Bytes.zeroed(16); let unused = std.simd.bytes_find(b, -1, 0)' \
    'var v = Vec.zeroed(2); var k = Vec.zeroed(2); k[1] = 5; std.sort.counting_i64(mut v, k, 5)' \
    'var v = Vec.zeroed(2); var k = Vec.zeroed(2); k[0] = -1; std.sort.counting_i64(mut v, k, 5)' \
    'var v = Vec.zeroed(2); std.sort.counting_by_key(mut v, 64, 15)' \
    'var q = BucketQueue.new(10); q.push(5, 1); q.push(4, 2)' \
    'var q = BucketQueue.new(10); q.push(5, 1); q.push(16, 2)' \
    'var q = BucketQueue.new(10); q.push(-1, 1)' \
    'var v = VecU32 { buf: Bytes.new() }; let unused = v.get(0)' \
    'var v = VecU32 { buf: Bytes.new() }; v.set(0, 1)' \
    'var v = VecU32 { buf: Bytes.zeroed(3) }; let unused = v.get(0)' \
    'var v = VecI32 { buf: Bytes.new() }; let unused = v.get(0)' \
    'var v = VecI32 { buf: Bytes.new() }; v.set(0, 1)' \
    'var q = BucketQueue { heads: Bytes.new(), bits: Vec.new(), pool_val: Vec.new(), pool_next: Bytes.new(), mask: 63, wmask: 0, max_delta: 63, cur_dist: 0, last_dist: 0, len: 1, free_head: 0 }; q.push(0, 1)' \
    'var q = BucketQueue { heads: Bytes.new(), bits: Vec.new(), pool_val: Vec.new(), pool_next: Bytes.new(), mask: 63, wmask: 0, max_delta: 63, cur_dist: 0, last_dist: 0, len: 1, free_head: 0 }; let unused = q.pop()' \
    'var q = BucketQueue { heads: Bytes.new(), bits: Vec.new(), pool_val: Vec.new(), pool_next: Bytes.new(), mask: 63, wmask: 0, max_delta: 63, cur_dist: 0, last_dist: 0, len: 1, free_head: 0 }; q.clear()' \
    'var q = BucketQueue.new(63); q.len = 1; let unused = q.pop()' \
    'var q = BucketQueue.new(63); q.mask = 9223372036854775807; q.push(0, 1)' \
    'var q = BucketQueue.new(63); q.free_head = 5; q.push(0, 1)' \
    'var v = VecU32.zeroed(2); std.sort.counting_u32_by_key(mut v, 32, 15)' \
    'var k = VecU32.filled(2, 5); let unused = std.sort.counting_u32_pairs(k, 5)' \
    'var k = VecU32.filled(2, 5); let unused = std.sort.counting_u32_order(k, 5)' \
    'let m = HashMap.new(); let unused = std.map.slot_key(m, 0)' \
    'let m = HashMap.new(); let unused = std.map.slot_val(m, 0)'; do
    printf 'fn main() -> i64 { %s; 0 }\n' "$body" >"$src"
    "$tas" build --no-pe "$src" -o "$exe"
    reject 'index out of bounds' "$exe"
done
bad 'unknown field' 'use std.vec32
fn main() -> i64 { let v = VecU32 { buf: Bytes.new(), len: 10 }; 0 }'
echo '  PASS  38 VecU32/VecI32/std.simd/std.sort/std.map/BucketQueue bounds & invariant traps'

# Legacy file I/O and JSON documents work without any of the seven extra files.
mkdir "$tmp/minimal"
cp stdlib/rt_*.tas stdlib/stdlib.tas stdlib/std_json.tas "$tmp/minimal/"
cat >"$src" <<'TAS'
struct Date { custom: i64 }
fn main() -> i64 {
    let d: Date = Date { custom: 42 }
    let doc = std.json.parse("[]")
    assert(doc.is_valid())
    assert(std.io.file_exists(args.str(0)))
    assert_eq(d.custom, 42)
    0
}
TAS
"$tas" build --no-pe --stdlib "$tmp/minimal/stdlib.tas" "$src" -o "$exe"
"$exe" "$src"
cat >"$src" <<'TAS'
fn main() -> i64 {
    var b = Bytes.new()
    b.push(33)
    assert(std.io.read_line_bytes(mut b))
    assert(str.from_bytes(b) == "!foo")
    assert(std.io.read_line() == "bar")
    var blank = Bytes.new()
    assert(std.io.read_line_bytes(mut blank))
    assert_eq(blank.len(), 0)
    let rest = std.io.read_stdin()
    assert(str.from_bytes(rest) == "baz\r")
    assert(!std.io.read_line_bytes(mut b))
    assert(std.io.read_line() == "")
    0
}
TAS
"$tas" build "$src" -o "$exe"
printf 'foo\r\nbar\n\nbaz\r' | "$exe"
cat >"$src" <<'TAS'
fn main() -> i64 {
    // 1. Line 1: 4095 'a' + "\r\n" (CRLF split right across 4096-byte buffer refill!)
    var l1 = Bytes.new()
    assert(std.io.read_line_bytes(mut l1))
    assert_eq(l1.len(), 4095)
    assert_eq(l1[0], 97)
    assert_eq(l1[4094], 97)
    // 2. Line 2: 4094 'b' + "\r" at buf[4095] + "x\n" (CR NOT before LF across refill!)
    var l2 = Bytes.new()
    assert(std.io.read_line_bytes(mut l2))
    assert_eq(l2.len(), 4096)
    assert_eq(l2[0], 98)
    assert_eq(l2[4093], 98)
    assert_eq(l2[4094], 13)
    assert_eq(l2[4095], 120)
    // 3. Line 3: "\r\r\n" -> preserves first '\r', strips single '\r' before '\n'
    var l3 = Bytes.new()
    assert(std.io.read_line_bytes(mut l3))
    assert_eq(l3.len(), 1)
    assert_eq(l3[0], 13)
    // 4. Line 4: 10000 'c' without trailing newline (multi-refill super-long line at EOF)
    var l4 = Bytes.new()
    assert(std.io.read_line_bytes(mut l4))
    assert_eq(l4.len(), 10000)
    assert_eq(l4[0], 99)
    assert_eq(l4[9999], 99)
    // 5. EOF
    assert(!std.io.read_line_bytes(mut l4))
    0
}
TAS
"$tas" build "$src" -o "$exe"
python3 -c 'import sys; sys.stdout.buffer.write(b"a"*4095 + b"\r\n" + b"b"*4094 + b"\rx\n" + b"\r\r\n" + b"c"*10000)' | "$exe"
echo '  PASS  lazy v5 modules and buffered stdin 4KiB CRLF, multi-refill, remainder and EOF'

# Explicit imports, including unused function bodies, must still typecheck.
printf 'use "child.tas"\nfn main() -> i64 { 0 }\n' >"$src"
printf 'fn dead() -> i64 { "wrong" }\n' >"$tmp/child.tas"
reject 'return' "$tas" build --no-pe "$src" -o "$exe"
printf 'fn dead() -> i64 { std.hash.crc32c(Bytes.new()) }\n' >"$tmp/child.tas"
"$tas" build --no-pe "$src" -o "$exe"
printf 'fn main() -> i64 { 0 }\n' >"$tmp/empty.tas"
"$tas" build --no-pe "$tmp/empty.tas" -o "$tmp/empty"
cmp "$exe" "$tmp/empty"
echo '  PASS  transitive stdlib imports, dead function checking and stripping'

cat >"$src" <<'TAS'
fn main() -> i64 {
    let x = args.i64(0)
    let y = args.i64(1)
    let shifted = ushr(y, 13)
    assert_eq(x ^ shifted, 40)
    assert_eq(shifted, 2)
    assert_eq(x ^ ushr(-y, 63), 43)
    assert_eq(x ^ ushr(y, 64), 16426)
    assert_eq(x ^ ushr(y, 77), 40)
    let wide = (x << 32) + y
    assert_eq(ushr(wide, 4) & 4294967295, 2684355584)
    assert_eq(ushr(wide, 32) & 4294967295, 42)
    assert_eq(ushr(wide & 4294967295, 4) & 4294967295, 1024)
    assert_eq((x - (y << 1)) & 4294967295, 4294934570)
    assert_eq(x + (-y >> 13), 40)
    assert_eq((x ^ ushr(wide, 4)) & 4294967295, 2684355626)
    var b = Bytes.zeroed(1)
    if (x == 42 || b[-1] == 1) && !(y == 0 && b[1] == 1) { b[0] = 7 }
    assert_eq(b[0], 7)
    0
}
TAS
"$tas" build --no-pe "$src" -o "$exe"
"$exe" 42 16384
echo '  PASS  XOR with shared and masked logical shifts'

if [[ -r /proc/self/smaps_rollup ]]; then
    cat >"$src" <<'TAS'
use std.crypto
fn checkpoint() {
    println(1)
    assert_eq(__tas_syscall3(63, 0, __tas_alloca(16), 1), 1)
}
fn main() -> i64 {
    let input = Bytes.zeroed(400000)
    var h = std.crypto.sha256_bytes(input)
    checkpoint()
    for i in 0..2000 { h = std.crypto.sha256_bytes(h) }
    checkpoint()
    assert(std.crypto.sha256_hex(h) == "516d04b29d2a47a7cdb0013280c6456bc1b57f1a53daa3369a3e21f2d4bc03dc")
    0
}
TAS
    "$tas" build --no-pe "$src" -o "$exe"
    # Read current RSS at both checkpoints, excluding the shell's pre-exec peak.
    mkfifo "$tmp/resume" "$tmp/ready"
    "$exe" <"$tmp/resume" >"$tmp/ready" &
    pid=$!
    for sample in before after; do
        read -r ready <&4
        [[ $ready == 1 ]]
        read -r "$sample" < <(awk '/^Rss:/ {print $2}' "/proc/$pid/smaps_rollup")
        printf x >&3
    done 3>"$tmp/resume" 4<"$tmp/ready"
    wait "$pid"
    echo "  sha256_bytes 2000 rounds, RSS $before -> $after KiB"
    (( before > 0 && after <= before + 16 ))
fi

cat >"$src" <<'TAS'
fn answer() -> i64 { with task.deterministic(seed: 0) { 42 } }
fn main() -> i64 {
    let n = args.i64(0)
    var v = Vec.zeroed(n)
    for i in 0..n { v[i] = i }
    assert_eq(v[n - 1], n - 1)
    let f: f64 = v[0] + 1.5
    assert f == 1.5 && "ok" == "ok"
    println(answer())
    0
}
TAS
"$tas" check "$src" -o "$tmp/unexpected"
test ! -e "$tmp/unexpected"
# Record end-to-end latency on this host without imposing a flaky CI deadline.
TIMEFORMAT='  Sample native build took %3R s'
time "$tas" build "$src" -o "$exe"
test "$("$exe" 7)" = 42
mkdir -p "$tmp/bin" "$tmp/lib/tas"
cp "$tas" "$tmp/bin/tas"
stdlib="$(realpath stdlib)"
(
    cd "$tmp"
    if [[ ! -e /usr/local/lib/tas/stdlib/stdlib.tas ]]; then
        reject 'standard library not found' bin/tas build "$src" -o "$exe"
    fi
    reject 'standard library not found' bin/tas check "$src" --stdlib missing.tas
    bin/tas check "$src" --stdlib "$stdlib/stdlib.tas"
    ln -s "$stdlib" lib/tas/stdlib
    bin/tas build "$src" -o "$exe"
    test "$("$exe" 7)" = 42
    ln -s "$stdlib" bin/stdlib
    bin/tas build "$src" -o "$exe"
    test "$("$exe" 7)" = 42
    echo 'fn main() -> i64 { 0 }' >"$src"
    bin/tas build "$src" --no-stdlib -o "$exe"
    "$exe"
)
echo '  PASS  valid program, check-only and portable stdlib discovery'
