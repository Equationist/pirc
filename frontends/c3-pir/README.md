# `c3-pir` — Zero-Upstream-Edits C3 Frontend → PIR v1.0.0 Backend

`c3-pir` compiles [C3](https://c3-lang.org/) source code by linking directly against an unmodified upstream [`c3lang/c3c`](https://github.com/c3lang/c3c) pure-C11 compiler frontend (lexer, parser, semantic analyzer, generic instantiation, macro expansion, comptime evaluation, constant folding, and target ABI resolution) and providing a **PIR v1.0.0 HIR** codegen backend (`c_gen` / `c_codegen`), handing the resulting module to `pirc` for HIR/LIR verification, optimization, sanitizer interpretation, or native code generation across all `pirc` targets.

## Architecture: Staying in Sync with Upstream `c3c`

Mirroring `frontends/zig-pir` and `frontends/blaise-pir`, **no upstream `c3c` files are vendored or modified in this repository**:

1. `frontends/c3-pir/Makefile` clones unmodified upstream `c3lang/c3c` (pinned to `C3C_VERSION`, default `v0.8.6`) into gitignored `build/upstream/c3c` (or uses `C3C_SRC=/path/to/c3c`).
2. The pure-C11 frontend sources are compiled with `-DLLVM_AVAILABLE=0 -DTB_AVAILABLE=0` (zero LLVM or C++ dependencies) and archived into `build/libc3_frontend.a`, omitting only `src/main.c`, `src/compiler/llvm_codegen*.c`, and `src/compiler/c_codegen*.c`.
3. `src/main.c` drives `c3c`'s unmodified frontend pipeline (`parse_arguments` → `compiler_init` → `compile_target`), passing the upstream C3 standard library (`build/upstream/c3c/lib`) automatically unless `--no-stdlib` is specified.
4. `src/pir_module.c` implements `c3c`'s `BACKEND_C` entry hooks (`c_gen` / `c_codegen`) to lower semantically analyzed `Module*` trees, static data blobs + relocations, runtime type metadata (`typeid`), fault descriptors, dynamic interface dispatchers/resolvers, and `@init`/`@finalizer` hooks into portable PIR v1.0.0 HIR text.
5. `src/pir_types.c`, `src/pir_stmt.c`, `src/pir_expr.c`, `src/pir_builtins.c`, and `src/pir_writer.c` translate C3 types, C-ABI `layout`/`byval`/`retbuf` signatures, statements, expressions, `$$builtin` intrinsics, and `.file`/`.loc` debug locations into verified PIR v1.0.0 HIR, then invoke `pirc` (and the system linker when producing executables).

To track a newer upstream `c3c` release, set `C3C_SRC=/path/to/c3c` (or bump `C3C_VERSION` in `Makefile`) and rebuild; only the bridge files in `frontends/c3-pir/` live in this repository.

## Quick Start

```sh
# From repository root:
make && make c3-pir

# Emit PIR v1.0.0 HIR text:
./frontends/c3-pir/bin/c3-pir --no-stdlib --emit-pir tests/c3/01_arith_and_bits.c3

# Verify HIR and execute in pirc's LIR sanitizer interpreter:
./frontends/c3-pir/bin/c3-pir --no-stdlib --verify-hir tests/c3/01_arith_and_bits.c3
./frontends/c3-pir/bin/c3-pir --no-stdlib --interp -O2 tests/c3/01_arith_and_bits.c3

# Compile and run a native executable using the full C3 standard library:
./frontends/c3-pir/bin/c3-pir -O2 tests/c3/15_std_library.c3 -o /tmp/c3_std_test
/tmp/c3_std_test

# Cross-compile to any pirc target (e.g., x86_64 macOS or RISC-V 64):
./frontends/c3-pir/bin/c3-pir --target=x86_64-apple-darwin -O2 tests/c3/15_std_library.c3 -o /tmp/c3_std_x64
./frontends/c3-pir/bin/c3-pir --no-stdlib --target=riscv64-unknown-linux-gnu -O2 -S tests/c3/03_control_flow.c3 -o /tmp/03_rv64.s

# Run the full differential C3 -> PIR test suite (compared against upstream c3c):
make test-c3
```

## CLI Options

- `--emit-pir` — Emit PIR v1.0.0 HIR text (to stdout or `-o <file>`)
- `--verify-hir` — Run `pirc --verify-hir` on emitted PIR
- `--interp` — Execute via `pirc --interp`
- `-S | --emit-asm` — Emit target assembly via `pirc`
- `-c` — Emit native object file (`.o`) via `pirc`
- `-O0 | -O1 | -O2 | -O3` — `pirc` optimization level (default: `-O0`)
- `--target=<triple>` — PIR target triple (default: `aarch64-apple-darwin`)
- `--stdlib=<dir>` — Override C3 standard library directory (defaults to upstream `c3c/lib`)
- `--no-stdlib` — Compile without loading the C3 standard library
- `--no-entry` — Compile library/object code without requiring `main`
- `--strip-unused` / `--no-strip-unused` — Control unused declaration stripping
- `--safe=yes|no` — Toggle C3 runtime safety checks
- `-D <name>[=<val>]` — Define compile-time feature flag
- `-g | --debug` — Emit PIR `.file`/`.loc` debug locations
- `--pirc=<path>` — Override `pirc` binary path (or set `$PIRC`)
- `-o <path>` — Output file path
- `-l<lib>` — Extra link library

## Layout

- `Makefile` — Clones unmodified upstream `c3c` (or uses `C3C_SRC`), builds `build/libc3_frontend.a`, and links `bin/c3-pir` (plus `release-c3c` target for differential testing)
- `src/pir_internal.h` — Shared bridge state, `PirBuf`, `PirVal`, `PirFunc`, `PirContext`, and configuration declarations
- `src/main.c` — CLI driver invoking unmodified upstream `c3c` frontend → PIR codegen → `pirc` / linker
- `src/pir_writer.c` — Dynamic output buffer, PIR symbol/string quoting, lossless IEEE 754 float literals, `.file`/`.loc` debug info, and target triple mapping
- `src/pir_types.c` — C3 type lowering, PIR `.type` (`layout` / `union` / `array`) definitions, C-ABI signatures (`byval`/`retbuf`/`signext`/`zeroext`/`...`), `typeid` metadata, and fault string emission
- `src/pir_module.c` — `c_gen`/`c_codegen` hooks, byte-exact static data + relocation serializer, enum associated-value tables, dynamic interface dispatchers/resolvers, and runtime `@init`/`@finalizer` hooks
- `src/pir_stmt.c` — Function definitions, entry-block allocas, control-flow statements (`if`, `for`, `foreach`/`foreach_r`, `switch`/`nextcase`, `defer`, `assert`), and inline `asm` rejection
- `src/pir_expr.c` — Expressions, lvalues, bitstruct packing/unpacking (with endianness), anonymous nested aggregates, slices, generics/macros, optionals/faults (`~`/`!`/`!!`/`try`/`catch`/`??`), and direct/indirect/dynamic/variadic calls
- `src/pir_builtins.c` — C3 `$$builtin` lowering to PIR v1.0.0 instructions (bitops, overflow/saturating arithmetic, atomics/fences, volatile/unaligned memory, vector reductions/swizzles/comparisons, and `libm`)

## Scope Notes

- Supports C3 integer (`ichar`..`int128`, `char`..`uint128`, `bool`, `isz`/`usz`/`iptr`/`uptr`) and float (`float`/`double`/`float16`) types, structs (including anonymous/nested/inline subtyping), unions, enums with associated values, `bitstruct` (including `@bigendian`/`@littleendian` and signed fields), arrays, slices & strings, optionals & `faultdef` (`~`, `!`, `!!`, `try`, `catch`, `??`, `defer try`/`defer catch`), interfaces (`@dynamic` dispatch & `&arg.method` resolution), `any` & `typeid` introspection, generics & macros, SIMD vectors (`int[<N>]`, swizzles, reductions), function pointers & lambdas, TLS (`tlocal`), `@init`/`@finalizer` priorities, atomics/volatile/unaligned builtins, C ABI & C3/C variadics (`int...`, `any...`, `...splat`, `...`), multi-file compilation, and the upstream C3 standard library (`std::io`, `std::collections::list`, `std::sort`, `DString`, allocators).
- Inline `asm` blocks are intentionally rejected with a clear diagnostic because PIR v1.0.0 omits constraint-string inline assembly inside SSA blocks (`docs/PIR.md` §1.3).
