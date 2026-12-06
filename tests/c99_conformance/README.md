# ISO/IEC 9899:1999 (C99) Conformance Test Suite for `slimcc-pir` + `pirc`

A self-contained, strict ISO C99 conformance test suite exercising `slimcc-pir -std=c99` and `pirc`, validated against host `clang -std=c99 -pedantic-errors`.

Unlike C11/C17 where `_Complex` and VLAs are optional, ISO C99 mandates full hosted support for `_Complex`, `<complex.h>`, `<tgmath.h>`, VLAs, and all 24 standard C99 library headers, while rejecting C11/C17/C23-only extensions (`_Static_assert`, `_Alignas`, `_Alignof`, `_Generic`, `_Atomic`, `_Noreturn`, `_Thread_local`, anonymous structs/unions, duplicate typedefs, `u8`/`u`/`U` string & char literals).

## Test Classes (101 tests)

- **Class A (`atests/`, 5 tests)** — Compile-only C99 conformance, §5.2.4.1 translation limits, C99-only keyword preservation, `_Complex` & VLA `[*]`/`[static const restrict N]` declarators, and inclusion of all 24 C99 standard headers.
- **Class B (`btests/`, 64 tests)** — Negative compile-time syntax & C99 constraint violations across §6.4 (lexical), §6.5 (expressions), §6.7 (declarations), §6.8 (statements), and §6.10 (preprocessor), including rejection of C11/C23 extensions in C99 mode and all `_Complex` constraint violations.
- **Class C (`ctests/`, 27 tests)** — Executable runtime conformance & historical/fuzzer compiler bug regressions (`--filter _bug_`): Csmith seed 293 / C99 §5.2.4.1 deep expression & call nesting (64+ nested calls / 128 nested parens), GCC PR24581/PR30789 real/complex domain preservation (`real * Inf` & `-0.0`), GCC PR61859/PR48814/PR59592/LLVM PR14461 Annex G Inf/NaN complex mul/div & overflow/underflow scaling, GCC PR50213/PR68146/LLVM #38184/PR22230 complex aliasing/retbuf/union/volatile/loop rotation/matmul, GCC PR28901 complex truthiness/loops/signed-zero, Annex G.6 `csqrt`/`clog` branch cuts & `cproj`/`cabs`, GCC PR25993 `<tgmath.h>` real-to-complex & non-generic params, GCC PR23171/DR 235 C99 implicit selection/iteration block scopes, GCC PR43402/PR46499/PR61162/Clang #20420 VLA `sizeof`/ptr-diff/typedef-loop/recursion, GCC PR52400/DR 257 compound literal `goto` re-init & lvalues, GCC PR36671/PR44136/PR51472/PR53908 designated initializer continuation/union switch/FAM tail-pad copy, C99 §6.5.5p6 trunc-toward-zero div/rem & §6.4.4.1 decimal/hex constant signedness & GCC PR21718 subnormal/max hex floats, GCC PR58844/DR 256 empty macro args/placemarkers/`#__VA_ARGS__`/wide `_Pragma`, plus full `<complex.h>`, `<tgmath.h>`, `<fenv.h>`, `<stdint.h>`, `<inttypes.h>`, `<iso646.h>`, `<math.h>`, `<stdio.h>`, and `<stdlib.h>` (incl. 0-length `realloc(p, 0) == NULL`).
- **Class L (`ltests/`, 5 tests)** — Multi-TU C99 `inline` + `extern inline` linkage, GCC PR33763 `static inline` TU isolation & external address identity, duplicate-symbol link rejection, and bidirectional `slimcc-pir -std=c99` ↔ `clang -std=c99` `_Complex` ABI interop (including `float _Complex` non-promotion in variadics, complex HFAs/structs, and GCC PR41512/LLVM PR12207 FP-register exhaustion & AAPCS64 all-or-nothing spills).

## Usage

```sh
# Build the C99 conformance runner
make -C tests/c99_conformance

# Run the full C99 suite on slimcc-pir + pirc at -O2 with PIR HIR verification
./tests/c99_conformance/run_c99 --opt O2 --verify-pir --verbose

# Run across all optimization levels (-O0, -O1, -O2)
./tests/c99_conformance/run_c99 --opt all --verify-pir --verbose

# Run on x86-64 (via Rosetta 2 on Apple Silicon)
./tests/c99_conformance/run_c99 --target x86_64-apple-darwin --opt O2 --verify-pir --verbose

# Validate the suite itself against host clang (-std=c99 -pedantic-errors)
./tests/c99_conformance/run_c99 --compiler clang --opt O2 --verbose
```
