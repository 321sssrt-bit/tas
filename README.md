<p align="center">
  <img src="assets/tas-hero.png" width="760" alt="TAS ver0.114.514.3">
</p>

<h1 align="center">
  <img src="assets/tas-icon.png" width="38" height="38" align="absmiddle" alt="TAS">
  TAS <code>ver0.114.514.3</code>
</h1>

<p align="center">
  <strong>Zero-overhead is too slow. Skip the frames.</strong><br>
  100% Pure <code>.tas</code> Self-Hosted Zero-LLVM Native AArch64 Systems Language · Full IEEE-754 <code>f64</code> &amp; NEON <code>f64x2</code> · Linux ELF-64 &amp; macOS Mach-O
</p>

<p align="center">
  <img src="assets/tas-strip.svg" width="640" alt="Pure .tas · Zero-LLVM · 1.31x Linux 17/17 · 1.29x M5 Pro 16/17 · 125ms Self-Host">
</p>

<p align="center">
  <a href="#pure-tas-zero-llvm-1717-arena-ver01145143">17/17 Zero-LLVM Arena</a> ·
  <a href="#verified-benchmarks">Supercompiler Benchmarks</a> ·
  <a href="#architecture--cli">Pipeline &amp; CLI</a> ·
  <a href="#quick-start">Quick Start</a> ·
  <a href="TA_RULES.md">TA Rules</a> ·
  <a href="VERIFY_STDLIB.md">Audit Report</a> ·
  <a href="https://tas.monouma.com">Interactive Showcase</a>
</p>

---

**TAS `ver0.114.514.3`** is a **100% pure `.tas` self-hosted, zero-LLVM, zero-C-runtime, zero-external-linker** native AArch64 systems language targeting **Linux ARM64** (zero-libc static ELF-64) and **macOS ARM64** (direct Mach-O with embedded SHA-256 ad-hoc `LC_CODE_SIGNATURE`, zero `codesign` required), bootstrapped cleanly from the portable C11 Stage-0 seed (`src/`). Version `.3` adds full IEEE-754 `f64` + `Vec[f64]` (with exact pure-integer arbitrary-precision decimal float parsing), AArch64 FP register allocation, `>8` mixed GPR/FP stack-arg ABI, NEON `f64x2` vectorization, and parameterized leaf-function inlining — backed by **60/60 C11 + 47/47 zero-toolchain native tests**, **Stage-2 == Stage-3 byte-identical self-hosting fixpoints**, live **ASan + UBSan**, and 3 rounds of independent adversarial Astra Review (`0 P0 / 0 P1`).

## Pure `.tas` Zero-LLVM 17/17 Arena (`ver0.114.514.3`)

<p align="center">
  <img src="assets/tas-stdlib.svg" width="820" alt="TAS ver0.114.514.3 Dual-Platform Zero-LLVM 17/17 Arena (Linux ARM64 &amp; Apple M5 Pro)">
</p>

Measured interleaved on two clean ARM64 hosts (**Linux 6.17 ARM64 Cortex-X925 `--pin 15`** &amp; **Apple M5 Pro macOS arm64**) under `PATH=/nonexistent` (zero external toolchain for TAS, Grace `0.3.6`, and Ichor `0.4.1`): **8 Stdlib workloads** (3 warmups + 15 ABBA rounds, TAS `--glitchless`) + **9 Codegen workloads** (2 warmups + 9 ABBA rounds, default release flags), with exact checksum verification on every run.

### Dual-Platform 17/17 Summary (`TAS 0.114.514.3` vs `Grace 0.3.6` vs `Ichor 0.4.1`)

