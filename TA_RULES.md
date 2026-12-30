# Benchmark Language TA / TAS Official Ruleset (`TA_RULES.md`)

<p align="center">
  <img src="assets/tas-rules.svg" width="820" alt="Benchmark Language TA / TAS Official Ruleset (Frames 07A–08A)">
</p>

> **Version**: `ver0.114.514.2` · **Inspired by**: Speedrun.com, TASVideos, and the `Blood → Grace → Kampfer → Ichor → TAS` benchmark arms race.
>
> **Core Principle**: *Delete as much work as you can prove mathematically equivalent — never delete correctness, and never hide which category you are running.*

---

## 1. Official Categories

Benchmark wars go toxic only when two languages compete in **different categories** under the same headline number. Every run submitted under this ruleset MUST declare its exact category:

| Category | Core Rule | Allowed Techniques | Disallowed Techniques | TAS `ver0.114.514.2` Reference |
| :--- | :--- | :--- | :--- | :--- |
| **`Glitchless` (Pure 1-Core Runtime)** | Same single-core CPU affinity (`--pin`), same compiler flags (`-O3 -march=native`), Stage 3 PE disabled | General algebraic simplification, deforestation, provably equivalent single-core algorithmic upgrades, cache/layout tuning | Whole-program compile-time evaluation (PE/CTFE), multi-threading, benchmark-name/constant hardcoding | **`27.14 ms`** (`43.5×` total / `103.9×` heavy geomean vs fair 1c C11) |
| **`Dynamic Any%` (Unknown `argv`)** | Scale `N`, `seed`, and query inputs MUST arrive via runtime CLI `argv` after compilation | Pipeline fusion, bit-width narrowing, SIMD, automatic multi-core parallelism (must compare against same-core expert C) | Compile-time PE on inputs, input lookup tables, unverified assumptions | **`11.44 ms` (1c, 99% Expert C)** · **`3.51 ms` (10c, 90% Expert C / `29.1×` Naive C)** |
| **`Any%` (Supercompile)** | Shortest wall-clock runtime under identical process harness (`vfork() + execvp() + wait4()`) | **Frame-Skip** (closed-form / affine power), **Clip** (deforestation / fusion), **Wrong Warp** (effect-verified pure PE/CTFE), zero-libc direct ELF | Unsound rewrites, hardcoded answers, bypassing process spawn boundary | **`0.812 ms`** (`1,453.3×` vs 1c C11 · peak `4,134×` · up to `~5,000×` vs Blood) |
| **`Low% Clean` (gABI ELF Golf)** | Smallest static zero-libc executable complying with strict ELF gABI | Separated `Ehdr`/`Phdr`, `e_shnum = 0`, minimal raw syscalls; MUST retry `EINTR`/short-writes and exit non-zero on `/dev/full` | Overlapped `Ehdr ∩ Phdr`, invalid `p_align`, ignoring `write()` failure | **`199.4 B` avg** (`188 + N` AArch64 · `/dev/full` → `rc=1`) |
| **`Low% Golf` (Linux Kernel Golf)** | Smallest native binary that the target Linux kernel genuinely executes with exact raw stdout & exit code | Overlapped `Ehdr ∩ PT_LOAD`, packing constants into unused `p_paddr`, tucking stubs into ignored header fields | External interpreter/shebangs, non-executable files, mismatched exit codes | **`151.4 B` (`compact 140+N`)** · **`135.4 B` (`golf 124+N` ARM64)** · **`131.4 B` (x64)** |
| **`Compile+Run RTA` (End-to-End)** | Total wall time = `compile_ms + run_ms` (single-shot) | Any sound compiler & backend | Ignoring multi-second compile cost behind a sub-millisecond binary | **`134.0 ms`** (`11.6×` faster E2E vs C11 `1,558.9 ms`) |

---

## 2. Allowed Glitches (The `Any%` Whitelist)

Every glitch below is **legal** in `Any%` (and where noted, `Glitchless` / `Dynamic Any%`) **if and only if** the compiler proves its mathematical preconditions from the general AST/IR without hardcoding benchmark names or constants:

1. **Frame-Skip (Algebraic Synthesis)** — *Legal in all runtime categories*
   - Collapsing exact arithmetic recurrences (`O(N) → O(1)`) using overflow-safe wrapping arithmetic (`dividing the even factor first`).
   - Collapsing affine modular state machines (`(state * A + C) & M`) into `O(log N)` binary doubling when `(M & (M + 1)) == 0`, with sequential fallback otherwise.
   - Collapsing deterministic virtual-time `task.race` / `Clock` blocks into `O(1)` clock advancement.
