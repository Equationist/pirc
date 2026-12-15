# Portable Intermediate Representation (PIR) — Master Specification

**Version:** 1.0.0  
**Companion Specifications:** [`docs/PAL.md`](./PAL.md) (Optional Platform Abstraction Layer `__pir_os_*`), [`docs/PML.md`](./PML.md) (Declarative PML Specification), [`docs/PML_TUTORIAL.md`](./PML_TUTORIAL.md) (Pascal-S Tutorial)

---

## 1. Architectural Philosophy & Machine Model

PIR is an opinionated, two-tiered Intermediate Representation stored in a single human-readable, assembly-styled text format. It sits in the pragmatic middle ground between raw CPU assembly and monolithic compiler frameworks like LLVM:

* **Frontend-friendly:** Frontends emit portable **High-Level IR (HIR)** with auto-laid-out or explicit-offset structural layouts, symmetric platform C ABI support, varargs, `iptr`, `i128`, `f16`, fixed-width SIMD, multi-value `cc "internal"` returns, and structured unwinding—without encoding target-specific calling conventions or register allocation.
* **Backend-friendly:** Backends consume strictly lowered **Low-Level IR (LIR)** consisting only of flat memory offsets, scalar/vector machine registers, simple control flow, and explicit capability-checked primitives.
* **Middle-end optimizable:** A small, clean middle-end reaches high performance using standard SSA passes (early pre-ABI inlining, `mem2reg`, GVN, LICM, DSE, DCE, loop vectorization, linear-scan register allocation) enabled by explicit overflow semantics, `inbounds` pointers, `noalias`, `readonly`, `nounwind`, and `undef`.

### 1.1. Target Machine Assumptions

PIR targets architectures satisfying:

1. **8-bit bytes** (`1 byte = 8 bits`) and byte-addressed memory (with optional numbered address spaces `addrspace N` / `ptr(N)` for Harvard/segmented memory such as AVR Flash or `%fs`/`%gs`; default address space `0` is flat RAM).
2. **Power-of-two pointer widths:** `16`-bit (e.g., AVR, MSP430, PIC18, PIC16, 8051), `32`-bit, or `64`-bit pointers (declared by the target triple).
3. **Two's-complement signed integers** in power-of-two widths (`i8`, `i16`, `i32`, `i64`, plus `iptr` and `i128` in HIR).
4. **IEEE 754 binary floating-point** (`f16` binary16, `f32` binary32, `f64` binary64). 80-bit x87 `long double` is intentionally omitted.
5. **Uniform byte order:** strictly little-endian or big-endian per target triple (no mixed-endian).

### 1.2. Two-Tier Progressive Pipeline

Both HIR and LIR share one parser and AST, separated by strict verification gates:

1. **Frontend** emits HIR text (single-pass friendly; declarations may appear in any order).
2. **HIR Verifier** validates syntax, types, dominance, and ABI invariants.
3. **Middle-End** runs early pre-ABI HIR optimizations, target-specific lowering/legalization passes, and target-independent LIR optimizations.
4. **LIR Verifier** rejects any remaining HIR-only types, attributes, or instructions and enforces the target's `PirBackendCaps`.
5. **Backend** emits target assembly (`.s`) or native object/Wasm files (`.o`/`.wasm`).

### 1.3. Explicit Non-Goals (Core v1.0)

The following remain intentionally excluded from core PIR v1.0:

* Garbage collection safepoints, statepoints, or managed object models.
* GCC-style constraint-string inline assembly inside SSA blocks (PIR provides optimizer-safe module-level `.asm` and `naked` procedures instead; see §4.4).
* Arbitrary non-power-of-two SSA integer widths (`i1`, `i7`, `i24`, `i37`) and language bitfields (frontends normalize with shifts/masks; source-level bitfield debug layouts are supported in §5.12).
* Scalable/predicated vector architectures (ARM SVE, RISC-V RVV) and GPU-specific execution models.

---

## 2. Lexical Structure & Formatting

### 2.1. Module Header & Portability

A `.pir` file may begin with an optional `.target` triple. When omitted (or set to `"generic"`), the target triple must be supplied via the compiler CLI (`--target=<triple>`). Optional `.file` directives register source paths for debug line tables:

```asm
.target "x86_64-unknown-linux-gnu"
.file 0, "src/main.c"
.file 1, "src/math.c"
```

Top-level directives (`.type`, `.sig`, `.rodata`, `.data`, `.tls`, `.alias`, `.proc`, `.asm`, `.dbg_*`) may appear in **any order**; forward references are resolved across the module. A matching `extern` declaration and definition of the same `@sym` may coexist in the same module (the definition wins if signatures/types and linkage are compatible).

### 2.2. Sigils, Directives & Identifiers

Namespaces are lexically distinct to keep lexing and parsing simple and lookahead-minimal:

* `.` — Assembler and structural directives (`.target`, `.file`, `.type`, `.endtype`, `.sig`, `.rodata`, `.data`, `.tls`, `.enddata`, `.alias`, `.proc`, `.endproc`, `.asm`, `.loc`, `.case`, `.range_s`, `.range_u`, `.endswitch`, `.dbg_*`, `.enddbg`). Also used in attached opcode type suffixes (`add.i32`) and `invoke` multi-return selectors (`ret.0`).
* `%` — Local SSA values / virtual registers (`%tmp`, `%x_1`, `%0`).
* `@` — Module-level symbols: procedures, globals, aliases, structural types, and signatures (`@main`, `@Point`).
* `!` — Debug and tooling metadata handles (`!cu0`, `!t_i32`, `!v_x`, `!dbg`).
* **Labels (Bare Identifiers):** Basic block labels (`entry`, `loop_body`, `L0`, `done`). Defined at line start with a trailing `:` (optionally preceded by block parameters `loop (%i: i32):`). Because no instruction starts with `IDENT ":"` or `IDENT "("`, bare labels require only 1 token of lookahead and never collide with opcodes or directives.
* **Barewords** — Opcodes, built-in types, linkage/parameter/procedure attributes, and instruction flags (`add`, `i32`, `export`, `nounwind`, `trap_s`).

**Identifier Grammar:**

