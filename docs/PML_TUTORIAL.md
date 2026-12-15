# Building a Pascal-S Frontend in PML — Step-by-Step Tutorial

This tutorial introduces **Pascal-S** and then builds a complete, runnable **PML** specification (`.pml`) for it **element by element**. At every step, we explain:
1. **What** language element we are adding,
2. **Why** we write the PML rule the way we do (and what `pirboot` does with it), and
3. **What other PML options exist** in that section — so when you design a `.pml` file for *your own* language (C-like, Python-like, Rust-like, Go-like, Ada-like, etc.), you know immediately which option to pick.

> **Purely Declarative by Design:** PML has no mutable variables, no loops, and no imperative statements. Every `.pml` file is a declarative specification consisting of policy switches, lexer rules, type mappings, Pratt precedence tables, packrat PEG grammar rules, static tree templates, and fixed-point algebraic rewrite rules.
>
> **Companion Docs & Live-Tested Files:**
> - Formal PML specification & full Core IL reference: [`docs/PML.md`](./PML.md)
> - Finished Pascal-S spec built in this tutorial: [`tests/pirboot/pascal_s.pml`](../tests/pirboot/pascal_s.pml)
> - Demo Pascal-S program: [`tests/pirboot/pascal_s_demo.pas`](../tests/pirboot/pascal_s_demo.pas) (verified end-to-end by `make test-pirboot`)

---

## How `pirboot` Compiles a `.pml` Specification

Before writing code, keep the five fixed stages of `pirboot` in mind:

```text
Source file(s) (.pas)
  │
  ▼  Stage 1: Lexer               `lexer` + `policy` + auto-harvested punctuators
TokenStream                       Inspect with: --dump-tokens
  │
  ▼  Stage 2: PEG + Pratt Parser  `grammar` + `operators` -> Core IL + @Sugar AST
Raw AST                           Inspect with: --dump-ast
  │
  ▼  Stage 3: Structural Rewrite  Fixed-point top-down rewriting of unguarded `rewrite` rules
  │                               (eliminates pure syntactic sugar)
  ▼  Stage 4: Sema & Typed        Collects declarations, resolves types/layouts, runs
  │           Rewrite             bottom-up `when`-guarded `rewrite` rules
Core IL AST (zero @Sugar left!)   Inspect with: --dump-ir
  │
  ▼  Stage 5: PIR Emitter         Lowers Core IL + `policy` straight to PIR v1.0.0 HIR
PIR HIR (.pir)  ──▶  pirc (--verify-hir / --interp / -S / -c)
```

---

## Part 1: Introducing Pascal-S

**Pascal-S** (*"Pascal-S: A Subset and its Implementation"*, Niklaus Wirth, 1975) is a compact, self-contained teaching subset of Pascal. It omits pointers, sets, variant records, and `goto`, while keeping every signature Pascal feature — making it small enough to understand completely in one sitting yet rich enough to exercise nearly every mechanism in PML:

1. **Case-insensitive syntax & nested comments:** `BEGIN`, `Begin`, and `begin` are identical. Comments are `{ ... }` or `(* ... *)`. Strings use single quotes (`'hello'`), escaping an embedded quote by doubling it (`'don''t'`).
2. **Structured program layout:** Every program begins with `program Name(output);`, followed by optional `const`, `type`, `var`, `procedure`, and `function` declarations, and ends with a main `begin ... end.` compound statement.
3. **Scalar and structured types:**
   - Primitives: `integer` (32-bit signed), `real` (64-bit IEEE float), `boolean`, `char`, and `string` (for literals and output).
   - Enumerations: `type Grade = (Fail, Pass, Merit);`
   - Records: `type Point = record x, y: integer; end;`
   - Explicit-bound & multi-dimensional arrays: `array [1..5] of integer` and `array [1..2, 1..3] of integer`, indexed as `v[i]` and `m[i, j]`.
4. **Grouped declarations:** Multiple names share one type (`var i, j, sum: integer;`, `x, y: integer;`, `var x, y: integer`).
5. **Procedures & functions:**
   - Parameters pass **by value** by default, or **by reference** when prefixed with `var`.
   - Functions return a value by **assigning to the function's own name** (`Fact := k * Fact(k - 1)`).
6. **Control flow:** `begin ... end` (semicolon-separated statements), `:=` assignment, `if/then/else`, `while/do`, `repeat/until`, `for/to` and `for/downto`, and `case/of` with constant values and `lo..hi` ranges.
7. **Classic 4-level Pascal operator precedence:** Unlike C, `and` sits at multiplicative precedence and `or` at additive precedence — both tighter than relational operators (`=`, `<>`, `<`, `<=`, `>`, `>=`), which is why Pascal writes `(i >= 4) and odd(i)`.
8. **Standard helpers & 1-based strings:** `write`/`writeln`, `odd`, `sqr`, `succ`, `pred`, `ord`, `chr`, `abs`, `trunc`, `round`. Strings are **1-indexed** (`msg[1]` is the first character).

### The Target Program (`tests/pirboot/pascal_s_demo.pas`)

By the end of Part 2, our `.pml` file will compile this entire Pascal-S program into verified PIR v1.0.0 HIR and native machine code:

```pascal
program PascalSDemo(output);

const
  N = 5;
  BaseTemp = 20.0;

type
  Grade = (Fail, Pass, Merit);
  IntVec = array [1..N] of integer;
  Matrix = array [1..2, 1..3] of integer;
  Point = record
    x, y: integer;
  end;

var
  i, j, sum, a, b: integer;
  v: IntVec;
  m: Matrix;
  p: Point;
  msg: string;
  g: Grade;

function Fact(k: integer): integer;
begin
  if k <= 1 then Fact := 1
  else Fact := k * Fact(k - 1)
end;

procedure Swap(var x, y: integer);
var tmp: integer;
begin
  tmp := x; x := y; y := tmp
end;

function Gcd(u, w: integer): integer;
var r: integer;
begin
  while w <> 0 do begin r := u mod w; u := w; w := r end;
  Gcd := u
end;

function Classify(score: integer): Grade;
begin
  case score of
    0..49:   Classify := Fail;
    50..79:  Classify := Pass;
    80..100: Classify := Merit;
  else
    Classify := Fail
  end
end;

begin
  writeln('fact5=', Fact(5), ' gcd=', Gcd(48, 18));
  a := 10; b := 25; Swap(a, b);
  writeln('swap=', a, ',', b);

  sum := 0;
  for i := 1 to N do v[i] := sqr(i);
  for i := N downto 1 do sum := sum + v[i];
  writeln('sumsq=', sum, ' v3=', v[3]);

  for i := 1 to 2 do
    for j := 1 to 3 do
      m[i, j] := i * 10 + j;
  writeln('mat=', m[1, 1], ',', m[2, 3]);

  p.x := succ(6); p.y := pred(5);
  i := 0;
  repeat i := i + 1 until (i >= 4) and odd(i);
  writeln('pt=', p.x, ',', p.y, ' rep=', i, ' avg=', (BaseTemp + 5.0) / 2.0);

  g := Classify(85);
  msg := 'Pascal-S';
  writeln('grade=', ord(g), ' ch1=', ord(msg[1]), ' ch8=', ord(msg[8]))
end.
```

---

## Part 2: Building `pascal_s.pml` Element by Element

---

### Step 1: Header & Semantic `policy`

Start your `.pml` file with the language identifier and the `policy` block. Comments in `.pml` begin with `--`.

