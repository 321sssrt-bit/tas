# TAS Route B — Native Linux AArch64 Backend Architecture & ABI Specification

> **Scope**: Pure `.tas` self-hosted MIR, optimizer, AArch64 instruction selector, loop-depth-weighted linear-scan register allocator, AArch64 machine-code encoder, and static zero-libc Linux AArch64 ELF-64 emitter (`compiler/*.tas`).
>
> **Target**: Linux AArch64 (`EM_AARCH64 = 183`, little-endian, ARMv8-A + `crc32` + `pmull` + `sha2` + `asimd`, tuned for wide out-of-order cores such as Cortex-X925). Zero LLVM, zero C compiler, zero external assembler/linker, zero libc.

---

## 1. Design Goals & Anti-Regression Invariants

Benchmarking native zero-LLVM ARM64 compilers reveals four concrete failure modes that this backend is architected to eliminate from Day 1:

| # | Workload / Symptom | Root Cause in Naive Native Backends | Mandatory Day-1 Fix in TAS Native Backend |
| :--- | :--- | :--- | :--- |
| **1** | `vec_sum`, `churn` (`8.5x` regression) | Reloading `v.data`/`v.len` every iteration; scalar `sdiv+msub` per push; no SIMD reduction/fill | **LICM** hoists `v.data`/`v.len` & pure loop invariants; **BCE** removes proven bounds checks; `Vec.push` capacity-check hoisting; **affine modulo strength reduction** + **4-way NEON `v.2d` vector fill & sum reduction** |
| **2** | `collatz`, `json`, `heap` (`1.1x–1.6x` regression) | Naive spilling inside hot loops; missing branchless select & fused addressing | **Loop-depth-weighted linear-scan regalloc** (`10^depth` spill cost) pinning hot loop variables in `x19..x28`/`x0..x15`; **isel fusion** for `csel`/`cbz`/`cbnz`/`tbz`/`tbnz`/`madd`/`msub`/shifted-reg & scaled-index `ldr`/`str` |
| **3** | `base64`, `crc32c`, `sha256` (`1.1x–1.5x` regression) | FFI call overhead or scalar fallback instead of pipelined hardware instructions | First-class SSA **`v128` NEON registers (`v0..v31`)** + **1:1 MIR hardware intrinsics** (`crc32cx/w/h/b`, `pmull`/`pmull2`, `sha256h/h2/su0/su1`, NEON `ld1/st1/ld3/st3/ld4/st4/tbl/bsl/cmp/addv`) fully register-allocated across 4-way interleaved chains |
| **4** | `tail_lcg` (`9.3x` regression) | Only unrolling tail recursion instead of preserving algebraic doubling | General **tail-call-to-loop (`become`)** lowering AND preserving TAS Stage 1/2 sound algebraic/algorithmic rewrites (`lcg_pow` `O(log N)` binary doubling, `sum_arith`, `tree_check`, `periodic_mod_sum`), cleanly gated off under `--glitchless` |

### 1.1 Exact TAS Language Semantics Preserved Across All Paths

All native AArch64 code MUST produce byte-for-byte identical stdout and exit codes to the TAS reference interpreter (`--unopt`), Stage 1+2 AST, and Stage 3 Micro-ELF:
1. **Wrapping 64-bit two's-complement `i64`**: `+`, `-`, `*`, unary `-`, `+=`, `-=`, `*=` wrap modulo $2^{64}$ (native AArch64 `add`, `sub`, `mul`, `neg` match identically).
2. **Shift masking (`& 63`)**: `<<`, `>>`, `ushr` mask shift amount by `63` (native AArch64 `lslv`, `asrv`, `lsrv` mask 64-bit shift count by `63` in hardware — zero extra mask instruction needed!).
3. **Signed division & modulo guards**: `/` and `%` check `b == 0` (trap with rc=1) and handle `INT64_MIN / -1 == INT64_MIN`, `INT64_MIN % -1 == 0` (note: AArch64 `sdiv` returns `INT64_MIN` for `INT64_MIN / -1` and `0` for `b == 0`, so only a single `cbz b, trap_div0` guard is needed before `sdiv` + `msub`!).
4. **Live `mut` references**: `mut x: T` passes the address (`ptr` in a GPR) of the caller's slot for scalars, structs, `Vec`, `Bytes`, etc. Aliased `mut` arguments observe writes immediately.
5. **Value-copy semantics on `Vec` / `Bytes`**: `let b = a` / `b = a` deep-clones (safe on self-assignment `v = v` by cloning RHS before freeing LHS).
6. **Exit code**: `main()` return value is masked `& 0xFF` and passed to Linux `exit_group(94)`.
7. **`--glitchless` vs Default Supercompiler**:
   - **Always ON (including `--glitchless`)**: General compiler optimizations — MIR inlining, SCCP/const-fold, CSE/GVN, DCE, LICM, BCE, tail-call-to-loop, magic-number div/mod, affine modulo strength reduction, NEON vector fill/reduction, loop-depth-weighted linear-scan regalloc, AArch64 isel fusion.
   - **Gated OFF under `--glitchless` (ON in default `Any%` / `--no-pe`)**: TAS Stage 1/2 algebraic/algorithmic synthesis (`sum_arith`, `lcg_pow`, `tree_check`, `periodic_mod_sum`, segmented wheel sieve, parallel Collatz/radix kernels) and Stage 3 PE + Micro-ELF emission.

---

## 2. Compilation Pipeline & Module Layout (`compiler/`)

The pure `.tas` compiler is organized into flat, zero-GC, SOA-backed modules under `compiler/`:

| Module | Responsibility |
| :--- | :--- |
| `compiler/ast.tas` | SOA AST representation (nodes, expressions, statements, types, structs, enums, functions) |
| `compiler/lexer.tas` | Deterministic lexer for `.tas` source (including Stage-0 extensions) |
| `compiler/parser.tas` | Recursive-descent + Pratt parser + multi-file `use` resolver |
| `compiler/mir.tas` | Compact SSA MIR builder, verifier, and SOA storage (`Vec[i64]`) |
| `compiler/mir_opt.tas` | Mandatory MIR optimization pipeline (inline, const-fold/DCE, LICM, BCE, strength reduction, NEON vectorization, tail-call-to-loop) |
| `compiler/a64_enc.tas` | Exact AArch64 32-bit instruction encoder (scalar, branch, load/store, crypto, NEON, syscalls) + relocation patchers |
| `compiler/a64_regalloc.tas` | Loop-depth-weighted linear-scan register allocator (`x0..x28`, `v0..v31`) with coalescing & callee-saved spill framing |
| `compiler/a64_isel.tas` | Pattern-matching MIR -> AArch64 instruction selector & emitter |
| `compiler/elf_emit.tas` | Static zero-libc Linux AArch64 ELF-64 emitter (`_start` + `.text`/`.rodata`/`.data`/`.bss`) AND 3-mode Micro-ELF (`compact`/`clean`/`golf`) |
| `compiler/main.tas` | CLI driver (`build`, `run`, `inspect`, `test`, `diff`), Stage 1-4 dispatch, stdlib linking |

---

## 3. Compact SSA MIR Representation (`compiler/mir.tas`)

To compile fast with zero GC and zero pointer-chasing, MIR uses **Structure-of-Arrays (SOA) flat `Vec[i64]` tables** indexed by dense integer IDs (`fn_id`, `blk_id`, `inst_id`, `val_id`).

### 3.1 Value Types (`MirType`)

Every SSA value `v` (`val_id >= 0`, `-1` = none/void) has a compact type tag:

