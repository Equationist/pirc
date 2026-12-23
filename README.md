# PIRC — Portable Intermediate Representation (PIR) Compiler

PIRC is a permissively licensed optimizing compiler backend and linker built around the PIR intermediate representation ([`docs/PIR.md`](./docs/PIR.md)), supporting 31 target architectures (119 canonical target triples) and bundled with frontends for C, Ada 83, Fortran 77, Pascal (ISO 7185), Oberon-07, Modula-2, Algol 68RS, Multics PL/I, Multics BASIC, and COBOL-74 (Multics COBOL) (with separate source-only bridges for additional upstream compilers).

## Motivation

Building a new language compiler shouldn't require re-implementing target calling conventions, ABI lowering, and machine code generation just to get fast native binaries. PIRC is designed so language implementers can focus on semantics and static analysis in a single portable front-end and let an off-the-shelf backend handle target details.

None of the existing compilation target options met this gap:

- **Transpiling to C** constrains the language semantics you can express cleanly due to C's undefined behavior, strict aliasing rules, and limited control over calling conventions or unwinding, and transpiling instead of emitting IR is less conducive to later evolving toward a standalone end-to-end compiler.
- **LLVM** does not provide a truly portable IR; front-ends must still embed target-specific C ABI rules, calling conventions, and layout details directly into the IR they emit.
- **WebAssembly** is portable, but doesn't provide the close-to-the-metal native compilation needed for systems and embedded targets.
- **Lightweight backends** (such as QBE) are simple to target, but leave significant optimization performance on the table and support only a limited set of architectures.

Crucially, because PIR has a small, well-defined specification ([`docs/PIR.md`](./docs/PIR.md)), it gives language implementers a stable target: you can target PIR to bootstrap and ship across 31 architectures with PIRC today, and remain free to build your own optimizer or native backend for PIR in the future without rewriting your front-end.

## Features

- **Lean Codebase:** Roughly 50k lines of C for the IR, lowering pipeline, and SSA optimizer, and around 6k lines for a typical target backend.
- **Strict C99, Zero External Dependencies:** Compiles cleanly with `-std=c99 -Wall -Wextra -Werror -Wswitch-enum -Wconversion -Wshadow -Wstrict-prototypes -Wmissing-prototypes` using only the C99 standard library and minimal POSIX APIs.
- **Two-Tier Progressive IR (`HIR` → `LIR`):** Single human-readable text format with strict HIR and LIR verifiers (`--verify-hir`, `--verify-lir`).
- **Progressive Target Lowering:** Lowers structured exceptions (shadow-stack TLS unwind or PC-range unwind tables), `va_list`/varargs, platform C ABIs, aggregates, `i128`, `f16`/soft-float, and fixed-width SIMD.
- **SSA Optimizer (`-O0` / `-O1` / `-O2` / `-O3`):** CFG simplification, `mem2reg`, dominator-scoped GVN + constant folding, LICM, DSE, DCE, inlining, loop rotation, full and partial (`-O3`) loop unrolling, `[fast]` FMA contraction, SLP vectorization, and 128/256/512-bit SIMD loop + reduction auto-vectorization.
- **Reference LIR Interpreter (`--interp`):** Provenance- and alignment-checking interpreter used as a differential oracle against `-O2`/`-O3` and native codegen.
- **Direct Codegen & Universal Linker (`pirld` / `pirc link`):** Assembly emission (`-S`) and direct in-process object emission (`-c`), paired with a built-in zero-dependency linker for ELF32/ELF64, Mach-O 64-bit, and PE32+ / COFF 64-bit.

## Frontends

Inclusion criteria: notable programming languages with C or self-hosting open-source front-end implementations (permissively licensed for bundled frontends), with the exception of very high-complexity languages (i.e. C++ and Rust). Where necessary (Ada-83, Modula-2, Oberon-07, D, Blaise Pascal), a bootstrap was built to ensure no external dependencies other than a C compiler.

### Adapted Frontends

