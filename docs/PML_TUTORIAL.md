# Building a Pascal-S Frontend in PML — Step-by-Step Tutorial

This tutorial walks step by step through writing a complete, purely declarative **PML** specification (`.pml`) for **Pascal-S** — Niklaus Wirth's classic 1975 teaching subset of Pascal — and compiling Pascal-S programs straight into verified **PIR v1.0.0 HIR** via **`pirboot`**.

> **Reference Material:** For the full formal specification of every PML section, Core IL node, `Intrinsic`, and EBNF grammar rule, see [`docs/PML.md`](./PML.md).  
> **Live-Tested Files:** The complete specification and demo program built in this tutorial live in [`tests/pirboot/pascal_s.pml`](../tests/pirboot/pascal_s.pml) and [`tests/pirboot/pascal_s_demo.pas`](../tests/pirboot/pascal_s_demo.pas), and are verified end-to-end by `make test-pirboot`.

---

## Part 1: Introducing Pascal-S

**Pascal-S** (*"Pascal-S: A Subset and its Implementation"*, Niklaus Wirth, 1975) strips standard Pascal down to a crisp, self-contained imperative language while preserving every signature Pascal design element. Because Pascal-S has real syntactic quirks — case-insensitivity, multi-name declarations, explicit array bounds, multi-dimensional `a[i, j]` indexing, `var` pass-by-reference parameters, assigning to a function's own name to return a value, and 1-based string indexing — it is an ideal showcase for building a frontend declaratively in PML.

### 1.1. Core Elements of Pascal-S

1. **Case-Insensitive Lexical Rules & Comments:**
   Keywords and identifiers ignore case (`BEGIN`, `Begin`, and `begin` are identical). Comments use `{ ... }` or `(* ... *)`. Strings use single quotes with doubled quotes for escaping (`'it''s'`).

2. **Program Structure:**
   Every program has a header, optional declaration sections (`const`, `type`, `var`, `procedure`, `function`), and a main `begin ... end.` block:
   ```pascal
   program Example(output);
   const N = 5;
   type  IntVec = array [1..N] of integer;
   var   i: integer;
   begin
     writeln('Hello from Pascal-S')
   end.
   ```

3. **Types:**
   - **Primitives:** `integer` (32-bit signed), `real` (64-bit IEEE float), `boolean`, `char`, and `string` (for literals and output).
   - **Enumerations:** `type Grade = (Fail, Pass, Merit);`
   - **Records:** `type Point = record x, y: integer; end;`
   - **Explicit-Bound & Multi-Dimensional Arrays:** `array [1..5] of integer` and `array [1..2, 1..3] of integer`, indexed as `v[i]` and `m[i, j]`.

4. **Grouped Declarations:**
   Multiple variables, record fields, or parameters can share a single type annotation:
   ```pascal
   var i, j, sum: integer;
   ```

5. **Procedures and Functions:**
   - Parameters pass **by value** by default, or **by reference** when prefixed with `var`:
     ```pascal
     procedure Swap(var x, y: integer);
     ```
   - Functions return a value by **assigning to the function's own name** — even while calling themselves recursively:
     ```pascal
     function Fact(k: integer): integer;
     begin
       if k <= 1 then Fact := 1
       else Fact := k * Fact(k - 1)
     end;
     ```

6. **Control Flow:**
   - Compound blocks: `begin s1; s2; s3 end` (semicolons separate statements)
   - Conditionals: `if cond then stmt [else stmt]`
   - Multi-way branches: `case score of 0..49: ...; 50..79: ... else ... end`
   - Loops: `while cond do stmt`, `repeat s1; s2 until cond`, `for i := lo to hi do stmt`, and `for i := hi downto lo do stmt`

