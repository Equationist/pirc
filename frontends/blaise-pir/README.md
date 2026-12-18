# `blaise-pir` — Zero-Upstream-Edits Blaise `ICodeGen` → PIR v1.0.0 Backend

`blaise-pir` compiles modern Object Pascal (**Blaise**) source code by linking directly against an unmodified, self-hosted upstream [Blaise](https://github.com/graemeg/blaise) compiler frontend (`TLexer`, `TParser`, `TSemanticAnalyser`, `TUnitLoader`) and implementing Blaise's **`blaise.codegen.ICodeGen`** backend adapter interface (`docs/design.adoc#63-backend-adapter-interface`) to emit **PIR v1.0.0 HIR**, handing the resulting module to `pirc` for HIR/LIR verification, optimization, sanitizer interpretation, or native code generation across 64-bit little-endian `pirc` targets.

## Architecture: Staying in Sync with Upstream Blaise

Mirroring `frontends/zig-pir`, **no upstream Blaise compiler files are vendored or modified in this repository**:

1. `frontends/blaise-pir/Makefile` clones upstream `graemeg/blaise` at pinned commit `BLAISE_COMMIT` (`68762431b7224e1bb72a27e2b5f12b983c7bbe18`) into gitignored `build/upstream/blaise` (or uses `BLAISE_SRC`) and bootstraps `bin/blaise-pir` purely through `pirboot` + `pirc` with zero external host Pascal compiler (Stage 0 `blaise_s0` → Stage 1 `blaise_pir_s1` → Stage 2 `bin/blaise-pir`, verified by byte-identical Stage 2 vs Stage 3 PIR fixpoint).
2. Stage 1 and Stage 2 compile `frontends/blaise-pir/src/blaise_pir.pas` with `--unit-path src --unit-path $(BLAISE_SRC)/compiler/src/main/pascal --unit-path $(BLAISE_SRC)/stdlib/src/main/pascal`, linking directly against upstream Blaise's read-only frontend units.
3. `src/blaise.codegen.pir.pas` defines `TCodeGenPIR = class(TObject, ICodeGen)`, implementing Blaise's polymorphic `ICodeGen` contract (`Generate`, `GenerateUnit`, `SetSymbolTable`, `SetDebugMode`, `SetOpdfMode`, `GetDebugFacts`, `AppendUnit`, `AppendProgram`, `NoteDepInitUnit`, `NoteDepFiniUnit`, `GetOutput`, `GetRequiredLibs`).
4. `src/blaise.pir.writer.pas` and `src/blaise.pir.types.pas` format canonical PIR v1.0.0 HIR text, intern immortal Blaise UTF-8 strings (24-byte header), deduplicate `extern`/`sig` declarations, and map Blaise types and symbols.
5. `runtime/blaise_pir_rt.c` provides a portable strict-C99 runtime matching Blaise's exact ABI and memory layouts (UTF-8 ARC strings, dynamic arrays, class ARC/vtables/typeinfo/itabs/weak refs, jumbo sets, setjmp/longjmp exceptions via `pirc`'s `__pir_setjmp`, math, and OS/I/O primitives), while `runtime/blaise_pir_rt_interp.pir` provides a lightweight pure-PIR runtime for `pirc --interp`.

To track a newer upstream Blaise commit, update `build/upstream/blaise` (or point `BLAISE_SRC=/path/to/blaise`) and rebuild; only the bridge files in `frontends/blaise-pir/` live in this repository.

## Quick Start

```sh
# From repository root:
make && make blaise-pir

# Emit PIR v1.0.0 HIR text:
./frontends/blaise-pir/bin/blaise-pir --emit-pir tests/blaise/01_arith_and_bits.pas

# Verify HIR and execute in pirc's LIR sanitizer interpreter:
./frontends/blaise-pir/bin/blaise-pir --verify-hir tests/blaise/01_arith_and_bits.pas
./frontends/blaise-pir/bin/blaise-pir --interp -O2 tests/blaise/01_arith_and_bits.pas

# Compile and run a native executable via pirc:
./frontends/blaise-pir/bin/blaise-pir -O2 tests/blaise/09_classes_and_oop.pas -o /tmp/oop_test
/tmp/oop_test

# Cross-compile to any 64-bit little-endian pirc target (e.g., x86_64 macOS or RISC-V 64):
./frontends/blaise-pir/bin/blaise-pir --target=x86_64-apple-darwin -O2 tests/blaise/13_exceptions.pas -o /tmp/exc_x64
./frontends/blaise-pir/bin/blaise-pir --target=riscv64-unknown-linux-gnu -O2 -S tests/blaise/01_arith_and_bits.pas -o /tmp/01_rv64.s

# Run the full differential Blaise -> PIR test suite (compared against upstream blaise):
make test-blaise
```

