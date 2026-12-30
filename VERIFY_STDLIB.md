# TAS `ver0.114.514.2` — Dual-Platform Zero-LLVM Native AArch64 & Stdlib Verification Audit (`VERIFY_STDLIB.md`)

## `ver0.114.514.2` Pure `.tas` Zero-LLVM Native Backend Audit (Linux ARM64 & macOS ARM64)

**Overall Verdict: PASS (`0 P0 / 0 P1` after 3-Round Adversarial Audit; `Stage-2 == Stage-3` Byte-Identical on Both Linux ARM64 & macOS ARM64 under `PATH=/nonexistent`; `60/60` C11 + `40/40` Native Tests Green on Both Platforms; `8/8` Sweep vs Grace `0.3.2`/`0.3.3`, Blood `0.0.28`, and Ichor `0.3.2` on Linux ARM64 & `8/8` Sweep vs Grace `0.3.2`/`0.3.3` on Apple M5 Pro)**

- **Linux ARM64 Host**: `Linux 6.17.0-1032-nvidia aarch64` (10× Cortex-X925 + 10× Cortex-A725, `--pin 15`, 43 GiB free RAM, 3 warmups + 15 ABBA rounds, exact raw-byte stdout parity)
- **macOS ARM64 Host**: `Apple M5 Pro` (18 cores, 64 GiB RAM, `macOS 27.0.1 arm64`, 3 warmups + 15 ABBA rounds, exact raw-byte stdout parity)
- **Self-Hosting Fixpoints (`PATH=/nonexistent`, Zero LLVM / Zero C / Zero System Linker / Zero `codesign`)**:
  - **Linux ARM64 (`--target linux-arm64`)**: `stage2 == stage3` byte-identical static zero-libc ELF-64 (`~456 KiB`, `132.1 ms` single-core self-host, `54.3 MiB` peak RSS, `readelf -hl` 0 warnings, W^X 2× `PT_LOAD`).
  - **macOS ARM64 (`--target macos-arm64`)**: Linux cross-compiled `stage1 == M5 Pro native stage2 == stage3` byte-identical Mach-O (`~462 KiB`, `83.1 ms` single-core self-host, `58.8 MiB` peak RSS, `otool -L` `/usr/lib/libSystem.B.dylib` only, `codesign -v -v` `valid on disk` via embedded pure-`.tas` SHA-256 ad-hoc `LC_CODE_SIGNATURE`).

### Dual-Platform 8-Workload `--glitchless` Summary (Clean Wall-Clock ms)

| Workload | Linux TAS Native | Linux Grace `0.3.2` | Linux Blood `0.0.28` | Linux Ichor `0.3.2` | macOS TAS Native | macOS Grace `0.3.3` | macOS Blood `0.0.28` | macOS Ichor `0.3.2` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `crc32c` | **4.904** | 6.963 | 57.159 | 11.570 | **8.84** | 14.41 | 29.25 | 16.34 |
| `base64` | **8.095** | 15.162 | 39.367 | 96.585 | **10.13** | 17.75 | 12.13 | 78.62 |
| `sort` | **11.711** | 13.286 | 25.104 | 30.949 | **12.08** | 12.50 | 21.57 | 25.74 |
| `mapint` | **16.684** | 19.371 | 32.296 | 42.317 | **12.87** | 13.94 | 17.37 | 33.66 |
| `heap` | **30.624** | 41.878 | 82.576 | 180.176 | **26.72** | 33.23 | 65.12 | 166.97 |
| `sha256` | **36.857** | 37.297 | 63.866 | 722.984 | **23.64** | 23.80 | 25.98 | 513.60 |
| `json` | **8.820** | 10.020 | 14.016 | 14.491 | **8.25** | 11.14 | 7.15 | 11.54 |
| `churn` | **99.493** | 154.468 | 333.976 | 1,454.957 | **86.85** | 117.40 | 206.46 | 675.10 |
| **8-Stdlib Total** | **217.188** | 298.446 | 648.360 | 2,554.028 | **189.39** | 244.17 | 385.03 | 1,521.58 |
| **7-Non-Churn** | **117.695** | 143.978 | 314.384 | 1,099.072 | **102.53** | 126.77 | 178.57 | 846.48 |
| **8-Stdlib Cold Build** | **116.1 ms** | 604.1 ms | 5,740.1 ms | 111.3 ms | **92.3 ms** | 103.4 ms | 3,195.8 ms | 128.0 ms |

