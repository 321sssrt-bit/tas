# TAS Route B — Zero-Libc Native AArch64 Runtime & Standard Library Specification

## 1. Overview & Targets

This document specifies the pure `.tas` zero-libc AArch64 runtime and standard library (`stdlib/*.tas`) for TAS Route B across **Linux AArch64 (`ELF-64`)** and **macOS ARM64 / Darwin (`Mach-O 64`)**.

- **Target platforms**:
  - **Linux AArch64**: static `ELF-64`, little-endian, ARMv8.2-A (`crc32`, `pmull`, `sha2`, `asimd`), 4 KiB pages, raw `svc #0` syscalls (`stdlib/stdlib.tas` -> `stdlib/rt_linux.tas`).
  - **macOS ARM64 (Darwin / Apple Silicon)**: `Mach-O 64` with embedded deterministic SHA-256 ad-hoc `LC_CODE_SIGNATURE`, 16 KiB pages, raw `svc #0x80` syscalls (`stdlib/stdlib_darwin.tas` -> `stdlib/rt_darwin.tas`).
- **Zero external dependencies**: Zero `libc` calls, zero `crt0.o`, zero external assembler/linker/codesign (`PATH=/nonexistent`). All OS interactions go through thin OS-specific `rt_os_*` primitives in `rt_linux.tas` or `rt_darwin.tas`.
- **Correctness**: 100% RFC/FIPS/edge-case parity with `tests/stdlib_tests.tas` and exact raw-byte stdout parity on all 8 `bench/tas_stdlib/*.tas` workloads.
- **Glitchless performance targets** (single Cortex-X925 core, `--glitchless`, zero compile-time PE / deforestation):
  - `churn` (500 × 1M `Vec[i64]`): **< 150 ms** (zero-fault THP buffer reuse + inlined `Vec.push` + affine mod strength reduction + NEON fill/sum).
  - 7 non-churn stdlib kernels total: **<= 125 ms** (beating Grace 0.3.1 on all 8/8 workloads).

---

## 2. Module Map (`stdlib/`)

| File | Responsibility |
| :--- | :--- |
| `stdlib/stdlib.tas` | Linux AArch64 umbrella (`rt_linux.tas` + shared runtime + 7 stdlib modules + `rt_threads.tas`). |
| `stdlib/stdlib_darwin.tas` | macOS ARM64 umbrella (`rt_darwin.tas` + shared runtime + 7 stdlib modules). |
| `stdlib/rt_linux.tas` | Linux AArch64 raw `svc #0` syscall wrappers and `rt_os_*` OS abstraction primitives (`rt_os_target() == 0`, 4 KiB page size, `mremap`, `MADV_HUGEPAGE`, `stat.st_size @ +48`). |
| `stdlib/rt_darwin.tas` | macOS ARM64 (Darwin) raw `svc #0x80` `rt_os_*` OS abstraction primitives (`rt_os_target() == 1`, 16 KiB page size, `mmap+memcpy+munmap` `rt_os_mremap`, `MADV_WILLNEED`, `SYS_fstat64(339)` `stat64.st_size @ +96`, `unlink` before executable overwrite). |
| `stdlib/rt_runtime.tas` | Shared OS-agnostic `__tas_rt_init`/`__tas_rt_fini`, traps, safe wrapping div/mod, `args.*`, deterministic virtual `Clock` / `task.sleep`, and `std.io.*` built strictly on `rt_os_*`. |
| `stdlib/rt_alloc.tas` | OS-agnostic 2-tier allocator (slab free-list `<= 32 KiB` + 8-slot large-buffer reuse cache `> 32 KiB` rounded to `rt_os_page_size()`), demand-zero large alloc, `rt_os_mremap` realloc, scoped `Arena`, fast NEON `memcpy`/`memmove`/`memzero`/`memset`. |
| `stdlib/rt_vec_bytes.tas` | `Vec[i64]`, `Bytes` (`Vec[u8]`), `StrVec` (`Vec[str]`), `StrMap` (`str -> i64`) value-copy containers + Stage-0 compiler-building byte/vec helpers. |
| `stdlib/rt_str_io.tas` | `str` primitives (`len`, `byte_at`, `slice`, `eq`, `concat`, `from_bytes`, `from_i64`, `starts_with`, `ends_with`), bump string slab, buffered `println` / `std.io.eprintln` and fast `i64 -> decimal` formatter. |
| `stdlib/std_crc32c.tas` | `std.hash.crc32c(Bytes) -> i64` — RFC 3720 Castagnoli, 8-way 512B-stride `crc32cx` + `pmull64` GF(2) folding. |
| `stdlib/std_sha256.tas` | `std.crypto.sha256_hex(Bytes) -> str`, `std.crypto.sha256_bytes(Bytes) -> Bytes` — FIPS 180-4, pipelined ARMv8 `sha256h`/`h2`/`su0`/`su1` + exact padding & lowercase hex. |
| `stdlib/std_base64.tas` | `std.encoding.base64_encode` / `base64_decode` — strict RFC 4648 §3.5, NEON `ld3`/`tbl`/`st4` & `ld4`/3-LUT/`vmaxv`/`st3`. |
| `stdlib/std_sort.tas` | `std.sort.i64(mut Vec[i64])` — L1-resident 128-way IPS4o + 2-pass 12+12 LSD (`<= 31` varying bits), general 64-bit signed MSD/LSD radix + insertion sort. |
| `stdlib/std_map.tas` | `HashMap` (`i64 -> i64`) — 16-byte NEON SwissTable, compact 17 B/slot non-power-of-2 groups, exact tombstone/zero-value/extreme-key semantics. |
| `stdlib/std_heap.tas` | `BinaryHeap` (max-heap `i64`) — 0-based 64B-aligned 4-ary Floyd sift-down + branchless `csel` tournament + bounds-checked grandchild prefetch. |
| `stdlib/std_json.tas` | `std.json.parse(Bytes|str) -> JsonDoc` — iterative NEON RFC 8259 + RFC 3629 strict UTF-8 + strict `\uXXXX` surrogate validator, 512-depth limit, sparse root index. |
| `stdlib/rt_threads.tas` | Optional Stage-2 multi-core worker pool (`sched_getaffinity` + `clone` + `futex`); completely unused under `--glitchless`. |

