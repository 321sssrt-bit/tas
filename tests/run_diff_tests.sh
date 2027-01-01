#!/usr/bin/env bash
set -euo pipefail

TAS="${1:-./build/tas}"
TMPDIR="$(mktemp -d /tmp/tas_diff_suite_XXXXXX)"
trap 'rm -rf "$TMPDIR"' EXIT

echo "=== Running 4-way differential & compiled C11 adversarial tests ==="

# 1. paint() must NOT be misidentified as quicksort
cat <<'EOF' > "$TMPDIR/adv_paint.tas"
pub fn paint(mut a: Vec[i64], l: i64, r: i64) {
    if l <= r {
        a[l] = 7
        paint(mut a, l + 1, r)
    }
}
pub fn main() -> i64 {
    var a = Vec.new()
    a.push(9); a.push(1); a.push(5); a.push(2)
    paint(mut a, 0, 3)
    println(a[0] * 1000 + a[1] * 100 + a[2] * 10 + a[3])
    0
}
EOF
"$TAS" diff "$TMPDIR/adv_paint.tas"

# 2. Broken sieve (is_comp[j] = 0) must NOT match sieve rewrite
cat <<'EOF' > "$TMPDIR/adv_sieve0.tas"
pub fn main() -> i64 {
    let n: i64 = 30
    var is_comp = Bytes.zeroed(n)
    var p: i64 = 2
    while p * p < n {
        if is_comp[p] == 0 {
            var j: i64 = p * p
            while j < n { is_comp[j] = 0; j += p }
        }
        p += 1
    }
    var count: i64 = 0
    var sum: i64 = 0
    for i in 2..n {
        if is_comp[i] == 0 { count += 1; sum += i }
    }
    println(count * 10000 + sum)
    0
}
EOF
"$TAS" diff "$TMPDIR/adv_sieve0.tas"

# 3. sum_tail(4_000_000_000, 0) overflow-safe across ELF and --no-pe C11
cat <<'EOF' > "$TMPDIR/adv_sum4b.tas"
pub fn sum_tail(n: i64, acc: i64) -> i64 {
    if n <= 0 { return acc }
    become sum_tail(n - 1, acc + n)
}
pub fn main() -> i64 {
    println(sum_tail(4_000_000_000, 0))
    0
}
EOF
"$TAS" build "$TMPDIR/adv_sum4b.tas" -o "$TMPDIR/sum4b_elf"
"$TAS" build --no-pe "$TMPDIR/adv_sum4b.tas" -o "$TMPDIR/sum4b_c"
out_elf="$("$TMPDIR/sum4b_elf")"
out_c="$("$TMPDIR/sum4b_c")"
if [ "$out_elf" != "8000000002000000000" ] || [ "$out_c" != "8000000002000000000" ]; then
    echo "FAIL adv_sum4b: elf=$out_elf c=$out_c" >&2
    exit 1
fi
echo "  PASS       adv_sum4b (elf == c11 == 8000000002000000000)"

# 4. LCG with loop-variant a.len() & non-pow2 mask
cat <<'EOF' > "$TMPDIR/adv_lcg_impure.tas"
pub fn lcg_badmask(n: i64, st: i64) -> i64 {
    if n <= 0 { return st }
    let nxt = (st * 17 + 5) & 0x1234
    become lcg_badmask(n - 1, nxt)
}
pub fn main() -> i64 {
    var a = Vec.new()
    var s: i64 = 1
    for i in 0..8 {
        s = (s * 3 + a.len()) & 255
        a.push(s)
    }
    println(a[7] * 100000 + lcg_badmask(40, 9))
    0
}
EOF
"$TAS" diff "$TMPDIR/adv_lcg_impure.tas"

# 5. Impure make_tree with println(9) must NOT be deforested
cat <<'EOF' > "$TMPDIR/adv_tree_side.tas"
enum T { L, N(T, T) }
pub fn make_t(d: i64) -> T {
    if d <= 0 { return T.L }
    println(9)
    let l = make_t(d - 1)
    let r = make_t(d - 1)
    T.N(l, r)
}
pub fn check_t(t: T) -> i64 {
    match t { .L => 1, .N(l, r) => 1 + check_t(l) + check_t(r) }
}
pub fn main() -> i64 {
    println(check_t(make_t(2)))
    0
}
EOF
"$TAS" diff "$TMPDIR/adv_tree_side.tas"