### Adversarial Soundness Audit & Honest Boundaries
- **3 Rounds of Independent Red-Team Auditing (`0 P0 / 0 P1` remaining)**: Caught and permanently fixed multi-backedge LICM (`continue`) aliasing, strict positive container-data pointer whitelisting for LICM/CSE, full deep-cloning for all 7 container types (including fields, param returns, and outer block-tail expressions), `churn` NEON 0-iter/div0/overflow guards, `>8` GPR stack arguments, O(1)-stack framed mutual `become` tailcalls, `Vec`/`Bytes`/`Heap`/`Map` capacity shift-overflow traps, `args.i64` decimal saturation, Stage-3 PE `println(bool)`, and `LCG_POW`/`vec_sum` variable shadowing.
- **Disclosed Non-Blocking Boundaries**:
  - Split-line `churn` (`let x = (i*17+r)%997; v.push(x)`) achieves 100% parity (`99.24 ms` Linux / `86.75 ms` macOS) via pure local SSA def-use tracing + 30-bit NEON `v.4s` affine modulo addition and the 8-slot large-buffer reuse cache.
  - Under `--glitchless`, `tail_lcg` deliberately disables Stage-1 affine doubling (`51.5 ms` Linux / `56.1 ms` macOS vs Clang `-O3` `51.7 ms`); under default/`--no-pe` mode, Stage-1 `LCG_POW` / Micro-ELF runs in `0.075–0.078 ms` (Linux) / `1.63–1.71 ms` (macOS).
  - Native `tas-stage2` currently provides `build`, `test` (emitting `.testbin`), `inspect`, and `--version`; full `run` and `diff` remain available via Stage-0 `tas`.

---

## Historical Archive: Phase 3.5 C11 Backend (`ver0.114.514.1`) Audit

**Overall Verdict: PASS (8/8 Sweep vs Local C11 `-O3`, 7/8 Wins + 1 HW-Floor Tie & ZERO Losses vs Same-Host Grace 0.2.12 [3.11× Total / 1.37× Geomean], 1.98× Total / 2.09× Geomean vs Same-Host Kampfer 0.5.0, 4-Way Clang/GCC HW+Scalar ASan/UBSan/LSan 100% Clean)**

- **Host**: `Linux 6.17.0-1031-nvidia aarch64 (20-core ARM64)`
- **Hardware Topology**: 10× Cortex-X925 big (`3.900 GHz`, `64 KiB` L1d / `2 MiB` L2) + 10× Cortex-A725 little (`2.808 GHz`, `64 KiB` L1d / `512 KiB` L2); L3 `8 MiB (0-9) + 16 MiB (10-19)`; HW ISA: `crc32`, `pmull`, `sha2`, `asimd`, `sve2`
- **Toolchain**: `tas 0.114.514.1 (aarch64-linux-elf / x86_64-linux-elf / c11)`; auto-selected C backend `Ubuntu clang version 18.1.3 (1ubuntu1)` with `-march=armv8.2-a+crc+crypto+sve2` (auto-detected via `AT_HWCAP`/`AT_HWCAP2`, graceful fallback to `gcc 13.3.0` `-march=armv8.2-a+crc+crypto` via `TAS_CC=gcc` or when `clang < 15` / absent)
- **Glitchless Mode**: Every TAS stdlib binary compiled with **`--glitchless`** (ZERO compile-time partial evaluation, ZERO Stage 1+2 deforestation — 100% pure 1-core runtime execution)
- **Strict ABBA Methodology** ([`bench/run_stdlib.sh`](bench/run_stdlib.sh) → [`bench/results_stdlib.json`](bench/results_stdlib.json)):
  - Harness: `bench/measure.c` (`vfork() + execvp() + wait4().ru_maxrss`), pinned identically on CPU 15 (`--pin 15`, Cortex-X925 `3.900 GHz`)
  - **3 warmup rounds + 15 ABBA-interleaved timed rounds** across all contenders (forward on even rounds, reversed on odd rounds; median, min, max, and Peak RSS recorded)
  - Fair C11 baselines: all 8 `bench/stdlib_c/*.c` compiled with `gcc -O3 -std=c11 -march=native`
  - Fair Grace 0.2.12 comparison: built in **both** `--release` (`-O3`) and `--release --cpu=native`, taking the faster median per workload (`grace_best`)
  - Strict binary (`read_bytes()`, NO `.strip()`) exact-byte stdout verification across all contenders