| ID | Name | Machine Representation |
| :--- | :--- | :--- |
| `0` | `TY_VOID` | None (side-effect only) |
| `1` | `TY_I64` | 64-bit integer in GPR `x0..x28` (also used for `bool` as `0`/`1`, `ptr` addresses, and single-word handles) |
| `2` | `TY_PTR` | 64-bit memory pointer in GPR `x0..x28` (alias-analysis hint distinct from plain `i64`) |
| `3` | `TY_V128` | 128-bit SIMD/Crypto vector in FPR/NEON register `v0..v31` |
| `4` | `TY_AGG` | Aggregate value (structs, `str` `{ptr, len}`, `Vec` `{ptr, len, cap}`, `Bytes` `{ptr, len, cap}`, `enum`) — lowered to scalarized SSA registers (`SROA`) or stack frame slot (`ALLOCA`) before regalloc |

### 3.2 SOA Data Structures

```tas
// Per-instruction SOA arrays (indexed by inst_id):
//   inst_op[i]     : MirOp opcode
//   inst_ty[i]     : MirType of result
//   inst_a[i]      : operand 0 (val_id, blk_id, or immediate)
//   inst_b[i]      : operand 1 (val_id, blk_id, or immediate)
//   inst_c[i]      : operand 2 (val_id, cond_code, scale, or extra_idx)
//   inst_blk[i]    : owning blk_id
//   inst_flags[i]  : bitmask (PURE=1, NO_TRAP=2, INVARIANT=4, DEAD=8, NONNEG=16)
//   inst_next[i]   : intrusive doubly-linked list next (-1 if tail)
//   inst_prev[i]   : intrusive doubly-linked list prev (-1 if head)
//
// Extra operand pool `extra: Vec[i64]` for variadic ops:
//   - PHI: [pair_count, pred_blk_0, val_0, pred_blk_1, val_1, ...]
//   - CALL / SYSCALL: [arg_count, arg_0, arg_1, ...]
//   - TBL2 / TBL4 / LD3 / ST3 / LD4 / ST4: [reg_args...]
//
// Per-block SOA arrays (indexed by blk_id):
//   blk_head[b], blk_tail[b]       : first/last inst_id (-1 if empty)
//   blk_pred_off[b], blk_pred_n[b] : slice into `pred_pool: Vec[i64]`
//   blk_succ0[b], blk_succ1[b]     : up to 2 CFG successors (-1 if none)
//   blk_loop_depth[b]              : natural loop nesting depth (0 = top-level)
//   blk_idom[b]                    : immediate dominator blk_id
```

Note: In SSA MIR, `val_id == inst_id` for instruction results, so there is no separate value table indirection!

### 3.3 Core MIR Opcodes (`MirOp`)

#### Constants, Parameters & SSA Control
- `OP_CONST_I64` (`a = imm64`) -> `TY_I64`
- `OP_CONST_ADDR` (`a = rodata_or_data_sym_id`, `b = byte_off`) -> `TY_PTR`
- `OP_PARAM` (`a = param_idx`) -> `TY_I64` / `TY_PTR` / `TY_V128`
- `OP_PHI` (`a = extra_off` -> `[n, blk0, val0, ...]`) -> `TY_I64`/`TY_PTR`/`TY_V128`
- `OP_COPY` (`a = val`) -> same type (used for parallel copy / phi lowering)
- `OP_ALLOCA` (`a = byte_size`, `b = align`) -> `TY_PTR` (stack frame slot)

#### Scalar Integer Arithmetic & Bitwise (Exact Wrapping 64-bit)
- `OP_ADD`, `OP_SUB`, `OP_MUL`, `OP_UMULH`, `OP_SMULH`
- `OP_SDIV`, `OP_SMOD` (checked `b != 0` unless `NO_TRAP` proven), `OP_UDIV`, `OP_UMOD`
- `OP_AND`, `OP_OR`, `OP_XOR`, `OP_SHL`, `OP_ASR`, `OP_LSR` (all shifts hardware-masked `& 63`)
- `OP_NEG`, `OP_NOT`, `OP_CLZ`, `OP_CTZ`, `OP_RBIT`, `OP_BSWAP64`, `OP_BSWAP32`
- `OP_MADD` (`a * b + c`), `OP_MSUB` (`c - a * b`) — created during MIR peephole/isel
- `OP_CMP` (`a = lhs`, `b = rhs`, `c = cond`: `EQ, NE, SLT, SLE, SGT, SGE, ULT, ULE, UGT, UGE`) -> `TY_I64` (`0`/`1`)
- `OP_SELECT` (`a = cond_val`, `b = true_val`, `c = false_val`) -> lowers directly to AArch64 `csel`!

#### Memory Operations
- `OP_LOAD8_U`, `OP_LOAD8_S`, `OP_LOAD16_U`, `OP_LOAD32_U`, `OP_LOAD32_S`, `OP_LOAD64` (`a = base_ptr`, `b = byte_off_imm` or `idx_val`, `c = addr_mode`)
- `OP_STORE8`, `OP_STORE16`, `OP_STORE32`, `OP_STORE64` (`a = base_ptr`, `b = val`, `c = byte_off_imm`)
- `OP_LOAD64_IDX` / `OP_STORE64_IDX` (`base + idx * scale`, `scale in {1, 8}`) — lowers directly to `[xb, xi, lsl #3]`
- `OP_MEMCPY` / `OP_MEMSET` / `OP_MEMZERO` — lowered to inline NEON `ldp/stp q` loops for small/known sizes or direct runtime call `__tas_memcpy`/`__tas_memset`

#### Control Flow Terminators
- `OP_JMP` (`a = target_blk`)
- `OP_BR` (`a = cond_val`, `b = true_blk`, `c = false_blk`)
- `OP_BR_CMP` (`a = lhs`, `b = rhs`, `c = extra_off` -> `[cond, true_blk, false_blk]`) — fused compare-and-branch
- `OP_BR_TBZ` / `OP_BR_TBNZ` (`a = val`, `b = bit_imm`, `c = extra_off` -> `[true_blk, false_blk]`)
- `OP_CALL` (`a = fn_id`, `b = extra_off` -> `[argc, arg0, ...]`)
- `OP_TAILCALL` (`a = fn_id`, `b = extra_off`) — lowered to loop for self-recursion or `b target` sibling call
- `OP_RET` (`a = val_id` or `-1`)
- `OP_TRAP` (`a = trap_code`: `1=div0`, `2=oob`, `3=assert`, `4=oom`)

#### Linux AArch64 Raw Syscall
- `OP_SYSCALL` (`a = nr_val`, `b = extra_off` -> `[argc (0..6), a0..a5]`) -> `TY_I64`
  - Directly maps `nr -> x8`, `a0..a5 -> x0..x5`, emits `svc #0`, result in `x0`. Clobbers only `x0`, `x8` (Linux AArch64 syscall ABI preserves `x1..x7`, `x9..x30`, `v0..v31`!).

#### Hardware Intrinsics (1:1 AArch64 Instructions — Zero Call Overhead)

