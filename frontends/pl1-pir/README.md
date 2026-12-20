# pl1-pir — Self-Hosted Multics PL/I Frontend for PIR v1.0.0

`pl1-pir` is a **100% self-hosted Multics PL/I compiler** targeting [PIR v1.0.0](../../docs/PIR.md), built directly on the vendored Multics `bound_pl1_` frontend (lexer, parser, semantic translator, and tree utilities) paired with a pure-PL/I PIR HIR backend (`src/pl1_pir_cg.pl1`) and a lean C99 Stage-0 bootstrap (`boot/pl1boot`).

Modern 32/64-bit integer and 8-bit character semantics are used (32-bit words, 8-bit characters, 64-bit pointers on 64-bit targets, 32-bit pointers on 32-bit targets) rather than Honeywell 36-bit/9-bit Multics arithmetic, making `pl1-pir` suitable both for portable PL/I programs and for compiling future adapted Multics compilers (COBOL, BASIC, MacLisp).

## Architecture

- **`multics/`** — Vendored Multics PL/I frontend (`bound_pl1_.{1,2,3,4}.s.archive` and `ldd/include/*.incl.pl1` from the MIT Multics source distribution, 99 `.pl1` modules + 65 `.incl.pl1` headers):
  - `multics/p1/` (22 units): Lexer (`lex.pl1`), recursive-descent parser (`parse.pl1`, `statement_parse.pl1`, `expression_parse.pl1`, `declare_parse.pl1`, `attribute_parse.pl1`, etc.).
  - `multics/p2/` (34 units): Semantic translator (`semantic_translator.pl1`, `declare.pl1`, `declare_structure.pl1`, `operator_semantics.pl1`, `builtin.pl1`, `do_semantics.pl1`, `io_semantics.pl1`, `validate.pl1`, `simplify_offset.pl1`, etc.).
  - `multics/p3/` (43 units): Tree/node builders, type conversion (`convert.pl1`), size/array/descriptor computation (`get_size.pl1`, `get_array_size.pl1`, `declare_descriptor.pl1`, `declare_picture.pl1`), and diagnostics (`error.pl1`, `error_.pl1`).
  - `multics/include/` (65 `.incl.pl1` files): Node structures, op codes, token types, and target sizing tables adapted for 8/32/64-bit targets.
- **`src/`** — Pure-PL/I PIR v1.0.0 backend, CLI driver, compiler tables, and portable shims (24 units):
  - `src/pl1_pir_cg.pl1`: Pure-PL/I PIR HIR code generator lowering the Multics semantic tree (nested procedures with static links, secondary `entry` points, `begin` blocks, `based`/`defined`/`refer` structures, MSB-first bit strings, fixed/varying character strings, `area`/`allocate`/`free`, `label` variables and non-local `goto` via PIR `invoke`/`resume`, builtins, and stream I/O) to verified PIR v1.0.0 HIR.
  - `src/pl1_pir_main.pl1`: CLI driver invoking `parse` → `semantic_translator` → `pl1_pir_cg`.
  - `src/pl1_stat_.pl1`, `src/pl1_nodes_template_.pl1`, `src/pl1_data.pl1`: External static tables and node templates.
  - `src/shims/` (19 units): Pure-PL/I portable replacements for Multics OS library routines (`find_include_file_`, `define_area_`, `release_area_`, `assign_`, `char_to_numeric_`, `bindec`, `binoct`, `picture_info_`, `pl1_error_print`, etc.).
- **`runtime/pl1_pir_rt.c`** — Strict C99 PAL-backed runtime (`libpl1rt.a`, zero POSIX headers; built strictly on `runtime/pir_os.h` and `runtime/pir_rt_bufio.h`): bit/character string primitives, numeric conversions, math intrinsics, arena/area allocators, stream I/O, non-local goto unwinding, and host file/CLI shims.
- **`boot/`** — Lean C99 Stage-0 bootstrap (`pl1boot`: `pl1_lex.c`, `pl1_parse.c`, `pl1_sema.c`, `pl1_emit.c`, `pl1boot_main.c`) compiling the 123 PL/I units directly to verified PIR v1.0.0 HIR without any extra intermediate stage.

## Bootstrap & Fixpoint Verification

```sh
# From repository root:
make pl1-pir       # Stage 0 (pl1boot) -> Stage 1 -> Stage 2 (bin/pl1-pir)
make test-pl1      # Stage 3 0-byte fixpoint across all 123 units + end-to-end tests
```

Bootstrap stages:
1. **Stage 0 (`build/boot/pl1boot`)**: Strict C99 lean bootstrap compiler.
2. **Stage 1 (`build/stage1/pl1-pir`)**: `pl1boot` compiles all 123 PL/I units → `pirc --verify-hir` → `pirc -O2 -c` → linked with `libpl1rt.a`.
3. **Stage 2 (`bin/pl1-pir`)**: Stage 1 compiles all 123 PL/I units → `pirc --verify-hir` → `pirc -O2 -c` → shipped `bin/pl1-pir`.
4. **Stage 3 (`fixpoint`)**: `bin/pl1-pir` self-compiles all 123 PL/I units → `pirc --verify-hir` → asserts **0-byte `diff -ru`** against Stage 2 across every `.pir` file.

## Usage

```sh
# Compile a standalone PL/I program:
./frontends/pl1-pir/bin/pl1-pir \
  --target=aarch64-apple-darwin \
  -I frontends/pl1-pir/multics/include \
  -o hello.pir hello.pl1

./build/pirc --verify-hir hello.pir
./build/pirc -O2 -c hello.pir -o hello.o
cc hello.o frontends/pl1-pir/build/runtime/aarch64-apple-darwin/libpl1rt.a -lm -o hello
./hello
```

### CLI Flags
- `-o <file>` — Output `.pir` path (default: stdout)
- `--target=<triple>` — Emit `.target "<triple>"` and set target pointer width
- `-I <dir>` — Search directory for `%include` files (repeatable)
- `--define-globals` — Emit definitions (rather than `extern`) for `external static` declarations in this unit
- `--dump-tree` — Dump the Multics semantic tree as comments instead of PIR codegen

## License

- `boot/`, `runtime/pl1_pir_rt.c`, `src/`, `Makefile`, and `tests/pl1/`: Copyright (c) 2026 Ummon Karpe, MIT License (see `../../LICENSE`).
- Vendored Multics PL/I frontend (`multics/`): Multics License (Copyright 1972–1991 MIT, Honeywell Information Systems Inc., Honeywell Bull Inc., BULL HN Information Systems Inc.; see [`LICENSE.Multics`](./LICENSE.Multics)).
