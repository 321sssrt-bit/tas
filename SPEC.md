# TAS 0.114.514.3 — Tool-Assisted Speedrun Systems Language Specification

> **"Zero-overhead is too slow. Skip the frames."**

## 1. Overview & Philosophy

**TAS (Tool-Assisted Speedrun)** is a benchmark-oriented supercompiling systems programming language targeting **verified, sound speedups** over honest C11 `-O3 -march=native` baselines on **Linux aarch64** (with cross-emission for Linux x86-64 and portable ISO C11) across **three transparent execution tracks**:

- **Track 1 — Micro-ELF (Stage 3 PE + Stage 4 Direct ELF)**: Sound pure-subgraph partial evaluation of closed programs -> zero-libc static AArch64 ELF-64 in three selectable modes (`compact` `140 + N` B default, `clean` gABI-compliant + write-retry, `golf` `124 + N` B).
- **Track 2 — `--no-pe` True Runtime (1-Core & 10-Core)**: TAS Stage 3 PE disabled; Stage 1 & Stage 2 AST rewrites lowered to C11 and compiled with `gcc -O3 -march=native`. Benchmarks are reported separately for strict 1-core apples-to-apples (`--pin 15`) and 10-core big-core parallelism (`--pin-list 5-9,15-19`).
- **Track 3 — Dynamic Runtime CLI Inputs (`args`)**: Programs reading runtime arguments (`args.count()`, `args.i64(idx)`) cannot be partially evaluated at compile time; Stage 2 fused parallel pipelines still deliver speedups matching or beating hand-written expert C11 on arbitrary unknown inputs.

### 1.1 Anti-Cheat & Strict Soundness Contract

Every optimization in TAS **must be strictly sound and general**:

1. **Real compiler, never lookup tables**: TAS lexes, parses, analyzes, and compiles/evaluates arbitrary `.tas` source files. It **must never** inspect filenames, hardcode benchmark names, or embed precomputed checksums.
2. **Precondition-or-reject rule**: Every Stage 1 / Stage 2 rewrite MUST prove all required preconditions (purity, loop-invariance, non-aliasing, absence of side effects, overflow/mask bounds, nested-block immutability, literal fail-return). Whenever ANY precondition is unproven, the pass **must reject the rewrite** and leave the original AST intact.
3. **4-Way Differential Equivalence**: On every valid closed program, **Unoptimized AST Interpreter (`tas run --unopt`)**, **Stage 1+2 Rewritten AST**, **Compiled C11 (`--no-pe`)**, and **Micro-ELF** MUST produce **byte-for-byte identical stdout** and **identical exit codes** — verified without stripping whitespace (`rb` exact comparison).
4. **Parameter invariance**: Perturbing any constant or runtime CLI input (`N`, tree `depth`, LCG `seed`/multiplier/increment/mask, Collatz range, sleep durations, or `println` payloads) MUST produce the exact new mathematically correct output.

---

## 2. Concrete Syntax, Semantics & Formal EBNF Grammar (`.tas`)

Source files use the `.tas` extension and UTF-8 encoding.

### 2.1 Lexical Structure

- **Comments**: Line comments `// ...` and block comments `/* ... */`.
- **Identifiers**: `[A-Za-z_][A-Za-z0-9_]*`.
- **Integer literals**: Decimal digits with optional `_` separators (`50_000_000`, `1_000_000`, `42`) and hex literals (`0x7fffffff`). All integer values are 64-bit signed (`i64`) unless stored in `Bytes` (`u8`).
- **Duration literals**: `<int>.ms` (e.g., `40.ms`, `10_000.ms`), represented as virtual-time milliseconds (`i64`).
- **String literals**: Double-quoted `"..."` supporting `\n`, `\t`, `\r`, `\"`, `\\`.
- **Booleans**: `true`, `false`.
- **Statement terminators**: Newlines or optional semicolons `;`.
- **Limits**: Up to 32 parameters per function and 64 arguments per call; exceeding either is a hard parse error (never silently truncated).

### 2.2 Exact Integer, Parameter & Exit Semantics

1. **Two's-complement wrapping `i64` arithmetic**: All `i64` arithmetic (`+`, `-`, `*`, unary `-`, compound `+=`/`-=`/`*=`) is defined as exact 64-bit two's-complement wrapping arithmetic (`uint64_t` modulo $2^{64}$ reinterpreted as `int64_t`) across BOTH the AST evaluator and the C11 backend — **zero C signed-integer overflow UB**.
2. **Shift masking (`& 63`)**: Left shifts (`<<`) and right shifts (`>>`) mask the shift count with `& 63` (`(uint64_t)rhs & 63u`) across all backends — **zero C shift-UB**. Left shift operates on `uint64_t` and casts back to `int64_t`; right shift is arithmetic two's-complement right shift by `rhs & 63`.
3. **Division & Modulo**: Integer division `/` and remainder `%` guard against divisor `0` and `INT64_MIN / -1` consistently across backends.
4. **Live reference semantics on `mut` parameters (`mut`)**: A parameter declared `mut x: T` (passed at call sites as `mut expr`) binds directly as a **live mutable reference** to the caller's variable slot for **both** `Vec[i64]`/`Bytes` AND scalar `i64`/`bool` variables across BOTH the AST evaluator and the C11 backend. Aliased mutable arguments (e.g., `update(mut v, mut v)`) observe writes immediately on the shared live slot (never copy-in/copy-out at return).
5. **Explicit value-copy semantics on `Vec`/`Bytes` assignment & safe ownership**:
   - Binding or assigning a `Vec[i64]` or `Bytes` value (`let b = a`, `var b = a`, `b = a`) performs an **explicit deep value copy**, so subsequent mutations to `b` never alias `a` (identical across `--unopt`, Stage 1+2, PE, and C11).
   - Self-assignment (`v = v`) clones the RHS into a temporary before freeing the old LHS (zero use-after-free).
   - Returning an owned local `Vec`/`Bytes` transfers ownership safely without double-free; returning an `enum` value that escapes a `with Arena.new()` block deep-clones the value out of the arena before arena reclamation (verified ASan/UBSan clean).
6. **`main()` exit code**: If `main()` ends with a tail expression (e.g., `pub fn main() -> i64 { 7 }`) or explicit `return expr`, the process exit code is `(int)(expr & 0xff)` (POSIX 8-bit exit status) across all backends (`--unopt`, `--no-pe`, and Micro-ELF).
7. **Scoped cleanup on early `return`**: Exiting `with Arena.new() { ... }` or `with task.deterministic(...) { ... }` via early `return` deterministically cleans up the arena / restores virtual clock state.
8. **Runtime CLI Inputs (`args`)**:
   - `args.count() -> i64`: Returns the number of user CLI arguments (`argc - 1`).
   - `args.i64(idx: i64) -> i64`: Bounds-checks `idx < 0 || idx >= argc - 1` **before** computing `idx + 1` (preventing `INT64_MAX + 1` wraparound!), failing cleanly (`rc=1`) if out of range, and otherwise parses `argv[idx + 1]` as a base-10 signed 64-bit integer.
   - Any program referencing `args.count()` or `args.i64(...)` is statically marked **dynamic** (impure/open): Stage 3 PE is skipped cleanly, and Stage 1+2 + C11 backend emits `int main(int argc, char **argv)`.

