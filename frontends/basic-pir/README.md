# basic-pir — Adapted Multics BASIC Frontend for PIR v1.0.0

`basic-pir` is an adapted **Multics BASIC (`bound_basic_`) compiler** targeting [PIR v1.0.0](../../docs/PIR.md), written in **100% PL/I** and compiled directly by our self-hosted Multics PL/I compiler ([`pl1-pir`](../pl1-pir/README.md)) through `pirc`.

## Architecture

- **`multics/`** — Adapted from the MIT Multics `bound_basic_.s.archive` BASIC compiler (5 pure-PL/I compilation units total across `multics/` + `src/`):
  - `multics/basic_next_line.pl1`: Pure-PL/I port of Multics `basic_next_line.alm` (line numbers, Dartmouth whitespace stripping, case folding, `""` string escapes, `'` remarks, `\` multi-statement separator, `ASC(\)`).
  - `multics/basic_data.pl1`: Pure-PL/I port of Multics `basic_data.alm` (all 35 Multics BASIC statement tables, all 50 built-in numeric/string functions, 43 `ASC(...)` abbreviations, relational operators).
  - `multics/basic_.pl1`: Adapted Multics `basic_.pl1` compiler with a fast Pass 1 metadata/capture/array/loop pre-scan followed by Pass 2 SSA PIR emission.
  - `multics/include/`: Shared Multics BASIC headers (`basic_data.incl.pl1`, `basic_next_line.incl.pl1`, `basic_param_types.incl.pl1`, `basic_pir_ir.incl.pl1`).
- **`src/`** — Pure-PL/I PIR v1.0.0 backend & CLI driver:
  - `src/basic_pir_emit.pl1`: Portable, optimizable PIR v1.0.0 HIR code generator supporting all 119 `pirc` targets (2/4/8-byte pointers, alignment clamping, endian-safe data directives).
  - `src/basic_pir_main.pl1`: CLI driver (`--target=<triple>`, `--fast-math`, `-o <out.pir>`).
- **`runtime/basic_pir_rt.c`** — Strict C99 PAL-backed runtime (`libbasicrt.a`, zero POSIX headers; built on `runtime/pir_os.h` and `runtime/pir_rt_bufio.h`): BASIC zone printing, `PRINT USING`, `INPUT`/`LINPUT`, `DATA`/`READ`/`RESET`, dynamic strings, `MAT` linear algebra (`CON`/`ZER`/`IDN`/`TRN`/`INV`/`DET`/add/sub/mul/dot), `CHANGE`, and file I/O.

## PIR Optimization Highlights

- **Zero-escape scalar `alloca`s**: non-captured BASIC scalars (`A`..`Z9`) use individual typed `alloca`s, promoted cleanly to SSA registers by `mem2reg`.
- **Direct stack arrays**: non-`MAT`/non-redimensioned local numeric arrays use direct `alloca`s + `[inbounds]` `ptr_add` with compile-time strides (zero heap allocation, freestanding, SIMD-vectorizable).
- **Strength-reduced `i32` `FOR` induction variables**: constant-step-1 non-negative `FOR` loops with unmodified control variables run in native `i32` (`add.i32 [unsafe_s]`) and index arrays directly without `fptosi`/`sitofp` round-trips, unlocking `v2f64` SIMD auto-vectorization at `-O2`.
- **Native PIR operations**: `fadd`/`fsub`/`fmul`/`fdiv`/`fneg`/`fabs`/`fsqrt`/`floor`/`ceil`/`fmin`/`fmax`, constant exponent specialization (`x^2`, `x^3`, `x^0.5`), `switch.i32` for `ON ... GOTO`/`GOSUB` and `GOSUB` returns, zero-copy `.rodata` string literals, and lazy extern emission (freestanding programs emit zero runtime calls).

## Build & Test

```sh
# From repository root:
make basic-pir       # Compiles Multics BASIC PL/I units via pl1-pir -> pirc
make test-basic      # End-to-end BASIC tests (-O0 == -O2) + cross-target HIR verification
```

## License

- `src/`, `runtime/basic_pir_rt.c`, `Makefile`, and `tests/basic/`: Copyright (c) 2026 Ummon Karpe, MIT License (see `../../LICENSE`).
- Adapted Multics BASIC compiler (`multics/`): Multics License (Copyright 1972–1988 MIT, Honeywell Information Systems Inc., Honeywell Bull Inc.; see [`LICENSE.Multics`](./LICENSE.Multics)).
