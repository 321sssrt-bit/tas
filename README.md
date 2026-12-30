<p align="center">
  <img src="assets/tas-hero.png" width="760" alt="TAS ver0.114.514.2">
</p>

<h1 align="center">
  <img src="assets/tas-icon.png" width="38" height="38" align="absmiddle" alt="TAS">
  TAS <code>ver0.114.514.2</code>
</h1>

<p align="center">
  <strong>Zero-overhead is too slow. Skip the frames.</strong><br>
  100% Pure <code>.tas</code> Self-Hosted Zero-LLVM Native AArch64 Systems Language · Linux ELF-64 &amp; macOS Mach-O
</p>

<p align="center">
  <img src="assets/tas-strip.svg" width="640" alt="Pure .tas · Zero-LLVM · AArch64 · Linux ELF &amp; macOS Mach-O">
</p>

<p align="center">
  <a href="#pure-tas-zero-llvm-native-aarch64-ver01145142">Zero-LLVM Self-Hosting</a> ·
  <a href="#verified-benchmarks">Benchmarks</a> ·
  <a href="#stdlib-arena-glitchless-1-core">Stdlib Arena</a> ·
  <a href="#architecture--cli">Pipeline &amp; CLI</a> ·
  <a href="#quick-start">Quick Start</a> ·
  <a href="TA_RULES.md">TA Rules</a> ·
  <a href="VERIFY_STDLIB.md">Audit Report</a> ·
  <a href="docs/index.html">Interactive Showcase</a>
</p>

---

**TAS `ver0.114.514.2`** is a **100% pure `.tas` self-hosted, zero-LLVM, zero-C-runtime, zero-external-linker** native AArch64 systems language targeting **Linux ARM64** (zero-libc static ELF-64) and **macOS ARM64** (direct Mach-O with embedded SHA-256 ad-hoc `LC_CODE_SIGNATURE`, zero `codesign` required), bootstrapped cleanly from the portable C11 Stage-0 seed (`src/`). Every optimization follows a strict precondition-or-reject soundness contract backed by **60/60 C11 + 40/40 zero-toolchain native tests**, **Stage-2 == Stage-3 byte-identical self-hosting fixpoints**, live **ASan + UBSan**, and 3 rounds of independent adversarial auditing (`0 P0 / 0 P1`).

## Pure `.tas` Zero-LLVM Native AArch64 (`ver0.114.514.2`)

Measured interleaved (**3 warmups + 15 ABBA rounds**, strict raw-byte stdout parity, zero external toolchain `PATH=/nonexistent` for TAS, Grace, and Ichor) on two clean ARM64 hosts: **Linux 6.17 ARM64 (Cortex-X925, `--pin 15`)** and **Apple M5 Pro (macOS arm64)**.

### Dual-Platform 8-Workload Glitchless Stdlib Arena (`--glitchless`, Zero PE, Zero Multi-Threading)

| Platform & Metric | **TAS `0.114.514.2` Native** | Grace `0.3.3` / `0.3.2` | Blood `0.0.28` *(LLVM)* | Ichor `0.3.2` | TAS `0.114.514.1` C11 *(Clang `-O3`)* |
| :--- | ---: | ---: | ---: | ---: | ---: |
| **Linux ARM64 (Cortex-X925) — 8-Stdlib Total** | **`217.2 ms`** *(**8/8** vs all 3)* | 298.4 ms *(1.37×)* | 648.4 ms *(2.98×)* | 2,554.0 ms *(11.8×)* | 318.1 ms *(1.46×)* |
| **Linux ARM64 — 7 Stdlib (excl. `churn`)** | **`117.7 ms`** | 144.0 ms *(1.22×)* | 314.4 ms *(2.67×)* | 1,099.1 ms *(9.34×)* | 121.1 ms *(1.03×)* |
| **Linux ARM64 — 8-Stdlib Cold Build** | **116.1 ms** *(avg 14.5 ms)* | 604.1 ms *(5.20×)* | 5,740.1 ms *(49.4×)* | **111.3 ms** | ~935 ms *(8.1×)* |
| **Linux ARM64 — Single-Core Self-Host** | **`132.1 ms`** / `54.3 MiB` | 2,698.3 ms / `387.7 MiB` | — *(requires Clang 16+)* | 471.1 ms / `108.4 MiB` | — |
| **macOS ARM64 (Apple M5 Pro) — 8-Stdlib Total** | **`189.4 ms`** *(**8/8** vs Grace)* | 244.2 ms *(1.29×)* | 385.0 ms *(2.03×)* | 1,521.6 ms *(8.03×)* | 386.6 ms *(2.04×)* |
| **macOS ARM64 — 7 Stdlib (excl. `churn`)** | **`102.5 ms`** | 126.8 ms *(1.24×)* | 178.6 ms *(1.74×)* | 846.5 ms *(8.26×)* | 252.7 ms *(2.46×)* |
| **macOS ARM64 — 8-Stdlib Cold Build** | **`92.3 ms`** *(avg 11.5 ms)* | 103.4 ms *(Gr33)* / 367.8 ms *(Gr32)* | 3,195.8 ms *(34.6×)* | 128.0 ms *(1.39×)* | 746.2 ms *(8.09×)* |
| **macOS ARM64 — Single-Core Self-Host** | **`83.1 ms`** / `58.8 MiB` | 554.3 ms *(Gr33)* / 1,795 ms *(Gr32)* | — *(43.2 MiB binary)* | 371.0 ms / `115.6 MiB` | — |
| **Compiler Binary Size (Fixpoint Verified)** | **`446 KiB`** *(Linux)* / **`452 KiB`** *(macOS)* | `6.08–6.54 MiB` *(14×)* | `43.2–45.7 MiB` *(98–108×)* | `900–904 KiB` *(2.0×)* | — |