| Category | MIR Op | AArch64 Instruction | Semantics / Primary User |
| :--- | :--- | :--- | :--- |
| **CRC32C** | `OP_CRC32CB` (`crc, b`) | `crc32cb wd, wn, wm` | 1-byte Castagnoli CRC32C (`std_crc32c`) |
| | `OP_CRC32CH` (`crc, h`) | `crc32ch wd, wn, wm` | 2-byte CRC32C |
| | `OP_CRC32CW` (`crc, w`) | `crc32cw wd, wn, wm` | 4-byte CRC32C |
| | `OP_CRC32CX` (`crc, x`) | `crc32cx wd, wn, xm` | 8-byte CRC32C (4-way interleaved pipeline) |
| **PMULL** | `OP_PMULL_LO` (`a, b`) | `pmull v.1q, v.1d, v.1d` | 64x64->128 carry-less multiply for multi-way CRC32C stripe folding |
| | `OP_PMULL_HI` (`a, b`) | `pmull2 v.1q, v.2d, v.2d` | High-lane 64x64->128 carry-less multiply |
| **SHA-256** | `OP_SHA256H` (`s0, s1, wk`) | `sha256h qd, qn, vm.4s` | ARMv8 Crypto SHA-256 hash update part 1 (`std_sha256`) |
| | `OP_SHA256H2` (`s1, s0, wk`) | `sha256h2 qd, qn, vm.4s` | ARMv8 Crypto SHA-256 hash update part 2 |
| | `OP_SHA256SU0` (`w0, w1`) | `sha256su0 vd.4s, vn.4s` | SHA-256 message schedule update 0 |
| | `OP_SHA256SU1` (`w0, w2, w3`) | `sha256su1 vd.4s, vn.4s, vm.4s` | SHA-256 message schedule update 1 |
| **NEON Mem** | `OP_VLOAD128` (`ptr, off`) | `ldr qt, [xn, #off]` | Load 16 bytes into `v128` |
| | `OP_VSTORE128` (`ptr, v, off`) | `str qt, [xn, #off]` | Store 16 bytes from `v128` |
| | `OP_VLD3_16B` (`ptr`) | `ld3 {vt.16b, vt2.16b, vt3.16b}, [xn]` | Deinterleave 48 bytes into 3x16B (Base64 encode) |
| | `OP_VST4_16B` (`ptr, v0..v3`) | `st4 {v0.16b..v3.16b}, [xn]` | Interleave 4x16B into 64 bytes (Base64 encode) |
| | `OP_VLD4_16B` (`ptr`) | `ld4 {v0.16b..v3.16b}, [xn]` | Deinterleave 64 bytes into 4x16B (Base64 decode) |
| | `OP_VST3_16B` (`ptr, v0..v2`) | `st3 {v0.16b..v2.16b}, [xn]` | Interleave 3x16B into 48 bytes (Base64 decode) |
| **NEON Lane/ALU** | `OP_VDUP_I64` (`x`), `OP_VDUP_I32` (`w`), `OP_VDUP_I8` (`b`) | `dup vd.{2d,4s,16b}, rn` | Broadcast scalar into vector |
| | `OP_VINS_I64` (`v, lane, x`), `OP_VEXT_I64` (`v, lane`) | `ins`/`umov` | Move GPR <-> `v.2d[lane]` |
| | `OP_VADD_2D`, `OP_VSUB_2D`, `OP_VADD_4S`, `OP_VADD_16B`, `OP_VSUB_16B` | `add`/`sub` | Lane-wise vector add/sub |
| | `OP_VAND`, `OP_VORR`, `OP_VEOR`, `OP_VBIC`, `OP_VBSL` | `and`/`orr`/`eor`/`bic`/`bsl` | Bitwise & bitwise-select |
| | `OP_VSHL_16B`, `OP_VUSHR_16B`, `OP_VSLI_16B`, `OP_VSRI_16B` | `shl`/`ushr`/`sli`/`sri` | Immediate byte-lane shifts (Base64 pack/unpack) |
| | `OP_VCMEQ_16B`, `OP_VCMGT_16B`, `OP_VCMHI_16B`, `OP_VCMGE_2D` | `cmeq`/`cmgt`/`cmhi`/`cmge` | Vector comparisons |
| | `OP_VTBL1` (`t0, idx`), `OP_VTBL2` (`t0, t1, idx`), `OP_VTBL4` (`t0..t3, idx`) | `tbl vd.16b, {vn...}, vm.16b` | 16/32/64-byte table lookup (Base64, JSON whitespace/escape scan) |
| | `OP_VREV32_16B` (`v`), `OP_VEXT_16B` (`a, b, imm`) | `rev32`/`ext` | Endian swap & byte slide (SHA-256) |
| | `OP_VADDV_16B`, `OP_VUMAXV_16B`, `OP_VADDP_2D` | `addv`/`umaxv`/`addp` | Horizontal reductions (Base64 validation, `vec_sum`) |
| **Stage 1/2** | `OP_SUM_ARITH`, `OP_LCG_POW`, `OP_TREE_CHECK`, `OP_FLOOR_SUM` | Inline AArch64 expansion / runtime helper | Gated OFF under `--glitchless` |

*(Register-pair / multi-register NEON constraints for `ld3`/`st3`/`ld4`/`st4`/`tbl2`/`tbl4` are enforced by the register allocator reserving consecutive `v_k .. v_{k+m-1}` registers.)*

---

## 4. Mandatory MIR Optimization Pipeline (`compiler/mir_opt.tas`)

All passes operate in-place on SOA MIR and run deterministically in `< 5 ms` on typical programs:

### Pass 1: SSA Construction & SROA (Scalar Replacement of Aggregates)
- Converts local `let`/`var` variables and non-escaping small structs (`Vec`, `Bytes`, `str`, user structs) into SSA values with minimal pruned `OP_PHI` nodes using simple dominance frontiers.
- Local `Vec` `{ptr, len, cap}` becomes 3 SSA scalars unless its address escapes via `mut`, making `v.data` and `v.len` immediately visible to LICM and register allocation.

### Pass 2: Small-Function Inlining & Tail-Call-to-Loop
- **Self tail calls (`become f(...)` or tail-position `return f(...)`)**: Rewritten into an entry-header loop with `OP_PHI` parameter updates — zero stack frames, enabling LICM and scalar loop optimizations.
- **Small non-recursive functions** (`<= 48` MIR instructions, or `#[inline]`/stdlib hot helpers like `Vec.push`, `Vec.get`, `collatz_steps`, `crc32c_step`): Inlined directly into callers so loop optimizations see across helper boundaries.

### Pass 3: Constant Folding, Algebraic Simplification & DCE
- Folds all constant wrapping arithmetic, shifts, comparisons, `select`, and constant-condition branches (`OP_BR` -> `OP_JMP`).
- Simplifies identities: `x * 2^k -> x << k`, `x * 3 -> (x << 1) + x`, `x & (2^k - 1)` from unsigned `% 2^k`, signed `x % 2 == 0 -> (x & 1) == 0`, `x / 2` (when `NONNEG` proven) -> `x >> 1`, `x + 0 -> x`.
- Eliminates unreachable blocks and dead instructions (`DEAD` mark-and-sweep).

### Pass 4: Loop Analysis & LICM (Loop-Invariant Code Motion) — *Fixes Failure Mode #1*
- Detects natural loops via dominator tree backedges (`tail -> header` where `header dom tail`), computes `blk_loop_depth[b]`, and ensures every loop has a dedicated **preheader** block.
- Hoists out of loops into the preheader:
  1. Pure expressions whose operands are all defined outside the loop (`OP_CONST_*`, `OP_ADD`/`OP_MUL` of invariants, address computations).
  2. **Invariant memory loads** (e.g., `v.data`, `v.len`, `b.data`, struct fields) when no `OP_STORE*` or impure `OP_CALL` inside the loop may alias that address (trivial and 100% sound for non-mutated `Vec`/`Bytes`/`struct` parameters and non-escaping locals!).
- **Result on `vec_sum`**: `v.data` and `v.len` are hoisted outside BOTH the inner `for i in 0..v.len()` loop and the outer `while p < passes` loop — zero reloads inside the 500M-element loop!

### Pass 5: Bounds-Check Elimination (BCE) & `Vec.push` Reserve Hoisting
- **BCE**: For canonical induction variable `i` starting at `0` with step `+1` and loop guard `i < limit` (where `limit <= v.len` or `limit == v.len`), marks `v[i]` bounds checks redundant and removes them.
- **`Vec.push` Capacity Hoisting** (crucial for `churn`):
  - Pattern: `for i in 0..n { v.push(expr) }` where `v` is not resized/escaped elsewhere inside the loop and `n >= 0`.
  - Transformation: Emit `tas_vec_reserve(&mut v, v.len + n)` ONCE in the preheader, load `base = v.data + v.len * 8`, turn each `v.push(expr)` into a raw `OP_STORE64_IDX(base, i, expr)`, and update `v.len = old_len + n` in the loop exit block!
  - Zero `if v.len == v.cap` branch and zero `v.len += 1` memory store inside the 1M-iteration loop!

