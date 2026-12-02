# `ada95-pir` — Ada 95 (ISO/IEC 8652:1995) → ASIS 2.0 (ISO/IEC 15291:1999) → PIR Frontend

Clean-room, modular Ada 95 compiler frontend targeting `pirc` (PIR v1.0.0 HIR), built around a spec-conformant ISO/IEC 15291:1999 ASIS 2.0 intermediate representation and a pure-Ada 95 + PIR PAL runtime.

## Architecture

```
Ada 95 Source (.ads / .adb / .ada)
   │
   ▼  src/frontend/   (a95_lexer, a95_parser{,-decls,-exprs,-stmts}, a95_univ, a95_diag)
ISO/IEC 15291:1999 ASIS 2.0 Trees
   │  src/asis/       (19 standard Asis.* specs + unified arena Asis.Store + 17 bodies)
   ▼  src/sem/        (a95_sem{,-scopes,-types,-exprs,-decls,-stmts,-generics})
Semantically Analyzed & Instantiated ASIS 2.0
   │  • Full Ada 95 visibility (child units, private children, use type, subunits)
   │  • Exact arbitrary-precision universal integer/real static evaluation (RM 4.9)
   │  • Tagged types, abstract types, dispatching, accessibility levels (RM 3.9, 3.10.2)
   │  • Protected types/objects, entries, requeue, tasks & select statements (Ch. 9)
   │  • Clean ASIS subtree cloning for generic instantiations (Is_Part_Of_Instance)
   ▼  src/codegen/    (pir_emit, a95_cg_state, a95_cg_expr*, a95_cg_stmt*, a95_lib)
PIR v1.0.0 HIR  ──▶  pirc (-O0/-O1/-O2, arm64 / x86_64)  ──▶  Native Object / Executable
   ▲
   │  src/tools/ada95_bind.adb (Ch. 10 elaboration-order binder & main entry)
   │  rtl/                     (ISO/IEC 8652:1995 predefined library specs + RM J.1 renamings)
   │  runtime/                 (Pure-Ada 95 runtime + PIR primitives over PIR PAL)
```

## Quick Start

```sh
# From repository root:
make ada95-pir
make test-ada95

# Compile and run an Ada 95 program:
frontends/ada95-pir/ada95-pir hello.ada -o hello && ./hello

# Emit verified PIR HIR only:
frontends/ada95-pir/ada95-pir --emit-pir --target=aarch64-apple-darwin -o hello.pir hello.ada

# Semantic legality check only:
frontends/ada95-pir/ada95-pir --check-only program.ada

# Cross-target compilation (e.g. x86_64 macOS):
frontends/ada95-pir/ada95-pir --target=x86_64-apple-darwin -O2 unit1.ads unit1.adb main.adb -o app
```

## Directory Layout

- `src/asis/` — ISO/IEC 15291:1999 ASIS 2.0 package specs & bodies + `A95_Ids` & `Asis.Store` arena
- `src/frontend/` — Diagnostics, exact universal arithmetic (`A95_Univ`), lexer, and Ada 95 Annex P parser
- `src/sem/` — Ada 95 name/overload resolution, type system, legality checker, and generic instantiation cloner
- `src/codegen/` — ASIS → PIR v1.0.0 HIR generator, library unit loader, and static-link capture frames
- `src/tools/` — `ada95c` compiler executable and `ada95_bind` Chapter 10 elaboration binder
- `rtl/` — Standard Ada 95 library `.ads` specifications (`Ada.*`, `System.*`, `Interfaces.*`, RM J.1 renamings)
- `runtime/` — Pure-Ada 95 runtime (`ada95_rt_core`, `ada95_rt_io`, `ada95_rt_conc`) + `ada95_rt_pir.pir`
- `ada95-pir` — Unified compiler driver orchestrating `ada95c`, `ada95_bind`, `pirc`, and linking
