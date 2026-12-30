# TAS Stage-0 Language & Built-in API Specification (Phase 0 Freeze)

This document freezes the exact syntax, type system, semantics, and built-in APIs supported by the TAS C11 Stage-0 seed compiler for writing the self-hosted `.tas` compiler (`compiler/`) and native runtime/stdlib (`stdlib/`).

All features below are implemented identically across:
- AST evaluator (`tas test`, `tas run --unopt`, Stage 3 PE when pure)
- C11 native backend (`tas build --no-pe`, `tas build --glitchless`, and dynamic programs)

---

## 1. Core Semantics (Unchanged from TAS 0.114.514.1)

- **Integers**: `i64` is two's-complement 64-bit signed with wrapping `+`, `-`, `*`, unary `-`; `/` and `%` trap on divisor `0` and wrap `INT64_MIN / -1 == INT64_MIN`, `INT64_MIN % -1 == 0`.
- **Shifts**: `<<` and `>>` (arithmetic right shift) mask the shift count with `& 63`.
- **Parameters**:
  - Value parameters (`x: T`) have value semantics (containers/structs with owned heap buffers are deep-copied on variable binding/assignment; passed by value).
  - Mutable parameters (`mut x: T`, called with `f(mut x)`) pass a live reference; mutations are immediately visible to the caller (including aliased `f(mut a, mut a)`).
  - `mut s.field` is supported for passing a struct field by live reference.
- **Control flow**: `if ... { } else if ... { } else { }`, `while cond { }`, `for i in lo..hi { }`, `for i in lo..=hi { }`, `match expr { ... }`, `return [expr]`, `become fn(args...)`, plus `break` and `continue` (see §3).
- **Comments**: `// line` and nestable `/* block */`.
- **Integer literals**: decimal with optional `_` separators (`1_000_000`), hex (`0xdead_beef`).
- **String literals**: NUL-terminated UTF-8/byte strings with escapes `\n`, `\t`, `\r`, `\"`, `\\`, `\0`, `\xHH` (two hex digits). Note: because `str` is NUL-terminated in Stage-0, use `Bytes` for binary buffers containing embedded `0` bytes.

---

## 2. Structs

### 2.1 Declaration
```tas
pub struct Span {
    start: i64,
    len: i64,
    file: str,
}

struct MirBuilder {
    ops: Vec[i64],
    code: Bytes,
    names: StrVec,
    sym: StrMap,
    next_vreg: i64,
}
```
- `[pub] struct Name { field: Type, ... }` (fields separated by `,`, `;`, or newline; trailing comma optional).
- Allowed field types: `i64`, `bool`, `str`, `Vec[i64]`, `Bytes`, `StrVec` / `Vec[str]`, `HashMap`, `StrMap`, `BinaryHeap`, `JsonDoc`, `Enum`, and other `Struct` types (by value; recursive structs are not allowed—use SOA indices in `Vec[i64]`).
- Recommended architecture for compiler IR/AST: **SOA (Struct-of-Arrays)** with `Vec[i64]` / `StrVec` fields inside a builder struct.

### 2.2 Construction, Field Access, Mutation & Passing
```tas
var b = MirBuilder {
    ops: Vec.new(),
    code: Bytes.with_capacity(256),
    names: StrVec.new(),
    sym: StrMap.new(),
    next_vreg: 0,
}

let n = b.next_vreg
b.next_vreg = n + 1
b.next_vreg += 1        // +=, -=, *= supported on i64 fields
b.ops.push(42)          // in-place method calls on container fields
b.ops[0] = 99           // index assign on container fields
let x = b.ops[0]        // index read on container fields
```
- Struct literals `Name { field: expr, ... }` accept fields in any order. Omitted fields are default-initialized (`0`, `false`, `""`, empty containers).
- Struct literals are disallowed directly in `if`/`while`/`for`/`match` headers without parentheses (same disambiguation rule as Rust; wrap in `(Name { ... })` if ever needed in a condition).
- `mut s: Name` passes `s` by live reference; field reads/writes (`s.field`, `s.field = v`, `s.ops.push(...)`, `s.ops[i] = v`) mutate the caller's struct directly.
- Structs can be returned from functions (`fn make_builder() -> MirBuilder`).
- Chained field access and assignment (`a.b.c`, `a.b.c = x`, `a.b.vec.push(v)`, `a.b.vec[i] = v`) are supported.

---

## 3. Loop Control (`break` / `continue`)