| Platform &amp; Track | **TAS `0.114.514.3` Native** | Grace `0.3.6` | Ichor `0.4.1` | TAS vs Grace | TAS vs Ichor |
| :--- | ---: | ---: | ---: | :---: | :---: |
| **Apple M5 Pro — All 17 Workloads** | **`947.6 ms`** | 1,162.1 ms | 4,022.0 ms | **`1.29×` geo (`16/17` wins)** | **`3.04×` geo (`17/17` sweep)** |
| **Apple M5 Pro — 8 Stdlib (`--glitchless`)** | **`215.4 ms`** | 277.8 ms | 1,554.8 ms | **`1.28×` geo (`8/8` sweep)** | **`3.86×` geo (`8/8` sweep)** |
| **Apple M5 Pro — 9 Codegen (`f64` + `i64`)** | **`732.1 ms`** | 884.3 ms | 2,467.2 ms | **`1.30×` geo (`8/9` wins)** | **`2.46×` geo (`9/9` sweep)** |
| **Apple M5 Pro — Single-Core Self-Host** | **`125.2 ms`** | 795.9 ms | 342.9 ms | **`6.36×` faster** | **`2.74×` faster** |
| **Linux X925 — All 17 Workloads** | **`2,805.5 ms`** | 2,889.3 ms | 7,637.9 ms | **`1.31×` geo (`14/17` wins)** | **`3.56×` geo (`17/17` sweep)** |
| **Linux X925 — 8 Stdlib (`--glitchless`)** | **`251.4 ms`** | 337.2 ms | 2,730.3 ms | **`1.29×` geo (`7/8` wins)** | **`4.81×` geo (`8/8` sweep)** |
| **Linux X925 — 9 Codegen (`f64` + `i64`)** | **2,554.1 ms** | 2,552.2 ms | 4,907.6 ms | **`1.33×` geo** | **`2.72×` geo (`9/9` sweep)** |
| **Linux X925 — Single-Core Self-Host** | **`192.9 ms`** | 3,123.5 ms | 600.7 ms | **`16.2×` faster** | **`3.11×` faster** |
| **Compiler Binary Size (Fixpoint Verified)** | **`547 KiB`** *(LX)* / **`565 KiB`** *(Mac)* | `7.13 / 7.06 MiB` | `964 / 953 KiB` | **`13×` smaller** | **`1.7×` smaller** |

<details>
<summary><strong>Full 17-Workload Dual-Platform Telemetry Tables (Apple M5 Pro &amp; Linux Cortex-X925)</strong></summary>

