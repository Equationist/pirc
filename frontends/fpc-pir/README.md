# `fpc-pir` — Zero-Upstream-Edits FreePascal 3.2.4 → PIR v1.0.0 Backend

`fpc-pir` compiles FreePascal / Object Pascal (`{$mode objfpc}`, `{$mode delphi}`, `{$mode tp}`, `{$mode fpc}`) source code by linking directly against unmodified upstream [FreePascal 3.2.4](https://gitlab.com/freepascal.org/fpc/source) (`release_3_2_4`) and intercepting FPC's post-`pass_1` `tnode` AST (`pass_2.do_secondpass`) and `TAsmList` static data (`agpir.TPirAssembler`) to emit **PIR v1.0.0 HIR**, handing the resulting module to `pirc` for HIR/LIR verification, optimization, sanitizer interpretation, or native code generation across all `pirc` targets.

## Architecture: Zero Upstream Edits & Generalized Zero-Binary Bootstrap

Mirroring `frontends/blaise-pir` and `frontends/zig-pir`, **no upstream FreePascal compiler files are vendored or modified in this repository**, and **no prebuilt `fpc` binary is required**:

1. **Stage 0 (Shared Pascal Bootstrapper):** Reuses the exact same declarative PML grammar (`boot/blaise.pml`) and Stage-0 Pascal compiler (`boot/stage0/blaise_s0.pas`) built for `blaise-pir`, extended with `--fpc-rt` mode (ShortString/AnsiString/UnicodeString, FPC VMT layout, `{$PACKENUM 1}`, `with`, jumbo sets, `absolute` aliasing, `class constructor`, `inherited`, nested procedures). `pirboot` compiles `boot/stage0/blaise_s0.pas` to PIR → `pirc` → `build/boot/blaise_s0`.
2. **Stage 1 (Bootstrapped Upstream FPC 3.2.4):** `build/boot/blaise_s0 --fpc-rt` compiles unmodified upstream FreePascal 3.2.4 (`build/upstream/fpc/compiler/*.pas`) together with the bridge units (`src/*.pas`) and portable RTL shim (`runtime/fpc_rtl_shim/*.pas`) into `build/boot/fpc_pir_s1`.
3. **Stage 2 (Self-Hosted `bin/fpc-pir`):** `build/boot/fpc_pir_s1` compiles the RTL shim (`build/rtl_cache/*.ppu`, `*.pir`, `*.o`) and then self-compiles the entire unmodified upstream FPC 3.2.4 compiler + bridge into `bin/fpc-pir`.
4. **Fixpoint (`make fixpoint`):** `bin/fpc-pir` (Stage 2) compiles itself into Stage 3 PIR and verifies a **0-byte diff** against Stage 2 PIR across every compiled unit.

## Quick Start

```sh
# From repository root:
make && make fpc-pir

# Verify Stage 2 == Stage 3 PIR fixpoint:
make -C frontends/fpc-pir fixpoint

# Emit PIR v1.0.0 HIR text:
./frontends/fpc-pir/bin/fpc-pir --emit-pir tests/fpc/01_arith_and_bits.pas

# Verify HIR and execute in pirc's LIR sanitizer interpreter:
./frontends/fpc-pir/bin/fpc-pir --verify-hir tests/fpc/01_arith_and_bits.pas
./frontends/fpc-pir/bin/fpc-pir --interp -O2 tests/fpc/01_arith_and_bits.pas

# Compile and run a native executable via pirc:
./frontends/fpc-pir/bin/fpc-pir -O2 tests/fpc/09_classes_and_oop.pas -o /tmp/oop_test
/tmp/oop_test

# Cross-compile to any pirc target (e.g., x86_64 macOS or RISC-V 64):
./frontends/fpc-pir/bin/fpc-pir --target=x86_64-apple-darwin -O2 -S tests/fpc/01_arith_and_bits.pas -o /tmp/01_x64.s
./frontends/fpc-pir/bin/fpc-pir --target=riscv64-unknown-linux-gnu -O2 -S tests/fpc/01_arith_and_bits.pas -o /tmp/01_rv64.s

# Run the full FreePascal -> PIR test suite:
make test-fpc
```

## CLI Options

- `--emit-pir` — Emit PIR v1.0.0 HIR text (to stdout or `-o <file>`)
- `--dump-ast` — Dump post-`pass_1` FPC `tnode` AST
- `--verify-hir` — Run `pirc --verify-hir` on emitted PIR
- `--interp` — Execute via `pirc --interp` (bundled with `runtime/fpc_pir_rt_interp.pir`)
- `-S | --emit-asm` — Emit target assembly via `pirc`
- `-c` — Emit native object file (`.o`)
- `-O0 | -O1 | -O2 | -O3` — `pirc` optimization level (default: `-O0`)
- `--target=<triple>` — PIR target triple (default: host triple)
- `-o | --output <path>` — Output file path
- `-Fu<dir> | --unit-path=<dir>` — Add unit search directory
- `-Fi<dir>` — Add include search directory
- `-d<sym> | --define <sym>` — Define conditional-compilation symbol
- `-M<mode>` — FPC dialect mode (`objfpc`, `delphi`, `tp`, `fpc`, `iso`, `macpas`)
- `--pirc=<path>` — Override `pirc` binary path (or set `$PIRC`)
- `--rtl-cache=<dir>` — Override RTL `.ppu`/`.o` cache directory
- `-iV | -iTO | -iTP` — Query upstream FPC version / target OS / target CPU
- `-l<lib>` — Extra link library

## Layout

- `Makefile` — Zero-binary 3-stage bootstrap (`stage0` → `stage1` → `rtl` → `stage2` → `fixpoint`)
- `src/fpc_pir.pas` — CLI driver invoking unmodified upstream FPC frontend → PIR codegen → `pirc`
- `src/pass_2.pas` — Post-`pass_1` `do_secondpass` bridge hook bypassing upstream asm/regalloc
- `src/cpunode.pas` — PIR-native node hooks (`first_int_to_real`, math inline nodes)
- `src/cputarg.pas` / `src/agpir.pas` — `TPirAssembler` / `TPirLinker` bridging `TAsmList` data to PIR
- `src/fpc_pir_writer.pas` — Deterministic PIR v1.0.0 text writer, escaping, and string interning
- `src/fpc_pir_types.pas` — FPC `tdef` → PIR type/ABI lowering and symbol mangling
- `src/fpc_pir_codegen.pas` — FPC `tnode` AST + `TAsmList` → PIR v1.0.0 HIR emitter
- `runtime/fpc_pir_rt.c` — Portable strict-C99 runtime (`-Wall -Wextra -Werror`) implementing FPC's ABI & compilerprocs
- `runtime/fpc_pir_rt_interp.pir` — Lightweight pure-PIR runtime for `pirc --interp`
- `runtime/fpc_rtl_shim/*.pas` — Minimal portable FPC RTL shim (`system`, `objpas`, `sysutils`, `strings`, `math`, `dos`, `baseunix`, `unix`, `charset`, etc.)

## Scope & Licensing

- User inline `asm ... end` blocks are rejected cleanly with a diagnostic because PIR v1.0.0 omits inline assembly inside SSA blocks (`docs/PIR.md` §1.3).
- All bridge files in `frontends/fpc-pir/` are MIT-licensed; upstream FreePascal sources cloned into gitignored `build/upstream/fpc` are licensed under GPL-2.0 (compiler) and LGPL-2.0 with linking exception (RTL).