# 6. v.push(v.len()) self-dependence must NOT be deforested
cat <<'EOF' > "$TMPDIR/adv_vec_self.tas"
pub fn main() -> i64 {
    var v = Vec.with_capacity(12)
    for i in 0..12 { v.push(v.len()) }
    var s: i64 = 0
    for i in 0..v.len() { s += v[i] }
    println(s)
    0
}
EOF
"$TAS" diff "$TMPDIR/adv_vec_self.tas"

# 7. Sort-to-select nested mutation (if true { k = 1 })
cat <<'EOF' > "$TMPDIR/adv_select_mut.tas"
pub fn qsort(mut a: Vec[i64], lo0: i64, hi0: i64) {
    var lo: i64 = lo0; var hi: i64 = hi0
    while lo < hi {
        let pivot: i64 = a[lo + ((hi - lo) >> 1)]
        var i: i64 = lo; var j: i64 = hi
        while i <= j {
            while a[i] < pivot { i += 1 }
            while a[j] > pivot { j -= 1 }
            if i <= j { let tmp: i64 = a[i]; a[i] = a[j]; a[j] = tmp; i += 1; j -= 1 }
        }
        if j - lo < hi - i { if lo < j { qsort(mut a, lo, j) }; lo = i } else { if i < hi { qsort(mut a, i, hi) }; hi = j }
    }
}
pub fn main() -> i64 {
    var a = Vec.new()
    a.push(50); a.push(10); a.push(40); a.push(20); a.push(30)
    var k: i64 = 0
    qsort(mut a, 0, 4)
    if true { k = 2 }
    println(a[k])
    0
}
EOF
"$TAS" diff "$TMPDIR/adv_select_mut.tas"

# 8. Poly checksum early return of accumulated `h`
cat <<'EOF' > "$TMPDIR/adv_poly_reth.tas"
pub fn main() -> i64 {
    var v = Vec.new()
    v.push(10); v.push(20); v.push(5)
    var h: i64 = 0
    for i in 0..v.len() {
        if i > 0 && v[i - 1] > v[i] { println(h); return 3 }
        h = (h * 31 + v[i]) & 2147483647
    }
    println(h)
    0
}
EOF
"$TAS" diff "$TMPDIR/adv_poly_reth.tas"

# 9. mut scalar param bump(mut x) + non-zero main() tail exit code `7`
cat <<'EOF' > "$TMPDIR/adv_mut_exit.tas"
pub fn bump(mut x: i64) {
    x += 5
}
pub fn main() -> i64 {
    var v: i64 = 10
    bump(mut v)
    println(v)
    7
}
EOF
"$TAS" diff "$TMPDIR/adv_mut_exit.tas"

# 10. Dynamic CLI input binary (`bench/tas/dynamic_pipeline.tas`)
"$TAS" build bench/tas/dynamic_pipeline.tas -o "$TMPDIR/dyn_pipe"
for tc in "2000000 42 529663518" "1500000 777 723021046" "0 42 0" "1 42 1250496027" "17 -5 903835228"; do
    set -- $tc
    got="$("$TMPDIR/dyn_pipe" "$1" "$2")"
    if [ "$got" != "$3" ]; then
        echo "FAIL dynamic_pipeline($1, $2): got=$got expected=$3" >&2
        exit 1
    fi
done
echo "  PASS       dynamic_pipeline (5/5 runtime CLI inputs exact)"

echo "=== Running Extended Adversarial Regression & ASan/UBSan Tests ==="