<details>
<summary><strong>Per-Workload Dual-Platform Tables (Linux Cortex-X925 &amp; Apple M5 Pro, 15-Round ABBA)</strong></summary>

#### Linux ARM64 (Cortex-X925, `--pin 15`, Clean Wall-Clock ms)

| Workload | **TAS `0.114.514.2` Native** | Grace `0.3.2` | Blood `0.0.28` | Ichor `0.3.2` | Clang `-O3` C11 |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `crc32c` (100 MB) | **4.904** | 6.963 | 57.159 | 11.570 | 5.231 |
| `base64` (32 MiB) | **8.095** | 15.162 | 39.367 | 96.585 | 9.664 |
| `sort` (2M `i64`) | **11.711** | 13.286 | 25.104 | 30.949 | 11.602 |
| `mapint` (1M/1M/500k) | **16.684** | 19.371 | 32.296 | 42.317 | 15.894 |
| `heap` (1M push+pop) | **30.624** | 41.878 | 82.576 | 180.176 | 32.963 |
| `sha256` (64 MiB) | **36.857** | 37.297 | 63.866 | 722.984 | 37.544 |
| `json` (100k, 7.8 MB) | **8.820** | 10.020 | 14.016 | 14.491 | 8.188 |
| `churn` (500×1M 4 GB) | **99.493** *(split `99.238`)* | 154.468 | 333.976 | 1,454.957 | 197.009 |
| **Total (8 Stdlib)** | **217.188 ms** | **298.446 ms** | **648.360 ms** | **2,554.028 ms** | **318.095 ms** |

#### macOS ARM64 (Apple M5 Pro, Clean Wall-Clock ms)

| Workload | **TAS `0.114.514.2` Native** | Grace `0.3.3` | Grace `0.3.2` | Blood `0.0.28` | Ichor `0.3.2` |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `crc32c` (100 MB) | **8.84** | 14.41 | 14.62 | 29.25 | 16.34 |
| `base64` (32 MiB) | **10.13** | 17.75 | 17.86 | 12.13 | 78.62 |
| `sort` (2M `i64`) | **12.08** | 12.50 | 12.58 | 21.57 | 25.74 |
| `mapint` (1M/1M/500k) | **12.87** | 13.94 | 13.93 | 17.37 | 33.66 |
| `heap` (1M push+pop) | **26.72** | 33.23 | 33.22 | 65.12 | 166.97 |
| `sha256` (64 MiB) | **23.64** | 23.80 | 24.02 | 25.98 | 513.60 |
| `json` (100k, 7.8 MB) | **8.25** | 11.14 | 11.25 | 7.15 | 11.54 |
| `churn` (500×1M 4 GB) | **86.85** *(split `86.75`)* | 117.40 | 116.98 | 206.46 | 675.10 |
| **Total (8 Stdlib)** | **189.39 ms** | **244.17 ms** | **244.45 ms** | **385.03 ms** | **1,521.58 ms** |

<sub>Split-line `churn` (`let x = (i * 17 + r) % 997; v.push(x)`) achieves 100% parity (`99.24 ms` Linux / `86.75 ms` macOS) via general MIR SSA def-use tracing + 30-bit NEON `v.4s` affine modulo addition and 8-slot large-buffer reuse. Full audit and disclosure notes in [`VERIFY_STDLIB.md`](VERIFY_STDLIB.md).</sub>