---

## 3. Linux AArch64 Syscall ABI & Process Bootstrap

### 3.1 Syscall Register Convention
- Syscall number in `x8`, up to 6 arguments in `x0..x5`, invoke `svc #0`.
- Return value in `x0`. Values in `[-4095, -1]` (unsigned `x0 >= 0xFFFF_FFFF_FFFF_F001`) denote `-errno`.
- Kernel preserves `x1..x30` and `sp`.

### 3.2 Verified Syscall Numbers (Linux AArch64 Generic Table)

| Constant | Number | Signature | Used By |
| :--- | ---: | :--- | :--- |
| `SYS_faccessat` | `48` | `(dirfd, pathname, mode, flags)` | `std.io.file_exists` |
| `SYS_fchmod` | `52` | `(fd, mode)` | `std.io.write_exec` |
| `SYS_fchmodat` | `53` | `(dirfd, pathname, mode, flags)` | `std.io.write_exec` |
| `SYS_openat` | `56` | `(dirfd, pathname, flags, mode)` | `std.io.read_file*`, `write_*` |
| `SYS_close` | `57` | `(fd)` | `std.io.*` |
| `SYS_read` | `63` | `(fd, buf, count)` | `std.io.read_file*` |
| `SYS_write` | `64` | `(fd, buf, count)` | `println`, `eprintln`, `write_*`, traps |
| `SYS_fstat` | `80` | `(fd, statbuf)` | `std.io.read_file*` |
| `SYS_exit` | `93` | `(status)` | worker thread exit (`rt_threads`) |
| `SYS_exit_group` | `94` | `(status)` | process exit & traps |
| `SYS_futex` | `98` | `(uaddr, op, val, timeout, uaddr2, val3)` | `rt_threads` barrier/join |
| `SYS_clock_gettime` | `113` | `(clk_id, tp)` | optional monotonic timer |
| `SYS_sched_getaffinity` | `123` | `(pid, cpusetsize, mask)` | `rt_threads` core discovery |
| `SYS_munmap` | `215` | `(addr, len)` | `rt_alloc` large release/eviction |
| `SYS_mremap` | `216` | `(old_addr, old_size, new_size, flags, 0)` | `rt_alloc` zero-copy large realloc |
| `SYS_clone` | `220` | `(flags, child_stack, ptid, tls, ctid)` | `rt_threads` worker spawn |
| `SYS_mmap` | `222` | `(addr, len, prot, flags, fd, offset)` | `rt_alloc` slabs & large buffers |
| `SYS_madvise` | `233` | `(addr, len, advice)` | `MADV_HUGEPAGE` on `>= 2 MiB` buffers |

### 3.3 Kernel Constants & `struct stat` Layout (AArch64)
- **Linux AArch64 (`rt_linux.tas`, `rt_os_target() == 0`)**:
  - `PAGE_SIZE = 4096` (`0x1000`), `AT_FDCWD = -100`
  - `O_RDONLY = 0`, `O_WRONLY = 1`, `O_CREAT = 64`, `O_TRUNC = 512` (`O_WRITE_CREATE = 577`)
  - `PROT_READ = 1`, `PROT_WRITE = 2` (`PROT_RW = 3`), `MAP_PRIVATE|MAP_ANONYMOUS = 0x22` (`34`)
  - `MREMAP_MAYMOVE = 1`, `MADV_HUGEPAGE = 14`, `SYS_unlinkat = 35`
  - `sizeof(struct stat) = 128`, `offsetof(struct stat, st_size) = 48` (`i64`)
- **macOS ARM64 / Darwin (`rt_darwin.tas`, `rt_os_target() == 1`)**:
  - Syscall ABI: `x16 = nr`, `x0..x5 = args`, `svc #0x80`; compiler normalizes Carry-set error to `-errno` (`b.cc +8; sub x0, xzr, x0`).
  - Verified Darwin ARM64 syscall numbers: `SYS_exit = 1`, `SYS_read = 3`, `SYS_write = 4`, `SYS_open = 5`, `SYS_close = 6`, `SYS_unlink = 10`, `SYS_chmod = 15`, `SYS_access = 33`, `SYS_munmap = 73`, `SYS_madvise = 75`, `SYS_fchmod = 124`, `SYS_mkdir = 136`, `SYS_mmap = 197`, `SYS_fstat64 = 339`.
  - `PAGE_SIZE = 16384` (`0x4000`), `EINTR = 4` (returned as `-4`)
  - `O_RDONLY = 0`, `O_WRONLY|O_CREAT|O_TRUNC = 0x601` (`1537`)
  - `PROT_RW = 3`, `MAP_PRIVATE|MAP_ANON = 0x1002` (`4098`), `MADV_WILLNEED = 3`
  - `sizeof(struct stat64) = 144`, `offsetof(struct stat64, st_size) = 96` (`i64`, via `SYS_fstat64 = 339`; legacy `SYS_fstat = 189` does NOT populate offset 96!)
  - `std.io.write_exec` calls `rt_os_unlink` prior to `rt_os_open_create` so Apple Silicon AMFI assigns a fresh vnode and never kills an overwritten Mach-O binary due to stale `cs_blob` caching.