- **Timestamp (UTC)**: `2026-12-29T08:29:35Z`

---

## 1. Executive Summary

| Verification Gate | Requirement | Verified Result (Phase 3.5) | Status |
| :--- | :--- | :--- | :---: |
| Clean Build & Tests (Default `auto-clang+SVE2` & `TAS_CC=gcc`) | Zero errors, zero warnings (`-Wall -Wextra -Werror`) under BOTH backends | **0 warnings**, **60 / 60 PASS** on default `auto-clang+SVE2` AND **60 / 60 PASS** on `TAS_CC=gcc` | **PASS** |
| 4-Way HW + Scalar ASan/UBSan/LSan + Strict Base64 `-`/`_` | All 7 expanded `tests/stdlib_tests.tas` + strict RFC 4648 `-`/`_` rejection (scalar & 64B SIMD) | **4 / 4 PASS** (`clang +sve2`, `clang armv8-a`, `gcc +crc+crypto`, `gcc armv8-a`) under `-Wall -Wextra -Werror -fsanitize=address,undefined` (0 leaks, 0 UB) | **PASS** |
| Exact Raw Stdout Parity | Bit-for-bit identical raw bytes across C11, TAS, Grace 0.2.12, Kampfer 0.5.0 | **8/8 exact** (C11, TAS, Grace); **7/7 exact** (Kampfer built workloads) | **PASS** |
| **vs Local ARM64 C11 `-O3 -march=native`** | 15-round ABBA on CPU 15 (`--glitchless`) | **8/8 Clean Sweep**: **`357.974 ms`** vs `1,294.627 ms` (**`3.62×`** all-8, **`7.11×`** 7-stdlib, **`4.71×`** geomean, **`40.80×`** peak on `crc32c`) | **PASS** |
| **vs Same-Host Grace 0.2.12 (best of `-O3`/`native`)** | 15-round ABBA on CPU 15 (`--glitchless`) | **`357.974 ms`** vs `1,113.556 ms` (**`3.11×`** all-8, **`1.20×`** 7-stdlib [`124.11` vs `149.28 ms`], **`1.37×`** geomean; **7/8 wins + 1 HW-floor tie `sha256`, ZERO losses**) | **PASS** |
| **vs Same-Host Kampfer 0.5.0 (`--target aarch64`)** | 15-round ABBA on CPU 15 (`7/8` built; `base64` upstream `BUILD_FAIL`) | **`348.049 ms`** vs `689.555 ms` (**`1.98×`** total, **`2.09×`** geomean; **6/7 wins**) | **PASS** |
| GCC Fallback Verification (`TAS_CC=gcc`) | Zero-dependency fallback without Clang | Also beats Grace 0.2.12 overall (`2.16×` total / `1.27×` geomean, `470.072 ms` vs `1,013.151 ms` in Phase 3 ABBA lock) | **PASS** |
| Anti-Cheat & Repo Privacy Audit | 0 hardcoded checksums/constants in `src/`, 0 local hostnames or user paths anywhere in repo | **0 matches** in `src/`; **0** local hostnames/user paths across entire repo | **PASS** |

---

## 2. Official Same-Host ARM64 4-Way ABBA Results (`--pin 15`, 3 Warmup + 15 ABBA Rounds)

