<p align="center">
  <img src="assets/tas-hero.png" width="720" alt="TAS ver0.114.514.3">
</p>

<h1 align="center">
  <img src="assets/tas-icon.png" width="36" height="36" align="absmiddle" alt="TAS">
  TAS <code>v8.114.514</code>
</h1>

<p align="center">
  <strong>Zero-overhead is too slow. Skip the frames.</strong><br>
  100% Pure <code>.tas</code> Self-Hosted Zero-LLVM Native AArch64 · Fast Incremental <code>--dev</code> · <code>std.simd</code> &amp; <code>VecU32</code> · Linux ELF-64 &amp; Self-Signed macOS Mach-O
</p>

<p align="center">
  <img src="assets/tas-strip.svg" width="640" alt="Pure .tas · 2.60x Blood Linux · 2.19x Blood M5 Pro · 125ms Self-Host · 547 KiB">
</p>

<p align="center">
  <a href="#1717-arena--power-unit-100-blood-0028">17/17 Arena</a> ·
  <a href="#quick-start">Quick Start</a> ·
  <a href="https://tas.monouma.com">Interactive Showcase</a> ·
  <a href="https://github.com/321sssrt-bit/tas/releases/latest">Releases</a> ·
  <a href="SPEC.md">Spec</a> ·
  <a href="VERIFY_STDLIB.md">Audit Report</a>
</p>

---

**TAS `v8.114.514`** compiles directly from pure `.tas` to native AArch64 machine code with **zero LLVM, zero C runtime, and zero external linker or `codesign`** — emitting static Linux ELF-64 and self-signed macOS Mach-O binaries from a single `694 KiB` (`710,702 B`) self-hosted compiler (`Stage-2 == Stage-3` byte-identical fixpoint under `PATH=/nonexistent`).

