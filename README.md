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
  <a href="#stdlib-arena-glitchless-1-core">Stdlib Arena</a> ·
  <a href="#architecture--cli">Pipeline &amp; CLI</a> ·
  <a href="#quick-start">Quick Start</a> ·
  <a href="TA_RULES.md">TA Rules</a> ·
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

### Stdlib Arena (Glitchless 1-Core)

Pure single-core runtime standard library benchmarks (`--glitchless`: **zero compile-time PE**, **zero Stage 1+2 deforestation**, **zero multi-threading**) run interleaved in **15 ABBA rounds** after 3 warmups on the exact same pinned Cortex-X925 big core (`--pin 15`, strict raw-byte stdout parity). TAS auto-detects `clang >= 15` + `AT_HWCAP`/`AT_HWCAP2` (`armv8.2-a+crc+crypto+sve2`, falling back cleanly to `gcc` with zero external dependencies, overrideable via `TAS_CC=gcc|clang`). Its hardware-accelerated ARM64 kernels (`8×512B` `__crc32cd`/`pmull`, ARMv8 Crypto `vsha256`, 1-reg TBL NEON `vld3q`/`vld4q` Base64, IPS4o L1-buffered `7+12+12` `std.sort.i64`, NEON SwissTable `HashMap`, 64B-aligned 4-ary branchless `csel` Floyd `BinaryHeap`, NEON RFC 8259 + UTF-8/surrogate `std.json`) achieve an **8 / 8 clean sweep** over local ARM64 C11 `-O3 -march=native` (`7.11×` on 7 stdlib kernels, `3.62×` all-8 total, `4.71×` geomean, `40.80×` peak on `crc32c`), **7 / 8 wins + 1 HW-floor tie (`sha256`), ZERO losses** vs same-host **Grace 0.2.12** (`3.11×` all-8 total, `1.20×` on 7 stdlib kernels, `1.37×` geomean; `TAS_CC=gcc` fallback also beats Grace by `2.16×` total / `1.27×` geomean), and **6 / 7 wins** (`1.98×` total, `2.09×` geomean) vs same-host **Kampfer 0.5.0**. Full data in [`bench/results_stdlib.json`](bench/results_stdlib.json) and 4-way HW+scalar ASan/UBSan/LSan audit in [`VERIFY_STDLIB.md`](VERIFY_STDLIB.md).

| Workload | Local C11 `-O3` (ms) | **TAS `--glitchless` (ms)** | Grace 0.2.12\* (ms) | Kampfer 0.5.0 (ms) | vs C11 / Grace | TAS / Grace RSS (MiB) |
| :--- | ---: | ---: | ---: | ---: | :---: | :---: |
| `crc32c` (100 MB) | 224.706 | **5.508** *(min 5.240)* | 5.595 | 48.709 | **40.80×** / **1.02×** | `96.08` / `96.03` |
| `sha256` (64 MiB) | 360.537 | **37.707** *(HW tie)* | 37.679 | 65.432 | **9.56×** / `1.00×` | `64.68` / `64.69` |
| `sort` (2M `i64`) | 101.563 | **11.860** | 14.031 | 28.473 | **8.56×** / **1.18×** | `17.48` / `16.79` |
| `base64` (32 MiB) | 69.841 | **9.926** | 10.768 | *BUILD\_FAIL*† | **7.04×** / **1.08×** | `75.38` / `75.36` |
| `mapint` (1M/1M/500k) | 38.622 | **17.101** | 33.905 | 32.786 | **2.26×** / **1.98×** | `21.32` / `19.79` *(C: 35.29)* |
| `heap` (1M push+pop) | 76.998 | **33.233** | 38.492 | 53.011 | **2.32×** / **1.16×** | `8.77` / `8.35` |
| `json` (100k, 7.8 MB) | 9.725 | **8.777** | 8.812 | 6.835 | **1.11×** / **1.00×** | **`8.35`** / `19.77` |
| `churn` (500×1M) | 412.634 | **233.863** *(min 202.431)* | 964.274 | 454.309 | **1.76×** / **4.12×** | `9.31` / `8.91` |
| **7 Stdlib Kernels** | **881.992** | **124.111** | **149.283** | — | **7.11×** / **1.20×** | — |
| **All 8 Total** | **1,294.627** | **357.974** | **1,113.556** | **689.555** *(7/8 vs TAS 348.049)* | **3.62×** (`4.71×` GM) / **3.11×** (`1.37×` GM) | — |