7. **Classic 4-Level Pascal Operator Precedence:**
   Unlike C, Pascal puts `and` at multiplicative precedence and `or` at additive precedence — both tighter than relational comparisons (`=` / `<>` / `<` / `<=` / `>` / `>=`):
   1. Unary prefix: `not`, `-`, `+`
   2. Multiplying: `*`, `/` (real division), `div` (integer division), `mod`, `and`
   3. Adding: `+`, `-`, `or`
   4. Relational (non-associative): `=`, `<>`, `<`, `<=`, `>`, `>=`

8. **Predeclared Helpers & 1-Based Strings:**
   Standard helpers include `write`/`writeln`, `odd(x)`, `sqr(x)`, `succ(x)`, `pred(x)`, `ord(x)`, `chr(x)`, `abs(x)`, `trunc(x)`, `round(x)`. Pascal strings are **1-indexed**: for `msg := 'Pascal-S'`, `msg[1]` is `'P'` and `msg[8]` is `'S'`.

### 1.2. Target Demo Program

By the end of this tutorial, our `.pml` file will compile [`tests/pirboot/pascal_s_demo.pas`](../tests/pirboot/pascal_s_demo.pas) verbatim into PIR v1.0.0 and execute it both under `pirc --interp` and as a native binary:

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

## Part 2: Building `pascal_s.pml` Step by Step

Before writing the first line, keep PML's **5-stage purely declarative pipeline** in mind (there are no mutable variables, loops, or imperative code anywhere inside a `.pml` file):

```text
Pascal-S source
  ──▶ [1. Lexer]              `lexer` + `policy` + auto-harvested punctuators
  ──▶ [2. PEG + Pratt Parser] `grammar` + `operators` -> Core IL + @Sugar AST
  ──▶ [3. Structural Rewrite] Fixed-point algebraic desugaring (unguarded `rewrite`)
  ──▶ [4. Sema & Typed Rewrite] Type/layout resolution + `when`-guarded `rewrite`
  ──▶ [5. PIR Emitter]        Core IL + `policy` -> verified PIR v1.0.0 HIR
```

---

### Step 1: Minimal Skeleton (`language`, `policy`, `lexer`, and `program`)

Start with the language header, semantic `policy`, lexical rules, and the top-level `program` grammar rule.

```pml
language "pascal-s"

policy
  case_sensitive   = false      -- `BEGIN` == `begin`, `Fact` == `fact`
  int_overflow     = Trap       -- Checked integer overflow -> PIR [trap_s]
  int_div          = Trap       -- Division by zero traps -> PIR [trap]
  shift_oob        = Mask
  default_cc       = Internal
  aggregate_pass   = ByValue    -- Records/arrays pass by value unless `var`
  string_repr      = CStr       -- NUL-terminated C strings
  array_base       = Explicit   -- Honor declared lower bounds (`array [1..N]`)
  implicit_widen   = true
  auto_deref_field = true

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

Notice two declarative conveniences already at work:
- **Zero manual punctuator tables:** Symbols like `:=`, `<>`, `<=`, `..`, `;`, and `.` are harvested automatically from `operators` and `grammar` and matched longest-first.
- **Range-safe default floats:** Because we omit `float_lit`, `pirboot`'s built-in float scanner recognizes `20.0` while guaranteeing `1..N` lexes as `1`, `..`, `N` (never misreading `1.` as a float!).

Now add the minimal `program` entry rule that wraps Pascal-S's main `begin ... end.` block inside an exported C-ABI `main` function returning `0`:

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

Look closely at `[..decls, Func(...)]`:
- `decls:section*` captures a list of declaration sections (which may themselves be nested lists).
- The universal splice `..decls` flattens nested lists recursively and drops any `None` entries cleanly.
- `(stmt sep ";" trailing)` handles Pascal's semicolon-separated statements *and* gracefully accepts an optional trailing semicolon before `end`.

---

### Step 2: Built-In `types` and Classic Pascal `operators`

Next, map Pascal-S's five built-in type names to Core IL types:

```pml
types
  | "integer" -> Int(32, Signed)
  | "real"    -> Float(64)
  | "boolean" -> Bool
  | "char"    -> Int(8, Unsigned)
  | "string"  -> String