### Pass 6: Magic-Number Division/Modulo & Affine Modulo Strength Reduction
- **Constant Divisor Strength Reduction**:
  - Unsigned `x / C` and `x % C` (`C > 1`, constant): Granlund-Montgomery magic multiplier `M` + shift `s` using `umulh` (1 `umulh` + 1 `lsr` vs 12-cycle `udiv`).
  - Signed `x / C` and `x % C` (`C > 1`, constant): Signed magic `smulh` + sign correction (or unsigned path when `x` is proven `NONNEG`!).
- **Affine Modulo Strength Reduction** (general mathematical identity — 100% valid under `--glitchless`!):
  - Pattern: Loop induction variable `i = 0, 1, ..., n-1` computing `(i * A + B) % M` where `A, B, M` are loop-invariant, `M > 0`, `0 <= A < M` (or `A_red = A % M`), and `i * A + B >= 0` (proven when `A >= 0, B >= 0` and `(n - 1) * A + B` does not overflow `i64` — guarded by a single preheader check `if (n - 1) <= (INT64_MAX - B) / A` with scalar fallback otherwise!).
  - Transformation: Preheader computes `cur = B % M` (once). Loop body uses `cur`, then updates:
    ```
    next = cur + A_red
    cur  = select(next >= M, next - M, next)   // 3 instructions: add, sub, cmp, csel!
    ```
  - Zero division or multiplication inside the loop!

### Pass 7: NEON Auto-Vectorization for Canonical Reductions & Affine Fills
Two clean, general, high-impact loop vectorizers directly on MIR (100% sound under `--glitchless`):
1. **NEON Contiguous `i64` Sum Reduction (`vec_sum`, `churn` sum loop)**:
   - Pattern: `for i in 0..n { acc += ptr[i] }` (no aliasing stores, wrapping `i64` add is associative & commutative!).
   - Emits a 4-way unrolled NEON `v.2d` loop processing **8 `i64` (64 bytes, 1 cache line) per iteration**:
     - `ldp q0, q1, [ptr, #0]` + `ldp q2, q3, [ptr, #32]` + `add ptr, ptr, #64`
     - `add v4.2d, v4.2d, v0.2d` (4 independent accumulator vectors `v4..v7` hiding 2-cycle latency)
     - Epilogue: pairwise `add v4.2d, v4.2d, v5.2d` -> `addp d4, v4.2d` + scalar tail for `n % 8`.
2. **NEON Contiguous Affine-Modulo Fill (`churn` fill loop)**:
   - Pattern: `for i in 0..n { dst[i] = cur; cur = (cur + A) >= M ? cur + A - M : cur + A }` when `8 * A < M` (or `2 * A < M` for 2-wide).
   - Initializes 4 `v.2d` vectors holding `[cur, cur+A]`, `[cur+2A, cur+3A]`, `[cur+4A, cur+5A]`, `[cur+6A, cur+7A]` (all reduced `< M`), step vector `v_step = dup.2d(8 * A)`, mod vector `v_mod = dup.2d(M)`.
   - Each iteration stores 64 bytes via `stp q0, q1, [dst, #0]; stp q2, q3, [dst, #32]; add dst, dst, #64`, then updates all 4 vectors branchlessly:
     ```asm
     add  v0.2d, v0.2d, v_step.2d
     cmge v8.2d, v0.2d, v_mod.2d
     and  v8.16b, v8.16b, v_mod.16b
     sub  v0.2d, v0.2d, v8.2d
     ```
   - Zero branches, zero `sdiv`, 4-way ILP saturating Cortex-X925 store bandwidth!

### Pass 8: TAS Stage 1/2 Supercompiler Passes (Gated OFF under `--glitchless`)
- Mirrors TAS's proven sound rewrites from `src/supercompiler.c` with identical preconditions:
  - `OP_SUM_ARITH`: overflow-safe `O(1)` arithmetic sum
  - `OP_LCG_POW`: `O(log N)` affine modular binary doubling (guarded `(M & (M + 1)) == 0`, sequential fallback otherwise) — **prevents Grace's 9.30x `tail_lcg` regression!**
  - `OP_TREE_CHECK`: deforested symbolic depth tree catamorphism
  - `OP_FLOOR_SUM`: `O(log M)` periodic mod sum
  - Stage 2 algorithmic upgrades (wheel-30 segmented sieve, odd-only Collatz with CTZ, radix sort).

---

## 5. Loop-Depth-Weighted Linear-Scan Register Allocator (`compiler/a64_regalloc.tas`)

Fixes Failure Mode #2 (`collatz`, `json`, `heap`) where naive allocators spill inner-loop variables or thrash caller-saved registers across calls.

### 5.1 Physical Register Partitioning (AAPCS64-Compatible)

#### General-Purpose Registers (`x0..x30`)
| Registers | Count | Role |
| :--- | :--- | :--- |
| `x0..x7` | 8 | Arguments / return values / caller-saved allocatable temporaries (preferred for short-lived values not crossing calls) |
| `x8` | 1 | Indirect struct return pointer (`sret`) & Linux syscall number (`svc #0`) — reserved scratch |
| `x9..x15` | 7 | Caller-saved allocatable temporaries (preferred for loop-local non-call-crossing values) |
| `x16, x17` | 2 | **Reserved scratch registers** (`IP0`, `IP1`) — used by reload/spill materialization, large immediates, frame address calc; never allocated to SSA values |
| `x18` | 1 | Reserved platform register (untouched per Linux AArch64 ABI) |
| `x19..x28` | 10 | **Callee-saved allocatable registers** — preferred for live ranges crossing `OP_CALL` and high-weight inner-loop variables! Saved/restored in prologue/epilogue only if actually used |
| `x29 (FP)`, `x30 (LR)`, `sp` | 3 | Frame pointer, link register, 16-byte aligned stack pointer |

Total allocatable GPRs: **25 registers** (`x0..x7`, `x9..x15`, `x19..x28`).

#### SIMD / Crypto Vector Registers (`v0..v31`)
| Registers | Count | Role |
| :--- | :--- | :--- |
| `v0..v7` | 8 | SIMD args/returns & caller-saved allocatable vectors |
| `v8..v15` | 8 | Callee-saved (lower 64 bits per AAPCS64; our internal fast-call ABI saves full 128-bit `q8..q15` only if used by callee) |
| `v16..v29` | 14 | Caller-saved allocatable vectors (ideal for 4-way NEON / SHA-256 / Base64 working sets!) |
| `v30, v31` | 2 | Reserved vector scratch registers (`VTMP0`, `VTMP1`) for spill reload / constant materialization |

Total allocatable SIMD registers: **30 registers** (`v0..v29`) — ample for SHA-256 (12 live Q regs), Base64 `tbl4` + 4-way decode (16 live Q regs), and 4-way NEON reductions without a single vector spill!

### 5.2 Algorithm Details
1. **RPO Block Linearization**: Order blocks in Reverse Post-Order with loop bodies kept contiguous (hot loop blocks grouped sequentially so backedges are compact backward branches).
2. **Exact Liveness & Live Intervals**: Compute block `live_in`/`live_out` via bitsets (`Vec[i64]` word-packed), then build intervals `[start, end]` + `crosses_call` flag + `use_weight`:
   $$\text{spill\_weight}(v) = \sum_{u \in \text{uses}(v) \cup \text{defs}(v)} 10^{\min(\text{loop\_depth}(u), 5)}$$