2. **Clip (Deforestation & Pipeline Fusion)** — *Legal in all runtime categories*
   - Fusing pure, non-escaping producer–consumer trees (`make_tree → check_tree`) into symbolic depth arithmetic.
   - Eliminating temporary `Vec` churn via overflow-guarded `O(log M)` Euclidean `floor_sum`.
   - Upgrading verified, side-effect-free sieve / Collatz / sort / rolling-hash loops into cache-segmented LUT, odd-only `2^k` collapse, demand-driven `K`-order-statistic selection, or fused `u32` parallel pipelines.
3. **Wrong Warp (Sound Partial Evaluation / CTFE)** — *Legal in `Any%` & `Compile+Run RTA` only*
   - Evaluating provably pure, closed `main()` graphs at compile time and residualizing exact stdout bytes and exit code.
   - MUST automatically abort and fall back to native runtime execution whenever runtime CLI args (`args.*`), I/O, or impure effects are present.
4. **Header Folding (Micro-ELF Emission)** — *Legal in `Any%` & `Low%`*
   - Emitting static zero-libc ELF-64 binaries directly from memory (`write` + `exit_group`), explicitly labeled by tier (`clean`, `compact`, `golf`).

---

## 3. Instant Disqualification Rules (DQ)

A run is **immediately disqualified (DQ)** if it violates any of the following four iron laws:

### `DQ-1` — No Memorized Answers or Hardcoded Signatures
- Zero benchmark names (`vec_churn`, `quicksort_2m`, `sieve_50m`, etc.), zero `strcmp(fn->name, "lcg_tail")`, and zero hardcoded magic constants (`997`, `12345`, `496506`, expected checksums) anywhere in compiler source code.

### `DQ-2` — Mandatory Soundness & Mutation Survival (4-Way Differential Check)
Every optimization MUST preserve exact observable behavior (raw stdout bytes, exit code, assertions, mutations, wrapping semantics) across **four independent paths**:
```text
Unoptimized Reference Interpreter == Optimized Stage 1+2 AST == Compiled Runtime (--no-pe) == Micro-ELF
```
Runs MUST survive **near-miss adversarial mutations** without silently miscomputing:
- Changing constants/moduli/seeds (`% 997 → % 991`, `12345 → 12347`, `N = 4_000_000_000`)
- Renaming functions and enums arbitrarily
- Breaking algorithm structure (`paint()` recursive array fill, `is_comp[j] = 0`, partial sort `lo + 5 < hi`, descending sort)
- Injecting observable side effects (`println`, `assert`, `mut` mutations inside nested `if`/loops, early `return h`)
- Passing memory-safety checks (`-fsanitize=address,undefined` — zero double-free, zero arena use-after-free, zero signed-overflow UB)

### `DQ-3` — Fair Baselines & Strict Raw-Byte Verification
- Stdout verification MUST compare **exact raw bytes** (`rb` mode, including trailing `\n` — `.strip()` is banned).
- Baseline C implementations MUST NOT be artificially handicapped (no fake `__attribute__((noinline))`, must use matching `-O3 -march=native`, and expert parallel baselines must use real non-spinning synchronization such as `pthread_barrier_wait`).
- Warmup count, iteration count, and CPU pinning policy MUST be disclosed verbatim. Multi-core speedups MUST NEVER be advertised as equal-resource single-core wins.

### `DQ-4` — No Harness Boundary Cheating
- Process-level categories MUST execute each benchmark as an independent child process via `vfork() + execvp() + wait4()`.
- Resident daemons, pre-warmed worker servers, or parent-process shortcutting belong strictly in a separate *In-Process / Daemon* track and may not be mixed with `vfork/exec` timings.

---

## 4. Verification & Submission Checklist

Any language claiming a TA / TAS record under this ruleset should publish:
1. Exact host CPU/cache topology (verified from `/sys/devices/system/cpu`), OS kernel, and compiler versions.
2. Exact command to reproduce all builds, differential tests, and benchmarks (`make clean && make && make test && make bench`).
3. Raw machine-readable JSON (`bench/results.json`) with median, min, max, Peak RSS, binary size, and compile time.
4. Both **positive perturbed tests** and **negative near-miss counterexamples** proving unproven rewrites are rejected cleanly.

See [`VERIFY.md`](VERIFY.md) and [`VERIFY_STDLIB.md`](VERIFY_STDLIB.md) for TAS `ver0.114.514.2`'s complete compliance audit against all four DQ laws.