</details>

## Verified Benchmarks

<p align="center">
  <img src="assets/tas-benchmarks.svg" width="820" alt="TAS ver0.114.514.1 Verified Multi-Track Benchmarks (Frames 01A–04A)">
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

### Stdlib Arena (Glitchless 1-Core · Same-Host 5-Way vs Blood 0.0.26)

<p align="center">
  <img src="assets/tas-stdlib.svg" width="820" alt="TAS ver0.114.514.1 Glitchless Stdlib Arena — Same-Host ARM64 5-Way vs Blood 0.0.26 (Frames 09A–10A)">
</p>

Pure single-core runtime standard library benchmarks (`--glitchless`: **zero compile-time PE**, **zero Stage 1+2 deforestation**, **zero multi-threading**) run interleaved in **15 ABBA rounds** after 3 warmups on the exact same pinned Cortex-X925 big core (`--pin 15`, strict raw-byte stdout parity) against **Blood 0.0.26**, **Grace 0.2.12**, **Kampfer 0.5.0**, **Local C11 `-O3 -march=native`**, and **TAS `0.114.514` (previous release)**: **8/8 clean sweep vs Blood 0.0.26** (`2.31×` all-8 total, `2.62×` 7-stdlib, `2.74×` geomean, `10.98×` peak on `crc32c`; `1.68×` vs Blood `@overflow(wrap)` on `churn`), **`3.07×` vs Grace 0.2.12** (`1.18×` 7-stdlib, `1.37×` geomean), **`1.52×` faster than previous TAS `0.114.514`** (`495.7 → 326.7 ms`, `-34%` total, up to `1.68×` on `churn` / `1.66×` on `heap` / `1.65×` on `sort`), **`2.03×` vs Kampfer 0.5.0** (7/8 built, `2.12×` geomean), and **`3.82×` vs C11 `-O3`** (`7.13×` 7-stdlib, `41.37×` peak). On the **7-workload Core Arena** on the same Cortex-X925 core, TAS beats **Blood 0.0.26** (`1,470.48 ms` default / `1,208.68 ms` wrap) by **`52.2×`** (`--no-pe` 1c), **`159.5×`** (`--no-pe` 10c), and **`1,815.0×`** (Micro-ELF, peak **`3,976.6×`** on `vec_churn`). Full data in [`bench/results_stdlib.json`](bench/results_stdlib.json) and audit in [`VERIFY_STDLIB.md`](VERIFY_STDLIB.md).

<details>
<summary><strong>Full 8-Workload 5-Way Stdlib Arena Table &amp; Fairness Notes</strong></summary>

| Workload | Local C11 `-O3` (ms) | Blood 0.0.26 (ms) | Grace 0.2.12\* (ms) | Kampfer 0.5.0 (ms) | **TAS `--glitchless` (ms)** | vs Blood / Grace | TAS / Blood RSS (MiB) |
| :--- | ---: | ---: | ---: | ---: | ---: | :---: | :---: |
| `crc32c` (100 MB) | 225.168 | 59.785 | 5.823 | 48.553 | **5.442** | **10.98×** / **1.07×** | `96.1` / `96.4` |
| `base64` (32 MiB) | 69.232 | 41.352 | 10.503 | *BUILD\_FAIL*† | **9.825** | **4.21×** / **1.07×** | `75.4` / `75.8` |
| `sort` (2M `i64`) | 102.251 | 26.816 | 14.325 | 29.652 | **12.050** | **2.23×** / **1.19×** | `17.5` / `16.6` |
| `mapint` (1M/1M/500k) | 37.384 | 34.894 | 30.562 | 32.931 | **16.318** | **2.14×** / **1.87×** | **`21.3`** / `30.3` |
| `heap` (1M push+pop) | 77.085 | 81.380 | 38.633 | 53.373 | **33.390** | **2.44×** / **1.16×** | `8.8` / `8.9` |
| `sha256` (64 MiB) | 360.478 | 65.471 | 37.762 | 65.238 | **37.782** *(HW tie)* | **1.73×** / `1.00×` | `64.7` / `65.2` |
| `json` (100k, 7.8 MB) | 9.970 | 14.479 | 8.688 | 7.013 | **8.898** | **1.63×** / `0.98×` | **`8.3`** / `21.1` |
| `churn` (500×1M) | 367.794 | 429.298 *(wrap 341.3)* | 858.104 | 404.965 | **202.946** | **2.12×** / **4.23×** | `9.3` / `8.9` |
| **7 Stdlib Kernels** | **881.568** | **324.177** | **146.296** | — | **123.705** | **2.62×** / **1.18×** | — |
| **All 8 Total** | **1,249.363** | **753.475** | **1,004.400** | **641.726** *(7/8 vs TAS 316.826)* | **326.651** | **2.31×** (`2.74×` GM) / **3.07×** (`1.37×` GM) | — |