3. **Register Preference & Coalescing**:
   - Hints: `OP_PARAM(k)` hints `x_k`/`v_k`; `OP_RET(v)` hints `x0`/`v0`; `OP_PHI` operands hint the same register as the `OP_PHI` result to eliminate edge moves!
   - Non-call-crossing intervals prefer caller-saved `x9..x15`, then `x0..x7`, then `x19..x28` (minimizing prologue save/restore cost).
   - Call-crossing intervals prefer callee-saved `x19..x28` (avoiding spill/reload around calls!).
4. **Spill Selection (Loop-Depth-Weighted)**:
   - When no physical register is free, compare `spill_weight(current)` vs minimum `spill_weight(active)`.
   - **Always evict the lowest `spill_weight` interval** (an outer-loop or cold variable is spilled before an inner-loop variable is ever evicted!).
   - Spilled intervals receive an 8-byte (GPR) or 16-byte (V128) stack slot off `x29` (or `sp`).
5. **Fixed-Register & Consecutive-Group Constraints**:
   - `OP_CALL` / `OP_SYSCALL` emit parallel register moves into `x0..x7`/`x8` and mark caller-saved regs clobbered at the call point.
   - `OP_VTBL2`/`OP_VTBL4`/`OP_VLD3`/`OP_VST3`/`OP_VLD4`/`OP_VST4` request consecutive vector registers (`v_k .. v_{k+m-1}`) from the free vector pool (or copy into `v0..v3` right before the instruction if fragmented).
6. **Phi Parallel-Copy Resolution**:
   - At CFG edges with `OP_PHI`, break cycles using reserved scratch `x16`/`v30` and emit minimal register moves (zero moves when coalesced).

---

## 6. AArch64 Instruction Selection (`compiler/a64_isel.tas`) & Fusion Rules

Pattern-matching lowering over MIR instructions before/during code emission:

| MIR Pattern | Fused AArch64 Sequence | Performance Win |
| :--- | :--- | :--- |
| `OP_BR(OP_CMP(x, 0, EQ/NE), T, F)` | `cbz xt, T` / `cbnz xt, T` | Saves `cmp`, 1-cycle branch |
| `OP_BR(OP_CMP(OP_AND(x, 1<<k), 0, EQ/NE), T, F)` | `tbz xt, #k, T` / `tbnz xt, #k, T` | Tight `collatz` & bit-test loops |
| `OP_BR(OP_CMP(a, b, cond), T, F)` | `cmp xa, xb` (or `#imm12`) + `b.<cond> T` | Avoids materializing boolean `0/1` |
| `OP_SELECT(OP_CMP(a, b, cond), t, f)` | `cmp xa, xb` + `csel xd, xt, xf, <cond>` | Branchless `collatz`, affine mod, `heap` sift |
| `OP_SELECT(cond, x+1, x)` | `csinc xd, x, x, <inv_cond>` | Branchless conditional increment |
| `OP_ADD(a, OP_MUL(b, c))` / `OP_SUB(a, OP_MUL(b, c))` | `madd xd, xb, xc, xa` / `msub xd, xb, xc, xa` | Hash/LCG/mod-remainder in 1 insn |
| `OP_ADD(a, OP_SHL(b, k))` (`0 <= k <= 63`) | `add xd, xa, xb, lsl #k` | `n * 3` (`add x, x, x, lsl #1`), address calc |
| `OP_LOAD64(OP_ADD(base, OP_SHL(idx, 3)), 0)` | `ldr xt, [base, idx, lsl #3]` | Single-instruction `Vec[i64]` indexing |
| `OP_STORE64(OP_ADD(base, OP_SHL(idx, 3)), v, 0)` | `str vt, [base, idx, lsl #3]` | Single-instruction `Vec[i64]` store |
| `OP_LOAD8_U(OP_ADD(base, idx), 0)` | `ldrb wt, [base, idx]` | Tight `json` / `base64` byte scanning |
| `OP_ADD(a, imm12)` / `OP_ADD(a, imm12 << 12)` | `add xd, xa, #imm12[, lsl #12]` | Avoids `movz` constant load |
| `OP_AND`/`OP_OR`/`OP_XOR` with AArch64 logical bitmask imm | `and`/`orr`/`eor xd, xn, #bitmask` | Bitmask immediate encoding (N:immr:imms) |
| 64-bit constant materialization | Minimal `movz`/`movn` + non-zero `movk` chunks (1–4 insns) | Compact, fast immediate setup |

### 6.1 Function Prologue & Epilogue
- **Leaf functions with no spills and no callee-saved regs**: **Zero prologue/epilogue** — just body + `ret`!
- **Standard functions**:
  ```asm
  stp  x29, x30, [sp, #-frame_size]!   // (or sub sp + stp if frame_size > 512)
  mov  x29, sp
  stp  x19, x20, [sp, #16]             // only pairs actually used by regalloc!
  ...
  stp  q8, q9, [sp, #q_off]            // only if callee-saved SIMD used
  ; --- body ---
  ldp  q8, q9, [sp, #q_off]
  ldp  x19, x20, [sp, #16]
  ldp  x29, x30, [sp], #frame_size
  ret
  ```
- Stack pointer `sp` is strictly **16-byte aligned** at every call site and function entry.

---

## 7. Static Zero-Libc Linux AArch64 ELF-64 Emitter (`compiler/elf_emit.tas`)

`compiler/elf_emit.tas` provides **two** emitters sharing the same `Bytes` buffer helpers:

### 7.1 Full Native Static Zero-Libc ELF-64 (Track 2 / `--glitchless` / `--no-pe` / Dynamic Programs)

Emits a completely self-contained static Linux AArch64 executable (`ET_EXEC = 2`, `EM_AARCH64 = 183`) with **2 `PT_LOAD` segments** (standard `0x10000` or `0x1000` page separation so `.text` is `RX` and `.data`/`.bss` is `RW` — W^X clean, zero `rwx` warnings!):

```text
Virtual Address Layout (Base = 0x00400000, Page Align = 0x10000 for 4K/16K/64K Linux kernel compat):

Segment 0 (PT_LOAD, PF_R | PF_X, p_offset = 0, p_vaddr = 0x00400000, p_align = 0x10000):
  [0x0000 .. 0x003F]  Elf64_Ehdr (64 B): e_type=2, e_machine=183, e_phoff=64, e_phnum=2, e_shnum=0
  [0x0040 .. 0x00AF]  2 x Elf64_Phdr (112 B): PT_LOAD #0 (RX), PT_LOAD #1 (RW)
  [0x00B0 .. text_end]  .text:
      0x00B0: _start (entry point = 0x004000B0)
      ...     user functions + stdlib + runtime functions (4-byte aligned, hot loops 16-byte aligned)
  [ro_off .. ro_end]    .rodata (16-byte aligned):
      string literals (NUL-terminated + length-prefixed or separate ptr/len)
      NEON lookup tables (Base64 encode/decode LUTs, SHA-256 K[64], CRC32C fold constants)

Segment 1 (PT_LOAD, PF_R | PF_W, p_offset = rw_file_off, p_vaddr = rw_vaddr, p_align = 0x10000):
  Note: rw_vaddr = align_up(0x00400000 + seg0_size, 0x10000) + (rw_file_off & 0xFFFF)
        (specifically rw_file_off = align_up(seg0_size, 0x1000), rw_vaddr = 0x00400000 + align_up(seg0_size, 0x10000) + (rw_file_off & 0xFFFF)
         or simply rw_file_off = align_up(seg0_size, 0x10000) for clean 64K-page kernels too!)
  [data_off .. data_end] .data (16-byte aligned): initialized globals (if any)
  [bss_off  .. bss_end ] .bss  (16-byte aligned, p_memsz = data_size + bss_size, p_filesz = data_size):
      _tas_argc         (8 B)  : i64
      _tas_argv         (8 B)  : ptr to char*[] on initial kernel stack
      _tas_envp         (8 B)  : ptr to envp (optional)
      _tas_stdout_buf   (64 B / or 8 KiB buffered I/O state)
      _tas_alloc_state  (256 B): rt_alloc.tas slab/freelist & large-buffer reuse cache
      _tas_arena_head   (8 B)  : current scoped Arena pointer
      _tas_clock        (8 B)  : deterministic virtual clock
      user/stdlib static globals
```