# 11. fused: non-zero initial checksum (`checksum = state`) must NOT fuse
cat <<'EOF' > "$TMPDIR/r4_fused.tas"
pub fn qsort(mut a: Vec[i64], lo0: i64, hi0: i64) {
    var lo: i64 = lo0; var hi: i64 = hi0
    while lo < hi {
        let pivot: i64 = a[lo + ((hi - lo) >> 1)]
        var i: i64 = lo; var j: i64 = hi
        while i <= j {
            while a[i] < pivot { i += 1 }
            while a[j] > pivot { j -= 1 }
            if i <= j { let tmp: i64 = a[i]; a[i] = a[j]; a[j] = tmp; i += 1; j -= 1 }
        }
        if j - lo < hi - i { if lo < j { qsort(mut a, lo, j) }; lo = i } else { if i < hi { qsort(mut a, i, hi) }; hi = j }
    }
}
pub fn main() -> i64 {
    let n: i64 = 32
    var state: i64 = 42
    var a = Vec.with_capacity(n)
    for i in 0..n { state = (state * 1103515245 + 12345) & 2147483647; a.push(state) }
    qsort(mut a, 0, n - 1)
    var checksum: i64 = state
    for i in 0..a.len() {
        if i > 0 && a[i - 1] > a[i] { return 2 }
        checksum = (checksum * 31 + a[i]) & 2147483647
    }
    println(checksum)
    0
}
EOF
"$TAS" diff "$TMPDIR/r4_fused.tas"

# 12. fusedbase: poly_base mentions `state` must NOT fuse
cat <<'EOF' > "$TMPDIR/r4_fusedbase.tas"
pub fn qsort(mut a: Vec[i64], lo0: i64, hi0: i64) {
    var lo: i64 = lo0; var hi: i64 = hi0
    while lo < hi {
        let pivot: i64 = a[lo + ((hi - lo) >> 1)]
        var i: i64 = lo; var j: i64 = hi
        while i <= j {
            while a[i] < pivot { i += 1 }
            while a[j] > pivot { j -= 1 }
            if i <= j { let tmp: i64 = a[i]; a[i] = a[j]; a[j] = tmp; i += 1; j -= 1 }
        }
        if j - lo < hi - i { if lo < j { qsort(mut a, lo, j) }; lo = i } else { if i < hi { qsort(mut a, i, hi) }; hi = j }
    }
}
pub fn main() -> i64 {
    let n: i64 = 32
    var state: i64 = 42
    var a = Vec.with_capacity(n)
    for i in 0..n { state = (state * 1103515245 + 12345) & 2147483647; a.push(state) }
    qsort(mut a, 0, n - 1)
    var checksum: i64 = 0
    for i in 0..a.len() {
        if i > 0 && a[i - 1] > a[i] { return 2 }
        checksum = (checksum * state + a[i]) & 2147483647
    }
    println(checksum)
    0
}
EOF
"$TAS" diff "$TMPDIR/r4_fusedbase.tas"

# 13. qskip (`while lo + 5 < hi`) & qstop (`if hi0 - lo0 <= 4 { return }`) must NOT match qsort
cat <<'EOF' > "$TMPDIR/r4_qskip_qstop.tas"
pub fn qskip(mut a: Vec[i64], lo0: i64, hi0: i64) {
    var lo: i64 = lo0; var hi: i64 = hi0
    while lo + 5 < hi {
        let pivot: i64 = a[lo + ((hi - lo) >> 1)]
        var i: i64 = lo; var j: i64 = hi
        while i <= j {
            while a[i] < pivot { i += 1 }
            while a[j] > pivot { j -= 1 }
            if i <= j { let tmp: i64 = a[i]; a[i] = a[j]; a[j] = tmp; i += 1; j -= 1 }
        }
        if j - lo < hi - i { if lo < j { qskip(mut a, lo, j) }; lo = i } else { if i < hi { qskip(mut a, i, hi) }; hi = j }
    }
}
pub fn qstop(mut a: Vec[i64], lo0: i64, hi0: i64) {
    if hi0 - lo0 <= 4 { return }
    var lo: i64 = lo0; var hi: i64 = hi0
    while lo < hi {
        let pivot: i64 = a[lo + ((hi - lo) >> 1)]
        var i: i64 = lo; var j: i64 = hi
        while i <= j {
            while a[i] < pivot { i += 1 }
            while a[j] > pivot { j -= 1 }
            if i <= j { let tmp: i64 = a[i]; a[i] = a[j]; a[j] = tmp; i += 1; j -= 1 }
        }
        if j - lo < hi - i { if lo < j { qstop(mut a, lo, j) }; lo = i } else { if i < hi { qstop(mut a, i, hi) }; hi = j }
    }
}
pub fn main() -> i64 {
    var a = Vec.new()
    a.push(5); a.push(1); a.push(4); a.push(2); a.push(3)
    var b = a
    qskip(mut a, 0, 4)
    qstop(mut b, 0, 4)
    println(a[0] * 100 + a[1] * 10 + b[0])
    0
}
EOF
"$TAS" diff "$TMPDIR/r4_qskip_qstop.tas"

