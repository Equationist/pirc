# `fbc-pir` — Zero-Upstream-Edits FreeBASIC (`fbc` 1.10.1) `IR_VTBL` → PIR v1.0.0 Backend

`fbc-pir` compiles [FreeBASIC](https://www.freebasic.net/) source code by linking directly against the unmodified upstream **`freebasic/fbc` 1.10.1** compiler frontend (`src/compiler/*.bas`) and implementing `fbc`'s **`IR_VTBL`** backend interface (`ir.bi` / `irhlc_vtbl`) to emit **PIR v1.0.0 HIR**, handing the resulting module to `pirc` for HIR/LIR verification, optimization, LIR sanitizer interpretation, or native code generation across all `pirc` targets.

## Architecture: Staying in Sync with Upstream `fbc`

Mirroring `frontends/zig-pir`, `frontends/dmd-pir`, `frontends/nim-pir`, `frontends/c3-pir`, `frontends/hare-pir`, `frontends/v-pir`, and `frontends/blaise-pir`, **no upstream FreeBASIC compiler files are vendored or modified in this repository**:

1. `frontends/fbc-pir/Makefile` downloads the official upstream `FreeBASIC-1.10.1-source-bootstrap.tar.xz` release into gitignored `build/upstream/fbc` (or uses `FBC_SRC=/path/to/fbc`), builds upstream `libfb.a` and `fbrt0.o` from unmodified `src/rtlib/`, and bootstraps a Stage 0 `fbc` purely from upstream C sources (`bootstrap/<target>/*.c`, zero prebuilt `fbc` binary required).
2. Stage 0 compiles unmodified upstream `src/compiler/*.bas` (excluding only `fbc.bas` and `ir-hlc.bas`) together with the bridge files in `frontends/fbc-pir/src/` to produce `bin/fbc-pir`.
3. `src/ir_pir.bas` implements `IR_VTBL` (`irhlc_vtbl`), receiving the full post-semantic FreeBASIC IR stream (`FB_BACKEND_GCC` mode) directly from upstream `ir.bas` and lowering procedures, globals, static initializers, `SELECT CASE AS CONST` jump tables (`switch`), `CVA_*` varargs (`va_list`/`va_start`/`va_arg`/`va_copy`/`va_end`), runtime `ON ERROR GOTO`/`RESUME` (`_emitJumpPtr` via a pure-PIR per-procedure label-token `switch`), `CONSTRUCTOR`/`DESTRUCTOR` (`.init_array`/`.fini_array`), and `-g` `.file`/`.loc` debug info into PIR v1.0.0 HIR.
4. `src/pir_types.bas` and `src/pir_writer.bas` map FreeBASIC scalar types, `FBSTRING`, UDTs/unions/bitfields/packed `FIELD = N` structs (via explicit-offset `.type @T, layout, size S, align A`), C-ABI `byval(@T)`/`retbuf(@T)`/`signext`/`zeroext` signatures, deduplicated `.sig` and `.rodata` string/wstring pools, and lossless IEEE 754 float bit patterns (`f32:0x...`/`f64:0x...`).
5. `src/main.bas` drives upstream `fbGlobalInit`/`fbInit`/`fbCompile`/`fbEnd`, invokes `pirc`, and links native binaries with upstream `fbrt0.o` + `libfb.a` (`-lncurses -lm -lpthread`).
6. `runtime/fbc_pir_rt_interp.pir` provides a lightweight pure-PIR runtime for executing FreeBASIC programs under `pirc --interp`.

## Quick Start

```sh
# From repository root:
make && make fbc-pir

# Emit PIR v1.0.0 HIR text:
./frontends/fbc-pir/bin/fbc-pir --emit-pir tests/fbc/01_arith_and_bits.bas

# Verify HIR and execute in pirc's LIR sanitizer interpreter:
./frontends/fbc-pir/bin/fbc-pir --verify-hir tests/fbc/01_arith_and_bits.bas
./frontends/fbc-pir/bin/fbc-pir --interp -O2 tests/fbc/13_interp_suite.bas

# Compile and run a native executable via pirc:
./frontends/fbc-pir/bin/fbc-pir -O2 tests/fbc/08_classes_oop_virtual.bas -o /tmp/fb_oop
/tmp/fb_oop

# Cross-compile to any pirc target (e.g., RISC-V 64, Linux x86_64, i386, or macOS x86_64):
./frontends/fbc-pir/bin/fbc-pir --target=riscv64-unknown-linux-gnu -O2 -S tests/fbc/07_udts_unions_bitfields.bas -o /tmp/07_rv64.s
./frontends/fbc-pir/bin/fbc-pir --target=x86_64-apple-darwin -O2 tests/fbc/07_udts_unions_bitfields.bas -o /tmp/07_x64

# Run the full differential FreeBASIC -> PIR test suite under pirc-san:
make test-fbc
```

## CLI Options

- `--emit-pir` — Emit PIR v1.0.0 HIR text (to stdout or `-o <file>`)
- `--verify-hir` — Run `pirc --verify-hir` on emitted PIR
- `--interp` — Execute via `pirc --interp` (bundled with `runtime/fbc_pir_rt_interp.pir`)
- `-S | --emit-asm` — Emit target assembly via `pirc`
- `-c` — Emit native object file (`.o`) via `pirc`
- `-O0 | -O1 | -O2 | -O3` — `pirc` optimization level (default: `-O0`)
- `--target=<triple>` — PIR target triple (default: host triple)
- `-lang fb|fblite|qb|deprecated` — FreeBASIC language dialect (default: `fb`)
- `-i <dir> | -I<dir>` — Add include search directory (upstream `inc/` is added automatically)
- `-d <sym>[=<val>] | -D<sym>[=<val>]` — Predefine preprocessor symbol
- `-e | -ex | -exx` — Enable runtime error checks, `RESUME`, and bounds/null-pointer checks
- `-g | --debug` — Emit PIR `.file`/`.loc` debug line locations
- `-w <level>` — Set FreeBASIC warning level (`all`, `pedantic`, `none`, or number)
- `-m <module>` — Override main module name for multi-file compilation
- `--no-rt` — Skip linking `fbrt0.o` / `libfb.a` (freestanding mode)
- `--pirc=<path>` — Override `pirc` binary path (or set `$PIRC`)
- `--fbc-root=<dir>` — Override upstream FreeBASIC root directory (or set `$FBC_ROOT`)
- `-o | --output <path>` — Output file path
- `-l<lib> | -L<dir>` — Extra linker library / search directory
- `-v | --verbose` — Print invoked `pirc` / linker commands

## Layout

- `Makefile` — Fetches & bootstraps unmodified upstream FreeBASIC `1.10.1` (or uses `FBC_SRC`) and builds `bin/fbc-pir`
- `src/pir_common.bi` — Shared bridge declarations and options
- `src/pir_writer.bas` — PIR v1.0.0 formatting, symbol quoting, lossless IEEE 754 float literals, `.rodata` string pool
- `src/pir_types.bas` — FreeBASIC type → PIR scalar/layout/C-ABI signature lowering
- `src/ir_pir.bas` — `IR_VTBL` (`irhlc_vtbl`) → PIR v1.0.0 HIR code generator
- `src/main.bas` — CLI driver invoking upstream `fbc` frontend → `pirc` / linker
- `runtime/fbc_pir_rt_interp.pir` — Lightweight pure-PIR runtime for `pirc --interp`

## Scope Notes

- Supports FreeBASIC dialects (`-lang fb`, `fblite`, `qb`, `deprecated`), all integer/unsigned/boolean/float types with FreeBASIC's exact banker's rounding (`nearbyint`/`nearbyintf`) on float-to-integer conversions, dynamic `STRING`, fixed `STRING * N`, `ZSTRING`, `WSTRING`, static/multi-dimensional/dynamic arrays (`REDIM`, `REDIM PRESERVE`, `BYDESC`, `SWAP`), UDTs/unions/anonymous unions/`FIELD = N` packed structs/bitfields with C-ABI `byval(@T)`/`retbuf(@T)` passing & returning, OOP (`CONSTRUCTOR`/`DESTRUCTOR`, `OPERATOR`, `PROPERTY`, `EXTENDS OBJECT`, `VIRTUAL`/`ABSTRACT`/`OVERRIDE`, `IS` RTTI, `NEW`/`DELETE`), module `CONSTRUCTOR`/`DESTRUCTOR`, `DATA`/`READ`/`RESTORE`, `SELECT CASE AS CONST` → native PIR `switch`, `STATIC` locals, `OVERLOAD`, `BYREF` returns, function pointers, `PASCAL`/`CDECL`, `EXTERN "C"` FFI and `CVA_*` varargs, `-ex` `ON ERROR GOTO`/`RESUME NEXT` (via pure-PIR label-token dispatch), `GOSUB`/`RETURN` (`returns_twice` `setjmp`), and multi-module compilation (`NAMESPACE`/`PUBLIC`/`EXTERN`).
- Inline `ASM ... END ASM` blocks inside normal procedures are cleanly rejected with a diagnostic because PIR v1.0.0 omits constraint-string inline assembly inside SSA blocks (`docs/PIR.md` §1.3); `NAKED` procedures emit PIR `naked` `.asm` procedures.