```

Because `case_sensitive = false`, `"integer"` matches `integer`, `INTEGER`, and `Integer` automatically. Every entry matches the PEG atom `type_keyword`.

Now express Pascal-S's classic 4-level operator precedence plus postfix calls, indexing, and field access using a single Pratt `operators` table:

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

Notice how each Pascal detail maps cleanly to PML:
- **`/` vs `div`:** `/` emits `BinOp(FDiv, lhs, rhs)` (always promotes operands to `f64` and emits `fdiv.f64`), whereas `div` emits integer division `BinOp(Div, lhs, rhs)`.
- **`7 non`:** Relational operators are non-associative, rejecting `a < b < c` while still permitting `a = b` inside higher-precedence parenthesized `(i >= 4) and odd(i)`.
- **`"." field:word`:** Using `word` instead of `ident` lets a record contain fields whose names happen to match a type name (like `r.string`).
- **`@IndexList(lhs, idxs)`:** Pascal allows multi-dimensional indexing `m[i, j]`, so the grammar captures a comma-separated list `idxs` into a `@IndexList` sugar node that we will unpack in `rewrite`!

Pair the `operators expr` table with its primary atom rule `expr_atom`:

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

---

### Step 3: `const`, `type`, `var` Declarations & Recursive List Unpacking

Now add top-level declaration sections to the grammar:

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

Look at the three `@Sugar` nodes we introduced here: `@FieldGroup`, `@GlobalGroup`, and `@ArrayDims`. Because Core IL expects one `FieldDecl` per field, one `Global` per variable, and nested `ArrayRange(elem, lo, hi)` nodes, we unpack them purely algebraically in `rewrite`:

```pml
rewrite
  -- Unpack `x, y: integer` into `[FieldDecl("x", ...), FieldDecl("y", ...)]`
  | @FieldGroup([], _) -> []
  | @FieldGroup([name, ..rest], t) ->
      [ FieldDecl(name, t), ..@FieldGroup(rest, t) ]

  -- Unpack `i, j, sum: integer;` into individual Global declarations
  | @GlobalGroup([], _) -> []
  | @GlobalGroup([name, ..rest], t) ->
      [ Global(name, t, None, false), ..@GlobalGroup(rest, t) ]

  -- Unpack `array [1..2, 1..3] of integer` into nested `ArrayRange` types
  | @ArrayDims([], elem) -> elem
  | @ArrayDims([@Range(lo, hi), ..rest], elem) ->
      ArrayRange(@ArrayDims(rest, elem), lo, hi)

  -- Unpack `m[i, j]` left-associatively into `@Subscript(@Subscript(m, i), j)`
  | @IndexList(base, []) -> base
  | @IndexList(base, [idx, ..rest]) ->
      @IndexList(@Subscript(base, idx), rest)