# 14. select & selectAssert: mut arg mutation inside for / assert_eq must reject Sort-to-Select
cat <<'EOF' > "$TMPDIR/r4_select_mut_assert.tas"
pub fn bump_ret(mut x: i64) -> i64 {
    x += 2
    1
}
pub fn qsort(mut a: Vec[i64], lo0: i64, hi0: i64) {
    var lo: i64 = lo0; var hi: i64 = hi0
    while lo < hi {
        let pivot: i64 = a[lo + ((hi - lo) >> 1)]
        var i: i64 = lo; var j: i64 = hi
        while i <= j {
            while a[i] < pivot { i += 1 }
            while a[j] > pivot { j -= 1 }
            if i <= j { let tmp: i64 = a[i]; a[i] = a[j]; a[j] = tmp; i += 1; j -= 1 }
        }
        if j - lo < hi - i { if lo < j { qsort(mut a, lo, j) }; lo = i } else { if i < hi { qsort(mut a, i, hi) }; hi = j }
    }
}
pub fn main() -> i64 {
    var a = Vec.new()
    a.push(50); a.push(10); a.push(40); a.push(20); a.push(30)
    var k: i64 = 0
    qsort(mut a, 0, 4)
    assert_eq(bump_ret(mut k), 1)
    var m: i64 = 0
    for _ in 0..bump_ret(mut m) { }
    println(a[k] * 100 + a[m])
    0
}
EOF
"$TAS" diff "$TMPDIR/r4_select_mut_assert.tas"

# 15. poly: acc_var is a mut param of enclosing fn (`check(v, mut h)`) w/ early return
cat <<'EOF' > "$TMPDIR/r4_poly_mutparam.tas"
pub fn check_mut(v: Vec[i64], mut h: i64) -> i64 {
    for i in 0..v.len() {
        if i > 0 && v[i - 1] > v[i] { return 3 }
        h = (h * 31 + v[i]) & 2147483647
    }
    0
}
pub fn main() -> i64 {
    var v = Vec.new()
    v.push(10); v.push(20); v.push(5)
    var h: i64 = 0
    let rc = check_mut(v, mut h)
    println(rc * 10000 + h)
    0
}
EOF
"$TAS" diff "$TMPDIR/r4_poly_mutparam.tas"

# 16. sieveshadow, coltail, colshadow
cat <<'EOF' > "$TMPDIR/r4_sieve_col_strict.tas"
pub fn collatz_loud(start: i64) -> i64 {
    var n = start
    var steps: i64 = 0
    while n != 1 {
        if n % 2 == 0 { n = n / 2 } else { n = n * 3 + 1 }
        steps += 1
        println(n)
    }
    steps
}
pub fn collatz_pure(start: i64) -> i64 {
    var n = start
    var steps: i64 = 0
    while n != 1 {
        if n % 2 == 0 { n = n / 2 } else { n = n * 3 + 1 }
        steps += 1
    }
    steps
}
pub fn main() -> i64 {
    // sieveshadow: inner var `n` shadows outer `n`
    let n: i64 = 12
    var is_comp = Bytes.zeroed(n)
    var p: i64 = 2
    while p * p < n {
        if is_comp[p] == 0 {
            var n: i64 = p * p
            while n < n { is_comp[n] = 1; n += p }
        }
        p += 1
    }
    var cnt: i64 = 0
    var sm: i64 = 0
    for i in 2..n { if is_comp[i] == 0 { cnt += 1; sm += i } }
    println(cnt * 1000 + sm)

    // coltail: loud collatz must print intermediate values
    var tot1: i64 = 0
    for i in 1..=3 { tot1 += collatz_loud(i) }
    println(tot1)

    // colshadow: loop var `tot2` shadows outer `tot2`
    var tot2: i64 = 77
    for tot2 in 1..=5 { tot2 += collatz_pure(tot2) }
    println(tot2)
    0
}
EOF
"$TAS" diff "$TMPDIR/r4_sieve_col_strict.tas"

