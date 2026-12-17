# `p5-pir` — Pascal-P5 (ISO/IEC 7185 Standard Pascal) → PIR v1.0.0 Compiler

`p5-pir` adapts Scott A. Franco's [**Pascal-P5**](https://github.com/samiam95124/Pascal-P5) (ETH Zurich Pascal-P4 extended to full ISO/IEC 7185 Level 0 Standard Pascal) into an integrated **PIR v1.0.0 HIR** frontend, bootstrapped from zero prebuilt Pascal binaries via pure declarative PML (`pirboot`).

## Pure-PML Zero-Binary Bootstrap Pipeline

Like `m2-pir` and `oberon-pir`, `p5-pir` bootstraps **directly** from its Pascal compiler sources (`src/pcom.pas` and `src/p5_to_pir.pas`) using pure declarative PML ([`boot/pascal.pml`](../../boot/pascal.pml)):

1. **Stage 1 (`build/boot/pcom_s1` + `build/boot/p5_to_pir_s1`):** `build/pirboot` compiles both `src/pcom.pas` (`-DWRDSIZ64`) and `src/p5_to_pir.pas` directly via `boot/pascal.pml` into verified PIR, which `pirc -O2 -c` compiles and links with `libp5rt.a` (zero Stage-0 compiler code, zero prebuilt Pascal binaries).
2. **Stage 2 (`bin/pcom` + `bin/p5_to_pir` + `bin/p5-pir`):** Stage 1 (`pcom_s1` + `p5_to_pir_s1`) compiles both `src/pcom.pas` and `src/p5_to_pir.pas` (preprocessed with `WRDSIZ64` + `SELF_COMPILE`) into P5 intermediate code and verified PIR v1.0.0 HIR, compiled by `pirc -O2 -c` and linked as the self-hosted `bin/pcom` and `bin/p5_to_pir`.
3. **Fixpoint (`make fixpoint`):** Stage 2 (`bin/p5-pir` + `bin/pcom` + `bin/p5_to_pir`) recompiles both `src/pcom.pas` and `src/p5_to_pir.pas` and confirms a **0-byte diff** against Stage 2 across both intermediate P5-IR (`.p5`) and PIR v1.0.0 HIR (`.pir`) for both passes.

## Quick Start

```sh
# From repository root:
make p5-pir
make test-p5

# Compile an ISO 7185 Standard Pascal program to PIR v1.0.0 HIR:
./frontends/p5-pir/bin/p5-pir \
  --target=aarch64-apple-darwin \
  -o /tmp/hello.pir hello.pas

# Verify, compile to native object, and link with the ISO 7185 C99 runtime:
./build/pirc --verify-hir /tmp/hello.pir
./build/pirc -O2 -c /tmp/hello.pir -o /tmp/hello.o
cc /tmp/hello.o frontends/p5-pir/build/runtime/aarch64-apple-darwin/libp5rt.a -o /tmp/hello -lm
/tmp/hello
```

### CLI Options

- `-o <file>` — Write PIR v1.0.0 HIR output to `<file>` (default: stdout)
- `--target=<triple>` — Emit `.target "<triple>"` in PIR output
- `--no-checks` — Omit ISO 7185 runtime range/nil/variant/div-zero checks
- `--emit-pcode <file>` — Also save intermediate P5 P-code to `<file>`
- `--pcode-only` — Stop after `pcom` and write P5 P-code to `-o`
- `--pcom=<path>` — Override path to `pcom` frontend binary (also `P5_PCOM`)
- `--p5-to-pir=<path>` — Override path to `p5_to_pir` lowerer binary (also `P5_TO_PIR`)
- `--list` — Print Pascal-P5 compiler listing to stderr

## Language Coverage

`p5-pir` supports full ISO/IEC 7185 Level 0 Standard Pascal, verified against the 3,725-line upstream ISO 7185 Pascal Acceptance Test (`iso7185pat.pas`):

- 64-bit `integer` (with ISO 7185 floored `mod` and truncating `div`), IEEE 754 `real` (`sin`, `cos`, `exp`, `ln`, `sqrt`, `arctan`, `trunc`, `round`), `boolean`, `char`, enumerations, subranges
- Multi-dimensional and explicit-bound arrays, `packed` arrays/strings, `pack`/`unpack`, lexicographical string comparisons
- Records, nested variant records, `with`, heap `new`/`dispose` (including variant-tag `new(p, t1, ...)` and `dispose(p, t1, ...)`)
- Full 256-bit sets (`set of 0..255`, `set of char`, `+`, `-`, `*`, `in`, `=`, `<>`, `<=`, `>=`, ranges)
- Nested procedures & functions with static links, recursion, `var` parameters, and procedural/functional parameters (`call_indirect`)
- Structured control flow (`if`, `while`, `repeat`, `for to/downto`, `case` → native PIR `switch.i64`), local `goto`, and interprocedural `goto` (lowered via PIR `invoke`/`resume` structured exceptions)
- ISO 7185 `text` files (`input`, `output`, `prd`, `prr`, local `text` files with lookahead `f^`, `eof`, `eoln`, `get`, `put`, `read`/`readln`, `write`/`writeln`, `page`) and typed binary files (`file of T`)

## Layout

- `src/pcom.pas` — Pascal-P5 ISO/IEC 7185 frontend (with minimal `__PIRBOOT__` forward-body guards and inactive-variant `getbounds` fix)
- `src/mpb64.inc` — 64-bit Machine Parameter Block
- `src/p5_to_pir.pas` — Self-hosted ISO/IEC 7185 Standard Pascal P5-IR → PIR v1.0.0 HIR lowerer (`bin/p5_to_pir`)
- `src/p5_driver.c` — Thin C99 relocatable CLI driver (`bin/p5-pir`)
- `runtime/p5_pir_rt.c` — Strict C99 ISO 7185 runtime library (`libp5rt.a` = `p5_pir_rt.o` + `runtime/pir_rt.o`)
- `LICENSE.Pascal-P5` — Upstream ETH Zurich public domain + Scott A. Franco BSD 2-clause license notice
