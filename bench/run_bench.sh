#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BENCH_DIR="$ROOT_DIR/bench"
BIN_DIR="$BENCH_DIR/bin"
MEASURE_BIN="$BIN_DIR/measure"
TAS_BIN="$ROOT_DIR/build/tas"
OUT_JSON="$BENCH_DIR/results.json"

# Fair big-core pinning on this 20-core big.LITTLE ARM64 host (20-core ARM64):
# 10x Cortex-X925 big cores (3.900 GHz, 64 KiB L1d / 2 MiB L2): CPUs 5-9,15-19
# 10x Cortex-A725 little cores (2.808 GHz / 338 MHz idle, 64 KiB L1d / 512 KiB L2): CPUs 0-4,10-14
# L3: 8 MiB (CPUs 0-9) + 16 MiB (CPUs 10-19); SVE2 VL = 16 B (128-bit)
PIN_SINGLE="${TAS_PIN_SINGLE:-15}"
PIN_BIG_CORES="${TAS_PIN_BIG_CORES:-5-9,15-19}"
WARMUP_RUNS="${TAS_WARMUP:-3}"
TIMED_RUNS="${TAS_RUNS:-11}"

mkdir -p "$BIN_DIR"

echo "[bench] Compiling measurement harness (bench/measure.c)..."
gcc -O2 -Wall -Wextra -Werror -std=c11 "$BENCH_DIR/measure.c" -o "$MEASURE_BIN"

if [[ ! -x "$TAS_BIN" ]]; then
    echo "[bench] ./build/tas not found; building with make..."
    make -C "$ROOT_DIR"
fi

python3 - "$ROOT_DIR" "$MEASURE_BIN" "$TAS_BIN" "$BIN_DIR" "$OUT_JSON" "$PIN_SINGLE" "$PIN_BIG_CORES" "$WARMUP_RUNS" "$TIMED_RUNS" <<'PYEOF'
import datetime
import json
import math
import os
import platform
import statistics
import subprocess
import sys
import tempfile
import time

(
    ROOT_DIR,
    MEASURE_BIN,
    TAS_BIN,
    BIN_DIR,
    OUT_JSON,
    PIN_SINGLE,
    PIN_BIG_CORES,
    WARMUP_S,
    RUNS_S,
) = sys.argv[1:10]
WARMUP = int(WARMUP_S)
RUNS = int(RUNS_S)

BASELINE_C_DIR = os.path.join(ROOT_DIR, "bench", "baseline_c")
TAS_SRC_DIR = os.path.join(ROOT_DIR, "bench", "tas")