```

Trace `@ArrayDims([@Range(1, 2), @Range(1, 3)], Int(32, Signed))`:
1. Iteration 1 → `ArrayRange(@ArrayDims([@Range(1, 3)], Int(32, Signed)), 1, 2)`
2. Iteration 2 → `ArrayRange(ArrayRange(@ArrayDims([], Int(32, Signed)), 1, 3), 1, 2)`
3. Iteration 3 → `ArrayRange(ArrayRange(Int(32, Signed), 1, 3), 1, 2)` (fixed point!)

And trace `@IndexList(Ident("m"), [i, j])`:
1. Iteration 1 → `@IndexList(@Subscript(Ident("m"), i), [j])`
2. Iteration 2 → `@IndexList(@Subscript(@Subscript(Ident("m"), i), j), [])`
3. Iteration 3 → `@Subscript(@Subscript(Ident("m"), i), j)` (fixed point!)

No loops, no helper functions in C — just two-line structural induction rules.

---

### Step 4: Statements, Control Flow, and Hygienic Loop Desugaring

Add Pascal-S's statements to `grammar`:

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

Notice PEG ordered choice solving two classic parsing problems cleanly:
1. **Dangling `else`:** Putting `"if" c:expr "then" t:stmt "else" e:stmt` *before* `"if" c:expr "then" t:stmt` binds `else` to the innermost `if` automatically.
2. **Assignment vs. procedure call:** `lhs:expr ":=" rhs:expr` appears *before* `e:expr`; if no `:=` follows, packrat memoization reuses the already-parsed `expr` in `O(1)` time!

Now desugar `repeat..until`, `for..to`, and `for..downto` in `rewrite` using **hygienic `$gensym` variables**:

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

Why is `$cur` / `$hi` so important?
- Pascal requires the loop bounds `lo` and `hi` to be evaluated **once** before entering the loop.
- Nested `for i := 1 to 2 do for j := 1 to 3 do ...` gets distinct fresh identifiers (`__g0_cur`/`__g0_hi` vs. `__g1_cur`/`__g1_hi`), so nested loops can never collide.
- Incrementing `$cur` *before* `body` ensures `continue` inside a loop body can never skip the step!

---

### Step 5: Procedures, Functions, `var` Parameters, and Function-Name Return

Add local declarations, parameter lists (with `var` pass-by-reference), and `procedure`/`function` definitions to `grammar`:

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

Now add the three algebraic rewrite rules:

```pml
  | @LocalGroup([], _) -> []
  | @LocalGroup([name, ..rest], t) ->
      [ Let(name, t, None), ..@LocalGroup(rest, t) ]

  | @ParamGroup([], _, _) -> []
  | @ParamGroup([name, ..rest], t, mode) ->
      [ Param(name, t, mode), ..@ParamGroup(rest, t, mode) ]

  -- Classic Pascal-S function return convention:
  -- declare a hidden local variable with the function's own name,
  -- execute the body, and return that variable!
  | @PascalFunc(name, params, ret, locals, body) ->
      Func(name=name, params=params, ret=ret, cc=Internal, linkage=Private,
           body=Block([
             Let(name, ret, None),
             ..locals,
             body,
             Return(Ident(name))
           ]))
```

Look at `@PascalFunc` in action on `Fact`:
- `Let("Fact", Int(32, Signed), None)` allocates a local return slot named `Fact`.
- `Fact := 1` assigns to the local variable `Fact`.
- `Fact(k - 1)` in call position resolves cleanly to the global function `@Fact` (since the local `Fact` is an `i32` return slot, not a function pointer).
- At function exit, `Return(Ident("Fact"))` loads and returns the final assigned value!

---

### Step 6: Hygienic Expression Sugar (`BlockExpr`) and Type-Shape Guards (`when`)

We have two remaining `@Sugar` nodes: `@Sqr(e)` and `@Subscript(base, idx)`.

1. **Hygienic Single-Evaluation `sqr(x)` with `BlockExpr`:**
   Naively rewriting `@Sqr(x) -> BinOp(Mul, x, x)` would evaluate `x` twice (wrong if `x` is a function call!). Using Core IL's `BlockExpr(stmts, result)` binds `$v` once and returns `$v * $v`:
   ```pml
   | @Sqr(x) ->
       BlockExpr([ Let($v, Infer, x) ], BinOp(Mul, Ident($v), Ident($v)))
   ```

2. **Type-Directed 1-Based String Indexing with `when`:**
   In Pascal-S, arrays already declare their lower bound (`array [1..N]` → `ArrayRange` with `array_base = Explicit`), so `v[1]` automatically accesses index `0` in memory. Strings, however, are stored as 0-based `CStr` buffers while Pascal-S indexes them 1-based (`msg[1]` = first character).

   We can't tell whether `x[i]` is indexing a `String` or an `Array` during parsing — we need resolved types! Adding `when` moves the rule to Stage 4 (after `sema_collect_decls` and scope-aware type inference):

   ```pml
   -- Pascal strings are 1-based: subtract 1 when indexing a String
   | @Subscript(base, idx) when base : String ->
       Index(base, BinOp(Sub, idx, LitInt(1)))

   -- Arrays and pointers keep their declared Index semantics
   | @Subscript(base, idx) when base : Array(_) | Ptr(_) ->
       Index(base, idx)
   ```

After Stage 4 finishes, `pirboot` verifies that **zero `@Sugar` nodes remain**. If you forgot to handle a type (or misspelled a `@Sugar` tag), `pirboot` fails immediately with the exact source line and column.

---

### Step 7: Compiling, Inspecting, Verifying, and Running Pascal-S

Build `pirboot` and `pirc`, then compile [`tests/pirboot/pascal_s_demo.pas`](../tests/pirboot/pascal_s_demo.pas):

```sh
# 1. Build pirboot and pirc
make pirboot pirc