All vendored frontends in this repository are permissively licensed under MIT/BSD-like terms (see [Licensing](#licensing)) and are bundled prebuilt in the `-full` release archives alongside the core backend (which is also available standalone):

- **C** ([`frontends/cc-pir/`](./frontends/cc-pir/)) — Adapted from [`slimcc`](https://github.com/fuhsnn/slimcc), with 3-stage self-hosting bootstrap support.
- **Fortran 77** ([`frontends/f77-pir/`](./frontends/f77-pir/)) — Adapted from AT&T/Bellcore [`f2c`](https://www.netlib.org/f2c/), emitting PIR HIR with Fortran `noalias` semantics and a standalone C99 runtime.
- **Ada 83** ([`frontends/ada-pir/`](./frontends/ada-pir/)) — Built on the vendored [`diana`](https://github.com/reznikmm/diana) Ada 83 frontend (`frontends/ada-pir/diana/`), bootstrapped via `pirboot`.
- **Modula-2 (PIM4)** ([`frontends/m2-pir/`](./frontends/m2-pir/)) — Refactored from ETH Zurich's MacMETH Modula-2 V3.3 compiler, with a pure-PML self-hosting bootstrap.
- **Oberon-07** ([`frontends/o7-pir/`](./frontends/o7-pir/)) — Refactored from Niklaus Wirth's Project Oberon 2013 compiler, with a pure-PML self-hosting bootstrap.
- **Pascal (ISO 7185)** ([`frontends/p5-pir/`](./frontends/p5-pir/)) — Adapted from [`Pascal-P5`](https://github.com/samiam95124/Pascal-P5) (ETH Zurich Pascal-P4 / ISO 7185), with a pure-PML self-hosting bootstrap.
- **Algol 68RS** ([`frontends/a68-pir/`](./frontends/a68-pir/)) — Adapted from DRA/RSRE [`ctrans`](https://github.com/NevilleDNZ/ella2000-mirror/tree/trunk/ctrans) (`rscompiler.a68`), 100% self-hosted in Algol 68RS with a pure-PML bootstrap.
- **PL/I (Multics)** ([`frontends/pl1-pir/`](./frontends/pl1-pir/)) — Adapted from the MIT Multics [`bound_pl1_`](https://www.multicians.org/source-index.html) compiler frontend, 100% self-hosted in PL/I with a lean C99 Stage-0 bootstrap and 32/64-bit integer semantics.
- **BASIC (Multics BASIC)** ([`frontends/basic-pir/`](./frontends/basic-pir/)) — Adapted from the MIT Multics [`bound_basic_`](https://www.multicians.org/source-index.html) compiler, written in 100% PL/I and compiled by self-hosted `pl1-pir`, with a standalone C99 PAL-backed runtime (`MAT` linear algebra, dynamic strings, `PRINT USING`).
- **COBOL-74 (Multics COBOL)** ([`frontends/cobol-pir/`](./frontends/cobol-pir/)) — Adapted from the MIT Multics [`bound_cobol_front_`](https://www.multicians.org/source-index.html) compiler, written in 100% PL/I and compiled by self-hosted `pl1-pir`, supporting fixed- and free-format COBOL-74 with a standalone C99 PAL-backed runtime.

### Bridges to Standard Upstream Frontends

Each bridge links directly against unmodified upstream compiler sources (zero upstream edits, no upstream code vendored) and must be built from source (not included in prebuilt release archives). While the bridge code in this repository is MIT-licensed, the upstream compilers themselves carry their own licenses—including GPL-3.0, LGPL-3.0, Apache-2.0, Boost, and MIT (see [Licensing](#licensing)):

- **Zig** ([`frontends/zig-pir/`](./frontends/zig-pir/)) — [`ziglang/zig`](https://github.com/ziglang/zig) (AIR → PIR)
- **D (D2)** ([`frontends/dmd-pir/`](./frontends/dmd-pir/)) — [`dlang/dmd`](https://github.com/dlang/dmd) (with zero-binary `pirboot` bootstrap)
- **Nim** ([`frontends/nim-pir/`](./frontends/nim-pir/)) — [`nim-lang/Nim`](https://github.com/nim-lang/Nim)
- **C2** ([`frontends/c2-pir/`](./frontends/c2-pir/)) — [`c2lang/c2compiler`](https://github.com/c2lang/c2compiler)
- **C3** ([`frontends/c3-pir/`](./frontends/c3-pir/)) — [`c3lang/c3c`](https://github.com/c3lang/c3c)
- **Hare** ([`frontends/hare-pir/`](./frontends/hare-pir/)) — [`harec`](https://git.sr.ht/~sircmpwn/harec) (zero QBE; 64-bit little-endian targets only)
- **V** ([`frontends/v-pir/`](./frontends/v-pir/)) — [`vlang/v`](https://github.com/vlang/v) (SSA → PIR)
- **Blaise (Object Pascal)** ([`frontends/blaise-pir/`](./frontends/blaise-pir/)) — [`graemeg/blaise`](https://github.com/graemeg/blaise) (`ICodeGen` → PIR; 64-bit little-endian targets only)
- **FreePascal (`fpc`)** ([`frontends/fpc-pir/`](./frontends/fpc-pir/)) — [`freepascal.org/fpc/source`](https://gitlab.com/freepascal.org/fpc/source) (zero-binary `pirboot` bootstrap, `pass_2` → PIR)
- **FreeBASIC (`fbc`)** ([`frontends/fbc-pir/`](./frontends/fbc-pir/)) — [`freebasic/fbc`](https://github.com/freebasic/fbc) (`IR_VTBL` → PIR)

## Supported Targets

PIRC supports 31 target architectures (119 canonical target triples) across bare-metal (`elf`/`none`/`eabi`/`eabihf`), Linux (`gnu`/`musl`), macOS (`darwin`), Windows (`msvc`/`gnu`), UEFI (`uefi`), FreeBSD, OpenBSD, NetBSD, and DragonFly BSD:

### 64-bit

| Architecture | Endianness | Supported OS / Environments |
|---|---|---|
| `x86_64` | LE | Linux, macOS, Windows, UEFI, FreeBSD, OpenBSD, NetBSD, DragonFly BSD, bare-metal |
| `aarch64` (ARM64) | LE | Linux, macOS, Windows, UEFI, FreeBSD, OpenBSD, NetBSD, bare-metal |
| `riscv64` | LE | Linux, FreeBSD, OpenBSD, NetBSD, bare-metal |
| `powerpc64le` / `powerpc64` | LE / BE | Linux, FreeBSD, OpenBSD, bare-metal |
| `sparc64` | BE | Linux, FreeBSD, OpenBSD, NetBSD, bare-metal |
| `mips64` / `mips64el` | BE / LE | Linux, FreeBSD, OpenBSD, NetBSD, bare-metal |
| `loongarch64` | LE | Linux, OpenBSD, bare-metal |
| `s390x` | BE | Linux, bare-metal |

### 32-bit

| Architecture | Endianness | Supported OS / Environments |
|---|---|---|
| `i386` | LE | Linux, FreeBSD, OpenBSD, NetBSD, bare-metal |
| `armv7`, `armv6` (ARM32) | LE | Linux (`gnueabihf`/`gnueabi`), FreeBSD, OpenBSD, NetBSD, bare-metal (`eabihf`/`eabi`) |
| `armv5te`, `armv4t` (ARM32) | LE | Linux (`gnueabi`), bare-metal (`eabi`) |
| `thumbv7em`, `thumbv7m` (Thumb-2) | LE | `thumbv7em`: Linux (`gnueabihf`), bare-metal (`eabihf`); `thumbv7m`: bare-metal (`eabi`) |
| `thumbv8m.main` (Thumb-2 / ARMv8-M Mainline) | LE | bare-metal (`eabihf`/`eabi`) |
| `riscv32` | LE | Linux, NetBSD, bare-metal |
| `powerpc` (PPC32) | BE | Linux, FreeBSD, OpenBSD, NetBSD, bare-metal |
| `mips` / `mipsel` (MIPS32) | BE / LE | Linux, FreeBSD, NetBSD, bare-metal |
| `sparc` (SPARC32) | BE | Linux, NetBSD, bare-metal |
| `m68k` | BE | Linux, NetBSD, bare-metal |
| `xtensa` | LE | Linux, bare-metal |

### Embedded & 8/16-bit MCUs (bare-metal)

| Architecture | Pointer / Int Width | Endianness | Notes |
|---|---|---|---|
| `riscv32ec` | 32-bit | LE | RISC-V RV32EC (`elf`) |
| `thumbv6m`, `thumbv8m.base` | 32-bit | LE | ARM Thumb-1 / Cortex-M0, M0+, M23 (`none-eabi`) |
| `avr` | 16-bit | LE | AVR 8-bit / 16-bit pair (`elf`) |
| `msp430` | 16-bit | LE | TI MSP430 (`elf`) |
| `pic18` | 16-bit | LE | Microchip PIC18 (`elf`) |
| `pic16` | 16-bit | LE | Microchip PIC16 Enhanced Mid-Range (`elf`) |
| `i8051` | 16-bit | LE | Intel 8051 / MCS-51 (`elf`) |
| `z80` | 16-bit | LE | Zilog Z80 (`elf`) |
| `stm8` | 16-bit | BE | STMicroelectronics STM8 (`elf`) |
| `mos6502` | 16-bit | LE | MOS 6502 (`elf`) |
| `mos65c02` | 16-bit | LE | WDC 65C02 (`elf`) |
| `mos65816` | 16-bit | LE | WDC 65816 (`elf`) |
| `i8086` | 16-bit | LE | Intel 8086 Real Mode (`elf`) |
| `pic24` | 16-bit | LE | Microchip PIC24 / dsPIC (`elf`) |

Optional SIMD and ISA extensions can be selected via `--caps=<profile>` (comma-separated: `default`, `scalar`, `avx2`, `avx512`, `fma`, `bmi2`, `x86-64-v3`, `x86-64-v4`, `rvv`, `rvv256`, `rvv512`, `msa`, `vsx`, `vx`, `lsx`, `notraparith`, `minimal`).

Run `./build/pirc --list-targets` for the full list of canonical target triples, and `--target=<triple> --print-target-info` for target ABI metadata.

## Performance

Relative C benchmark performance across compilers (normalized to Clang = 100%):

| Rank | Compiler | Performance |
|---:|---|---:|
| 1 | Clang / LLVM | 100% |
| 2 | GCC | 95% |
| **3** | **cc-pir / PIRC** | **89%** |
| 4 | cparser / libFirm | 60% |
| 5 | c2mir | 46% |
| 6 | cproc / QBE | 44% |
| 7 | CompCert | 41% |
| 8 | PCC | 32% |
| 9 | TCC | 24% |

These were benchmarked on an independent (i.e. not specifically optimized for by PIRC) benchmark suite consisting of Embench-IoT and PolyBench/C, on an x86_64 CPU.

## Quick Start

```sh
# Build pirc and pirld (build/pirc, build/pirld)
make

# Run release tests, sanitizer tests, and linker tests
make test
make test-san
make test-ld

# Build the entire compiler suite (only Make, a C compiler, linker/ar, and POSIX sh needed)
make suite

# Build & test individual frontends (examples)
make cc-pir     && make bootstrap
make f77-pir    && make test-f77
make ada-pir    && make test-ada
make m2-pir     && make test-m2
make o7-pir     && make test-o7
make p5-pir     && make test-p5
make a68-pir    && make test-a68
make pl1-pir    && make test-pl1
make basic-pir  && make test-basic
make cobol-pir  && make test-cobol
make zig-pir    && make test-zig
make dmd-pir    && make test-dmd
make nim-pir    && make test-nim
make c2-pir     && make test-c2
make c3-pir     && make test-c3
make hare-pir   && make test-hare
make v-pir      && make test-v
make blaise-pir && make test-blaise
make fpc-pir    && make test-fpc
make fbc-pir    && make test-fbc
```

## Documentation & Repository Layout

- [`docs/PIR.md`](./docs/PIR.md) — PIR v1.0.0 specification
- [`docs/PAL.md`](./docs/PAL.md) — Optional Platform Abstraction Layer (`__pir_os_*`) specification
- [`docs/PML.md`](./docs/PML.md) — Declarative PML (`pirboot`) language specification for bootstrapping without binary dependence
- [`docs/PML_TUTORIAL.md`](./docs/PML_TUTORIAL.md) — Step-by-step Pascal-S tutorial for writing a `.pml` frontend
- `src/` — PIRC compiler, `pirboot`, and `pirld` universal linker
- `runtime/` — Minimal native shadow-stack exception runtime (`pir_rt.c`) and target/PAL runtimes
- `boot/` — Declarative PML bootstrap grammars and Stage-0 sources
- `frontends/` — Language frontends and upstream compiler bridges
- `tests/` — Unit, round-trip, verifier, interpreter, lowering, optimization, ABI conformance, bootstrap, frontend, and benchmark suites

## AI Use

This project was undergoing planning / design for years, but was finally built with extensive assistance from AI coding agents. A compiler suite of this scope (an optimizing middle-end, 31 target backends, a universal linker, and 20 language frontends) would have been a gargantuan undertaking otherwise, and those likely to benefit from it (language implementers) are unlikely to have the requisite sustained interest in writing such a project in C. To maximize robustness and catch subtle bugs, PIRC and its frontends have been extensively fuzzed, verified after every IR pass under ASan/UBSan, and differentially tested against the reference LIR interpreter and upstream compilers across conformance suites and self-hosting bootstraps.

Because PIR is defined by an independent specification ([`docs/PIR.md`](./docs/PIR.md)), PIRC does not have to be the only implementation. Indeed, the author plans to hand-write an alternative backend for PIR after finishing the design of a new own programming language, and you are encouraged to write your own PIR backend or optimizer as well if that interests you!

## Licensing

This repository is licensed under the MIT License (see [`LICENSE`](./LICENSE)). All bundled/vendored frontends (C, Fortran 77, Ada 83, Pascal-P5, Modula-2, Oberon-07, Algol 68RS, Multics PL/I, Multics BASIC, and Multics COBOL-74) are permissively licensed under MIT/BSD-like terms (or public domain), with original upstream copyright notices preserved:

- PIRC compiler, `pirboot`, `pirld`, runtime, frontend adaptations/bridges, documentation, and test suites: Copyright (c) 2026 Ummon Karpe ([`LICENSE`](./LICENSE)).
- `frontends/cc-pir/`: Adapted from upstream [`slimcc`](https://github.com/fuhsnn/slimcc), licensed under the MIT License (see [`frontends/cc-pir/LICENSE`](./frontends/cc-pir/LICENSE) and [`frontends/cc-pir/README_PIR.md`](./frontends/cc-pir/README_PIR.md)).
- `frontends/f77-pir/`: Adapted from AT&T/Lucent/Bellcore [`f2c`](https://www.netlib.org/f2c/) (see [`frontends/f77-pir/Notice`](./frontends/f77-pir/Notice) and [`frontends/f77-pir/README.md`](./frontends/f77-pir/README.md)).
- `frontends/ada-pir/diana/`: Vendored from [`reznikmm/diana`](https://github.com/reznikmm/diana), released into the public domain under The Unlicense (see [`frontends/ada-pir/diana/LICENSE`](./frontends/ada-pir/diana/LICENSE)).
- `frontends/m2-pir/`: Refactored from the ETH Zurich MacMETH Modula-2 V3.3 compiler (Copyright 1992 Departement Informatik, ETH Zuerich; see [`frontends/m2-pir/COPYRIGHT.ETH`](./frontends/m2-pir/COPYRIGHT.ETH)).
- `frontends/o7-pir/`: Refactored from the Project Oberon 2013 compiler (`or.zip`; Copyright (C)2013 Niklaus Wirth, Juerg Gutknecht, Paul Reed; see [`frontends/o7-pir/LICENSE.ProjectOberon`](./frontends/o7-pir/LICENSE.ProjectOberon)).
- `frontends/p5-pir/`: Adapted from [`Pascal-P5`](https://github.com/samiam95124/Pascal-P5) (ETH Zurich Pascal-P4 public domain + Copyright (c) 2020 Scott A. Franco, BSD 2-Clause License; see [`frontends/p5-pir/LICENSE.Pascal-P5`](./frontends/p5-pir/LICENSE.Pascal-P5)).
- `frontends/a68-pir/`: Adapted from the DRA/RSRE Algol 68RS `ctrans` frontend (Crown Copyright 1993, Defence Research Agency; see [`frontends/a68-pir/LICENSE.DRA`](./frontends/a68-pir/LICENSE.DRA) and [`frontends/a68-pir/README.md`](./frontends/a68-pir/README.md)).
- `frontends/pl1-pir/`: Adapted from the MIT Multics `bound_pl1_` PL/I compiler frontend, licensed under the Multics License (see [`frontends/pl1-pir/LICENSE.Multics`](./frontends/pl1-pir/LICENSE.Multics) and [`frontends/pl1-pir/README.md`](./frontends/pl1-pir/README.md)).
- `frontends/basic-pir/`: Adapted from the MIT Multics `bound_basic_` BASIC compiler frontend, licensed under the Multics License (see [`frontends/basic-pir/LICENSE.Multics`](./frontends/basic-pir/LICENSE.Multics) and [`frontends/basic-pir/README.md`](./frontends/basic-pir/README.md)).
- `frontends/cobol-pir/`: Adapted from the MIT Multics `bound_cobol_front_` COBOL compiler frontend, licensed under the Multics License (see [`frontends/cobol-pir/LICENSE.Multics`](./frontends/cobol-pir/LICENSE.Multics) and [`frontends/cobol-pir/README.md`](./frontends/cobol-pir/README.md)).

**Upstream frontend bridges:** The bridge glue code in `frontends/{zig,dmd,nim,c2,c3,hare,v,blaise,fpc,fbc}-pir/` is MIT-licensed and contains no vendored upstream compiler sources. When built from source, each bridge downloads and links against the corresponding upstream compiler, which remains governed by its own upstream license (for example, GPL-3.0 for `harec`, GPL-2.0+ for `fpc` and `fbc` compiler sources / LGPL-2.1+ with static-linking exception for `libfb`, LGPL-3.0 for `c3c` compiler sources, Apache-2.0 for `c2compiler` and `blaise`, Boost Software License 1.0 for `dmd`, and MIT for `zig`, `Nim`, and `v`). Consult each upstream project's license before redistributing binaries built with these bridges.