## CLI Options

- `--emit-pir` — Emit PIR v1.0.0 HIR text (to stdout or `-o <file>`)
- `--dump-ast` — Dump the semantically analyzed Blaise AST
- `--verify-hir` — Run `pirc --verify-hir` on emitted PIR
- `--interp` — Execute via `pirc --interp` (bundled with `runtime/blaise_pir_rt_interp.pir`)
- `-S | --emit-asm` — Emit target assembly via `pirc`
- `-c` — Emit native object file (`.o`)
- `-O0 | -O1 | -O2 | -O3` — `pirc` optimization level (default: `-O0`)
- `--target=<triple>` — PIR target triple (default: `aarch64-apple-darwin`)
- `--unit-path=<dir>` — Add unit search directory (repeatable; upstream stdlib is added automatically)
- `-d | --define <sym>` — Define conditional-compilation symbol
- `--pirc=<path>` — Override `pirc` binary path (or set `$PIRC`)
- `-g | --debug` — Emit PIR `file`/`loc` debug locations and enable runtime debug mode
- `-o | --output <path>` — Output file path
- `-l<lib>` — Extra link library

## Layout

- `Makefile` — Clones/bootstraps upstream Blaise (or uses `BLAISE_SRC`) and builds `bin/blaise-pir`
- `src/blaise_pir.pas` — CLI driver invoking upstream Blaise frontend → `ICodeGen` (`TCodeGenPIR`) → `pirc`
- `src/blaise.codegen.pir.pas` — `TCodeGenPIR` implementing upstream `blaise.codegen.ICodeGen`
- `src/blaise.pir.writer.pas` — PIR v1.0.0 text formatting, escaping, symbol mangling, and string interning
- `src/blaise.pir.types.pas` — Blaise type → PIR scalar/aggregate ABI classification and mangling helpers
- `runtime/blaise_pir_rt.c` — Portable C99 runtime matching Blaise's exact ABI and ARC object/string/dynarray layouts
- `runtime/blaise_pir_rt_interp.pir` — Lightweight pure-PIR runtime for `pirc --interp`

## Scope Notes

- **Target limitation:** Requires a **64-bit little-endian** target (`x86_64`, `aarch64`, `riscv64`, `powerpc64le`, `mips64el`, `loongarch64`, `wasm64`), matching upstream Blaise's 64-bit ABI and runtime object/string/dynamic-array layouts; 32-bit, 16-bit/8-bit, and big-endian targets are rejected with a diagnostic.
- Supports Blaise scalar types (`Int8`..`Int64`, `Byte`/`UInt16`..`UInt64`, `Boolean`, `Float32`/`Float64`, `Pointer`/`PChar`), UTF-8 ARC strings and `Format`, static/dynamic/open arrays, `record` & `packed record` with methods/properties/operator overloading and managed-field ARC, enums, small & jumbo (256-bit) sets, classes (ARC, constructors, `Destroy`, `AfterConstruction`, single inheritance, `virtual`/`override`, `inherited`, properties, `static` members, `is`/`as`, `[Weak]`, attributes), zero-GUID interfaces (`Supports`, itab dispatch), reified generics (classes, records, interfaces, functions, methods), procedural pointers, `of object` method pointers, `reference to` closures & arrow lambdas (including per-iteration block-scoped capture), `try`/`except`/`on`/`finally`/`raise` (including Blaise's upstream `SysUtils` unit), C `external` + `varargs`, and multi-unit compilation (`uses`, `initialization`/`finalization`).
- Pure `assembler; nostackframe; asm ... end;` routines lower directly to PIR §4.4 `naked` procedures with `.asm "..."`; inline `asm ... end` statements inside regular SSA procedures are rejected with a clear diagnostic because PIR v1.0.0 omits constraint-string inline assembly inside SSA blocks (`docs/PIR.md` §1.3).