- **Shared OS Primitives (`rt_os_*`)**: `rt_os_target`, `rt_os_page_size`, `rt_os_mmap`, `rt_os_munmap`, `rt_os_mremap`, `rt_os_madvise_huge`, `rt_os_write`, `rt_os_read`, `rt_os_open_ro`, `rt_os_open_create`, `rt_os_close`, `rt_os_fstat_size`, `rt_os_file_exists_cstr`, `rt_os_chmod`, `rt_os_fchmod`, `rt_os_unlink`, `rt_os_exit`.
- Standard FDs: `FD_STDIN = 0`, `FD_STDOUT = 1`, `FD_STDERR = 2`.

### 3.4 ELF Entry (`_start`) -> Runtime Hooks (`__tas_rt_init` / `__tas_rt_fini`)
On Linux AArch64 ELF entry, `sp` is 16-byte aligned with `[sp + 0] = argc` and `sp + 8 = argv` (`char**`).
The emitter's `_start` stub calls:
```asm
_start:
    mov  x29, #0
    mov  x30, #0
    ldr  x0, [sp]        // argc
    add  x1, sp, #8      // argv
    bl   __tas_rt_init
    bl   tas_main
    mov  x19, x0         // preserve exit status
    bl   __tas_rt_fini
    mov  x0, x19
    mov  x8, #94         // SYS_exit_group
    svc  #0
```
- `__tas_rt_init(argc: i64, argv: i64)`: stores `argc` and `argv` in zero-initialized `.bss` globals (`g_argc`, `g_argv`).
- `__tas_rt_fini()`: flushes any buffered stdout bytes (`__tas_stdout_flush()`).

### 3.5 Runtime `.bss` Layout (`__tas_rt_bss()`, 16 KiB Zero-Init, 64B-Aligned)
Because TAS has no top-level mutable global variable syntax, all runtime state and lazy-initialized SIMD lookup tables reside at fixed aligned offsets inside the zero-initialized 16 KiB `.bss` block returned by `__tas_rt_bss()`:

| Offset (B) | Size (B) | Contents |
| :--- | ---: | :--- |
| `0..16` | 16 | `argc` (`+0`), `argv` (`+8`) — written by `_start` and `__tas_rt_init` |
| `16..56` | 40 | `clock` (`+16`), `arena_top` (`+24`), `str_slab_head` (`+32`), `bump_cur` (`+40`), `bump_end` (`+48`) |
| `56..64` | 8 | `large_evict_rr` (`+56`) |
| `64..160` | 96 | `slab_free[12]` (12 size-class free-list heads, `16 B .. 32 KiB`) |
| `160..480` | 320 | `large_cache[8]` (8 × 40B reuse slots `{ptr, cap, raw_base, raw_bytes, kind}`) |
| `480..512` | 32 | `stdout_used` (`+480`), `tables_inited` bitmask (`+488`), reserved (`+496..512`) |
| `512..4608` | 4096 | Buffered stdout write buffer |
| `4608..4864` | 256 | `SHA256_K[64]` (`u32[64]`, 16B-aligned, bit 0 of `tables_inited`) |
| `4864..5120` | 256 | `B64_DEC[256]` (scalar decode table, bit 1 of `tables_inited`) |
| `5120..5376` | 256 | `JSON_HEX[256]` (bit 2 of `tables_inited`) |
| `5376..5632` | 256 | `JSON_WS[256]` (bit 2 of `tables_inited`) |
| `5632..5760` | 128 | NEON Base64 LUTs (`OFF[16]`, `LO_LUT[16]`, `HI_LUT[16]`, `ROLL_LUT[16]`, `B64_ENC[64]`) |

### 3.6 `std.io` & `args` Semantics
- `args.count() -> i64`: `if g_argc > 0 { g_argc - 1 } else { 0 }`.
- `args.str(idx: i64) -> str`: bounds check `0 <= idx < g_argc - 1`; trap exit(1) with stderr message on OOB; return `argv[idx + 1]`.
- `args.i64(idx: i64) -> i64`: parse signed base-10 integer from `argv[idx + 1]`, reject empty/trailing non-digits/overflow, trap exit(1) on error.
- `std.io.read_file(path: str) -> Bytes`: `openat(AT_FDCWD, path, O_RDONLY, 0)` -> `fstat(fd, statbuf)` -> allocate `ulen + 32` bytes via `rt_alloc` (`MADV_HUGEPAGE` if `>= 2 MiB`) -> loop `read()` until `off == ulen` (handling short reads & `EINTR = -4`) -> `close(fd)` -> zero trailing 32 bytes `[ulen..ulen+32)` (safe NEON over-read guard for JSON/parsers!) -> return `Bytes { data, len: ulen, cap: ulen + 32 }`. Traps exit(1) on open/stat/read failure.
- `std.io.read_file_str(path: str) -> str`: reads file into NUL-terminated buffer (`ulen + 1`, `buf[ulen] = 0`); returns `""` or traps per `STAGE0_SPEC.md` (aligned once frozen).
- `std.io.file_exists(path: str) -> bool`: `faccessat(AT_FDCWD, path, 0, 0) == 0`.
- `std.io.write_bytes(path: str, b: Bytes) -> bool`: `openat(AT_FDCWD, path, 577, 420)` (`0644`), loop `write()` until complete, `close()`, return `true` on success.
- `std.io.write_exec(path: str, b: Bytes) -> bool`: same with mode `493` (`0755`) + `fchmod(fd, 493)` before `close(fd)` so process `umask` cannot strip execute bits.