# 17. vec / bytes value-copy, self-assign (`v = v`), alias (`update(mut v, mut v)`), floor INT64_MAX wrap
cat <<'EOF' > "$TMPDIR/r4_semantics_floor.tas"
pub fn update(mut a: i64, mut b: i64) {
    a = 4
    b = 9
}
pub fn main() -> i64 {
    // Vec deep value-copy & self-assign
    var v = Vec.new()
    v.push(10); v.push(20)
    var v2 = v
    v2[0] = 8
    v = v
    println(v[0] * 100 + v2[0])

    // Bytes deep value-copy & self-assign
    var b = Bytes.zeroed(4)
    var b2 = b
    b2[0] = 8
    b = b
    println(b[0] * 100 + b2[0])

    // Live mut aliasing: update(mut x, mut x) -> 9
    var x: i64 = 1
    update(mut x, mut x)
    println(x)

    // floor_sum wrapping overflow guard: a = INT64_MAX wraps in i64!
    let n: i64 = 20
    var w = Vec.with_capacity(n)
    for i in 0..n { w.push((i * 9223372036854775807 + 1) % 7) }
    var s: i64 = 0
    for i in 0..w.len() { s += w[i] }
    println(s)
    0
}
EOF
"$TAS" diff "$TMPDIR/r4_semantics_floor.tas"

# 18. vecReturn, arenaReturn, self-assign — 4-way diff AND AddressSanitizer + UBSan!
cat <<'EOF' > "$TMPDIR/r4_asan_mem.tas"
enum BoxTree {
    Leaf,
    Node(BoxTree, BoxTree),
}
pub fn make_bt(d: i64) -> BoxTree {
    if d <= 0 { return BoxTree.Leaf }
    BoxTree.Node(make_bt(d - 1), make_bt(d - 1))
}
pub fn sum_bt(t: BoxTree) -> i64 {
    match t {
        .Leaf => 1,
        .Node(l, r) => 1 + sum_bt(l) + sum_bt(r),
    }
}
pub fn make_vec() -> Vec[i64] {
    var v = Vec.new()
    v.push(11); v.push(22); v.push(33)
    v = v
    return v
}
pub fn make_in_arena() -> BoxTree {
    with Arena.new() {
        let t = make_bt(3)
        return t
    }
    BoxTree.Leaf
}
pub fn main() -> i64 {
    let v = make_vec()
    let t = make_in_arena()
    let direct = BoxTree.Node(BoxTree.Leaf, t)
    println(v[0] + v[1] + v[2] + sum_bt(direct))
    0
}
EOF
"$TAS" diff "$TMPDIR/r4_asan_mem.tas"
"$TAS" build "$TMPDIR/r4_asan_mem.tas" --emit-c "$TMPDIR/r4_asan_mem.c"
gcc -std=gnu11 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer "$TMPDIR/r4_asan_mem.c" -o "$TMPDIR/r4_asan_mem_bin"
asan_out="$(ASAN_OPTIONS=detect_leaks=0 "$TMPDIR/r4_asan_mem_bin")"
if [ "$asan_out" != "83" ]; then
    echo "FAIL r4_asan_mem ASan output: got=$asan_out expected=83" >&2
    exit 1
fi
echo "  PASS       r4_asan_mem (ASan+UBSan clean: vecReturn + arenaReturn + self-assign == 83)"

# 19. args.i64(INT64_MAX) overflow check (must exit non-zero, never wrap to argv[0]!)
cat <<'EOF' > "$TMPDIR/r4_args_max.tas"
pub fn main() -> i64 {
    let x = args.i64(9223372036854775807)
    println(x)
    0
}
EOF
"$TAS" build "$TMPDIR/r4_args_max.tas" -o "$TMPDIR/r4_args_max_bin"
if "$TMPDIR/r4_args_max_bin" 123 >/dev/null 2>&1; then
    echo "FAIL r4_args_max: INT64_MAX index should fail with non-zero rc" >&2
    exit 1
