# dmd-pir — Zero-Upstream-Edits DMD v2.114.0 → PIR v1.0.0 HIR Compiler Bridge

`dmd-pir` compiles D2 programs using the **unmodified upstream DMD v2.114.0** frontend (`dlang/dmd`), lowering post-`semantic3` DMD AST directly to **PIR v1.0.0 HIR** for verification, interpretation (`pirc --interp`), and native multi-target code generation (`pirc` across x86_64, AArch64, and RISC-V 64).

## Zero-Binary Bootstrap

No prebuilt D compiler (`dmd`, `ldc2`, `gdc`) and no C++ toolchain are required. The entire toolchain builds from C99 + `pirboot` + `pirc`:

```
boot/d.pml + boot/stage0/d_s0/*.d
        │  (pirboot + pirc)
        ▼
build/boot/d_s0            (Stage 0 D subset compiler)
        │  (compiles unmodified DMD v2.114.0 + src/*.d + druntime_shim)
        ▼
build/boot/dmd_pir_s1      (Stage 1 DMD -> PIR compiler)
        │  (self-compiles unmodified DMD v2.114.0 + src/*.d + druntime_shim)
        ▼
bin/dmd-pir                (Stage 2 self-hosted DMD -> PIR compiler; 0-byte fixpoint)
```

## Building

```sh
# Build Stage 0 -> Stage 1 -> Stage 2 (clones upstream dlang/dmd v2.114.0 into build/upstream/dmd)
make -C frontends/dmd-pir

# Or individual stages and 0-byte fixpoint check
make -C frontends/dmd-pir stage0
make -C frontends/dmd-pir stage1
make -C frontends/dmd-pir stage2
make -C frontends/dmd-pir fixpoint

# Run D2 end-to-end test suite
make test-dmd
```

## CLI Usage

```sh
./frontends/dmd-pir/bin/dmd-pir hello.d -o hello && ./hello
./frontends/dmd-pir/bin/dmd-pir --emit-pir hello.d -o hello.pir
./frontends/dmd-pir/bin/dmd-pir --verify-hir hello.d
./frontends/dmd-pir/bin/dmd-pir --interp hello.d
./frontends/dmd-pir/bin/dmd-pir -S --target=x86_64-apple-darwin hello.d -o hello.s
./frontends/dmd-pir/bin/dmd-pir -O2 -Isrc main.d -o app
./frontends/dmd-pir/bin/dmd-pir -O3 -Isrc main.d -o app   # supports -O0, -O1, -O2, -O3
```

## Architecture

- `src/pir_writer.d` — Deterministic PIR v1.0.0 HIR emitter (types, signatures, deduplicated externs, string/data pools, functions).
- `src/pir_types.d` — DMD `Type` → PIR ABI/layout lowering and deterministic symbol mangling.
- `src/pir_codegen.d` — Post-`semantic3` DMD AST → PIR HIR lowering (structs, classes/vtables/interfaces, closures/delegates, slices/AAs, `try`/`catch`/`finally`/`throw`/`scope(exit)` via PIR `invoke`/`resume`, `extern(C)` + varargs, clean rejection of inline `asm`).
- `src/main.d` — CLI driver invoking DMD frontend passes (`parse` → `importAll` → `dsymbolSemantic` → `semantic2` → `semantic3`), `PirCodegen`, `pirc`, and the C linker.
- `runtime/dmd_pir_rt.c` — Strict C99 portable runtime (slices, dynamic/interface casts, associative arrays, assertions, PIR unwind bridge).
- `runtime/dmd_pir_rt_interp.pir` — Pure-PIR runtime for `pirc --interp`.
- `runtime/druntime_shim/` — Minimal portable `object.d` and `core.*` headers/hooks for DMD v2.114.0.