---

## 4. Zero-Libc Allocator (`rt_alloc.tas`)

### 4.1 Allocation Header & Alignment Invariant
Every allocated pointer `p` returned by `rt_alloc*` is at least 16-byte aligned and preceded by a 16-byte metadata header at `[p - 16]`:
- `[p - 16]` (`hdr_meta: i64`):
  - bits `[63:60]`: `kind` tag:
    - `0` = Slab class (`0..11`, payload sizes `16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768`)
    - `1` = Direct `mmap` block (`raw_base = p - 16`)
    - `2` = Aligned `mmap` block (`raw_base` stored in `[p - 8]`, `raw_size` stored at `[raw_base]`)
  - bits `[59:0]`: `cap_bytes` (usable payload bytes from `p`)
- `[p - 8]` (`hdr_aux: i64`):
  - For `kind == 0`: unused while live; `next` free-list pointer while freed.
  - For `kind == 1`: `raw_bytes` (page-rounded `mmap` length).
  - For `kind == 2`: `raw_base` (and `raw_bytes` stored at `[raw_base + 0]`, with `p >= raw_base + 24`).

### 4.2 Tier 1 — Slab / Free-List (`<= 32 KiB`)
- 12 power-of-2 classes (`cls = 0..11`, payload `16 << cls`, stride `(16 << cls) + 16`).
- Free-list heads `g_slab_free[12]` in `.bss`.
- Bump chunk refill: when `g_slab_free[cls] == 0`, carve from current `256 KiB` bump chunk (`g_bump_cur`, `g_bump_end`); if exhausted, request a new `256 KiB` anonymous `mmap`.
- `rt_alloc(bytes <= 32768)`: `cls = class_of(bytes)`; pop `g_slab_free[cls]` or bump-carve. **O(1), 0 syscalls in steady state.**
- `rt_free(p)` (`kind == 0`): push `p` onto `g_slab_free[cls]`. **O(1), 0 syscalls.**

### 4.3 Tier 2 — Large-Buffer Reuse Cache (`> 32 KiB`)
Designed specifically so `churn`'s 500 × 8 MiB `Vec` alloc/free loop (and repeated scratch buffers in `sort`/`base64`) incurs **zero kernel page faults and zero syscalls** after iteration 0:
- Fixed 8-slot cache `g_large_cache[8]` in `.bss`: `{ ptr, cap_bytes, raw_base, raw_bytes, kind }`.
- Cacheable range: `32 KiB < cap_bytes <= 128 MiB`.
- **`rt_alloc(bytes)` (`bytes > 32 KiB`, uninitialized)**:
  1. Scan the 8 cache slots for the smallest `cap_bytes` satisfying `bytes <= cap_bytes && cap_bytes <= bytes * 2`.
  2. On hit: remove slot and return `ptr` (~3 ns, warm THP pages, zero faults!).
  3. On miss: round `bytes + 16` up to 4 KiB page boundary; if `bytes >= 2 MiB`, allocate with 2 MiB alignment (`rt_alloc_aligned(bytes, 2 MiB)`) and invoke `sys_madvise(aligned_base, aligned_len, MADV_HUGEPAGE)`.
- **`rt_free(p)` (`kind == 1 || kind == 2`)**:
  1. If `cap_bytes <= 128 MiB`: insert into an empty slot in `g_large_cache`, or if all 8 slots are full, evict the oldest/smallest slot via `sys_munmap(evict.raw_base, evict.raw_bytes)` and store `p`.
  2. If `cap_bytes > 128 MiB`: immediately `sys_munmap(raw_base, raw_bytes)`.
- **`rt_alloc_zeroed(bytes)`**:
  - For `bytes >= 2 MiB`: bypass the dirty reuse cache and call fresh `sys_mmap` (+ `MADV_HUGEPAGE`). Linux anonymous `mmap` pages are kernel demand-zeroed on first touch — **zero `memset` overhead for `Bytes.zeroed(100_000_000)` in `crc32c` and `Bytes.zeroed(67_108_864)` in `sha256`!**
  - For `bytes < 2 MiB`: allocate via `rt_alloc(bytes)` and call `rt_memzero(p, bytes)`.
- **`rt_realloc(p, new_bytes)`**:
  - If `p == 0`: return `rt_alloc(new_bytes)`.
  - If `old_cap >= new_bytes`: return `p`.
  - If `kind == 1` (`raw_base == p - 16`) and `new_bytes > 32 KiB`: call `sys_mremap(raw_base, old_raw_bytes, new_raw_bytes, MREMAP_MAYMOVE)` for zero-copy kernel page-table extension.
  - Otherwise: `np = rt_alloc(new_bytes); rt_memcpy(np, p, old_cap); rt_free(p); return np`.

### 4.4 Scoped Bump Arena (`with Arena.new()`)
- Mirrors C runtime semantics: `TasRtArena { prev, head }`, `TasRtChunk { next, used, cap, data... }`.
- Allocates `>= 1 MiB` chunks via `rt_alloc`, frees all chunks on scope exit via `rt_free`.

---

## 5. Data Layouts & ABI Contract with `compiler/`

All container structs use flat 8-byte-aligned fields matching `docs/NATIVE_BACKEND_SPEC.md` (AAPCS64-compatible: `i64`/`bool`/`ptr` in `x0`, `v128` in `v0`, `str` `{data, len}` in `x0, x1`, 24B+ aggregates via `x8` sret, `mut` params as live pointers):

