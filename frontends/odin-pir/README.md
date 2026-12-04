# `odin-pir` — Zero-Upstream-Edits Odin Checked-AST → PIR v1.0.0 Backend

`odin-pir` compiles [Odin](https://odin-lang.org) source code directly from unmodified upstream [`odin-lang/Odin`](https://github.com/odin-lang/Odin)'s C++ frontend (lexer, parser, type checker, constant evaluator, polymorphic instantiation, `base:`/`core:`/`vendor:` collection resolution, and minimum-dependency graph) into **PIR v1.0.0 HIR** — with **zero LLVM dependency** — and hands the resulting module to `pirc` for HIR/LIR verification, optimization, sanitizer interpretation, or native code generation across all `pirc` targets.

## Architecture: Staying in Sync with Upstream `Odin`

Mirroring `frontends/hare-pir`, `frontends/c3-pir`, `frontends/zig-pir`, and `frontends/blaise-pir`, **no upstream Odin files are vendored or modified in this repository**:

1. `frontends/odin-pir/Makefile` clones unmodified upstream `odin-lang/Odin` (pinned to `ODIN_VERSION`, default `dev-2026-12`) into gitignored `build/upstream/odin` (or uses `ODIN_SRC=/path/to/Odin`).
2. `src/main.cpp` unity-includes Odin's pure C++ frontend (`common.cpp`, `tokenizer.cpp`, `big_int.cpp`, `big_rat.cpp`, `exact_value.cpp`, `build_settings.cpp`, `parser.cpp`, `checker.cpp`) with a 4-line generated `llvm-config.h` stub — **completely bypassing** `llvm_backend*.cpp` and linking **zero LLVM libraries**.
3. `src/pir_types.cpp` maps Odin types directly to PIR v1.0.0 scalars (`i8`..`i128`, `f16`/`f32`/`f64`, `ptr`) and explicit-offset structural layouts (`layout(size S, align A) { ... }`), C-ABI `byval`/`retbuf`/`signext`/`zeroext`/`...` signatures, and implicit `context` pointer passing.
4. `src/pir_const.cpp` serializes `ExactValue` constants, global initializers + symbol relocations, and runtime `Type_Info` / `runtime.type_table` metadata.
5. `src/pir_expr.cpp`, `src/pir_stmt.cpp`, `src/pir_builtins.cpp`, and `src/pir_module.cpp` lower Odin's checked AST into verified PIR v1.0.0 HIR (including `__$startup_runtime` / `__$cleanup_runtime` hooks for dynamic global initializers and `@(init)`/`@(fini)` procedures), then invoke `pirc` and the system linker.

To track a newer upstream Odin release, set `ODIN_SRC=/path/to/Odin` (or bump `ODIN_VERSION` in `Makefile`) and rebuild; only the bridge files in `frontends/odin-pir/` live in this repository.

## Quick Start

```sh
# From repository root:
make && make odin-pir

# Emit PIR v1.0.0 HIR text:
./frontends/odin-pir/bin/odin-pir --emit-pir tests/odin/01_arith_and_bits.odin

# Verify HIR and execute in pirc's LIR sanitizer interpreter:
./frontends/odin-pir/bin/odin-pir --verify-hir tests/odin/01_arith_and_bits.odin
./frontends/odin-pir/bin/odin-pir --interp -O2 tests/odin/01_arith_and_bits.odin

# Compile and run a native executable via pirc:
./frontends/odin-pir/bin/odin-pir -O2 tests/odin/01_arith_and_bits.odin -o /tmp/odin_01
/tmp/odin_01

# Cross-compile to any pirc target (e.g., x86_64 macOS or RISC-V 64):
./frontends/odin-pir/bin/odin-pir --target=x86_64-apple-darwin -O2 tests/odin/01_arith_and_bits.odin -o /tmp/odin_01_x64
./frontends/odin-pir/bin/odin-pir --target=riscv64-unknown-linux-gnu -O2 -S tests/odin/01_arith_and_bits.odin -o /tmp/odin_01_rv64.s

# Run the full Odin -> PIR test suite:
make test-odin
```

## CLI Options

- `--emit-pir` — Emit PIR v1.0.0 HIR text (to stdout or `-o <file>`)
- `--verify-hir` — Run `pirc --verify-hir` on emitted PIR
- `--interp` — Execute via `pirc --interp`
- `-S | --emit-asm` — Emit target assembly via `pirc`
- `-c` — Emit native object file (`.o`) via `pirc`
- `-O0 | -O1 | -O2` — `pirc` optimization level
- `--target=<triple>` — PIR target triple (default: host triple)
- `--odin-root=<dir>` — Override Odin root directory (defaults to upstream clone)
- `--pirc=<path>` — Override `pirc` binary path (or set `$PIRC`)
- `-g | --debug` — Emit PIR `file`/`loc` debug locations
- `-o | --output <path>` — Output file path
- `-l<lib>` — Extra link library
- `-D <name>[=<val>]` / `-define:<name>=<val>` — Define compile-time `#config` value
- `-collection:<name>=<dir>` — Register custom library collection
- `--no-bounds-check` — Disable runtime bounds/type-assertion checks
- `--no-entry` — Compile without requiring an entry point

## Layout

- `Makefile` — Clones unmodified upstream Odin (or uses `ODIN_SRC`), builds `libtommath.o`, and links `bin/odin-pir` with zero LLVM dependency
- `src/pir_internal.hpp` — Shared bridge state, `PirBuf`, `PirVal`, `PirFunc`, `PirGen`, and declarations
- `src/pir_writer.cpp` — Growable buffer, PIR symbol/string quoting, lossless IEEE 754 float formatting, and `pirc --print-target-info` → Odin `TargetMetrics` mapping
- `src/pir_types.cpp` — Odin `Type*` → PIR scalar/layout/C-ABI signature lowering
- `src/pir_const.cpp` — `ExactValue` / compound constant blob serializer, relocations, and runtime `Type_Info` / `runtime.type_table` generation
- `src/pir_builtins.cpp` — Built-in procedures (`len`, `cap`, `size_of`, `align_of`, `typeid_of`, `type_info_of`, `min`, `max`, `abs`, `clamp`, `complex`, `quaternion`, `swizzle`, `raw_data`, `expand_values`) and `base:intrinsics` (bitops, overflow/saturating arithmetic, atomics/fences, volatile/unaligned memory, SIMD, matrices)
- `src/pir_expr.cpp` — Expressions, lvalues, bitfields, swizzles, conversions, type assertions, `or_else`/`or_return`/`or_break`/`or_continue`, and direct/indirect/variadic/default/named calls
- `src/pir_stmt.cpp` — Statements, parallel swaps, range loops (ranges, arrays, slices, dynamic arrays, UTF-8 strings, enums, `#reverse`), native PIR `switch.<I>` with inclusive ranges, type-switch, lexical LIFO `defer`, and procedure body emission
- `src/pir_module.cpp` — Deterministic symbol mangling, globals/TLS, `__$startup_runtime`/`__$cleanup_runtime`, and worklist driver
- `src/main.cpp` — Unity build entry point & CLI driver invoking unmodified upstream Odin frontend → PIR codegen → `pirc` / linker

## Declarative Bootstrapper (`boot/odin.pbl`)

A standalone zero-dependency declarative Odin → PIR v1.0.0 HIR bootstrapper specification also lives at [`boot/odin.pbl`](../../boot/odin.pbl) for use with `pirboot` (`make test-pirboot`).
