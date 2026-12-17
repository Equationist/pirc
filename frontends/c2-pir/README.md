# `c2-pir` — Zero-Upstream-Edits C2 Frontend → PIR v1.0.0 Backend

`c2-pir` compiles [C2](https://c2lang.org/) source code by linking directly against an unmodified upstream [`c2lang/c2compiler`](https://github.com/c2lang/c2compiler) frontend (lexer, recursive-descent parser, semantic analyzer, size/bitfield layouter, constant evaluator, template instantiator, enum associated-value generator, string-switch lowerer, and module/component dependency sorter) and providing a **PIR v1.0.0 HIR** codegen backend (`Compiler.generate`), handing the resulting module to `pirc` for HIR/LIR verification, optimization, sanitizer interpretation, or native code generation across all `pirc` targets.

## Architecture: Staying in Sync with Upstream `c2compiler`

Mirroring `frontends/c3-pir`, `frontends/zig-pir`, `frontends/nim-pir`, and `frontends/v-pir`, **no upstream `c2compiler` files are vendored or modified in this repository**:

1. `frontends/c2-pir/Makefile` clones unmodified upstream `c2lang/c2compiler` (pinned to `C2C_COMMIT`) into gitignored `build/upstream/c2compiler` (or uses `C2C_SRC=/path/to/c2compiler`), and bootstraps `c2c` purely from C via upstream `bootstrap/bootstrap.c` (zero prebuilt C2 binary required).
2. `Makefile` generates `build/work/recipe.txt` referencing all unmodified upstream frontend `.c2` modules (`common/`, `ast_utils/`, `ast/`, `parser/`, `analyser/`, `compiler/`, `generator/ast_visitor*.c2`, `generator/generator_utils.c2`), omitting only `compiler/main.c2`, `compiler/compiler_generate.c2`, `generator/c/*`, `generator/ir/*`, and `ir/*`.
3. `src/main.c2` drives `c2compiler`'s unmodified frontend pipeline (`Recipe` → `compiler.build`), automatically pointing `C2_LIBDIR` at upstream `c2compiler/libs` (unless overridden via `--libdir` or `$C2_LIBDIR`) and redirecting compiler scratch output into a temporary directory.
4. `src/compiler_generate.c2` replaces `Compiler.generate` in module `compiler` to run `generator_utils.mark_used` and invoke `pir_gen.generate(...)`.
5. `src/pir_writer.c2`, `src/pir_types.c2`, `src/pir_module.c2`, `src/pir_stmt.c2`, and `src/pir_expr.c2` lower C2 types, C-ABI `layout`/`union`/`array`/`byval`/`retbuf`/`va_list` signatures, byte-exact static data images + relocations, bitfields, bit-offsets (`a[hi:lo]`), enum associated values, incremental arrays, templates, string switches, compiler bit intrinsics, `@(embed=...)`, `@(constructor)`/`@(destructor)`, and `.dbg_*`/`.file`/`.loc` debug metadata into verified PIR v1.0.0 HIR, then invoke `pirc` (and the system linker when producing executables).

To track a newer upstream `c2compiler` commit, set `C2C_SRC=/path/to/c2compiler` (or bump `C2C_COMMIT` in `Makefile`) and rebuild; only the bridge files in `frontends/c2-pir/` live in this repository.

## Quick Start

```sh
# From repository root:
make && make c2-pir

# Emit PIR v1.0.0 HIR text:
./frontends/c2-pir/bin/c2-pir --emit-pir tests/c2/01_arith_and_bits.c2

# Verify HIR and execute in pirc's LIR sanitizer interpreter:
./frontends/c2-pir/bin/c2-pir --verify-hir tests/c2/01_arith_and_bits.c2
./frontends/c2-pir/bin/c2-pir --interp -O2 tests/c2/01_arith_and_bits.c2

# Compile and run a native executable:
./frontends/c2-pir/bin/c2-pir -O2 tests/c2/08_switch_and_strings.c2 -o /tmp/c2_switch_test
/tmp/c2_switch_test

# Cross-compile to any pirc target (e.g., x86_64 macOS or RISC-V 64):
./frontends/c2-pir/bin/c2-pir --target=x86_64-apple-darwin -O2 tests/c2/08_switch_and_strings.c2 -o /tmp/c2_switch_x64
./frontends/c2-pir/bin/c2-pir --target=riscv64-unknown-linux-gnu -O2 -S tests/c2/03_control_flow.c2 -o /tmp/03_rv64.s

# Run the full differential C2 -> PIR test suite (compared against upstream c2c):
make test-c2
```

## CLI Options

- `--emit-pir` — Emit PIR v1.0.0 HIR text (to stdout or `-o <file>`)
- `--verify-hir` — Run `pirc --verify-hir` on emitted PIR
- `--interp` — Execute via `pirc --interp`
- `-S | --emit-asm` — Emit target assembly via `pirc`
- `-c` — Emit native object file (`.o`) via `pirc`
- `-O0 | -O1 | -O2 | -O3` — `pirc` optimization level (default: `-O0`)
- `--target=<triple>` — PIR target triple (default: host)
- `--libdir=<dir>` — Override C2 libraries directory (defaults to `$C2_LIBDIR` or upstream `c2compiler/libs`)
- `--no-libc` — Compile without automatic `libc` dependency
- `--no-entry` — Compile library/object code without requiring `main`
- `--strip-unused` / `--no-strip-unused` — Control unused declaration stripping (default: on)
- `--asserts` / `--no-asserts` — Toggle runtime `assert()` checks (default: on)
- `--recipe=<target>` — Build a named target from `recipe.txt`
- `-D <feature>` — Define compile-time feature flag
- `-g | --debug` — Emit structured PIR debug info (`.dbg_*`/`.file`/`.loc`)
- `--pirc=<path>` — Override `pirc` binary path (or set `$PIRC`)
- `-o <path>` — Output file path
- `-l<lib>` — Extra link library (automatically enables matching C2 `.c2i` libs like `math`/`pthread`/`dl`)

## Layout

- `Makefile` — Clones unmodified upstream `c2compiler` (or uses `C2C_SRC`), bootstraps `c2c`, generates `build/work/recipe.txt`, and builds `bin/c2-pir`
- `src/main.c2` — CLI driver invoking unmodified upstream `c2compiler` frontend → PIR codegen → `pirc` / linker
- `src/compiler_generate.c2` — `Compiler.generate` hook in module `compiler` dispatching to `pir_gen.generate`
- `src/pir_writer.c2` — Bridge configuration, `pirc --print-target-info` target querying/mapping, hash maps, PIR symbol/string quoting, lossless IEEE 754 float literals, and `.dbg_*`/`.file`/`.loc` debug metadata
- `src/pir_types.c2` — C2 type lowering, PIR `.type` (`layout` / `union` / `array`) definitions, `va_list` detection, C-ABI signatures (`byval`/`retbuf`/`signext`/`zeroext`/`...`), symbol mangling, and extern declarations
- `src/pir_module.c2` — Whole-program module traversal, byte-exact static data + relocation serializer (including bitfields, designated/range inits, incremental arrays, enum associated-value tables, and `@(embed)`), template draining, and `@(constructor)`/`@(destructor)` hooks
- `src/pir_stmt.c2` — Function definitions, entry-block allocas, bitfield byte-level read/write, local init lists, control-flow statements (`if`/`while` with declarations, `for`, `switch` with ranges/multi-cases/`fallthrough`/string switches, labeled `break`/`continue`, `goto`/`label`, `assert`), and inline `asm` rejection
- `src/pir_expr.c2` — Expressions, lvalues (including packed/unaligned fields and `c_errno.errno`), `a[high:low]` bit-offsets, type-functions & template calls, `sizeof`/`countof`/`offsetof`/`to_container`/`va_arg`, `va_start`/`va_end`, and `builtin` bit-manipulation intrinsics (`clz`/`ctz`/`popcount`/`ffs`/`parity`/`clrsb`)

## Scope Notes

- Supports C2 integer (`i8`..`i64`, `u8`..`u64`, `isize`, `usize`, `char`, `bool`) and float (`f32`/`f64`) types, structs & unions (including anonymous sub-structs/sub-unions, `@(packed)`, `@(aligned)`), signed/unsigned/packed/zero-width bitfields, bit-offset slicing (`x[hi:lo]`), arrays (multi-dimensional, designated, range `[a ... b]`, incremental `T[+]`), enums (typed, incremental, associated values, enum type-functions), struct type-functions (`InitCall` & auto `&`/`*` conversions), template functions, function pointers & C callbacks, `switch` (multi-value, ranges, `fallthrough`, string switches via `c2_strswitch`), `tlocal` TLS & `static` locals, `@(constructor)`/`@(destructor)`, `@(embed=...)`, `sizeof`/`countof`/`offsetof`/`to_container`, `va_list`/`va_start`/`va_arg`/`va_end`, `builtin` bit intrinsics, `@(auto_file)`/`@(auto_line)`/`@(auto_func)`, `assert`, multi-file modules, and upstream `c2compiler/libs` C interfaces.
- Inline `asm` statements are intentionally rejected with a clear diagnostic because PIR v1.0.0 omits constraint-string inline assembly inside SSA blocks (`docs/PIR.md` §1.3).