| Type | Size (B) | Fields (`i64` offsets) |
| :--- | ---: | :--- |
| `str` | 16 | `0: data (ptr, NUL-terminated at data[len])`, `8: len` |
| `Vec[i64]` | 24 | `0: data (ptr)`, `8: len`, `16: cap` |
| `Bytes` | 24 | `0: data (ptr)`, `8: len`, `16: cap` |
| `StrVec` | 24 | `0: data (ptr to str {data, len} pairs)`, `8: len`, `16: cap` |
| `BinaryHeap` | 24 | `0: data (ptr = raw + 56, 64B-aligned at data[1])`, `8: len`, `16: cap` |
| `HashMap` | 40 | `0: ctrl (ptr)`, `8: slots (ptr)`, `16: num_groups`, `24: len`, `32: growth_left` |
| `StrMap` | 40 | `0: ctrl (ptr)`, `8: slots (ptr to {key_ptr, key_len, val})`, `16: num_groups`, `24: len`, `32: growth_left` |
| `JsonDoc` | 24 | `0: meta (valid \| (kind << 1))`, `8: len`, `16: idx_ptr (0 when no top-level ints)` |

- **Zero-allocation `JsonDoc` fast path**: When root has no top-level integer scalars (e.g. an array of objects as in `bench/tas_stdlib/json.tas`), `idx_ptr == 0` so `std.json.parse` performs zero heap allocations. When top-level integer scalars exist, `idx_ptr` points to a heap `JsonIndex { obj_ints, obj_count, obj_cap, arr_ints, arr_count, arr_cap }` freed by `__tas_json_free`.
- **Zero-overhead 64B-aligned `BinaryHeap`**: `BinaryHeap` stays 24 bytes `{ data, len, cap }` by setting `data = raw + 56` (`+7` `i64`s) when non-null; free/grow recover `raw = data - 56`.
- **Zero-copy syscall paths**: Every `str` carries an explicit `len` (O(1) `s.len()`) AND a trailing NUL byte at `data[len]` so `openat`/`faccessat`/`fchmodat` pass `s.data` directly with zero copy.
- **Value-copy & scope-drop semantics**: Assigning/passing by value clones heap containers; passing `mut x` passes a pointer to `x`; scope exit calls the container's `*_free(&x)`.
- **Safe wrapping arithmetic**: `i64` `+`, `-`, `*` wrap two's-complement; shifts mask count `& 63`; `a / b` and `a % b` trap exit(1) on `b == 0` and return `INT64_MIN` / `0` for `INT64_MIN / -1` and `INT64_MIN % -1`.

---

## 6. Hardware Intrinsic Contract with `a64-design`

All intrinsics follow the `__tas_*` naming frozen in `docs/NATIVE_BACKEND_SPEC.md` and lower 1:1 to AArch64 instructions in `compiler/a64_isel.tas` + `compiler/a64_enc.tas`.

### 6.1 Core Syscall, Memory & Scalar Intrinsics
1. `__tas_syscall0..6(nr, ...)` — `x8 = nr`, `x0..x5 = args`, `svc #0 -> x0`.
2. `__tas_load_u8(p)`, `__tas_load_u16(p)`, `__tas_load_u32(p)`, `__tas_load_i64(p) -> i64` — zero-extending `ldrb`/`ldrh`/`ldr w`, 64-bit `ldr x`.
3. `__tas_store_u8(p, v)`, `__tas_store_u16(p, v)`, `__tas_store_u32(p, v)`, `__tas_store_i64(p, v)` — `strb`/`strh`/`str w`/`str x`.
4. `__tas_ptr_add(p, off) -> i64`, `__tas_addr_of(x) -> i64`, `__tas_global_argc() -> i64`, `__tas_global_argv() -> i64`.
5. `__tas_alloca(const_bytes) -> i64` — 16B-aligned stack scratch pointer (128B `stat`, 128B SHA-256 tail, 512B JSON stack, 32 KiB IPS4o buffers).
6. `__tas_prfm_read(p)` — `prfm pldl1keep, [p]` (`BinaryHeap` grandchild & `sha256` prefetch).
7. `__tas_csel_gt(a, b, t, f) -> i64` — `cmp a, b; csel d, t, f, gt` (branchless 4-ary heap tournament).
8. Unsigned/bit primitives (`STAGE0_SPEC.md`): `ushr`, `ult`, `ule`, `ugt`, `uge`, `udiv`, `umod`, `umulh`, `clz` (`clz(0)==64`), `ctz` (`ctz(0)==64`).

### 6.2 CRC32C, PMULL & SHA-256 Crypto Intrinsics
9. `__tas_crc32cb(crc, v)`, `__tas_crc32ch(crc, v)`, `__tas_crc32cw(crc, v)`, `__tas_crc32cx(crc, v) -> i64`.
10. `__tas_pmull_lo_i64(a, b) -> i64` (and `__tas_pmull_lo`/`hi_i64`) — `pmull v.1q, v.1d, v.1d` low 64 bits for Castagnoli folding.
11. `__tas_sha256h(abcd, efgh, wk) -> v128`, `__tas_sha256h2(efgh, abcd, wk) -> v128`, `__tas_sha256su0(m0, m1) -> v128`, `__tas_sha256su1(m0, m2, m3) -> v128`.

