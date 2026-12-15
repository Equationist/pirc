# `m2-pir` — MacMETH Modula-2 (PIM4) → PIR v1.0.0 Compiler

`m2-pir` is a refactoring of the classic ETH Zurich **MacMETH Modula-2 V3.3** single-pass compiler (*Programming in Modula-2*, 4th Edition, Niklaus Wirth / Jürg Gutknecht / Werner Heiz / Hermann Seiler, 1992) to emit **PIR v1.0.0 HIR** instead of Motorola MC68000/MC68040 native code, bootstrapped from zero prebuilt Modula-2 binaries via `pirboot`.

## Pure-PML Zero-Binary Bootstrap Pipeline

Like `frontends/oberon-pir`, `m2-pir` bootstraps **directly** from its unmodified Modula-2 compiler sources using pure declarative PML ([`boot/m2.pml`](../../boot/m2.pml)):

1. **Stage 1 (`build/boot/m2_pir_s1`):** `build/pirboot` compiles `m2-pir`'s refactored MacMETH sources (`stdlib/{M2RT,System,Terminal,Args,FileSystem,FileUtil}.DEF/.MOD` + `src/M2*.DEF/.MOD`) directly via `boot/m2.pml` into `build/boot/m2_pir_s1.pir`, which `pirc` verifies, compiles, and links with `runtime/m2_pir_rt.c` (zero Stage-0 compiler code, zero prebuilt Modula-2 binaries).
2. **Stage 2 (`bin/m2-pir`):** Stage 1 (`m2_pir_s1`) separately compiles all 17 `.DEF` modules into `.SBM` symbol files and all 17 `.MOD` modules into verified `.pir` → `.o` object files, linking the self-hosted `bin/m2-pir`.
3. **Fixpoint (`make fixpoint`):** Stage 2 (`bin/m2-pir`) recompiles all 17 `.DEF` and 17 `.MOD` modules and confirms a **0-byte diff** against Stage 1 across all `.SBM` and `.pir` outputs.

## Quick Start

```sh
# From repository root:
make m2-pir
make test-m2

# Compile a DEFINITION MODULE to .SBM:
./frontends/m2-pir/bin/m2-pir -I frontends/m2-pir/build/stdlib/aarch64-apple-darwin/sbm \
  --out-dir /tmp MyMod.DEF

# Compile a MODULE / IMPLEMENTATION MODULE to PIR v1.0.0 HIR:
./frontends/m2-pir/bin/m2-pir -I frontends/m2-pir/build/stdlib/aarch64-apple-darwin/sbm \
  -I /tmp -o /tmp/Prog.pir Prog.MOD

# Verify, compile to native object, and link with stdlib:
./build/pirc --verify-hir /tmp/Prog.pir
./build/pirc -O2 -c /tmp/Prog.pir -o /tmp/Prog.o
cc /tmp/Prog.o frontends/m2-pir/build/stdlib/aarch64-apple-darwin/libm2stdlib.a -o /tmp/Prog -lm
/tmp/Prog
```

## Layout

- `src/M2DA.DEF/.MOD` — Compiler AST/symbol/type data definitions, alignment, and arena heap
- `src/M2SA.DEF/.MOD` — PIM4 Modula-2 lexical scanner
- `src/M2TA.DEF/.MOD` — Scope and symbol-table handler + Universe/`SYSTEM` definitions
- `src/M2RA.DEF/.MOD` — Portable `.SBM` symbol-file reader & writer for separate compilation
- `src/M2LA.DEF/.MOD` — PIR v1.0.0 HIR module, function, `data`, `extern`, and `sig` emitter
- `src/M2HA.DEF/.MOD` — PIR v1.0.0 HIR code generator (replacing 68k `M2HA.MOD`/`M2HA40.MOD`)
- `src/M2EA.DEF/.MOD` — Expressions, short-circuit booleans, sets, `WITH`, and standard procedures
- `src/M2CA.DEF/.MOD` — Control flow (`IF`/`CASE`/`WHILE`/`REPEAT`/`LOOP`/`FOR`), calls, module init
- `src/M2Pir.MOD` — Recursive-descent parser and Unix CLI driver (refactored from `CompileN.MOD`)
- `stdlib/` — Portable Modula-2 standard library (`M2RT`, `System`, `Storage`, `Terminal`, `InOut`, `RealInOut`, `FileSystem`, `FileUtil`, `Args`)
- `runtime/m2_pir_rt.c` — Strict C99 runtime backing `M2RT.DEF`
- `COPYRIGHT.ETH` — Original ETH Zurich 1992 copyright and license notice
- `ErrList.DOK` — MacMETH V3.3 compiler error code reference
