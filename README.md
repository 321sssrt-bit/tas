<p align="center">
  <img src="assets/tas-hero.png" width="760" alt="TAS ver0.114.514">
</p>

<h1 align="center">
  <img src="assets/tas-icon.png" width="38" height="38" align="absmiddle" alt="TAS">
  TAS <code>ver0.114.514</code>
</h1>

<p align="center">
  <strong>Zero-overhead is too slow. Skip the frames.</strong><br>
  Tool-Assisted Speedrun Supercompiling Systems Language · Portable C11 · Linux AArch64 &amp; x86-64
</p>

<p align="center">
  <img src="assets/tas-strip.svg" width="640" alt="C11 · AArch64 · 1453x ELF · 126.6x NoPE · 151B">
</p>

<p align="center">
  <a href="#verified-benchmarks">Benchmarks</a> ·
  <a href="#architecture--cli">Pipeline &amp; CLI</a> ·
  <a href="#quick-start">Quick Start</a> ·
  <a href="VERIFY.md">Audit Report</a> ·
  <a href="docs/index.html">Interactive Showcase</a>
</p>

---

**TAS** is a zero-dependency C11 supercompiling systems language targeting **Linux AArch64** (with cross-emission for Linux x86-64 and C11). Every optimization follows a strict precondition-or-reject soundness contract backed by **4-way differential verification** (`unopt AST == stage1+2 AST == compiled C11 == Micro-ELF`) and live **ASan + UBSan** checks.

## Verified Benchmarks

<p align="center">
  <img src="assets/tas-benchmarks.svg" width="820" alt="TAS ver0.114.514 Verified Multi-Track Benchmarks (Frames 01A–04A)">
</p>

Measured locally on `Linux 6.17.0-1031-nvidia aarch64 (20-core ARM64)` (`gcc 13.3.0`, fair C11 `-O3 -std=c11 -march=native` with zero `noinline`, `pthread_barrier_wait` in Expert C, `--warmup 3` & `11` timed runs via [`bench/measure.c`](bench/measure.c), strict raw-byte stdout checks). Full machine-readable data in [`bench/results.json`](bench/results.json) and audit report in [`VERIFY.md`](VERIFY.md).

<details>
<summary><strong>Copyable Raw Tables &amp; Exact Checksums (9-Workload + Dynamic-Input)</strong></summary>

### 9-Workload Suite vs Fair 1-Core C11 `-O3 -march=native` (`1,180.63 ms`)

| Benchmark | Expected `stdout` | C11 1c (ms) | `--no-pe` 1c (ms) | `--no-pe` 10c (ms) | Micro-ELF (ms) | ELF Speedup | ELF B (`compact`/`clean`/`golf`) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | :---: |
| `vec_churn` | `248999187750` | 374.9630 | 0.3711 | 0.4389 | 0.0907 | **4,134.1×** | `153` / `201` / `137` |
| `quicksort_2m` | `529663518` | 101.6379 | 11.3694 | 3.2016 | 0.0870 | **1,168.3×** | `150` / `198` / `134` |
| `binary_trees` | `68332206` | 233.8370 | 0.2871 | 0.3588 | 0.0897 | **2,606.9×** | `149` / `197` / `133` |
| `sieve_50m` | `72619546875435` | 155.5763 | 8.0176 | 2.3787 | 0.0898 | **1,732.5×** | `155` / `203` / `139` |
| `collatz` | `131434424` | 129.7395 | 5.8725 | 1.4393 | 0.0963 | **1,347.2×** | `150` / `198` / `134` |
| `vec_sum` | `248998078500` | 132.4859 | 0.3303 | 0.4421 | 0.0880 | **1,505.5×** | `153` / `201` / `137` |
| `tail_lcg` | `1042931114` | 51.7816 | 0.3108 | 0.3511 | 0.0894 | **579.2×** | `151` / `199` / `135` |
| `det_race_1000` | `2000` | 0.3182 | 0.2999 | 0.3411 | 0.0927 | **3.4×** | `145` / `193` / `129` |
| `tailcall_50m` | `1250000025000000` | 0.2894 | 0.2766 | 0.3723 | 0.0888 | **3.3×** | `157` / `205` / `141` |
| **Total** | **9 / 9 exact** | **1,180.6288** | **27.1353 (43.5×)** | **9.3239 (126.6×)** | **0.8124** | **1,453.3×** | **151.4 / 199.4 / 135.4 avg** |

### Dynamic-Input Demo (`dynamic_pipeline.tas`, Unknown Runtime `argv`, Zero PE)

| Runtime Input (`N`, `seed`) | Exact `stdout` | Naive C 1c | Expert C 1c | **TAS 1c** | Expert C 10c | **TAS 10c** | vs Naive / Expert (10c) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | :---: |
| `2000000 42` | `529663518` | `102.07 ms` | `11.36 ms` | **`11.44 ms`** (99%) | `3.15 ms` | **`3.51 ms`** | **29.09×** / **90%** |
| `1500000 777` | `723021046` | `75.42 ms` | `8.46 ms` | **`8.90 ms`** (95%) | `2.60 ms` | **`2.84 ms`** | **26.54×** / **92%** |

</details>

## Architecture & CLI

<p align="center">
  <img src="assets/tas-architecture.svg" width="820" alt="TAS ver0.114.514 Pipeline and CLI Reference (Frames 05A–06A)">
</p>

## Quick Start

Zero dependencies beyond `gcc` (C11) and `make`:

```bash
# Build compiler (0 warnings under -std=c11 -O3 -Wall -Wextra -Werror)
make

# Run 29 built-in tests + 21 compiled C11 / 4-way diff / ASan+UBSan tests
make test

# Inspect 4-stage pipeline trace & exact 3-mode ELF sizes
./build/tas inspect bench/tas/quicksort_2m.tas

# Emit native AArch64 Micro-ELF (compact 140+N | clean gABI | golf 124+N)
./build/tas build bench/tas/binary_trees.tas --elf-mode compact -o /tmp/bt && /tmp/bt

# Build & run dynamic CLI pipeline (zero compile-time PE)
./build/tas build bench/tas/dynamic_pipeline.tas -o /tmp/dyn_pipe && /tmp/dyn_pipe 2000000 42

# 4-way differential equivalence check (unopt == stage12 == c11 == elf)
./build/tas diff tests/my_prog.tas

# Run full 4-track benchmark suite
make bench
```

## Repository Layout

- [`SPEC.md`](SPEC.md) — Language grammar, wrapping `i64` & value-copy semantics, soundness contract, and benchmark methodology
- [`VERIFY.md`](VERIFY.md) — Independent audit report (`50/50` tests, ASan+UBSan, `/dev/full`, raw-byte parity)
- `src/` — Self-contained C11 compiler (`tas.h`, `ast.c`, `lexer.c`, `parser.c`, `supercompiler.c`, `main.c`) and backends (`backend.h`, `elf_arm64.c`, `elf_x64.c`, `codegen_c.c`)
- `bench/` — 9 static `.tas` workloads, `dynamic_pipeline.tas`, fair C11 baselines, `measure.c`, `run_bench.sh`, `results.json`
- `tests/` — Core, perturbed, adversarial, 4-way differential & ASan/UBSan test suites
- `docs/index.html` — Single-file interactive showcase, 4-track explorer, and 3-mode live AArch64 Micro-ELF hex builder
- `assets/` — KoMa reversal-film visual assets (`tas-hero.png`, `tas-icon.png`, `tas-strip.svg`, `tas-benchmarks.svg`, `tas-architecture.svg`)