### 6.3 NEON `v128` Intrinsics
12. Load/Store: `__tas_vload(p)`, `__tas_vstore(p, v)`, `__tas_vld3`, `__tas_vst4`, `__tas_vld4`, `__tas_vst3`, `__tas_vdup_16b`, `__tas_vdup_4s`, `__tas_vdup_2d`, `__tas_vmake_2d`, `__tas_vlane_i64`.
13. ALU & Bitwise: `__tas_vadd_16b`, `__tas_vsub_16b`, `__tas_vqsub_16b` (`uqsub v.16b`), `__tas_vadd_4s`, `__tas_vadd_2d`, `__tas_vand`, `__tas_vorr`, `__tas_veor`, `__tas_vbic`, `__tas_vbsl`, `__tas_vshl_16b`, `__tas_vushr_16b`, `__tas_vsli`, `__tas_vsri`.
14. Compare, Permute & Reduction: `__tas_vcmeq_16b`, `__tas_vcmgt_16b`, `__tas_vcmhi_16b`, `__tas_vcmlt0_16b` (`cmlt v.16b, v.16b, #0`), `__tas_vtbl1`, `__tas_vrev32_16b`, `__tas_vext_16b`, `__tas_vshrn4_u64(v) -> i64` (`shrn v.8b, v.8h, #4; fmov x, d`), `__tas_vaddv_16b`, `__tas_vumaxv_16b`, `__tas_vaddp_2d_sum`.

### 6.4 Optional Multi-Core Atomics (for `rt_threads.tas`, Stage-2 only)
15. `__tas_ldar_i64(addr) -> i64`, `__tas_stlr_i64(addr, val)`, `__tas_cas_i64(addr, exp, des) -> i64`, `__tas_yield()`.

---

## 7. Exact Algorithm & Edge-Case Designs for All 8 Stdlib Benchmarks

### 7.1 `churn` (`rt_alloc.tas` + `rt_vec_bytes.tas` + MIR loop opt)
- **Workload**: 500 iterations of `Vec.with_capacity(1_000_000)`, push `(i * 17 + r) % 997`, sum `v[0..n]`, drop `v`. Exact checksum: `248999187750`.
- **Runtime half**:
  - `Vec.with_capacity(n)` calls `rt_alloc(n * 8)` -> hits `g_large_cache` on 499/500 iterations (2 MiB-aligned THP pages, zero kernel faults, ~3 ns).
  - `Vec.push` is a tiny pure `.tas` function (`if v.len == v.cap { __tas_vec_i64_grow(mut v, ...) }; __tas_store_i64(v.data + v.len * 8, x); v.len += 1`) that `compiler/mir_opt.tas` inlines directly into `main`, enabling capacity-check hoisting, affine modulo strength reduction (`rem += 17; if rem >= 997 { rem -= 997 }`), and 4-way/8-way NEON store + NEON `add v.2d` sum.
- **Target**: **< 150 ms** (expected ~105–135 ms on Cortex-X925 @ 3.9 GHz).

### 7.2 `std.hash.crc32c` (`std_crc32c.tas`)
- **API**: `std.hash.crc32c(b: Bytes) -> i64` (returns unsigned 32-bit CRC32C zero-extended to `i64`).
- **Algorithm**:
  1. If `b.len == 0`, return `0`. Init `crc = 0xFFFFFFFF`.
  2. Align pointer to 8 bytes with `__tas_crc32cb`.
  3. While `len >= 4096`: 8 independent 512B streams `c0..c7` (`c0 = crc`, `c1..c7 = 0`), inner loop `i = 0; i < 512; i += 16` issuing 2×8 `__tas_crc32cx` per step, then fold with precomputed Castagnoli (`0x82F63B78`) shift constants for `m*512*8 - 33` bits:
     - `k1 = 0xdd7e3b0c`, `k2 = 0x170076fa`, `k3 = 0x9ef68d35`, `k4 = 0xa51b6135`, `k5 = 0x22c3799f`, `k6 = 0x359674f7`, `k7 = 0x96a1f19b`.
     - `f = __tas_pmull_lo_i64(c0,k7) ^ __tas_pmull_lo_i64(c1,k6) ^ __tas_pmull_lo_i64(c2,k5) ^ __tas_pmull_lo_i64(c3,k4) ^ __tas_pmull_lo_i64(c4,k3) ^ __tas_pmull_lo_i64(c5,k2) ^ __tas_pmull_lo_i64(c6,k1)`
     - `crc = __tas_crc32cx(0, f) ^ c7`.
  4. Tail: 8B loop (`__tas_crc32cx`), then 4B (`__tas_crc32cw`), 2B (`__tas_crc32ch`), 1B (`__tas_crc32cb`).
  5. Return `(crc ^ 0xFFFFFFFF) & 0xFFFFFFFF`.
- **Edge cases**: RFC 3720 vectors (`""` -> `0`, `"123456789"` -> `0xE3069283`, 32×`0x00`, 32×`0xFF`, `0..31`), boundary lengths `0..8192`.
- **Bench checksum (`100M`)**: `2380675165`. Target: `~5.2–5.5 ms`.

### 7.3 `std.crypto.sha256_hex` and `std.crypto.sha256_bytes` (`std_sha256.tas`)
- **API**: `std.crypto.sha256_hex(b: Bytes) -> str` (64-char lowercase hex, NUL-terminated in string slab).
- `std.crypto.sha256_bytes(b: Bytes) -> Bytes` returns 32 owned bytes in digest order. Reassigning `h = std.crypto.sha256_bytes(h)` drops the previous buffer and allocates no strings. A 32-byte input uses fixed single-block padding.
- **Algorithm**:
  1. Initialize FIPS 180-4 `H0..H7` in the 32-byte output buffer or on the stack for hex output.
  2. Full 64B blocks (`full = len >> 6`): call pipelined ARMv8 Crypto SHA-256 block compressor (`sha256h`/`h2`/`su0`/`su1` + `rev32` + `prfm pldl1keep [data + 256]`, loading next 64B block overlapped with final 4 rounds).
  3. Final 1- or 2-block FIPS 180-4 padding in 128B stack `tail`: copy `rem = len & 63` bytes, write `0x80`, choose `pblk = (rem + 1 > 56) ? 2 : 1`, zero up to `tlen - 8`, write 64-bit big-endian bit length `len * 8`, compress `pblk` blocks.
  4. Reverse bytes within each 32-bit word for raw output, or format `H0..H7` to 64 lowercase hex ASCII bytes + `'\0'` in string slab.
