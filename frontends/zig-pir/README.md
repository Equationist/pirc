# `zig-pir` — Zero-Upstream-Edits Zig AIR → PIR v1.0.0 Backend

`zig-pir` compiles Zig source code directly from Zig's **Analyzed Intermediate Representation (AIR)** into **PIR v1.0.0 HIR**, analogous to Zig's built-in LLVM and C codegen backends, and hands the resulting PIR module to `pirc` for verification, optimization, LIR interpretation, or native code generation across all `pirc` targets.

## Architecture: Staying in Sync with Upstream Zig

Unlike `cc-pir` and `diana`, **no upstream Zig frontend files are vendored or modified in this repository**:

1. `frontends/zig-pir/Makefile` points at an unmodified upstream Zig source tree (`ZIG_SRC`, or automatically downloads and SHA-256-verifies the official upstream Zig release tarball into gitignored `build/upstream/`).
2. A build-time read-only facade (`build/mod_root/zig_api.zig`, symlinked to `$(ZIG_SRC)/src`) exposes Zig's public compiler frontend modules (`Compilation`, `Zcu`, `Sema`, `InternPool`, `Type`, `Value`, `Air`, `Air.Legalize`, `Module`, `codegen`) as a single Zig module (`"zig_compiler"`) built with `have_llvm = false` (zero LLVM/C++ dependency).
3. `src/main.zig` drives Zig's unmodified frontend (`Compilation.create` + `comp.update` with `emit_bin = .no`), running full AstGen, ZIR, Sema, comptime evaluation, generics, `@import("std")`, type/ABI layout resolution, and export discovery.
4. `src/air_extract.zig` extracts each reachable runtime function's `Air` via Zig's public `Sema.analyzeFnBody`, verifies it (`Air.Verify.run`), and runs Zig's built-in `Air.Legalize` pass (`air.legalize(pt, pirLegalizeFeatures())`).
5. `src/pir_module.zig` and `src/codegen_pir.zig` translate legalized AIR + `InternPool` types/values/relocations directly into portable PIR v1.0.0 HIR text.

To sync with a newer upstream Zig release, set `ZIG_SRC=/path/to/zig` (or bump `ZIG_VERSION` in `Makefile`) and rebuild; only the bridge files in `frontends/zig-pir/src/` live in this repository.

## Quick Start

```sh
# From repository root:
make && make zig-pir

# Emit PIR HIR text:
./frontends/zig-pir/bin/zig-pir --emit-pir tests/zig/01_arith_and_bits.zig

# Verify HIR and execute in pirc's LIR sanitizer interpreter:
./frontends/zig-pir/bin/zig-pir --verify-hir tests/zig/01_arith_and_bits.zig
./frontends/zig-pir/bin/zig-pir --interp -O2 tests/zig/01_arith_and_bits.zig

# Compile and run a native executable via pirc:
./frontends/zig-pir/bin/zig-pir -O2 tests/zig/15_std_library.zig -o /tmp/std_test
/tmp/std_test

# Cross-compile to any pirc target (e.g., x86_64 macOS or RISC-V 64):
./frontends/zig-pir/bin/zig-pir --target=x86_64-apple-darwin -O2 tests/zig/13_c_abi_and_extern.zig -o /tmp/cabi_x64
./frontends/zig-pir/bin/zig-pir --target=riscv64-unknown-linux-gnu -O2 -S tests/zig/01_arith_and_bits.zig -o /tmp/01_rv64.s

# Run the full Zig -> PIR test suite:
make test-zig
```

## CLI Options

- `--emit-pir` — Emit PIR v1.0.0 HIR text (to stdout or `-o <file>`)
- `--dump-air` — Dump legalized Zig AIR to stderr
- `--target=<triple>` — Target triple (default: `pirc` host triple)
- `--zig-mode=<Debug|ReleaseSafe|ReleaseFast|ReleaseSmall>` — Zig frontend optimization/safety mode
- `--zig-lib=<dir>` — Override upstream Zig `lib/` directory (or set `ZIG_LIB_DIR`)
- `--pirc=<path>` — Override `pirc` binary path (or set `PIRC`)
- `-O0 | -O1 | -O2 | -O3` — `pirc` LIR optimization level (default: `-O0`)
- `-S | --emit-asm` — Emit target assembly via `pirc`
- `-c` — Emit native object file (`.o`) via `pirc`
- `--verify-hir` — Run `pirc --verify-hir` on emitted PIR
- `--interp` — Run `pirc --interp` on emitted PIR

## Layout

- `build.zig` — Builds `zig-pir` against the read-only upstream Zig frontend module (`have_llvm = false`)
- `Makefile` — Fetches/verifies upstream Zig (or uses `ZIG_SRC`), creates read-only facade, builds `bin/zig-pir`
- `src/main.zig` — CLI driver, `Compilation`/`Zcu` frontend setup, worklist driver, `pirc`/linker invocation
- `src/air_extract.zig` — `Sema.analyzeFnBody` + `Air.Legalize` extractor
- `src/pir_writer.zig` — PIR v1.0.0 text & literal formatting utilities
- `src/pir_module.zig` — Type classification, C-ABI `type`/`sig` registries, constant/global/UAV/relocation serializer
- `src/codegen_pir.zig` — AIR → PIR function code generator

## Scope Notes

- Supports Zig integers (`i1`..`i128`, `u1`..`u128`, arbitrary non-power-of-two widths), floats (`f16`/`f32`/`f64` + libm intrinsics), structs, `extern struct`, `packed struct` bitfields & C ABI lowering, tuples, arrays, slices, sentinel slices, pointers, optionals (pointer-like, slice-like, error-set, zero-bit, and tagged), tagged & bare unions, error sets & error unions (`try`/`catch`/`@errorName`), generics, comptime, native PIR SIMD `@Vector` ops, guaranteed tail calls (`@call(.always_tail, ...)`), function pointers & dispatch tables, mutable/const/TLS globals, atomics, C ABI `byval`/`retbuf`/`extern "c"`/varargs, labeled switches (`loop_switch_br`), and `@import("std")`.
- Inline `asm` is intentionally rejected with a clear diagnostic because PIR v1.0.0 excludes inline assembly (`docs/PIR.md` §1.3).
