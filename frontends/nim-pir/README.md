# nim-pir — Nim 2.2 → PIR v1.0.0 Frontend Bridge

`nim-pir` is a zero-upstream-edits compiler frontend that links directly against
the unmodified upstream Nim 2.2.14 compiler library (`compiler/`), runs Nim's
full parser, semantic analyzer, macro/template/generic expander, lambda lifter,
and inline-iterator transformer (`semPass` + `transf`), and emits verified
**PIR v1.0.0 HIR** lowered to native machine code by `pirc`.

## Architecture

- **Zero upstream edits:** `Makefile` downloads and builds unmodified Nim 2.2.14
  into the gitignored `build/upstream/nim/` directory.
- **Compiler pass integration (`src/nim_pir.nim`):** Registers `semPass` and a
  custom PIR code-generation pass (`makePirGenPass`) on Nim's `ModuleGraph`,
  then invokes `compileProject(graph)`.
- **Type & ABI layout (`src/pir_types.nim`):** Maps Nim `PType` values to PIR
  scalars, aggregates (objects with single inheritance and `m_type` RTTI headers,
  `case` object variants, tuples, fixed arrays with arbitrary ordinal lower
  bounds), 16-byte `NimStr`/`NimSeq`/`openArray`/closure fat structs, and
  small/large `set[T]` bitsets.
- **HIR codegen (`src/pir_codegen.nim`):** Lowers transformed `PNode` trees
  (including closures, dynamic `method` dispatchers, `of` runtime checks,
  `try`/`except`/`finally`/`raise`, generics, templates, inline & closure
  iterators, `std/` library modules, and `importc`/`exportc` C FFI) into clean
  PIR v1.0.0 text via `src/pir_writer.nim`.
- **Shared C99 runtime (`runtime/nim_pir_rt.c`):** Strict-C99 runtime providing
  strings, sequences, sets, RTTI subtype checks, `echo`, and `setjmp`/`longjmp`
  exceptions (using `pirc`'s `runtime/pir_rt.c`). Shared directly with the
  declarative `boot/nim.pbl` bootstrap specification.

## Building & Testing

```sh
make nim-pir      # fetches & builds upstream Nim 2.2.14 (once) and builds bin/nim-pir
make test-nim     # runs full differential test suite vs upstream nim c
```

## CLI Usage

```sh
./frontends/nim-pir/bin/nim-pir [options] <source.nim>
  --emit-pir            Emit PIR v1.0.0 HIR text
  --dump-ast            Dump transformed Nim AST to stderr
  --verify-hir          Run pirc --verify-hir on emitted PIR
  --interp              Run emitted PIR via pirc --interp
  -S, --emit-asm        Emit target assembly via pirc -S
  -c                    Compile to object file via pirc -c
  -O0 | -O1 | -O2       Optimization level (default -O2)
  --target=<triple>     Target triple (default: host)
  -p:<dir>, --path:<d>  Add Nim module search path
  -d:<sym>[=<val>]      Define conditional compilation symbol
  --pirc=<path>         Path to pirc binary
  -g, --debug           Emit PIR debug loc directives
  -o <file>             Output file path
  -l<lib>               Extra linker library
```