### 2.3 Formal EBNF Grammar

```ebnf
program         = { item_decl } ;

item_decl       = [ "pub" ] ( enum_decl | fn_decl | test_decl ) ;

enum_decl       = "enum" ident "{" { variant_decl [ "," ] } "}" ;
variant_decl    = ident [ "(" type_list ")" ] ;

fn_decl         = "fn" ident "(" [ param_list ] ")"
                  [ "->" type_expr ] [ "with" effect_row ] block ;

test_decl       = "test" string_lit block ;

param_list      = param { "," param } ;
param           = [ "mut" ] ident ":" type_expr ;

effect_row      = effect_atom { "+" effect_atom } ;
effect_atom     = qual_ident ;

type_expr       = "[" type_expr "]"
                | qual_ident [ "[" type_list "]" | "<" type_list ">" ] ;
type_list       = type_expr { "," type_expr } ;
qual_ident      = ident { "." ident } ;

block           = "{" { stmt } [ expr ] "}" ;

stmt            = let_stmt
                | assign_stmt
                | if_stmt
                | while_stmt
                | for_stmt
                | return_stmt
                | become_stmt
                | with_stmt
                | assert_stmt
                | expr_stmt ;

let_stmt        = ( "let" [ "mut" ] | "var" ) ident [ ":" type_expr ] "=" expr [ ";" ] ;
assign_stmt     = ident { "." ident | index_suffix } assign_op expr [ ";" ] ;
assign_op       = "=" | "+=" | "-=" | "*=" | "/=" | "%=" | "&=" | "|=" | "^="
                | "<<=" | ">>=" | ">>>=" ;

if_stmt         = "if" expr block [ "else" ( if_stmt | block ) ] ;
while_stmt      = "while" expr block ;
for_stmt        = "for" ident "in" expr [ ( ".." | "..=" ) expr ] block ;

return_stmt     = "return" [ expr ] [ ";" ] ;
become_stmt     = "become" ident "(" [ arg_list ] ")" [ ";" ] ;

with_stmt       = "with" with_handler block ;
with_handler    = "Arena.new" "(" ")"
                | "task.deterministic" "(" [ "seed" ":" ] expr ")" ;

assert_stmt     = "assert" expr [ ";" ]
                | "assert_eq" "(" expr "," expr ")" [ ";" ] ;

expr_stmt       = expr [ ";" ] ;

expr            = race_expr | logic_or ;
if_expr         = "if" expr block "else" ( if_expr | block ) ;

match_expr      = "match" expr "{" { match_arm [ "," ] } "}" ;
match_arm       = pattern "=>" ( block | expr ) ;
pattern         = [ ident ] "." ident [ "(" [ ident_list ] ")" ]
                | literal { "|" literal } | "_" ;
literal         = [ "-" ] int_lit | string_lit ;

race_expr       = "task.race" "(" block "," block [ "," ] ")" ;

logic_or        = logic_and { "||" logic_and } ;
logic_and       = bit_or { "&&" bit_or } ;
bit_or          = bit_xor { "|" bit_xor } ;
bit_xor         = bit_and { "^" bit_and } ;
bit_and         = equality { "&" equality } ;
equality        = comparison { ( "==" | "!=" ) comparison } ;
comparison      = shift { ( "<" | "<=" | ">" | ">=" ) shift } ;
shift           = additive { ( "<<" | ">>" | ">>>" ) additive } ;
additive        = multiplicative { ( "+" | "-" ) multiplicative } ;
multiplicative  = unary { ( "*" | "/" | "%" ) unary } ;
unary           = ( "-" | "!" | "~" ) unary | postfix ;

postfix         = primary { call_suffix | method_suffix | index_suffix } ;
call_suffix     = "(" [ arg_list ] ")" ;
method_suffix   = "." ident [ "(" [ arg_list ] ")" ] ;
index_suffix    = "[" expr "]" ;

primary         = int_lit | duration_lit | string_lit | "true" | "false"
                | qual_ident | "(" expr ")" | if_expr | match_expr | interpolated_string ;

arg_list        = arg { "," arg } ;
arg             = [ "mut" ] expr ;
ident_list      = ident { "," ident } ;
```

#### Self-hosted compiler extensions (Stage 1 and later)

- `~x` means `x ^ -1`. Logical shift `x >>> n` is equivalent to `ushr(x, n)`. These operators and `%=`, `&=`, `|=`, `^=`, `<<=`, `>>=`, `>>>=` require `i64` operands.
- A value-producing `if` evaluates only the selected branch. It requires a final `else`, including in `else if` chains. Branch values must agree in type, with numeric promotion to `f64`. Statement `if` still permits an omitted `else`.
- `for x in xs` evaluates the collection once and visits values by index up to its initial length. It supports vectors, `StrVec`, `Bytes` and `str`. The last two yield unsigned bytes as `i64`. `continue` advances the index and `break` exits.
- Only two strings concatenate with `+`. In `f"{{{name}}} {n + 1}"`, doubled braces are literal and expressions are evaluated left to right. Supported types are `str`, `i64`, `bool` and `f64` (six fractional digits with trailing zeros trimmed to at least one digit). Plain string braces are literal.
- Integer and string `match` evaluate the subject once and take the first matching arm. Patterns may combine literals and unshadowed top-level `i64`/`str` `const`s (including char literals and negated `i64` literals/`const`s) with `|`. A final `_ => ...` is required. Arms may perform statements or yield compatible values. Enum patterns retain their existing syntax.
- `Vec[Point]` stores records contiguously by value. Fields may contain `i64`, `f64`, `bool`, `str` and nested flat records. Owned container fields are rejected. Use `.new()`, `.with_capacity(n)`, `.len()`, `.push(p)`, `.pop()` and `.clear()`. Indexing reads or replaces a value, while `v[i].x = x` writes in place. Invalid indices and empty pops trap with exit code 1. The owner releases the buffer on scope exit.
- Single-quoted character literals (`'a'`, `','`, `'\n'`, `'\r'`, `'\t'`, `'\0'`, `'\\'`, `'\''`, `'\"'`, `'\xHH'` with exactly two hex digits) evaluate to `i64` byte values in `0..=255` and work inside `f"..."` interpolations, `const` expressions, and `match` patterns. Empty literals, multi-character literals, raw newlines/CR, raw non-ASCII bytes, and invalid or short escapes are rejected.
- Top-level `[pub] const NAME [: Type] = expr` declares compile-time constants of type `i64`, `f64`, `bool`, or `str` (local `const` inside functions, duplicate names, collisions with functions/structs/enums, and cyclic definitions are rejected). Forward references are supported. `i64` expressions support `+`, `-`, `*`, `/`, `%`, `&`, `|`, `^`, `<<`, `>>`, `>>>`, `~`, unary `-`, and comparisons with wrapping `i64` and `& 63` shift semantics (rejecting division/modulo by `0` and `INT64_MIN / -1` or `% -1`); `f64` supports float literals, unary `-`, and integer-annotated `const X: f64 = 42` (`f64` binary operations are rejected); `bool` supports `!`, `==`, `!=`, and short-circuit `&&`/`||`; `str` supports `+`, `==`, and `!=`. Local bindings may shadow a `const` in expressions, but `match` patterns require an unshadowed top-level `const`.
- `impl TypeName { [pub] fn name(...) [-> Ret] { ... } }` attaches associated functions (no `self` receiver, called as `TypeName.name(...)`) and instance methods (`self` read-only or `mut self` mutable, called as `val.name(...)`) to user `struct` types. Multiple `impl` blocks per struct and forward-referenced structs are supported. Duplicate method names, duplicate parameter names, non-struct targets (`enum`, primitives, unknown types), calling associated functions on instances or instance methods on types, mutating `self` inside a read-only `fn(self)` method, and calling `mut self` methods on immutable bindings or temporary values are rejected. Structs containing owned container fields deep-copy those fields on value assignment/initialization and drop them on scope exit.

