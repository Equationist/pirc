# Portable Intermediate Representation (PIR) — Master Specification

**Version:** 1.0.0  
**Companion Specifications:** [`docs/PAL.md`](./PAL.md) (Optional Platform Abstraction Layer `__pir_os_*`), [`docs/PML.md`](./PML.md) (Declarative PML Specification), [`docs/PML_TUTORIAL.md`](./PML_TUTORIAL.md) (Pascal-S Tutorial)

---

## 1. Architectural Philosophy & Machine Model

PIR is an opinionated, two-tiered Intermediate Representation stored in a single human-readable, assembly-styled text format. It sits in the pragmatic middle ground between raw CPU assembly and monolithic compiler frameworks like LLVM:

* **Frontend-friendly:** Frontends emit portable **High-Level IR (HIR)** with auto-laid-out or explicit-offset structural layouts, symmetric platform C ABI support, varargs, `iptr`, `i128`, `f16`, fixed-width SIMD, multi-value `cc "internal"` returns, and structured unwinding—without encoding target-specific calling conventions or register allocation.
* **Backend-friendly:** Backends consume strictly lowered **Low-Level IR (LIR)** consisting only of flat memory offsets, scalar/vector machine registers, simple control flow, and explicit capability-checked primitives.
* **Middle-end optimizable:** A small, clean middle-end reaches high performance using standard SSA passes (`mem2reg`, GVN, LICM, DSE, DCE, inlining, loop rotation/unrolling, SLP and loop auto-vectorization, linear-scan register allocation) enabled by explicit overflow semantics, `inbounds` pointers, `noalias`, `readonly`, `nounwind`, and `undef`.

### 1.1. Target Machine Assumptions

PIR targets architectures satisfying:

1. **8-bit bytes** (`1 byte = 8 bits`) and byte-addressed memory (with optional numbered address spaces `addrspace N` / `ptr(N)` for Harvard/segmented memory such as AVR Flash or `%fs`/`%gs`; default address space `0` is flat RAM).
2. **Power-of-two pointer widths:** `16`-bit (e.g., AVR, MSP430, PIC18, PIC16, 8051), `32`-bit, or `64`-bit pointers (declared by the target triple).
3. **Two's-complement signed integers** in power-of-two widths (`i8`, `i16`, `i32`, `i64`, plus `iptr` and `i128` in HIR).
4. **IEEE 754 binary floating-point** (`f16` binary16, `f32` binary32, `f64` binary64). 80-bit x87 `long double` is intentionally omitted.
5. **Uniform byte order:** strictly little-endian or big-endian per target triple (no mixed-endian).

### 1.2. Two-Tier Progressive Pipeline

Both HIR and LIR share one parser and AST, separated by strict verification gates:

1. **Frontend** emits HIR text (single-pass friendly; declarations may appear in any order, and mutable locals can be emitted as entry-block `alloca` + `load`/`store` without frontend SSA construction — see §5.9.1).
2. **HIR Verifier** validates syntax, types, dominance, and ABI invariants.
3. **Middle-End** resolves `iptr`/`icvt_*`, runs target-specific HIR→LIR lowering and legalization passes, and runs target-independent LIR SSA optimizations (`-O1`–`-O3`).
4. **LIR Verifier** rejects any remaining HIR-only types, attributes, or instructions and enforces the target's `PirBackendCaps`.
5. **Backend** emits target assembly (`.s`) or native object/Wasm files (`.o`/`.wasm`).

### 1.3. Explicit Non-Goals (Core v1.0)

The following remain intentionally excluded from core PIR v1.0:

* Garbage collection safepoints, statepoints, or managed object models.
* GCC-style constraint-string inline assembly inside SSA blocks (PIR provides optimizer-safe module-level `.asm` and `naked` procedures instead; see §4.4).
* Arbitrary non-power-of-two SSA integer widths (`i1`, `i7`, `i24`, `i37`) and language bitfields (frontends normalize with shifts/masks; source-level bitfield debug layouts are supported in §5.12).
* Variable-length/scalable or predicated vector types (e.g., ARM SVE / RISC-V RVV `vscale` vectors; fixed-width 128/256/512-bit PIR vectors may still lower to fixed-VLEN RVV hardware) and GPU-specific execution models.

---

## 2. Lexical Structure & Formatting

### 2.1. Module Header & Portability

A `.pir` file may begin with an optional leading `.target "<triple>"` directive. When omitted or set to `"generic"`, the module is target-portable for HIR verification (`--verify-hir`); target-dependent stages (`--verify-lir`, `--emit-lir`, `--dump-layout`, `--interp`, `-S`, `-c`) use `--target=<triple>` if supplied, or default to the host target triple. Optional `.file` directives register source paths for debug line tables:

```asm
.target "x86_64-unknown-linux-gnu"
.file 0, "src/main.c"
.file 1, "src/math.c"
```

Top-level directives (`.type`, `.sig`, `.rodata`, `.data`, `.tls`, `.alias`, `.proc`, `.asm`, `.dbg_*`) may appear in **any order**; forward references are resolved across the module. A matching `extern` declaration and definition of the same `@sym` may coexist in the same module (the definition wins if signatures/types and linkage are compatible).

### 2.2. Sigils, Directives & Identifiers

Namespaces are lexically distinct to keep lexing and parsing simple and lookahead-minimal:

* `.` — Assembler and structural directives (`.target`, `.file`, `.type`, `.field`, `.at`, `.endtype`, `.sig`, `.rodata`, `.data`, `.tls`, `.bytes`, `.ascii`, `.i8`, `.i16`, `.i32`, `.i64`, `.i128`, `.iptr`, `.f16`, `.f32`, `.f64`, `.ptr`, `.rel32`, `.zero`, `.enddata`, `.alias`, `.proc`, `.endproc`, `.asm`, `.loc`, `.case`, `.range_s`, `.range_u`, `.endswitch`, `.dbg_*`, `.enddbg`). Also used in attached opcode type/sub-op suffixes (`add.i32`, `atomic_rmw.add.i32`) and `invoke` multi-return selectors (`ret.0`).
* `%` — Local SSA values / virtual registers (`%tmp`, `%x_1`, `%0`).
* `@` — Module-level symbols: procedures, globals, aliases, structural types, and signatures (`@main`, `@Point`).
* `!` — Debug and tooling metadata handles (`!cu0`, `!t_i32`, `!v_x`, `!dbg`).
* **Labels (Bare Identifiers):** Basic block labels (`entry`, `loop_body`, `L0`, `done`). Defined on their own line with a trailing `:` (optionally preceded by block parameters `loop (%i: i32):`). Because no instruction starts with `IDENT ":"` or `IDENT "("`, bare labels require only 1 token of lookahead and never collide with opcodes or directives.
* **Barewords** — Opcodes, built-in types, linkage/parameter/procedure attributes, and instruction flags (`add`, `i32`, `export`, `nounwind`, `trap_s`).

**Identifier Grammar:**