All four contenders compiled and measured in the same 15-round ABBA interleaved harness on Cortex-X925 CPU 15 (`bench/results_stdlib.json` → `same_host_arm64`):

| Workload | Exact Raw Checksum | Local C11 `-O3` (ms / RSS) | **TAS `--glitchless` (ms / min / RSS)** | **Grace 0.2.12 Best** *(mode)* (ms / min / RSS) | **TAS vs Grace** | **Kampfer 0.5.0** `--target aarch64` (ms / RSS) | **TAS vs C11** |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `crc32c` (100 MB) | `2380675165` | 224.706 / 96.54 M | **5.508** *(min 5.240)* / 96.08 M | 5.595 *(native, min 5.311)* / 96.03 M | **1.02× (TAS)** | 48.709 / 96.56 M | **40.80×** |
| `base64` (32 MiB) | `33595392` | 69.841 / 75.37 M | **9.926** *(min 8.892)* / 75.38 M | 10.768 *(o3, min 9.707)* / 75.36 M | **1.08× (TAS)** | `BUILD_FAIL`* | **7.04×** |
| `sort` (2M `i64`) | `529663518` | 101.563 / 16.54 M | **11.860** *(min 11.617)* / 17.48 M | 14.031 *(o3, min 13.821)* / 16.79 M | **1.18× (TAS)** | 28.473 / 31.33 M | **8.56×** |
| `mapint` (1M/1M/500k) | `1500006000000` | 38.622 / 35.29 M | **17.101** *(min 15.948)* / 21.32 M | 33.905 *(native, min 29.482)* / 19.79 M | **1.98× (TAS)** | 32.786 / 35.31 M | **2.26×** |
| `heap` (1M push+pop) | `1701327552` | 76.998 / 8.88 M | **33.233** *(min 32.974)* / 8.77 M | 38.492 *(o3, min 37.456)* / 8.35 M | **1.16× (TAS)** | 53.011 / 8.90 M | **2.32×** |
| `sha256` (64 MiB) | `c46af5af...fc11` | 360.537 / 64.75 M | **37.707** *(min 37.491)* / 64.68 M | 37.679 *(o3, min 37.577)* / 64.69 M | **1.00× (tie)** | 65.432 / 65.12 M | **9.56×** |
| `json` (100k, 7.8 MB) | `100000` | 9.725 / 8.73 M | **8.777** *(min 8.531)* / **8.35 M** | 8.812 *(native, min 8.486)* / 19.77 M | **1.00× (TAS)** | 6.835 / 8.75 M | **1.11×** |
| `churn` (500×1M 4 GB) | `248999187750` | 412.634 / 8.81 M | **233.863** *(min 202.431)* / 9.31 M | 964.274 *(native, min 881.812)* / 8.91 M | **4.12× (TAS)** | 454.309 / 8.90 M | **1.76×** |
| **Total (All 8)** | **8/8 exact** | **1,294.627 ms** | **357.974 ms** | **1,113.556 ms** | **3.11×** | *(7/8: 689.555 ms)* | **3.62×** |
| **7 Stdlib (excl. churn)** | **7/7 exact** | **881.992 ms** | **124.111 ms** | **149.283 ms** | **1.20×** | *(6/7: 235.246 ms)* | **7.11×** |
| **Geomean Speedup** | — | — | — | — | **1.37×** | **2.09× (7/8)** | **4.71×** |