- `break` exits the innermost enclosing `while` or `for` loop.
- `continue` skips to the next iteration of the innermost enclosing `while` or `for` loop (re-evaluating the `while` condition or advancing the `for` induction variable safely, including `for i in a..=INT64_MAX`).
- All local owned containers/structs declared inside the loop body are properly cleaned up on `break` and `continue`.
- `else if` chains work natively.

---

## 4. Bitwise & Unsigned 64-bit Primitives

Global built-in functions (operating on the 64-bit bit-pattern of `i64`):

| Function | Signature | Semantics |
|---|---|---|
| `ushr(a, n)` | `(i64, i64) -> i64` | Logical (zero-fill) right shift; shift count masked with `n & 63` |
| `ult(a, b)` | `(i64, i64) -> bool` | Unsigned `<` (`(u64)a < (u64)b`) |
| `ule(a, b)` | `(i64, i64) -> bool` | Unsigned `<=` |
| `ugt(a, b)` | `(i64, i64) -> bool` | Unsigned `>` |
| `uge(a, b)` | `(i64, i64) -> bool` | Unsigned `>=` |
| `udiv(a, b)` | `(i64, i64) -> i64` | Unsigned 64-bit division; traps if `b == 0` |
| `umod(a, b)` | `(i64, i64) -> i64` | Unsigned 64-bit remainder; traps if `b == 0` |
| `umulh(a, b)` | `(i64, i64) -> i64` | High 64 bits of unsigned `64x64 -> 128` multiply |
| `clz(x)` | `(i64) -> i64` | Count leading zero bits; `clz(0) == 64` |
| `ctz(x)` | `(i64) -> i64` | Count trailing zero bits; `ctz(0) == 64` |

---

## 5. Built-in Types & Compiler Primitives

### 5.1 `str` (Immutable String)
- Instance methods:
  - `s.len() -> i64`: byte length
  - `s.byte_at(i: i64) -> i64`: unsigned byte value `0..255` at index `i` (traps if `i < 0 || i >= s.len()`)
- Static functions on `str`:
  - `str.slice(s: str, lo: i64, hi: i64) -> str`: substring `[lo, hi)` (clamps `lo < 0` to `0`, `hi > len` to `len`; returns `""` if `lo >= hi`)
  - `str.eq(a: str, b: str) -> bool`: byte-exact equality (also `a == b`, `a != b`)
  - `str.concat(a: str, b: str) -> str`: concatenation `a + b`
  - `str.from_bytes(b: Bytes) -> str`: creates a `str` copy of `b[0..b.len()]`
  - `str.from_i64(x: i64) -> str`: decimal string of signed `i64` (safe on `INT64_MIN`)
  - `str.starts_with(s: str, prefix: str) -> bool`
  - `str.ends_with(s: str, suffix: str) -> bool`

### 5.2 `Bytes` (Resizable Byte Buffer)
- Constructors:
  - `Bytes.new() -> Bytes`
  - `Bytes.with_capacity(n: i64) -> Bytes`
  - `Bytes.zeroed(n: i64) -> Bytes`
- Methods & indexing:
  - `b.len() -> i64`
  - `b[i] -> i64` (`0..255`), `b[i] = v` (`v & 255`)
  - `b.push(byte: i64)` (appends `byte & 255`)
  - `b.push_u32_le(v: i64)` (appends low 32 bits of `v` in little-endian order)
  - `b.push_u64_le(v: i64)` (appends 64 bits of `v` in little-endian order)
  - `b.push_bytes(other: Bytes)` (appends all bytes of `other`; safe when `other` aliases `b`)
  - `b.push_str(s: str)` (appends all bytes of `s`, excluding NUL)
  - `b.set_u32_le(off: i64, v: i64)` (overwrites 4 little-endian bytes at `off`; traps if `off < 0 || off + 4 > b.len()`)
  - `b.set_u64_le(off: i64, v: i64)` (overwrites 8 little-endian bytes at `off`; traps if `off < 0 || off + 8 > b.len()`)

### 5.3 `Vec[i64]` (Resizable `i64` Vector)
- Constructors:
  - `Vec.new() -> Vec[i64]`
  - `Vec.with_capacity(n: i64) -> Vec[i64]`
  - `Vec.zeroed(n: i64) -> Vec[i64]` (length `n`, all zeros)
- Methods & indexing:
  - `v.push(x: i64)`
  - `v.pop() -> i64` (removes and returns last element; traps if empty)
  - `v.clear()` (sets `len = 0`, keeps capacity)
  - `v.len() -> i64`
  - `v[i] -> i64`, `v[i] = x`