* Standard identifiers (barewords and block labels) match `[A-Za-z_][A-Za-z0-9_]*`.
* Locals (`%`) match `[A-Za-z_][A-Za-z0-9_]*` or pure non-negative integers `[0-9]+` (`%0`, `%1`, `%42`).
* Metadata handles (`!`) match `[A-Za-z0-9_]+` (`!cu0`, `!0`, `!t_i32`).
* Global symbols (`@`) match `[A-Za-z_][A-Za-z0-9_]*` or may be double-quoted for mangled or non-ASCII names (e.g., `@"_ZN4core3ops3Add3addE"`). Quoted and raw symbol names must be non-empty and must not contain embedded NUL (`\0`), newline (`\n`/`\r`), or a leading `0x01` byte.
* **Verbatim / Raw Linker Symbols:** `@raw"..."` emits the exact linker symbol verbatim without target symbol prefixing (e.g., bypasses Mach-O's automatic leading `_`).

### 2.3. Delimiters & Comments

* **Comments:** `;` starts a line comment extending to the newline.
* **Statement Termination:** Every directive and instruction terminates at a **newline** (or end-of-file for the final line); blank and comment-only lines are permitted anywhere. Carriage returns (`\r`) are treated as horizontal whitespace. Semicolons are strictly comments and never terminate statements.
* **Operands & Clauses:** Separated by commas (`,`).
* **Grouping:** Parentheses `(...)` group parameter lists, multi-value return tuples, call/branch argument lists, and parameterized type modifiers (`ptr(N)`, `array(N, T)`, `byval(@T)`, `retbuf(@T)`). Brackets `[...]` are reserved exclusively for instruction semantic flags (`[trap_s]`, `[volatile]`, `[seq_cst]`) and `shuffle` masks (`[0, 4, 1, 5]`).
* **No Braces:** Curly braces (`{`, `}`) and angle brackets (`<`, `>`) do not exist in the grammar. Block-structured declarations are delimited by matched `.directive` / `.end...` pairs.

### 2.4. Literals, Symbols & Inline Immediates

Inline literals, symbols (`@sym`, `@sym + off`, `@sym - off` in `ptr` positions), and `undef` may appear **uniformly in any scalar operand position** (LHS or RHS of arithmetic/bitwise/shift/comparison ops, `copy`, `select`, `store`, `atomic_store`, `atomic_rmw`, `ret`, branch arguments) whenever the opcode or signature determines the type.

* **Typed Immediates & Variadic Operands:** In variadic call positions after `...`, literals and `byval` aggregates carry explicit annotations (`42: i32`, `null: ptr`, `%pt: byval(@Point)`), and variadic `i8`/`i16` operands may carry `signext` or `zeroext` (`%c: i8 signext`, `42: i8 zeroext`) so `lower/cabi` applies C default integer promotion accurately. Bare `null` in a variadic position defaults to `ptr(0)`. All cast instructions (`sext`, `zext`, `trunc`, `icvt_s`, `icvt_u`, `sitofp`, `uitofp`, `fptosi`, `fptoui`, `fpext`, `fptrunc`, `ptrtoint`, `inttoptr`, `addrspacecast`, `bitcast`) and `.dbg_value` also accept typed immediate operands (`sext.i64 42: i32`, `sitofp.f64 -5: i32`, `ptrtoint.i64 null: ptr`). Duplicate explicit type annotations on an operand are invalid.
* **Integers:** Decimal (`42`, `-1`), hexadecimal (`0x2A`, `-0x10`, `0X2A`), binary (`0b1010`, `0B1010`), up to 128 bits. In an integer operand of width $N$, the literal value must fit within $[-2^{N-1}, 2^N - 1]$.
* **Floats:**
  * Decimal with fractional or exponent part (`3.14`, `1.0`, `1e-5`), hexadecimal floats (`0x1.8p+1`, `0x1p+1`), and special values (`nan`, `-nan`, `inf`, `-inf`). Finite literals overflowing the target float format (`f64` at lex time, `f32` at verification time) are rejected. `f16` literals convert directly from IEEE 754 `f64` bit patterns to avoid double-rounding through `f32`.
  * **Lossless Bit-Pattern Literals:** `f16:0xHHHH`, `f32:0xHHHHHHHH`, `f64:0xHHHHHHHHHHHHHHHH` (any unsigned integer literal fitting in 16/32/64 bits after `f16:`/`f32:`/`f64:`) encode exact IEEE 754 bit patterns (preserving NaN payloads, negative zero, and subnormals without rounding).
* **Null Pointer:** `null` or `0` in any `ptr` / `ptr(N)` operand position (in variadic/cast positions, `null: ptr(N)` selects address space `N`).
* **Undefined Value (`undef`):** `undef` (or explicitly typed `undef.<T>`, e.g., `undef.i32` in variadic/cast positions) represents an arbitrary bit pattern of the expected scalar/vector type; `undef` may never have `void` or invalid vector type. Each evaluation of an `undef` operand may independently yield any bit pattern of `<T>` (so optimizers may fold `undef` to any convenient constant of `<T>`, while the reference interpreter deterministically materializes zero bits). Passing `undef` where specific bit patterns trigger a trap or UB (e.g., `div_s` divisor `0`, `br`/`select`/`trap_if` non-boolean `i8`) has undefined behavior.
* **Strings:** Double-quoted UTF-8 byte sequences supporting escapes `\n`, `\r`, `\t`, `\\`, `\"`, `\0`, `\xNN` (used across `.target`, `.file`, `.rodata`/`.data`/`.tls`, `.asm`, `section`, `cc`, `@"..."`/`@raw"..."`, and `.dbg_*`; `.target`, `.file`, and `section` strings disallow embedded NUL and newline bytes).

---

## 3. Type System

**Strictly Scalar/Vector SSA Rule:** SSA values (`%reg`) may only hold **Core Machine Types**, **Extended Scalar Types (`iptr`, `i128`, `f16`, HIR only)**, or **Fixed-Width Vector Types**. Aggregate types (structs, layouts, unions, arrays, `va_list`) live in memory and cross C ABI boundaries via `byval` and `retbuf`.

### 3.1. Core Machine Types (HIR & LIR)

| Type | Description |
| :--- | :--- |
| `i8`, `i16`, `i32`, `i64` | Two's-complement integers (8, 16, 32, 64 bits; widths $> \text{max\_int\_bits}$ legalized in LIR). |
| `f32`, `f64` | IEEE 754 binary32 and binary64 floats (legalized via soft-float helpers when `has_hw_fp = false`). |
| `ptr` / `ptr(N)` | Opaque untyped memory address (`16`, `32`, or `64` bits per `.target`). `ptr` is shorthand for `ptr(0)` (default flat RAM); `ptr(N)` (no whitespace before `(`, $0 \le N \le 65535$) denotes target address space `N` (e.g., `ptr(1)` for AVR Flash / PROGMEM). |
| `void` | Absence of value (valid **only** as a procedure/signature return type). |

### 3.2. Extended Scalar Types (HIR Only)

* `iptr` — Target pointer-width integer (`i16` on 16-bit targets, `i32` on 32-bit targets, `i64` on 64-bit targets). Preserved in HIR for portable round-tripping and resolved at pass 0 of lowering.
* `i128` — 128-bit integer. Legalized by the middle-end into `i64` pairs (and narrower words on 32/16-bit targets) while preserving target C ABI alignment and register pairing rules.
* `f16` — IEEE 754 binary16 float. Always legalized before LIR into `i16` storage with arithmetic performed in `f32` via internal conversion helpers (`@__pir_f16_to_f32`, `@__pir_f32_to_f16`, `@__pir_f64_to_f16`).

### 3.3. Fixed-Width Vector Types (HIR; Capability-Gated in LIR)

Power-of-two lane counts totaling 64, 128, 256, or 512 bits for integer and `f32`/`f64` lanes:

| Total Width | Legal Vector Types | Typical Hardware Baseline |
| :--- | :--- | :--- |
| **64-bit** | `v8i8`, `v4i16`, `v2i32`, `v2f32` | Sub-register / NEON 64-bit |
| **128-bit** | `v16i8`, `v8i16`, `v4i32`, `v2i64`, `v4f32`, `v2f64` | x86-64 SSE2, ARM64 NEON, RV64 RVV, PPC64 VSX, LoongArch64 LSX, MIPS64 MSA, s390x VX |
| **256-bit** | `v32i8`, `v16i16`, `v8i32`, `v4i64`, `v8f32`, `v4f64` | x86-64 AVX2, RV64 RVV `Zvl256b` |
| **512-bit** | `v64i8`, `v32i16`, `v16i32`, `v8i64`, `v16f32`, `v8f64` | x86-64 AVX-512, RV64 RVV `Zvl512b` |

*(Targets with `max_simd_bits = 0`, including `wasm32` and scalar/MCU targets, scalarize all vectors before LIR.)*

### 3.4. Structural, Signature, ABI & Zero-Sized Types (HIR Only)

Defined at module scope via canonical `.type` ... `.endtype` directive blocks (and single-line `.type @Name, array, N, T`). Inline anonymous arrays use `array(N, T)`.

```asm
; Auto-laid-out C-ABI struct (optional align <n>, memory)
.type @Point, struct
    .field i32
    .field i32
    .field f64
.endtype

.type @AlignedRec, struct, align 16, memory
    .field i64
    .field array(16, i8)
.endtype

; Packed struct (zero padding, default align 1)
.type @NetHdr, packed
    .field i8
    .field i32
    .field i16
.endtype

; Union (all fields at offset 0)
.type @Value, union
    .field i64
    .field f64
    .field @Point
.endtype

; Explicit-offset layout (exact size, align, and per-field byte offsets)
.type @Custom, layout, size 16, align 8
    .at 0, i32
    .at 8, i64
.endtype

; Zero-sized types (ZSTs)
.type @Empty, struct
.endtype

.type @Opaque4, layout, size 4, align 4
.endtype

; Named array type (single-line)
.type @Buffer, array, 256, i8
```

* **Auto-Laid-Out Struct:** Sequential fields laid out using the target's C alignment and padding rules.
* **Packed Struct:** Zero padding between fields; default alignment is `1`.
* **Union:** All fields start at offset `0`; alignment is $\max(\text{field alignments}, \text{min\_align})$; size is $\max(\text{field sizes})$ rounded up to alignment.
* **Named & Anonymous Arrays:** `.type @Name, array, N, T` (or inline `array(N, T)`).
* **Type Options (`, align <n>`, `, memory`):** Supported in either order on `struct`, `packed`, `union`, and named `array` (and `, memory` on `layout`). `, align <n>` enforces a minimum alignment override (non-zero power of two $\le 4096$); `, memory` forces memory-class passing in C ABI (e.g., C `_Atomic`/FAM or C++ non-trivially-copyable types).
* **Explicit-Offset Layout:** Declares exact total byte size `<S>`, alignment `<A>` (non-zero power of two $\le 4096$), and explicit byte offsets via `.at <off>, <T>`. Unreferenced bytes act as padding. Field offsets may overlap (unions) or leave arbitrary gaps; every field `[off, off + sizeof(T))` must lie within `[0, S)`.
* **Structural Well-Formedness:** Structural types must be **acyclic** (no direct or indirect self-containment), nesting depth is capped at `256`, and fields/array elements may never be `void`. Aggregates transitively containing `va_list` may not be used as global variable types.
* **Zero-Sized Types (ZSTs):** Empty `.type @Empty, struct` / `layout, size 0, align 1` and `array(0, T)` have byte size `0`. `alloca @Empty` / `alloca.ptr 0, align <n>` returns a valid non-null aligned address; 0-byte `memcpy`/`memmove`/`memset` are no-ops; 0-byte `byval(@Empty)` and `retbuf(@Empty)` pass/return zero ABI arguments.
* **Procedure Signature (`.sig`, retained in flattened machine-type form in LIR):**
  ```asm
  .sig @Callback  (ptr, i32) : void, cc "c"
  .sig @DivModSig (i64, i64) : (i64, i64)
  .sig @PrintfSig (ptr, ...) : i32, cc "c"
  ```
  *(Parameter `%name:` labels are optional on `.sig` and `.proc extern`, and required on defined `.proc`.)*
* **Varargs State:** `va_list` — Opaque built-in aggregate representing the target platform's C `va_list`.

---

## 4. Module Declarations, Linkage, ABI & Assembly

Every top-level module declaration starts with a `.` directive (conventionally at column 0).

### 4.1. Linkage, Visibility & Section Modifiers

Symbols (globals, aliases, and procedures) default to **module-private** linkage unless followed by:

* `export` — Public external linkage; visible to the linker and preserved by DCE.
* `hidden` — Exported across translation units within a DSO/binary, with hidden ELF/Mach-O/COFF dynamic visibility.
* `weak` — Weak/linkonce linkage; the linker deduplicates identical definitions across translation units.
* `extern` — Forward declaration of an external symbol (single-line; no body or `.enddata`/`.endproc`; invalid on `.alias`).
* `weak extern` — Weak external reference; resolves to `null` if undefined at link time (invalid on `.alias`).

Any global or procedure definition may specify a custom linker section via `, section "<name>"` (disallowed on `.sig`), and globals may specify `, addrspace <N>` ($0 \le N \le 65535$). Target object-format rules apply:

* **Nobits / Zerofill Sections:** Procedures may not be placed in `.bss`/`.tbss`/Mach-O `zerofill` sections; globals in such sections must be all-zero (including rejecting `-0.0`).
* **ELF / Mach-O Naming:** ELF forbids symbols named `"."`, `".L__pir_*"`, non-internal `".L*"`, or colliding with builtin/custom section names, and forbids builtin section names as custom `section` strings. Mach-O `section` names must follow `SEGMENT,section[,type[,attr+...]]` rules (16-byte segment/section limits).

### 4.2. Global Data (`.rodata`, `.data`, `.tls`) & Aliases (`.alias`)

Data definitions emit flat assembler items (`.bytes`, `.ascii`, `.i8`, `.i16`, `.i32`, `.i64`, `.i128`, `.iptr`, `.f16`, `.f32`, `.f64`, `.ptr`, `.rel32`, `.zero`) terminated by `.enddata`. Except for `.zero` (which takes an optional single positive 64-bit byte count), any item directive may take one or more comma-separated values of that kind:

* `.bytes` accepts string literals and byte integers in `[-128, 255]`; `.ascii` accepts string literals only.
* `.i8`..`.i128`, `.iptr` accept integer literals; `.f16`/`.f32`/`.f64` accept float or integer literals.
* `.ptr` accepts `null`, integer addresses, or `@sym [+ off]` / `@sym - off` (targets with `forbids_func_reloc_offset`, such as AVR, reject non-zero offsets on `.proc` symbols).
* `.rel32` accepts `@target [+ off | - off] - @base` (valid in untyped data blocks only).
* `.zero` with no count is valid on typed globals (zero-initializing the full type size); `.zero <N>` requires $N > 0$ (and must match the type size when given on a typed global).
* **Typed Global Initializers:** Typed globals cannot have type `void`, `va_list`, or an aggregate containing `va_list`. Aggregate initializers walk fields/elements in declaration order (trailing omitted fields/elements are zero-filled; unions initialize field 0 or any pointer field via `.ptr`; `array(N, i8)` accepts `.bytes`/`.ascii` of length $\le N$; ZST/pad-only aggregates may have an empty body). Vector typed globals may not mix `.zero` with lane items.
* **`.tls` & `.alias` Rules:** `.tls` globals (and aliases to `.tls` globals) may not appear in static `.ptr` or `.rel32` initializers. `.alias` targets must be a defined global or defined procedure in the same module (aliasing `extern` symbols and alias-to-alias chains are invalid).

```asm
; Read-only data (.rodata)
.rodata @msg, align 1
    .bytes "Hello\n", 0
.enddata

.rodata @vtable, align 8
    .ptr   @draw_fn
    .ptr   @base_table + 16
    .i32   42
    .zero  4
.enddata

.rodata @rel_tab, align 4
    .rel32 @handler_a - @rel_tab
    .rel32 @handler_b - @rel_tab
.enddata

.rodata @flash_k, addrspace 1, align 2
    .i16   0x1234, 0x5678
.enddata

.rodata export @init_fn, section ".init_array", align 8
    .ptr   @module_init
.enddata

; Mutable globals (.data) — optional HIR type for aggregate layout lowering
.data export @counter, i32, align 4
    .i32   42
.enddata

.data @arena, array(65536, i8), align 16
    .zero
.enddata

; Flattened LIR zero-initialized global (BSS)
.data @arena_lir, align 16
    .zero  65536
.enddata

; Thread-local storage (.tls)
.tls @exc_stack, ptr, align 8
    .ptr   null
.enddata

; External global declarations (single-line, no .enddata)
.data   extern @errno, i32
.rodata extern @rom_lut, addrspace 1
.tls    extern @tls_slot, ptr

; Symbol alias (.alias)
.alias export @C1_ctor, @C2_ctor
```

### 4.3. Procedures (`.proc` ... `.endproc`), Calling Conventions, Multi-Value Returns & Attributes

Procedure attributes are comma-separated barewords/clauses following the return type (brackets `[...]` are reserved exclusively for instruction semantic flags and `shuffle` masks):

```asm
.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"
.proc export @compute (%out: retbuf(@Point), %in: byval(@Point), %p: ptr noalias) : void, cc "c", nounwind
entry:
    ; ...
    ret
.endproc

.proc @divmod (%a: i64, %b: i64) : (i64, i64), cc "internal", nounwind
entry:
    %q = div_s.i64 %a, %b
    %r = rem_s.i64 %a, %b
    ret %q, %r
.endproc
```

* **Calling Conventions (`cc`):**
  * `cc "internal"` (default if omitted): Backend-defined fast calling convention. Supports **unbounded multi-value returns** `: (T0, T1, ...)` in HIR (spilled automatically beyond `target.max_ret_regs` in LIR) and guaranteed `tailcall`. May not use `...`, `byval`, or `retbuf`.
  * `cc "c"`: Target platform's standard C ABI. Applied symmetrically to callers and `export`/`hidden`/`weak` callees. In HIR, returns `void` or a single scalar/vector (aggregates use `retbuf(@Type)`). In LIR, register-returned C aggregates (and split wide integers / vectors) lower directly to standard multi-value returns `: (T0, T1, ...), cc "c"` (up to the target's `abi_max_multi_ret_regs`), while indirect memory-returned aggregates use `sret_x8`/`sret_rax` LIR metadata (or an ordinary hidden `ptr` parameter 0).