#### `_start` Entry Stub (Exact Linux AArch64 Initial Stack Protocol)
On Linux AArch64 entry, `sp` is 16-byte aligned and points to:
- `[sp + 0]` = `argc` (`u64`)
- `[sp + 8]` = `argv[0]` (`char *`), ..., `[sp + 8 * argc]` = `argv[argc - 1]`, `[sp + 8 * (argc + 1)]` = `NULL`
- `[sp + 8 * (argc + 2)]` = `envp[0]`

`_start` executes:
```asm
_start:
    mov  x29, #0                    // Terminate backtrace frame chain
    mov  x30, #0
    ldr  x0, [sp, #0]               // x0 = argc
    add  x1, sp, #8                 // x1 = &argv[0]
    adrp x2, _tas_argc              // PC-relative page of .bss globals
    add  x2, x2, #:lo12:_tas_argc
    str  x0, [x2, #0]               // _tas_argc = argc
    str  x1, [x2, #8]               // _tas_argv = argv
    bl   __tas_rt_init              // Initialize runtime (or no-op if lazy)
    bl   tas_main                   // Call user main() -> returns exit code in x0
    mov  x19, x0                    // Save exit code in callee-saved x19
    bl   __tas_rt_fini              // Flush buffered stdout (write syscall)
    and  x0, x19, #0xff             // POSIX 8-bit exit status
    mov  x8, #94                    // __NR_exit_group
    svc  #0
    brk  #0                         // Unreachable guard
```

#### Relocations (Resolved Directly In-Memory — Zero Linker!)
`compiler/elf_emit.tas` resolves all internal relocations in a single pass before writing the file:
- `REL_CALL26` (`bl` / `b`): 26-bit signed word-scaled PC-relative offset (`±128 MiB` range).
- `REL_COND19` (`b.<cond>`, `cbz`, `cbnz`): 19-bit signed word-scaled PC-relative offset (`±1 MiB`).
- `REL_TBZ14` (`tbz`, `tbnz`): 14-bit signed word-scaled PC-relative offset (`±32 KiB`, auto-relaxed to `tbz +8; b target` if out of range).
- `REL_ADRP_ADD` (`adrp xd, sym; add xd, xd, #:lo12:sym`): `±4 GiB` PC-relative addressing for `.rodata`/`.data`/`.bss` symbols.

### 7.2 Stage 3 PE Micro-ELF-64 Emitter (Track 1 / `Any%` & `Low%`)
Ports `src/elf_arm64.c` byte-for-byte into `compiler/elf_emit.tas`:
- `ELF_MODE_COMPACT`: `140 + N` bytes (`124` B empty) — overlapped `Ehdr ∩ PT_LOAD`, `{fd=1, len}` packed in `p_paddr`, 7 instructions using `ldp w0, w2, [x1, #-60]`.
- `ELF_MODE_CLEAN`: `188 + N` bytes (`132` B empty; `192 + N` if `N > 65535`) — strict gABI 64B `Ehdr` + 56B `Phdr`, full `EINTR` / short-write / error retry loop (`/dev/full -> rc=1`).
- `ELF_MODE_GOLF`: `124 + N` bytes (`112` B empty) — exit stub in `e_shoff+e_flags`, write stub overlapping `p_align`.

---

## 8. Calling Convention, Memory Layout & Runtime/Stdlib ABI Contract (`compiler/` <-> `stdlib/`)

This section is the **frozen binary contract** between `compiler/` (`a64-design`) and `stdlib/` (`runtime-std`).

### 8.1 Calling Convention
- **Arguments**: Up to 8 integer/pointer arguments in `x0..x7`, up to 8 `v128` SIMD arguments in `v0..v7`; overflow arguments on the stack in 8-byte (or 16-byte for `v128`) slots starting at `[sp + 0]`.
- **Return Values**:
  - `i64` / `bool` / `ptr`: returned in `x0`.
  - `v128`: returned in `v0`.
  - 2-word aggregate (`str` `{ptr, len}`): returned in **`x0` (`ptr`) and `x1` (`len`)**!
  - 3-word+ aggregate (`Vec` `{ptr, len, cap}`, `Bytes` `{ptr, len, cap}`, structs > 16 bytes): caller passes pointer to destination return buffer in **`x8`** (AAPCS64 indirect return), callee writes result to `[x8 + 0..]`.
- **`mut` Parameters**: Always passed as a single `ptr` in the next GPR (`x0..x7`) pointing to the caller's live variable (whether `i64`, `Vec`, `Bytes`, `struct`, `HashMap`, `BinaryHeap`).
- **Callee-Saved**: `x19..x28`, `x29`, `x30`, `sp`, and `v8..v15` (full 128-bit when used).
- **Caller-Saved**: `x0..x7`, `x8`, `x9..x15`, `x16..x17`, `v0..v7`, `v16..v31`.

### 8.2 Exact In-Memory Layout of Built-in Types (Little-Endian, 8-Byte Aligned)