# 2. (Optional) Inspect intermediate pipeline stages
./build/pirboot tests/pirboot/pascal_s.pml tests/pirboot/pascal_s_demo.pas --dump-tokens | head -n 15
./build/pirboot tests/pirboot/pascal_s.pml tests/pirboot/pascal_s_demo.pas --dump-ast    | head -n 25
./build/pirboot tests/pirboot/pascal_s.pml tests/pirboot/pascal_s_demo.pas --dump-ir     | head -n 25

# 3. Compile Pascal-S -> PIR v1.0.0 HIR
./build/pirboot tests/pirboot/pascal_s.pml tests/pirboot/pascal_s_demo.pas -o build/pascal_s.pir

# 4. Verify PIR v1.0.0 HIR conformance
./build/pirc --verify-hir build/pascal_s.pir

# 5. Run directly in pirc's LIR sanitizer interpreter
./build/pirc --interp -O2 build/pascal_s.pir

# 6. Compile to a native executable and run
./build/pirc -O2 -c build/pascal_s.pir -o build/pascal_s.o
cc build/pascal_s.o -o build/pascal_s -lm
./build/pascal_s
```

Both `--interp` and the native binary (`-O0` and `-O2`) print the exact same verified output:

```text
fact5=120 gcd=6
swap=25,10
sumsq=55 v3=9
mat=11,23
pt=7,4 rep=5 avg=12.5
grade=2 ch1=80 ch8=83
```

---

## Where to Go Next

- **Full PML Language Specification:** Read [`docs/PML.md`](./PML.md) for every feature not needed in minimal Pascal-S, including:
  - Indentation-sensitive grammars (`layout = Indented`, `INDENT`/`DEDENT`/`NEWLINE`, generalized `sep`)
  - Modular `.pml` specs (`include "sub.pml"`) and multi-file source compilation
  - First-class function pointers (`FuncTy` → PIR `sig` + `call_indirect`)
  - Structured exceptions (`Try`/`Throw` → PIR `invoke`/`resume`) and `Defer` LIFO cleanup
  - Labeled loops (`Labeled`, `Break(lbl)`, `Continue(lbl)`), `Ternary`, `SliceExpr`/`SliceLit`, `StructLit`/`ArrayLit`, `string_repr = Slice`, `BitCast`, `Intrinsic`, and symbol-kind `when` guards (`is_type`, `is_func`, `is_const`, `is_var`)
- **Real-World Production `.pml` Specs in This Repo:**
  - [`boot/blaise.pml`](../boot/blaise.pml) — Blaise (Object Pascal) Stage-0 self-hosting bootstrapper
  - [`boot/ada.pml`](../boot/ada.pml) — Ada 83 Stage-0 bootstrapper
  - [`boot/m2.pml`](../boot/m2.pml) — Modula-2 (MacMETH PIM4) Stage-0 bootstrapper
  - [`tests/pirboot/pml_power.pml`](../tests/pirboot/pml_power.pml) — Comprehensive spec exercising `include`, `STR_SLICE`, `Try`/`Throw`, `FuncTy`, `BlockExpr`, `TypeOf`, `BitCast`, `Intrinsic`, and `is_type`