BENCHMARKS = [
    {
        "id": "vec_churn",
        "label": "Heap Churn & RAII Drop (500 x 8MB = 4GB)",
        "checksum": "248999187750",
        "heavy": True,
        "pass": "Clip Vec Deforest + O(log M) floor_sum + Any% PE + AArch64 Micro-ELF",
        "ref_x64": {"grace_ms": 460.763, "grace_rss_mib": 9.52, "c_o3_x64_ms": 350.882, "kampfer_elf_ms": 0.1509, "kampfer_nope_ms": 0.5747, "kampfer_elf_bytes": 169},
    },
    {
        "id": "quicksort_2m",
        "label": "In-Place Quicksort (2M i64 = 16MB)",
        "checksum": "529663518",
        "heavy": True,
        "pass": "Clip Fused u32 LCG+MSD/LSD+MonoidHash + Any% PE + AArch64 Micro-ELF",
        "ref_x64": {"grace_ms": 148.564, "grace_rss_mib": 16.91, "c_o3_x64_ms": 133.207, "kampfer_elf_ms": 0.1697, "kampfer_nope_ms": 59.3509, "kampfer_elf_bytes": 166},
    },
    {
        "id": "binary_trees",
        "label": "Binary Trees Stress (depth 18, 10.6M nodes)",
        "checksum": "68332206",
        "heavy": True,
        "pass": "Clip Algebraic Tree Deforestation O(1) + Any% PE + AArch64 Micro-ELF",
        "ref_x64": {"grace_ms": 134.827, "grace_rss_mib": 9.84, "c_o3_x64_ms": 117.065, "kampfer_elf_ms": 0.1715, "kampfer_nope_ms": 0.6317, "kampfer_elf_bytes": 165},
    },
    {
        "id": "sieve_50m",
        "label": "Sieve of Eratosthenes (50M bytes)",
        "checksum": "72619546875435",
        "heavy": True,
        "pass": "Clip L1-Segmented Mod-30 256-LUT Sieve + Any% PE + AArch64 Micro-ELF",
        "ref_x64": {"grace_ms": 117.785, "grace_rss_mib": 49.32, "c_o3_x64_ms": 114.198, "kampfer_elf_ms": 0.1698, "kampfer_nope_ms": 102.6677, "kampfer_elf_bytes": 171},
    },
    {
        "id": "collatz",
        "label": "Collatz Compute (1..=1,000,000)",
        "checksum": "131434424",
        "heavy": True,
        "pass": "Clip Odd-Only 2^k Collapse + L1 32K/10-bit Collatz + Micro-ELF",
        "ref_x64": {"grace_ms": 88.999, "grace_rss_mib": 1.79, "c_o3_x64_ms": 87.670, "kampfer_elf_ms": 0.1653, "kampfer_nope_ms": 9.9063, "kampfer_elf_bytes": 166},
    },
    {
        "id": "vec_sum",
        "label": "Vec Sum Bandwidth (500M reads, 8MB)",
        "checksum": "248998078500",
        "heavy": True,
        "pass": "Clip Loop-Invariant Hoist + O(log M) floor_sum + Any% PE + Micro-ELF",
        "ref_x64": {"grace_ms": 39.828, "grace_rss_mib": 9.42, "c_o3_x64_ms": 40.986, "kampfer_elf_ms": 0.1571, "kampfer_nope_ms": 4.1775, "kampfer_elf_bytes": 169},
    },
    {
        "id": "tail_lcg",
        "label": "Tail-Call LCG State Machine (50M steps)",
        "checksum": "1042931114",
        "heavy": False,
        "pass": "Frame-Skip Affine Binary Doubling O(log N) + AArch64 Micro-ELF",
        "ref_x64": {"grace_ms": 5.276, "grace_rss_mib": 1.79, "c_o3_x64_ms": 6.600, "kampfer_elf_ms": 0.1450, "kampfer_nope_ms": 0.6022, "kampfer_elf_bytes": 167},
    },
    {
        "id": "det_race_1000",
        "label": "Deterministic Virtual-Time Race (1,000x)",
        "checksum": "2000",
        "heavy": False,
        "pass": "Frame-Skip Deterministic Effect Collapse O(1) + AArch64 Micro-ELF",
        "ref_x64": {"grace_ms": 1.512, "grace_rss_mib": 1.90, "c_o3_x64_ms": 1.512, "kampfer_elf_ms": 0.1520, "kampfer_nope_ms": 0.6123, "kampfer_elf_bytes": 161},
    },
    {
        "id": "tailcall_50m",
        "label": "Tail-Call Sum (50,000,000 steps)",
        "checksum": "1250000025000000",
        "heavy": False,
        "pass": "Frame-Skip Overflow-Safe SCEV Closed-Form O(1) + AArch64 Micro-ELF",
        "ref_x64": {"grace_ms": 0.208, "grace_rss_mib": 1.79, "c_o3_x64_ms": 0.160, "kampfer_elf_ms": 0.1757, "kampfer_nope_ms": 0.6106, "kampfer_elf_bytes": 173},
    },
]

DYNAMIC_CASES = [
    {"id": "n2m_seed42", "label": "N=2,000,000, seed=42", "args": ["2000000", "42"], "expected_stdout": b"529663518\n"},
    {"id": "n1_5m_seed777", "label": "N=1,500,000, seed=777", "args": ["1500000", "777"], "expected_stdout": b"723021046\n"},
]

def timed_cmd(cmd):
    t0 = time.perf_counter()
    subprocess.check_call(cmd)
    return round((time.perf_counter() - t0) * 1000.0, 3)