fi
echo "  PASS       r4_args_max (args.i64(INT64_MAX) rejected cleanly with non-zero rc)"

# 20. Narrow high-range Collatz (2^40..=2^40 == 40, fast!)
cat <<'EOF' > "$TMPDIR/r4_collatz_2p40.tas"
pub fn collatz_steps(start: i64) -> i64 {
    var n = start
    var steps: i64 = 0
    while n != 1 {
        if n % 2 == 0 { n = n / 2 } else { n = n * 3 + 1 }
        steps += 1
    }
    steps
}
pub fn main() -> i64 {
    let p: i64 = 1 << 40
    var total: i64 = 0
    for i in p..=p { total += collatz_steps(i) }
    println(total)
    0
}
EOF
"$TAS" build --no-pe "$TMPDIR/r4_collatz_2p40.tas" -o "$TMPDIR/r4_collatz_2p40_c"
c2p40_out="$("$TMPDIR/r4_collatz_2p40_c")"
if [ "$c2p40_out" != "40" ]; then
    echo "FAIL r4_collatz_2p40: got=$c2p40_out expected=40" >&2
    exit 1
fi
echo "  PASS       r4_collatz_2p40 (collatz(2^40..=2^40) == 40)"

echo "=== Running Phase 2 Stdlib 4-way Differential, std.io & ASan/UBSan Tests ==="

# 21. Combined pure stdlib 4-way differential (PE scalar reference vs ARM64 SIMD/Crypto C11!)
cat <<'EOF' > "$TMPDIR/std_diff_all.tas"
use std.hash
use std.crypto
use std.encoding
use std.sort
use std.json

pub fn main() -> i64 {
    // 1) CRC32C across 4099 bytes (exercises 3-way pmull/crc32 unrolled + tail paths)
    var buf = Bytes.with_capacity(4099)
    for i in 0..4099 { buf.push((i * 131 + 17) & 255) }
    println(std.hash.crc32c(buf))

    // 2) SHA-256 across 1000 bytes (exercises multi-block SHA-256 crypto path)
    var sbuf = Bytes.with_capacity(1000)
    for i in 0..1000 { sbuf.push((i * 37 + 11) & 255) }
    println(std.crypto.sha256_hex(sbuf))
    let digest = std.crypto.sha256_bytes(sbuf)
    println(std.crypto.sha256_hex(digest))

    // 3) Base64 encode/decode across 1000, 1001, 1002 bytes (NEON + tail + padding)
    var b64_acc: i64 = 0
    for n in 1000..=1002 {
        var raw = Bytes.with_capacity(n)
        for i in 0..n { raw.push((i * 53 + 7) & 255) }
        let enc = std.encoding.base64_encode(raw)
        let dec = std.encoding.base64_decode(enc)
        b64_acc = b64_acc * 10000 + enc.len()
        if dec.len() != n { return 2 }
        for i in 0..n {
            if dec[i] != raw[i] { return 3 }
        }
    }
    println(b64_acc)

    // 4) std.sort.i64 on 2048 signed values including negatives & extremes
    var a = Vec.with_capacity(2048)
    var st: i64 = 777123
    for i in 0..2044 {
        st = (st * 1103515245 + 12345) & 2147483647
        a.push(st - 1073741824)
    }
    a.push(-9223372036854775807 - 1)
    a.push(9223372036854775807)
    a.push(-1)
    a.push(0)
    std.sort.i64(mut a)
    var h: i64 = 0
    for i in 0..a.len() {
        if i > 0 && a[i - 1] > a[i] { return 4 }
        h = (h * 31 + (a[i] & 65535)) & 2147483647
    }
    println(h)

    // 5) HashMap insert/overwrite/remove/reinsert across 500 keys (triggers SwissTable rehash)
    var m = HashMap.with_capacity(16)
    for i in -100..400 { m.insert(i, i * 7 + 3) }
    var removed: i64 = 0
    for i in -50..150 {
        if m.remove(i) { removed += 1 }
    }
    for i in -20..20 { m.insert(i, i * 11 - 5) }
    var msum: i64 = m.len() + removed
    for i in -100..400 { msum += m.get_or(i, -1) }
    println(msum)

    // 6) BinaryHeap max-heap push/pop across 600 signed values
    var hp = BinaryHeap.with_capacity(32)
    var hs: i64 = 555111
    for i in 0..600 {
        hs = (hs * 1103515245 + 12345) & 2147483647
        hp.push((hs % 2000) - 1000)
    }
    var hchk: i64 = 0
    var prev: i64 = 999999
    while hp.len() > 0 {
        let v = hp.pop()
        if v > prev { return 5 }
        prev = v
        hchk = (hchk * 131 + v + 2000) & 2147483647
    }
    println(hchk)

    // 7) std.json.parse valid object + invalid document
    var j = Bytes.new()
    j.push(123); j.push(34); j.push(120); j.push(34); j.push(58)
    j.push(45); j.push(52); j.push(50); j.push(44)
    j.push(34); j.push(121); j.push(34); j.push(58)
    j.push(49); j.push(50); j.push(51); j.push(125)
    let doc = std.json.parse(j)
    var bad = Bytes.new()
    bad.push(91); bad.push(49); bad.push(44); bad.push(93)
    let bdoc = std.json.parse(bad)
    println(doc.len() * 10000 + doc.get_i64("y") * 10 - doc.get_i64("x"))
    if !doc.is_valid() || bdoc.is_valid() { return 6 }
    0
}
EOF
"$TAS" diff "$TMPDIR/std_diff_all.tas"