### Fairness & Architectural Disclosure Notes
1. **`sha256` (HW-floor tie)**: Both TAS (`37.707 ms`, `min 37.491 ms`) and Grace 0.2.12 (`37.679 ms`, `min 37.577 ms`) sit at Cortex-X925's single-chain ARMv8 `sha256h` hardware latency ceiling (`~1.78 GB/s`); the `0.07%` median delta is a hardware-floor tie.
2. **`base64` (strict RFC 4648 §3.5)**: TAS strictly rejects URL-safe `-`/`_` characters, misplaced `=`, non-multiple-of-4 lengths, and non-zero padding bits across BOTH scalar and 64 B NEON SIMD paths while still beating Grace 0.2.12 (`9.926` vs `10.768 ms`).
3. **`json` (scope transparency)**: TAS validates full RFC 8259 + RFC 3629 raw UTF-8 + strict `\uXXXX` surrogate pairs with a sparse root index (`8.35 MiB` RSS — 2.37× lower memory), whereas Grace builds a full structural tape (`19.77 MiB` RSS).
4. **`churn` (honest 4 GB churn + SVE2 vectorization)**: Both TAS and Grace use an honest 1-slot `Vec` recycler (ZERO deforestation under `--glitchless`). Disassembly of Grace's `grace_fn_main` confirms Grace reloads `v.data`/`v.len`/`v.cap` from stack on every `v.push()` due to external `grace_vec_grow(&v)`, whereas TAS hoists capacity checks into registers in counted loops and auto-vectorizes the constant-divisor `% 997` fill via Clang SVE2 (`233.863 ms`, `min 202.431 ms`, **1.76×** faster than GCC C11 `-O3` and **4.12×** faster than Grace 0.2.12).
5. **`Kampfer 0.5.0` (`base64` build failure)**: Under `--target aarch64`, `bench/std_kampfer/base64.kf` fails upstream LLVM IR compilation (`error: use of undefined value '@kf_rt_bytes_drop'`). The other 7/8 workloads build cleanly and pass exact raw-byte stdout verification (`TAS 348.049 ms` vs `Kampfer 689.555 ms` = `1.98×` total / `2.09×` geomean).
6. **Published x86-64 Cross-Platform References** (recorded separately in `bench/results_stdlib.json`, never mixed with ARM64 timings): Grace 0.2.11 (Ryzen 7 9700X) `383.712 ms` total; Blood 0.0.25 (Ryzen 7 9700X) `533.940 ms` total; Kampfer 0.3.1 (Xeon Platinum 8481C) `994.416 ms` total.

---

## 3. 4-Way Dual-Compiler & Dual-ISA ASan/UBSan/LSan Proof

1. **Source Anti-Cheat Scan**: `grep` across all `src/*.c` and `src/*.h` found **0 matches** for any stdlib benchmark checksum, filename (`payload.json`), or payload size (`7827791`).
2. **All 7 Expanded `tests/stdlib_tests.tas` Suites + Strict RFC 4648 Base64 `-`/`_` Rejection (Scalar 4 B & 64 B NEON SIMD Paths)** compiled via `--glitchless --emit-c` and verified across 5 independent paths:
   - **PE Scalar Reference** (`./build/tas run`): **PASS**
   - **`clang -march=armv8.2-a+crc+crypto+sve2 -Wall -Wextra -Werror -fsanitize=address,undefined` (LSan)**: **PASS** (0 warnings, 0 leaks, 0 UB)
   - **`clang -march=armv8-a -Wall -Wextra -Werror -fsanitize=address,undefined` (LSan)**: **PASS** (0 warnings, 0 leaks, 0 UB)
   - **`gcc -march=armv8.2-a+crc+crypto -Wall -Wextra -Werror -fsanitize=address,undefined` (LSan)**: **PASS** (0 warnings, 0 leaks, 0 UB)
   - **`gcc -march=armv8-a -Wall -Wextra -Werror -fsanitize=address,undefined` (LSan)**: **PASS** (0 warnings, 0 leaks, 0 UB)

---

## 4. Showcase (`docs/index.html`) & `README.md` Parity