| Track | Workload | M5 Pro TAS | M5 Pro Gr `0.3.6` | M5 Pro Ich `0.4.1` | X925 TAS | X925 Gr `0.3.6` | X925 Ich `0.4.1` |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| Stdlib | `crc32c` (100 MB) | **10.14** | 16.54 (`1.63×`) | 16.13 (`1.59×`) | **6.24** | 7.48 (`1.20×`) | 13.10 (`2.10×`) |
| Stdlib | `base64` (32 MiB) | **12.89** | 20.94 (`1.62×`) | 80.00 (`6.21×`) | **9.95** | 18.89 (`1.90×`) | 99.88 (`10.0×`) |
| Stdlib | `sort` (2M `i64`) | **14.33** | 14.79 (`1.03×`) | 27.31 (`1.91×`) | **13.76** | 15.86 (`1.15×`) | 33.50 (`2.44×`) |
| Stdlib | `mapint` (2.5M ops) | **19.20** | 23.51 (`1.22×`) | 47.05 (`2.45×`) | **20.23** | 23.28 (`1.15×`) | 53.21 (`2.63×`) |
| Stdlib | `heap` (2M ops) | **33.68** | 42.05 (`1.25×`) | 190.11 (`5.64×`) | **32.20** | 44.45 (`1.38×`) | 195.66 (`6.08×`) |
| Stdlib | `sha256` (64 MiB) | **26.09** | 26.70 (`1.02×`) | 516.39 (`19.8×`) | 53.75 | **52.45** (`0.98×`) | 740.43 (`13.8×`) |
| Stdlib | `json` (100k, 7.8 MB) | **9.70** | 12.60 (`1.30×`) | 12.48 (`1.29×`) | **10.22** | 12.76 (`1.25×`) | 17.14 (`1.68×`) |
| Stdlib | `churn` (4 GB RAII) | **89.40** | 120.68 (`1.35×`) | 665.30 (`7.44×`) | **105.06** | 162.00 (`1.54×`) | 1,577.35 (`15.0×`) |
| Codegen | `collatz` (1..=1M) | **99.32** | 130.37 (`1.31×`) | 181.51 (`1.83×`) | **73.51** | 116.77 (`1.59×`) | 206.20 (`2.81×`) |
| Codegen | `sieve_50m` (50M B) | **153.59** | 156.68 (`1.02×`) | 187.10 (`1.22×`) | 274.52 | **270.84** (`0.99×`) | 311.66 (`1.14×`) |
| Codegen | `quicksort` (2M `i64`) | **106.44** | 107.28 (`1.01×`) | 218.33 (`2.05×`) | **105.39** | 114.48 (`1.09×`) | 276.62 (`2.62×`) |
| Codegen | `vec_sum` (500×1M) | **2.67** | 3.55 (`1.33×`) | 3.85 (`1.44×`) | **1.60** | 6.37 (`3.98×`) | 6.49 (`4.05×`) |
| Codegen | `tail_lcg` (50M `become`) | 3.12 | **2.90** (`0.93×`) | 3.27 (`1.05×`) | 0.86 | **0.85** (`1.00×`) | 1.17 (`1.37×`) |
| Codegen | `nbody` (5M `f64`) | **143.57** | 147.11 (`1.02×`) | 221.17 (`1.54×`) | 167.21 | **166.79** (`1.00×`) | 302.20 (`1.81×`) |
| Codegen | `spectral_norm` (`N=2000`) | **27.68** | 95.44 (`3.45×`) | 299.82 (`10.8×`) | **49.13** | 93.96 (`1.91×`) | 502.16 (`10.2×`) |
| Codegen | `mandelbrot` (`2000²`) | **141.98** | 142.47 (`1.00×`) | 1,166.38 (`8.22×`) | **163.47** | 177.26 (`1.08×`) | 1,431.76 (`8.76×`) |
| Codegen | `sum_proved` (100M `i64`) | **53.76** | 98.48 (`1.83×`) | 185.78 (`3.46×`) | 1,718.39 | **1,604.82** (`0.93×`) | 1,869.33 (`1.09×`) |
| **Build** | **17× Cold Uncached Build** | 236.3 ms | **222.7 ms** | 315.5 ms | 298.4 ms | **266.3 ms** | 309.5 ms |

<sub>Full audit report, historical `ver0.114.514.2` Blood `0.0.28` / Clang `-O3` baselines, and `--glitchless` IEEE-754 parity notes in [`VERIFY_STDLIB.md`](VERIFY_STDLIB.md).</sub>

</details>

## Verified Benchmarks

<p align="center">
  <img src="assets/tas-benchmarks.svg" width="820" alt="TAS ver0.114.514.3 Verified Multi-Track Benchmarks (Frames 01A–04A)">
</p>

Measured locally on `Linux 6.17.0-1031-nvidia aarch64 (20-core ARM64)` (`gcc 13.3.0`, fair C11 `-O3 -std=c11 -march=native` with zero `noinline`, `pthread_barrier_wait` in Expert C, `--warmup 3` &amp; `11` timed runs via [`bench/measure.c`](bench/measure.c), strict raw-byte stdout checks). Full machine-readable data in [`bench/results.json`](bench/results.json) and audit report in [`VERIFY.md`](VERIFY.md).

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

## Architecture &amp; CLI

<p align="center">
  <img src="assets/tas-architecture.svg" width="820" alt="TAS ver0.114.514.3 Pure .tas Zero-LLVM Pipeline and CLI Reference (Frames 05A–06A)">
</p>

## TA / TAS Ruleset

<p align="center">
  <img src="assets/tas-rules.svg" width="820" alt="TAS ver0.114.514.3 Official Benchmark Language TA Ruleset (Frames 07A–08A)">
</p>

Full specification, glitch whitelist, and instant-DQ rules in [`TA_RULES.md`](TA_RULES.md).

## Quick Start

Zero dependencies beyond `gcc` (C11) and `make`:

```bash
# Build Stage-0 C11 seed (0 warnings under -std=c11 -O3 -Wall -Wextra -Werror)
make

# Run Stage-0 64-test suite (60/60 core+stdlib + 4 Stage-0 ext + 4-way diff + ASan+UBSan)
make test

# Bootstrap pure .tas native AArch64 compiler & verify Stage-2 == Stage-3 fixpoint (PATH=/nonexistent)
make selfhost

# Run full zero-toolchain native self-host + 6/6 native test suites (47/47, incl. f64/NEON) under PATH=/nonexistent
make test-native

# Compile natively with zero LLVM / zero C / zero external linker (Linux ARM64)
PATH=/nonexistent ./build/tas-stage2 build bench/tas_codegen/spectral_norm.tas -o /tmp/sn && /tmp/sn
PATH=/nonexistent ./build/tas-stage2 build --glitchless bench/tas_stdlib/crc32c.tas -o /tmp/crc32c && /tmp/crc32c

# Cross-compile a signed macOS ARM64 Mach-O compiler or binary from Linux (zero codesign / zero Xcode)
PATH=/nonexistent ./build/tas-stage2 build compiler/main.tas --target macos-arm64 -o /tmp/tas-macos

# Inspect 4-stage pipeline trace & exact 3-mode ELF sizes
./build/tas inspect bench/tas/quicksort_2m.tas

# Emit native AArch64 Micro-ELF (compact 140+N | clean gABI | golf 124+N)
./build/tas build bench/tas/binary_trees.tas --elf-mode compact -o /tmp/bt && /tmp/bt

# Build & run dynamic CLI pipeline (zero compile-time PE)
./build/tas build bench/tas/dynamic_pipeline.tas -o /tmp/dyn_pipe && /tmp/dyn_pipe 2000000 42

# 4-way differential equivalence check (unopt == stage12 == c11 == elf)
./build/tas diff tests/my_prog.tas
```

## Repository Layout

- [`compiler/`](compiler/) — 100% pure `.tas` self-hosted compiler (`lexer.tas`, `ast.tas`, `parser.tas`, `supercompile.tas`, `lower_mir.tas`, `mir.tas`, `mir_opt.tas`, `a64_enc.tas`, `a64_regalloc.tas`, `a64_isel.tas`, `elf_emit.tas`, `macho_emit.tas`, `main.tas`)
- [`stdlib/`](stdlib/) — Zero-libc AArch64 runtime (`rt_linux.tas`, `rt_darwin.tas`, `rt_runtime.tas`, `rt_alloc.tas`, `rt_str_io.tas`, `rt_vec_bytes.tas`, `rt_threads.tas`) and all 8 native stdlib kernels (`std_crc32c.tas`, `std_sha256.tas`, `std_base64.tas`, `std_sort.tas`, `std_map.tas`, `std_heap.tas`, `std_json.tas`)
- [`bootstrap/verify_selfhost.sh`](bootstrap/verify_selfhost.sh) — Automated `PATH=/nonexistent` 3-stage fixpoint &amp; 47/47 native test verifier
- [`docs/`](docs/) — Technical specs ([`STAGE0_SPEC.md`](docs/STAGE0_SPEC.md), [`NATIVE_BACKEND_SPEC.md`](docs/NATIVE_BACKEND_SPEC.md), [`NATIVE_STDLIB_SPEC.md`](docs/NATIVE_STDLIB_SPEC.md)) and interactive showcase (`docs/index.html`, live at `https://tas.monouma.com`)
- [`SPEC.md`](SPEC.md) / [`TA_RULES.md`](TA_RULES.md) / [`VERIFY.md`](VERIFY.md) / [`VERIFY_STDLIB.md`](VERIFY_STDLIB.md) — Language specification, TA ruleset, and independent verification reports
- `src/` — Self-contained C11 Stage-0 seed compiler and C11/Micro-ELF backends
- `bench/` &amp; `tests/` — Core, stdlib &amp; 9 codegen (`bench/tas_codegen/`) benchmarks, fair C11 baselines, RFC/FIPS/adversarial/differential/`f64` test suites
- `assets/` — Visual assets (`tas-hero.png`, `tas-icon.png`, `tas-strip.svg`, `tas-benchmarks.svg`, `tas-architecture.svg`, `tas-rules.svg`, `tas-stdlib.svg`)