### What's New in `v8.114.514`
- **Fast Incremental Dev Loop (`--dev`, `tas test --dev`)**: Single-binary app + test dispatch (`--test` / `TAS_RUN_TESTS=1`), lazy stdlib parsing/typechecking, zero-allocation lexer views, and atomic PID-safe function-slice incremental cache (`cold == warm == --no-cache` byte-identical, cutting 11-round CompilerBench dev loops ~`6.9×`).
- **AArch64 Codegen & MIR Optimizer**: Inline `str.byte_at` / `Bytes.push` / `Vec.pop`, multi-block small-function inlining + dead private function stripping, 3–5 way branchless `CSEL` `match` lowering, 4×4 NEON `f64x2` matmul microkernel with runtime non-alias guards, ≤32 B small-struct/small-array SROA, extended `while`/reverse/bitmask bounds-check elimination, zero-register `ALLOCA` `[x29, #off]` addressing, and `UBFX`/`SBFX`/range-compare fusion.
- **High-Throughput Zero-Libc Stdlib**: Bounds-checked compact 32-bit containers (`VecU32` / `VecI32`), safe `std.simd` (`u8x16`/`u32x4` & bulk `Bytes` ops), stable counting sort (`std.sort.counting_u32_*`), `BucketQueue` (Dial's ring queue), single-probe `std.map.add` & zero-allocation slot cursors, 4 KiB BSS buffered `stdin` (`read_line_bytes` ~`69×` faster), 16 KiB initial string slab, and hardware-tuned `std.bigint` ($10^9$ base + `umulh` + Karatsuba), `std.regex` (NEON Glushkov prefilter + compact DFA), `std.json`, `std.csv`, and `std.sha256`.
- **Verified Soundness**: Full C11 + 11 native test suites + 100+ bounds/invariant traps + ASan/UBSan + adversarial multi-model reviews (`Carbon` & `Astra`, all P0/P1 findings closed with regressions).

## 17/17 Arena — Power Unit: `1.00× Blood 0.0.28`

<p align="center">
  <img src="assets/tas-stdlib.svg" width="820" alt="TAS ver0.114.514.3 Dual-Platform 17/17 Arena vs Blood 0.0.28, Grace 0.3.6 &amp; Ichor 0.4.1">
</p>

Measured across **17 identical workloads** (**8 Stdlib** `15× ABBA` under `--glitchless` + **9 Codegen** `9× ABBA`, strict checksum parity) on **Apple M5 Pro (macOS arm64)** and **Linux 6.17 ARM64 (Cortex-X925 `--pin 15`)**, using LLVM-backed **Blood `0.0.28`** (`1.00× Blood`) as the baseline power unit alongside zero-LLVM **Grace `0.3.6`** and **Ichor `0.4.1`**.

### Dual-Platform Summary

| Platform &amp; Track | **TAS `0.114.514.3`** | Blood `0.0.28` *(LLVM)* | Grace `0.3.6` | Ichor `0.4.1` | Power Unit (`× Blood`) | vs Grace / Ichor |
| :--- | ---: | ---: | ---: | ---: | :---: | :---: |
| **Apple M5 Pro — All 17** | **`947.6 ms`** | 1,962.5 ms | 1,162.1 ms | 4,022.0 ms | **`2.19× Blood`** *(`13/17`)* | `1.30×` (`16/17`) / `3.04×` (`17/17`) |
| **Apple M5 Pro — 8 Stdlib** | **`215.4 ms`** | 385.0 ms | 277.8 ms | 1,554.8 ms | **`1.37× Blood`** *(`1.79×` tot)* | `1.29×` (`8/8`) / `3.86×` (`8/8`) |
| **Apple M5 Pro — 9 Codegen** | **`732.1 ms`** | 1,577.4 ms | 884.3 ms | 2,467.2 ms | **`3.34× Blood`** *(`9/9` sweep)* | `1.30×` (`8/9`) / `2.46×` (`9/9`) |
| **Linux X925 — All 17** | **`2,805.5 ms`** | 2,499.4 ms | 2,889.3 ms | 7,637.8 ms | **`2.60× Blood`** *(`14/17`)* | `1.31×` (`12/17`+2t) / `3.56×` (`17/17`) |
| **Linux X925 — 8 Stdlib** | **`251.4 ms`** | 648.4 ms | 337.2 ms | 2,730.3 ms | **`2.47× Blood`** *(`8/8` sweep)* | `1.29×` (`7/8`) / `4.81×` (`8/8`) |
| **Linux X925 — 9 Codegen** | **2,554.1 ms** | 1,851.1 ms | 2,552.1 ms | 4,907.6 ms | **`2.73× Blood`** *(`6/9`)* | `1.33×` / `2.72×` (`9/9`) |
| **Single-Core Self-Host** | **`125.2 / 192.9 ms`** | N/A *(LLVM)* | 795.9 / 3,123.5 ms | 342.9 / 600.7 ms | **Zero-Toolchain** | `6.4–16.2×` Gr / `2.7–3.1×` Ich |
| **Linux 17× Cold Build** | **`298.4 ms`** | 8,438.7 ms | 266.3 ms | 309.5 ms | **`28.3× Blood`** | `0.89×` Gr / `1.04×` Ich |
| **Compiler Binary Size** | **`547 / 565 KiB`** | 45.7 / 43.2 MiB | 7.13 / 7.06 MiB | 964 / 953 KiB | **`85× / 78× < Blood`** | `13× <` Gr / `1.7× <` Ich |

<sub>Geomean speedups shown in `× Blood` / `× Grace` / `× Ichor`. On Linux X925 `sum_proved` (800 MB zero-page fill), zero-libc `mmap` page faults dominate TAS/Grace/Ichor (~1.6–1.9 s) vs Blood's glibc THP `malloc` (364 ms); on Apple M5 Pro TAS beats Blood `1.96×` (`53.8 vs 105.4 ms`).</sub>

<details>
<summary><strong>Full 17-Workload Dual-Platform Table (Apple M5 Pro &amp; Linux Cortex-X925, in ms &amp; <code>× Blood</code>)</strong></summary>

| Track | Workload | M5 TAS | M5 Blood | M5 `× Bld` | M5 Grace | M5 Ichor | X925 TAS | X925 Blood | X925 `× Bld` | X925 Grace | X925 Ichor |
| :--- | :--- | ---: | ---: | :---: | ---: | ---: | ---: | ---: | :---: | ---: | ---: |
| Stdlib | `crc32c` | **10.14** | 29.25 | **`2.88×`** | 16.54 | 16.13 | **6.24** | 57.16 | **`9.17×`** | 7.48 | 13.10 |
| Stdlib | `base64` | 12.89 | **12.13** | `0.94×` | 20.94 | 80.00 | **9.95** | 39.37 | **`3.96×`** | 18.89 | 99.88 |
| Stdlib | `sort` | **14.33** | 21.57 | **`1.51×`** | 14.79 | 27.31 | **13.76** | 25.10 | **`1.83×`** | 15.86 | 33.50 |
| Stdlib | `mapint` | 19.20 | **17.37** | `0.90×` | 23.51 | 47.05 | **20.23** | 32.30 | **`1.60×`** | 23.28 | 53.21 |
| Stdlib | `heap` | **33.68** | 65.12 | **`1.93×`** | 42.05 | 190.11 | **32.20** | 82.58 | **`2.56×`** | 44.45 | 195.66 |
| Stdlib | `sha256` | 26.09 | **25.98** | `1.00×` | 26.70 | 516.39 | 53.75 | 63.87 | **`1.19×`** | **52.45** | 740.43 |
| Stdlib | `json` | 9.70 | **7.15** | `0.74×` | 12.60 | 12.48 | **10.22** | 14.02 | **`1.37×`** | 12.76 | 17.14 |
| Stdlib | `churn` | **89.40** | 206.46 | **`2.31×`** | 120.68 | 665.30 | **105.06** | 333.98 | **`3.18×`** | 162.00 | 1,577.35 |
| Codegen | `collatz` | **99.32** | 156.20 | **`1.57×`** | 130.37 | 181.51 | **73.51** | 128.10 | **`1.74×`** | 116.77 | 206.20 |
| Codegen | `sieve_50m` | **153.59** | 154.00 | **`1.00×`** | 156.68 | 187.10 | 274.52 | **161.66** | `0.59×` | 270.84 | 311.66 |
| Codegen | `quicksort` | **106.44** | 113.80 | **`1.07×`** | 107.28 | 218.33 | 105.39 | **101.46** | `0.96×` | 114.48 | 276.62 |
| Codegen | `vec_sum` | **2.67** | 124.88 | **`46.8×`** | 3.55 | 3.85 | **1.60** | 146.49 | **`91.5×`** | 6.37 | 6.49 |
| Codegen | `tail_lcg` | 3.12 | 56.95 | **`18.3×`** | **2.90** | 3.27 | 0.86 | 51.71 | **`60.3×`** | **0.85** | 1.17 |
| Codegen | `nbody` | **143.57** | 164.19 | **`1.14×`** | 147.11 | 221.17 | 167.21 | 176.50 | **`1.06×`** | **166.79** | 302.20 |
| Codegen | `spectral_norm` | **27.68** | 104.84 | **`3.79×`** | 95.44 | 299.82 | **49.13** | 86.02 | **`1.75×`** | 93.96 | 502.16 |
| Codegen | `mandelbrot` | **141.98** | 597.20 | **`4.21×`** | 142.47 | 1,166.38 | **163.47** | 635.11 | **`3.89×`** | 177.26 | 1,431.76 |
| Codegen | `sum_proved` | **53.76** | 105.38 | **`1.96×`** | 98.48 | 185.78 | 1,718.39 | **364.02** | `0.21×` | 1,604.82 | 1,869.33 |

</details>

## Quick Start

Download a prebuilt zero-dependency binary from [**Releases**](https://github.com/321sssrt-bit/tas/releases/latest), or bootstrap from source (only `gcc` + `make` needed for the Stage-0 seed):

```bash
# Bootstrap Stage-0 -> pure .tas Stage-2 == Stage-3 fixpoint & run 47/47 native tests (PATH=/nonexistent)
make && make test-native

# Compile natively with zero LLVM / zero C / zero linker (Linux ARM64)
PATH=/nonexistent ./build/tas-stage2 build bench/tas_codegen/spectral_norm.tas -o /tmp/sn && /tmp/sn
PATH=/nonexistent ./build/tas-stage2 build --glitchless bench/tas_stdlib/crc32c.tas -o /tmp/crc32c && /tmp/crc32c

# Fast incremental dev loop (single binary + --test dispatch & atomic function-slice cache)
PATH=/nonexistent ./build/tas-stage2 build --dev main.tas --test-file tests/all_test.tas -o /tmp/app
PATH=/nonexistent ./build/tas-stage2 test --dev main.tas --test-file tests/all_test.tas -o /tmp/app

# Cross-compile a self-signed macOS ARM64 Mach-O binary from Linux (zero codesign / zero Xcode)
PATH=/nonexistent ./build/tas-stage2 build compiler/main.tas --target macos-arm64 -o /tmp/tas-macos
```

## Repository Layout

- [`compiler/`](compiler/) — Pure `.tas` self-hosted compiler (lexer, SOA AST, supercompiler, atomic L2 incremental cache, SSA MIR + opts, AArch64 `i64`/`f64`/NEON codegen, ELF-64 &amp; signed Mach-O emitters)
- [`stdlib/`](stdlib/) — Zero-libc Linux/macOS syscall runtime + native stdlib (`VecU32`/`VecI32`, `std.simd`, `std.sort`, `std.heap`/`BucketQueue`, `std.map`, `std.bigint`, `std.regex`, `std.json`, `std.csv`, `std.sha256`, `std.crc32c`, `std.base64`, buffered `std.io`)
- [`bootstrap/`](bootstrap/) — `PATH=/nonexistent` 3-stage fixpoint &amp; 47/47 native test verifier
- [`src/`](src/) — Portable C11 Stage-0 bootstrap seed (`make test`: 60/60 + 4 + ASan/UBSan)
- [`bench/`](bench/) &amp; [`tests/`](tests/) — 17-workload benchmark suites &amp; RFC/FIPS/IEEE-754/adversarial test suites
- [`docs/`](docs/) — Interactive showcase ([tas.monouma.com](https://tas.monouma.com)) &amp; backend specs · [`SPEC.md`](SPEC.md) · [`TA_RULES.md`](TA_RULES.md) · [`VERIFY_STDLIB.md`](VERIFY_STDLIB.md) · [`VERIFY.md`](VERIFY.md)