* **Parameter Attributes:**
  * `byval(@Type)` / `byval(va_list)` *(HIR only, `cc "c"` only)*: Passes/receives the pointed-to aggregate by C value.
  * `retbuf(@Type)` *(HIR only, `cc "c"` only, parameter 0 only, return type must be `void`)*: Represents a C ABI struct return value.
  * `signext` / `zeroext` *(on `i8`, `i16`, or `i32` params and procedure/sig return type; also allowed on variadic `i8`/`i16` call arguments; mutually exclusive)*: **Target-agnostic in HIR** — frontends may unconditionally annotate `signext`/`zeroext` on any `i8`/`i16`/`i32` `cc "c"` parameter or return regardless of target; `lower/cabi` retains `i8`/`i16` extension attributes and retains `i32` extension attributes on targets whose C ABI requires 32→64 extension (`RV64`, `MIPS64`, `PPC64`, `s390x`, `SPARC64`, `LoongArch64`), stripping `i32` extension attributes elsewhere.
  * `noalias` *(on `ptr` params)*: Memory reachable via this pointer does not alias other pointers accessed during the call.
* **Procedure Attributes:**
  * `nounwind`: Procedure will never unwind/throw an exception (enables downgrading `invoke` to `call`).
  * `noreturn`: Procedure never returns control to its caller (enables dead-code elimination after call).
  * `readonly`: Procedure does not mutate observable memory (enables LICM/DCE/GVN across calls).
  * `inline` / `noinline`: Inlining heuristics hint / prohibition (mutually exclusive).
  * `returns_twice`: Procedure may return more than once (e.g., `setjmp`, `vfork`); suppresses unsafe SSA/register-live-across-call optimizations.
  * `naked`: Procedure body contains a single `.asm "..."` directive with zero compiler-generated prologue, epilogue, or register allocation (invalid on `extern`, `.sig`, or with HIR `byval`/`retbuf` parameters).
  * `signext` / `zeroext`: Return-value extension attribute for `i8`/`i16`/`i32` returns (mutually exclusive).
  * `section "<name>"`: Custom linker section (valid on `.proc` only, not `.sig`).
* **Lowered C ABI Metadata *(LIR / `cc "c"` only; generated by `lower/cabi` for exact LIR text round-tripping)*:**
  * Procedure/signature attributes:
    * `sret_x8` — Parameter 0 is a hidden indirect return `ptr` passed in `x8` (AAPCS64/Darwin ARM64); requires `void` return and normal `ptr` parameter 0 without `byval_size`/`stack_align`/`force_stack`/`group_words`.
    * `sret_rax` — Parameter 0 is a hidden indirect return `ptr` passed in the first GP argument register and returned in `rax` (x86-64 SysV/Win64); same parameter 0 constraints as `sret_x8`.
  * Parameter and call-argument trailing attributes (mutually exclusive with HIR `byval`/`retbuf`; must match between fixed callee parameters and call-site arguments):
    * `byval_size <bytes>` *(positive 64-bit size)* / `byval_align <align>` *(non-zero power of two)* — Passes/receives an inline stack-copied `MEMORY`-class C struct via a `ptr` argument on targets supporting inline stack byval.
    * `stack_align <align>` *(non-zero power of two)* — Minimum stack-slot alignment override for lowered stack arguments.
    * `force_stack` — Forces a parameter/argument onto the outgoing stack rather than GP/FP argument registers (e.g., SysV `i128` register-pair overflow).
    * `group_words <1..255>` — Marks the leading word of a multi-word C ABI register group (e.g., AVR multi-byte argument allocation).

### 4.4. Optimizer-Safe Assembly Escape Hatch

PIR deliberately omits GCC-style constraint-string inline assembly inside SSA blocks, providing two zero-risk assembly mechanisms instead:

1. **Module-level raw assembly:** `.asm "<verbatim assembly>"` emitted into the target assembly stream.
2. **`naked` procedures:** A procedure marked `naked` contains only `.asm "..."` and is invoked via standard `call`:

```asm
.proc @sys_write (%fd: i64, %buf: ptr, %len: i64) : i64, cc "c", naked
    .asm "mov $1, %rax\nsyscall\nret"
.endproc
```

*(Calling a `naked` procedure under `--interp` produces a clean diagnostic error.)*

---

## 5. Instruction Set Reference

### 5.1. Non-Default Semantic Flags Only

Every operation class has a fixed default when no `[flag]` is specified. Redundant explicit-default flags are disallowed:

| Operation Class | Instructions | Default (No Flag) | Allowed Modifier Flags |
| :--- | :--- | :--- | :--- |
| **Int Add / Sub / Mul** | `add`, `sub`, `mul` | Two's-complement wrap | `[trap_s]`, `[trap_u]`, `[unsafe_s]`, `[unsafe_u]`, `[unsafe_s, unsafe_u]` |
| **Int Div / Rem** | `div_s`, `div_u`, `rem_s`, `rem_u` | Traps on `/0` and `INT_MIN / -1` | `[wrap]` (`INT_MIN / -1` wraps; `/0` traps; signed only), `[unsafe]` |
| **Bitwise Shifts** | `shl`, `shr`, `sar` | Shift amount mod bit-width | `[trap]` (traps if shift $\ge$ width), `[unsafe]` |
| **Zero-Count Bitops** | `clz`, `ctz` | Returns bit-width on input `0` | `[nonzero]` (UB if input is `0`) |
| **Floating Point** | `fadd`, `fsub`, `fmul`, `fdiv`, `fma`, `fsqrt` | Strict IEEE 754 (round-to-nearest-even) | `[fast]` (no NaN/Inf, reassociation & contraction permitted) |
| **Float-to-Int Cast** | `fptosi`, `fptoui` | Saturates out-of-range; `NaN` → `0` | `[trap]`, `[unsafe]` |
| **Pointer Math** | `ptr_add` | Modular address arithmetic | `[inbounds]` |
| **Memory Access** | `load`, `store`, `memcpy`, `memmove`, `memset` | Non-volatile, aligned per `align` | `[volatile]` (no reordering or elision; for MMIO / Ada `Volatile`) |
| **Calls** | `call`, `call_indirect`, `tailcall`, `tailcall_indirect` | Inherits callee `nounwind` | `[nounwind]` (call-site override) |

### 5.2. Constants, Copies, Addresses & Conversions

