# cobol-pir — Adapted Multics COBOL Frontend for PIR v1.0.0

`cobol-pir` is an adapted **Multics COBOL (`bound_cobol_front_`) compiler** targeting [PIR v1.0.0](../../docs/PIR.md), written in **100% PL/I** and compiled directly by our self-hosted Multics PL/I compiler ([`pl1-pir`](../pl1-pir/README.md)) through `pirc`, sharing the common Multics PL/I toolkit in [`frontends/common/`](../common/).

## Architecture

- **`multics/`** — Adapted from the MIT Multics `bound_cobol_front_.{1,2,3}.s.archive` COBOL compiler (6 pure-PL/I compilation units total across `multics/` + `src/`, plus shared `pir_emit_util.pl1`):
  - `multics/cobol_reswd_table.pl1`: Pure-PL/I port of Multics `cobol_reswd_table_.alm` and `cobol_res_words.pl1` (authentic Multics COBOL reserved word table and key classification).
  - `multics/cobol_lex.pl1`: Adapted from Multics `cobol_lex.pl1` and `cobol_gns.pl1` (classic fixed-format cols 1–72 with continuation/comments AND free-format auto-detection, `PICTURE` string scanning, `COPY` inclusion, Area-A tracking).
  - `multics/cobol_ddsyntax.pl1`: Adapted from Multics `cobol_idedsyn.pl1`, `cobol_ddsyntax.pl1`, `cobol_ddalloc.pl1`, and `cobol_pic_val_comp.pl1` (`IDENTIFICATION`, `ENVIRONMENT`, and `DATA` divisions; hierarchical `01`..`49`/`66`/`77`/`88` allocation; `PIC`, `USAGE`, `REDEFINES`, `RENAMES`, `OCCURS` + `INDEXED BY`, `SIGN`, `VALUE`).
  - `multics/cobol_pdstax.pl1`: Adapted from Multics `cobol_pdstax.pl1`, `cobol_pd_code.pl1`, and `cobol_repl3.pl1` (multi-program driver, Pass 1 section/paragraph/`PERFORM` pre-scan, Pass 2 statement lowering).
  - `multics/include/`: Shared Multics COBOL headers (`cobol_reswd.incl.pl1`, `cobol_tokens.incl.pl1`, `cobol_dd.incl.pl1`, `cobol_pir_ir.incl.pl1`).
- **`src/`** — Pure-PL/I PIR v1.0.0 backend & CLI driver:
  - `src/cobol_pir_emit.pl1`: Portable, optimizable PIR v1.0.0 HIR code generator supporting all 119 `pirc` targets (2/4/8-byte pointers, clamped alignment, endian-safe data directives).
  - `src/cobol_pir_main.pl1`: CLI driver (`--target=<triple>`, `--fixed`, `--free`, `-I <dir>`, `-o <out.pir>`).
- **`runtime/cobol_pir_rt.c`** — Strict C99 PAL-backed runtime (`libcobolrt.a`, zero POSIX headers; built on `runtime/pir_os.h` and `runtime/pir_rt_bufio.h`): `DISPLAY`, `ACCEPT` (including `DATE`/`DAY`/`TIME`/`DAY-OF-WEEK`/`COMMAND-LINE`), numeric-edited `PIC` formatting, `SEQUENTIAL`/`LINE SEQUENTIAL` file I/O, `INSPECT`, `STRING`, and `UNSTRING`.

## PIR Optimization & Freestanding Highlights

- **Zero-escape scalar `alloca`s**: standalone `COMP`/`BINARY`/`COMP-1`/`COMP-2`/`INDEX` items and unescaped standalone `DISPLAY` numeric items use individual typed `alloca`s promoted cleanly to SSA registers by `mem2reg`.
- **Contiguous byte memory for COBOL records**: group records, `REDEFINES` overlays, 1D/2D/3D `OCCURS` tables, and reference modification (`STR(start:len)`) use exact byte offsets with `align 1` loads/stores (strict-alignment-safe on SPARC/MIPS/ARM/s390x/PPC).
- **Lazily emitted freestanding PIR helpers**: `@__cobol_memcpy`, `@__cobol_memfill`, `@__cobol_memcmp_pad`, `@__cobol_disp_to_i64`, `@__cobol_i64_to_disp`, `@__cobol_bcd_to_i64`, `@__cobol_i64_to_bcd`, `@__cobol_pow_i64`, and `@__cobol_class_test` are emitted internally on demand — computational COBOL programs emit **zero external runtime dependencies** and run across all 119 targets.
- **Portable `PERFORM [THRU]` & `GO TO DEPENDING`**: lowers nested out-of-line `PERFORM ... THRU` via a compact return-site stack + `switch.i32`, and inline `PERFORM VARYING/UNTIL/TIMES` directly to structured CFG loops.

## Build & Test

```sh
# From repository root:
make cobol-pir       # Compiles Multics COBOL PL/I units via pl1-pir -> pirc
make test-cobol      # End-to-end COBOL tests (-O0 == -O2) + cross-target HIR verification
```

## License

- `src/`, `runtime/cobol_pir_rt.c`, `Makefile`, and `tests/cobol/`: Copyright (c) 2026 Ummon Karpe, MIT License (see `../../LICENSE`).
- Adapted Multics COBOL compiler (`multics/`): Multics License (Copyright 1972–1989 MIT, Honeywell Information Systems Inc., Honeywell Bull Inc., Bull HN Information Systems Inc.; see [`LICENSE.Multics`](./LICENSE.Multics)).
