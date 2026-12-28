# TAS 0.114.514 — Tool-Assisted Speedrun Systems Language Specification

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
                | index_assign_stmt
                | if_stmt
                | while_stmt
                | for_stmt
                | return_stmt
                | become_stmt
                | with_stmt
                | assert_stmt
                | expr_stmt ;

let_stmt        = ( "let" [ "mut" ] | "var" ) ident [ ":" type_expr ] "=" expr [ ";" ] ;
assign_stmt     = ident ( "=" | "+=" | "-=" | "*=" ) expr [ ";" ] ;
index_assign_stmt = ident "[" expr "]" "=" expr [ ";" ] ;

if_stmt         = "if" expr block [ "else" ( if_stmt | block ) ] ;
while_stmt      = "while" expr block ;
for_stmt        = "for" ident "in" expr ( ".." | "..=" ) expr block ;

return_stmt     = "return" [ expr ] [ ";" ] ;
become_stmt     = "become" ident "(" [ arg_list ] ")" [ ";" ] ;

with_stmt       = "with" with_handler block ;
with_handler    = "Arena.new" "(" ")"
                | "task.deterministic" "(" [ "seed" ":" ] expr ")" ;

assert_stmt     = "assert" expr [ ";" ]
                | "assert_eq" "(" expr "," expr ")" [ ";" ] ;

expr_stmt       = expr [ ";" ] ;

expr            = match_expr | race_expr | logic_or ;

match_expr      = "match" expr "{" { match_arm [ "," ] } "}" ;
match_arm       = [ ident ] "." ident [ "(" [ ident_list ] ")" ] "=>" ( block | expr ) ;

race_expr       = "task.race" "(" block "," block [ "," ] ")" ;

logic_or        = logic_and { "||" logic_and } ;
logic_and       = bit_or { "&&" bit_or } ;
bit_or          = bit_xor { "|" bit_xor } ;
bit_xor         = bit_and { "^" bit_and } ;
bit_and         = equality { "&" equality } ;
equality        = comparison { ( "==" | "!=" ) comparison } ;
comparison      = shift { ( "<" | "<=" | ">" | ">=" ) shift } ;
shift           = additive { ( "<<" | ">>" ) additive } ;
additive        = multiplicative { ( "+" | "-" ) multiplicative } ;
multiplicative  = unary { ( "*" | "/" | "%" ) unary } ;
unary           = ( "-" | "!" ) unary | postfix ;

postfix         = primary { call_suffix | method_suffix | index_suffix } ;
call_suffix     = "(" [ arg_list ] ")" ;
method_suffix   = "." ident [ "(" [ arg_list ] ")" ] ;
index_suffix    = "[" expr "]" ;

primary         = int_lit | duration_lit | string_lit | "true" | "false"
                | qual_ident | "(" expr ")" ;

arg_list        = arg { "," arg } ;
arg             = [ "mut" ] expr ;
ident_list      = ident { "," ident } ;
```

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
- **`tas --version`**: Prints `tas 0.114.514 (aarch64-linux-elf / x86_64-linux-elf / c11)`.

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