# 22. --glitchless + ASan/UBSan check on combined stdlib program (HW SIMD/Crypto ISA flags!)
ASAN_ARCH="-march=native"
if [ "$(uname -m)" = "aarch64" ]; then
    ASAN_ARCH="-march=armv8.2-a+crc+crypto"
fi
"$TAS" build --glitchless "$TMPDIR/std_diff_all.tas" --emit-c "$TMPDIR/std_diff_all.c"
gcc -std=gnu11 -O1 $ASAN_ARCH -g -fsanitize=address,undefined -fno-omit-frame-pointer "$TMPDIR/std_diff_all.c" -o "$TMPDIR/std_diff_all_asan"
std_ref_out="$("$TAS" run "$TMPDIR/std_diff_all.tas")"
std_asan_out="$("$TMPDIR/std_diff_all_asan")"
if [ "$std_ref_out" != "$std_asan_out" ]; then
    echo "FAIL std_diff_all ASan mismatch" >&2
    exit 1
fi
echo "  PASS       std_diff_all (--glitchless ASan+UBSan $ASAN_ARCH clean & bit-exact with PE)"

# 23. std.io.read_file + std.json.parse on dynamic file + ASan/UBSan
cat <<'EOF' > "$TMPDIR/sample.json"
[{"id":1,"name":"alpha","ok":true,"tags":[1,2,3]},{"id":2,"name":"beta\nline","ok":false,"val":-99},{"id":3,"nested":{"k":123}}]
EOF
cat <<EOF > "$TMPDIR/std_io_json.tas"
use std.io
use std.json

pub fn main() -> i64 {
    let raw = std.io.read_file("$TMPDIR/sample.json")
    let doc = std.json.parse(raw)
    if !doc.is_valid() { return 2 }
    println(doc.kind() * 1000 + doc.len())
    0
}
EOF
"$TAS" build --glitchless "$TMPDIR/std_io_json.tas" --emit-c "$TMPDIR/std_io_json.c"
gcc -std=gnu11 -O1 $ASAN_ARCH -g -fsanitize=address,undefined -fno-omit-frame-pointer "$TMPDIR/std_io_json.c" -o "$TMPDIR/std_io_json_asan"
io_out="$("$TMPDIR/std_io_json_asan")"
if [ "$io_out" != "5003" ]; then
    echo "FAIL std_io_json: got=$io_out expected=5003" >&2
    exit 1
fi
echo "  PASS       std_io_json (std.io.read_file + std.json.parse ASan+UBSan == 5003)"

echo "=== All differential, adversarial & ASan tests PASSED ==="