* Standard identifiers match `[A-Za-z_][A-Za-z0-9_]*`.
* Locals (`%`) may also be pure non-negative integers (`%0`, `%1`, `%42`).
* Global symbols (`@`) may be double-quoted for mangled or non-ASCII names (e.g., `@"_ZN4core3ops3Add3addE"`).
* **Verbatim / Raw Linker Symbols:** `@raw"..."` emits the exact linker symbol verbatim without target symbol prefixing (e.g., bypasses Mach-O's automatic leading `_`).

### 2.3. Delimiters & Comments

* **Comments:** `;` starts a line comment extending to the newline.
* **Statement Termination:** Every directive and instruction terminates at a **newline**. Semicolons are strictly comments and never terminate statements.
* **Operands & Clauses:** Separated by commas (`,`).
* **Grouping:** Parentheses `(...)` group parameter lists, multi-value return tuples, call/branch argument lists, and parameterized type modifiers (`ptr(N)`, `array(N, T)`, `byval(@T)`, `retbuf(@T)`). Brackets `[...]` are reserved exclusively for instruction semantic flags (`[trap_s]`, `[volatile]`, `[seq_cst]`) and `shuffle` masks (`[0, 4, 1, 5]`).
* **No Braces:** Curly braces (`{`, `}`) and angle brackets (`<`, `>`) do not exist in the grammar. Block-structured declarations are delimited by matched `.directive` / `.end...` pairs.

### 2.4. Literals & Inline Immediates

Inline literals and `undef` may appear **uniformly in any scalar operand position** (LHS or RHS of arithmetic/bitwise/shift/comparison ops, `copy`, `select`, `store`, `atomic_store`, `atomic_rmw`, `ret`, branch arguments) whenever the opcode or signature determines the type.

* **Typed Immediates & Variadic Operands:** In variadic call positions after `...`, literals and `byval` aggregates carry explicit annotations (`42: i32`, `%pt: byval(@Point)`), and variadic `i8`/`i16` operands may carry `signext` or `zeroext` (`%c: i8 signext`, `42: i8 zeroext`) so `lower/cabi` applies C default integer promotion accurately. Cast instructions (`sext`, `zext`, `trunc`, `icvt_s`, `icvt_u`, `sitofp`, `uitofp`, `fptosi`, `fptoui`, `fpext`, `fptrunc`, `inttoptr`, `bitcast`) also accept typed immediate operands (`sext.i64 42: i32`, `sitofp.f64 -5: i32`). Duplicate explicit type annotations on an operand are invalid.
* **Integers:** Decimal (`42`, `-1`), hexadecimal (`0x2A`, `-0x10`), binary (`0b1010`).
* **Floats:**
  * Decimal with fractional or exponent part (`3.14`, `1.0`, `1e-5`), hexadecimal floats (`0x1.8p+1`), and special values (`nan`, `inf`, `-inf`). `f16` literals convert directly from IEEE 754 `f64` bit patterns to avoid double-rounding through `f32`.
  * **Lossless Bit-Pattern Literals:** `f16:0xHHHH`, `f32:0xHHHHHHHH`, `f64:0xHHHHHHHHHHHHHHHH` encode exact IEEE 754 bit patterns (preserving NaN payloads, negative zero, and subnormals without rounding).
* **Null Pointer:** `null` or `0` in any `ptr` / `ptr(N)` operand position.
* **Undefined Value:** `undef` (or explicitly typed `undef.<T>`, e.g., `undef.i32` in variadic positions) represents an arbitrary bit pattern of the expected scalar/vector type; `undef` may never have `void` type.
* **Strings (in `.rodata` / `.data` / `.tls` / `.asm`):** Double-quoted UTF-8 bytes supporting standard escapes (`\n`, `\r`, `\t`, `\\`, `\"`, `\0`, `\xNN`).

---

## 3. Type System

**Strictly Scalar/Vector SSA Rule:** SSA values (`%reg`) may only hold **Core Machine Types**, **`iptr` / `i128` (HIR)**, **`f16`**, or **Fixed-Width Vector Types**. Aggregate types (structs, layouts, unions, arrays, `va_list`) live in memory and cross C ABI boundaries via `byval` and `retbuf`.

### 3.1. Core Machine Types (HIR & LIR)

| Type | Description |
| :--- | :--- |
| `i8`, `i16`, `i32`, `i64` | Two's-complement integers (8, 16, 32, 64 bits). |
| `f16`, `f32`, `f64` | IEEE 754 binary16, binary32, and binary64 floats (`f16` legalized via `f32` when unsupported by hardware). |
| `ptr` / `ptr(N)` | Opaque untyped memory address (`16`, `32`, or `64` bits per `.target`). `ptr` is shorthand for `ptr(0)` (default flat RAM); `ptr(N)` denotes target address space `N` (e.g., `ptr(1)` for AVR Flash / PROGMEM). |
| `void` | Absence of value (valid **only** as a procedure/signature return type). |

### 3.2. Extended Scalar Types (HIR Only)

* `iptr` — Target pointer-width integer (`i16` on 16-bit targets, `i32` on 32-bit targets, `i64` on 64-bit targets). Preserved in HIR for portable round-tripping and resolved at pass 0 of lowering.
* `i128` — 128-bit integer. Legalized by the middle-end into `i64` pairs (and narrower words on 32/16-bit targets) while preserving target C ABI alignment and register pairing rules.

### 3.3. Fixed-Width Vector Types (HIR; Capability-Gated in LIR)

Power-of-two lane counts totaling 64, 128, 256, or 512 bits for integer and `f32`/`f64` lanes:

| Total Width | Legal Vector Types | Typical Hardware Baseline |
| :--- | :--- | :--- |
| **64-bit** | `v8i8`, `v4i16`, `v2i32`, `v2f32` | Sub-register / NEON 64-bit |
| **128-bit** | `v16i8`, `v8i16`, `v4i32`, `v2i64`, `v4f32`, `v2f64` | x86-64 SSE2, ARM64 NEON, RV64 RVV, PPC64 VSX, LoongArch64 LSX, MIPS64 MSA, s390x VX, WASM `v128` |
| **256-bit** | `v32i8`, `v16i16`, `v8i32`, `v4i64`, `v8f32`, `v4f64` | x86-64 AVX2, RV64 RVV `Zvl256b` |
| **512-bit** | `v64i8`, `v32i16`, `v16i32`, `v8i64`, `v16f32`, `v8f64` | x86-64 AVX-512, RV64 RVV `Zvl512b` |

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

* **Auto-Laid-Out Struct:** Sequential fields laid out using the target's C alignment and padding rules. Optional `, align <n>` enforces a minimum alignment override; optional `, memory` forces memory-class passing in C ABI (e.g., C `_Atomic`/FAM or C++ non-trivially-copyable types).
* **Packed Struct:** Zero padding between fields; default alignment is `1`.
* **Union:** All fields start at offset `0`; alignment is $\max(\text{field alignments}, \text{min\_align})$; size is $\max(\text{field sizes})$ rounded up to alignment.
* **Explicit-Offset Layout:** Declares exact total byte size `<S>`, alignment `<A>` (non-zero power of two), and explicit byte offsets via `.at <off>, <T>`. Unreferenced bytes act as padding. Field offsets may overlap (unions) or leave arbitrary gaps; every field `[off, off + sizeof(T))` must lie within `[0, S)`.
* **Zero-Sized Types (ZSTs):** Empty `.type @Empty, struct` / `layout, size 0, align 1` and `array(0, T)` have byte size `0`. `alloca @Empty` / `alloca.ptr 0, align <n>` returns a valid non-null aligned address; 0-byte `memcpy`/`memmove`/`memset` are no-ops; 0-byte `byval(@Empty)` and `retbuf(@Empty)` pass/return zero ABI arguments.
* **Procedure Signature (`.sig`, retained in flattened machine-type form in LIR):**
  ```asm
  .sig @Callback  (ptr, i32) : void, cc "c"
  .sig @DivModSig (i64, i64) : (i64, i64)
  .sig @PrintfSig (ptr, ...) : i32, cc "c"
  ```
* **Varargs State:** `va_list` — Opaque built-in aggregate representing the target platform's C `va_list`.

---

## 4. Module Declarations, Linkage, ABI & Assembly

Every top-level module declaration starts with a `.` directive at column 0.

### 4.1. Linkage, Visibility & Section Modifiers

Symbols (globals, aliases, and procedures) default to **module-private** linkage unless followed by:

* `export` — Public external linkage; visible to the linker and preserved by DCE.
* `hidden` — Exported across translation units within a DSO/binary, with hidden ELF/Mach-O/COFF dynamic visibility.
* `weak` — Weak/linkonce linkage; the linker deduplicates identical definitions across translation units.
* `extern` — Forward declaration of an external symbol (single-line; no body or `.enddata`/`.endproc`).
* `weak extern` — Weak external reference; resolves to `null` if undefined at link time.

Any global or procedure definition may specify a custom linker section via `, section "<name>"`, and globals may specify `, addrspace <N>`.

### 4.2. Global Data (`.rodata`, `.data`, `.tls`) & Aliases (`.alias`)

Data definitions emit flat assembler items (`.bytes`, `.ascii`, `.i8`, `.i16`, `.i32`, `.i64`, `.iptr`, `.f16`, `.f32`, `.f64`, `.ptr`, `.rel32`, `.zero`) terminated by `.enddata`. Any item directive may take one or more comma-separated values of that kind.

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
  * `signext` / `zeroext` *(on `i8`, `i16`, or `i32` params and procedure/sig return type; also allowed on variadic `i8`/`i16` call arguments)*: **Target-agnostic in HIR** — frontends may unconditionally annotate `signext`/`zeroext` on any `i8`/`i16`/`i32` `cc "c"` parameter or return regardless of target; `lower/cabi` retains them where required by the target C ABI (e.g., Darwin ARM64 sub-word, RV64/MIPS64/PPC64/s390x/SPARC64) and strips them elsewhere.
  * `noalias` *(on `ptr` params)*: Memory reachable via this pointer does not alias other pointers accessed during the call.
* **Procedure Attributes:**
  * `nounwind`: Procedure will never unwind/throw an exception (enables downgrading `invoke` to `call`).
  * `noreturn`: Procedure never returns control to its caller (enables dead-code elimination after call).
  * `readonly`: Procedure does not mutate observable memory (enables LICM/DCE/GVN across calls).
  * `inline` / `noinline`: Inlining heuristics hint / prohibition.
  * `returns_twice`: Procedure may return more than once (e.g., `setjmp`, `vfork`); suppresses unsafe SSA/register-live-across-call optimizations.
  * `naked`: Procedure body contains a single `.asm "..."` directive with zero compiler-generated prologue, epilogue, or register allocation.
  * `signext` / `zeroext`: Return-value extension attribute for `i8`/`i16`/`i32` returns.
  * `section "<name>"`: Custom linker section.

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
| **Int Add / Sub / Mul** | `add`, `sub`, `mul` | Two's-complement wrap | `[trap_s]`, `[trap_u]`, `[unsafe_s]`, `[unsafe_u]` |
| **Int Div / Rem** | `div_s`, `div_u`, `rem_s`, `rem_u` | Traps on `/0` and `INT_MIN / -1` | `[wrap]` (`INT_MIN / -1` wraps; `/0` traps; signed only), `[unsafe]` |
| **Bitwise Shifts** | `shl`, `shr`, `sar` | Shift amount mod bit-width | `[trap]` (traps if shift $\ge$ width), `[unsafe]` |
| **Zero-Count Bitops** | `clz`, `ctz` | Returns bit-width on input `0` | `[nonzero]` (UB if input is `0`) |
| **Floating Point** | `fadd`, `fsub`, `fmul`, `fdiv`, `fma`, `fsqrt` | Strict IEEE 754 (round-to-nearest-even) | `[fast]` (no NaN/Inf, reassociation & contraction permitted) |
| **Float-to-Int Cast** | `fptosi`, `fptoui` | Saturates out-of-range; `NaN` → `0` | `[trap]`, `[unsafe]` |
| **Pointer Math** | `ptr_add` | Modular address arithmetic | `[inbounds]` |
| **Memory Access** | `load`, `store`, `memcpy`, `memmove`, `memset` | Non-volatile, aligned per `align` | `[volatile]` (no reordering or elision; for MMIO / Ada `Volatile`) |
| **Calls** | `call`, `call_indirect`, `tailcall`, `tailcall_indirect` | Inherits callee `nounwind` | `[nounwind]` (call-site override) |

### 5.2. Constants, Copies, Addresses & Conversions

* `%r = const.<T> <literal>` — Materializes a literal constant of type `<T>` into a register.
* `%r = copy.<T> %val` — First-class SSA value copy for any scalar/vector type `<T>` (preserves `ptr(N)` address space).
* `%p = addr @sym` — Produces the `ptr` (or `ptr(N)` matching `@sym`'s address space) address of a global, `.rodata`, `.data`, `.tls`, `.alias`, or `.proc`.
* `%r = zext.<dst_int> %val` / `%r = sext.<dst_int> %val` — Zero-extend or sign-extend integer (or integer vector; destination width strictly wider than source width).
* `%r = trunc.<dst_int> %val` — Truncates integer (or integer vector; destination width strictly narrower than source width).
* `%r = icvt_s.<dst_int> %val` / `%r = icvt_u.<dst_int> %val` *(HIR only)* — Portable signed/unsigned integer width conversion (extends if narrower, copies if equal width, truncates if wider); lowered to `sext`/`zext`, `copy`, or `trunc` once `iptr` resolves.
* `%r = fpext.<dst_fp> %val` / `%r = fptrunc.<dst_fp> %val` — Widens (`f16`→`f32`→`f64`) or narrows (`f64`→`f32`→`f16`) floats (scalar or equal-lane vector).
* `%r = fptosi.<dst_int> %val [trap | unsafe]` / `%r = fptoui.<dst_int> %val [trap | unsafe]` — Float to signed/unsigned integer (saturating by default).
* `%r = sitofp.<dst_fp> %val` / `%r = uitofp.<dst_fp> %val` — Signed/unsigned integer to float.
* `%r = ptrtoint.<dst_int> %ptr` / `%r = inttoptr.ptr[(N)] %int` — Converts between `ptr[(N)]` and integer types.
* `%p2 = addrspacecast.ptr(N) %p1` — Converts pointer between address spaces.
* `%r = bitcast.<dst_T> %val` — Zero-cost bitwise reinterpretation between equal-bit-width scalar or vector types.

*(All cast instructions accept typed immediate operands such as `sext.i64 42: i32` or `sitofp.f64 -5: i32`.)*

### 5.3. Integer Arithmetic, Bitwise, Bit-Manipulation & Saturating Ops

Supported on integer types (`i8`..`i64`, `iptr`/`i128` in HIR, and integer vectors lane-wise):

* **Arithmetic:** `add.<T>`, `sub.<T>`, `mul.<T>`, `div_s.<T>`, `div_u.<T>`, `rem_s.<T>`, `rem_u.<T>`
* **Unary, Min/Max & Saturating *(HIR only; lowered before LIR)*:** `neg.<T> %a` (wrapping negation), `not.<T> %a` (bitwise invert), `abs.<T> %a` (wrapping abs; `INT_MIN` wraps to `INT_MIN`), `min_s.<T>`, `min_u.<T>`, `max_s.<T>`, `max_u.<T>`, `add_sat_s.<T>`, `add_sat_u.<T>`, `sub_sat_s.<T>`, `sub_sat_u.<T>`.
* **Bitwise & Shifts:** `and.<T>`, `or.<T>`, `xor.<T>`, `shl.<T>`, `shr.<T>`, `sar.<T>`
* **Rotates & Bit-Manipulation (capability-gated in LIR):**
  * `%r = rotl.<T> %a, %amt` / `%r = rotr.<T> %a, %amt` (rotate amount modulo bit-width)
  * `%r = clz.<T> %a [nonzero]` — Count leading zeros.
  * `%r = ctz.<T> %a [nonzero]` — Count trailing zeros.
  * `%r = popcnt.<T> %a` — Count set bits.
  * `%r = bswap.<T> %a` — Reverse byte order (`i16`, `i32`, `i64`, `i128`, and matching vectors).
  * `%r = bitrev.<T> %a` — Reverse bit order.

### 5.4. Checked Overflow & Widening Arithmetic (Multi-Result)

* `%res, %ovf = add_ovf_s.<I> %a, %b` / `add_ovf_u.<I>` — Wrapped result `<I>` and overflow flag `i8` (`0`/`1`).
* `%res, %ovf = sub_ovf_s.<I> %a, %b` / `sub_ovf_u.<I>`
* `%res, %ovf = mul_ovf_s.<I> %a, %b` / `mul_ovf_u.<I>`
* `%sum, %cout = add_carry.<I> %a, %b, %cin_i8`
* `%dif, %bout = sub_borrow.<I> %a, %b, %bin_i8`
* `%lo, %hi = mul_wide_u.<I> %a, %b` / `mul_wide_s.<I>`

### 5.5. Floating-Point Arithmetic & IEEE 754 Primitives

Supported on `f16`, `f32`, `f64`, and float vectors (capability-gated / legalized to `libm` when hardware lacks native support):

* `fadd.<F> %a, %b [fast]`, `fsub.<F> %a, %b [fast]`, `fmul.<F> %a, %b [fast]`, `fdiv.<F> %a, %b [fast]`
* `fneg.<F> %a` — Exact IEEE 754 sign-bit flip.
* `fabs.<F> %a` — Exact IEEE 754 sign-bit clear.
* `fsqrt.<F> %a [fast]` — IEEE 754 square root.
* `fma.<F> %a, %b, %c [fast]` — Single-rounding fused multiply-add (`a * b + c`).
* `fmin.<F> %a, %b`, `fmax.<F> %a, %b` — IEEE 754 `minNum`/`maxNum` (if one operand is NaN, returns the other).
* `floor.<F> %a`, `ceil.<F> %a`, `ftrunc.<F> %a`, `round.<F> %a` — IEEE 754 rounding (`ftrunc` = toward zero; `round` = ties away from zero, matching C `round`/`roundf`).

*(Transcendental functions `sin`, `cos`, `exp`, `log`, `pow`, `fmod`, etc. remain normal `extern` `libm` calls.)*

### 5.6. Comparisons & Selection

* **Integer Comparisons:** `cmp_eq`, `cmp_ne`, `cmp_lt_s`, `cmp_lt_u`, `cmp_le_s`, `cmp_le_u`, `cmp_gt_s`, `cmp_gt_u`, `cmp_ge_s`, `cmp_ge_u`.
* **Pointer Comparisons:** `cmp_eq.ptr`, `cmp_ne.ptr`, `cmp_lt_u.ptr`, `cmp_le_u.ptr`, `cmp_gt_u.ptr`, `cmp_ge_u.ptr` (matching address spaces).
* **Float Comparisons:** Ordered (`fcmp_oeq`, `fcmp_one`, `fcmp_olt`, `fcmp_ole`, `fcmp_ogt`, `fcmp_oge`) and Unordered (`fcmp_ueq`, `fcmp_une`, `fcmp_ult`, `fcmp_ule`, `fcmp_ugt`, `fcmp_uge`).
* **Result Type:** Scalar comparisons return `i8` (`0`/`1`); vector comparisons return an equal-width integer mask vector (`0` or `-1` per lane).
* **Selection:** `%r = select.<T> %cond, %t_val, %f_val`.

### 5.7. Fixed-Width Vector Operations

* `%v = splat.<V> %scalar`
* `%s = extract.<V> %v, <const_lane>`
* `%v2 = insert.<V> %v, %scalar, <const_lane>`
* `%v3 = shuffle.<V> %v1, %v2 [<idx_0>, <idx_1>, ...]`

*(Vector operands to `extract`, `insert`, and `shuffle` may be `undef` / `undef.<V>` typed from `<V>`. At `-O2`, `pirc` auto-vectorizes eligible scalar loops including integer and floating-point reductions up to `target.caps.max_simd_bits`.)*

### 5.8. Memory, Stack & Pointer Operations

* `%p = alloca <Type> [, align <n>]` *(HIR)* — Fixed stack allocation for any type (including ZSTs and `va_list`).
* `%p = alloca.ptr <bytes>, align <n>` *(HIR & LIR)* — Raw-byte fixed stack allocation (`<bytes> >= 0`; alignments exceeding native stack alignment are legalized automatically by `pirc`).
* `%p = alloca_dyn %bytes, align <n>` — Dynamic stack allocation (supports arbitrary power-of-two alignments).
* `%sp = stacksave` / `stackrestore %sp` — Saves/restores stack pointer for `alloca_dyn` reclamation.
* `%p = field_ptr @AggType, %base, <const_idx>` *(HIR only)* — Byte address of field `<const_idx>` in a struct, packed struct, layout, or union.
* `%p = elem_ptr <ElemType>, %base, %idx` *(HIR only)* — `%base + %idx * sizeof(<ElemType>)`.
* `%p = ptr_add.<I> %base, %offset [inbounds]` *(HIR & LIR)* — Byte-level pointer offset (`<I>` is `i16`/`i32`/`i64`/`iptr` matching target pointer width; preserves `%base`'s address space).
* `%v = load.<T> %ptr, align <n> [volatile]`
* `store.<T> %val, %ptr, align <n> [volatile]`
* **Memory Intrinsics *(HIR only)*:**
  * `memcpy %dst, %src, %len, align <n> [volatile]`
  * `memmove %dst, %src, %len, align <n> [volatile]`
  * `memset %dst, %byte_i8, %len, align <n> [volatile]`

### 5.9. Control Flow, Block Arguments, Calls, Traps & Exceptions

PIR uses **Block Arguments** exclusively (no `phi` nodes):

```asm
loop (%i: i32, %acc: f32):
```

**Non-Terminator Trap Check:**

* `trap_if %cond_i8` — If `%cond_i8 != 0`, executes `trap`; otherwise continues to the next instruction without splitting the basic block.

**Non-Terminator Calls:**

* `[%r0, ... =] call @fn [: @Sig] (%args...) [nounwind]`
* `[%r0, ... =] call_indirect @Sig, %fn_ptr(%args...) [nounwind]`
* Optional `: @Sig` allows calling `@fn` directly with an alternate compatible signature (e.g., K&R C / Ada `pragma INTERFACE`) without taking its address.

**Terminators** (every basic block ends with exactly one):

* `jmp target(%args...)`
* `br %cond_i8, true_blk(%args...), false_blk(%args...)`
* `switch.<I> %val, default_blk(%args...)` followed by zero or more `.case <c>, blk(%args...)`, `.range_s <lo>, <hi>, blk(%args...)` (signed two's-complement inclusive range), or `.range_u <lo>, <hi>, blk(%args...)` (unsigned inclusive range), terminated by `.endswitch`. All case values and ranges must be disjoint.
* `ret` / `ret %v0, %v1, ...` — Returns zero, one, or multiple values matching the procedure's return signature.
* `tailcall @fn [: @Sig] (%args...) [nounwind]` / `tailcall_indirect @Sig, %fn_ptr(%args...) [nounwind]` — Guaranteed tail call for `cc "internal"` procedures with matching return signature and register-only (or matching-size) arguments.
* `trap` — Defined immediate runtime abort; never removed if reachable.
* `unreachable` — Asserts execution cannot reach this point (UB if reached).
* `invoke @fn [: @Sig] (%args...), then ok(%args...), unwind catch(%args...)` *(HIR only)*
* `invoke_indirect @Sig, %fn_ptr(%args...), then ok(%args...), unwind catch(%args...)` *(HIR only)*
* `resume %exn_ptr` *(HIR only)* — Continues unwinding `%exn_ptr: ptr` to the caller frame.

> **Invoke Result & Exception Binding:** `ret` (for single-return callees) or `ret.0`, `ret.1`, ... (for multi-return callees) may appear in `then ok(...)` arguments; `exn` may appear in `unwind catch(...)` arguments.

### 5.10. Variadic Arguments (HIR; `va_start` in LIR)

`va_start` is only valid in `cc "c"` procedures ending in `...`. `va_arg`/`va_arg_buf`/`va_copy`/`va_end` operate on any `va_list` pointer:

* `va_start %ap_ptr`
* `%val = va_arg.<T> %ap_ptr` *(HIR only)*
* `va_arg_buf @Type, %dst_ptr, %ap_ptr` *(HIR only)*
* `va_copy %dst_ap, %src_ap` *(HIR only)*
* `va_end %ap_ptr` *(HIR only)*

### 5.11. Atomics & Memory Model

Valid on `i8`, `i16`, `i32`, `i64`, `i128` (legalized via HW 16-byte CAS or `__pir_atomic_*_16`), and `ptr` (for `atomic_load`, `atomic_store`, `atomic_rmw.xchg`, `atomic_cmpxchg`). Pointers must be naturally aligned to `sizeof(<T>)`. Orderings: `[relaxed]`, `[acquire]`, `[release]`, `[acq_rel]`, `[seq_cst]`.

* `%val = atomic_load.<T> %ptr [ord]` (`relaxed`, `acquire`, `seq_cst`)
* `atomic_store.<T> %val, %ptr [ord]` (`relaxed`, `release`, `seq_cst`)
* `%old = atomic_rmw.<op>.<T> %ptr, %val [ord]` — Core LIR ops: `add`, `sub`, `and`, `or`, `xor`, `xchg`. Extended HIR-only ops (lowered to CAS loops before LIR): `nand`, `min_s`, `min_u`, `max_s`, `max_u`.
* `%old, %ok = atomic_cmpxchg.<T> %ptr, %expected, %new [succ_ord, fail_ord]` (strong compare-exchange).
* `fence [ord]` (`acquire`, `release`, `acq_rel`, `seq_cst`)

### 5.12. Structured Debug Information (DWARF / CodeView Portable)

PIR v1.0 includes a compact, non-semantic, format-neutral debug information model designed to map cleanly to both **DWARF** (ELF & Mach-O) and **CodeView/PDB** (Windows PE/COFF) without locking frontends to either format.

**Strict Non-Semantic Invariant:** Removing all `.dbg_*` directives, `!dbg` attachments, and `.dbg_declare`/`.dbg_value` directives must never alter program execution, ABI layout, or optimization legality. If optimization eliminates an SSA value referenced by `.dbg_value`, the operand is replaced with `undef`.

#### 5.12.1. Module-Level Debug Directives

All debug descriptors are declared at module scope using flat `.dbg_*` directives with `key=value` fields (and `.enddbg` for composite/enum member blocks):

* **Compile Unit & Scopes:**
  * `.dbg_cu !cu0, producer="<str>", lang="<str>", dir="<str>", opt=<int>`
  * `.dbg_namespace !ns0, name="<str>", parent=<!scope>, file=<fid>, line=<n>`
  * `.dbg_proc !sp0, name="<str>", link="<str>", file=<fid>, line=<n>, type=<!type>, scope=<!scope>` — Attached to a procedure definition via trailing `, !dbg !sp0`.
  * `.dbg_scope !blk0, parent=<!scope>, file=<fid>, line=<n>, col=<n>`
  * `.dbg_loc !loc0, file=<fid>, line=<n>, col=<n>, scope=<!scope> [, inlined_at=<!loc>]`
* **Source Type Graph (7 Orthogonal Kinds):**
  * `.dbg_base !t, name="<str>", bits=<n>, enc=signed|unsigned|float|bool|char|utf|address`
  * `.dbg_derived !t, kind=ptr|ref|const|volatile|restrict|typedef, base=<!type> [, name="<str>"] [, bits=<n>]`
  * `.dbg_array !t, elem=<!type> [, len=<n>] [, lower=<int>]`
  * `.dbg_composite !t, kind=struct|union|class|tuple, name="<str>", bytes=<n>, align=<n>, file=<fid>, line=<n>` followed by `.dbg_member name="<str>", type=<!type>, offset=<n> [, bit_offset=<n>, bit_size=<n>]` lines and `.enddbg`
  * `.dbg_enum !t, name="<str>", base=<!type>, bytes=<n>, file=<fid>, line=<n>` followed by `.dbg_variant name="<str>", value=<int>` or `.dbg_variant name="<str>", disc=<int>, type=<!type>, offset=<n>` lines and `.enddbg`
  * `.dbg_subrange !t, name="<str>", base=<!type>, lo=<int>, hi=<int>`
  * `.dbg_proc_type !t, ret=<!type>|void, params=(<!type>, ...)`
* **Variables:**
  * `.dbg_global !gv, name="<str>", type=<!type>, file=<fid>, line=<n>, scope=<!scope>` — Attached to a `.rodata`/`.data`/`.tls` declaration via trailing `, !dbg !gv`.
  * `.dbg_var !v, name="<str>", type=<!type>, file=<fid>, line=<n>, scope=<!scope> [, arg=<1-based>]`

#### 5.12.2. In-Block Locations & Variable Bindings

* `.loc <file_id>, <line>, <col> [, scope <!scope>] [, inlined_at <!loc>]` — Sticky source location associating subsequent instructions with source coordinates, optional lexical scope, and optional inlining chain.
* `.dbg_declare <!var>, %slot_ptr [, <expr>...]` — Binds local variable `<!var>` to a memory address (typically an `alloca` slot). `mem2reg` converts `.dbg_declare` + stores into `.dbg_value`.
* `.dbg_value <!var>, %val [, <expr>...]` — Records that `<!var>` holds SSA value `%val` (or `undef` / literal) from this point forward.
* **Portable Value Expressions (`<expr>`):** `deref`, `plus_const <int>`, `piece <byte_off>, <bits>` (for SROA / split multi-word / `i128` values).

```asm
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

## 6. Middle-End Lowering & Backend Capabilities (HIR to LIR)

### 6.1. Backend Capability Profile (`PirBackendCaps`)

Each backend declares a granular capability profile guiding legalization so experimental or narrow backends remain tiny while production backends emit optimal native code:

| Capability | Values | Middle-End Behavior When Unsupported |
| :--- | :--- | :--- |
| `ptr_bytes` | `2`, `4`, or `8` | Sets `ptr` size, `iptr` width, and `.target` layout. |
| `max_int_bits` | `16`, `32`, or `64` | Unified wide-integer legalization splits wider integers (`i128`→`i64`→`i32`→`i16`) into native register pairs. |
| `max_simd_bits` | `0`, `128`, `256`, or `512` | Splits `v512`→`v256`→`v128` or scalarizes; per-op SIMD legality hooks scalarize unsupported vector ops (e.g., vector int `div`/`rem`). |
| `max_ret_regs` | `1..8` | Spills excess multi-value `cc "internal"` return slots into a hidden caller buffer. |
| `unwind_model` | `shadow_stack` or `table` | Lowers `invoke`/`resume` to TLS shadow stack or PC-range `.rodata` (`rel32` LSDA) unwind tables. |
| `has_hw_fp` | `bool` | Legalizes all `f32`/`f64` ops via IEEE 754 soft-float helpers (`f16` is always legalized via `f32` + `i16` storage). |
| `has_hw_div` | `bool` | Lowers `div_*`/`rem_*` on native integer width to runtime division helpers. |
| `has_mul_wide` | `bool` | Expands `mul_wide_u`/`mul_wide_s` to half-word multiplies. |
| `has_ovf_ops` / `has_add_carry` | `bool` | Independently expands `*_ovf_*` and `add_carry`/`sub_borrow` into primitive arithmetic. |
| `has_trap_arith` | `bool` | Lowers `[trap_s]`/`[trap_u]` on `add`/`sub`/`mul` and `[trap]` on shifts and `fptosi`/`fptoui` into `*_ovf_*`/comparisons + `trap_if`. |
| `has_bitops` / `has_hw_rot` / `has_hw_bitrev` | `bool` | Legalizes `clz`, `ctz`, `popcnt`, `bswap`, `rotl`/`rotr`, and `bitrev` into shift/mask sequences. |
| `has_bmi2` | `bool` | On x86-64, selects BMI2 non-destructive shifts (`shlx`/`shrx`/`sarx`), immediate rotates (`rorx`), flagless wide unsigned multiply (`mulx`), and zero-high-bits (`bzhi`). |
| `has_hw_fabs_fsqrt` / `has_hw_fma` / `has_hw_vec_fma` / `has_hw_round_fp` / `has_hw_fmin_fmax` | `bool` | Per-op legalization of scalar `fabs`/`fsqrt`, scalar and vector `fma`, `floor`/`ceil`/`ftrunc`/`round`, and `fmin`/`fmax` to bitops or `libm` calls. |
| `has_switch` | `bool` | Lowers `switch` (including `.range_s`/`.range_u`) to balanced compare/branch trees. |
| `has_trap_if` | `bool` | Lowers `trap_if %cond` to an explicit `br` + `trap` block in middle-end legalization. |
| `has_tailcall` | `bool` | Lowers `tailcall`/`tailcall_indirect` to a regular `call`/`call_indirect` followed by `ret`. |

### 6.2. Mandatory HIR to LIR Lowering Pipeline (Strict Order)

1. **Portability Resolution (`iptr` & `icvt_*`) & Early Pre-ABI Optimization:** Resolve `iptr` to target integer width and lower `icvt_s`/`icvt_u` to `sext`/`zext`/`copy`/`trunc`; run early cleanup before ABI lowering attaches target-specific signatures.
2. **Exception Lowering (`shadow_stack` or `table`):** Downgrade `nounwind` `invoke`s; lower remaining `invoke`/`resume` to TLS shadow-stack frames (`__pir_exc_head` / `__pir_setjmp` / `__pir_unwind_resume`) or PC-range `.rodata` unwind tables + runtime walker.
3. **Varargs Lowering:** Lower `alloca va_list`, `va_arg`, `va_arg_buf`, `va_copy`, `va_end`; retain `va_start` for backend prologue wiring.
4. **Symmetric C ABI Lowering (`cc "c"`):** Strip unnecessary target-agnostic `signext`/`zeroext`; perform variadic default promotions (`f32`→`f64`, tagged `i8`/`i16`→`i32`/`i16`); eliminate `byval`/`retbuf`; lower register-returned aggregates (and split wide integers / vectors) directly to standard LIR multi-value returns `: (T0, T1, ...), cc "c"`, and lower indirect sret returns to hidden `ptr` parameter 0 (using `sret_x8`/`sret_rax` LIR metadata where required by the target ABI).
5. **Structural, ZST & Memory Flattening:** Remove `.type @Name`; lower `alloca <Type>`, `field_ptr`, `elem_ptr`, `memcpy`/`memmove`/`memset` (preserving `[volatile]` loops), and typed global initializers.
6. **Multi-Value Return & Unified Wide-Integer Legalization:** Split `i128` (using internal PIR helpers `@__pir_divti3`, `@__pir_udivti3`, `@__pir_modti3`, `@__pir_umodti3`), legalize `f16` / soft-float, split `i64`/`i32` per `max_int_bits`, and spill any return tuples exceeding `target.max_ret_regs`.
7. **SIMD & Optional-Op Legalization:** Split/scalarize unsupported vectors and vector ops; lower HIR-only arithmetic (`neg`, `not`, `abs`, `min_*`, `max_*`, `add_sat_*`, `sub_sat_*`) and extended `atomic_rmw` (`nand`, `min_*`, `max_*`); lower trapping arithmetic flags (when `!has_trap_arith`), `has_hw_div = false`, bitops/rotates/bitrev, FP math ops, `switch` ranges, `trap_if` (when `!has_trap_if`), `tailcall` (when `!has_tailcall`), and over-aligned `alloca.ptr` / `alloca_dyn`.

### 6.3. Target Registry, CLI Discovery & Optimization Tiers

`pirc` provides a unified `Arch x OS` target registry supporting **24 target architectures** across bare-metal, Linux (`gnu`/`musl`), macOS (`darwin`), Windows (`msvc`/`gnu`), FreeBSD, OpenBSD, NetBSD, and DragonFly BSD.

* **Target Discovery:** `--list-targets` prints every canonical supported target triple. `--target=<triple> --print-target-info` prints canonical `key=value` metadata so frontends query ABI/layout facts without duplicating target tables.
* **Object & Wasm Emission & Capability Profiles:** `-c` emits native ELF/Mach-O/COFF object files or WebAssembly binary modules (`.wasm`, with `-S` emitting WAT) directly in-process (`--direct-obj` enforces in-process emission; `--use-external-as` forces the external assembler; modules with debug info auto-delegate to the system assembler for `.debug_line`/`.debug_info` emission). `--caps=<profile>` overrides backend capabilities (`default`, `scalar`, `avx2`, `avx512`, `fma`, `bmi2`, `x86-64-v3`, `x86-64-v4`, `rvv`, `rvv256`, `rvv512`, `msa`, `vsx`, `vx`, `lsx`, `minimal`), and `--unwind=shadow_stack|table` selects the unwinding model.
* **Optimization Tiers:** `-O0` (unoptimized lowering/codegen), `-O1` (debug-friendly register promotion and cleanup), `-O2` (full SSA pipeline including `mem2reg`, dominator-scoped GVN, LICM, DSE, DCE, inlining, `[fast]` FMA contraction, and 128/256/512-bit SIMD loop + reduction auto-vectorization).

---

## 7. Formal Verification Rules

### 7.1. HIR Verification Invariants

A module is valid HIR if and only if:

1. All `.loc` directives reference declared `.file` IDs; all `!id` debug references resolve to valid `.dbg_*` records of the expected kind (`!dbg` on procedures references `.dbg_proc`; on globals references `.dbg_global`; `.dbg_declare`/`.dbg_value` reference `.dbg_var`; `scope` references `.dbg_cu`/`.dbg_namespace`/`.dbg_proc`/`.dbg_scope`; `inlined_at` references an acyclic `.dbg_loc` chain).
2. Every symbol (`@name`), block label (`lbl` per procedure), and SSA value (`%v` per procedure) is defined **at most once** (an `extern` declaration plus one matching definition of `@name` is permitted when calling convention, parameter types, ABI attributes, return types, and variadic flags match).
3. `blocks[0]` (entry block) has `param_count == 0` and zero predecessors. Procedure parameters are bound on `.proc`.
4. Every basic block ends with **exactly one terminator**; no terminator appears mid-block. `naked` procedures contain only a single `.asm "..."` directive.
5. **Strict Dominance:** Every use of `%v` is strictly dominated by its definition.
6. **Type & Arity Soundness:** Operand types and result value types match opcode rules (`undef` never has `void` or invalid vector type; no duplicate `: <type>` annotations; casts on immediates carry explicit source type); `br`, `trap_if`, and scalar `select` conditions are strictly `i8`; `switch` case values and `.range_s`/`.range_u` ranges are well-ordered and disjoint; branch/jump arguments match target block parameters 1-to-1; `ret` operand count and types match procedure return types.
7. **Aggregate, Address-Space & ABI Validity:** SSA registers never hold structural types or `va_list`; `byval`/`retbuf`/`...` appear only on `cc "c"` procedures; `retbuf` is parameter 0 of a `void` procedure; `signext`/`zeroext` appear only on `i8`/`i16`/`i32`; `layout` `.at` field ranges fit within declared `size`; `field_ptr` index is in bounds; `addr`, `copy`, `ptr_add`, `field_ptr`, and `elem_ptr` preserve pointer address spaces (cross-space casts require `addrspacecast`); all alignments are non-zero powers of two.
8. **Flag & Ordering Validity:** Only non-default legal semantic flags appear; no conflicting flags; `atomic_*` and `fence` use only legal memory orderings (`fail_ord` is neither `release` nor `acq_rel` and no stronger than `succ_ord`).
9. **Invoke Binding:** `ret` (single-return) or `ret.<k>` (multi-return, $0 \le k < \text{arity}$) appear only in `then ok(...)` of `invoke`/`invoke_indirect`; `exn` appears only in `unwind catch(...)` matching a `ptr` block parameter.

### 7.2. LIR Verification Gate (Backend Precondition)

A module is valid LIR if and only if it passes **all HIR invariants**, plus:

1. **Zero HIR Types:** No `.type @Name`, `iptr`, `i128`, `array(N, T)`, or `va_list` remains anywhere.
2. **Zero HIR Attributes:** No `byval(...)` or `retbuf(...)` remains.
3. **Zero HIR Instructions:** None of `icvt_s`, `icvt_u`, `neg`, `not`, `abs`, `min_s`, `min_u`, `max_s`, `max_u`, `add_sat_s`, `add_sat_u`, `sub_sat_s`, `sub_sat_u`, extended `atomic_rmw.{nand,min_s,min_u,max_s,max_u}`, `field_ptr`, `elem_ptr`, `invoke`, `invoke_indirect`, `resume`, `va_arg`, `va_arg_buf`, `va_copy`, `va_end`, `memcpy`, `memmove`, `memset`, or typed `alloca <Type>` remain.
4. **Capability Compliance:** All integer widths $\le \text{max\_int\_bits}$, vector widths $\le \text{max\_simd\_bits}$, multi-value return arity $\le \text{max\_ret\_regs}$ (for `cc "internal"`) or $\le \text{abi\_max\_multi\_ret\_regs}$ (for `cc "c"`), and all disabled optional opcodes/flags (`has_trap_arith`, `has_trap_if`, `has_tailcall`, `has_hw_fp`, `has_hw_div`, `has_bitops`, `has_hw_rot`, `has_hw_bitrev`, `has_hw_fabs_fsqrt`, `has_hw_fma`, `has_hw_vec_fma`, `has_hw_round_fp`, `has_hw_fmin_fmax`, `has_switch`) have been legalized.

---

## 8. Concise Reference Grammar (EBNF)

```ebnf
module       = [ target_dir ] { file_dir | top_dir } ;
target_dir   = ".target" STRING NEWLINE ;
file_dir     = ".file" INT "," STRING NEWLINE ;

top_dir      = type_dir | sig_dir | data_dir | alias_dir | proc_dir | asm_dir | dbg_dir ;

type_dir     = ".type" GLOBAL "," "array" "," INT "," type { "," type_opt } NEWLINE
             | ".type" GLOBAL "," ( "struct" | "packed" | "union" )
               { "," type_opt } NEWLINE
               { ".field" type NEWLINE }
               ".endtype" NEWLINE
             | ".type" GLOBAL "," "layout" "," "size" INT "," "align" INT
               [ "," "memory" ] NEWLINE
               { ".at" INT "," type NEWLINE }
               ".endtype" NEWLINE ;
type_opt     = "align" INT | "memory" ;

sig_dir      = ".sig" GLOBAL "(" [ param_ty_list ] ")" ":" ret_spec { "," proc_attr } NEWLINE ;
ret_spec     = "void" | type | "(" type { "," type } ")" ;

data_dir     = ( ".rodata" | ".data" | ".tls" ) [ linkage ] GLOBAL
               [ "," type ] { "," data_opt } [ "," dbg_attach ] NEWLINE
               [ { data_item NEWLINE } ".enddata" NEWLINE ] ;
               (* body omitted iff linkage is "extern" or "weak extern" *)
data_opt     = "align" INT | "addrspace" INT | "section" STRING ;
data_item    = ".bytes" byte_elem { "," byte_elem }
             | ".ascii" STRING { "," STRING }
             | ( ".i8" | ".i16" | ".i32" | ".i64" | ".i128" | ".iptr" ) INT { "," INT }
             | ( ".f16" | ".f32" | ".f64" ) float_lit { "," float_lit }
             | ".ptr" ptr_elem { "," ptr_elem }
             | ".rel32" rel32_elem { "," rel32_elem }
             | ".zero" [ INT ] ;

alias_dir    = ".alias" [ linkage ] GLOBAL "," GLOBAL NEWLINE ;
asm_dir      = ".asm" STRING NEWLINE ;

proc_dir     = ".proc" [ linkage ] GLOBAL "(" [ param_list ] ")" ":" ret_spec
               { "," proc_attr } [ "," dbg_attach ] NEWLINE
               [ ( asm_dir | { block } ) ".endproc" NEWLINE ] ;
               (* body omitted iff linkage is "extern" or "weak extern" *)

linkage      = "export" | "hidden" | "weak" | "extern" | "weak" "extern" ;
proc_attr    = "cc" ( "\"internal\"" | "\"c\"" ) | "section" STRING
             | "nounwind" | "noreturn" | "readonly"
             | "inline" | "noinline" | "naked" | "returns_twice"
             | "signext" | "zeroext" ;
dbg_attach   = "!dbg" META_ID ;

block        = LABEL [ "(" block_params ")" ] ":" NEWLINE { stmt } terminator ;
stmt         = ( loc_dir | dbg_stmt | assign_inst | void_inst ) NEWLINE ;
loc_dir      = ".loc" INT "," INT "," INT [ "," "scope" META_ID ] [ "," "inlined_at" META_ID ] ;
dbg_stmt     = ( ".dbg_declare" | ".dbg_value" ) META_ID "," operand { "," dbg_expr } ;
assign_inst  = LOCAL { "," LOCAL } "=" opcode [ "." type ] [ operands ] [ flags ] ;
void_inst    = opcode [ "." type ] [ operands ] [ flags ] ;
terminator   = switch_term | term_inst NEWLINE ;
switch_term  = "switch" "." int_ty operand "," label_target NEWLINE
               { ( ".case" INT | ( ".range_s" | ".range_u" ) INT "," INT ) "," label_target NEWLINE }
               ".endswitch" NEWLINE ;
flags        = "[" IDENT { "," IDENT } "]" ;

dbg_dir      = dbg_flat_dir
             | ".dbg_composite" META_ID { "," kv_pair } NEWLINE
               { ".dbg_member" kv_pair { "," kv_pair } NEWLINE }
               ".enddbg" NEWLINE
             | ".dbg_enum" META_ID { "," kv_pair } NEWLINE
               { ".dbg_variant" kv_pair { "," kv_pair } NEWLINE }
               ".enddbg" NEWLINE ;
dbg_flat_dir = ( ".dbg_cu" | ".dbg_namespace" | ".dbg_proc" | ".dbg_scope" | ".dbg_loc"
               | ".dbg_base" | ".dbg_derived" | ".dbg_array" | ".dbg_subrange"
               | ".dbg_proc_type" | ".dbg_global" | ".dbg_var" )
               META_ID { "," kv_pair } NEWLINE ;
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