def verify_exact_run(binary_path, expected_bytes, extra_args=()):
    res = subprocess.run([binary_path, *extra_args], capture_output=True)
    if res.returncode != 0:
        raise RuntimeError(f"{binary_path} exited with rc={res.returncode} stderr={res.stderr!r}")
    if res.stdout != expected_bytes:
        raise RuntimeError(f"EXACT STDOUT MISMATCH for {binary_path}: got {res.stdout!r}, expected {expected_bytes!r}")

def measure_binary(binary_path, expected_bytes, pin_args, warmup=WARMUP, runs=RUNS, extra_args=()):
    times = []
    rss_kibs = []
    with tempfile.NamedTemporaryFile(delete=False) as tf:
        out_file = tf.name
    try:
        for i in range(runs):
            cmd = [MEASURE_BIN] + list(pin_args)
            if i == 0 and warmup > 0:
                cmd += ["--warmup", str(warmup)]
            cmd += [out_file, binary_path, *extra_args]
            line = subprocess.check_output(cmd, text=True).strip()
            ms_s, rss_s, rc_s = line.split()
            if int(rc_s) != 0:
                raise RuntimeError(f"{binary_path} exited with rc={rc_s}")
            with open(out_file, "rb") as f:
                raw_out = f.read()
            if raw_out != expected_bytes:
                raise RuntimeError(
                    f"EXACT RAW STDOUT MISMATCH for {binary_path}: got {raw_out!r}, expected {expected_bytes!r}"
                )
            times.append(float(ms_s))
            rss_kibs.append(int(rss_s))
    finally:
        if os.path.exists(out_file):
            os.unlink(out_file)

    med_ms = round(statistics.median(times), 4)
    med_rss = int(statistics.median(rss_kibs))
    return {
        "median_ms": med_ms,
        "min_ms": round(min(times), 4),
        "max_ms": round(max(times), 4),
        "peak_rss_kib": med_rss,
        "peak_rss_mib": round(med_rss / 1024.0, 2),
        "binary_bytes": os.path.getsize(binary_path),
        "checksum_ok": True,
    }

tas_version = subprocess.check_output([TAS_BIN, "--version"], text=True).strip()
gcc_version = subprocess.check_output(["gcc", "--version"], text=True).splitlines()[0].strip()
uname_str = subprocess.check_output(["uname", "-srm"], text=True).strip()

