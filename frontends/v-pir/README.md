# `v-pir` — Zero-Upstream-Edits V 0.5.3 SSA → PIR v1.0.0 Backend

`v-pir` compiles [V](https://vlang.io/) source code directly from upstream [`vlang/v`](https://github.com/vlang/v)'s **SSA Intermediate Representation (`v.ssa.Module`)** into **PIR v1.0.0 HIR**, analogous to V's built-in ARM64, AMD64, and WebAssembly SSA backends, and hands the resulting PIR module to `pirc` for verification, optimization, LIR interpretation, or native code generation across all `pirc` targets.

## Architecture: Staying in Sync with Upstream V

Mirroring `frontends/zig-pir`, `frontends/nim-pir`, `frontends/c3-pir`, and `frontends/hare-pir`, **no upstream V frontend files are vendored or modified in this repository**:

1. `frontends/v-pir/Makefile` clones unmodified upstream `vlang/v` (pinned to `V_VERSION`, default `0.5.3`) into gitignored `build/upstream/v` (or uses `V_SRC=/path/to/v`), and bootstraps `v` purely from C via upstream `vlang/vc` (zero prebuilt V binary required).
2. `src/frontend.v` links directly against unmodified upstream V's compiler library modules (`v.pref`, `v.flat`, `v.parser`, `v.types`, `v.transform`, `v.markused`, `v.ssa`, `v.ssa.optimize`), running V's full parser, recursive module importer (`vlib/builtin`, `vlib/builtin/closure`, stdlib & local modules), semantic type checker, AST transformer, generic monomorphizer, dead-code pruner, and SSA builder (`ssa.build_with_options`).
3. `src/pir_types.v` maps `ssa.TypeStore` scalars (`i8`..`i128`, `f16`/`f32`/`f64`, `ptr`), structs, unions, packed structs, probed C structs, fixed arrays, and deduplicated `.sig` descriptors to PIR v1.0.0 `.type` (`layout` / `array(N, T)`) definitions and symmetric C-ABI `byval`/`retbuf` signatures.
4. `src/pir_codegen.v` lowers `ssa.Module` functions, globals, deduplicated V/C string literals, PIR block-argument phis, `switch`, atomics/fences, C variadics, `math.bits` wide-integer intrinsics, `@[export]` aliases, and `-g` `.file`/`.loc` debug locations into portable PIR v1.0.0 HIR text via `src/pir_writer.v`.
5. `src/main.v` invokes `pirc` (for `--verify-hir`, `--interp`, `-S`, `-c`, or native object emission) and links executables with the system C toolchain (`-lm -lpthread`).

To track a newer upstream V release, set `V_SRC=/path/to/v` (or bump `V_VERSION` in `Makefile`) and rebuild; only the bridge files in `frontends/v-pir/` live in this repository.

## Quick Start

```sh
# From repository root:
make && make v-pir

# Emit PIR v1.0.0 HIR text:
./frontends/v-pir/bin/v-pir --emit-pir tests/v/01_arith_and_bits.v

# Verify HIR and execute a freestanding V test in pirc's LIR sanitizer interpreter:
./frontends/v-pir/bin/v-pir --verify-hir tests/v/01_arith_and_bits.v
./frontends/v-pir/bin/v-pir --no-builtin --interp -O2 tests/v/17_freestanding_interp.v

# Compile and run a native executable via pirc (including V stdlib):
./frontends/v-pir/bin/v-pir -O2 tests/v/15_std_library.v -o /tmp/v_std_test
/tmp/v_std_test

# Cross-compile to any pirc target (e.g., x86_64 macOS or RISC-V 64):
./frontends/v-pir/bin/v-pir --target=x86_64-apple-darwin -O2 tests/v/15_std_library.v -o /tmp/v_std_x64
./frontends/v-pir/bin/v-pir --target=riscv64-unknown-linux-gnu -O2 -S tests/v/04_fns_mut_and_recursion.v -o /tmp/04_rv64.s

# Run the full differential V -> PIR test suite (compared byte-for-byte against upstream v):
make test-v
```

## CLI Options

- `--emit-pir` — Emit PIR v1.0.0 HIR text (to stdout or `-o <file>`)
- `--dump-ssa` — Dump upstream `v.ssa.Module` IR to stderr
- `--verify-hir` — Run `pirc --verify-hir` on emitted PIR
- `--interp` — Execute via `pirc --interp` (supported for freestanding `--no-builtin` modules)
- `-S | --emit-asm` — Emit target assembly via `pirc`
- `-c` — Emit native object file (`.o`) via `pirc`
- `-O0 | -O1 | -O2 | -O3` — `pirc` optimization level (default: `-O0`)
- `-prod` — Run upstream V's `v.ssa.optimize` pass plus `pirc -O2`
- `--target=<triple>` — PIR target triple (default: host triple)
- `--vroot=<dir>` — Override upstream V root directory (or set `$VROOT`)
- `--pirc=<path>` — Override `pirc` binary path (or set `$PIRC`)
- `--no-builtin` — Skip loading `vlib/builtin` (minimal freestanding mode)
- `-enable-globals` — Allow V `__global` declarations
- `-d <sym> | --define=<sym>` — Define V compile-time flag
- `-p <dir> | --path=<dir>` — Add module search directory
- `-g | --debug` — Emit PIR `.file`/`.loc` debug locations
- `-o | --output <path>` — Output file path
- `-l<lib>` — Extra linker library

## Layout

- `Makefile` — Clones & bootstraps unmodified upstream V `0.5.3` (or uses `V_SRC`) and builds `bin/v-pir`
- `src/main.v` — CLI driver invoking upstream V frontend → `PirCodegen` → `pirc` / linker
- `src/frontend.v` — Unmodified upstream V frontend driver (`v.parser`, `v.types`, `v.markused`, `v.transform`, `v.ssa`, `v.ssa.optimize`)
- `src/pir_writer.v` — PIR v1.0.0 text formatting, symbol quoting, byte escaping, lossless IEEE 754 float literals
- `src/pir_types.v` — `ssa.TypeStore` → PIR `.type` (`layout`/`array`)/scalar/`.sig` lowering and C libc ABI metadata
- `src/pir_codegen.v` — `ssa.Module` → PIR v1.0.0 HIR code generator

## Scope Notes

- Supports V integers (`i8`..`i64`, `u8`..`u64`, `int`, `uint`, `isize`, `usize`), floats (`f32`/`f64` + `math`), structs (defaults, embedded structs, methods, operator overloading, large aggregates), fixed & dynamic arrays (`<<`, slicing, `.filter()`, `.map()`, `.sort()`), strings & interpolation (with format specifiers & UTF-8 runes), maps (wyhash + `in`/`delete`/iteration), enums & `@[flag]` enums, sum types (`match`/`is`), interfaces & dynamic dispatch, Option (`?T`/`or`/`?`) & Result (`!T`/`error`/`!`), generics & comptime (`$if`/`$for`/`typeof`), closures & first-class function pointers, `defer` (LIFO + early return), labeled loops, `const` & `fn init()`, atomics/fences, C FFI (`fn C.*`, pointers, C variadics), multi-module projects, and upstream V standard library modules (`math`, `math.bits`, `strings`, `arrays`, `encoding.hex`, etc.).
- Inline `asm` blocks in user code are intentionally rejected with a clear diagnostic because PIR v1.0.0 excludes inline SSA assembly (`docs/PIR.md` §1.3); stdlib `math.bits.{mul_64,mul_add_64,div_64}` are lowered portably to PIR's native `mul_wide_u`, `add_carry`, and `i128` operations.