<sub>\*Same-host fairness notes: Grace 0.2.12 is scored using the faster of `--release` vs `--release --cpu=native` per workload. `sha256` sits at Cortex-X925's ARMv8 `sha256h` latency floor (~1.78 GB/s, 0.07% delta tie; TAS `min 37.491` &lt; Grace `37.577 ms`). `json`: TAS validates full RFC 8259 + RFC 3629 UTF-8 + surrogate pairs with a sparse root index (`8.35 MiB`), whereas Grace builds a full structural tape (`19.77 MiB`). `churn`: both TAS and Grace use a 1-slot `Vec` recycler; TAS hoists capacity checks into registers in counted loops (auto-vectorized with SVE2 under Clang 18) while Grace reloads `Vec` metadata from stack across `grace_vec_grow(&v)`. `base64`: TAS strictly enforces RFC 4648 (rejecting URL-safe `-`/`_`, bad padding, and non-zero pad bits). †Kampfer 0.5.0 (`--target aarch64`) builds and passes 7/8 workloads (`1.98×` total / `2.09×` geomean TAS win); `base64.kf` fails upstream compilation with undefined `@kf_rt_bytes_drop`. Published x86-64 reference totals (different CPUs) remain archived in `bench/results_stdlib.json`.</sub>

## Architecture & CLI

<p align="center">
  <img src="assets/tas-architecture.svg" width="820" alt="TAS ver0.114.514 Pipeline and CLI Reference (Frames 05A–06A)">
</p>

## Quick Start

Zero dependencies beyond `gcc` (C11) and `make`:

```bash
# Build compiler (0 warnings under -std=c11 -O3 -Wall -Wextra -Werror)
make

# Run 36 built-in tests + 24 compiled C11 / 4-way diff / ASan+UBSan tests (60/60)
make test

# Inspect 4-stage pipeline trace & exact 3-mode ELF sizes
./build/tas inspect bench/tas/quicksort_2m.tas

# Emit native AArch64 Micro-ELF (compact 140+N | clean gABI | golf 124+N)
./build/tas build bench/tas/binary_trees.tas --elf-mode compact -o /tmp/bt && /tmp/bt

# Build & run Glitchless 1-core stdlib workload (zero PE, zero deforestation)
./build/tas build --glitchless bench/tas_stdlib/crc32c.tas -o /tmp/crc32c && /tmp/crc32c

# Build & run dynamic CLI pipeline (zero compile-time PE)
./build/tas build bench/tas/dynamic_pipeline.tas -o /tmp/dyn_pipe && /tmp/dyn_pipe 2000000 42

# 4-way differential equivalence check (unopt == stage12 == c11 == elf)
./build/tas diff tests/my_prog.tas

# Run full 4-track supercompiler suite & Glitchless Stdlib Arena suite
make bench
make bench-stdlib
```

## Repository Layout

- [`SPEC.md`](SPEC.md) — Language grammar, wrapping `i64` & value-copy semantics, Phase 2 stdlib spec, soundness contract, and benchmark methodology
- [`TA_RULES.md`](TA_RULES.md) — Official Benchmark Language TA / TAS categories, allowed glitch whitelist & instant DQ iron laws
- [`VERIFY.md`](VERIFY.md) / [`VERIFY_STDLIB.md`](VERIFY_STDLIB.md) — Independent audit reports (`60/60` tests, ASan+UBSan, `/dev/full`, raw-byte parity)
- `src/` — Self-contained C11 compiler (`tas.h`, `ast.c`, `lexer.c`, `parser.c`, `supercompiler.c`, `main.c`) and backends (`backend.h`, `elf_arm64.c`, `elf_x64.c`, `codegen_c.c`)
- `bench/` — 9 static `.tas` workloads, `dynamic_pipeline.tas`, 8 `bench/tas_stdlib/*.tas` Glitchless workloads, fair C11 baselines, `measure.c`, `run_bench.sh`, `run_stdlib.sh`, `results.json`, `results_stdlib.json`
- `tests/` — Core, perturbed, adversarial, stdlib (RFC/NIST vectors), 4-way differential & ASan/UBSan test suites
- `docs/index.html` — Single-file interactive showcase, 4-track + Stdlib Arena explorer, and 3-mode live AArch64 Micro-ELF hex builder
- `assets/` — KoMa reversal-film visual assets (`tas-hero.png`, `tas-icon.png`, `tas-strip.svg`, `tas-benchmarks.svg`, `tas-architecture.svg`, `tas-rules.svg`)
