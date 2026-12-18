# `hare-pir` — Zero-Upstream-Edits Hare Checked-AST → PIR v1.0.0 Backend

`hare-pir` compiles [Hare](https://harelang.org) source code directly from upstream [`harec`](https://git.sr.ht/~sircmpwn/harec)'s type-checked AST (`struct unit`, `struct declaration`, `struct expression`, `struct type`) into **PIR v1.0.0 HIR** — with **zero QBE dependency** — and hands the resulting module to `pirc` for HIR/LIR verification, optimization, sanitizer interpretation, or native code generation across 64-bit little-endian `pirc` targets.

## Architecture: Staying in Sync with Upstream `harec`

Mirroring `frontends/zig-pir` and `frontends/blaise-pir`, **no upstream `harec` files are vendored or modified in this repository**:

1. `frontends/hare-pir/Makefile` clones unmodified upstream `harec` (`HAREC_VERSION`, e.g., `0.26.3`) into gitignored `build/upstream/harec` (or uses `HAREC_SRC`).
2. Only `harec`'s **13 pure frontend files** (`lex.c`, `parse.c`, `check.c`, `eval.c`, `expr.c`, `types.c`, `type_store.c`, `typedef.c`, `scope.c`, `mod.c`, `identifier.c`, `utf8.c`, `util.c`) are compiled and linked — `harec`'s QBE backend (`gen.c`, `genutil.c`, `qbe.c`, `qinstr.c`, `qtype.c`, `emit.c`) is completely bypassed and not even compiled.
3. `src/main.c` drives `harec`'s unmodified frontend (`lex_init` → `parse` → `check` → optional `emit_typedefs`), then invokes `gen_pir` and `pirc`.
4. `src/pir_types.c` maps Hare types directly to PIR v1.0.0 scalar types (`i8`..`i64`, `f32`/`f64`, `ptr`, `va_list`) and structural aggregates (`.type` `layout`, slice `struct` (`ptr`, `i64`, `i64`), `array(N, T)`, `union`, tagged-union ABI layouts, and deduplicated `.sig` descriptors).
5. `src/gen_pir.c` lowers Hare's checked expressions directly into idiomatic PIR v1.0.0 HIR (`switch.<I>`, `alloca va_list` / `va_start` / `va_arg` / `va_arg_buf` / `va_copy` / `va_end`, `byval`/`retbuf`, `ptr_add`, `memcpy`/`memmove`/`memset`, `.file`/`.loc` debug locations, `.tls`, and `.init_array`/`.fini_array`).
6. `runtime/hare_pir_rt.c` provides a portable strict-C99 implementation of Hare's compiler-required `rt.*` primitives (`rt.abort`, `rt.abort_fixed`, `rt.ensure`, `rt.unensure`, `rt.malloc`, `rt.free`, `rt.memcpy`, `rt.memmove`, `rt.memset`, `rt.strcmp`), while `runtime/hare_pir_rt_interp.pir` provides a pure-PIR runtime for `pirc --interp`.

To track a newer upstream `harec` release, bump `HAREC_VERSION` (or set `HAREC_SRC=/path/to/harec`) and rebuild; only the bridge files in `frontends/hare-pir/` live in this repository.

## Quick Start

```sh
# From repository root:
make && make hare-pir

# Emit PIR v1.0.0 HIR text:
./frontends/hare-pir/bin/hare-pir --emit-pir tests/hare/01_arith_and_bits.ha

# Verify HIR and execute in pirc's LIR sanitizer interpreter:
./frontends/hare-pir/bin/hare-pir --verify-hir tests/hare/01_arith_and_bits.ha
./frontends/hare-pir/bin/hare-pir --interp -O2 tests/hare/01_arith_and_bits.ha

# Compile and run a native executable via pirc:
./frontends/hare-pir/bin/hare-pir -O2 tests/hare/09_tagged_and_match.ha -o /tmp/tagged_test
/tmp/tagged_test

# Cross-compile to any 64-bit little-endian pirc target (e.g., x86_64 macOS or RISC-V 64):
./frontends/hare-pir/bin/hare-pir --target=x86_64-apple-darwin -O2 tests/hare/01_arith_and_bits.ha -o /tmp/01_x64
./frontends/hare-pir/bin/hare-pir --target=riscv64-unknown-linux-gnu -O2 -S tests/hare/01_arith_and_bits.ha -o /tmp/01_rv64.s

# Run the full Hare -> PIR test suite:
make test-hare
```

## CLI Options

- `--emit-pir` — Emit PIR v1.0.0 HIR text (to stdout or `-o <file>`)
- `--verify-hir` — Run `pirc --verify-hir` on emitted PIR
- `--interp` — Execute via `pirc --interp` (bundled with `runtime/hare_pir_rt_interp.pir`)
- `-S | --emit-asm` — Emit target assembly via `pirc`
- `-c` — Emit native object file (`.o`)
- `-O0 | -O1 | -O2 | -O3` — `pirc` optimization level (default: `-O0`)
- `--target=<triple>` — PIR target triple (default: host triple)
- `--pirc=<path>` — Override `pirc` binary path (or set `$PIRC`)
- `-g | --debug` — Emit PIR `.file`/`.loc` debug locations
- `-o | --output <path>` — Output file path
- `-l<lib>` — Extra link library
- `--no-rt` — Do not auto-link `runtime/hare_pir_rt.c`
- `--no-main-wrapper` — Do not wrap Hare `export fn main() void` in C `int main()`
- `-a <arch>`, `-D <def>`, `-M <path>`, `-m <sym>`, `-N <ns>`, `-T`, `-t <typedefs>`, `-v` — Upstream `harec`-compatible frontend flags

## Layout

- `Makefile` — Clones unmodified upstream `harec` (or uses `HAREC_SRC`), compiles its 13 pure frontend files, and links `bin/hare-pir`
- `src/main.c` — CLI driver invoking upstream `harec` frontend → `gen_pir` → `pirc`
- `src/pir_writer.h`, `src/pir_writer.c` — PIR v1.0.0 text formatting, symbol quoting, and byte escaping
- `src/pir_types.h`, `src/pir_types.c` — Hare `struct type` → PIR scalar/aggregate/ABI/signature lowering
- `src/gen_pir.h`, `src/gen_pir.c` — Direct Hare checked-AST (`struct unit`) → PIR v1.0.0 HIR code generator
- `runtime/hare_pir_rt.c` — Portable C99 runtime matching Hare's `rt.*` ABI
- `runtime/hare_pir_rt_interp.pir` — Pure-PIR runtime for `pirc --interp`

## Scope Notes

- **Target limitation:** Requires a **64-bit little-endian** target (`x86_64`, `aarch64`, `riscv64`, `powerpc64le`, `mips64el`, `loongarch64`, `wasm64`), per the Hare language and upstream `harec` ABI assumptions; 32-bit, 16-bit/8-bit, and big-endian targets are rejected with a diagnostic.
- Supports Hare scalar types (`i8`..`i64`, `u8`..`u64`, `int`, `uint`, `size`, `uintptr`, `f32`, `f64`, `bool`, `rune`, `void`, `done`, `nomem`, `never`), pointers & nullable pointers, strings (`==`/`!=`/`len`), bounded/unbounded/expandable arrays, slices (`alloc`/`free`/`append`/`insert`/`delete`/subslicing/slice assignment), structs (embedded, `@packed`, autofill, `@undefined`), unions, tuples & tuple unpacking, enums, type aliases, tagged unions (including nested/subset matching, `match`, `if let`, `is`, `as`, error propagation `?`/`!`), `switch` (via native PIR `switch.<I>` for integer/enum/rune/bool), loops (`for` accumulator, `for ..` value/pointer/iterator, `else`, labeled `break`/`continue`/`yield`), `defer`, function pointers, Hare variadics (`T...`), C variadics (`vastart`/`vaarg`/`vaend` via native PIR `va_list`), `@init`/`@fini`/`@test`, `@threadlocal`, `@symbol` C FFI (`byval`/`retbuf`/varargs), `static let`, `-D` defines, and multi-module compilation (`-t` typedefs + `HARE_TD_*`).