<sub>\*Same-host fairness notes: All 5 contenders run interleaved in 15 ABBA rounds on identical Cortex-X925 (`--pin 15`). Blood 0.0.26 is the official Linux ARM64 release (`--release`; `churn` also measured with `@overflow(wrap)` at `341.3 ms`, TAS `1.68×` faster). Grace 0.2.12 uses the faster of `--release` vs `--release --cpu=native` per workload. `sha256` sits at Cortex-X925's ARMv8 `sha256h` latency floor (~1.78 GB/s, tie vs Grace). `json`: TAS validates full RFC 8259 + RFC 3629 UTF-8 + surrogate pairs with a sparse root index (`8.3 MiB`), whereas Blood &amp; Grace build full parsed trees/tapes (`~20–21 MiB`). `base64`: TAS strictly enforces RFC 4648 (rejecting URL-safe `-`/`_`, bad padding, and non-zero pad bits). †Kampfer 0.5.0 (`--target aarch64`) builds 7/8 (`2.03×` total / `2.12×` geomean TAS win); `base64.kf` fails upstream compilation with undefined `@kf_rt_bytes_drop`. `TAS_CC=gcc` fallback also beats Grace (`2.16×` total / `1.27×` GM).</sub>

</details>

## Architecture & CLI

<p align="center">
  <img src="assets/tas-architecture.svg" width="820" alt="TAS ver0.114.514.1 Pipeline and CLI Reference (Frames 05A–06A)">
</p>

## TA / TAS Ruleset

<p align="center">
  <img src="assets/tas-rules.svg" width="820" alt="TAS ver0.114.514.1 Official Benchmark Language TA Ruleset (Frames 07A–08A)">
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

# Run full zero-toolchain native self-host + 5/5 native test suites (40/40) under PATH=/nonexistent
make test-native

# Compile natively with zero LLVM / zero C / zero external linker (Linux ARM64)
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

# Run full 4-track supercompiler suite & Glitchless Stdlib Arena suite
make bench
make bench-stdlib
```

## Repository Layout

- [`compiler/`](compiler/) — 100% pure `.tas` self-hosted compiler (`lexer.tas`, `ast.tas`, `parser.tas`, `supercompile.tas`, `lower_mir.tas`, `mir.tas`, `mir_opt.tas`, `a64_enc.tas`, `a64_regalloc.tas`, `a64_isel.tas`, `elf_emit.tas`, `macho_emit.tas`, `main.tas`)
- [`stdlib/`](stdlib/) — Zero-libc AArch64 runtime (`rt_linux.tas`, `rt_darwin.tas`, `rt_runtime.tas`, `rt_alloc.tas`, `rt_str_io.tas`, `rt_vec_bytes.tas`, `rt_threads.tas`) and all 8 native stdlib kernels (`std_crc32c.tas`, `std_sha256.tas`, `std_base64.tas`, `std_sort.tas`, `std_map.tas`, `std_heap.tas`, `std_json.tas`)
- [`bootstrap/verify_selfhost.sh`](bootstrap/verify_selfhost.sh) — Automated `PATH=/nonexistent` 3-stage fixpoint & 40/40 native test verifier
- [`docs/`](docs/) — Technical specs ([`STAGE0_SPEC.md`](docs/STAGE0_SPEC.md), [`NATIVE_BACKEND_SPEC.md`](docs/NATIVE_BACKEND_SPEC.md), [`NATIVE_STDLIB_SPEC.md`](docs/NATIVE_STDLIB_SPEC.md)) and interactive showcase (`docs/index.html`)
- [`SPEC.md`](SPEC.md) / [`TA_RULES.md`](TA_RULES.md) / [`VERIFY.md`](VERIFY.md) / [`VERIFY_STDLIB.md`](VERIFY_STDLIB.md) — Language specification, TA ruleset, and independent verification reports
- `src/` — Self-contained C11 Stage-0 seed compiler and C11/Micro-ELF backends
- `bench/` & `tests/` — Core & stdlib benchmarks, fair C11 baselines, RFC/FIPS/adversarial/differential test suites
- `assets/` — Visual assets (`tas-hero.png`, `tas-icon.png`, `tas-strip.svg`, `tas-benchmarks.svg`, `tas-architecture.svg`, `tas-rules.svg`, `tas-stdlib.svg`)