| TAS Type | Size (Bytes) | Exact Field Layout (Offsets in Bytes) |
| :--- | :--- | :--- |
| `i64` | 8 | `[0] val: i64` (two's-complement) |
| `bool` | 8 | `[0] val: i64` (`0` = `false`, `1` = `true`) |
| `str` | 16 | `[0] data: ptr (u8*)`, `[8] len: i64` (UTF-8 bytes; literals also NUL-terminated at `data[len]` for convenience, NOT required by slices!) |
| `Vec[i64]` | 24 | `[0] data: ptr (i64*)`, `[8] len: i64`, `[16] cap: i64` |
| `Bytes` | 24 | `[0] data: ptr (u8*)`, `[8] len: i64`, `[16] cap: i64` |
| `StrVec` | 24 | `[0] data: ptr (str*)` (16B each), `[8] len: i64`, `[16] cap: i64` |
| `HashMap` | 40 | `[0] ctrl: ptr (u8*)`, `[8] slots: ptr`, `[16] num_groups: i64`, `[24] len: i64`, `[32] growth_left: i64` (17B/slot NEON SwissTable; `len` at fixed offset 24) |
| `StrMap` | 40 | `[0] ctrl: ptr (u8*)`, `[8] slots: ptr`, `[16] num_groups: i64`, `[24] len: i64`, `[32] growth_left: i64` (NEON SwissTable; `len` at fixed offset 24) |
| `BinaryHeap` | 24 | `[0] data: ptr (i64*)`, `[8] len: i64`, `[16] cap: i64` (4-ary heap with `data[1]` 64B-aligned via `raw = data - 56`) |
| `JsonDoc` | 24 | `[0] meta: i64` (`valid | (kind << 1)`), `[8] len: i64`, `[16] idx_ptr: ptr` |
| `struct S` | `8 * fields` (or exact packed 8-byte slots; `str`=16B, `Vec`/`Bytes`=24B) | Fields laid out in declaration order, each aligned to 8 bytes (zero padding ambiguity!) |
| `enum E` | `8 + 8 * max_payload_words` | `[0] tag: i64`, `[8..] payload words` (boxed via `rt_alloc` / Arena when recursive) |

### 8.3 Built-in Compiler Intrinsics Available to `stdlib/*.tas`

The compiler recognizes these compiler-built-in intrinsics (namespace `__tas_*` / `rt.*`) and lowers them directly into single MIR ops -> single AArch64 instructions with **zero function call overhead**:

#### Raw Linux Syscall & Low-Level Memory
- `__tas_syscall0(nr) -> i64` ... `__tas_syscall6(nr, a0, a1, a2, a3, a4, a5) -> i64` -> `OP_SYSCALL`
- `__tas_load_u8(ptr) -> i64` -> `ldrb` (zero-extended to `i64`; optional 2nd `off` arg also accepted)
- `__tas_load_u16(ptr) -> i64` -> `ldrh`
- `__tas_load_u32(ptr) -> i64` -> `ldr w`
- `__tas_load_i64(ptr) -> i64` -> `ldr x`
- `__tas_store_u8(ptr, val)` -> `strb` (optional `(ptr, off, val)` 3-arg form also accepted)
- `__tas_store_u16(ptr, val)` -> `strh`
- `__tas_store_u32(ptr, val)` -> `str w`
- `__tas_store_i64(ptr, val)` -> `str x`
- `__tas_ptr_add(ptr, bytes) -> i64` -> `add`
- `__tas_addr_of(mut x) -> i64` -> address of live slot
- `__tas_alloca(const_bytes: i64) -> i64` -> `OP_ALLOCA` (16-byte-aligned stack scratch in current frame, e.g. 128B `stat`, 128B SHA tail, 512B JSON stack, 32 KiB IPS4o)
- `__tas_rt_bss() -> i64` -> `adrp + add` returning base address of a zero-initialized 16 KiB `.bss` block in RW Segment 1 (`p_filesz = 0`), with `[0..7] = argc` and `[8..15] = argv` pre-populated by `_start`
- `__tas_str_data(s: str) -> i64` -> extracts `s.data` pointer (0 insns, `x0`)
- `__tas_str_make(ptr: i64, len: i64) -> str` -> constructs `{ptr, len}` (`x0, x1`)
- `__tas_prfm_read(ptr: i64)` -> `prfm pldl1keep, [xn]`
- `__tas_csel_gt(a: i64, b: i64, t: i64, f: i64) -> i64` -> `cmp xa, xb; csel xd, xt, xf, gt`
- `__tas_global_argc() -> i64`, `__tas_global_argv() -> i64` -> loads `[__tas_rt_bss + 0]` / `[__tas_rt_bss + 8]`
- `__tas_trap(code: i64)` -> emits exit/trap
- Optional Stage-2 concurrency intrinsics (`rt_threads.tas`):
  - `__tas_ldar_i64(ptr: i64) -> i64` -> `ldar xt, [xn]`
  - `__tas_stlr_i64(ptr: i64, val: i64)` -> `stlr xt, [xn]`
  - `__tas_cas_i64(ptr: i64, expected: i64, desired: i64) -> i64` -> `ldaxr`/`stlxr` atomic CAS loop returning previous value
  - `__tas_yield()` -> `yield`

#### Scalar Bit & Math Primitives (Also Exposed in Stage-0 Spec)
- `ushr(a, n)`, `ult(a, b)`, `ule(a, b)`, `ugt(a, b)`, `uge(a, b)`, `udiv(a, b)`, `umod(a, b)`, `umulh(a, b)`, `clz(x)`, `ctz(x)`, `bswap64(x)`, `bswap32(x)`

#### Hardware Crypto & CRC32C Intrinsics
- `__tas_crc32cb(crc: i64, v: i64) -> i64` -> `crc32cb`
- `__tas_crc32ch(crc: i64, v: i64) -> i64` -> `crc32ch`
- `__tas_crc32cw(crc: i64, v: i64) -> i64` -> `crc32cw`
- `__tas_crc32cx(crc: i64, v: i64) -> i64` -> `crc32cx`
- `__tas_pmull_lo(a: i64, b: i64) -> v128` -> `pmull` (carry-less 64x64->128)
- `__tas_pmull_lo_i64(a: i64, b: i64) -> i64` -> `pmull` + low 64-bit `umov`
- `__tas_pmull_hi_i64(a: i64, b: i64) -> i64` -> `pmull` + high 64-bit `umov`
- `__tas_sha256h(s0: v128, s1: v128, wk: v128) -> v128` -> `sha256h`
- `__tas_sha256h2(s1: v128, s0: v128, wk: v128) -> v128` -> `sha256h2`
- `__tas_sha256su0(w0: v128, w1: v128) -> v128` -> `sha256su0`
- `__tas_sha256su1(w0: v128, w2: v128, w3: v128) -> v128` -> `sha256su1`

#### NEON 128-Bit SIMD Intrinsics (`v128`)
- Load / Store:
  - `__tas_vload(ptr) -> v128`, `__tas_vstore(ptr, v: v128)` (optional offset form also accepted)
  - `__tas_vld3(ptr: i64, mut out0: v128, mut out1: v128, mut out2: v128)` -> `ld3 {v0.16b, v1.16b, v2.16b}, [ptr]`
  - `__tas_vst4(ptr: i64, v0: v128, v1: v128, v2: v128, v3: v128)` -> `st4 {v0.16b..v3.16b}, [ptr]`
  - `__tas_vld4(ptr: i64, mut out0: v128, mut out1: v128, mut out2: v128, mut out3: v128)` -> `ld4 {v0.16b..v3.16b}, [ptr]`
  - `__tas_vst3(ptr: i64, v0: v128, v1: v128, v2: v128)` -> `st3 {v0.16b..v2.16b}, [ptr]`
- Broadcast / Insert / Extract:
  - `__tas_vdup_16b(b) -> v128` (alias `__tas_vdup_u8`), `__tas_vdup_4s(w) -> v128` (alias `__tas_vdup_u32`), `__tas_vdup_2d(x) -> v128` (alias `__tas_vdup_i64`)
  - `__tas_vmake_2d(lo: i64, hi: i64) -> v128`, `__tas_vlane_i64(v: v128, lane: i64) -> i64`
- ALU / Shift / Compare / Bitwise / Lookup:
  - `__tas_vadd_16b`, `__tas_vsub_16b`, `__tas_vqsub_16b` (`uqsub v.16b`), `__tas_vadd_4s`, `__tas_vadd_2d`, `__tas_vsub_2d`
  - `__tas_vand`, `__tas_vorr`, `__tas_veor`, `__tas_vbic`, `__tas_vbsl(mask, a, b)`
  - `__tas_vshl_16b(v, imm)`, `__tas_vushr_16b(v, imm)`, `__tas_vsli_16b(dst, src, imm)`, `__tas_vsri_16b(dst, src, imm)`
  - `__tas_vcmeq_16b`, `__tas_vcmgt_16b`, `__tas_vcmhi_16b`, `__tas_vcmge_16b`, `__tas_vcmge_2d`, `__tas_vcmlt0_16b(v)` (`cmlt v.16b, v.16b, #0`)
  - `__tas_vshrn4_u64(v: v128) -> i64` (`shrn v.8b, v.8h, #4; fmov x, d` — 16B->64b nibble mask)
  - `__tas_vtbl1(t0, idx)`, `__tas_vtbl2(t0, t1, idx)`, `__tas_vtbl4(t0, t1, t2, t3, idx)`
  - `__tas_vrev32_16b(v)`, `__tas_vext_16b(a, b, imm)`
  - `__tas_vaddv_16b(v) -> i64`, `__tas_vumaxv_16b(v) -> i64`, `__tas_vaddp_2d_sum(v) -> i64`

Note on `v128` multi-register intrinsics: type name is `v128`; `__tas_vld3(ptr: i64, mut v0: v128, mut v1: v128, mut v2: v128)` and `__tas_vld4(ptr: i64, mut v0: v128, mut v1: v128, mut v2: v128, mut v3: v128)` use `mut` out-params (lowered directly to SSA defs of `v0..v3` in consecutive vector regs without stack spills), while `__tas_vst3(ptr: i64, v0: v128, v1: v128, v2: v128)` and `__tas_vst4(ptr: i64, v0: v128, v1: v128, v2: v128, v3: v128)` pass `v128` by value.

### 8.4 Runtime Entry Symbols Provided by `stdlib/` to `compiler/`
The compiler's `_start`, memory operations, and built-in syntax (`println`, `Vec`, `Bytes`, `args`, `with Arena.new()`, `std.*`) emit calls to these exact symbols implemented in `stdlib/*.tas`:
- Lifecycle: `__tas_rt_init(argc: i64, argv: i64)`, `__tas_rt_fini()`
- Allocator: `__tas_alloc(bytes: i64) -> i64`, `__tas_alloc_zeroed(bytes: i64) -> i64`, `__tas_realloc(ptr: i64, old_bytes: i64, new_bytes: i64) -> i64`, `__tas_free(ptr: i64, bytes: i64)`
- Arena: `__tas_arena_push()`, `__tas_arena_pop()`, `__tas_arena_alloc(bytes: i64) -> i64`
- Bulk memory: `__tas_memcpy(dst: i64, src: i64, len: i64)`, `__tas_memmove(dst: i64, src: i64, len: i64)`, `__tas_memset(dst: i64, byte: i64, len: i64)`, `__tas_memzero(dst: i64, len: i64)`
- I/O & Print: `__tas_print_i64(x: i64)`, `__tas_println_i64(x: i64)`, `__tas_println_bool(b: bool)`, `__tas_print_str(s: str)`, `__tas_println_str(s: str)`, `__tas_println_empty()`, `__tas_eprintln_i64(x: i64)`, `__tas_eprintln_str(s: str)`, `__tas_io_flush()`
- File I/O: `__tas_io_file_exists(path: str) -> bool`, `__tas_io_read_file(path: str) -> Bytes`, `__tas_io_read_file_str(path: str) -> str`, `__tas_io_write_bytes(path: str, b: Bytes) -> bool`, `__tas_io_write_exec(path: str, b: Bytes) -> bool`
- CLI Args: `__tas_args_count() -> i64`, `__tas_args_i64(idx: i64) -> i64`, `__tas_args_str(idx: i64) -> str`
- Containers: `__tas_vec_*`, `__tas_bytes_*`, `__tas_str_*`, `__tas_strvec_*`, `__tas_map_*`, `__tas_strmap_*`, `__tas_heap_*`, `__tas_json_*`
- Stdlib modules: `__tas_crc32c(b: Bytes) -> i64`, `__tas_sha256_hex(b: Bytes) -> str`, `__tas_sha256_bytes(b: Bytes) -> Bytes`, `__tas_base64_encode(b: Bytes) -> Bytes`, `__tas_base64_decode(b: Bytes) -> Bytes`, `__tas_sort_i64(mut v: Vec[i64])`

---

## 9. Verification & Performance Targets

1. **Zero-Toolchain Compilation**: Compiling with `PATH=/nonexistent` succeeds with zero external tools (`gcc`, `clang`, `as`, `ld` never invoked).
2. **Static Zero-Libc ELF-64**: `file` reports statically linked AArch64 ELF-64; `ldd` reports `not a dynamic executable`; `readelf -l` shows clean `PT_LOAD` RX + RW segments (and 0 warnings on Micro-ELF `compact`/`clean`).
3. **4-Way Differential Soundness**: `unopt == stage12 == native_a64 (--no-pe / --glitchless) == micro_elf` exact raw stdout bytes & exit code across all 60+ existing tests, perturbed tests, adversarial near-misses, and stdlib RFC/FIPS suites.
4. **Self-Hosting Fixpoint**: `stage1` compiles `compiler/*.tas` -> `stage2`; `stage2` compiles `compiler/*.tas` -> `stage3`; `cmp stage2 stage3` is byte-for-byte identical.
5. **Cortex-X925 Performance Targets (`--glitchless`, CPU 15)**:
   - Beat Grace 0.3.1 on **all 8 stdlib benchmarks** (`churn < 150 ms`, 7-non-churn `<= 125 ms`).
   - Zero regressions on `vec_sum`, `collatz`, `tail_lcg`, `json`, `heap`, `base64`, `crc32c`, `sha256`.

---

## 10. macOS ARM64 (`--target macos-arm64`) Zero-Toolchain Mach-O Backend

### 10.1 CLI & Host Target Selection
- `tas build`, `tas test`, and `tas inspect` accept `--target linux-arm64 | macos-arm64` (alias `darwin-arm64`).
- Default target is resolved via `tas_host_os_target()` in `compiler/main.tas`, which remains a plain `0`-returning function under the Stage-0 C11 seed and is redirected by `compiler/lower_mir.tas` to stdlib's `rt_os_target()` (`0` = Linux ARM64, `1` = macOS ARM64) when compiled natively.
- Default stdlib umbrella follows the target (`stdlib/stdlib.tas` for `linux-arm64`, `stdlib/stdlib_darwin.tas` for `macos-arm64`) unless overridden by `--stdlib <path>` or disabled by `--no-stdlib`.

### 10.2 Darwin ARM64 Syscall Lowering (`compiler/a64_isel.tas`)
- Under `--target macos-arm64`, `MIR_OP_SYSCALL` (`__tas_syscall0..6`) lowers to raw Darwin BSD syscalls:
  - `mov x16, <nr>`
  - `svc #0x80`
  - `b.cc +8`
  - `neg x0, x0` (`sub x0, xzr, x0`)
- Carry-set Darwin errors are normalized to negative `-errno` (`< 0`), matching Linux's syscall return convention across `stdlib/` (`rt_darwin.tas` uses `SYS_fstat64 = 339` with `st_size` at offset 96, 16 KiB pages, and `SYS_unlink` before overwriting executables).
- Trap exits (`MIR_OP_TRAP`, div/mod-by-zero guards) emit `movz x16, #1; svc #0x80` (`SYS_exit`).
- `x18` is reserved by `compiler/a64_regalloc.tas` on both targets; all AArch64 hardware crypto/CRC32C/NEON passes are identical across Linux and macOS.

### 10.3 Signed ARM64 Mach-O Emitter (`compiler/macho_emit.tas`)
- `macho_emit_darwin_start()` emits the `LC_MAIN` entry point (`_start`), zero-extending `w0` (`argc`) to `x0`, storing `(argc, argv)` at `__tas_rt_bss[0..16]`, invoking `__tas_rt_init`, `tas_main`, `__tas_rt_fini`, and exiting via `SYS_exit(1)`.
- `macho_image_link()` serializes a W^X, 16 KiB-aligned 64-bit ARM64 PIE Mach-O (`0xFEEDFACF`, `CPU_TYPE_ARM64`, `MH_EXECUTE`) with:
  - `__PAGEZERO` (`4 GiB`), `__TEXT` (`__text` at offset `2048` + optional `__const`), optional `__DATA` (`__data` + 64B-aligned `__bss`), and `__LINKEDIT`.
  - Load commands: `LC_SEGMENT_64` x3/4, `LC_DYLD_INFO_ONLY` (empty), `LC_SYMTAB`, `LC_DYSYMTAB`, `LC_LOAD_DYLINKER /usr/lib/dyld`, `LC_MAIN` (16 MiB stack), `LC_BUILD_VERSION` (macOS 11.0+), deterministic `LC_UUID`, `LC_LOAD_DYLIB /usr/lib/libSystem.B.dylib`, and `LC_CODE_SIGNATURE`.
  - Embedded deterministic ad-hoc SHA-256 `LC_CODE_SIGNATURE` (`CS_SuperBlob` + `CS_CodeDirectory` v`0x20400`, `CS_ADHOC | CS_LINKER_SIGNED`, 4 KiB hash slots via `std.crypto.sha256_hex`, RFC 9562 v8 UUID derived from page hashes, zero timestamps) so no external `ld` or `codesign` tool is ever invoked and macOS self-hosting achieves byte-identical `stage2 == stage3` (and `cross-stage1 == native-stage2 == native-stage3`).
- `macho_build_micro_arm64()` provides the Stage-3 PE Micro-Mach-O fast path for closed programs (write-retry loop with `EINTR` handling + exact exit status).
