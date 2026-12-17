# a68-pir — 100% Self-Hosted Algol 68RS Frontend for PIR v1.0.0

`a68-pir` is a **100% self-hosted Algol 68RS compiler** targeting [PIR v1.0.0](../../docs/PIR.md), built directly on the vendored DRA/RSRE Algol 68RS `ctrans` frontend (`rscompiler.a68`) with a pure-Algol-68RS PIR HIR backend (`a68_pir.a68`) and a zero-binary pure declarative PML bootstrap (`boot/algol68.pml` via `pirboot`).

## Architecture

- **`src/rscompiler.a68`** — Vendored DRA/RSRE Algol 68RS frontend (`DECS rscompiler`, 9,210 lines), amended per DRA clause (b) for standalone compilation (staredit `*4` resolved, `configinfo` stubbed).
- **`src/a68_pir.a68`** — Pure Algol 68RS PIR v1.0.0 backend & CLI driver (`PROGRAM a68_pir CONTEXT VOID USE rscompiler`, ~5,570 lines): invokes `compile(...)` in-process, reassembles the multi-level `XEDIT` imperative stream, resolves the RS mode table, lowers all Algol 68RS constructs (modes, structs, istructs, vectors, multi-dimensional rows, `FLEX`, slicing/trimming, `UNION`/`CASEU`/`BIOP 99`, `PROC` closures with static links, user-defined `OP`/`PRIO`, `COMPL`, `DECS`/`KEEP`/`USE` separate compilation, and local/non-local `GOTO` via PIR `invoke`/`resume`), and emits verified PIR v1.0.0 HIR directly.
- **`runtime/a68_pir_rt.c`** — Strict C99 runtime & thin host I/O library (`liba68rt.a`): memory allocation, string ops, formatting (`whole`/`fixed`/`float`), transput, math, bounds/div0 traps, and output buffers. Zero C compiler logic.
- **`stdlib/standard.a68`** — Algol 68RS standard prelude (`DECS standard CONTEXT VOID`) providing transput, formatting, math intrinsics, and constants (`pi`, `max_int`, `max_real`).
- **`../../boot/algol68.pml`** — Pure declarative PML specification for `pirboot` that bootstraps Stage 1 directly from `rscompiler.a68` + `a68_pir.a68` with zero prebuilt Algol 68 binaries.

## Bootstrap & Fixpoint Verification

```sh
# From repository root:
make a68-pir       # Stage 1 (pirboot) -> Stage 2 -> Stage 3 bin/a68-pir + stdlib
make test-a68      # Stage 4 0-byte fixpoint + 17 end-to-end/trap/cross-target tests
```

The build performs a full self-hosting bootstrap:
1. **Stage 1 (`build/boot/a68_pir_s1`)**: `pirboot boot/algol68.pml src/rscompiler.a68 src/a68_pir.a68` → verified PIR → native binary.
2. **Stage 2 (`build/stage2/a68-pir`)**: Stage 1 compiles `rscompiler.a68` (`DECS` → `.a68m` + `.pir`) and `a68_pir.a68` (`PROGRAM` → `.pir`) → verified PIR → native binary.
3. **Stage 3 (`bin/a68-pir`)**: Stage 2 self-compiles `rscompiler.a68` and `a68_pir.a68` → verified PIR → shipped `bin/a68-pir`.
4. **Stage 4 (`fixpoint`)**: `bin/a68-pir` recompiles `rscompiler.a68` and `a68_pir.a68` and asserts **0-byte `diff -u`** against Stage 3 on `rscompiler.a68m`, `rscompiler.pir`, and `a68_pir.pir`.

## Usage

```sh
# Compile a standalone Algol 68RS program using stdlib:
./frontends/a68-pir/bin/a68-pir \
  --target=aarch64-apple-darwin \
  -I frontends/a68-pir/build/stdlib/aarch64-apple-darwin \
  -o hello.pir hello.a68

./build/pirc --verify-hir hello.pir
./build/pirc -O2 -c hello.pir -o hello.o
cc hello.o \
  frontends/a68-pir/build/stdlib/aarch64-apple-darwin/liba68stdlib.a \
  frontends/a68-pir/build/runtime/aarch64-apple-darwin/liba68rt.a \
  -lm -o hello
./hello
```

### CLI Flags
- `-o <file>` — Output `.pir` path
- `--target=<triple>` — Emit `.target "<triple>"` and set target pointer size
- `-I <dir>` — Search directory for imported `.a68m` module specs (repeatable)
- `--out-dir <dir>` — Output directory for emitted `.a68m` specs (when compiling `DECS` modules)
- `--no-checks` — Disable runtime array bounds and division-by-zero checks
- `--staredit <chars>` — Enable Algol 68RS staredit tags
- `--long-long` / `--optbool` — RS compiler mode flags

## License

- `a68_pir.a68`, `runtime/a68_pir_rt.c`, `stdlib/standard.a68`, `Makefile`, `boot/algol68.pml`, and `tests/a68/`: Copyright (c) 2026 Ummon Karpe, MIT License (see `../../LICENSE`).
- Vendored DRA/RSRE Algol 68RS `ctrans` files (`src/rscompiler.a68`, `src/inc*.a68`, `src/lookup.a68`, `src/message.a68`): Crown Copyright 1993, Defence Research Agency (see [`LICENSE.DRA`](./LICENSE.DRA)).