- **Edge cases**: `""`, `"abc"`, 56B two-block NIST vector, padding borders `55/56/57/63/64/65/119/120/121/1024/4096/4097/8192`.
- **Bench checksum (`64 MiB`)**: `c46af5af...fc11`. Target: `~37.3 ms` (Cortex-X925 HW latency floor).

### 7.4 `std.encoding.base64_encode` & `base64_decode` (`std_base64.tas`)
- **API**: `base64_encode(b: Bytes) -> Bytes`, `base64_decode(b: Bytes) -> Bytes` (returns empty `Bytes` on ANY RFC 4648 violation).
- **Encode**:
  - Empty -> empty `Bytes`. `olen = ((len + 2) / 3) * 4`, allocate `olen + 32` via `rt_alloc`.
  - NEON 48B->64B loop (`vld3` -> 6-bit unpack -> `vsub(vqsub(x, 51), vcge(x, 26))` -> 1-reg `vtbl1` offset add -> `vst4`).
  - Scalar 3B->4B loop + 1B (`==`) / 2B (`=`) tail.
- **Decode (strict RFC 4648 §3.5)**:
  - Empty or `(len & 3) != 0` -> empty `Bytes`.
  - Validate trailing `=` strictly: `pad = 0, 1, or 2`; reject `=X` at `len - 2` when `src[len - 1] != '='`; `full_end = pad ? len - 4 : len`.
  - NEON 256B (4×64B) & 64B loop: `vld4` -> `hi = v >> 4`, `lo = v & 0x0F`, accumulate `err_acc |= tbl(LO_LUT, lo) & tbl(HI_LUT, hi)` (strictly rejecting `-`/`_`, `=`, whitespace, and all non-base64 bytes!) -> `d = v + tbl(ROLL_LUT, hi + (v == '/'))` -> `vst3`; check `vmaxv(err_acc) != 0` -> free & return empty `Bytes`.
  - Scalar 4B->3B tail using 256-entry `-1/0..63` table.
  - Strict padding tail: for `pad == 2`, reject `(b1 & 0x0F) != 0`; for `pad == 1`, reject `c < 0 || (c & 0x03) != 0`.
- **Edge cases**: `"f"`, `"fo"`, `"foo"`, exhaustive round-trip `0..67` & `199..201`, non-mult-4 lengths, invalid chars (`"!!!!"`, `"Zm9$"`, `'-'`, `'_'`), misplaced `'='` (`"A==="`, `"AA=A"`, `"=AAA"`, `"===="`, `"AAAA=AAA"`), non-zero pad bits (`"Zh=="`, `"Zm9="`).
- **Bench checksum (`32 MiB`)**: `33595392`. Target: `~9.2–9.8 ms`.

