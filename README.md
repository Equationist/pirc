# pirc — Portable Intermediate Representation (PIR) Reference Compiler

`pirc` is a strict C99 reference compiler, verifier, optimizer, LIR interpreter/sanitizer, and native code generator for the **Portable Intermediate Representation (PIR)** v1.0.0 (`docs/PIR.md`).

## Features

- **Strict C99, Zero External Dependencies:** Compiles cleanly with `-std=c99 -Wall -Wextra -Werror -Wswitch-enum -Wconversion -Wshadow -Wstrict-prototypes -Wmissing-prototypes` using only the C99 standard library and minimal POSIX APIs.
- **Two-Tier Progressive IR (`HIR` → `LIR`):** Single human-readable text format with strict HIR and LIR verifiers (`--verify-hir`, `--verify-lir`).
- **Progressive Target Lowering:** Lowers structured exceptions (shadow-stack TLS unwind), `va_list`/varargs, platform C ABIs (`aarch64-apple-darwin`, `aarch64-unknown-linux-gnu`, `x86_64-apple-darwin`, `x86_64-unknown-linux-gnu`, `x86_64-pc-windows-msvc`), aggregates, `i128`, and fixed-width SIMD.
- **SSA Optimizer (`-O0` / `-O1` / `-O2`):** CFG simplification, `mem2reg`, dominator-scoped GVN + constant folding, LICM, DSE, DCE, inlining, `[fast]` FMA contraction, and 128/256/512-bit SIMD loop + reduction auto-vectorization.
- **Reference LIR Interpreter (`--interp`):** Provenance- and alignment-checking interpreter used as a differential oracle against `-O2` and native codegen.
- **Native & WebAssembly Backends:** 24 target architectures (64-bit, 32-bit, 8/16-bit MCUs, and WebAssembly `wasm32`) across bare-metal, Linux, macOS, Windows, and the BSDs, with instruction selection, linear-scan register allocation, frame layout, assembly/WAT emission (`-S`), and direct object/Wasm binary emission (`-c`).
- **Built-in Universal Linker (`pirld` / `pirc link`):** Zero-dependency C99 multi-format linker supporting **ELF32 & ELF64** (all 23 native architectures, LE/BE, GNU `-T` linker scripts, `--gc-sections`, `--oformat=binary`, `.a` archives), **Mach-O 64-bit** (macOS ARM64 & x86-64 PIE executables, `.tbd` v4 & `.dylib` exports, chained fixups, built-in SHA-256 ad-hoc `LC_CODE_SIGNATURE`), and **PE32+ / COFF 64-bit** (Windows x86-64 & ARM64 `.exe`, `.lib` import libraries, `.idata`/`.reloc`/`.tls`).
- **Frontends:**
  - `frontends/cc-pir/`: PIR HIR C frontend adapted from [`slimcc`](https://github.com/fuhsnn/slimcc) with 3-stage self-hosting bootstrap support.
  - `frontends/ada-pir/`: Ada 83 → DIANA → PIR frontend (`diana2pir` + pure-Ada runtime) using the vendored [`diana`](https://github.com/reznikmm/diana) Ada 83 frontend in `frontends/diana/`.
  - `frontends/zig-pir/`: Zero-upstream-edits Zig AIR → PIR backend (`zig-pir`) linking directly against an unmodified upstream Zig compiler frontend.
  - `frontends/blaise-pir/`: Zero-upstream-edits Blaise `ICodeGen` → PIR backend (`blaise-pir`) linking directly against an unmodified, self-hosted upstream [Blaise](https://github.com/graemeg/blaise) compiler frontend.
  - `frontends/hare-pir/`: Zero-upstream-edits Hare checked-AST → PIR backend (`hare-pir`) linking directly against unmodified upstream `harec` frontend sources (zero QBE).
  - `frontends/c3-pir/`: Zero-upstream-edits C3 → PIR backend (`c3-pir`) linking directly against an unmodified upstream [`c3lang/c3c`](https://github.com/c3lang/c3c) pure-C11 compiler frontend.
  - `frontends/nim-pir/`: Zero-upstream-edits Nim 2.2 → PIR backend (`nim-pir`) linking directly against unmodified upstream Nim compiler sources.
  - `frontends/v-pir/`: Zero-upstream-edits V 0.5.3 SSA → PIR backend (`v-pir`) linking directly against unmodified upstream [`vlang/v`](https://github.com/vlang/v) compiler sources.
  - `frontends/m2-pir/`: MacMETH Modula-2 (PIM4) single-pass compiler refactored from MC68000 to emit PIR v1.0.0 HIR, with a **pure-PML** (`boot/m2.pml`, zero Stage-0 compiler) self-hosting bootstrap and 0-byte fixpoint.
  - `frontends/oberon-pir/`: Project Oberon 2013 (Oberon-07) single-pass compiler (`ORS`/`ORB`/`ORG`/`ORP`) refactored from RISC-5 to emit PIR v1.0.0 HIR, with a **pure-PML** (`boot/oberon.pml`, zero Stage-0 compiler) self-hosting bootstrap and 0-byte fixpoint.
  - `frontends/dmd-pir/`: Zero-upstream-edits D2 (DMD v2.114.0) → PIR backend (`dmd-pir`) linking directly against unmodified upstream [`dlang/dmd`](https://github.com/dlang/dmd) frontend sources, with a zero-binary `pirboot` 3-stage self-hosting bootstrap and 0-byte fixpoint.

## Supported Targets

Run `./build/pirc --list-targets` for the full list of canonical target triples (including soft/hard-float, `musl`, `mingw`, and big/little-endian variants) and `--target=<triple> --print-target-info` for ABI metadata.

| Architecture | Bare-metal | Linux | macOS | Windows | FreeBSD | OpenBSD | NetBSD | DragonFly |
|---|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|
| `x86_64` | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ |
| `aarch64` (ARM64) | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ | — |
| `riscv64` | ✓ | ✓ | — | — | ✓ | ✓ | ✓ | — |
| `powerpc64le` | ✓ | ✓ | — | — | ✓ | ✓ | — | — |
| `sparc64` | ✓ | ✓ | — | — | ✓ | ✓ | ✓ | — |
| `mips64` / `mips64el` | ✓ | ✓ | — | — | ✓ | ✓ | ✓ | — |
| `loongarch64` | ✓ | ✓ | — | — | — | ✓ | — | — |
| `s390x` | ✓ | ✓ | — | — | — | — | — | — |
| `i386` | ✓ | ✓ | — | — | ✓ | ✓ | ✓ | — |
| `armv7` (ARM32) | ✓ | ✓ | — | — | ✓ | ✓ | ✓ | — |
| `thumbv7em` / `thumbv7m` (Thumb-2) | ✓ | ✓ | — | — | — | — | — | — |
| `riscv32` | ✓ | ✓ | — | — | — | — | ✓ | — |
| `powerpc` (PPC32) | ✓ | ✓ | — | — | ✓ | ✓ | ✓ | — |
| `mips` / `mipsel` (MIPS32) | ✓ | ✓ | — | — | ✓ | — | ✓ | — |
| `sparc` (SPARC32) | ✓ | ✓ | — | — | — | — | ✓ | — |
| `m68k` | ✓ | ✓ | — | — | — | — | ✓ | — |
| `xtensa` | ✓ | ✓ | — | — | — | — | — | — |
| `thumbv6m` (Thumb-1 / Cortex-M0) | ✓ | — | — | — | — | — | — | — |
| `avr` | ✓ | — | — | — | — | — | — | — |
| `msp430` | ✓ | — | — | — | — | — | — | — |
| `pic18` | ✓ | — | — | — | — | — | — | — |
| `pic16` | ✓ | — | — | — | — | — | — | — |
| `i8051` | ✓ | — | — | — | — | — | — | — |
| `wasm32` | ✓ | — | — | — | — | — | — | — |

## Quick Start

```sh
# Build release compiler & universal linker (build/pirc, build/pirld)
make

# Run dedicated universal linker gate (ELF32/64, Mach-O 64, PE32+, QEMU)
make test-ld

# Run full sanitizer test suite (ASan/UBSan + verify-every-pass)
make test-san

# Run release test suite (M0-M8)
make test

# Run WebAssembly (wasm32) WAT + binary emission & Node.js V8 differential test suite
make test-wasm32

# Build the entire compiler suite (only Make, a C compiler, linker/ar, and POSIX sh needed)
make suite

# Build C frontend and run 3-stage self-hosting bootstrap
make cc-pir
make bootstrap

# Build Ada 83 frontend (zero-GNAT pirboot bootstrap of DIANA + diana2pir) and run Ada 83 tests
make ada-pir
make test-ada

# Build Zig AIR -> PIR backend (pure-C zig1.wasm bootstrap, zero prebuilt Zig) and run Zig tests
make zig-pir
make test-zig

# Bootstrap Blaise (zero-binary pirboot bootstrap), build blaise-pir, and run differential tests
make blaise-pir
make test-blaise

# Bootstrap MacMETH Modula-2 (pure-PML pirboot bootstrap, zero Stage-0 compiler), build m2-pir, verify fixpoint, and run tests
make m2-pir
make test-m2

# Bootstrap Project Oberon-07 (pure-PML pirboot bootstrap, zero Stage-0 compiler), build oberon-pir, verify fixpoint, and run tests
make oberon-pir
make test-oberon

# Bootstrap DMD v2.114.0 (zero-binary pirboot bootstrap, zero upstream edits), build dmd-pir, verify fixpoint, and run D2 tests
make dmd-pir
make test-dmd

# Build C3 -> PIR backend (links read-only against upstream c3c) and run differential tests
make c3-pir
make test-c3

# Build V SSA -> PIR backend (pure-C vc bootstrap, zero prebuilt V) and run differential tests
make v-pir
make test-v
```

## Repository Layout

- `docs/PIR.md` — PIR v1.0.0 specification
- `docs/PAL.md` — Optional Platform Abstraction Layer (`__pir_os_*`) companion specification
- `docs/PML.md` — Declarative PML (`pirboot`) language specification
- `docs/PML_TUTORIAL.md` — Step-by-step Pascal-S tutorial for writing a `.pml` frontend
- `src/` — `pirc` compiler & `pirld` universal linker (`common/`, `ir/`, `analysis/`, `target/`, `lower/`, `opt/`, `interp/`, `obj/`, `ld/`, `backend/`)
- `runtime/` — Minimal native shadow-stack exception runtime (`pir_rt.c`)
- `frontends/cc-pir/` — C → PIR frontend (adapted from `slimcc`)
- `frontends/ada-pir/` — Ada 83 → PIR frontend (`diana2pir`) and runtime
- `frontends/diana/` — Vendored upstream DIANA Ada 83 frontend
- `frontends/zig-pir/` — Zero-upstream-edits Zig AIR → PIR backend (`zig-pir`)
- `frontends/blaise-pir/` — Zero-upstream-edits Blaise `ICodeGen` → PIR backend (`blaise-pir`) and portable C99/PIR runtime
- `frontends/c3-pir/` — Zero-upstream-edits C3 → PIR backend (`c3-pir`) linking against unmodified upstream `c3c`
- `frontends/v-pir/` — Zero-upstream-edits V 0.5.3 SSA → PIR backend (`v-pir`) linking against unmodified upstream `vlang/v`
- `frontends/m2-pir/` — MacMETH Modula-2 (PIM4) → PIR compiler (`m2-pir`), stdlib, and C99 runtime
- `frontends/oberon-pir/` — Project Oberon 2013 (Oberon-07) → PIR compiler (`oberon-pir`), stdlib, and C99 runtime
- `frontends/dmd-pir/` — Zero-upstream-edits DMD v2.114.0 → PIR compiler bridge (`dmd-pir`), `pirboot` Stage-0 bootstrap (`boot/d.pml`), C99/PIR runtimes, and minimal druntime shim
- `tests/` — Unit, round-trip, negative verifier, interpreter, lowering, optimization, C ABI conformance, bootstrap, Ada 83, and benchmark suites

## Licensing

This repository is licensed under the **MIT License** (see [`LICENSE`](./LICENSE)), with original upstream copyright notices preserved:
- `pirc` compiler, `pirboot`, runtime, frontends, documentation, and test suites: Copyright (c) 2026 Ummon Karpe ([`LICENSE`](./LICENSE)).
- `frontends/cc-pir/`: Adapted from upstream [`slimcc`](https://github.com/fuhsnn/slimcc), licensed under the **MIT License** (see [`frontends/cc-pir/LICENSE`](./frontends/cc-pir/LICENSE) and [`frontends/cc-pir/README_PIR.md`](./frontends/cc-pir/README_PIR.md)).
- `frontends/diana/`: Vendored from [`reznikmm/diana`](https://github.com/reznikmm/diana), released into the public domain under **The Unlicense** (see [`frontends/diana/LICENSE`](./frontends/diana/LICENSE)).
- `frontends/m2-pir/`: Refactored from the ETH Zurich MacMETH Modula-2 V3.3 compiler (Copyright 1992 Departement Informatik, ETH Zuerich; see [`frontends/m2-pir/COPYRIGHT.ETH`](./frontends/m2-pir/COPYRIGHT.ETH)).
- `frontends/oberon-pir/`: Refactored from the Project Oberon 2013 compiler (`or.zip`; Copyright (C)2013 Niklaus Wirth, Juerg Gutknecht, Paul Reed; see [`frontends/oberon-pir/LICENSE.ProjectOberon`](./frontends/oberon-pir/LICENSE.ProjectOberon)).