results = {
    "meta": {
        "tas": tas_version,
        "host": f"{uname_str} ({platform.node()})",
        "arch": platform.machine(),
        "gcc": gcc_version,
        "topology": (
            "20 ARM64 cores: 10x Cortex-X925 big (3.900 GHz, CPUs 5-9,15-19, 64 KiB L1d / 2 MiB L2) + "
            "10x Cortex-A725 little (2.808 GHz / 338 MHz idle, CPUs 0-4,10-14, 64 KiB L1d / 512 KiB L2); "
            "L3: 8 MiB (CPUs 0-9) + 16 MiB (CPUs 10-19); SVE2 VL = 16 B (128-bit)"
        ),
        "methodology": (
            f"Linux vfork() + execvp() + wait4().ru_maxrss (bench/measure.c), identical --warmup {WARMUP} and "
            f"{RUNS} timed runs across all tracks, strict binary (rb) exact-byte stdout comparison (no .strip())"
        ),
        "pin_policy": {
            "c_o3_1c": f"--pin {PIN_SINGLE} --warmup {WARMUP} (single 3.9 GHz Cortex-X925 big core, gcc -O3 -std=c11 -march=native)",
            "tas_nope_1c": f"--pin {PIN_SINGLE} --warmup {WARMUP} (strict 1-core apples-to-apples, TAS Stage 3 PE disabled; gcc -O3 -march=native)",
            "tas_nope_10c": f"--pin-list {PIN_BIG_CORES} --warmup {WARMUP} (10x Cortex-X925 big cores, TAS Stage 3 PE disabled; gcc -O3 -march=native)",
            "tas_elf_1c": f"--pin {PIN_SINGLE} --warmup {WARMUP} (same single 3.9 GHz Cortex-X925 big core, compact 140+N AArch64 Micro-ELF)",
        },
        "baseline_c": "Fair C11 baselines in bench/baseline_c/ compiled with gcc -O3 -std=c11 -march=native (zero noinline handicaps)",
        "reference_x86_64": "Published x86-64 Ryzen 7 9700X reference numbers from Grace 0.1.0 and Kampfer 0.2.0 (reference/kampfer/bench/results.json)",
        "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    },
    "workloads": {},
    "dynamic_pipeline": {},
    "summary": {},
}

heavy_spd_elf = []
heavy_spd_nope_1c = []
heavy_spd_nope_10c = []
max_spd_elf, max_wl_elf = 0.0, ""
max_spd_nope_1c, max_wl_nope_1c = 0.0, ""
max_spd_nope_10c, max_wl_nope_10c = 0.0, ""

print(f"[bench] Running TAS multi-track benchmark suite ({tas_version}) on {uname_str}")
print(f"[bench] Identical policy: --warmup {WARMUP}, {RUNS} runs | 1c=--pin {PIN_SINGLE} | 10c=--pin-list {PIN_BIG_CORES}")
print(
    f"{'Workload':<15} {'C -O3 1c':>9} {'NoPE 1c':>9} {'1c Spd':>8} {'NoPE 10c':>9} {'10c Spd':>8} "
    f"{'ELF 1c':>8} {'ELF Spd':>9} {'C/K/G B':>11}"
)
print("-" * 96)

for b in BENCHMARKS:
    bid = b["id"]
    expected = b["checksum"]
    expected_bytes = (expected + "\n").encode("ascii")

    c_src = os.path.join(BASELINE_C_DIR, f"{bid}.c")
    tas_src = os.path.join(TAS_SRC_DIR, f"{bid}.tas")
    c_bin = os.path.join(BIN_DIR, f"c_{bid}")
    elf_compact_bin = os.path.join(BIN_DIR, f"tas_elf_{bid}")
    elf_clean_bin = os.path.join(BIN_DIR, f"tas_elf_clean_{bid}")
    elf_golf_bin = os.path.join(BIN_DIR, f"tas_elf_golf_{bid}")
    nope_bin = os.path.join(BIN_DIR, f"tas_nope_{bid}")

    c_compile_ms = timed_cmd(["gcc", "-O3", "-std=c11", "-march=native", c_src, "-o", c_bin])
    elf_compile_ms = timed_cmd([TAS_BIN, "build", tas_src, "--elf-mode", "compact", "-o", elf_compact_bin])
    subprocess.check_call([TAS_BIN, "build", tas_src, "--elf-mode", "clean", "-o", elf_clean_bin])
    subprocess.check_call([TAS_BIN, "build", tas_src, "--elf-mode", "golf", "-o", elf_golf_bin])
    nope_compile_ms = timed_cmd([TAS_BIN, "build", "--no-pe", tas_src, "-o", nope_bin])

    # Verify clean & golf ELF modes execute natively with exact raw stdout bytes
    verify_exact_run(elf_clean_bin, expected_bytes)
    verify_exact_run(elf_golf_bin, expected_bytes)
    elf_modes_bytes = {
        "compact": os.path.getsize(elf_compact_bin),
        "clean": os.path.getsize(elf_clean_bin),
        "golf": os.path.getsize(elf_golf_bin),
    }

    c_m = measure_binary(c_bin, expected_bytes, ["--pin", PIN_SINGLE])
    c_m["compile_ms"] = c_compile_ms
    c_m["e2e_compile_plus_run_ms"] = round(c_compile_ms + c_m["median_ms"], 3)

    nope_1c_m = measure_binary(nope_bin, expected_bytes, ["--pin", PIN_SINGLE])
    nope_1c_m["compile_ms"] = nope_compile_ms
    nope_1c_m["e2e_compile_plus_run_ms"] = round(nope_compile_ms + nope_1c_m["median_ms"], 3)

    nope_10c_m = measure_binary(nope_bin, expected_bytes, ["--pin-list", PIN_BIG_CORES])
    nope_10c_m["compile_ms"] = nope_compile_ms
    nope_10c_m["e2e_compile_plus_run_ms"] = round(nope_compile_ms + nope_10c_m["median_ms"], 3)

    elf_m = measure_binary(elf_compact_bin, expected_bytes, ["--pin", PIN_SINGLE])
    elf_m["compile_ms"] = elf_compile_ms
    elf_m["e2e_compile_plus_run_ms"] = round(elf_compile_ms + elf_m["median_ms"], 3)
    elf_m["elf_modes_bytes"] = elf_modes_bytes

    spd_elf = round(c_m["median_ms"] / elf_m["median_ms"], 1)
    spd_nope_1c = round(c_m["median_ms"] / nope_1c_m["median_ms"], 1)
    spd_nope_10c = round(c_m["median_ms"] / nope_10c_m["median_ms"], 1)

    if b["heavy"]:
        heavy_spd_elf.append(spd_elf)
        heavy_spd_nope_1c.append(spd_nope_1c)
        heavy_spd_nope_10c.append(spd_nope_10c)
    if spd_elf > max_spd_elf:
        max_spd_elf, max_wl_elf = spd_elf, bid
    if spd_nope_1c > max_spd_nope_1c:
        max_spd_nope_1c, max_wl_nope_1c = spd_nope_1c, bid
    if spd_nope_10c > max_spd_nope_10c:
        max_spd_nope_10c, max_wl_nope_10c = spd_nope_10c, bid

    results["workloads"][bid] = {
        "label": b["label"],
        "checksum": expected,
        "heavy": b["heavy"],
        "pass": b["pass"],
        "c_o3": c_m,
        "tas_elf": elf_m,
        "tas_nope_1c": nope_1c_m,
        "tas_nope": nope_10c_m,
        "speedup_vs_c_elf": spd_elf,
        "speedup_vs_c_nope_1c": spd_nope_1c,
        "speedup_vs_c_nope": spd_nope_10c,
        "reference_x86_64": b["ref_x64"],
    }

    size_trip = f"{elf_modes_bytes['clean']}/{elf_modes_bytes['compact']}/{elf_modes_bytes['golf']}"
    print(
        f"{bid:<15} {c_m['median_ms']:>9.4f} {nope_1c_m['median_ms']:>9.4f} {spd_nope_1c:>7.1f}x "
        f"{nope_10c_m['median_ms']:>9.4f} {spd_nope_10c:>7.1f}x {elf_m['median_ms']:>8.4f} {spd_elf:>8.1f}x {size_trip:>11}"
    )

# Track 3: Dynamic-Input Killer Demo (zero compile-time PE possible!)
print("\n[bench] Running Track 3: Dynamic-Input Killer Demo (runtime unknown N & seed, ZERO PE possible)")
dyn_naive_src = os.path.join(BASELINE_C_DIR, "dynamic_pipeline_naive.c")
dyn_expert_src = os.path.join(BASELINE_C_DIR, "dynamic_pipeline_expert.c")
dyn_tas_src = os.path.join(TAS_SRC_DIR, "dynamic_pipeline.tas")
dyn_naive_bin = os.path.join(BIN_DIR, "dyn_c_naive")
dyn_expert_bin = os.path.join(BIN_DIR, "dyn_c_expert")
dyn_tas_bin = os.path.join(BIN_DIR, "dyn_tas")

dyn_naive_compile_ms = timed_cmd(["gcc", "-O3", "-std=c11", "-march=native", dyn_naive_src, "-o", dyn_naive_bin])
dyn_expert_compile_ms = timed_cmd(["gcc", "-O3", "-std=c11", "-march=native", "-pthread", dyn_expert_src, "-o", dyn_expert_bin])
dyn_tas_compile_ms = timed_cmd([TAS_BIN, "build", dyn_tas_src, "-o", dyn_tas_bin])

for case in DYNAMIC_CASES:
    cid = case["id"]
    cargs = case["args"]
    exp_b = case["expected_stdout"]

    n1 = measure_binary(dyn_naive_bin, exp_b, ["--pin", PIN_SINGLE], extra_args=cargs)
    n1["compile_ms"] = dyn_naive_compile_ms
    e1 = measure_binary(dyn_expert_bin, exp_b, ["--pin", PIN_SINGLE], extra_args=cargs)
    e1["compile_ms"] = dyn_expert_compile_ms
    e10 = measure_binary(dyn_expert_bin, exp_b, ["--pin-list", PIN_BIG_CORES], extra_args=cargs)
    e10["compile_ms"] = dyn_expert_compile_ms
    t1 = measure_binary(dyn_tas_bin, exp_b, ["--pin", PIN_SINGLE], extra_args=cargs)
    t1["compile_ms"] = dyn_tas_compile_ms
    t10 = measure_binary(dyn_tas_bin, exp_b, ["--pin-list", PIN_BIG_CORES], extra_args=cargs)
    t10["compile_ms"] = dyn_tas_compile_ms

    results["dynamic_pipeline"][cid] = {
        "label": case["label"],
        "args": cargs,
        "checksum": exp_b.decode("ascii").strip(),
        "naive_c_1c": n1,
        "expert_c_1c": e1,
        "expert_c_10c": e10,
        "tas_1c": t1,
        "tas_10c": t10,
        "speedup_tas_1c_vs_naive_1c": round(n1["median_ms"] / t1["median_ms"], 2),
        "ratio_tas_1c_vs_expert_1c": round(e1["median_ms"] / t1["median_ms"], 2),
        "speedup_tas_10c_vs_naive_1c": round(n1["median_ms"] / t10["median_ms"], 2),
        "ratio_tas_10c_vs_expert_10c": round(e10["median_ms"] / t10["median_ms"], 2),
    }
    print(
        f"  {case['label']:<22} | naive 1c={n1['median_ms']:7.3f} ms | expert 1c={e1['median_ms']:6.3f} ms | "
        f"TAS 1c={t1['median_ms']:6.3f} ms ({results['dynamic_pipeline'][cid]['speedup_tas_1c_vs_naive_1c']:.2f}x vs naive, "
        f"{results['dynamic_pipeline'][cid]['ratio_tas_1c_vs_expert_1c']:.2f}x vs expert) | "
        f"expert 10c={e10['median_ms']:6.3f} ms | TAS 10c={t10['median_ms']:6.3f} ms "
        f"({results['dynamic_pipeline'][cid]['speedup_tas_10c_vs_naive_1c']:.2f}x vs naive, "
        f"{results['dynamic_pipeline'][cid]['ratio_tas_10c_vs_expert_10c']:.2f}x vs expert)"
    )

total_c = sum(results["workloads"][b["id"]]["c_o3"]["median_ms"] for b in BENCHMARKS)
total_elf = sum(results["workloads"][b["id"]]["tas_elf"]["median_ms"] for b in BENCHMARKS)
total_nope_1c = sum(results["workloads"][b["id"]]["tas_nope_1c"]["median_ms"] for b in BENCHMARKS)
total_nope_10c = sum(results["workloads"][b["id"]]["tas_nope"]["median_ms"] for b in BENCHMARKS)
total_e2e_c = sum(results["workloads"][b["id"]]["c_o3"]["e2e_compile_plus_run_ms"] for b in BENCHMARKS)
total_e2e_elf = sum(results["workloads"][b["id"]]["tas_elf"]["e2e_compile_plus_run_ms"] for b in BENCHMARKS)
total_e2e_nope_10c = sum(results["workloads"][b["id"]]["tas_nope"]["e2e_compile_plus_run_ms"] for b in BENCHMARKS)

compact_sizes = [results["workloads"][b["id"]]["tas_elf"]["elf_modes_bytes"]["compact"] for b in BENCHMARKS]
clean_sizes = [results["workloads"][b["id"]]["tas_elf"]["elf_modes_bytes"]["clean"] for b in BENCHMARKS]
golf_sizes = [results["workloads"][b["id"]]["tas_elf"]["elf_modes_bytes"]["golf"] for b in BENCHMARKS]

avg_compact = round(statistics.mean(compact_sizes), 1)
avg_clean = round(statistics.mean(clean_sizes), 1)
avg_golf = round(statistics.mean(golf_sizes), 1)

geomean = lambda xs: round(math.exp(sum(math.log(x) for x in xs) / len(xs)), 1)

results["summary"] = {
    "checksums_verified": f"{len(BENCHMARKS)}/{len(BENCHMARKS)}",
    "elf_modes_verified": f"{len(BENCHMARKS) * 3}/{len(BENCHMARKS) * 3}",
    "total_c_o3_ms": round(total_c, 4),
    "total_tas_elf_ms": round(total_elf, 4),
    "total_tas_nope_1c_ms": round(total_nope_1c, 4),
    "total_tas_nope_ms": round(total_nope_10c, 4),
    "total_speedup_elf": round(total_c / total_elf, 1),
    "total_speedup_nope_1c": round(total_c / total_nope_1c, 1),
    "total_speedup_nope": round(total_c / total_nope_10c, 1),
    "heavy_geomean_speedup_elf": geomean(heavy_spd_elf),
    "heavy_geomean_speedup_nope_1c": geomean(heavy_spd_nope_1c),
    "heavy_geomean_speedup_nope": geomean(heavy_spd_nope_10c),
    "max_speedup_elf": max_spd_elf,
    "max_speedup_workload": max_wl_elf,
    "max_speedup_nope_1c": max_spd_nope_1c,
    "max_speedup_nope_1c_workload": max_wl_nope_1c,
    "max_speedup_nope": max_spd_nope_10c,
    "max_speedup_nope_workload": max_wl_nope_10c,
    "total_e2e_c_o3_ms": round(total_e2e_c, 3),
    "total_e2e_tas_elf_ms": round(total_e2e_elf, 3),
    "total_e2e_tas_nope_ms": round(total_e2e_nope_10c, 3),
    "avg_elf_bytes": avg_compact,
    "min_elf_bytes": min(compact_sizes),
    "max_elf_bytes": max(compact_sizes),
    "avg_elf_clean_bytes": avg_clean,
    "avg_elf_golf_bytes": avg_golf,
    "min_elf_golf_bytes": min(golf_sizes),
    "max_elf_golf_bytes": max(golf_sizes),
    "kampfer_avg_elf_bytes": 167,
    "elf_bytes_saved_vs_kampfer": round(167 - avg_compact, 1),
    "golf_bytes_saved_vs_kampfer": round(167 - avg_golf, 1),
    "reference_x86_64_total_grace_ms": round(sum(b["ref_x64"]["grace_ms"] for b in BENCHMARKS), 3),
    "reference_x86_64_total_kampfer_elf_ms": round(sum(b["ref_x64"]["kampfer_elf_ms"] for b in BENCHMARKS), 3),
}

with open(OUT_JSON, "w", encoding="utf-8") as f:
    json.dump(results, f, indent=2)
    f.write("\n")

print("-" * 96)
print(
    f"TOTAL           {total_c:>9.4f} {total_nope_1c:>9.4f} {results['summary']['total_speedup_nope_1c']:>7.1f}x "
    f"{total_nope_10c:>9.4f} {results['summary']['total_speedup_nope']:>7.1f}x {total_elf:>8.4f} "
    f"{results['summary']['total_speedup_elf']:>8.1f}x {avg_clean:.0f}/{avg_compact:.1f}/{avg_golf:.1f}"
)
print(f"[bench] Heavy geomean: ELF {results['summary']['heavy_geomean_speedup_elf']}x | NoPE 1c {results['summary']['heavy_geomean_speedup_nope_1c']}x | NoPE 10c {results['summary']['heavy_geomean_speedup_nope']}x")
print(f"[bench] E2E compile+run: C -O3 {total_e2e_c:.1f} ms | TAS ELF {total_e2e_elf:.1f} ms | TAS NoPE 10c {total_e2e_nope_10c:.1f} ms")
print(f"[bench] ELF avg bytes : clean {avg_clean} B | compact {avg_compact} B (-{results['summary']['elf_bytes_saved_vs_kampfer']} B vs Kampfer) | golf {avg_golf} B (-{results['summary']['golf_bytes_saved_vs_kampfer']} B vs Kampfer)")
print(f"[bench] Wrote verified results to {OUT_JSON}")
PYEOF