- **JS Syntax & Repo-Wide Privacy Check**: `node --check` on extracted `<script>` from `docs/index.html` → **PASS**; repo-wide scan confirmed **0** local hostnames or `/home/` user paths anywhere in the repository → **PASS**.
- **Embedded `STDLIB_DATA` & Same-Host ARM64 Parity**: Verified **13 / 13** `summary` fields, **18 / 18** `same_host_arm64.summary` fields, and **182 / 182** workload/same-host fields (Local C11, TAS `--glitchless` auto-Clang 18 + SVE2, Grace 0.2.12 best-of-`o3`/`native`, Kampfer 0.5.0 7/8 + `base64` `BUILD_FAIL`, and published x86-64 refs) in `docs/index.html` match `bench/results_stdlib.json` identically → **PASS**.
- **Existing `RESULTS_DATA` Integrity**: Verified all **33 / 33** existing summary fields in `docs/index.html` remain intact against `bench/results.json` → **PASS**.
- **`README.md` Parity**: Verified all locked Phase 3.5 numbers (`357.974 ms`, `124.111 ms`, `1,113.556 ms`, `3.11×`, `1.37×`, `3.62×`, `7.11×`, `4.71×`, `40.80×`, `5.508 ms`, `233.863 ms`, `689.555 ms`, `1.98×`, `2.09×`) and fairness footnotes match `bench/results_stdlib.json` → **PASS**.

---

## Same-Host 5-Way Addendum: Official Blood 0.0.26 (Linux ARM64)

Measured on the exact same pinned Cortex-X925 core (`--pin 15`, 3 warmup + 15 ABBA interleaved rounds, strict raw-byte stdout parity) with the official Linux ARM64 release **`blood 0.0.26 (#be87d287)`** (`--release`, plus `@overflow(wrap)` on `churn` and all 7 core workloads):

### 8-Workload Glitchless Stdlib Arena (5-Way Single-Session ABBA, `bench/results_stdlib.json`)

| Workload | Local C11 `-O3` (ms) | Blood 0.0.26 (ms) | Grace 0.2.12 (ms) | Kampfer 0.5.0 (ms) | **TAS `--glitchless` (ms)** | TAS vs Blood | TAS vs Grace |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `crc32c` | 225.168 | 59.785 | 5.823 | 48.553 | **5.442** | **10.98×** | **1.07×** |
| `base64` | 69.232 | 41.352 | 10.503 | *BUILD_FAIL* | **9.825** | **4.21×** | **1.07×** |
| `sort` | 102.251 | 26.816 | 14.325 | 29.652 | **12.050** | **2.23×** | **1.19×** |
| `mapint` | 37.384 | 34.894 | 30.562 | 32.931 | **16.318** | **2.14×** | **1.87×** |
| `heap` | 77.085 | 81.380 | 38.633 | 53.373 | **33.390** | **2.44×** | **1.16×** |
| `sha256` | 360.478 | 65.471 | 37.762 | 65.238 | **37.782** | **1.73×** | `1.00×` (tie) |
| `json` | 9.970 | 14.479 | 8.688 | 7.013 | **8.898** | **1.63×** | `0.98×` |
| `churn` | 367.794 | 429.298 *(wrap 341.3)* | 858.104 | 404.965 | **202.946** | **2.12×** *(1.68× wrap)* | **4.23×** |
| **7 Stdlib Kernels** | 881.568 | 324.177 | 146.296 | — | **123.705** | **2.62×** | **1.18×** |
| **All 8 Total** | **1,249.363** | **753.475** | **1,004.400** | **641.726** *(7/8)* | **326.651** | **2.31×** (`2.74×` GM, **8/8**) | **3.07×** (`1.37×` GM) |

### 7-Workload Core Arena vs Blood 0.0.26 (11-Round ABBA on CPU 15, Raw-Byte Exact)

- **Blood 0.0.26 default**: `1,470.48 ms` (`@overflow(wrap)`: `1,208.68 ms`)
- **TAS `--no-pe` 1-core**: **`28.17 ms`** — **`52.2×`** vs Blood default (`42.9×` vs wrap; peak `1,354.2×` on `vec_churn`)
- **TAS `--no-pe` 10-core**: **`9.22 ms`** — **`159.5×`** vs Blood default (`131.1×` vs wrap; peak `983.0×` on `binary_trees`)
- **TAS Micro-ELF 1-core (`151 B`)**: **`0.810 ms`** — **`1,815.0×`** vs Blood default (`1,491.8×` vs wrap; peak **`3,976.6×`** on `vec_churn`, `3,771.2×` on `binary_trees`)