* `%r = const.<T> <literal>` — Materializes a scalar literal constant (or `undef`) of type `<T>` into a register (vectors use `splat`/`insert`).
* `%r = copy.<T> %val` — First-class SSA value copy for any scalar/vector type `<T>` (preserves `ptr(N)` address space).
* `%p = addr @sym [+ off | - off]` — Produces the `ptr` (or `ptr(N)` matching `@sym`'s address space, resolving `.alias` targets) address of a global, `.rodata`, `.data`, `.tls`, `.alias`, or `.proc` (with optional constant signed byte offset).
* `%r = zext.<dst_int> %val` / `%r = sext.<dst_int> %val` — Zero-extend or sign-extend integer (or equal-lane integer vector; destination width strictly wider than source width, or $\ge$ when either side is `iptr` in HIR).
* `%r = trunc.<dst_int> %val` — Truncates integer (or equal-lane integer vector; destination width strictly narrower than source width, or $\le$ when either side is `iptr` in HIR).
* `%r = icvt_s.<dst_int> %val` / `%r = icvt_u.<dst_int> %val` *(HIR only)* — Portable signed/unsigned integer width conversion (scalar or equal-lane vector; extends if narrower, copies if equal width, truncates if wider); lowered to `sext`/`zext`, `copy`, or `trunc` once `iptr` resolves.
* `%r = fpext.<dst_fp> %val` / `%r = fptrunc.<dst_fp> %val` — Widens (`f16`→`f32`→`f64`) or narrows (`f64`→`f32`→`f16`) floats (scalar or equal-lane vector, IEEE 754 round-to-nearest-even).
* `%r = fptosi.<dst_int> %val [trap | unsafe]` / `%r = fptoui.<dst_int> %val [trap | unsafe]` — Float to signed/unsigned integer (scalar or equal-lane vector; truncates fractional part toward zero; by default saturates out-of-range values to `[INT_MIN, INT_MAX]` / `[0, UINT_MAX]` and maps `NaN` to `0`; `[trap]` traps on NaN or out-of-range; `[unsafe]` makes NaN or out-of-range UB).
* `%r = sitofp.<dst_fp> %val` / `%r = uitofp.<dst_fp> %val` — Signed/unsigned integer to float (scalar or equal-lane vector, IEEE 754 round-to-nearest-even).
* `%r = ptrtoint.<dst_int> %ptr` / `%r = inttoptr.ptr[(N)] %int` — Converts between `ptr[(N)]` and index integer types (`i32`, `i64`, `iptr`, plus `i16` on 16-bit targets).
* `%p2 = addrspacecast.ptr[(N)] %p1` — Converts pointer between address spaces (`addrspacecast.ptr` targets address space `0`).
* `%r = bitcast.<dst_T> %val` — Zero-cost bitwise reinterpretation between equal-bit-width scalar or vector types (may not change pointer address space—use `addrspacecast`; symbol operand requires `ptr` destination).

*(All cast instructions accept typed immediate operands such as `sext.i64 42: i32`, `sitofp.f64 -5: i32`, `ptrtoint.i64 null: ptr`, or `addrspacecast.ptr 0: ptr(1)`.)*

### 5.3. Integer Arithmetic, Bitwise, Bit-Manipulation & Saturating Ops

Supported on scalar integer types (`i8`..`i64`, `iptr`/`i128` in HIR) and, where noted, lane-wise on integer vectors:

* **Arithmetic (scalar & vector):** `add.<T>`, `sub.<T>`, `mul.<T>`, `div_s.<T>`, `div_u.<T>`, `rem_s.<T>`, `rem_u.<T>`. Signed division `div_s` truncates the quotient toward zero, and `rem_s` satisfies `a == (a / b) * b + (a % b)` (remainder carries the sign of the dividend).
* **Unary, Min/Max & Saturating *(HIR only; scalar & vector; lowered before LIR)*:** `neg.<T> %a` (wrapping negation), `not.<T> %a` (bitwise invert), `abs.<T> %a` (wrapping abs; `INT_MIN` wraps to `INT_MIN`), `min_s.<T>`, `min_u.<T>`, `max_s.<T>`, `max_u.<T>`, `add_sat_s.<T>`, `add_sat_u.<T>`, `sub_sat_s.<T>`, `sub_sat_u.<T>`.
* **Bitwise & Shifts (scalar & vector):** `and.<T>`, `or.<T>`, `xor.<T>`, `shl.<T>` (shift left), `shr.<T>` (logical shift right, zero-fill), `sar.<T>` (arithmetic shift right, sign-bit-fill). Both operands have type `<T>`.
* **Rotates & Bit-Manipulation (capability-gated in LIR):**
  * `%r = rotl.<T> %a, %amt` / `%r = rotr.<T> %a, %amt` (scalar & vector in HIR; scalar `i32`/`i64` only in LIR when `has_hw_rot = true`; both operands have type `<T>`; rotate amount modulo lane bit-width).
  * `%r = clz.<I> %a [nonzero]` — Count leading zeros (scalar integers only).
  * `%r = ctz.<I> %a [nonzero]` — Count trailing zeros (scalar integers only).
  * `%r = popcnt.<I> %a` — Count set bits (scalar integers only).
  * `%r = bswap.<I> %a` — Reverse byte order (scalar integers only: `i16`, `i32`, `i64`, `i128`, `iptr`; invalid on `i8`).
  * `%r = bitrev.<T> %a` — Reverse bit order (scalar & vector in HIR; scalar `i32`/`i64` only in LIR when `has_hw_bitrev = true`).

### 5.4. Checked Overflow & Widening Arithmetic (Multi-Result, Scalar Only)

* `%res, %ovf = add_ovf_s.<I> %a, %b` / `add_ovf_u.<I>` — Wrapped result `<I>` and overflow flag `i8` (`0` or `1`).
* `%res, %ovf = sub_ovf_s.<I> %a, %b` / `sub_ovf_u.<I>`
* `%res, %ovf = mul_ovf_s.<I> %a, %b` / `mul_ovf_u.<I>`
* `%sum, %cout = add_carry.<I> %a, %b, %cin_i8` — Computes unsigned `%a + %b + (%cin_i8 & 1)`, returning wrapped `%sum: <I>` and carry-out `%cout: i8` (`0` or `1`).
* `%dif, %bout = sub_borrow.<I> %a, %b, %bin_i8` — Computes unsigned `%a - %b - (%bin_i8 & 1)`, returning wrapped `%dif: <I>` and borrow-out `%bout: i8` (`1` iff unsigned `%a < %b + (%bin_i8 & 1)`, else `0`).
* `%lo, %hi = mul_wide_u.<I> %a, %b` / `mul_wide_s.<I>` — Full $2W$-bit unsigned/signed product split into low word `%lo: <I>` and high word `%hi: <I>` (`<I>` is `i32`, `i64`, `iptr`, or `i16` on 16-bit targets).

### 5.5. Floating-Point Arithmetic & IEEE 754 Primitives

Supported on `f16` (HIR), `f32`, `f64`, and float vectors (capability-gated / legalized to bitops or `libm` when hardware lacks native support; in LIR, scalar `fabs`/`fsqrt`/`fmin`/`fmax`/`floor`/`ceil`/`ftrunc`/`round` are scalar-only when enabled, while `fma` has independent `has_hw_fma` and `has_hw_vec_fma` gates):

* `fadd.<F> %a, %b [fast]`, `fsub.<F> %a, %b [fast]`, `fmul.<F> %a, %b [fast]`, `fdiv.<F> %a, %b [fast]`
* `fneg.<F> %a` — Exact IEEE 754 sign-bit flip.
* `fabs.<F> %a` — Exact IEEE 754 sign-bit clear.
* `fsqrt.<F> %a [fast]` — IEEE 754 square root.
* `fma.<F> %a, %b, %c [fast]` — Single-rounding fused multiply-add (`a * b + c`).
* `fmin.<F> %a, %b`, `fmax.<F> %a, %b` — IEEE 754 `minNum`/`maxNum` (matching C99 `fmin`/`fmax`: if one operand is NaN, returns the other; if both are NaN, returns NaN; for `-0.0` vs `+0.0`, `fmin` yields `-0.0` and `fmax` yields `+0.0`).
* `floor.<F> %a`, `ceil.<F> %a`, `ftrunc.<F> %a`, `round.<F> %a` — IEEE 754 rounding (`ftrunc` = toward zero; `round` = ties away from zero, matching C `round`/`roundf`).

*(Transcendental functions `sin`, `cos`, `exp`, `log`, `pow`, `fmod`, etc. remain normal `extern` `libm` calls.)*

### 5.6. Comparisons & Selection

* **Integer Comparisons:** `cmp_eq`, `cmp_ne`, `cmp_lt_s`, `cmp_lt_u`, `cmp_le_s`, `cmp_le_u`, `cmp_gt_s`, `cmp_gt_u`, `cmp_ge_s`, `cmp_ge_u`.
* **Pointer Comparisons:** `cmp_eq.ptr[(N)]`, `cmp_ne.ptr[(N)]`, `cmp_lt_u.ptr[(N)]`, `cmp_le_u.ptr[(N)]`, `cmp_gt_u.ptr[(N)]`, `cmp_ge_u.ptr[(N)]` (operands must have matching address spaces).
* **Float Comparisons:** Ordered (`fcmp_oeq`, `fcmp_one`, `fcmp_olt`, `fcmp_ole`, `fcmp_ogt`, `fcmp_oge` — always **false** if either operand is NaN) and Unordered (`fcmp_ueq`, `fcmp_une`, `fcmp_ult`, `fcmp_ule`, `fcmp_ugt`, `fcmp_uge` — always **true** if either operand is NaN). In particular, `fcmp_one` is false on NaN while `fcmp_une` is true on NaN; `-0.0` and `+0.0` compare equal.
* **Result Type:** Scalar comparisons return `i8` (`0` or `1`); vector comparisons return an equal-width integer mask vector (`0` or `-1` / all-1-bits per lane).
* **Selection:** `%r = select.<T> %cond, %t_val, %f_val`.
  * For scalar `<T>`, `%cond` must have type `i8` and value `0` or `1` (any other byte value `2..255` is UB).
  * For vector `<T>`, `%cond` must have the equal-width integer mask vector type (e.g., `v4i32` for `v4f32`/`v4i32`) where every lane is `0` or `-1` (all-1-bits; any other lane value is UB).

### 5.7. Fixed-Width Vector Operations

* `%v = splat.<V> %scalar` — Broadcasts `%scalar` to all $N$ lanes of `<V>`.
* `%s = extract.<V> %v, <const_lane>` — Extracts lane `<const_lane>` ($0 \le \text{lane} < N$) as the scalar lane type.
* `%v2 = insert.<V> %v, %scalar, <const_lane>` — Returns `<V>` with lane `<const_lane>` ($0 \le \text{lane} < N$) replaced by `%scalar`.
* `%v3 = shuffle.<V> %v1, %v2 [<idx_0>, <idx_1>, ...]` — Constructs a `<V>` of length $N$ (mask length must equal $N$); each constant index $k$ satisfies $0 \le k < 2N$, selecting lane $k$ from `%v1` if $k < N$ or lane $k - N$ from `%v2` if $k \ge N$.

*(Vector operands to `extract`, `insert`, and `shuffle` may be `undef` / `undef.<V>` typed from `<V>`. At `-O2`/`-O3`, `pirc` auto-vectorizes eligible scalar loops including integer and floating-point reductions and SLP straight-line trees up to `target.caps.max_simd_bits`.)*

### 5.8. Memory, Stack & Pointer Operations

All `align <n>` values on memory/stack instructions must be non-zero powers of two ($\le 2^{28}$). A `load` or `store` whose runtime address is not a multiple of its declared `align <n>` has undefined behavior; declaring a smaller `align` (such as `align 1`) makes unaligned access well-defined.

* `%p = alloca <Type> [, align <n>]` *(HIR)* — Fixed stack allocation in `ptr(0)` for any non-`void` type (including ZSTs and `va_list`).
* `%p = alloca.ptr <bytes>, align <n>` *(HIR & LIR)* — Raw-byte fixed stack allocation in `ptr(0)` (`0 <= bytes <= max_alloc_bytes`, where `max_alloc_bytes` is $2^{15}$ / $2^{31}$ / $2^{40}$ for 16/32/64-bit targets; alignments exceeding native stack alignment are legalized automatically by `pirc`).
* `%p = alloca_dyn %bytes, align <n>` — Dynamic stack allocation in `ptr(0)` (`%bytes` is `i32`, `i64`, `iptr`, or `i16` on 16-bit targets; supports arbitrary power-of-two alignments).
* `%sp = stacksave` / `stackrestore %sp` — Saves/restores stack pointer (`ptr(0)`) for `alloca_dyn` reclamation.
* `%p = field_ptr @AggType, %base, <const_idx>` *(HIR only)* — Byte address of field `<const_idx>` in a struct, packed struct, layout, or union (preserves `%base`'s address space).
* `%p = elem_ptr <Type>, %base, %idx` *(HIR only)* — Indexed element address (`%idx` is signed `i32`, `i64`, `iptr`, or `i16` on 16-bit targets; preserves `%base`'s address space). When `<Type>` is an array type (`array(N, E)` or a named `.type` alias to an array), `elem_ptr` indexes the array's elements with stride `align_up(sizeof(E), alignof(E))`; for any non-array type `T` (scalar, vector, struct, packed struct, layout, or union), `elem_ptr` indexes elements of type `T` with stride `align_up(sizeof(T), alignof(T))`.
* `%p = ptr_add.<I> %base, %offset [inbounds]` *(HIR & LIR)* — Byte-level pointer offset (`<I>` is `i32`, `i64`, `iptr`, or `i16` on 16-bit targets; preserves `%base`'s address space; `%offset` is sign-extended/truncated to pointer width). Without `[inbounds]`, performs modular two's-complement address arithmetic; with `[inbounds]`, both `%base` and the resulting pointer must stay within (or one byte past the end of) the same live allocated object, else UB.
* `%v = load.<T> %ptr, align <n> [volatile]`
* `store.<T> %val, %ptr, align <n> [volatile]` — Storing to a target's `readonly_addrspace` (e.g., AVR Flash `ptr(1)`) is rejected by verification.
* **Memory Intrinsics *(HIR only; pointers must be `ptr(0)`; `%len` is `i32`, `i64`, `iptr`, or `i16` on 16-bit targets)*:**
  * `memcpy %dst, %src, %len, align <n> [volatile]` — Overlapping source/destination ranges for `%len > 0` are UB.
  * `memmove %dst, %src, %len, align <n> [volatile]` — Overlapping ranges are well-defined.
  * `memset %dst, %byte_i8, %len, align <n> [volatile]`

### 5.9. Control Flow, Block Arguments, Calls, Traps & Exceptions

PIR uses **Block Arguments** exclusively (no `phi` nodes):

```asm
loop (%i: i32, %acc: f32):
```

*(Zero-argument branch targets omit `()` canonically, e.g. `jmp done`, though `done()` is also accepted.)*

**Non-Terminator Trap Check:**

* `trap_if %cond_i8` — `%cond_i8` must be a boolean `i8` (`0` or `1`; other byte values are UB). If `1`, executes `trap`; if `0`, continues to the next instruction without splitting the basic block.

**Non-Terminator Calls:**

* `[%r0, ... =] call @fn [: @Sig] (%args...) [nounwind]`
* `[%r0, ... =] call_indirect @Sig, %fn_ptr(%args...) [nounwind]` *(where `%fn_ptr` has type `ptr(0)`)*
* Optional `: @Sig` allows calling `@fn` directly with an alternate signature of the same calling convention (e.g., K&R C / Ada `pragma INTERFACE` / `.alias` symbols) without taking its address. Direct call targets may not have non-zero symbol offsets. Omitting the LHS assignment discards return value(s) of a non-void call.

**Terminators** (every basic block ends with exactly one):

* `jmp target[(%args...)]`
* `br %cond_i8, true_blk[(%args...)], false_blk[(%args...)]` — `%cond_i8` must be `0` or `1` (other byte values are UB).
* `switch.<I> %val, default_blk[(%args...)]` followed by zero or more `.case <c>, blk[(%args...)]`, `.range_s <lo>, <hi>, blk[(%args...)]` (signed two's-complement inclusive range, `lo <= hi`), or `.range_u <lo>, <hi>, blk[(%args...)]` (unsigned inclusive range, `lo <= hi`), terminated by `.endswitch`. All case values and ranges must fit in `<I>` and be disjoint.
* `ret` / `ret %v0, %v1, ...` — Returns zero, one, or multiple values matching the procedure's return signature.
* `tailcall @fn [: @Sig] (%args...) [nounwind]` / `tailcall_indirect @Sig, %fn_ptr(%args...) [nounwind]` — Tail call to a non-variadic `cc "internal"` callee whose return types match the caller. Native tail-call elimination is guaranteed on backends with `has_tailcall = true` when the caller has no `alloca_dyn`/`stacksave`/`cabi_ret`/`signext`/`zeroext` constraints and outgoing stack arguments fit in the caller's incoming stack area; otherwise `pirc` automatically lowers it to `call` + `ret`.
* `trap` — Defined immediate runtime abort; never removed if reachable.
* `unreachable` — Asserts execution cannot reach this point (UB if reached).
* `invoke @fn [: @Sig] (%args...), then ok[(%args...)], unwind catch[(%args...)]` *(HIR only)*
* `invoke_indirect @Sig, %fn_ptr(%args...), then ok[(%args...)], unwind catch[(%args...)]` *(HIR only)*
* `resume %exn_ptr` *(HIR only)* — Continues unwinding `%exn_ptr: ptr(0)` to the caller frame (frontends initiate an exception throw by calling `@__pir_unwind_resume(%exn_ptr)` or executing `resume %exn_ptr`; see §6.2).

> **Invoke Result & Exception Binding:** `ret` (for single-return callees; `ret.0` is also accepted) or `ret.0`, `ret.1`, ... (for multi-return callees) may appear in `then ok(...)` arguments; `exn` (type `ptr(0)`) may appear in `unwind catch(...)` arguments.

#### 5.9.1. Frontend Idiom: Mutable Locals Without SSA Construction (`alloca` → `mem2reg`)

Although PIR is strictly in SSA form, **frontends do not need to compute dominance frontiers or place block arguments** for mutable source variables. Instead, frontends can follow the standard entry-block `alloca` idiom and let `pirc`'s middle-end `mem2reg` pass construct SSA automatically:

1. **Hoist fixed `alloca`s to the entry block (`blocks[0]`):** Emit one fixed `alloca <Type>` (or `alloca.ptr`) in the entry block for each mutable local variable, and spill any assignable procedure parameters into entry-block `alloca`s. Entry-block placement trivially satisfies strict dominance across the entire procedure and is required for `mem2reg` / SROA promotion.
2. **Use `load`/`store` for variables and fresh `%tmp` values for expressions:** Expression evaluation within a basic block naturally emits fresh single-assignment temporaries; variable reads and assignments emit `load.<T>` and `store.<T>` against the variable's `alloca` pointer. (Short-circuit expressions such as `&&`, `||`, or `?:` may either use an entry-block `alloca` or a single-argument block parameter on the join block.)
3. **Keep promotable slots non-escaping, non-`[volatile]`, and type-uniform:** At `-O1` and above, `mem2reg` promotes every entry-block `alloca` whose address never escapes (i.e., is used only as the pointer operand of non-volatile `load.<T>`/`store.<T>` instructions of a consistent SSA type `<T>`, plus non-semantic `.dbg_declare`/`.dbg_value`) into pure SSA registers and block parameters, and converts `.dbg_declare` bindings into `.dbg_value` records. Non-escaping aggregate `alloca`s accessed at constant field/element offsets are split by SROA into individual scalar slots and promoted as well.
4. **`-O0` and `returns_twice` behavior:** At `-O0`, `mem2reg` does not run, keeping locals in stack slots for straightforward source-level debugging. Procedures calling `returns_twice` functions (including shadow-stack `invoke` lowering) also keep stack slots in memory so abnormal control transfers cannot lose stores.

**Example — Frontend HIR (zero block arguments) → `-O1` LIR (after `mem2reg`):**

```asm
; Frontend-emitted HIR: mutable locals %i_slot and %acc_slot via entry-block alloca
.proc @sum_to (%n: i32) : i32, cc "internal", nounwind
entry:
    %i_slot   = alloca i32, align 4
    %acc_slot = alloca i32, align 4
    store.i32 0, %i_slot, align 4
    store.i32 0, %acc_slot, align 4
    jmp loop_hdr
loop_hdr:
    %i    = load.i32 %i_slot, align 4
    %cond = cmp_lt_s.i32 %i, %n
    br %cond, loop_body, done
loop_body:
    %acc  = load.i32 %acc_slot, align 4
    %sum  = add.i32 %acc, %i
    store.i32 %sum, %acc_slot, align 4
    %next = add.i32 %i, 1
    store.i32 %next, %i_slot, align 4
    jmp loop_hdr
done:
    %res  = load.i32 %acc_slot, align 4
    ret %res
.endproc

; After -O1 mem2reg: all allocas/loads/stores eliminated into SSA block parameters
.proc @sum_to (%n: i32) : i32, cc "internal", nounwind
entry:
    jmp loop_hdr(0, 0)
loop_hdr (%i: i32, %acc: i32):
    %cond = cmp_lt_s.i32 %i, %n
    br %cond, loop_body, done
loop_body:
    %sum  = add.i32 %acc, %i
    %next = add.i32 %i, 1
    jmp loop_hdr(%next, %sum)
done:
    ret %acc
.endproc
```

### 5.10. Variadic Arguments (HIR; `va_start` in LIR)

`va_start` is only valid in `cc "c"` procedures ending in `...`. `va_arg`/`va_arg_buf`/`va_copy`/`va_end` operate on any `va_list` pointer (`ptr(0)`):

* `va_start %ap_ptr`
* `%val = va_arg.<T> %ap_ptr` *(HIR only)*
* `va_arg_buf @Type, %dst_ptr, %ap_ptr` *(HIR only)*
* `va_copy %dst_ap, %src_ap` *(HIR only)*
* `va_end %ap_ptr` *(HIR only)*

### 5.11. Atomics & Memory Model

PIR adopts the C11/C++11 acquire/release/sequentially-consistent memory model: concurrent conflicting accesses to the same memory location where at least one is a write and at least one is non-atomic are undefined behavior (data race).

Valid value types `<T>` are `i8`, `i16`, `i32`, `i64`, `iptr` (HIR), `i128` (HIR; lowered to `@__pir_atomic_*_16` runtime helpers; 32/16-bit targets similarly lower wider atomics to `@__pir_atomic_*_8` / `@__pir_atomic_*_4`), and `ptr[(N)]` (for `atomic_load`, `atomic_store`, `atomic_rmw.xchg`, `atomic_cmpxchg`). The address operand `%ptr` must have type `ptr(0)` and be naturally aligned to `sizeof(<T>)` (misaligned atomic access is UB). Orderings: `[relaxed]`, `[acquire]`, `[release]`, `[acq_rel]`, `[seq_cst]`.

* `%val = atomic_load.<T> %ptr [ord]` (`relaxed`, `acquire`, `seq_cst`)
* `atomic_store.<T> %val, %ptr [ord]` (`relaxed`, `release`, `seq_cst`)
* `%old = atomic_rmw.<op>.<T> %ptr, %val [ord]` — Core LIR ops: `add`, `sub`, `and`, `or`, `xor`, `xchg`. Extended HIR-only ops (lowered to CAS loops before LIR): `nand`, `min_s`, `min_u`, `max_s`, `max_u`.
* `%old, %ok = atomic_cmpxchg.<T> %ptr, %expected, %new [succ_ord, fail_ord]` — Strong compare-exchange returning prior value `%old: <T>` and success flag `%ok: i8` (`1` if exchanged, `0` otherwise).
* `fence [ord]` (`acquire`, `release`, `acq_rel`, `seq_cst`)

### 5.12. Structured Debug Information (DWARF / CodeView Portable)

PIR v1.0 includes a compact, non-semantic, format-neutral debug information model designed to map cleanly to both **DWARF** (ELF & Mach-O) and **CodeView/PDB** (Windows PE/COFF) without locking frontends to either format.

**Strict Non-Semantic Invariant:** Removing all `.dbg_*` directives, `!dbg` attachments, and `.dbg_declare`/`.dbg_value` directives must never alter program execution, ABI layout, or optimization legality. If optimization eliminates an SSA value referenced by `.dbg_value`, the operand is replaced with `undef`.

#### 5.12.1. Module-Level Debug Directives

All debug descriptors are declared at module scope using flat `.dbg_*` directives with `key=value` fields (in any order; and `.enddbg` for composite/enum member blocks):

* **Compile Unit & Scopes:**
  * `.dbg_cu !cu0, producer="<str>", lang="<str>", dir="<str>", opt=<uint>`
  * `.dbg_namespace !ns0, name="<str>", parent=<!cu|!ns>, file=<fid>, line=<n>`
  * `.dbg_proc !sp0, name="<str>" [, link="<str>"], file=<fid>, line=<n>, type=<!proc_type>, scope=<!scope>` — Attached to a procedure definition via `, !dbg !sp0`.
  * `.dbg_scope !blk0, parent=<!scope>, file=<fid>, line=<n>, col=<n>`
  * `.dbg_loc !loc0, file=<fid>, line=<n>, col=<n>, scope=<!scope> [, inlined_at=<!loc>]`
* **Source Type Graph (7 Orthogonal Kinds):**
  * `.dbg_base !t, name="<str>", bits=<n>, enc=signed|unsigned|float|bool|char|utf|address`
  * `.dbg_derived !t, kind=ptr|ref|const|volatile|restrict|typedef, base=<!type>|void [, name="<str>"] [, bits=<n>]`
  * `.dbg_array !t, elem=<!type> [, len=<n>] [, lower=<int>]`
  * `.dbg_composite !t, kind=struct|union|class|tuple, name="<str>", bytes=<n>, align=<n>, file=<fid>, line=<n>` followed by `.dbg_member name="<str>", type=<!type>, offset=<n> [, bit_offset=<n>, bit_size=<n>]` lines and `.enddbg`
  * `.dbg_enum !t, name="<str>", base=<!type>, bytes=<n>, file=<fid>, line=<n>` followed by `.dbg_variant name="<str>", value=<int>` or `.dbg_variant name="<str>", disc=<int>, type=<!type>, offset=<n>` lines and `.enddbg`
  * `.dbg_subrange !t, name="<str>", base=<!type>, lo=<int>, hi=<int>`
  * `.dbg_proc_type !t, ret=<!type>|void, params=([<!type> { , <!type> }])`
* **Variables:**
  * `.dbg_global !gv, name="<str>", type=<!type>, file=<fid>, line=<n>, scope=<!scope>` — Attached to a `.rodata`/`.data`/`.tls` declaration via `, !dbg !gv`.
  * `.dbg_var !v, name="<str>", type=<!type>, file=<fid>, line=<n>, scope=<!scope> [, arg=<1-based>]`

#### 5.12.2. In-Block Locations & Variable Bindings

* `.loc <file_id>, <line>, <col> [, scope <!scope>] [, inlined_at <!loc>]` — Sticky source location associating subsequent instructions in the current basic block with source coordinates, optional lexical scope, and optional inlining chain (`scope` and `inlined_at` may appear in either order; sticky state resets at each basic block boundary).
* `.dbg_declare <!var>, %slot_ptr [, <expr> { , <expr> }]` — Binds local variable `<!var>` to a `ptr` memory address (typically an `alloca` slot, `@sym`, or `undef`). `mem2reg` converts `.dbg_declare` + stores into `.dbg_value`.
* `.dbg_value <!var>, %val [, <expr> { , <expr> }]` — Records that `<!var>` holds SSA value `%val` (or `undef`, `@sym`, or literal / typed literal `42: i32`) from this point forward.
* **Portable Value Expressions (`<expr>`):** `deref`, `plus_const <int>`, `piece <byte_off>, <bits>` (for SROA / split multi-word / `i128` values).

```asm
.file 0, "inc.c"

.dbg_cu        !cu0, producer="pirc-demo 1.0", lang="c", dir="/src", opt=2
.dbg_base      !t_i32, name="i32", bits=32, enc=signed
.dbg_proc_type !t_fn, ret=!t_i32, params=(!t_i32)
.dbg_proc      !sp_f, name="inc", link="inc", file=0, line=1, type=!t_fn, scope=!cu0
.dbg_var       !v_x, name="x", type=!t_i32, file=0, line=1, scope=!sp_f, arg=1

.proc export @inc (%x: i32) : i32, cc "c", nounwind, !dbg !sp_f
entry:
    .loc 0, 1, 1, scope !sp_f
    .dbg_value !v_x, %x
    .loc 0, 2, 5, scope !sp_f
    %y = add.i32 %x, 1
    ret %y
.endproc
```

---

## 6. Middle-End Lowering, Runtime ABI & Backend Capabilities (HIR to LIR)

### 6.1. Target Descriptor (`PirTargetSpec`) & Backend Capability Profile (`PirBackendCaps`)

Each target declares fixed ABI/layout properties on `PirTargetSpec` (`ptr_bytes` ∈ `{2, 4, 8}`, `is_big_endian`, `va_list_size`, `va_list_align`, `abi_max_multi_ret_regs`, `abi_supports_byval_size`, `abi_supports_sret_x8`, `abi_supports_sret_rax`, `readonly_addrspace`, `forbids_func_reloc_offset`) together with a granular `PirBackendCaps` capability profile guiding legalization so experimental or narrow backends remain tiny while production backends emit optimal native code:

| Capability (`PirBackendCaps`) | Values | Middle-End / Backend Behavior When Unsupported |
| :--- | :--- | :--- |
| `max_int_bits` | `16`, `32`, or `64` | Unified wide-integer legalization splits wider integers (`i128`→`i64`→`i32`→`i16`) into native register pairs. |
| `max_simd_bits` | `0`, `64`, `128`, `256`, or `512` | Splits oversized vectors (`v512`→`v256`→`v128`→`v64`) or scalarizes all vectors when `0`. |
| `max_ret_regs` | `1..8` | Spills excess multi-value `cc "internal"` return tuples (or tuples with non-native elements) into a hidden caller buffer. |
| `unwind_model` | `shadow_stack` or `table` | Lowers `invoke`/`resume` to per-call TLS shadow-stack frames or per-function entry `__pir_setjmp` + PC-range `.rodata` (`rel32` LSDA) unwind tables (`aarch64`/`x86_64`). |
| `has_hw_fp` | `bool` | Legalizes all `f32`/`f64` ops via IEEE 754 soft-float helpers (`f16` is always legalized via `f32` + `i16` storage before LIR). |
| `has_hw_div` | `bool` | Backend instruction-selection capability: selects hardware division vs. runtime division calls (`__divsi3`/`__divhi3`, etc.) in backend isel. |
| `has_mul_wide` | `bool` | Expands `mul_wide_u`/`mul_wide_s` to half-word multiplies. |
| `has_ovf_ops` / `has_add_carry` | `bool` | Expands `*_ovf_*` when `!has_ovf_ops`; expands `add_carry`/`sub_borrow` when `!has_ovf_ops || !has_add_carry`. |
| `has_trap_arith` | `bool` | Lowers `[trap_s]`/`[trap_u]` on `add`/`sub`/`mul` (and `max_int_bits` `mul` when `!has_mul_wide`), `[trap]` on shifts, and `[trap]` on `fptosi`/`fptoui` into `*_ovf_*`/comparisons + `trap_if`. |
| `has_bitops` / `has_hw_rot` / `has_hw_bitrev` | `bool` | Legalizes `clz`, `ctz`, `popcnt`, `bswap`, `rotl`/`rotr`, and `bitrev` into shift/mask sequences (native `has_hw_rot`/`has_hw_bitrev` apply to scalar `i32`/`i64` only; `i8`/`i16`/vectors always legalize). |
| `has_bmi2` | `bool` | On x86-64 isel, selects BMI2 non-destructive shifts (`shlx`/`shrx`/`sarx`), immediate rotates (`rorx`), flagless wide unsigned multiply (`mulx`), and zero-high-bits (`bzhi`). |
| `has_hw_fabs_fsqrt` / `has_hw_fma` / `has_hw_vec_fma` / `has_hw_round_fp` / `has_hw_fmin_fmax` | `bool` | Per-op legalization of scalar `fabs`/`fmin`/`fmax` (to bitops/compares) and `fsqrt`/`fma`/`floor`/`ceil`/`ftrunc`/`round` (to C99 `libm` calls); vector ops scalarize except vector `fma` when `has_hw_vec_fma && max_simd_bits >= 128`. |
| `has_switch` | `bool` | Lowers `switch` to balanced compare/branch trees (`.range_s`/`.range_u` always lower before LIR even when `has_switch = true`). |
| `has_trap_if` | `bool` | Lowers `trap_if %cond` to an explicit `br` + `trap` block in middle-end legalization. |
| `has_tailcall` | `bool` | Lowers `tailcall`/`tailcall_indirect` (and any target-ineligible tailcalls) to a regular `call`/`call_indirect` followed by `ret`. |

### 6.2. Mandatory HIR to LIR Lowering Pipeline & Runtime ABI Helpers

Lowering executes in strict progressive order:

1. **Portability Resolution (`iptr` & `icvt_*`):** Resolve `iptr` to target integer width, lower `icvt_s`/`icvt_u` to `sext`/`zext`/`copy`/`trunc`, fold identity integer casts, and verify aggregate layout bounds.
2. **Exception Lowering (`shadow_stack` or `table`):** Downgrade `nounwind` `invoke`s; lower remaining `invoke`/`resume` to TLS shadow-stack frames (`@__pir_exc_head`, `@__pir_setjmp`, `@__pir_unwind_resume`) or PC-range `.rodata` LSDA tables (`@__pir_lsda_<id>`).
3. **Varargs Lowering:** Lower `alloca va_list`, `va_arg`, `va_arg_buf`, `va_copy`, `va_end`; retain `va_start` for backend prologue wiring.
4. **Symmetric C ABI Lowering (`cc "c"`):** Strip unnecessary `i32` `signext`/`zeroext`; perform variadic default promotions (`f32`→`f64`, tagged `i8`/`i16`→`i32`/`i16`); eliminate `byval`/`retbuf`; lower register-returned aggregates (and split wide integers/vectors) directly to standard LIR multi-value returns `: (T0, T1, ...), cc "c"`, and lower indirect sret returns to hidden `ptr` parameter 0 (using `sret_x8`/`sret_rax` and `byval_size`/`byval_align`/`stack_align`/`force_stack`/`group_words` LIR metadata where required).
5. **Structural, ZST & Memory Flattening:** Remove `.type @Name`; lower `alloca <Type>`, `field_ptr`, `elem_ptr`, `memcpy`/`memmove`/`memset` (preserving `[volatile]` loops; large/dynamic non-volatile ops call `@memcpy`/`@memmove`/`@memset`), and typed global initializers.
6. **Multi-Value Return, Tailcall & Universal Op Lowering:** Spill `cc "internal"` return tuples exceeding `target.max_ret_regs` (or containing non-native types); lower ineligible or unsupported `tailcall`/`tailcall_indirect`; lower HIR-only arithmetic (`neg`, `not`, `abs`, `min_*`, `max_*`, `add_sat_*`, `sub_sat_*`), extended `atomic_rmw` (`nand`, `min_*`, `max_*`), unsupported `rotl`/`rotr`/`bitrev`, and unsupported FP math ops (`fabs`, `fmin`/`fmax`, `fsqrt`, `fma`, `floor`/`ceil`/`ftrunc`/`round`).
7. **`f16` & `i128` Legalization:** Legalize `f16` via `f32` + `i16` storage (`@__pir_f16_to_f32`, `@__pir_f32_to_f16`, `@__pir_f64_to_f16`); split `i128` into `i64` pairs (emitting `extern cc "c"` runtime calls `@__pir_divti3`, `@__pir_udivti3`, `@__pir_modti3`, `@__pir_umodti3`, and `@__pir_atomic_*_16`).
8. **SIMD & Optional-Op Legalization:** Split/scalarize oversized vectors per `max_simd_bits`; lower trapping arithmetic flags (when `!has_trap_arith`), `*_ovf_*`, `add_carry`/`sub_borrow`, `mul_wide_*`, bitops, `switch` ranges (and `switch` when `!has_switch`), and `trap_if` (when `!has_trap_if`).
9. **Soft-Float, Narrow-Int (`i64`/`i32`) & Over-Aligned `alloca` Legalization:** Legalize `f32`/`f64` when `!has_hw_fp`; split `i64` (and `i32` on 16-bit targets, with pre-`i32` inlining/cleanup at `-O2+`); re-legalize any introduced trapping ops; legalize over-aligned `alloca.ptr`/`alloca_dyn` exceeding native stack alignment; verify LIR.

*(LIR SSA optimization runs after step 9 at `-O1`/`-O2`/`-O3`, followed before native emission by dead internal procedure pruning at `-O2+`, non-jump-table switch lowering, and critical-edge splitting.)*

#### Runtime ABI Helpers Contract (`cc "c"`, `runtime/pir_rt.c` & target runtimes)

| Category | Runtime Symbols | Contract |
| :--- | :--- | :--- |
| **Exceptions** | `.tls weak @__pir_exc_head, ptr`, `.proc extern @__pir_setjmp (ptr) : i32, cc "c", returns_twice`, `.proc extern @__pir_unwind_resume (ptr) : void, cc "c", noreturn` | Shadow-stack frame layout: `{ prev: ptr, exn: ptr, jb: jmp_buf }` (384B `jb`; 656B on PPC64). Frontends raise exceptions by calling `@__pir_unwind_resume(%exn_ptr)` or executing `resume %exn_ptr`. |
| **`i128` Div/Rem** | `@__pir_divti3`, `@__pir_udivti3`, `@__pir_modti3`, `@__pir_umodti3` | `(i64, i64, i64, i64) : (i64, i64)` (or hidden sret on targets without 2-reg return); namespaced to avoid colliding with `libgcc`/`compiler-rt`. |
| **Wide Atomics** | `@__pir_atomic_{load,store,rmw,cmpxchg}_{16,8,4}` | Used when atomic width exceeds target native integer width (`16` for `i128`; `8`/`4` on 32/16-bit targets). |
| **Narrow Div & Soft-Float** | `@__divdi3`/`@__udivdi3`/`@__moddi3`/`@__umoddi3`, `@__divsi3`.., `@__divhi3`.., `@__addsf3`..`@__truncdfsf2`, `@__pir_fcmp_{sf,df}` | Standard compiler-rt/libgcc calling conventions when splitting `i64`/`i32` or lowering `!has_hw_fp` / `!has_hw_div`. |
| **Math & Memory** | `@sqrt`/`@sqrtf`, `@fma`/`@fmaf`, `@floor`/`@floorf`, `@ceil`/`@ceilf`, `@trunc`/`@truncf`, `@round`/`@roundf`, `@memcpy`, `@memmove`, `@memset` | Standard C99 `libm`/`libc` symbols emitted when hardware FP math caps are disabled or for large/dynamic memory intrinsics. |

### 6.3. Target Registry, CLI Discovery & Optimization Tiers

`pirc` provides a unified `Arch x OS` target registry supporting **24 target architectures** across bare-metal, Linux (`gnu`/`musl`), macOS (`darwin`), Windows (`msvc`/`gnu`), FreeBSD, OpenBSD, NetBSD, and DragonFly BSD.

* **Target Discovery & Verification CLI:** `--list-targets` prints every canonical supported target triple. `--target=<triple> --print-target-info` prints canonical `key=value` metadata so frontends query ABI/layout facts without duplicating target tables. `--verify-hir`, `--verify-lir`, `--emit-hir`/`--print`, `--emit-lir`, `--dump-layout`, and `--interp` provide verification, inspection, and sanitizer execution.
* **Object & Wasm Emission & Capability Profiles:** `-c -o <out>` emits native ELF/Mach-O/COFF object files or WebAssembly binary modules (`.wasm`, with `-S` emitting WAT) directly in-process (`--direct-obj` enforces in-process emission; `--use-external-as` forces the external assembler; native targets auto-delegate to the system assembler for modules containing `.file`/`.dbg_*` debug info, `.asm`, `naked` procedures, or `--unwind=table`). `--caps=<profile>` accepts comma-separated capability profiles (`default`, `scalar`, `avx2`, `avx512`, `fma`, `bmi2`, `x86-64-v3`, `x86-64-v4`, `rvv`, `rvv256`, `rvv512`, `msa`, `vsx`, `vx`, `lsx`, `notraparith`, `minimal`), and `--unwind=shadow_stack|table` selects the unwinding model (`table` is supported on `aarch64` and `x86_64` native targets and is not supported under `--interp`).
* **Optimization Tiers:** `-O0` (unoptimized lowering/codegen), `-O1` (debug-friendly register promotion and cleanup), `-O2` (full SSA pipeline including `mem2reg`, dominator-scoped GVN, LICM, DSE, DCE, inlining, loop rotation, conservative small loop unrolling, `[fast]` FMA contraction, SLP vectorization, and 128/256/512-bit SIMD loop + reduction auto-vectorization), and `-O3` (aggressive multi-round full loop unrolling up to 24 trips, partial loop unrolling for counted loops, post-unroll vectorization, and extended GVN).

---

## 7. Formal Verification Rules

### 7.1. HIR Verification Invariants

A module is valid HIR if and only if:

1. `.file` IDs and `!id` debug record names are unique; all `.loc` and debug record `file=<fid>` references name declared `.file` IDs; all `!id` debug references resolve to valid `.dbg_*` records of the expected kind (`!dbg` on procedures references `.dbg_proc`; on globals references `.dbg_global`; `.dbg_declare`/`.dbg_value` reference `.dbg_var`; `.dbg_proc` `type` references `.dbg_proc_type`; `.dbg_namespace` `parent` references `.dbg_cu` or `.dbg_namespace`; `scope` references `.dbg_cu`/`.dbg_namespace`/`.dbg_proc`/`.dbg_scope`; `parent`/`scope`/`derived.base`/`inlined_at` chains are acyclic).
2. Every module symbol (`@name`) and basic block label (`lbl` per procedure) is defined **at most once** (an `extern` declaration plus one matching definition of `@name` is permitted when calling convention, parameter types, ABI attributes, return types, and variadic flags match). Procedure parameters and SSA instruction results are uniquely named within a procedure; block parameter names are unique within their block (distinct blocks may reuse the same parameter name, resolved by dominance).
3. `blocks[0]` (entry block) has `param_count == 0` and zero predecessors. Procedure parameters are bound on `.proc`.
4. Every basic block ends with **exactly one terminator**; no terminator appears mid-block. `naked` procedures must be defined (never `extern` or `.sig`), have no HIR `byval`/`retbuf` parameters, and contain only a single `.asm "..."` directive.
5. **Strict Dominance:** In reachable blocks, every use of `%v` is strictly dominated by its definition. (In unreachable blocks, uses must follow same-block definitions and SSA instruction definitions may not form cycles.)
6. **Type & Arity Soundness:** Operand types and result value types match opcode rules (`undef` never has `void` or invalid vector type; no duplicate `: <type>` annotations; casts on immediates carry explicit source type); `br`, `trap_if`, and scalar `select` conditions are strictly `i8`, while vector `select.<V>` conditions are the equal-width integer mask vector; `switch` case values and `.range_s`/`.range_u` ranges fit in `<I>`, satisfy `lo <= hi`, and are disjoint; branch/jump arguments match target block parameters 1-to-1; `ret` operand count and types match procedure return types; `: @Sig` overrides match the callee's calling convention.
7. **Aggregate, Address-Space & ABI Validity:** SSA registers never hold structural types or `va_list`; structural types are acyclic with no `void` fields; `byval`/`retbuf`/`...` and lowered C ABI metadata appear only on `cc "c"` procedures/signatures (and HIR `byval`/`retbuf` may not be mixed with lowered metadata); `retbuf` is parameter 0 of a `void` procedure; `signext`/`zeroext` appear only on `i8`/`i16`/`i32` (and `i8`/`i16` variadic call args) and are mutually exclusive; `inline`/`noinline` are mutually exclusive; `layout` `.at` field ranges fit within declared `size` (verified whenever target is known); `field_ptr` index is in bounds; `addr`, `copy`, `ptr_add`, `field_ptr`, and `elem_ptr` preserve pointer address spaces (cross-space casts require `addrspacecast`, never `bitcast`); storing to `readonly_addrspace` is forbidden; all alignments are non-zero powers of two ($\le 4096$ on `.type`, $\le 2^{28}$ elsewhere).
8. **Flag & Ordering Validity:** Only non-default legal semantic flags appear; no conflicting flags (the only legal multi-flag combination is `[unsafe_s, unsafe_u]` on `add`/`sub`/`mul`); `atomic_*` and `fence` use only legal memory orderings (`fail_ord` is neither `release` nor `acq_rel` and no stronger than `succ_ord`).
9. **Invoke Binding:** `ret` (single-return; `ret.0` also accepted) or `ret.<k>` (multi-return, $0 \le k < \text{arity}$) appear only in `then ok(...)` of `invoke`/`invoke_indirect`; `exn` appears only in `unwind catch(...)` matching a `ptr(0)` block parameter.

### 7.2. LIR Verification Gate (Backend Precondition)

LIR verification requires a concrete target triple. A module is valid LIR if and only if it passes **all HIR invariants**, plus:

1. **Zero HIR Types:** No `.type @Name`, `iptr`, `i128`, `f16`, `array(N, T)`, or `va_list` remains anywhere.
2. **Zero HIR Attributes:** No `byval(...)` or `retbuf(...)` remains.
3. **Zero HIR Instructions & Switch Ranges:** None of `icvt_s`, `icvt_u`, `neg`, `not`, `abs`, `min_s`, `min_u`, `max_s`, `max_u`, `add_sat_s`, `add_sat_u`, `sub_sat_s`, `sub_sat_u`, extended `atomic_rmw.{nand,min_s,min_u,max_s,max_u}`, `field_ptr`, `elem_ptr`, `invoke`, `invoke_indirect`, `resume`, `va_arg`, `va_arg_buf`, `va_copy`, `va_end`, `memcpy`, `memmove`, `memset`, typed `alloca <Type>`, or `switch` `.range_s`/`.range_u` cases remain.
4. **Capability Compliance:** All integer widths $\le \text{max\_int\_bits}$, vector widths $\le \text{max\_simd\_bits}$, multi-value return arity $\le \text{max\_ret\_regs}$ (for `cc "internal"`) or $\le \text{abi\_max\_multi\_ret\_regs}$ (for `cc "c"`), float scalars and float vectors are absent when `!has_hw_fp`, and all disabled optional opcodes/flags (`has_mul_wide`, `has_ovf_ops`, `has_add_carry`, `has_trap_arith`, `has_trap_if`, `has_tailcall`, `has_bitops`, `has_hw_rot`, `has_hw_bitrev`, `has_hw_fabs_fsqrt`, `has_hw_fma`, `has_hw_vec_fma`, `has_hw_round_fp`, `has_hw_fmin_fmax`, `has_switch`) have been legalized.

---

## 8. Formal Reference Grammar (EBNF)

Whitespace (`' '`, `'\t'`, `'\r'`) and `;` line comments separate tokens; blank lines are permitted anywhere and `EOL` denotes either `NEWLINE` or `EOF` on the final line. Tokens written without spaces between them (e.g., `op "." type`, `"ptr" "(" INT ")"`, `"ret" "." INT`) must be lexically attached (no intervening whitespace).

```ebnf
(* --- Module & Top-Level Directives --- *)
module        = [ target_dir ] { file_dir | top_dir } ;
target_dir    = ".target" STRING EOL ;
file_dir      = ".file" INT "," STRING EOL ;

top_dir       = type_dir | sig_dir | data_dir | alias_dir | proc_dir | asm_dir | dbg_dir ;

(* --- Structural Types --- *)
type_dir      = ".type" GLOBAL "," "array" "," INT "," type { "," type_opt } EOL
              | ".type" GLOBAL "," ( "struct" | "packed" | "union" )
                { "," type_opt } EOL
                { ".field" type EOL }
                ".endtype" EOL
              | ".type" GLOBAL "," "layout" "," "size" INT "," "align" INT
                [ "," "memory" ] EOL
                { ".at" INT "," type EOL }
                ".endtype" EOL ;
type_opt      = "align" INT | "memory" ;

type          = scalar_ty | vec_ty | GLOBAL | "array" "(" INT "," type ")" ;
scalar_ty     = "void" | int_ty | fp_ty | ptr_ty | "va_list" ;
int_ty        = "i8" | "i16" | "i32" | "i64" | "i128" | "iptr" ;
fp_ty         = "f16" | "f32" | "f64" ;
ptr_ty        = "ptr" [ "(" INT ")" ] ;
vec_ty        = "v8i8"  | "v4i16"  | "v2i32"  | "v2f32"
              | "v16i8" | "v8i16"  | "v4i32"  | "v2i64" | "v4f32"  | "v2f64"
              | "v32i8" | "v16i16" | "v8i32"  | "v4i64" | "v8f32"  | "v4f64"
              | "v64i8" | "v32i16" | "v16i32" | "v8i64" | "v16f32" | "v8f64" ;

(* --- Signatures & Procedures --- *)
sig_dir       = ".sig" GLOBAL "(" [ sig_params ] ")" ":" ret_spec { "," sig_attr } EOL ;
proc_dir      = ".proc" [ linkage ] GLOBAL "(" [ proc_params ] ")" ":" ret_spec
                { "," proc_attr_or_dbg } EOL
                [ ( asm_dir | { block } ) ".endproc" EOL ] ;
                (* body and .endproc omitted iff linkage is "extern" or "weak" "extern" *)

sig_params    = sig_param { "," sig_param } [ "," "..." ] | "..." ;
sig_param     = [ LOCAL ":" ] param_spec { param_attr } ;
proc_params   = proc_param { "," proc_param } [ "," "..." ] | "..." ;
proc_param    = [ LOCAL ":" ] param_spec { param_attr } ;
                (* LOCAL ":" required on defined .proc, optional on .proc extern *)
param_spec    = type | "byval" "(" type ")" | "retbuf" "(" type ")" ;
param_attr    = "noalias" | "signext" | "zeroext" | lir_abi_attr ;
lir_abi_attr  = "byval_size" INT | "byval_align" INT | "stack_align" INT
              | "force_stack" | "group_words" INT ;

ret_spec      = "void" | type | "(" type "," type { "," type } ")" ;

linkage       = def_linkage | "extern" | "weak" "extern" ;
def_linkage   = "export" | "hidden" | "weak" ;

sig_attr      = "cc" ( "\"internal\"" | "\"c\"" )
              | "nounwind" | "noreturn" | "readonly"
              | "inline" | "noinline" | "returns_twice"
              | "signext" | "zeroext" | "sret_x8" | "sret_rax" ;
proc_attr_or_dbg = sig_attr | "naked" | "section" STRING | dbg_attach ;
dbg_attach    = "!dbg" META_ID ;

(* --- Global Data, Aliases & Assembly --- *)
data_dir      = ( ".rodata" | ".data" | ".tls" ) [ linkage ] GLOBAL
                [ "," type ] { "," data_opt_or_dbg } EOL
                [ { data_item EOL } ".enddata" EOL ] ;
                (* body and .enddata omitted iff linkage is "extern" or "weak" "extern" *)
data_opt_or_dbg = "align" INT | "addrspace" INT | "section" STRING | dbg_attach ;
data_item     = ".bytes" byte_elem { "," byte_elem }
              | ".ascii" STRING { "," STRING }
              | ( ".i8" | ".i16" | ".i32" | ".i64" | ".i128" | ".iptr" ) INT { "," INT }
              | ( ".f16" | ".f32" | ".f64" ) fp_data_elem { "," fp_data_elem }
              | ".ptr" ptr_elem { "," ptr_elem }
              | ".rel32" rel32_elem { "," rel32_elem }
              | ".zero" [ INT ] ;
byte_elem     = STRING | INT ;
fp_data_elem  = float_lit | INT ;
ptr_elem      = "null" | INT | sym_ref ;
rel32_elem    = sym_ref "-" GLOBAL ;
sym_ref       = GLOBAL [ ( "+" | "-" ) INT ] ;

alias_dir     = ".alias" [ def_linkage ] GLOBAL "," GLOBAL EOL ;
asm_dir       = ".asm" STRING EOL ;

(* --- Basic Blocks, Statements & Instructions --- *)
block         = LABEL [ "(" [ block_params ] ")" ] ":" EOL { stmt } terminator ;
block_params  = block_param { "," block_param } ;
block_param   = LOCAL ":" type ;

stmt          = ( loc_dir | dbg_stmt | inst ) EOL ;
loc_dir       = ".loc" INT "," INT "," INT { "," loc_opt } ;
loc_opt       = "scope" META_ID | "inlined_at" META_ID ;
dbg_stmt      = ( ".dbg_declare" | ".dbg_value" ) META_ID "," operand { "," dbg_expr } ;
dbg_expr      = "deref" | "plus_const" INT | "piece" INT "," INT ;

inst          = [ LOCAL { "," LOCAL } "=" ] inst_body ;
inst_body     = "alloca" type [ "," "align" INT ]
              | "alloca" "." "ptr" INT "," "align" INT
              | "alloca_dyn" operand "," "align" INT
              | "stacksave" | "stackrestore" operand
              | "field_ptr" type "," operand "," INT
              | "elem_ptr" type "," operand "," operand
              | "load" "." type operand "," "align" INT { flags }
              | "store" "." type operand "," operand "," "align" INT { flags }
              | ( "memcpy" | "memmove" | "memset" ) operand "," operand "," operand "," "align" INT { flags }
              | "atomic_load" "." type operand "[" mem_order "]"
              | "atomic_store" "." type operand "," operand "[" mem_order "]"
              | "atomic_rmw" "." rmw_op "." type operand "," operand "[" mem_order "]"
              | "atomic_cmpxchg" "." type operand "," operand "," operand "[" mem_order "," mem_order "]"
              | "fence" "[" mem_order "]"
              | "va_arg_buf" type "," operand "," operand
              | "extract" "." vec_ty operand "," INT
              | "insert" "." vec_ty operand "," operand "," INT
              | "shuffle" "." vec_ty operand "," operand "[" INT { "," INT } "]"
              | "call" sym_ref [ ":" GLOBAL ] "(" [ call_args ] ")" { flags }
              | "call_indirect" GLOBAL "," operand "(" [ call_args ] ")" { flags }
              | "trap_if" operand
              | "addr" sym_ref
              | simple_op [ "." type ] [ operand { "," operand } ] { flags } ;

terminator    = switch_term | term_inst EOL ;
switch_term   = "switch" "." int_ty operand "," label_target EOL
                { ( ".case" INT | ( ".range_s" | ".range_u" ) INT "," INT ) "," label_target EOL }
                ".endswitch" EOL ;
term_inst     = "jmp" label_target
              | "br" operand "," label_target "," label_target
              | "ret" [ operand { "," operand } ]
              | "tailcall" sym_ref [ ":" GLOBAL ] "(" [ call_args ] ")" { flags }
              | "tailcall_indirect" GLOBAL "," operand "(" [ call_args ] ")" { flags }
              | "invoke" sym_ref [ ":" GLOBAL ] "(" [ call_args ] ")" "," "then" invoke_target "," "unwind" invoke_target
              | "invoke_indirect" GLOBAL "," operand "(" [ call_args ] ")" "," "then" invoke_target "," "unwind" invoke_target
              | "resume" operand
              | "trap"
              | "unreachable" ;

label_target  = LABEL [ "(" [ operand { "," operand } ] ")" ] ;
invoke_target = LABEL [ "(" [ invoke_arg { "," invoke_arg } ] ")" ] ;
invoke_arg    = "ret" [ "." INT ] | "exn" | operand ;

call_args     = call_arg { "," call_arg } ;
call_arg      = operand { "signext" | "zeroext" | lir_abi_attr } ;

operand       = atom_operand [ ":" ( type | "byval" "(" type ")" ) ] ;
atom_operand  = LOCAL | INT | float_lit | sym_ref | "null" | "undef" [ "." type ] ;
float_lit     = FLOAT | "nan" | "-nan" | "inf" | "-inf" | fp_ty ":" INT ;

flags         = "[" IDENT { "," IDENT } "]" ;
mem_order     = "relaxed" | "acquire" | "release" | "acq_rel" | "seq_cst" ;
rmw_op        = "add" | "sub" | "and" | "or" | "xor" | "xchg"
              | "nand" | "min_s" | "min_u" | "max_s" | "max_u" ;
simple_op     = "const" | "copy" | "add" | "sub" | "mul" | "div_s" | "div_u" | "rem_s" | "rem_u"
              | "neg" | "not" | "abs" | "min_s" | "min_u" | "max_s" | "max_u"
              | "add_sat_s" | "add_sat_u" | "sub_sat_s" | "sub_sat_u"
              | "add_ovf_s" | "add_ovf_u" | "sub_ovf_s" | "sub_ovf_u" | "mul_ovf_s" | "mul_ovf_u"
              | "mul_wide_u" | "mul_wide_s" | "add_carry" | "sub_borrow"
              | "and" | "or" | "xor" | "shl" | "shr" | "sar" | "rotl" | "rotr"
              | "clz" | "ctz" | "popcnt" | "bswap" | "bitrev"
              | "fadd" | "fsub" | "fmul" | "fdiv" | "fneg" | "fabs" | "fmin" | "fmax"
              | "fsqrt" | "fma" | "floor" | "ceil" | "ftrunc" | "round"
              | "cmp_eq" | "cmp_ne" | "cmp_lt_s" | "cmp_lt_u" | "cmp_le_s" | "cmp_le_u"
              | "cmp_gt_s" | "cmp_gt_u" | "cmp_ge_s" | "cmp_ge_u"
              | "fcmp_oeq" | "fcmp_one" | "fcmp_olt" | "fcmp_ole" | "fcmp_ogt" | "fcmp_oge"
              | "fcmp_ueq" | "fcmp_une" | "fcmp_ult" | "fcmp_ule" | "fcmp_ugt" | "fcmp_uge"
              | "select" | "zext" | "sext" | "trunc" | "icvt_s" | "icvt_u"
              | "fptosi" | "fptoui" | "sitofp" | "uitofp" | "fpext" | "fptrunc"
              | "bitcast" | "ptrtoint" | "inttoptr" | "addrspacecast" | "splat" | "ptr_add"
              | "va_start" | "va_arg" | "va_copy" | "va_end" ;

(* --- Debug Metadata Directives --- *)
dbg_dir       = dbg_flat_dir
              | ".dbg_composite" META_ID { "," kv_pair } EOL
                { ".dbg_member" kv_pair { "," kv_pair } EOL }
                ".enddbg" EOL
              | ".dbg_enum" META_ID { "," kv_pair } EOL
                { ".dbg_variant" kv_pair { "," kv_pair } EOL }
                ".enddbg" EOL ;
dbg_flat_dir  = ( ".dbg_cu" | ".dbg_namespace" | ".dbg_proc" | ".dbg_scope" | ".dbg_loc"
                | ".dbg_base" | ".dbg_derived" | ".dbg_array" | ".dbg_subrange"
                | ".dbg_proc_type" | ".dbg_global" | ".dbg_var" )
                META_ID { "," kv_pair } EOL ;
kv_pair       = IDENT "=" kv_val ;
kv_val        = STRING | INT | META_ID | IDENT | "(" [ META_ID { "," META_ID } ] ")" ;

(* --- Lexical Terminals --- *)
IDENT         = /[A-Za-z_][A-Za-z0-9_]*/ ;
LABEL         = IDENT ;
LOCAL         = "%" ( IDENT | /[0-9]+/ ) ;
GLOBAL        = "@" ( IDENT | STRING | "raw" STRING ) ;
META_ID       = "!" /[A-Za-z0-9_]+/ ;
INT           = [ "-" ] ( /[0-9]+/ | /0[xX][0-9A-Fa-f]+/ | /0[bB][01]+/ ) ;
FLOAT         = [ "-" ] ( /[0-9]+\.[0-9]+([eE][+-]?[0-9]+)?/ | /[0-9]+[eE][+-]?[0-9]+/
                        | /0[xX][0-9A-Fa-f]+(\.[0-9A-Fa-f]*)?[pP][+-]?[0-9]+/ ) ;
STRING        = '"' { /[^"\\\r\n]/ | /\\[nrt\\"0]/ | /\\x[0-9A-Fa-f]{2}/ } '"' ;
```

---

## 9. End-to-End Progressive Lowering Examples

### Example 1: Symmetric C ABI (`byval` + `retbuf`) → LIR

**Frontend Output (HIR):**

```asm
.target "x86_64-unknown-linux-gnu"
.file 0, "src/rect.c"

.type @Rect, struct
    .field i32
    .field i32
.endtype

.proc export @grow_rect (%out: retbuf(@Rect), %r: byval(@Rect), %delta: i32) : void, cc "c", nounwind
entry:
    .loc 0, 10, 5
    %w_ptr = field_ptr @Rect, %r, 0
    %h_ptr = field_ptr @Rect, %r, 1
    %w     = load.i32 %w_ptr, align 4
    %h     = load.i32 %h_ptr, align 4

    %nw, %ovf1 = add_ovf_s.i32 %w, %delta
    %nh, %ovf2 = add_ovf_s.i32 %h, %delta
    %any_ovf   = or.i8 %ovf1, %ovf2
    trap_if %any_ovf

    .loc 0, 14, 5
    %ow = field_ptr @Rect, %out, 0
    %oh = field_ptr @Rect, %out, 1
    store.i32 %nw, %ow, align 4
    store.i32 %nh, %oh, align 4
    ret
.endproc
```

**Backend Input (LIR on x86-64 SysV — 8-byte `@Rect` packed into `i64`):**

```asm
.target "x86_64-unknown-linux-gnu"
.file 0, "src/rect.c"

.proc export @grow_rect (%r_packed: i64, %delta: i32) : i64, cc "c", nounwind
entry:
    .loc 0, 10, 5
    %w    = trunc.i32 %r_packed
    %r_hi = shr.i64 %r_packed, 32
    %h    = trunc.i32 %r_hi

    %nw, %ovf1 = add_ovf_s.i32 %w, %delta
    %nh, %ovf2 = add_ovf_s.i32 %h, %delta
    %any_ovf   = or.i8 %ovf1, %ovf2
    trap_if %any_ovf

    .loc 0, 14, 5
    %lo  = zext.i64 %nw
    %hi0 = zext.i64 %nh
    %hi  = shl.i64 %hi0, 32
    %res = or.i64 %lo, %hi
    ret %res
.endproc
```

### Example 2: Target-Portable Multi-Value Return with `iptr` & `switch` Ranges

```asm
.proc @classify_and_advance (%p: ptr, %i: iptr) : (i32, iptr), cc "internal", nounwind
entry:
    %cp = ptr_add.iptr %p, %i [inbounds]
    %ch = load.i8 %cp, align 1
    %ni = add.iptr %i, 1 [unsafe_u]
    switch.i8 %ch, other(%ni)
        .range_u 48, 57,  digit(%ni)
        .range_u 65, 90,  alpha(%ni)
        .range_u 97, 122, alpha(%ni)
    .endswitch
digit (%n: iptr):
    ret 1, %n
alpha (%n: iptr):
    ret 2, %n
other (%n: iptr):
    ret 0, %n
.endproc
```