### 5.4 `StrVec` / `Vec[str]` (Resizable `str` Vector)
- Type annotations `StrVec` and `Vec[str]` are identical synonyms.
- Constructors:
  - `StrVec.new() -> StrVec`
  - `StrVec.with_capacity(n: i64) -> StrVec`
- Methods & indexing:
  - `sv.push(s: str)`
  - `sv.pop() -> str` (traps if empty)
  - `sv.clear()`
  - `sv.len() -> i64`
  - `sv[i] -> str`, `sv[i] = s`

### 5.5 `HashMap` (`i64 -> i64`) & `StrMap` (`str -> i64`)
- `HashMap` (existing `i64 -> i64`):
  - `HashMap.new()`, `HashMap.with_capacity(n)`
  - `m.insert(k: i64, v: i64)`, `m.get(k: i64) -> i64` (`0` if missing), `m.get_or(k: i64, def: i64) -> i64`, `m.contains(k: i64) -> bool` (alias `m.has(k) -> bool`), `m.remove(k: i64) -> bool`, `m.len() -> i64`
- `StrMap` (`str -> i64`):
  - `StrMap.new() -> StrMap`, `StrMap.with_capacity(n: i64) -> StrMap`
  - `m.insert(k: str, v: i64)`
  - `m.get(k: str) -> i64` (`0` if missing)
  - `m.get_or(k: str, def: i64) -> i64`
  - `m.has(k: str) -> bool` (alias `m.contains(k: str) -> bool`)
  - `m.len() -> i64`

---

## 6. CLI Arguments, Compiler I/O & Multi-File Imports

### 6.1 CLI Arguments (marks program dynamic, skips Stage 3 PE)
- `args.count() -> i64`: number of user arguments (excluding `argv[0]`)
- `args.i64(idx: i64) -> i64`: parses `argv[idx + 1]` as base-10 `i64`; exits 1 on out-of-range or invalid integer
- `args.str(idx: i64) -> str`: returns `argv[idx + 1]` as `str`; exits 1 if `idx < 0 || idx >= args.count()`

### 6.2 File & Diagnostic I/O (`std.io.*`, marks program dynamic, skips Stage 3 PE)
- `std.io.file_exists(path: str) -> bool`: returns `true` if `path` exists and is readable, `false` otherwise
- `std.io.read_file(path: str) -> Bytes`: reads entire file into `Bytes`; exits 1 on error
- `std.io.read_file_str(path: str) -> str`: reads entire file into `str`; exits 1 on error (check `std.io.file_exists(path)` first when probing optional files)
- `std.io.write_bytes(path: str, b: Bytes) -> bool`: writes `b` to `path` (mode `0644`); returns `true` on success, `false` on error
- `std.io.write_exec(path: str, b: Bytes) -> bool`: writes `b` to `path` and sets executable permissions (`0755`); returns `true` on success, `false` on error
- `std.io.eprintln(val)`: prints `str`, `i64`, or `bool` followed by `\n` to `stderr`

### 6.3 Multi-File `use` Loader
- Built-in stdlib imports (unchanged): `use std.io`, `use std.hash`, `use std.crypto`, `use std.encoding`, `use std.sort`, `use std.json`.
- Local file imports:
  ```tas
  use "mir.tas"
  use "a64_enc.tas"
  use "../stdlib/rt_linux.tas"
  ```
- Resolution & deduplication:
  - String paths in `use "rel/path.tas"` are resolved relative to the directory of the file containing the `use` statement.
  - Files are canonicalized and deduplicated: each file is parsed at most once (diamond and cyclic imports are handled cleanly without duplication or infinite loops).
  - All `struct`, `enum`, `fn`, and `test` declarations from imported files are merged into a single flat program namespace (use short module prefixes on function/struct names, e.g., `mir_*`, `a64_*`, `elf_*`, `rt_*`).
  - Works across `tas build`, `tas run`, `tas inspect`, `tas test`, and `tas diff`.

---

## 7. Raised Compiler Limits

- Top-level `fn`, `struct`, `enum`, `test` counts: dynamically grown (no fixed cap).
- Struct fields, enum variants, match arms: dynamically grown (no fixed cap).
- Function parameters & call arguments: up to `64`.
- Local variables per function (`codegen_c` / PE): up to `4096`; PE recursion depth up to `512`.