### 7.5 `std.sort.i64` (`std_sort.tas`)
- **API**: `std.sort.i64(mut v: Vec[i64])`.
- **Algorithm**:
  1. `n <= 1` -> return; `n <= 32` -> insertion sort.
  2. Single linear scan computing `sorted` flag and `diff = OR_i (a[i] ^ a[0])`. If `sorted || diff == 0`, return immediately.
  3. **Fast path (`ushr(diff, 31) == 0 && n > 65536`)**: L1-resident 128-way IPS4o (`buf[128][32]` = 32 KiB on stack) on bits `[30:24]` + in-place block permutation + 2-pass 12+12 LSD radix sort on bits `[23:0]` (falling back to MSD if a bucket exceeds 65536).
  4. **General 64-bit signed path**: Find highest differing byte `top_byte` (`7..0`). Run in-place MSD radix sort (byte 7 XORs with `0x80` for signed two's-complement ordering — zero full-array sign flip!), dropping to LSD radix sort when subarray `<= 65536` (`12+12` LSD when `max_byte <= 2 && ushr(diff, 24) == 0`), and insertion sort when `<= 32`.
- **Edge cases**: `INT64_MIN`/`INT64_MAX`, cross-sign duplicates, high-bit-only diffs (`<< 56`), single outliers, all-equal, reverse-sorted, lengths `0, 1, 31, 32, 33, 65, 257`.
- **Bench checksum (`2M`)**: `529663518`. Target: `~11.5–11.8 ms`.

### 7.6 `HashMap` (`std_map.tas`)
- **API**: `HashMap.new()`, `HashMap.with_capacity(n)`, `insert(k, v)`, `get(k) -> i64`, `get_or(k, def) -> i64`, `contains(k) -> bool`, `remove(k) -> bool`, `len() -> i64`, `clone`, `free`.
- **Algorithm**:
  - 16-byte NEON SwissTable with single contiguous allocation (`ctrl` padded to 64B + `slots[{key, val}]`), non-power-of-2 group count `ng = ceil(ceil(n * 8 / 7) / 16)`.
  - Hash: SplitMix-style `h = k * 0x9E3779B97F4A7C15; h ^= ushr(h, 30); h *= 0xBF58476D1CE4E5B9; h ^= ushr(h, 27)`.
  - Tag `h2 = h & 0x7F`; group index `g = ushr((ushr(h, 32) & 0xFFFFFFFF) * ng, 32)` (Lemire fast-range, zero modulo!).
  - Control bytes: `0x80` = EMPTY, `0xFE` = DELETED (tombstone), `0x00..0x7F` = FULL `h2`.
  - Group probe uses `__tas_vshrn4_u64(__tas_vcmeq_16b(__tas_vload(grp), __tas_vdup_16b(tag)))` and `__tas_vshrn4_u64(__tas_vcmlt0_16b(__tas_vload(grp)))` -> 64-bit 4-bit-per-lane mask iterated with `ctz(eq) >> 2` and `eq &= ~(15 << tz)`.
  - Tombstone invariant: `insert` tracks `first_avail` (first EMPTY or DELETED slot) while continuing to probe until an EMPTY byte is seen so existing keys past tombstones are updated in-place without duplication! `remove` writes `0x80` + `growth_left++` when group already contains `0x80`, else `0xFE`.
  - Rehash triggers at `growth_left == 0`: if `len * 2 < cap`, rehash at same `ng` (tombstone cleanup); else `ng * 2`.
- **Edge cases**: empty map, zero-valued entries vs missing keys, `INT64_MIN`/`INT64_MAX`/`-1`/`0`, colliding low-bit keys (`i * 65536`), tombstone overwrite preserving `len()`, repeated delete/reinsert cycles.
- **Bench checksum (`mapint`)**: `1500006000000`. Target: `~16–17 ms`.

### 7.7 `BinaryHeap` (`std_heap.tas`)
- **API**: `BinaryHeap.new()`, `BinaryHeap.with_capacity(cap)`, `push(v)`, `pop() -> i64`, `peek() -> i64`, `len() -> i64`, `clone`, `free`.
- **Algorithm**:
  - 0-based 4-ary max-heap. Allocates `(cap + 16) * 8` bytes aligned to `64 B` (or `2 MiB` + `MADV_HUGEPAGE` when `>= 2 MiB`) and sets `data = raw + 56` (`+ 7` `i64`s) so `data[1]` is 64B-aligned and every 4-child group `data[4*i + 1 .. 4*i + 4]` sits in a single 32B half-cache-line.
  - `push`: sift-up `(i - 1) >> 2`.
  - `pop`: Floyd bottom-up sift-down through full 4-child levels (`i < (n - 1) >> 2`), issuing bounds-checked grandchild prefetch (`if gc + 8 < n { __tas_prfm_read(data + gc*8); __tas_prfm_read(data + (gc+8)*8) }`) and branchless 4-way tournament via `__tas_csel_gt`, then tail `< 4` children check, then short sift-up of `last`.
- **Edge cases**: empty `peek() == 0` / `pop() == 0`, exhaustive lengths `0..20` (every 4-ary remainder 0/1/2/3), duplicate `INT64_MIN`/`INT64_MAX`, interleaved push/pop/peek.
- **Bench checksum (`heap`)**: `1701327552`. Target: `~32–33 ms`.

### 7.8 `std.json.parse` (`std_json.tas`)
- **API**: `std.json.parse(Bytes | str) -> JsonDoc`; methods `is_valid() -> bool`, `kind() -> i64` (`1=null, 2=bool, 3=number, 4=string, 5=array, 6=object`), `len() -> i64`, `get_i64(key: str) -> i64`, `at_i64(idx: i64) -> i64`.
- **Algorithm**:
  - Iterative state machine with 512-byte container stack (`0 = array`, `1 = object`); nesting depth `512` valid, `513` rejected.
  - NEON 16-byte string scan via `__tas_vload(p)` checking `"` / `\` / `< 0x20` (`__tas_vcmhi_16b(v20, v)`) / `>= 0x80` (`__tas_vcmlt0_16b(v)`) simultaneously + `__tas_vshrn4_u64(m)`; `ctz(mask) >> 2` jumps straight to special byte.
  - Full RFC 3629 raw UTF-8 validator (rejecting overlongs `0xC0..0xC1`, UTF-8 surrogates `0xED 0xA0..0xBF`, `> U+10FFFF` `0xF4 0x90..`, stray continuations, truncated sequences).
  - Full RFC 8259 `\uXXXX` validator (rejecting lone high `D800..DBFF` without `\uDC00..DFFF`, rejecting lone low `DC00..DFFF`, rejecting bad escapes like `\x`).
  - Strict number validator (no leading zeros `[01]`, no trailing dot `[1.]`, no incomplete exponent `[1e+]`, overflow-safe large integers still valid RFC 8259 while recording exact `i64` values when in `[INT64_MIN, INT64_MAX]`).
  - Sparse root index (`sp == 1`): records integer values for top-level object keys (unescaped, NUL-safe length-tracked, reverse scan so last duplicate key wins) and top-level array indices (binary search in `at_i64`).
- **Bench checksum (`json`)**: `100000`. Target: `~8.0–8.5 ms`.

---

## 8. Optional Multi-Core Runtime (`rt_threads.tas`, Stage-2 Only)

- Completely dead-stripped / never initialized under `--glitchless`.
- Uses `sched_getaffinity(0, 128, mask)` to count allowed CPUs, `clone(CLONE_THREAD_FLAGS, stack_top, ...)` to spawn persistent worker threads with 64 KiB `mmap` stacks, and `futex(FUTEX_WAIT_PRIVATE / FUTEX_WAKE_PRIVATE)` for low-latency work dispatch barriers.