```pml
language "pascal-s"

policy
  case_sensitive   = false
  int_overflow     = Trap
  int_div          = Trap
  shift_oob        = Mask
  default_cc       = Internal
  aggregate_pass   = ByValue
  string_repr      = CStr
  array_base       = Explicit
  implicit_widen   = true
  auto_deref_field = true
```

#### Why we add `policy` first

Every `policy` key configures how `pirboot` lowers Core IL to PIR v1.0.0 — so your grammar rules stay concise and never repeat `[trap_s]` or ABI flags. Putting `policy` before `lexer` and `types` is especially important because `case_sensitive` controls how `pirboot` canonicalizes your keyword and type tables as it loads them!

#### All available `policy` options (choosing for your own language)

| Key | Options (Default in **bold**) | Why Pascal-S picks its value & when to pick another |
| :--- | :--- | :--- |
| `case_sensitive` | **`true`**, `false` | Pascal-S, Ada, and SQL use `false` (lowercases identifiers, keywords, fields, types). C, Rust, Zig, Go, Python, and Modula-2 use `true`. |
| `int_overflow` | **`Wrap`**, `Trap`, `Unsafe` | Pascal-S uses `Trap` → emits PIR `[trap_s]`/`[trap_u]` (checked overflow). Pick `Wrap` for Java/Go/C unsigned wrapping; pick `Unsafe` for C signed-overflow optimization (`[unsafe_s]`). You can still override individual operators with `AddWrap`/`AddTrap`. |
| `int_div` | **`Trap`**, `Wrap`, `Unsafe` | `Trap` uses PIR's default trapping on `/ 0` and `INT_MIN / -1` (no flag). Pick `Wrap` (`[wrap]`) if `INT_MIN / -1` should wrap while `/ 0` still traps; `Unsafe` (`[unsafe]`) for UB-based optimization. |
| `shift_oob` | **`Mask`**, `Trap`, `Unsafe` | `Mask` uses PIR's default modulo-width shift masking (no flag, matching Go/Java/hardware). Pick `Trap` (`[trap]`) for Zig/Rust debug-style checked shifts, or `Unsafe` (`[unsafe]`) for C shift semantics. |
| `default_cc` | **`Internal`**, `C` | `Internal` uses PIR's fast internal calling convention for ordinary routines (`Extern` still defaults to `C`). Pick `C` if every function in your language must follow the platform C ABI by default. |
| `aggregate_pass` | **`ByValue`**, `ByRef` | Pascal-S passes records and arrays by value unless marked `var` (`ByRef` per parameter). |
| `string_repr` | **`CStr`**, `Slice` | Pascal-S uses `CStr` (NUL-terminated `ptr`, simple & C-ABI-friendly). Pick `Slice` for Go/Rust/Zig/Hare fat strings (`(ptr, iptr)` struct) with `.ptr`/`.len`, binary safety, and length-checked equality (`memcmp`). |
| `array_base` | **`Zero`**, `Explicit` | Pascal-S & Ada use `Explicit` so `ArrayRange(T, lo, hi)` subtracts `lo` automatically on every `Index`. C/Rust/Go/Python use `Zero`. |
| `implicit_widen` | **`true`**, `false` | `true` widens sub-32-bit integer arithmetic (`i8`/`i16`) to at least 32 bits (like C integer promotion / Pascal). Set `false` for strict fixed-width arithmetic (like Rust/Zig). |
| `auto_deref_field` | `true`, **`false`** | `true` lets `p.field` automatically dereference a pointer `p: *Struct` (like Go, Rust, Zig, Blaise, Modula-2). Set `false` if your language strictly separates `s.field` from `p->field` (like C). |

> **Tip (Modular Specs):** For large languages, you can split sections across multiple `.pml` files and compose them anywhere at top level with `include "relative/path.pml"`. All additive sections (`lexer`, `types`, `operators`, `grammar`, `rewrite`) merge cleanly.

---

### Step 2: Designing the `lexer`

Next, declare how Pascal-S source text is broken into tokens:

```pml
lexer
  layout         = Free
  block_comment  = "{" .. "}" nested
  block_comment  = "(*" .. "*)" nested
  ident          = /[A-Za-z][A-Za-z0-9_]*/
  int_lit        = /[0-9]+/
  string_lit     = '\'' escape_pascal '\''
  keywords       = "program" "const" "type" "var" "array" "of" "record"
                   "procedure" "function" "begin" "end" "if" "then" "else"
                   "while" "do" "repeat" "until" "for" "to" "downto"
                   "case" "div" "mod" "and" "or" "not" "true" "false"
                   "odd" "sqr" "succ" "pred"
```

Let's examine **every element** in `lexer` and the alternatives available for your own language:

1. **`layout = Free` vs. `Indented` vs. `Newlines` (and `line_continue`)**
   - **Why `Free` for Pascal-S:** Pascal uses `begin ... end` and `;` to delimit statements, so newlines and spaces are insignificant.
   - **Other options:**
     - `layout = Indented`: For Python-, Nim-, or Haskell-style languages. `pirboot` automatically tracks leading indentation (tabs = 4 spaces), ignores blank/comment-only lines, suppresses layout tokens inside `(...)` and `[...]`, flushes open blocks at EOF, and emits `INDENT`, `DEDENT`, and `NEWLINE` tokens (see [`tests/pirboot/indent_lang.pml`](../tests/pirboot/indent_lang.pml)).
     - `layout = Newlines`: For Go-, Swift-, Ruby-, or Lua-style languages where line breaks terminate statements **without** off-side indentation rules (emits deduplicated `NEWLINE` outside `(...)`/`[...]`, with no `INDENT`/`DEDENT`).
     - `line_continue = "\\"`: Joins continued lines (`\` followed by optional spaces + newline) cleanly in `Indented` or `Newlines` mode without emitting `NEWLINE`.

2. **`block_comment` & `line_comment`**
   - **Why two `block_comment` lines for Pascal-S:** Pascal supports both `{ ... }` and `(* ... *)`. Adding `nested` tracks nesting depth so `{ outer { inner } }` closes cleanly.
   - **Other options:** You can declare up to 8 `line_comment = "<prefix>"` entries (e.g., `"//"`, `"#"`, `"--"`) and up to 8 `block_comment = "<open>" .. "<close>"` entries. Omit `nested` for C-style non-nested `/* .. */` comments.

3. **`ident = /.../` and custom `token <name> = /.../`**
   - **Why `/[A-Za-z][A-Za-z0-9_]*/`:** Pascal-S identifiers must start with a letter.
   - **Other options:** Default is `/[A-Za-z_][A-Za-z0-9_]*/` (C/Rust/Python). The built-in anchored regex matcher supports literals, `.`, `\d`, `\w`, `\s`, `[a-z0-9_]`, `[^...]`, `*`, `+`, `?`, `(...)`, and `|` (longest match wins).
   - **Custom declarative tokens (`token <name> = /regex/`):** Need distinct lexical classes such as Rust lifetimes (`token label = /'[a-z][a-z0-9_]*/`), ML/Haskell capitalized constructors (`token ctor = /[A-Z][A-Za-z0-9_]*/`), Zig `@builtin` names, or `$sigil` variables? Declare up to 32 `token` entries in `lexer` and match them directly by `<name>` in `grammar` (keywords and longer `ident` matches still take priority automatically).

4. **`int_lit = /.../` and `float_lit = /.../`**
   - **Why `/[0-9]+/` and omitting `float_lit`:** Classic Pascal-S only has decimal integers and standard decimal floats (`20.0`, `1e-5`). Omitting `float_lit` activates `pirboot`'s built-in **range-safe float scanner**, which matches `20.0` and `1e5` while **never** consuming `..` in `1..N`!
   - **Other options:** If your language supports hex, binary, octal, Ada based literals, trailing `H` hex suffixes, or `_` digit separators, simply allow them in `int_lit` — `pirboot`'s integer parser strips `_` and decodes `0x`/`0X`/`$` (hex), trailing `H`/`h` (Modula-2/Intel hex, e.g., `0FFH`), `0b`/`0B`/`%` (binary), `0o`/`0O` (octal), and Ada `<base>#<digits>#` (`16#FF#`, `2#1010#`) automatically! Example:
     ```pml
     int_lit = /[0-9]+#[0-9A-Fa-f_]+#|0[xX][0-9A-Fa-f_]+|0[bB][01_]+|0[oO][0-7_]+|[0-9][0-9A-Fa-f_]*[Hh]|[0-9][0-9_]*/
     ```

5. **`string_lit`, `raw_string_lit`, and fallback-safe `char_lit`**
   - **Why `'\'' escape_pascal '\''`:** Pascal strings are single-quoted with doubled-quote escaping (`'it''s'`) and adjacent `#NN`/`#$HH` character codes (`'line1'#10'line2'`).
   - **Other options:**
     - **C-style strings & fallback-safe chars:**
       ```pml
       string_lit = '"' escape_c '"'    -- supports \n \r \t \a \b \f \v \\ \" \' \0 \xHH
       char_lit   = '\'' escape_c '\''  -- fallback-safe TOK_CHAR (coexists with 'outer:, 'a, Arr'First!)
       ```
       `char_lit` only consumes `'` when a single character or valid escape closes with `'` on the same line — otherwise it falls through cleanly so `'A'` coexists with Rust `'outer:` labels, Ada `'First` attributes, ML `'a` type variables, and Lisp `'(...)` quotes!
     - **Multiple string quote styles (Python/JS/Ruby):** Declare multiple `string_lit` entries (up to 8 total including raw strings); longer opening delimiters are matched first.
     - **Raw / multi-line strings (Go/Rust/Python):** Use `raw_string_lit = '`' .. '`'` or multi-character `raw_string_lit = "\"\"\"" .. "\"\"\""` (no escape processing, verbatim newlines allowed).

6. **`keywords`, contextual keywords, and auto-harvested punctuators**
   - **Why list `"program"`, `"begin"`, `"odd"`, etc.:** Words listed in `keywords` become `TOK_KEYWORD` and are rejected by the `ident` PEG atom, preventing a variable from accidentally being named `begin` or `end`.
   - **Contextual (soft) keywords:** If your language has words that are only special in one position (like `async`, `from`, `import`, or `name`), simply **omit them from `keywords`** and match them as `"import"` in `grammar`. String literals in `grammar` match `TOK_IDENT` too, so `import` still works as an ordinary identifier everywhere else!
   - **Auto-harvested punctuators:** Notice we **never** list `:=`, `<>`, `<=`, `..`, `(`, `)`, `;`, or `.` in `lexer`! `pirboot` automatically collects every non-word string literal from `operators` and `grammar`, deduplicates them, and sorts them longest-first so `:=` always matches before `:`, and `<>` before `<`.

#### Checkpoint: What `--dump-tokens` produces

When you run `./build/pirboot tests/pirboot/pascal_s.pml tests/pirboot/pascal_s_demo.pas --dump-tokens`, Stage 1 produces:

```text
5:1 kind=2 text='program'      -- TOK_KEYWORD
5:9 kind=1 text='PascalSDemo'  -- TOK_IDENT
5:20 kind=8 text='('           -- TOK_SYM (auto-harvested)
5:21 kind=1 text='output'      -- TOK_IDENT
5:27 kind=8 text=')'
5:28 kind=8 text=';'
7:1 kind=2 text='const'        -- TOK_KEYWORD
8:3 kind=1 text='N'            -- TOK_IDENT
8:5 kind=8 text='='            -- TOK_SYM
8:7 kind=4 text='5'            -- TOK_INT
```

---

### Step 3: Mapping Built-In `types`

Next, map Pascal-S's five built-in type names to Core IL type nodes:

```pml
types
  | "integer" -> Int(32, Signed)
  | "real"    -> Float(64)
  | "boolean" -> Bool
  | "char"    -> Int(8, Unsigned)
  | "string"  -> String
```

#### Why we use a dedicated `types` section

1. Every keyword listed in `types` is classified as `TOK_TYPE_KW` (not `TOK_IDENT`) and matched by the built-in PEG atom `type_keyword` — which directly evaluates its template to the Core IL type node.
2. `pirboot` automatically registers every `types` keyword as a `SYM_TYPE` in global scope, so `SizeOf(integer)`, `AlignOf(real)`, `Low(char)`, `High(integer)`, and `is_type` guards work automatically without extra grammar rules.
3. Because `case_sensitive = false`, `"integer"` matches `integer`, `Integer`, and `INTEGER`.

#### All Core IL type templates available for `types`

| Core IL Template | PIR Machine Type | Typical Language Types |
| :--- | :--- | :--- |
| `Void` | `void` | `void`, `unit` |
| `Bool` | `i8` (`0`/`1`) | `bool`, `boolean` |
| `Int(bits, Signed\|Unsigned)` | `i8`, `i16`, `i32`, `i64`, `i128` | `i8`..`i128`, `u8`..`u128`, `byte`, `char`, `integer`, `int` |
| `IPtr(Signed\|Unsigned)` | `iptr` (16/32/64-bit per target) | `isize`, `usize`, `intptr_t`, `ptrint` |
| `Float(16\|32\|64)` | `f16`, `f32`, `f64` | `f16`/`half`, `f32`/`single`/`float`, `f64`/`double`/`real` |
| `Ptr(T)` | `ptr` | `Ptr(Void)` (`void*`/`pointer`/`address`), `Ptr(Int(8, Unsigned))` (`pchar`/`cstr`) |
| `String` | `ptr` (`CStr`) or `(ptr, iptr)` slice struct (`Slice`) | `string`, `str` |
| `Slice(T)` | `@__slice_<T>` (struct: `ptr`, `iptr`) | `[]u8`, `bytes` |
| `TupleTy([T1, T2, ...])` | `@__tuple_N` (struct: `T1`, `T2`, ...) | `(i32, i32)` multi-value returns & pairs |
| `StructTy(fields, packed)` / `UnionTy(fields)` | `@__anon_s_N` / `@__anon_u_N` | Anonymous inline structs/unions & tagged-union ADTs |

---

### Step 4: Expressions & Pratt `operators`

Instead of writing five layers of left-factored grammar rules (`rel_expr` → `add_expr` → `mul_expr` → `unary_expr` → `postfix_expr`), PML provides a declarative **Pratt precedence-climbing table**:

```pml
operators expr
  | 11 postfix : "(" args:(expr sep ",") ")"    -> Call(lhs, args)
               | "[" idxs:(expr sep+ ",") "]"   -> @IndexList(lhs, idxs)
               | "." field:word                 -> Field(lhs, field)
  | 10 prefix  : "not" -> UnOp(LogNot, rhs)
               | "-"   -> UnOp(Neg, rhs)
               | "+"   -> UnOp(Pos, rhs)
  |  9 left    : "*"   -> BinOp(Mul, lhs, rhs)
               | "/"   -> BinOp(FDiv, lhs, rhs)
               | "div" -> BinOp(Div, lhs, rhs)
               | "mod" -> BinOp(Rem, lhs, rhs)
               | "and" -> BinOp(LogAnd, lhs, rhs)
  |  8 left    : "+"   -> BinOp(Add, lhs, rhs)
               | "-"   -> BinOp(Sub, lhs, rhs)
               | "or"  -> BinOp(LogOr, lhs, rhs)
  |  7 non     : "="   -> BinOp(Eq, lhs, rhs)
               | "<>"  -> BinOp(Ne, lhs, rhs)
               | "<"   -> BinOp(Lt, lhs, rhs)
               | "<="  -> BinOp(Le, lhs, rhs)
               | ">"   -> BinOp(Gt, lhs, rhs)
               | ">="  -> BinOp(Ge, lhs, rhs)
```

#### Why each element in `operators expr` is written this way

- **Numbers `11` down to `7`:** Higher precedence numbers bind tighter (valid range `0..63`). By default, `operators expr` uses the grammar rule `expr_atom` for primary expressions (you can override this with `operators expr atom = primary`).
- **Band `11 postfix`:**
  - `lhs` is bound automatically to the expression parsed so far.
  - `"(" args:(expr sep ",") ")"` parses 0 or more comma-separated arguments and builds `Call(lhs, args)`.
  - `"[" idxs:(expr sep+ ",") "]"` requires 1+ comma-separated indices (`sep+`) so both `v[i]` and multi-dimensional Pascal `m[i, j]` parse cleanly into `@IndexList(lhs, idxs)`, which we will unpack in Step 6.
  - `"." field:word` uses `word` instead of `ident`! Why? Because `word` matches `TOK_IDENT | TOK_TYPE_KW` — so even if a record has a field named `string` or `char` (words from `types`), `r.string` parses without error.
- **Band `10 prefix`:** `rhs` is bound automatically to the operand parsed at precedence `10`, so `not not b` and `--x` chain right-recursively.
- **Band `9 left`:**
  - `/` emits `BinOp(FDiv, lhs, rhs)` (always promotes operands to `f64` and emits `fdiv.f64`, matching Pascal's real division!), whereas `div` emits `BinOp(Div, lhs, rhs)` (integer division).
  - `and` sits in band `9` (tighter than `=`/`<>`/`<` in band `7`), matching classic Pascal precedence. `LogAnd` / `LogOr` automatically emit short-circuit control flow on `Bool` operands and bitwise `and`/`or` on integers!
- **Band `7 non`:** `non` (non-associative) forbids chaining two operators at the *same* precedence band (`a < b < c` is rejected), while still allowing lower-precedence operators (if your language has `&&` at band `4` or `? :` at band `2`, `a == b && c == d` works seamlessly!).

#### Other `operators` options available for your own language

- **Right-associative & mixfix/ternary operators (`right`):**
  The PEG pattern in an infix arm can capture extra expressions between `lhs` and `rhs`! For example, C/JS/Rust-style ternary `c ? t : e` is a single line:
  ```pml
  | 2 right : "?" t:expr ":" -> Ternary(lhs, t, rhs)
  ```
- **Method calls, slicing, deref, and casts in `postfix`:**
  Because arms within a band use ordered choice, put more specific patterns first:
  ```pml
  | 12 postfix : "." meth:word "(" args:(expr sep "," trailing) ")" -> @MethodCall(lhs, meth, args)
               | "." field:word                                     -> Field(lhs, field)
               | "[" lo:expr? ".." hi:expr? "]"                     -> SliceExpr(lhs, lo ?? None, hi ?? None)
               | "[" idx:expr "]"                                   -> Index(lhs, idx)
               | ".*"                                               -> Deref(lhs)
               | "as" t:ty                                          -> Cast(t, lhs)
  ```
- **Explicit overflow / shift / rotate / bitwise operators:**
  - `AddWrap` / `SubWrap` / `MulWrap` (Zig `+%`, `-%`, `*%`), `AddTrap` / `SubTrap` / `MulTrap`
  - `BitAnd`, `BitOr`, `BitXor`, `Shl`, `Shr` (signed arithmetic / unsigned logical), `ShrU` (Java/JS `>>>` always logical), `RotL`, `RotR`, `Min`, `Max`
  - Prefix `UnOp(BitNot, rhs)` (`~x`), `AddrOf(rhs)` (`&x` or `@x`)
- **Sub-precedence calls (`expr@prec`) & Pratt type tables (`operators ty`):** Inside grammar rules, write `expr@8` to parse an expression stopping before any operator below precedence `8`. You can also declare a second `operators ty atom = ty_atom` table to parse postfix (`T*`, `T[]`) and right-associative (`T -> R`) types cleanly without left recursion!
- **Tuple indexing:** `"." idx:int_lit -> TupleGet(lhs, idx)` accesses positional tuple fields (`p.0`, `p.1`).

Now add `expr_atom` (in the `grammar` section) for primary expressions:

```pml
expr_atom =
  | "odd"  "(" e:expr ")" -> BinOp(Ne, BinOp(Rem, e, LitInt(2)), LitInt(0))
  | "sqr"  "(" e:expr ")" -> @Sqr(e)
  | "succ" "(" e:expr ")" -> BinOp(Add, e, LitInt(1))
  | "pred" "(" e:expr ")" -> BinOp(Sub, e, LitInt(1))
  | "(" e:expr ")"        -> e
  | "true"                -> LitBool(true)
  | "false"               -> LitBool(false)
  | n:float_lit           -> LitFloat(n)
  | n:int_lit             -> LitInt(n)
  | s:string_lit          -> LitStr(s)
  | id:ident              -> Ident(id)
```

Notice how `odd`, `succ`, and `pred` lower directly to Core IL right inside the grammar template (no runtime helper needed!), while `sqr(e)` emits `@Sqr(e)` so Step 9 can desugar it hygienically without evaluating `e` twice.

> **Other primary expressions for your own language:** `LitChar(c)`, `LitNull` (`null`/`nil`), `ArrayLit(elems)` (`[1, 2, 3]`), `TupleLit(elems)` (`(a, b)`), `StructLit(ty, fields)` with `FieldInit(name, val)` (`Point { x: 1, y: 2 }` — also accepts inline `StructTy`/`UnionTy`!), `SliceLit(ty, ptr, len)`, `Lambda(params, ret, body, cc)` (non-capturing anonymous functions), `VolatileLoad(ptr)` (MMIO reads), `SizeOf(ty)`, `AlignOf(ty)`, `BitCast(ty, expr)`, `BlockExpr(stmts, res)`, and `Intrinsic(Op, args)` (see Step 9 and [`docs/PML.md`](./PML.md#116-intrinsicop-args-reference)).

---

### Step 5: Program Entry Point & `grammar` Fundamentals

Every `.pml` file needs `grammar start = <entry_rule>`. For Pascal-S:

```pml
grammar start = program

program =
  | "program" ident prog_header_files? ";" decls:section* body:compound "."
    -> Module([
         ..decls,
         Func(name="main", params=[], ret=Int(32, Signed),
              body=Block([body, Return(LitInt(0))]),
              cc=C, linkage=Export)
       ])

prog_header_files =
  | "(" (ident sep+ ",") ")" -> None

compound =
  | "begin" stmts:(stmt sep ";" trailing) "end" -> Block(stmts)
```

#### Why each piece is here

- **`prog_header_files?`:** Standard Pascal-S allows `program Foo(output);` or `program Foo(input, output);` or bare `program Foo;`. Making `prog_header_files` optional with `?` accepts all three and discards the file list by returning `None`.
- **`Module([ ..decls, Func(name="main", ...) ])`:**
  - The root AST node returned by `start` **must** be `Module(decls)`.
  - `decls:section*` collects a list of sections (where `const`/`type`/`var` sections themselves return lists!). The universal splice `..decls` **recursively flattens** nested lists and **drops `None`/`NULL`** automatically.
  - Pascal-S has no explicit `main` function — execution starts at the final `begin ... end.` block. So our template wraps `body` in an exported C-ABI `main` procedure returning `i32` (`0`).
  - *(For C-, Rust-, Go-, or Zig-style languages that write an explicit `fn main()`, your `program` rule is even simpler: `decls:top_decl* -> Module([..decls])`, marking `main` with `cc=C, linkage=Export` in `func_decl`!)*
- **`(stmt sep ";" trailing)`:** Pascal uses `;` as a statement *separator* (not terminator), yet programmers frequently write a trailing `;` before `end`. Adding `trailing` allows both `begin a := 1; b := 2 end` and `begin a := 1; b := 2; end` cleanly!

#### All PEG combinators & template tools available in `grammar`

| PEG Combinator | Meaning | Example Use |
| :--- | :--- | :--- |
| `"lit"` | Exact token match (keyword, symbol, or contextual word) | `"begin"`, `":="`, `"packed"` |
| `ident` / `word` / `type_keyword` | Identifier / ident-or-type-kw / type keyword | `name:ident`, `field:word`, `t:type_keyword` |
| `int_lit` / `float_lit` / `string_lit` / `char_lit` | Literal token atoms | `n:int_lit`, `s:string_lit` |
| `INDENT` / `DEDENT` / `NEWLINE` / `EOF` | Layout & end-of-file atoms (`layout = Indented`) | `":" NEWLINE INDENT body:stmt+ DEDENT` |
| `x:e` | Capture result of `e` as `x` | `c:expr`, `body:compound` |
| `e?` / `e*` / `e+` | Optional (`NULL` if absent) / 0+ list / 1+ list | `ret:("->" ty)?`, `stmts:stmt*` |
| `(e sep d [trailing])` / `(e sep+ d [trailing])` | 0+ or 1+ separated list; `d` may be a string (`","`) **or any PEG atom** (e.g., `NEWLINE` or `("," \| ";")`) | `(stmt sep (";" \| NEWLINE) trailing)` |
| `(a \| b)` | Inline ordered choice | `("in" "out" \| "out")` |
| `&e` / `!e` | Zero-width positive / negative lookahead | `"when" !"others"` (Ada `case`) |

| Template Tool | Meaning | Example Use |
| :--- | :--- | :--- |
| `Node(a, b)` / `Node(slot=a)` | Positional or named-slot Core IL node | `Func(name=n, params=ps, ret=r, body=b, cc=Internal, linkage=Private)` |
| `@Sugar(a, b)` | Custom sugar node to desugar in `rewrite` | `@ForTo(v, lo, hi, b)` |
| `[a, ..xs]` | List with recursive splice `..xs` (drops `None`/`NULL`) | `[Param("self", Ptr(Named(T)), ByVal), ..ps]` |
| `a ?? b` | Optional fallback (uses `b` if `a` is `NULL` or `None`) | `ret:("->" ty)?` → `ret ?? Void` (avoids duplicate grammar arms!) |
| `concat(a, b, ...)` | Pure symbol/string composition | `concat(owner, "__", meth)` |
| `$name` | Hygienic unique identifier per rule application | `Let($cur, Infer, lo)` |

---

### Step 6: Declarations (`const`, `type`, `var`) & Structural List Unpacking

Now add Pascal-S's declaration sections:

```pml
section =
  | "const" cs:const_def+  -> cs
  | "type"  ts:type_def+   -> ts
  | "var"   vs:var_group+  -> vs
  | fn:subprog_def         -> fn

const_def =
  | name:ident "=" v:expr ";" -> ConstDecl(name, Infer, v)

type_def =
  | name:ident "=" "record" fs:(field_group sep+ ";" trailing) "end" ";"
    -> TypeStruct(name=name, fields=[..fs], packed=false)
  | name:ident "=" "(" items:(enum_item sep+ ",") ")" ";"
    -> TypeEnum(name, items)
  | name:ident "=" t:ty ";"
    -> TypeAlias(name, t)

enum_item =
  | name:ident -> EnumItem(name, None)

field_group =
  | names:(word sep+ ",") ":" t:ty -> @FieldGroup(names, t)

ty =
  | "array" "[" dims:(dim_range sep+ ",") "]" "of" elem:ty
    -> @ArrayDims(dims, elem)
  | t:type_keyword -> t
  | id:ident       -> Named(id)

dim_range =
  | lo:expr ".." hi:expr -> @Range(lo, hi)

var_group =
  | names:(ident sep+ ",") ":" t:ty ";" -> @GlobalGroup(names, t)
```

#### Why each declaration rule works this way

- **`ConstDecl(name, Infer, v)`:** `Infer` tells `pirboot` to infer the constant's type from `v` (`5` → `i32`, `20.0` → `f64`). Because constants are evaluated at compile time, `const N = 5;` works directly inside `array [1..N] of integer`!
- **`TypeStruct` / `TypeEnum` / `TypeAlias`:**
  - `TypeStruct(name=name, fields=[..fs], packed=false)` lays out fields with standard target C alignment. *(If your language has packed structs, pass `packed=true`; for unions, emit `TypeUnion(name, fields)`.)*
  - `TypeEnum(name, items)` registers `Fail = 0`, `Pass = 1`, `Merit = 2` in global scope. *(For explicit values like C/Rust `Red = 1`, pass `EnumItem(name, v)` instead of `None`.)*
  - `TypeAlias(name, t)` resolves aliases in multiple passes, so out-of-order type alias chains work automatically.
- **Why `@FieldGroup`, `@GlobalGroup`, and `@ArrayDims` are `@Sugar` nodes:**
  Pascal lets you write `x, y: integer` (one type shared across N names) and `array [1..2, 1..3] of integer` (N dimensions in one bracket list). Core IL expects individual `FieldDecl` / `Global` nodes and nested `ArrayRange(elem, lo, hi)` types. Rather than adding imperative loops to PML, we write pure 2-line **structural induction** rules in `rewrite`:

```pml
rewrite
  -- Unpack `x, y: integer` -> `[FieldDecl("x", ...), FieldDecl("y", ...)]`
  | @FieldGroup([], _) -> []
  | @FieldGroup([name, ..rest], t) ->
      [ FieldDecl(name, t), ..@FieldGroup(rest, t) ]

  -- Unpack `i, j, sum: integer;` -> individual Global declarations
  | @GlobalGroup([], _) -> []
  | @GlobalGroup([name, ..rest], t) ->
      [ Global(name, t, None, false), ..@GlobalGroup(rest, t) ]

  -- Unpack `array [1..2, 1..3] of integer` -> nested ArrayRange types
  | @ArrayDims([], elem) -> elem
  | @ArrayDims([@Range(lo, hi), ..rest], elem) ->
      ArrayRange(@ArrayDims(rest, elem), lo, hi)

  -- Unpack `m[i, j]` left-associatively -> @Subscript(@Subscript(m, i), j)
  | @IndexList(base, []) -> base
  | @IndexList(base, [idx, ..rest]) ->
      @IndexList(@Subscript(base, idx), rest)
```

Watch how Stage 3 (structural fixed-point rewriting) reduces `Matrix = array [1..2, 1..3] of integer`:

```text
Start:   @ArrayDims([@Range(1, 2), @Range(1, 3)], Int(32, Signed))
Pass 1:  ArrayRange(@ArrayDims([@Range(1, 3)], Int(32, Signed)), 1, 2)
Pass 2:  ArrayRange(ArrayRange(@ArrayDims([], Int(32, Signed)), 1, 3), 1, 2)
Pass 3:  ArrayRange(ArrayRange(Int(32, Signed), 1, 3), 1, 2)   <-- fixed point!
```

And here is the **real PIR v1.0.0** emitted for those declarations from `pascal_s_demo.pas`:

```asm
.type @Point, struct
    .field i32
    .field i32
.endtype

.data @g_i, i32, align 4
    .i32 0
.enddata
.data @g_v, array(5, i32), align 4
    .zero
.enddata
.data @g_m, array(2, array(3, i32)), align 4
    .zero
.enddata
```

#### Other declaration & type options for your own language

- **0-based arrays, pointers, slices, tuples, inline structs/unions, and function pointers in `ty`:**
  ```pml
  | "[" n:expr "]" t:ty                         -> Array(t, n)               -- 0-based [N]T
  | "[" "]" t:ty                                -> Slice(t)                  -- fat (ptr, iptr) slice struct
  | "*" t:ty                                    -> Ptr(t)                    -- pointer *T
  | "(" a:ty "," bs:(ty sep+ ",") ")"           -> TupleTy([a, ..bs])        -- auto-named @__tuple_N
  | "struct" "{" fs:(field_decl sep ",") "}"    -> StructTy(fs, false)       -- inline @__anon_s_N
  | "union"  "{" fs:(field_decl sep ",") "}"    -> UnionTy(fs)               -- inline @__anon_u_N
  | "fn" "(" ps:(ty sep ",") ")" ret:("->" ty)? -> FuncTy(ps, ret ?? Void, Internal)
  ```
- **Rich `Global` initializers, linkage, and module-level `Asm`:** `Global(name, ty, init, is_const, linkage)` accepts constant integer, bool, float, string, `LitNull`, and `ArrayLit` initializers, plus optional `linkage` (`Private` [default], `Export`, or `Extern`). Use `Asm(str)` for module-level raw assembly directives.
- **Arbitrary-position list rest patterns in `rewrite`:** Beyond `[head, ..tail]`, list patterns support `[..init, last]` (great for implicit returns!) and `[first, ..mid, last]`.
- **C FFI (`Extern`):** Declare external C libraries cleanly:
  ```pml
  | "extern" "fn" name:ident "(" ps:(param sep ",") ")" ret:("->" ty)? ";"
    -> Extern(name=name, link=name, params=ps, ret=ret ?? Void, cc=C, varargs=false)
  ```

---

### Step 7: Statements, Control Flow, and Hygienic Loop Desugaring

Now add Pascal-S's statements to `grammar`:

```pml
stmt =
  | b:compound                                                  -> b
  | "if" c:expr "then" t:stmt "else" e:stmt                     -> If(c, t, e)
  | "if" c:expr "then" t:stmt                                   -> If(c, t, Nop)
  | "while" c:expr "do" b:stmt                                  -> While(c, b)
  | "repeat" bs:(stmt sep ";" trailing) "until" c:expr          -> @RepeatUntil(bs, c)
  | "for" v:ident ":=" lo:expr "to" hi:expr "do" b:stmt         -> @ForTo(v, lo, hi, b)
  | "for" v:ident ":=" hi:expr "downto" lo:expr "do" b:stmt     -> @ForDownto(v, hi, lo, b)
  | "case" e:expr "of" arms:(case_arm sep+ ";" trailing) "else" def:(stmt sep ";" trailing) "end"
    -> Switch(e, arms, Block(def))
  | "case" e:expr "of" arms:(case_arm sep+ ";" trailing) "end"
    -> Switch(e, arms, Nop)
  | lhs:expr ":=" rhs:expr                                      -> Assign(lhs, rhs)
  | e:expr                                                      -> ExprStmt(e)

case_arm =
  | pats:(case_pat sep+ ",") ":" body:stmt -> CaseArm(pats, body)

case_pat =
  | lo:expr ".." hi:expr -> CaseRange(lo, hi)
  | v:expr               -> CaseVal(v)
```

#### Why the arm ordering matters in PEG

Because PEG `|` is **ordered choice** (first succeeding arm wins, never ambiguous):
1. **Dangling `else`:** Putting `"if" c:expr "then" t:stmt "else" e:stmt` *before* `"if" c:expr "then" t:stmt` binds `else` to the nearest enclosing `if` automatically.
2. **`case ... else ... end` before `case ... end`:** Similarly, put the arm with `"else"` first (or use a single arm with `def:("else" (stmt sep ";" trailing))?` and `?? Nop`).
3. **Assignment vs. call statement:** `lhs:expr ":=" rhs:expr` tries `expr` first. If `:=` doesn't follow (e.g., `Swap(a, b)`), backtracking reuses the packrat-memoized `expr` in `O(1)` time for `e:expr -> ExprStmt(e)`!

#### Desugaring `repeat`, `for..to`, and `for..downto` hygienically

Core IL has `While` and `Break`/`Continue` — so Pascal-S's three additional loop forms desugar cleanly in `rewrite`:

```pml
  | @RepeatUntil(stmts, cond) ->
      While(LitBool(true),
            Block([ ..stmts, If(cond, Break(None), Nop) ]))

  | @ForTo(v, lo, hi, body) ->
      Block([
        Let($cur, Infer, lo),
        Let($hi, Infer, hi),
        While(BinOp(Le, Ident($cur), Ident($hi)),
              Block([
                Assign(Ident(v), Ident($cur)),
                Assign(Ident($cur), BinOp(Add, Ident($cur), LitInt(1))),
                body
              ]))
      ])

  | @ForDownto(v, hi, lo, body) ->
      Block([
        Let($cur, Infer, hi),
        Let($lo, Infer, lo),
        While(BinOp(Ge, Ident($cur), Ident($lo)),
              Block([
                Assign(Ident(v), Ident($cur)),
                Assign(Ident($cur), BinOp(Sub, Ident($cur), LitInt(1))),
                body
              ]))
      ])
```

Why use `$cur` and `$hi` instead of ordinary variable names?
- **Evaluates bounds once:** Pascal specifies `lo` and `hi` are evaluated once before the loop starts.
- **Complete hygiene across nested loops:** In `for i := 1 to 2 do for j := 1 to 3 do ...`, the outer loop gets `__g0_cur`/`__g0_hi` and the inner loop gets `__g1_cur`/`__g1_hi` — zero collisions!
- **`continue`-safe:** Incrementing `$cur` *before* executing `body` ensures `continue` inside a loop can never skip the step and cause an infinite loop.

#### Other statement options available for your own language

- **Local variable bindings:** `Let(name, ty, init)` (`ty` may be `Infer`, `init` may be `None` for zero-init).
- **Labeled loops & blocks:** `Labeled(lbl, While(c, b))` or `Labeled(lbl, Block(ss))`, paired with `Break(lbl)` / `Continue(lbl)` (like Rust, Zig, Go, Java, Ada).
- **LIFO deferred cleanup:** `Defer(stmt)` (like Go/Zig/Blaise — runs automatically on block exit, `Return`, `Break`, `Continue`, and `Throw`).
- **Structured exceptions (PIR `invoke`/`resume`):** `Try(body, exn_var, catch_body)` and `Throw(expr)` (link native binaries with `runtime/pir_rt.c`).
- **Runtime assertions, traps & volatile MMIO:** `Assert(cond)` (emits PIR `trap_if`), `Trap` (emits PIR `trap`), and `VolatileStore(ptr, val)` / `VolatileLoad(ptr)` (emit PIR `[volatile]` loads/stores).
- **String `Switch`:** `Switch` works on `String` scrutinees too (emitting chained `strcmp` comparisons), not just integers/enums!

---

### Step 8: Procedures, Functions, `var` Parameters, and `@PascalFunc`

Add local declarations, parameter groups (`ByVal` vs. `ByRef`), and `procedure`/`function` definitions to `grammar`:

```pml
local_section =
  | "const" cs:local_const+ -> cs
  | "var"   vs:local_group+ -> vs

local_const =
  | name:ident "=" v:expr ";" -> Let(name, Infer, v)

local_group =
  | names:(ident sep+ ",") ":" t:ty ";" -> @LocalGroup(names, t)

param_list =
  | "(" ps:(param_group sep ";") ")" -> ps

param_group =
  | "var" names:(ident sep+ ",") ":" t:ty -> @ParamGroup(names, t, ByRef)
  | names:(ident sep+ ",") ":" t:ty       -> @ParamGroup(names, t, ByVal)

subprog_def =
  | "function" name:ident ps:param_list? ":" ret:ty ";"
    locals:local_section* body:compound ";"
    -> @PascalFunc(name, [..ps], ret, [..locals], body)
  | "procedure" name:ident ps:param_list? ";"
    locals:local_section* body:compound ";"
    -> Func(name=name, params=[..ps], ret=Void,
            body=Block([..locals, body]), cc=Internal, linkage=Private)
```

And add their three algebraic `rewrite` rules:

```pml
  | @LocalGroup([], _) -> []
  | @LocalGroup([name, ..rest], t) ->
      [ Let(name, t, None), ..@LocalGroup(rest, t) ]

  | @ParamGroup([], _, _) -> []
  | @ParamGroup([name, ..rest], t, mode) ->
      [ Param(name, t, mode), ..@ParamGroup(rest, t, mode) ]

  -- Classic Pascal-S return convention: assign to the function's own name!
  | @PascalFunc(name, params, ret, locals, body) ->
      Func(name=name, params=params, ret=ret, cc=Internal, linkage=Private,
           body=Block([
             Let(name, ret, None),
             ..locals,
             body,
             Return(Ident(name))
           ]))
```

#### Why `@PascalFunc` works even with recursion

Look at what `@PascalFunc` builds for `function Fact(k: integer): integer`:
1. `Let("Fact", Int(32, Signed), None)` allocates a local return slot `%v1` initialized to `0`.
2. `Fact := 1` and `Fact := k * Fact(k - 1)` assign to the local variable `%v1`.
3. `Fact(k - 1)` in call position resolves cleanly to the global function `@Fact` (while `Fact` in value/assignment position reads/writes `%v1`).
4. `Return(Ident("Fact"))` loads `%v1` and emits `ret`.

Here is the **real PIR v1.0.0** `pirboot` emits for `Fact`:

```asm
.proc @Fact (%arg_0: i32) : i32, cc "internal"
entry:
    %v0 = alloca i32, align 4
    %v1 = alloca i32, align 4
    store.i32 %arg_0, %v0, align 4
    store.i32 0, %v1, align 4
    %v2 = load.i32 %v0, align 4
    %v3 = const.i32 1
    %v4 = cmp_le_s.i32 %v2, %v3
    br %v4, L1, L2
L1:
    %v5 = const.i32 1
    store.i32 %v5, %v1, align 4
    jmp L3
L2:
    %v6 = load.i32 %v0, align 4
    %v7 = load.i32 %v0, align 4
    %v8 = const.i32 1
    %v9 = sub.i32 %v7, %v8 [trap_s]
    %v10 = call @Fact(%v9)
    %v11 = mul.i32 %v6, %v10 [trap_s]
    store.i32 %v11, %v1, align 4
    jmp L3
L3:
    %v12 = load.i32 %v1, align 4
    ret %v12
.endproc
```

#### Other function options for your own language

- **Explicit `return` & implicit final-expression return (Rust/Ruby/ML):** Emit `Func(...)` directly without `@PascalFunc`, mapping `"return" e:expr? ";"` → `Return(e ?? None)`. For expression-oriented bodies, a 1-line suffix list pattern turns the final expression into a return: `| @FnBody([..init, ExprStmt(last)]) -> Block([..init, Return(last)])`!
- **Delphi/Blaise `result` return variable:** Emit `Let("result", ret, None)` instead of `Let(name, ret, None)` (see [`boot/blaise.pml`](../boot/blaise.pml)). Bare `Return(None)` inside a non-void function even loads `result` automatically!
- **Methods on structs (`fn Vec2.dot(...)`):** Use `name=Qual(owner, meth)` (mangled as `Vec2__dot`) and prepend `Param("self", Ptr(Named(owner)), ByVal)` — inside methods, unqualified field names automatically resolve to `self.<field>`!
- **First-class function pointers, non-capturing `Lambda`, and nested declarations:** Pass functions or `Lambda(params, ret, body, cc)` (with either a `Block` or single expression body) to `FuncTy(...)` parameters and call them with `Call(cb, args)`; `pirboot` automatically hoists lambdas (as well as any nested `Func`, `TypeStruct`, `TypeUnion`, `TypeEnum`, `TypeAlias`, or `ConstDecl` inside a `Block`) to module scope and emits deduplicated PIR `.sig @__sig_N` + `call_indirect`!

---

### Step 9: Hygienic Expression Sugar (`BlockExpr`) and Type-Shape Guards (`when`)

Two `@Sugar` nodes remain: `@Sqr(e)` and `@Subscript(base, idx)`.

#### 1. Hygienic expression desugaring with `BlockExpr`

If you naively wrote `| @Sqr(x) -> BinOp(Mul, x, x)`, then `sqr(Fact(4))` would call `Fact(4)` **twice**! Core IL's `BlockExpr(stmts, result)` lets you bind a hygienic temporary *inside an expression*:

```pml
  -- Hygienic sqr(x): evaluates x exactly once using BlockExpr
  | @Sqr(x) ->
      BlockExpr([ Let($v, Infer, x) ], BinOp(Mul, Ident($v), Ident($v)))
```

> **Tip for other languages:** `BlockExpr` combined with `TypeOf(expr)` lets you desugar *any* expression-level sugar purely declaratively — such as C/JS prefix `++x` (evaluating `AddrOf(x)` once!), `a[f()] += 1`, or Rust/Zig value-producing block expressions!

#### 2. Type-directed rewriting with `when` guards

In Pascal-S:
- Arrays already declare their lower bound (`array [1..N]` → `ArrayRange` with `array_base = Explicit`), so `v[1]` automatically subtracts `1` in PIR emission.
- Strings (`msg := 'Pascal-S'`), however, are stored as 0-based `CStr` buffers while Pascal-S indexes them **1-based** (`msg[1]` = `'P'`).

During parsing, `x[i]` looks identical whether `x` is an array or a string. Adding a `when` clause moves the rule to **Stage 4** (after declaration collection and scope-aware type inference):

```pml
  -- Pascal strings are 1-based: subtract 1 when indexing a String
  | @Subscript(base, idx) when base : String ->
      Index(base, BinOp(Sub, idx, LitInt(1)))

  -- Arrays and pointers keep their declared Index semantics
  | @Subscript(base, idx) when base : Array(_) | Ptr(_) ->
      Index(base, idx)
```

After Stage 4 finishes, `pirboot` enforces the **zero-`@Sugar` invariant**: if any `@Sugar` node was not matched (for example, indexing an unsupported type or misspelling a tag), `pirboot` fails immediately with the exact source line and column.

#### All `when` guard & `Intrinsic` options for your own language

- **Structural comparison guards (`==` / `!=`, Phase 1):**
  Compare pattern variables against other variables or AST patterns before semantic analysis:
  ```pml
  | Assign(a, b) when a == b       -> Nop
  | @Tail(s)     when s != Return(_) -> ...
  ```
- **Type-shape patterns (Phase 2):**
  - Primitives & categories: `_`, `Void`, `Bool`, `String`, `FuncTy`, `Numeric` (`Int|Float`), `Aggregate` (`Struct|Union|Array|Slice`), `Scalar`
  - Width/signedness filters: `Int`, `Int(32, Signed)`, `Int(128, _)`, `Int(_, Unsigned)`, `Float`, `Float(16)`, `Float(64)`
  - Compound patterns, name binders & type-node binders: `Ptr(P)`, `Slice(P)`, `Array(P)`, `Struct(T)` / `Struct("Name")`, `Union(T)`, `Enum(T)`. A bare type variable like `E` in `when s : Slice(E)` binds `E` as a usable Core IL `NODE_TY_*` node — so `| @ElemSize(s) when s : Slice(E) -> SizeOf(E)` works directly!
- **Boolean combinators:**
  - Disjunction: `when x : Array(_) | Slice(_) | String`
  - Negation: `when f : !FuncTy`
  - Conjunction: `when a : Int and b : Float`
- **Symbol-kind predicates (`is_type`, `is_func`, `is_const`, `is_var`):**
  For languages where `T(x)` is a cast if `T` is a type name and a call if `T` is a function, disambiguate it in one declarative rule:
  ```pml
  | Call(Ident(tname), [arg]) when tname : is_type -> Cast(Named(tname), arg)
  ```
- **Method dispatch on struct values & pointers:**
  ```pml
  | @MethodCall(recv, meth, args) when recv : Struct(T)      -> Call(Qual(T, meth), [AddrOf(recv), ..args])
  | @MethodCall(recv, meth, args) when recv : Ptr(Struct(T)) -> Call(Qual(T, meth), [recv, ..args])
  ```
- **Language-agnostic `Intrinsic(op, args)`:**
  Pascal-S happens to use built-in names `write`/`writeln`/`ord`/`chr`/`abs` that `pirboot` recognizes directly, **but your own language does not have to use Pascal names!** Map whatever syntax you want (e.g. `print(...)`, `len(x)`, `@popcnt(x)`, `min(a, b)`) to `Intrinsic(Op, args)`:
  - Output: `Print`, `Println`
  - Containers: `Len`, `Low`, `High`
  - Math: `Abs`, `Sqrt`, `Floor`, `Ceil`, `Round`, `Trunc`, `Min`, `Max`
  - Bitops: `Clz`, `Ctz`, `PopCnt`, `BSwap`, `BitRev`, `RotL`, `RotR`
  - Memory & strings & CLI: `Alloc`, `Free`, `MemZero`, `MemCopy`, `IntToStr`, `FloatToStr`, `StrToInt`, `StrToFloat`, `ArgCount`, `ArgStr`

---

### Step 10: Compiling, Inspecting, Verifying, and Running Pascal-S

With all steps combined in [`tests/pirboot/pascal_s.pml`](../tests/pirboot/pascal_s.pml), compile and run [`tests/pirboot/pascal_s_demo.pas`](../tests/pirboot/pascal_s_demo.pas):

```sh
# 1. Build pirboot and pirc
make pirboot pirc

# 2. (Optional) Inspect every intermediate stage while developing your spec
./build/pirboot tests/pirboot/pascal_s.pml tests/pirboot/pascal_s_demo.pas --dump-tokens | head -n 15
./build/pirboot tests/pirboot/pascal_s.pml tests/pirboot/pascal_s_demo.pas --dump-ast    | head -n 25
./build/pirboot tests/pirboot/pascal_s.pml tests/pirboot/pascal_s_demo.pas --dump-ir     | head -n 25

# 3. Compile Pascal-S -> PIR v1.0.0 HIR
./build/pirboot tests/pirboot/pascal_s.pml tests/pirboot/pascal_s_demo.pas -o build/pascal_s.pir

# 4. Verify PIR v1.0.0 HIR conformance
./build/pirc --verify-hir build/pascal_s.pir

# 5. Execute in pirc's reference LIR sanitizer interpreter
./build/pirc --interp -O2 build/pascal_s.pir

# 6. Compile to a native executable and run
./build/pirc -O2 -c build/pascal_s.pir -o build/pascal_s.o
cc build/pascal_s.o -o build/pascal_s -lm
./build/pascal_s
```

Both `--interp` and the native binary (`-O0` and `-O2`) produce the exact same output:

```text
fact5=120 gcd=6
swap=25,10
sumsq=55 v3=9
mat=11,23
pt=7,4 rep=5 avg=12.5
grade=2 ch1=80 ch8=83
```

> **Multi-file programs & exceptions:** Pass multiple source files directly on the CLI (`./build/pirboot spec.pml lib.src main.src -o out.pir`) to merge top-level `Module` declarations automatically. If your language uses `Try`/`Throw`, link `runtime/pir_rt.c` alongside your `.o` file (`cc out.o runtime/pir_rt.c -o out -lm`).

---

## Where to Go Next

* **Full PML Reference & Formal EBNF:** [`docs/PML.md`](./PML.md)
* **Production Stage-0 Bootstrap Specs in This Repo:**
  * [`boot/blaise.pml`](../boot/blaise.pml) — Blaise (Object Pascal) self-hosting bootstrapper
  * [`boot/ada.pml`](../boot/ada.pml) — Ada 83 bootstrapper (contextual `pragma Import`, `A(I)` call-vs-index disambiguation)
  * [`boot/m2.pml`](../boot/m2.pml) — Modula-2 (MacMETH PIM4) bootstrapper
  * [`boot/oberon.pml`](../boot/oberon.pml) — Oberon-07 (Project Oberon 2013) pure-PML direct compiler bootstrapper (zero Stage-0 compiler)
* **Feature-Showcase Specs in `tests/pirboot/`:**
  * [`tests/pirboot/indent_lang.pml`](../tests/pirboot/indent_lang.pml) — Indentation-sensitive Python-style syntax (`layout = Indented`) + `Defer`
  * [`tests/pirboot/pml_power.pml`](../tests/pirboot/pml_power.pml) — Modular `include`, multi-file sources, `string_repr = Slice`, `Try`/`Throw`, `FuncTy`/`call_indirect`, `BlockExpr`/`TypeOf`, `BitCast`, `Intrinsic`, and `is_type`
  * [`tests/pirboot/pml_general.pml`](../tests/pirboot/pml_general.pml) — `layout = Newlines` + `line_continue`, custom `token` regexes + fallback-safe `char_lit`, Ada/Intel int bases, `operators ty`, `[..init, last]` / `[first, ..mid, last]`, `when ==`/`!=`, `TPAT_VAR` type binding, tuples, inline `StructTy`/`UnionTy` ADTs, `Lambda` & nested `Func` hoisting, `i128`, `f16`, `VolatileLoad`/`VolatileStore`, and module-level `Asm`
