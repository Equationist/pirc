# `oberon-pir` — Project Oberon (Oberon-07) → PIR v1.0.0 Compiler

`oberon-pir` is a refactoring of Niklaus Wirth's **Project Oberon 2013** single-pass Oberon-07 compiler (`ORS`, `ORB`, `ORG`, `ORP` from `or.zip`) to emit **PIR v1.0.0 HIR** instead of RISC-5 native code, bootstrapped from zero prebuilt Oberon binaries via `pirboot`.

## Pure-PML Zero-Binary Bootstrap Pipeline

Unlike frontends that require a hand-written Stage-0 compiler, `oberon-pir` bootstraps **directly** from its unmodified Oberon-07 compiler sources using pure declarative PML ([`boot/oberon.pml`](../../boot/oberon.pml)):

1. **Stage 1 (`build/boot/oberon_pir_s1`):** `build/pirboot` compiles `oberon-pir`'s refactored Project Oberon sources (`stdlib/{ORRT,Args,Files,Texts,Oberon}.Mod` + `src/{ORS,ORB,ORL,ORG,ORP,ORPir}.Mod`) directly via `boot/oberon.pml` into `build/boot/oberon_pir_s1.pir`, which `pirc` verifies, compiles, and links with `runtime/or_pir_rt.c` (zero Stage-0 compiler code, zero prebuilt Oberon binaries).
2. **Stage 2 (`bin/oberon-pir`):** Stage 1 (`oberon_pir_s1`) separately compiles all 15 Oberon-07 modules into `.smb` symbol files and verified `.pir` → `.o` object files, linking the self-hosted `bin/oberon-pir`.
3. **Fixpoint (`make fixpoint`):** Stage 2 (`bin/oberon-pir`) recompiles all 15 modules and confirms a **0-byte diff** against Stage 1 across all `.smb` and `.pir` outputs.

## Quick Start

```sh
# From repository root:
make oberon-pir
make test-oberon

# Compile a library MODULE to .smb + PIR v1.0.0 HIR:
./frontends/oberon-pir/bin/oberon-pir \
  -I frontends/oberon-pir/build/stdlib/aarch64-apple-darwin/smb \
  --out-dir /tmp -o /tmp/MyMod.pir MyMod.Mod

# Compile a main program MODULE to PIR v1.0.0 HIR (emitting @main):
./frontends/oberon-pir/bin/oberon-pir \
  -I frontends/oberon-pir/build/stdlib/aarch64-apple-darwin/smb \
  -I /tmp --no-sym --main -o /tmp/Prog.pir Prog.Mod

# Verify, compile to native object, and link with stdlib:
./build/pirc --verify-hir /tmp/Prog.pir
./build/pirc -O2 -c /tmp/Prog.pir -o /tmp/Prog.o
cc /tmp/Prog.o frontends/oberon-pir/build/stdlib/aarch64-apple-darwin/liboberonstdlib.a -o /tmp/Prog -lm
/tmp/Prog
```

## Layout

- `src/ORS.Mod` — Oberon-07 lexical scanner (refactored from Project Oberon `ORS.Mod`)
- `src/ORB.Mod` — Symbol table, Universe/`SYSTEM` definitions, and portable `.smb` symbol-file reader & writer (refactored from `ORB.Mod`)
- `src/ORL.Mod` — PIR v1.0.0 HIR module, procedure, `.data`/`.rodata`, type descriptor, `extern`, and `.sig` emitter
- `src/ORG.Mod` — PIR v1.0.0 HIR code generator (replacing RISC-5 `ORG.Mod`)
- `src/ORP.Mod` — Recursive-descent Oberon-07 parser and type checker (refactored from `ORP.Mod`, adding numeric/char `CASE` alongside type-`CASE`)
- `src/ORPir.Mod` — Unix CLI driver (`--target`, `-I`, `--out-dir`, `--main`, `--sym-only`, `--no-sym`, `-o`)
- `stdlib/` — Portable Oberon-07 standard library (`ORRT`, `Args`, `Files`, `Texts`, `Oberon`, `Out`, `In`, `Strings`, `Math`)
- `runtime/or_pir_rt.c` — Strict C99 runtime backing `ORRT.Mod` and heap record type tags (`NEW`)
- `LICENSE.ProjectOberon` — Original Project Oberon 2013 copyright and license notice (Niklaus Wirth, Jürg Gutknecht, Paul Reed)