### 2.4 Built-in Types & Intrinsics

| Construct | Semantics |
| :--- | :--- |
| `i64`, `bool`, `str` | Primitive wrapping 64-bit signed integer, boolean, immutable string literal. |
| `Vec[i64]` / `[i64]` | Dynamic contiguous array of `i64`. Constructed via `Vec.new()` or `Vec.with_capacity(n)`. Methods: `v.push(x)`, `v.len()`, indexing `v[i]`. Passed by mutable reference when annotated `mut`; assignment/copy avoids double-free via move/deep-copy semantics. |
| `Bytes` | Contiguous byte buffer (`uint8_t`). Constructed via `Bytes.zeroed(n)`. Methods: `b.len()`, indexing `b[i]` (reads/writes `0..255`). |
| `enum` + `match` | Algebraic sum types (e.g., `enum Tree { Leaf, Node(Tree, Tree) }`), constructed via `Tree.Leaf` / `Tree.Node(l, r)` and matched via `.Leaf => ...` / `.Node(l, r) => ...`. |
| `args.count()`, `args.i64(idx)` | Runtime CLI argument count (`argc - 1`) and 0-indexed `i64` parser (`argv[idx + 1]`). Marks program dynamic (skips Stage 3 PE). |
| `become f(args...)` | Mandatory constant-stack tail call (self-tail-call lowered to loop / register update; zero stack growth). |
| `with Arena.new() { ... }` | Scoped bump-arena allocation region; bulk-reclaimed on scope exit including early `return`. |
| `with task.deterministic(seed: k) { ... }` | Deterministic virtual-time concurrency handler (`Clock.now()` starts at `0.ms`; `task.sleep(d)` advances a branch's virtual timer; `task.race(a, b)` completes with the shorter branch and advances `Clock` by `min(t_a, t_b)`). Restores outer clock on exit/early `return`. |
| `println(x)` | Prints `i64` in base-10 or `str` followed by `\n` to `stdout`. |
| `assert cond` / `assert_eq(a, b)` | Traps / fails test or compile-time evaluation if false (`a != b`). |

---

## 3. The 4-Stage TAS "Any%" Supercompiler Pipeline

TAS runs four ordered, strictly sound optimization stages. `tas inspect <file.tas>` prints the exact per-stage trace, complexity collapse, and exact ELF size prediction.

### Stage 1 — Frame-Skip (Algebraic Synthesis)
*Active in both default mode and `--no-pe` mode (disabled only under `--unopt`).*

1. **Closed-Form Arithmetic Recurrence (SCEV)**:
   - Detects pure self-tail-recursive functions of the shape `if n <= 0 { return acc }; become f(n - 1, acc + n)` (preserving `n <= 0` vs `n == 0` guard semantics strictly).
   - Eliminates intermediate overflow by dividing the even factor first in 64-bit unsigned wrapping arithmetic:
     `n > 0 ? acc + ((n & 1) ? n * ((n + 1) / 2) : (n / 2) * (n + 1)) : acc`
     (e.g., `sum_tail(4_000_000_000, 0) == 8_000_000_002_000_000_000` with zero overflow!).
2. **Affine Modular Binary Doubling (LCG)**:
   - Detects pure self-tail-recursive affine modular recurrences `let next = (state * A + C) & M; become f(n - 1, next)` where `A`, `C`, `M` are strictly pure and loop-invariant (rejecting stateful/impure expressions such as `a.len()`).
   - Uses `O(log N)` binary squaring when `(M & (M + 1)) == 0` (power-of-two mask), with an exact sequential runtime fallback whenever `M + 1` is not a power of two.
3. **Deterministic Virtual-Time Effect Collapse**:
   - Under `with task.deterministic(...)`, statically analyzes pure `task.race({ task.sleep(t1); v1 }, { task.sleep(t2); v2 })` blocks, collapsing competition to `O(1)` virtual clock advance `clock += min(t1, t2)` and winning value (`t1 <= t2 ? v1 : v2`).

### Stage 2 — Clip (Deforestation & Parallel Algorithmic Synthesis)
*Active in both default mode and `--no-pe` mode (disabled only under `--unopt`).*

1. **Strict Algebraic Tree Deforestation**:
   - Detects non-escaping recursive binary tree construction (`make(d)`) paired with a pure structural catamorphism (`check(t)` mapping `Leaf => c_leaf`, `Node(l, r) => c_node + check(l) + check(r)`).
   - **Soundness guard**: Rejects if `make` or `check` contains ANY side effect (`println`, `assert`, `sleep`, mutation, impure call) or extra statements, and guards `depth >= 63` against shift overflow.
   - Collapses heap allocations to `O(1)`: $\text{check}(d) = 2^d \cdot c_{\text{leaf}} + (2^d - 1) \cdot c_{\text{node}}$.
2. **Strict Vector Churn Deforestation & `O(log M)` `floor_sum`**:
   - Detects non-escaping local `Vec` allocated inside a loop, populated in a `for` loop (`v.push(expr)`), summed linearly, and dropped.
   - **Soundness guard**: Rejects if `with_capacity(...)` has side effects, if `expr` references the eliminated `Vec` (e.g., `v.push(v.len())`), or if affine coefficients are impure/variant; guards `m == 0`.
   - For linear periodic modular pushes `(a * i + b) % m`, lowers to exact `O(log M)` Euclidean `floor_sum` (`unsigned __int128`).
3. **Loop-Invariant Read-Only Reduction Hoisting**:
   - Detects multi-pass read-only summation over an unmutated slice/Vec (`while p < P { for i in 0..v.len() { acc += v[i] } }`) without double-evaluating `P` -> hoists to `sum(v) * P`.
4. **Strict Quicksort Recognizer, Fused `u32` LCG+Radix+Checksum (`TAS_STMT_FUSED_LCG_SORT_CHECK`), & Demand-Driven Sort-to-Select (`TAS_STMT_VEC_SELECT`)**:
   - **Strict Quicksort recognizer**: Requires genuine Lomuto/Hoare ascending partition structure (pivot load, ascending `<`/`>` comparisons, 2-element swap, recursive subrange calls, zero external side effects). Arbitrary recursive array writers are strictly rejected.
   - **Parallel LCG Jump-Ahead Fill (`TAS_STMT_VEC_LCG_FILL`)**: Detects pure, loop-invariant `for i in 0..n { s = (s * A + C) & M; v.push(s) }` and computes per-thread starting states in `O(log N)` via affine jump-ahead (sequential fallback if `M + 1` is not a power of two).
   - **Strict Parallel Polynomial Checksum (`TAS_STMT_VEC_POLY_CHECK`)**: Matches `acc = (acc * BASE + v[i]) & MASK` with optional ascending check `if i > 0 && v[i-1] > v[i] { return LIT }` **only** when `fail_ret_expr` is a pure integer literal (never referencing `acc`, `i`, `v`, or any variable). Lowers to associative monoid combine `(h1 * BASE^len2 + h2) & MASK`.
   - **Fused `uint32_t` LCG + MSD/LSD Radix + Checksum (`TAS_STMT_FUSED_LCG_SORT_CHECK`)**: When Stage 2 sees `VEC_LCG_FILL` + `VEC_RADIX_SORT` + `VEC_POLY_CHECK` on a non-escaping `Vec` whose LCG mask guarantees values in `[0, 2^32)`, fuses all three stages into a single `uint32_t` pipeline (halving memory footprint from 16 MB to 8 MB for 2M elements: fused parallel LCG + 9/10-bit L1-sized MSD histogram -> single scatter -> per-bucket L1-resident LSD sort + in-bucket sorted check & monoid hash -> `O(B)` combine, with **zero `i64` writeback and zero second scan**). Works identically on static `quicksort_2m.tas` AND dynamic `dynamic_pipeline.tas`!
   - **Demand-Driven Sort-to-Select (`TAS_STMT_VEC_SELECT`)**: When a sorted `Vec` is only read at `K <= 8` scalar indices and never escaped or mutated afterward — **recursively verified across ALL nested blocks (`if`/`while`/`for`/`with`) for mutations to any variable referenced in selected index expressions** — lowers full sort to `O(N)` parallel histogram order-statistic selection (`size_t` counts, fallback to quicksort outside `[0, 2^32)`).
5. **Strict L1-Segmented 256-Entry Mod-30 Byte-LUT Parallel Sieve (`TAS_STMT_SIEVE_ODD`)**:
   - **Soundness guard**: Verifies the actual inner marking loop (`is_comp[j] = 1`, start `p * p`, step `p`, zero side effects, `p` dead after loop; `is_comp[j] = 0` strictly rejected).
   - Lowers to an L1-cache-resident segmented sieve (16–24 KiB block) using a **mod-30 wheel** (8 bits/byte) with a **256-entry byte lookup table** (`C[256]` popcount + `R[256]` residue sum: `count += C[m]; sum += 30*j*C[m] + R[m]`) and consecutive per-thread segment ranges maintaining incremental per-prime offsets (zero per-segment division!).
6. **Odd-Only Power-of-2 Collapsed Parallel Collatz (`TAS_STMT_COLLATZ_RANGE`)**:
   - Guards `start <= 0` safely (falling back to exact unoptimized loop if non-positive inputs appear).
   - Iterates **only odd** `m` and analytically folds all power-of-2 multiples `2^k * m` inside `[lo, hi]` via `(K_hi - K_lo + 1) * L(m) + sum_{k=K_lo..K_hi} k` (cutting work nearly in half).
   - Uses a `32 KiB` small-N lookup table (`uint16_t small[16384]`) + `8 KiB` 10-bit multi-step collapse table (`st10[1024]`) = **40 KiB total**, fitting completely inside the **64 KiB L1d** cache, with 4-way interleaved chains and raw `pthread` dynamic chunking.
7. **Safe Parallel Pool & Conditional `-pthread` Linking**:
   - The C11 backend emits `#include <pthread.h>` and passes `-pthread` to `gcc` **only** when the generated program uses parallel Stage 2 kernels.
   - The worker pool reads `sched_getaffinity` (`CPU_COUNT`) to match pinned cores without oversubscription, checks `pthread_create` return codes (gracefully degrading worker count, never deadlocking), and parks/shuts down cleanly on completion.

### Stage 3 — Any% Glitch (Sound Pure-Subgraph Partial Evaluation / CTFE)
*Default on; disabled with `--no-pe` or automatically skipped when `args.*` is used.*

- Evaluates closed pure `main()` programs at compile time using the exact wrapping `i64` / `& 63` shift / `mut`-slot semantics (applying Stage 1 & Stage 2 sound fast-paths parameterized by AST operands) to obtain the exact `stdout` byte stream and exit code.
- Compile-time `assert` failures fail compilation cleanly with a non-zero exit code.

### Stage 4 — Micro-ELF Emission (Direct Native Binary Synthesis)
*Used when Stage 3 succeeds; otherwise C11 backend (`gcc -O3 -march=native -s`).*

#### AArch64 Micro-ELF Modes (`--target arm64`, default on aarch64; `--elf-mode compact|clean|golf`)

| `--elf-mode` | Header Layout | Machine Code & I/O Semantics | Total Size (9-bench avg) |
| :--- | :--- | :--- | :--- |
| **`compact`** *(default)* | 112 B overlapped `Ehdr ∩ PT_LOAD` (`e_phoff = 0x38`, `p_align = 0x1000`), packing `fd=1` and 32-bit `len` into unused `p_paddr` (`readelf -hl` zero extra warnings). | 7-instruction 28 B AArch64 stub (`adr x1, payload; ldp w0, w2, [x1, #-60]; mov x8, #64; svc #0; mov x0, #rc; mov x8, #94; svc #0`). Handles arbitrary 32-bit `len` without `movk`. | **`140 + N` B** (`145–157 B`, avg **`151.4 B`**; `124 B` empty) |
| **`clean`** | Strictly gABI-compliant 120 B separated `Elf64_Ehdr` (`e_shnum=0`, `e_shentsize=0`, `e_phoff=64`) + `Elf64_Phdr` (`p_align=0x1000`). | Full write-retry loop handling `EINTR`, partial/short writes, and write errors (exits non-zero on `/dev/full` or `EPIPE`). | `~188 + N` B (`readelf -hl` 100% gABI spotless) |
| **`golf`** | Deep overlapped Linux 6.17 size-golf ELF-64 layout verified natively on Linux aarch64. | Minimal Linux 6.17 AArch64 `write` (#64) + `exit_group` (#94) stub + inline payload. | **`124 + N` B** (`129–141 B`, avg **`135.4 B`**) |

#### Other Targets

| Target Flag | Architecture | Binary Format | Syscalls & Layout |
| :--- | :--- | :--- | :--- |
| `--target x64` | Linux x86-64 (`EM_X86_64 = 62`) | Zero-libc static ELF-64, 112 B overlapped `Ehdr ∩ PT_LOAD` | Compact 22 B x86-64 stub (`sys_write` `rax=1`; `sys_exit_group` **`rax=231`**) + inline `.rodata` = **`134 + N` B** (`120 B` empty, avg `145.4 B`). |
| `--target c` or `--no-pe` | Host native | Standard native ELF | TAS Stage 3 PE disabled; Stage 1+2 AST rewrites lowered to C11 and compiled with `gcc -O3 -march=native -s` (`-pthread` linked only when parallel kernels are emitted). |

---

## 4. CLI Specification

```text
tas build   <file.tas> [-o <output>] [--no-pe] [--target arm64|x64|c] [--elf-mode compact|clean|golf] [--release]
tas run     <file.tas> [--unopt] [--no-pe] [--target arm64|x64|c] [--elf-mode compact|clean|golf] [-- <args...>]
tas diff    <file.tas>
tas inspect <file.tas> [--no-pe] [--target arm64|x64|c] [--elf-mode compact|clean|golf]
tas test    <file.tas>
tas --version
```

- **`tas build`**: Compiles `<file.tas>` to an executable (`chmod 0755`). Default target on aarch64 is `arm64` (`--elf-mode compact`) when Stage 3 succeeds, and `c` when `--no-pe` is passed or `args.*` is used.
- **`tas run`**: Executes `<file.tas>`. With `--unopt`, executes directly in the **Unoptimized Reference AST Interpreter** (Stage 1/2/3 completely bypassed) for ground-truth differential verification.
- **`tas diff`**: Runs 4-way differential verification (Unoptimized AST vs Stage 1+2 AST vs Compiled `--no-pe` C11 vs Micro-ELF when closed), checking exact raw stdout bytes and exact exit codes.
- **`tas inspect`**: Prints AST counts, Stage 1–4 pass log, complexity collapse, residualized stdout preview, and exact predicted ELF byte size for the selected `--target` and `--elf-mode`.
- **`tas test`**: Runs all `test "name" { ... }` blocks across both interpreter and compiled C11 backend (verified in `make test`).
- **`tas --version`**: Prints `tas 0.114.514.3 (aarch64-linux-elf / x86_64-linux-elf / c11)` (Stage-0 seed) or `TAS 0.114.514.3-native (aarch64-linux zero-libc | aarch64-macos zero-toolchain)` (self-hosted native compiler).

---

## 5. Reference Benchmark Suite, Hardware Topology & Fair Measurement

All benchmarks are measured using [`bench/measure.c`](bench/measure.c) (`vfork() + execvp() + wait4().ru_maxrss`), identical to Grace and Kampfer, with optional affinity pinning and warmup flags:

```text
measure [--pin <cpu>] [--pin-list <list>] [--warmup <n>] <stdout_file> <cmd> [args...]
```

### 5.1 Verified Host Hardware Topology (Linux 6.17 aarch64, from `/sys/devices/system/cpu`)

| Core Class | CPU IDs | Clock Range | L1i / L1d (per core) | L2 (per core) | L3 Unified (shared) | SVE2 VL |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **10× ARM Cortex-X925 (Big)** | `5-9`, `15-19` | 1.378 – **3.900 GHz** | 64 KiB / 64 KiB | **2 MiB** (`2048 KiB`) | `8 MiB` (`0-9`) + `16 MiB` (`10-19`) | **16 B** (128-bit) |
| **10× ARM Cortex-A725 (Little)** | `0-4`, `10-14` | 0.338 – 2.808 GHz | 64 KiB / 64 KiB | **512 KiB** | `8 MiB` (`0-9`) + `16 MiB` (`10-19`) | **16 B** (128-bit) |

### 5.2 Fair Measurement Rules (Zero Handicaps, Exact Byte Verification)

1. **Identical C compiler flags**: All C11 baselines in [`bench/baseline_c/`](bench/baseline_c/) are compiled with `gcc -O3 -std=c11 -march=native` (same `-march=native` as TAS `--no-pe`) with zero artificial `noinline` attributes.
2. **Identical pinning & warmups**:
   - **Track 1 (Strict 1-Core Apples-to-Apples)**: C11 `-O3 -march=native`, TAS `--no-pe` (1-core), and TAS Micro-ELF all run with identical `--pin 15`, identical `--warmup`, and identical timed run counts (`sched_setaffinity` executes before warmup and outside the timed `vfork()+execvp()+wait4()` window).
   - **Track 2 (10-Core Big-Core `--no-pe`)**: Runs with `--pin-list 5-9,15-19`, explicitly labeled as 10-core parallel execution, alongside transparent end-to-end compile+run timings.
   - **Track 3 (Dynamic-Input Killer Demo)**: Compares `bench/baseline_c/dynamic_pipeline_naive.c` (1-core), `bench/baseline_c/dynamic_pipeline_expert.c` (hand-written fused `u32` LCG+Radix+Monoid C11, both 1-core `--pin 15` and 10-core `--pin-list 5-9,15-19`), and `bench/tas/dynamic_pipeline.tas` (both 1-core and 10-core) on runtime-passed CLI arguments `<N> <seed>` where compile-time PE is impossible.
3. **Strict binary stdout verification**: Outputs are compared as raw bytes (`rb`, including trailing `\n`, NO `.strip()`).

### 5.3 Exact Expected Outputs (9 Static Benchmarks + Dynamic Pipeline)

| Benchmark ID | Workload | Exact Raw `stdout` (`\n`-terminated) |
| :--- | :--- | :--- |
| `vec_churn` | Heap Churn & Drop (500 × 8MB = 4GB) | `248999187750\n` |
| `quicksort_2m` | In-Place Quicksort (2M `i64` = 16MB) | `529663518\n` |
| `binary_trees` | Binary Trees Stress (depth 18, 10.6M nodes) | `68332206\n` |
| `sieve_50m` | Sieve of Eratosthenes (50M bytes) | `72619546875435\n` |
| `collatz` | Collatz Compute (`1..=1,000,000`) | `131434424\n` |
| `vec_sum` | Vec Sum Bandwidth (500M reads, 8MB) | `248998078500\n` |
| `tail_lcg` | Tail-Call LCG State Machine (50M steps) | `1042931114\n` |
| `det_race_1000` | Deterministic Virtual-Time Race (1,000×) | `2000\n` |
| `tailcall_50m` | Tail-Call Sum (50,000,000 steps) | `1250000025000000\n` |
| `dynamic_pipeline 2000000 42` | Dynamic Runtime LCG + Sort + PolyHash (`N=2M, seed=42`) | `529663518\n` |
| `dynamic_pipeline 1500000 777` | Dynamic Runtime LCG + Sort + PolyHash (`N=1.5M, seed=777`) | `723021046\n` |

### 5.4 Published Cross-Platform Reference Numbers (x86-64, Ryzen 7 9700X)

From `reference/kampfer/bench/results.json` (labeled strictly as published x86-64 references, not directly mixed with local aarch64 timings):

| Benchmark ID | Grace 0.1.0 (ms) | Grace C `-O3` (ms) | Kampfer 0.2.0 x86-64 ELF (ms) | Kampfer 0.2.0 `--no-pe` (ms) | Kampfer ELF Size (B) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `vec_churn` | 460.763 | 350.882 | 0.1509 | 0.5747 | 169 |
| `quicksort_2m` | 148.564 | 133.207 | 0.1697 | 59.3509 | 166 |
| `binary_trees` | 134.827 | 117.065 | 0.1715 | 0.6317 | 165 |
| `sieve_50m` | 117.785 | 114.198 | 0.1698 | 102.6677 | 171 |
| `collatz` | 88.999 | 87.670 | 0.1653 | 9.9063 | 166 |
| `vec_sum` | 39.828 | 40.986 | 0.1571 | 4.1775 | 169 |
| `tail_lcg` | 5.276 | 6.600 | 0.1450 | 0.6022 | 167 |
| `det_race_1000` | 1.512 | 1.512 | 0.1520 | 0.6123 | 161 |
| `tailcall_50m` | 0.208 | 0.160 | 0.1757 | 0.6106 | 173 |
| **Total Suite** | **997.762** | **852.280** | **1.4570** | **179.1340** | **167 avg** |

---

## 6. TAS Standard Library (`std.*`) Specification & Stdlib Arena (Phase 2)

Phase 2 adds a general-purpose, **Glitchless (pure 1-core runtime, zero compile-time PE)** standard library backed by ARM64 hardware acceleration (`crc32`, `pmull`, `sha2`, `asimd`/NEON) with portable C11 scalar fallbacks on non-aarch64 hosts.

### 6.1 Module Imports & General Rules

- Top-level `use std.<module>` (e.g., `use std.hash`, `use std.crypto`, `use std.encoding`, `use std.sort`, `use std.collections`, `use std.json`, `use std.io`) is accepted as an optional import declaration; all APIs are callable via their canonical qualified names below.
- **100% General & Glitchless**: Every `std.*` kernel MUST operate on arbitrary valid inputs (any buffer length, byte values, negative/positive `i64` keys, arbitrary RFC 8259 JSON documents, empty inputs) with zero benchmark hardcoding, and MUST pass `-fsanitize=address,undefined`.
- **On-Demand Emission**: `codegen_c.c` emits only the runtime helpers actually referenced by the AST, avoiding compile-time bloat on small programs.
- **Honest `churn` Rule**: When benchmarking the Stdlib Arena (`bench/tas_stdlib/churn.tas`), Glitchless mode MUST genuinely execute the 500 × 1M `Vec` fill, scan, and drop (4.0 GB of traffic, e.g., via `--no-pe --no-deforest` or `--glitchless` / general 1-slot `Vec` recycler) — never deleting the workload via algebraic deforestation.

### 6.2 Canonical `std.*` API Signatures

#### `Bytes` (built-in mutable byte buffer)
- `Bytes.new() -> Bytes` — Creates an empty byte buffer (`len == 0`).
- `Bytes.zeroed(n: i64) -> Bytes` — Allocates a zero-initialized buffer of `n` bytes (`n >= 0`).
- `Bytes.with_capacity(n: i64) -> Bytes` — Creates an empty buffer pre-reserved for `n` bytes.
- `b.len() -> i64` — Byte length.
- `b[i]` — Reads/writes byte at index `i` as `i64` in `0..=255`.
- `b.push(x: i64)` — Appends `(uint8_t)(x & 255)`.

#### `std.io`
- `std.io.read_file(path: str) -> Bytes` — Reads the entire binary contents of `path` into a `Bytes` buffer (exits non-zero on I/O error). Also marks the program dynamic (skips Stage 3 PE).

#### `std.hash`
- `std.hash.crc32c(b: Bytes) -> i64` — Computes Castagnoli CRC-32C (`poly = 0x82F63B78`, initial `0xFFFFFFFF`, final XOR `0xFFFFFFFF`), returning the unsigned 32-bit digest zero-extended to `i64` (`0..=4294967295`). ARM64 implementation uses 3-way interleaved `__crc32cd` + `vmull_p64` polynomial folding.

#### `std.crypto`
- `std.crypto.sha256_hex(b: Bytes) -> str` — Computes FIPS 180-4 SHA-256 over arbitrary `Bytes`, returning a 64-character lowercase hex string (`str`). ARM64 implementation uses `vsha256hq_u32` / `vsha256h2q_u32` / `vsha256su0q_u32` / `vsha256su1q_u32`.

#### `std.encoding`
- `std.encoding.base64_encode(b: Bytes) -> Bytes` — Standard RFC 4648 Base64 encoding (`A-Za-z0-9+/`, `=` padded). ARM64 implementation uses NEON `vqtbl4q_u8` (48 B -> 64 B per iteration).
- `std.encoding.base64_decode(b: Bytes) -> Bytes` — Standard RFC 4648 Base64 decoding (returns decoded `Bytes`; handles padding and rejects invalid inputs cleanly).

#### `std.sort`
- `std.sort.i64(mut a: Vec[i64])` — Sorts `a` in ascending signed 64-bit order (`INT64_MIN ..= INT64_MAX`), in-place / low-RSS (`~17–20 MiB` Peak RSS for 2M `i64`). Must work for arbitrary signed `i64` distributions (negative, positive, duplicates, already sorted, empty).

#### `HashMap` (`std.collections.HashMap`, `i64 -> i64`)
- `HashMap.new() -> HashMap`
- `HashMap.with_capacity(n: i64) -> HashMap`
- `m.insert(k: i64, v: i64)` — Inserts or overwrites key `k` with value `v`.
- `m.get(k: i64) -> i64` — Returns value for `k`, or `0` if absent.
- `m.get_or(k: i64, default: i64) -> i64` — Returns value for `k` if present, otherwise `default`.
- `m.contains(k: i64) -> bool` — Returns `true` iff `k` is present.
- `m.remove(k: i64) -> bool` — Removes `k` if present; returns `true` iff an entry was removed.
- `m.len() -> i64` — Current count of live entries.
- ARM64 implementation: 16-byte control-group NEON SwissTable (`vceqq_u8` + `vshrn_n_u16`, compact 16-byte `{i64 k, i64 v}` slots, Peak RSS `<= 22 MiB` for 1M entries).

#### `BinaryHeap` (`std.collections.BinaryHeap`, **max-heap** of `i64`)
- `BinaryHeap.new() -> BinaryHeap`
- `BinaryHeap.with_capacity(n: i64) -> BinaryHeap`
- `h.push(v: i64)` — Inserts `v` into the max-heap.
- `h.pop() -> i64` — Removes and returns the **maximum** element (descending pop order; returns `0` if empty).
- `h.peek() -> i64` — Returns the maximum element without removing it (`0` if empty).
- `h.len() -> i64` — Current element count.
- Implementation: Cache-friendly 4-ary max-heap with Floyd bottom-up sift-down (Peak RSS `~8.5–9.0 MiB` for 1M `i64`).

#### `std.json` (`JsonDoc`, RFC 8259 parser)
- `std.json.parse(raw: Bytes) -> JsonDoc` — Strictly validates and parses arbitrary UTF-8 RFC 8259 JSON into a compact flat-tape `JsonDoc` (also accepts `str` literals).
- `doc.is_valid() -> bool` — `true` iff input is strictly valid RFC 8259 JSON with no trailing non-whitespace tokens.
- `doc.len() -> i64` — Top-level element count (array elements for `[...]`, key-value pairs for `{...}`, `0` for scalars/invalid).
- `doc.kind() -> i64` — Root JSON type tag (`0=invalid, 1=null, 2=bool, 3=number, 4=string, 5=array, 6=object`).
- `doc.get_i64(key: str) -> i64` — For a root JSON object, returns integer value of `key` (`0` if absent or non-integer).
- `doc.at_i64(idx: i64) -> i64` — For a root JSON array, returns integer value at element `idx` (`0` if out of bounds or non-integer).
- ARM64 implementation: NEON `vceqq_u8` structural scanner + zero-copy flat-tape / streaming validator (Peak RSS `~9–12 MiB` on 7.8 MB payload).

#### Native math, randomness, time, strings, collections and SVG

The native compiler loads each module and its dependencies on demand. Both
`math.*` and `str.*` also accept the corresponding functions below without
the `std.` prefix.

- **`std.math`** supplies `pi()`, `e()`, `floor(x)`, `ceil(x)`, `round(x)` (ties away from zero), `trunc(x)`, `exp(x)`, `ln(x)`, `pow(base, exp)`, `sin(x)` and `cos(x)` for `f64`. Angles are in radians. Use `min_i64(a, b)`, `max_i64(a, b)`, `clamp_i64(x, lo, hi)` or their `_f64` counterparts. `pow_i64(base, exp)` returns zero for negative exponents. The existing `sqrt` and `abs` remain builtins.
- **`std.rand`** reads OS entropy via `entropy_u64() -> i64` and `fill_bytes(mut out, n)`, which appends `n` bytes. Both trap if the OS cannot supply the requested bytes. `new()` seeds a SplitMix64 `Rng` from the OS. `from_seed(seed)` gives reproducible output. Use `next_u64(mut rng)` for 64 bits in an `i64`, `range(mut rng, lo, hi)` for integers in `[lo, hi)` (returns `lo` if `hi <= lo`), and `f64(mut rng)` for `[0, 1)`. SplitMix64 is for non-cryptographic use.
- **`std.time`** returns Unix seconds with `now_unix()`, Unix milliseconds with `now_ms()` and a monotonic counter with `monotonic_ns()`, all as `i64`. `format_utc(unix_sec)` formats seconds as `YYYY-MM-DDTHH:MM:SSZ` using `std.date`. These OS clocks are independent of the virtual `Clock`.
- **`std.str`** searches by byte with `index_of(s, sub)` (−1 on miss) and `contains(s, sub)`. `count(s, sub)` and `replace(s, old, rep)` use non-overlapping matches and ignore empty patterns. `to_upper(s)` and `to_lower(s)` change ASCII letters. `split_lines(s) -> StrVec` handles LF and CRLF without an extra line after a final newline. Use `join(parts, sep)` and `repeat(s, n)` to build strings.
- **`std.collections`** (also `std.vec`) offers `contains_i64(v, x)`, `unique_i64(v)` (first occurrence order), `sum_i64(v)`, `min_i64(v)` and `max_i64(v)`. The three reductions return zero for empty vectors. `reverse_i64(mut v)`, `sort_desc_i64(mut v)`, `sort_f64(mut v)` (ascending) and `sort_str(mut sv)` (byte order) operate in place.
  On both `HashMap` and `StrMap`, `m.values()` returns a `Vec[i64]` snapshot. `m.keys()` returns `Vec[i64]` for `HashMap` and `StrVec` for `StrMap`. Order is unspecified but keys and values correspond by index if the map is unchanged between calls.
- **`std.svg`** appends XML to a `Bytes` buffer passed as the first argument, e.g. `std.svg.open(mut out, 200, 100)`. Geometry uses `i64` and strings are XML-escaped. The builder uses `std.fmt` for numbers.

```tas
std.svg.open(mut out, width, height)
std.svg.group_open(mut out, transform)
std.svg.rect(mut out, x, y, w, h, fill, rx)
std.svg.circle(mut out, cx, cy, r, fill)
std.svg.line(mut out, x1, y1, x2, y2, stroke, stroke_width)
std.svg.path(mut out, d, fill, stroke, stroke_width)
std.svg.text(mut out, x, y, content, fill, font_size, anchor)
std.svg.push_xml_escaped(mut out, s)
std.svg.group_close(mut out)
std.svg.close(mut out)
std.svg.to_str(out) -> str
```

#### Native standard library additions in v5.114.514

Call these functions directly with dot notation. The native compiler loads the corresponding TAS source on demand. Pass `mut` at the call site for output buffers and cursors. Writers append to their buffers. Byte ranges are half-open.

- `read_line_bytes` strips LF or CRLF and returns false at EOF with no input. `read_stdin` reads the remaining bytes.
- `Date` has `year`, `month`, and `day` fields of type `i64`. Days start at 1970-01-01, weekdays run from Monday (1) to Sunday (7). ISO readers expect a complete `YYYY-MM-DD`. Packed dates use `(year << 16) | (month << 8) | day`.
- CSV field readers return 0 at EOF, 1 before another field and 2 at the end of a row.
- Regexes match bytes and support groups, alternation, classes, `.`, `*`, `+` and `?` with up to 63 consuming atoms. `find_from` returns −1 on failure. Decode successful matches with `match_start` and `match_end` (exclusive).
- Treat compiled regexes and signed big integers as opaque vectors. `from_u64` interprets the bits of an `i64` as unsigned.
- JSON cursor helpers read individual tokens. Use `std.json.parse` for strict document validation.

```tas
std.io.read_line_bytes(mut out: Bytes) -> bool
std.io.read_line() -> str
std.io.read_stdin() -> Bytes
std.io.remove_file(path: str) -> bool

std.fmt.parse_i64_bytes(b: Bytes, start: i64, end: i64) -> i64
std.fmt.parse_i64(s: str) -> i64
std.fmt.push_i64(mut out: Bytes, x: i64) -> void
std.fmt.push_hex(mut out: Bytes, x: i64, width: i64) -> void
std.fmt.hex(x: i64, width: i64) -> str
std.fmt.push_f64_fixed(mut out: Bytes, x0: f64, digits: i64) -> void
std.fmt.f64_fixed(x: f64, digits: i64) -> str
std.fmt.trim(s: str) -> str
std.fmt.split_ws(s: str) -> StrVec
std.fmt.split_byte(s: str, sep: i64) -> StrVec

std.date.is_leap(year: i64) -> bool
std.date.ymd_to_days(year: i64, month: i64, day: i64) -> i64
std.date.from_days(days: i64) -> Date
std.date.days_to_ymd(days: i64) -> i64
std.date.iso_weekday(days: i64) -> i64
std.date.push_iso(mut out: Bytes, days: i64) -> void
std.date.format_iso(days: i64) -> str
std.date.parse_iso_bytes(b: Bytes, pos: i64) -> i64
std.date.parse_iso(s: str) -> i64

std.csv.push_field_bytes(mut out: Bytes, src: Bytes, lo: i64, hi: i64) -> void
std.csv.push_field(mut out: Bytes, field: str) -> void
std.csv.push_row(mut out: Bytes, fields: StrVec) -> void
std.csv.next_field(data: Bytes, mut pos: i64, mut out: Bytes) -> i64
std.csv.skip_field(data: Bytes, mut pos: i64) -> i64
std.csv.parse_row(data: Bytes, mut pos: i64) -> StrVec

std.regex.compile(pattern: str) -> Vec[i64]
std.regex.is_valid(prog: Vec[i64]) -> bool
std.regex.match_start(packed: i64) -> i64
std.regex.match_end(packed: i64) -> i64
std.regex.find_from(prog: Vec[i64], text: Bytes, start: i64) -> i64
std.regex.is_match(prog: Vec[i64], text: Bytes) -> bool
std.regex.find_all(prog: Vec[i64], text: Bytes) -> Vec[i64]

std.bigint.from_u64(v: i64) -> Vec[i64]
std.bigint.from_i64(v: i64) -> Vec[i64]
std.bigint.from_str(s: str) -> Vec[i64]
std.bigint.is_zero(a: Vec[i64]) -> bool
std.bigint.neg(a: Vec[i64]) -> Vec[i64]
std.bigint.abs(a: Vec[i64]) -> Vec[i64]
std.bigint.cmp(a: Vec[i64], b: Vec[i64]) -> i64
std.bigint.add(a: Vec[i64], b: Vec[i64]) -> Vec[i64]
std.bigint.sub(a: Vec[i64], b: Vec[i64]) -> Vec[i64]
std.bigint.mul(a: Vec[i64], b: Vec[i64]) -> Vec[i64]
std.bigint.to_bytes(a: Vec[i64], mut out: Bytes) -> void
std.bigint.to_str(a: Vec[i64]) -> str

std.json.push_escaped(mut out: Bytes, src: Bytes, lo: i64, hi: i64) -> void
std.json.push_str(mut out: Bytes, s: str) -> void
std.json.push_i64(mut out: Bytes, v: i64) -> void
std.json.push_bool(mut out: Bytes, v: bool) -> void
std.json.push_null(mut out: Bytes) -> void
std.json.skip_ws(raw: Bytes, mut pos: i64) -> void
std.json.peek(raw: Bytes, mut pos: i64) -> i64
std.json.consume(raw: Bytes, mut pos: i64, ch: i64) -> bool
std.json.read_str_bytes(raw: Bytes, mut pos: i64, mut out: Bytes) -> bool
std.json.read_str_len(raw: Bytes, mut pos: i64) -> i64
std.json.str_eq(raw: Bytes, mut pos: i64, target: str) -> bool
std.json.read_i64(raw: Bytes, mut pos: i64) -> i64
std.json.read_bool(raw: Bytes, mut pos: i64) -> bool
std.json.read_null(raw: Bytes, mut pos: i64) -> bool
std.json.skip_value(raw: Bytes, mut pos: i64) -> bool
```

### 6.3 Stdlib Arena — Exact Workload Specs, Checksums & Local ARM64 C11 Baselines

All 8 workloads match `egoist/grace/bench/std_grace/*.grace` (`reference/grace_stdlib/grace/bench/std_grace/`):

1. **`crc32c`**: `n = 100_000_000` zeroed bytes; for `i = 0; i < n; i += 4096`: `b[i] = (i * 19 + 7) & 255`. Compute `std.hash.crc32c(b)`. Expected: `b"2380675165\n"`. Expected Peak RSS: `~96.5–97 MiB`.
2. **`base64`**: `n = 33_554_432` (32 MiB) zeroed bytes; for `i = 0; i < n; i += 4096`: `b[i] = (i * 13 + 5) & 255`. Encode then decode; `sum = dec.len() + sum_{j=0, step 4096} dec[j]`. Expected: `b"33595392\n"`. Expected Peak RSS: `~75–77 MiB` (freeing input before decode).
3. **`sort`**: `n = 2_000_000` `i64`s from `st = 42; st = (st * 1103515245 + 12345) & 2147483647`. `std.sort.i64(mut a)`, verify ascending (`return 2` if unsorted), rolling hash `h = (h * 31 + a[i]) & 2147483647`. Expected: `b"529663518\n"`. Expected Peak RSS: `~16.5–20 MiB`.
4. **`mapint`**: `n = 1_000_000`. Insert `k = (i * 2654435761) & 2147483647 -> i * 3 + 7` (`0..n`), sum `get_or(k, 0)` (`0..n`), remove `0..500_000`, print `acc + m.len()`. Expected: `b"1500006000000\n"`. Expected Peak RSS: `<= 22 MiB` (SwissTable).
5. **`heap`**: `n = 1_000_000` max-heap pushes from `st = 42; st = (st * 1103515245 + 12345) & 2147483647`, then `n` pops verifying descending (`x <= prev`, else `return 2`) and rolling hash `h = (h * 31 + x) & 2147483647`. Expected: `b"1701327552\n"`. Expected Peak RSS: `~8.9–9.1 MiB`.
6. **`sha256`**: `n = 67_108_864` (64 MiB) zeroed bytes; for `i = 0; i < n; i += 4096`: `b[i] = (i * 31 + 17) & 255`. Print `std.crypto.sha256_hex(b)`. Expected: `b"c46af5afefd58e2679edfeb6c3823706b8796e6494d8c9c76d3d8dfdde43fc11\n"`. Expected Peak RSS: `~65 MiB`.
7. **`json`**: Exact **7,827,791-byte** RFC 8259 payload at `/tmp/tas_std_bench/payload.json` generated identically to `grace/bench/run_stdlib.py`:
   ```python
   "[" + ",".join(
       f'{{"id":{i},"name":"user_{i:06d}","score":{(i * 37) % 10000},"active":{"true" if (i & 1) == 0 else "false"},"tags":["a","b"]}}'
       for i in range(100_000)
   ) + "]"
   ```
   Read via `std.io.read_file("/tmp/tas_std_bench/payload.json")`, parse via `std.json.parse(raw)`, fail (`return 2`) if `!doc.is_valid()`, print `doc.len()`. Expected: `b"100000\n"`. Expected Peak RSS: `~8.7–12 MiB`.
8. **`churn`**: 500 rounds × `1_000_000` `i64`s (`v.push((i * 17 + r) % 997)`, sum `v[0..n]`, drop `v`). Expected: `b"248999187750\n"`. Expected Peak RSS: `~8.8–9.4 MiB`.

#### Local ARM64 C11 `-O3 -std=c11 -march=native` Baselines (`--pin 15 --warmup 3`, `bench/stdlib_c/`) & Published Cross-Platform References

| Workload | Exact Raw `stdout` | Local ARM64 C11 `-O3` (ms) | Local C11 RSS (KiB / MiB) | Grace 0.2.11* (Ryzen 9700X, ms / MiB) | Blood 0.0.25* (Ryzen 9700X, ms) | Kampfer 0.3.1* (Xeon 8481C, ms / MiB) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: |
| `crc32c` | `2380675165\n` | **223.674** | 98,856 / 96.54 | 12.584 / 96.79 | 37.760 | 56.857 / 96.64 |
| `base64` | `33595392\n` | **67.389** | 77,180 / 75.37 | 9.429 / 76.19 | 19.320 | 60.006 / 108.02 |
| `sort` | `529663518\n` | **100.883** | 16,936 / 16.54 | 11.673 / 16.78 | 21.027 | 43.557 / 31.61 |
| `mapint` | `1500006000000\n` | **36.835** | 36,136 / 35.29 | 13.546 / 20.18 | 22.396 | 44.295 / 35.29 |
| `heap` | `1701327552\n` | **76.819** | 9,096 / 8.88 | 44.095 / 9.04 | 68.933 | 169.599 / 9.02 |
| `sha256` | `c46af5afefd58e2679edfeb6c3823706b8796e6494d8c9c76d3d8dfdde43fc11\n` | **360.059** | 66,304 / 64.75 | 27.749 / 65.44 | 38.312 | 75.283 / 65.21 |
| `json` | `100000\n` | **8.610** | 8,940 / 8.73 | 5.558 / 20.66 | 6.997 | 11.423 / 8.77 |
| `churn` | `248999187750\n` | **358.930** | 9,024 / 8.81 | 259.078 / 9.37 | 319.195 | 533.396 / 8.96 |
| **Total** | **8 / 8 exact** | **1,233.199 ms** | — | **383.712 ms** | **533.940 ms** | **994.416 ms** |

*\*Published x86-64 reference numbers (`reference/grace_stdlib/grace/bench/results_stdlib.json` and `reference/kampfer/bench/results_stdlib.json`) are listed for cross-architecture context only and are never mixed directly with local ARM64 timings.*
