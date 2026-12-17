# `f77-pir` — Fortran 77 → PIR v1.0.0 Frontend

`f77-pir` adapts the AT&T / Lucent / Bellcore **`f2c`** Fortran 77 parser and semantic analyzer to emit portable **PIR v1.0.0 HIR** directly, paired with a lean C99 runtime (`runtime/f77_pir_rt.c`).

## Key Features

- **Full Fortran 77 Frontend (Pass 1):** Fixed-form lexing, continuations, `IMPLICIT`, `PARAMETER`, statement functions, multi-dimensional column-major & adjustable-dimension arrays, `COMMON`, `BLOCK DATA`, `EQUIVALENCE`, `DATA`, `SAVE`, `ENTRY`, alternate returns, `DO`/`DO WHILE`, computed/assigned `GOTO`, arithmetic/block `IF`, `CHARACTER` substrings & concatenation, `COMPLEX` & `DOUBLE COMPLEX`, intrinsics, and Fortran I/O (`PRINT`, `READ`, `WRITE`, `FORMAT`, internal files, unformatted files, `OPEN`/`CLOSE`/`REWIND`/`INQUIRE`).
- **Aggressive `noalias` per Fortran 77 Rules (ANSI X3.9-1978 §15.9.3.6):** All Fortran data dummy arguments and hidden return-value buffers are annotated `ptr noalias`, and pure math intrinsics are annotated `readonly, nounwind`, unlocking `pirc`'s LICM, GVN, DSE, and SIMD loop auto-vectorization (e.g., 4× unrolled NEON/AVX2 `DAXPY` with zero runtime alias checks).
- **Direct PIR HIR Emission:** `pir_emit.c` and `pir_data.c` replace f2c's C code generator (`format.c`, `output.c`, `formatdata.c`, `niceprintf.c`, `pread.c`), emitting native PIR `fsqrt`, `fabs`/`abs`, `fmin`/`fmax`/`min_s`/`max_s`, `iptr` array indexing, and endian-portable static `.data`/`.rodata` initializers.
- **Zero External Dependencies:** Pre-generated `gram.c` + `tokdefs.h` and a standalone C99 runtime (`runtime/f77_pir_rt.c` → `build/libf77rt.a`).

## Usage

```sh
# Build f77-pir and libf77rt.a
make -C frontends/f77-pir

# Translate Fortran 77 to PIR HIR
./frontends/f77-pir/f77-pir program.f -o program.pir

# Compile and link with pirc
./build/pirc -O2 -c program.pir -o program.o
cc program.o frontends/f77-pir/build/libf77rt.a -lm -o program
./program

# Run the Fortran 77 test suite (from repo root)
make test-f77
```

## Licensing

Original `f2c` Pass 1 sources retain the permissive AT&T / Lucent Technologies / Bellcore copyright and license (see [`Notice`](./Notice)). PIR backend (`pir_emit.c`, `pir_data.c`, `pir_emit.h`), runtime (`runtime/f77_pir_rt.c`), and tests are licensed under the MIT License.
