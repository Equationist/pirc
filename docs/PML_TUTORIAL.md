# Building a Language Frontend in PML — Step-by-Step Tutorial

**PML** (PIR Metalanguage) is the purely declarative specification format consumed by **`pirboot`**. Instead of writing a hand-coded lexer, parser, AST, type-checker, and code generator in C, you describe your language's lexical rules, operator precedence, PEG grammar, and algebraic desugaring rules in a single `.pml` file (or modular `.pml` files composed with `include`). `pirboot` compiles source programs straight into verified **PIR v1.0.0 HIR** ([`docs/PIR.md`](./PIR.md)), which `pirc` then optimizes and compiles to any of its 24 native and WebAssembly target architectures.

> **Purely Declarative by Design:** PML has no mutable variables, no loops, and no imperative statements. Every section is a declarative table or rule set: regex/token definitions, PEG + Pratt grammar rules, static tree templates, and fixed-point algebraic term-rewriting rules.

In this tutorial, we will build a complete, runnable `.pml` specification for **Kite** — a clean, simplified systems language featuring structs, enums, slices, methods, `for i in lo..hi` loops, compound assignments (`+=`), labeled loops, `match` with ranges, ternary `? :`, function pointers, `defer`, `assert`, raw strings, and C FFI.

The finished specification and example program live in [`tests/pirboot/kite.pml`](../tests/pirboot/kite.pml) and [`tests/pirboot/kite_demo.kite`](../tests/pirboot/kite_demo.kite), and are verified end-to-end by `make test-pirboot`.

---

## How `pirboot` Works (The 5-Stage Pipeline)

When you run `pirboot spec.pml program.src -o out.pir`, `pirboot` executes five fixed, deterministic stages:

```text
Source (.kite)
   │
   ▼  1. Lexer          Driven by `lexer` + `policy` + auto-collected punctuators
Token Stream
   │
   ▼  2. PEG + Pratt    Packrat-memoized parser driven by `grammar` + `operators`
Raw AST (Core IL + @Sugar nodes)
   │
   ▼  3. Structural     Fixed-point algebraic rewrite of unguarded `rewrite` rules
   │     Rewrite        (eliminates pure syntactic sugar like `for` and `+=`)
   ▼  4. Sema & Typed   Resolves types/layouts; runs `when` type-shape & symbol-kind
   │     Rewrite        rewrites (e.g. `a.dot(b)` -> `Vec2__dot(&a, b)`)
Core IL AST (zero @Sugar nodes permitted)
   │
   ▼  5. PIR Emitter    Lowers Core IL + `policy` flags straight to PIR v1.0.0 HIR
PIR HIR (.pir)  ──▶  pirc --verify-hir / --interp / -O2 -c
```

You can inspect any intermediate stage while developing your `.pml` file:

```sh
./build/pirboot spec.pml prog.src --dump-tokens   # Stage 1: lexed tokens
./build/pirboot spec.pml prog.src --dump-ast      # Stage 2: raw parsed AST
./build/pirboot spec.pml prog.src --dump-ir       # Stage 4: post-rewrite Core IL
./build/pirboot spec.pml prog.src -o out.pir      # Stage 5: PIR v1.0.0 HIR
```

Multiple source files can also be passed on the command line (`pirboot spec.pml lib.src main.src -o out.pir`), and `pirboot` merges their top-level `Module` declarations into a single compilation unit.

---

## Step 1: Language Name and Semantic `policy`

Every `.pml` file starts with a `language` header and a `policy` block. Policies control how Core IL nodes map to PIR semantic flags and ABI rules so you never repeat overflow or calling-convention boilerplate across grammar rules.

```pml
-- Comments in .pml start with `--`
language "kite"

policy
  case_sensitive   = true       -- false for Pascal/Ada-style identifiers & keywords
  int_overflow     = Trap       -- Wrap | Trap | Unsafe  -> PIR [wrap]/[trap_s]/[unsafe_s]
  int_div          = Trap       -- Trap | Wrap | Unsafe  -> PIR [trap]/[wrap]/[unsafe]
  shift_oob        = Mask       -- Mask | Trap | Unsafe  -> PIR [mask]/[trap]/[unsafe]
  default_cc       = Internal   -- Internal | C          -> default calling convention
  aggregate_pass   = ByValue    -- ByValue | ByRef
  string_repr      = CStr       -- CStr (NUL-terminated ptr) | Slice ({ ptr, iptr })
  array_base       = Zero       -- Zero (0-based) | Explicit (Ada/Pascal lo..hi bounds)
  implicit_widen   = true       -- Promote sub-32-bit integer arithmetic to i32
  auto_deref_field = true       -- Allow `ptr.field` without explicit dereference
```

- Choosing `string_repr = CStr` represents `String` as a C-compatible `ptr` (zero-overhead C FFI). Choosing `string_repr = Slice` represents `String` as a fat `{ ptr, iptr }` slice with `.ptr` and `.len` fields, binary-safe slicing, and length-checked equality.
- Choosing `int_overflow = Trap` emits checked PIR `[trap_s]`/`[trap_u]` arithmetic automatically. You can still opt into wrapping arithmetic on specific operators (such as `+%`) with `BinOp(AddWrap, lhs, rhs)`.

---

## Step 2: Defining the `lexer`

The `lexer` section declares whitespace/layout rules, comments, literal patterns, and reserved keywords. You do **not** need to list punctuation or operators (`+`, `==`, `->`, `..`, `+=`): `pirboot` automatically harvests every non-word string literal from your `operators` and `grammar` sections and matches them longest-first.

```pml
lexer
  layout         = Free         -- Use `Indented` for Python/Nim INDENT/DEDENT/NEWLINE
  line_comment   = "//"
  block_comment  = "/*" .. "*/" nested
  ident          = /[A-Za-z_][A-Za-z0-9_]*/
  int_lit        = /0[xX][0-9A-Fa-f_]+|0[bB][01_]+|0[oO][0-7_]+|[0-9][0-9_]*/
  string_lit     = '"' escape_c '"'
  raw_string_lit = '`' .. '`'
  char_lit       = '\'' escape_c '\''
  keywords       = "fn" "extern" "struct" "enum" "const" "var" "let"
                   "if" "else" "while" "for" "in" "match" "return"
                   "break" "continue" "defer" "assert" "sizeof" "alignof"
                   "true" "false" "null" "as" "ref" "print" "println" "len"
```

Key lexer details:
- **Reserved vs. Contextual Keywords:** Words listed in `keywords` are lexed as `TOK_KEYWORD` and cannot match `ident`. Any word used as a string literal in `grammar` (e.g., `"packed"` or `"import"`) without listing it in `keywords` acts as a **contextual keyword** — it matches `"packed"` where expected and still works as a normal `ident` elsewhere!
- **Multiple & Raw String Styles:** You may declare multiple `string_lit` entries (e.g., both `'"'` and `'\''`) and multiple `raw_string_lit` delimiters (single-char like `` '`' .. '`' `` or multi-char like `"\"\"\"" .. "\"\"\""`). Escape modes are `escape_c`, `escape_pascal` (doubled quotes + `#NN` char codes), and `escape_raw`.
- **Numeric Literals:** `int_lit` supports `_` digit separators, hex (`0x`/`$`), binary (`0b`/`%`), octal (`0o`), and decimal. `float_lit` defaults to standard decimal/exponent floats (carefully avoiding `1..5` range literals!) and may be overridden with a custom regex.
- **Indentation-Sensitive Languages:** Setting `layout = Indented` automatically emits `INDENT`, `DEDENT`, and `NEWLINE` tokens (suppressed inside `(...)` and `[...]`), which you reference directly in `grammar` rules. See [`tests/pirboot/indent_lang.pml`](../tests/pirboot/indent_lang.pml).

---

## Step 3: Mapping Built-In `types`

The `types` section maps surface type keywords directly to Core IL type templates. Any word listed here matches the built-in PEG atom `type_keyword` (and also `word`, so struct fields can still be named after types if you use `word` in field positions).

```pml
types
  | "void" -> Void
  | "bool" -> Bool
  | "u8"   -> Int(8, Unsigned)
  | "i32"  -> Int(32, Signed)
  | "i64"  -> Int(64, Signed)
  | "f64"  -> Float(64)
  | "str"  -> String
  | "ptr"  -> Ptr(Void)
```

Available Core IL primitive type constructors include `Void`, `Bool`, `Int(bits, Signed|Unsigned)`, `IPtr(Signed|Unsigned)`, `Float(32|64)`, `Ptr(T)`, `Array(T, len)`, `ArrayRange(T, lo, hi)`, `Slice(T)`, `String`, `Named(id)`, `FuncTy(params, ret, cc)`, `TypeOf(expr)`, and `Infer`.

---

## Step 4: Operator Precedence Table (`operators`)

Instead of writing 12 layers of recursive grammar rules (`add_expr`, `mul_expr`, ...), PML gives you a declarative Pratt precedence table. Higher numbers bind tighter; associativity is `postfix`, `prefix`, `left`, `right`, or `non` (non-associative, forbidding chaining at the same precedence band while still permitting lower-precedence operators like `a == b && c == d`).

By convention, `operators expr` automatically uses the grammar rule `expr_atom` for primary expressions (or override via `operators expr atom = primary`).

```pml
operators expr
  | 12 postfix : "." meth:word "(" args:(expr sep "," trailing) ")" -> @MethodCall(lhs, meth, args)
               | "(" args:(expr sep "," trailing) ")"               -> Call(lhs, args)
               | "." field:word                                     -> Field(lhs, field)
               | "[" lo:expr? ".." hi:expr? "]"                     -> SliceExpr(lhs, lo ?? None, hi ?? None)
               | "[" idx:expr "]"                                   -> Index(lhs, idx)
               | ".*"                                               -> Deref(lhs)
               | "as" t:ty                                          -> Cast(t, lhs)
  | 11 prefix  : "-" -> UnOp(Neg, rhs)
               | "+" -> UnOp(Pos, rhs)
               | "!" -> UnOp(LogNot, rhs)
               | "~" -> UnOp(BitNot, rhs)
               | "&" -> AddrOf(rhs)
  | 10 left    : "*"   -> BinOp(Mul, lhs, rhs)
               | "/"   -> BinOp(Div, lhs, rhs)
               | "%"   -> BinOp(Rem, lhs, rhs)
               | "<<"  -> BinOp(Shl, lhs, rhs)
               | ">>>" -> BinOp(ShrU, lhs, rhs)
               | ">>"  -> BinOp(Shr, lhs, rhs)
  |  9 left    : "+"   -> BinOp(Add, lhs, rhs)
               | "-"   -> BinOp(Sub, lhs, rhs)
  |  8 non     : "=="  -> BinOp(Eq, lhs, rhs)
               | "!="  -> BinOp(Ne, lhs, rhs)
               | "<="  -> BinOp(Le, lhs, rhs)
               | "<"   -> BinOp(Lt, lhs, rhs)
               | ">="  -> BinOp(Ge, lhs, rhs)
               | ">"   -> BinOp(Gt, lhs, rhs)
  |  7 left    : "&"   -> BinOp(BitAnd, lhs, rhs)
  |  6 left    : "^"   -> BinOp(BitXor, lhs, rhs)
  |  5 left    : "|"   -> BinOp(BitOr, lhs, rhs)
  |  4 left    : "&&"  -> BinOp(LogAnd, lhs, rhs)
  |  3 left    : "||"  -> BinOp(LogOr, lhs, rhs)
  |  2 right   : "?" t:expr ":" -> Ternary(lhs, t, rhs)
```

Notice three powerful tricks in this table:
1. **Ordered choice within a band:** `lhs.meth(args)` appears *before* `lhs.field`, and `lhs[lo..hi]` appears *before* `lhs[idx]`, so the PEG matcher tries the more specific pattern first.
2. **Mixfix / Ternary operators:** In band `2 right`, `"?" t:expr ":"` matches between `lhs` and `rhs`, capturing the middle expression as `t` and producing `Ternary(lhs, t, rhs)`!
3. **Optional fallback `??`:** In `SliceExpr(lhs, lo ?? None, hi ?? None)`, if `lo` or `hi` was omitted (`arr[..3]` or `arr[1..]`), `??` cleanly substitutes `None` (which defaults to `0` or the container's length).

> **Tip (`expr@prec`):** Inside grammar rules, you can invoke a Pratt table at a minimum precedence with `expr@8` (for example, to parse an assignment LHS without consuming low-precedence operators).

---

## Step 5: Writing the PEG `grammar`

The `grammar` section declares `start = <rule>` followed by ordered-choice PEG rules. Each arm has the shape:

```pml
| <peg_pattern> -> <static_tree_template>
```

### PEG Pattern Building Blocks
- `"tok"` — exact token/keyword/symbol match
- `ident`, `word` (`ident` or `type_keyword`), `int_lit`, `float_lit`, `string_lit`, `char_lit`, `type_keyword`, `INDENT`, `DEDENT`, `NEWLINE`, `EOF` — built-in token atoms
- `name:expr` — capture result as `name` for the template on the right-hand side
- `e?` (optional), `e*` (zero or more -> list), `e+` (one or more -> list)
- `(e sep <delim> [trailing])` / `(e sep+ <delim> [trailing])` — separated list (0+ or 1+); `<delim>` can be a string literal like `","` or any PEG atom like `("," | ";")` or `NEWLINE`
- `&e` / `!e` — zero-width positive / negative lookahead

### Static Tree Template Building Blocks
- `CoreNode(a, b)` or named slots `Func(name=n, params=ps, ret=r, body=b, cc=Internal, linkage=Private)`
- `@SugarNode(a, b)` — custom language-specific sugar node to be desugared in `rewrite`
- `[a, ..xs, b]` — list construction with universal splice `..xs` (flattens lists and skips `None`/`NULL`)
- `a ?? b` — optional fallback (evaluates `b` if `a` is `None` or missing)
- `concat(a, b, ...)` — pure symbol/string concatenation (e.g., `concat(owner, "__", name)`)
- `$name` — hygienic fresh identifier (same `$name` within one template refers to the same unique symbol; different rule applications get distinct symbols)

### Top-Level Declarations & Types in Kite

```pml
grammar start = program

program =
  | decls:top_decl* -> Module([..decls])

top_decl =
  | d:struct_decl -> d
  | d:enum_decl   -> d
  | d:const_decl  -> d
  | d:global_decl -> d
  | d:extern_decl -> d
  | d:func_decl   -> d

ty =
  | "fn" "(" ps:(ty sep ",") ")" ret:("->" ty)? -> FuncTy(ps, ret ?? Void, Internal)
  | "*" t:ty                                    -> Ptr(t)
  | "[" n:expr "]" t:ty                         -> Array(t, n)
  | "[" "]" t:ty                                -> Slice(t)
  | t:type_keyword                              -> t
  | id:ident                                    -> Named(id)

struct_decl =
  | "struct" name:ident "{" fs:(field_decl sep "," trailing) "}"
    -> TypeStruct(name=name, fields=fs, packed=false)

field_decl =
  | name:word ":" t:ty -> FieldDecl(name, t)

enum_decl =
  | "enum" name:ident "{" items:(enum_item sep+ "," trailing) "}"
    -> TypeEnum(name, items)

enum_item =
  | name:ident "=" v:expr -> EnumItem(name, v)
  | name:ident            -> EnumItem(name, None)

const_decl =
  | "const" name:ident t:(":" ty)? "=" v:expr ";"
    -> ConstDecl(name, t ?? Infer, v)

global_decl =
  | "var" name:ident ":" t:ty init:("=" expr)? ";"
    -> Global(name, t, init ?? None, false)

extern_decl =
  | "extern" "fn" name:ident "(" ps:(param sep "," trailing) ")" ret:("->" ty)? ";"
    -> Extern(name=name, link=name, params=ps, ret=ret ?? Void, cc=C, varargs=false)

func_decl =
  -- Method: fn Type.method(params) -> Ret { body }
  | "fn" owner:ident "." name:word "(" ps:(param sep "," trailing) ")" ret:("->" ty)? body:block
    -> Func(name=Qual(owner, name),
            params=[Param("self", Ptr(Named(owner)), ByVal), ..ps],
            ret=ret ?? Void, body=body, cc=Internal, linkage=Private)
  -- Program entry point exported with C ABI
  | "fn" "main" "(" ")" ret:("->" ty)? body:block
    -> Func(name="main", params=[], ret=ret ?? Int(32, Signed),
            body=body, cc=C, linkage=Export)
  -- Regular internal function
  | "fn" name:ident "(" ps:(param sep "," trailing) ")" ret:("->" ty)? body:block
    -> Func(name=name, params=ps, ret=ret ?? Void, body=body, cc=Internal, linkage=Private)

param =
  | "ref" name:ident ":" t:ty -> Param(name, t, ByRef)
  | name:ident ":" t:ty       -> Param(name, t, ByVal)
```

Look how concise `ret:("->" ty)?` + `ret ?? Void` is: a single grammar arm handles both void functions (`fn scale(f: f64)`) and value-returning functions (`fn dot(o: Vec2) -> f64`)!

### Statements and Primary Expressions in Kite

```pml
block =
  | "{" stmts:stmt* "}" -> Block(stmts)

stmt =
  | "let" name:ident t:(":" ty)? init:("=" expr)? ";"
    -> Let(name, t ?? Infer, init ?? None)
  | "if" c:expr t:block "else" e:else_tail
    -> If(c, t, e)
  | "if" c:expr t:block
    -> If(c, t, Nop)
  | lbl:ident ":" "while" c:expr b:block
    -> Labeled(lbl, While(c, b))
  | "while" c:expr b:block
    -> While(c, b)
  | "for" v:ident "in" lo:expr ".." hi:expr b:block
    -> @ForRange(v, lo, hi, b)
  | "match" e:expr "{" arms:match_arm* def:match_default? "}"
    -> Switch(e, arms, def ?? Nop)
  | "defer" s:stmt
    -> Defer(s)
  | "assert" "(" c:expr ")" ";"
    -> Assert(c)
  | "return" e:expr? ";"
    -> Return(e ?? None)
  | "break" lbl:ident? ";"
    -> Break(lbl ?? None)
  | "continue" lbl:ident? ";"
    -> Continue(lbl ?? None)
  | lhs:expr "+=" rhs:expr ";"
    -> @CompoundAssign(Add, lhs, rhs)
  | lhs:expr "-=" rhs:expr ";"
    -> @CompoundAssign(Sub, lhs, rhs)
  | lhs:expr "*=" rhs:expr ";"
    -> @CompoundAssign(Mul, lhs, rhs)
  | lhs:expr "=" rhs:expr ";"
    -> Assign(lhs, rhs)
  | e:expr ";"
    -> ExprStmt(e)
  | b:block
    -> b

else_tail =
  | "if" c:expr t:block "else" e:else_tail -> If(c, t, e)
  | "if" c:expr t:block                    -> If(c, t, Nop)
  | b:block                                -> b

match_arm =
  | pats:(match_pat sep+ ",") "=>" body:stmt -> CaseArm(pats, body)

match_default =
  | "_" "=>" body:stmt -> body

match_pat =
  | lo:expr ".." hi:expr -> CaseRange(lo, hi)
  | v:expr               -> CaseVal(v)

field_init =
  | name:word ":" v:expr -> FieldInit(name, v)

expr_atom =
  | "print" "(" args:(expr sep "," trailing) ")"   -> Intrinsic(Print, args)
  | "println" "(" args:(expr sep "," trailing) ")" -> Intrinsic(Println, args)
  | "len" "(" e:expr ")"                           -> Intrinsic(Len, [e])
  | "sizeof" "(" t:ty ")"                          -> SizeOf(t)
  | "alignof" "(" t:ty ")"                         -> AlignOf(t)
  | "(" e:expr ")"                                 -> e
  | "[" elems:(expr sep "," trailing) "]"          -> ArrayLit(elems)
  | name:ident "{" fs:(field_init sep "," trailing) "}" -> StructLit(Named(name), fs)
  | "true"                                         -> LitBool(true)
  | "false"                                        -> LitBool(false)
  | "null"                                         -> LitNull
  | n:float_lit                                    -> LitFloat(n)
  | n:int_lit                                      -> LitInt(n)
  | c:char_lit                                     -> LitChar(c)
  | s:string_lit                                   -> LitStr(s)
  | id:ident                                       -> Ident(id)
```

Notice that `for`, `+=`/`-=`/`*=`, and `recv.meth(...)` emit custom `@Sugar` nodes (`@ForRange`, `@CompoundAssign`, `@MethodCall`). That keeps the grammar clean and lets the `rewrite` section desugar them algebraically!

---

## Step 6: Structural `rewrite` Rules (Pure Algebraic Desugaring)

Unguarded `rewrite` rules run to a fixed point immediately after parsing. You can use list patterns (`[]`, `[head, ..tail]`), wildcard `_`, repeated variables (requiring structural equality), and hygienic `$gensym` names.

```pml
rewrite
  -- 1. Desugar `for i in lo..hi { body }` hygienically.
  --    Because `$cur` is incremented BEFORE `body`, `continue` inside `body`
  --    never skips the increment, and nested `for` loops get distinct `$cur`/`$end`.
  | @ForRange(v, lo, hi, body) ->
      Block([
        Let($cur, Infer, lo),
        Let($end, Infer, hi),
        While(BinOp(Lt, Ident($cur), Ident($end)),
              Block([
                Let(v, Infer, Ident($cur)),
                Assign(Ident($cur), BinOp(Add, Ident($cur), LitInt(1))),
                body
              ]))
      ])

  -- 2. Desugar `lhs += rhs` without evaluating `lhs` twice (even if `lhs` is `a[f()]`)!
  | @CompoundAssign(op, lhs, rhs) ->
      Block([
        Let($p, Infer, AddrOf(lhs)),
        Assign(Deref(Ident($p)), BinOp(op, Deref(Ident($p)), rhs))
      ])
```

> **Expression-level sugar with `BlockExpr`:** If your language has expression-valued sugar like prefix `++x`, wrap the temporary binding in `BlockExpr([Let($p, Infer, AddrOf(x)), ...], Ident($next))` with `TypeOf(x)`! See [`tests/pirboot/pml_power.pml`](../tests/pirboot/pml_power.pml) for a full example.

> **Recursive list unpacking:** Languages with grouped declarations like Pascal's `x, y, z: integer;` unpack them with two recursive algebraic rules:
> ```pml
> | @LocalGroup([], _) -> []
> | @LocalGroup([name, ..rest], t) -> [ Let(name, t, None), ..@LocalGroup(rest, t) ]
> ```

---

## Step 7: Type-Shape & Symbol-Kind Guarded `rewrite` Rules (`when`)

Some syntax cannot be lowered until types or symbol kinds are known — for example:
- Method dispatch: `a.dot(b)` must pass `&a` when `a` is a `Vec2` value, or `a` directly when `a` is already a `*Vec2` pointer!
- Ambiguous call syntax: in Ada/Pascal, `A(i)` is indexing when `A` is an array/string, a cast when `A` is a type name, and a function call otherwise.

Adding a `when` clause to a rewrite rule moves it to Stage 4 (after declaration collection and scope-aware type inference):

```pml
  -- 3. Type-shape guarded method dispatch
  | @MethodCall(recv, meth, args) when recv : Struct(T) ->
      Call(Qual(T, meth), [AddrOf(recv), ..args])

  | @MethodCall(recv, meth, args) when recv : Ptr(Struct(T)) ->
      Call(Qual(T, meth), [recv, ..args])
```

Here `Struct(T)` matches any resolved struct type and binds its name string to `T`, so `a.dot(b)` becomes `Call(Qual("Vec2", "dot"), [AddrOf(a), b])`, which targets `fn Vec2.dot(...)`!

`when` guards also support:
- **Disjunction (`|`):** `when x : Array(_) | Slice(_) | String`
- **Negation (`!`):** `when f : !FuncTy`
- **Multiple conditions (`and`):** `when a : Int(32, Signed) and b : Float(_)`
- **Symbol-kind predicates (`is_type`, `is_func`, `is_const`, `is_var`):**
  ```pml
  | Call(Ident(tname), [arg]) when tname : is_type -> Cast(Named(tname), arg)
  ```

After Stage 4 finishes, `pirboot` verifies that **zero `@Sugar` nodes remain** — any forgotten sugar node produces a clean compile-time error with source line and column.

---

## Step 8: Compiling, Verifying, and Running a Kite Program

Save a sample Kite program (see [`tests/pirboot/kite_demo.kite`](../tests/pirboot/kite_demo.kite)):

```text
struct Vec2 { x: f64, y: f64 }
fn Vec2.dot(other: Vec2) -> f64 { return self.x * other.x + self.y * other.y; }
fn Vec2.scale(factor: f64)      { self.x *= factor; self.y *= factor; }

fn main() -> i32 {
    defer println("done");
    let a = Vec2 { x: 3.0, y: 4.0 };
    let b = Vec2 { x: 1.0, y: 2.0 };
    println("dot=", a.dot(b));
    let pa: *Vec2 = &a;
    pa.scale(2.0);
    println("scaled=", a.x, ",", a.y);
    return 0;
}
```

Compile it with `pirboot` and run it with `pirc`:

```sh
# 1. Build pirboot and pirc
make pirboot pirc

# 2. Compile Kite -> PIR v1.0.0 HIR
./build/pirboot tests/pirboot/kite.pml tests/pirboot/kite_demo.kite -o build/kite.pir

# 3. Verify HIR conformance
./build/pirc --verify-hir build/kite.pir

# 4. Run immediately in the reference LIR sanitizer interpreter
./build/pirc --interp -O2 build/kite.pir

# 5. Or compile to a native executable
./build/pirc -O2 -c build/kite.pir -o build/kite.o
cc build/kite.o -o build/kite -lm
./build/kite
```

Output (identical between `-O0`, `-O2`, and `--interp`):

```text
dot=11
scaled=6,8
slice_sum=90 len=3
labeled=11 visits=3
swap=9,7 cb=16
match=medium rawlen=8 oct=63
done
```

> **Exceptions & Native Runtime:** If your language uses `Try` / `Throw` (emitting PIR `invoke` / `resume`), link `runtime/pir_rt.c` alongside your `.o` file: `cc out.o runtime/pir_rt.c -o out -lm`.

---

## Appendix: PML Quick Reference

### Top-Level Directives & Sections

| Section | Purpose |
| :--- | :--- |
| `language "<name>"` | Language identifier embedded in generated PIR comment header. |
| `include "<rel/path.pml>"` | Composes modular `.pml` fragments (relative to current spec directory). |
| `policy` | Semantic switches (`case_sensitive`, `int_overflow`, `int_div`, `shift_oob`, `default_cc`, `aggregate_pass`, `string_repr`, `array_base`, `implicit_widen`, `auto_deref_field`). |
| `lexer` | `layout` (`Free`\|`Indented`), `line_comment`, `block_comment` (`[nested]`), `ident`, `int_lit`, `float_lit`, `string_lit`, `raw_string_lit`, `char_lit`, `keywords`. |
| `types` | `\| "<kw>" -> <TypeTmpl>` mappings matched by `type_keyword`. |
| `operators <name> [atom = <r>]` | Pratt precedence bands: `\| <prec> (postfix\|prefix\|left\|right\|non) : <peg> -> <tmpl>`. |
| `grammar [start = <r>]` | Packrat PEG rules (`name = \| <peg> -> <tmpl>`). |
| `rewrite` | Structural & `when`-guarded algebraic rewrite rules (`\| <pat> [when ...] -> <tmpl>`). |

### Core IL Constructors

| Category | Constructors (with named slots) |
| :--- | :--- |
| **Declarations** | `Module(decls)`, `Func(name, params, ret, body, cc, linkage)`, `Extern(name, link, params, ret, cc, varargs)`, `Param(name, ty, mode)`, `TypeStruct(name, fields, packed)`, `TypeUnion(name, fields)`, `TypeAlias(name, ty)`, `TypeEnum(name, items)`, `EnumItem(name, val)`, `FieldDecl(name, ty)`, `Global(name, ty, init, is_const, linkage)`, `ConstDecl(name, ty, val)` |
| **Statements** | `Block(stmts)`, `Let(name, ty, init)`, `If(cond, then, else)`, `While(cond, body)`, `Labeled(label, stmt)`, `Switch(expr, arms, default)`, `CaseArm(pats, body)`, `CaseVal(expr)`, `CaseRange(lo, hi)`, `Assign(lhs, rhs)`, `ExprStmt(expr)`, `Return(expr)`, `Break(label)`, `Continue(label)`, `Defer(stmt)`, `Try(body, exn, catch)`, `Throw(expr)`, `Trap`, `Assert(cond)`, `Nop` |
| **Expressions** | `BinOp(op, lhs, rhs)`, `UnOp(op, rhs)`, `Ternary(cond, then, else)`, `BlockExpr(stmts, result)`, `Call(callee, args)`, `Intrinsic(op, args)`, `Field(base, field)`, `Index(base, idx)`, `SliceExpr(base, lo, hi)`, `Deref(expr)`, `AddrOf(expr)`, `Cast(ty, expr)`, `BitCast(ty, expr)`, `SizeOf(arg)`, `AlignOf(arg)`, `Qual(prefix, name)`, `Ident(name)`, `LitInt(val)`, `LitFloat(val)`, `LitStr(val)`, `LitChar(val)`, `LitBool(val)`, `LitNull`, `ArrayLit(elems)`, `StructLit(ty, fields)`, `FieldInit(name, val)`, `SliceLit(elem, ptr, len)` |
| **Types** | `Void`, `Bool`, `Int(bits, Signed\|Unsigned)`, `IPtr(Signed\|Unsigned)`, `Float(32\|64)`, `Ptr(elem)`, `Array(elem, len)`, `ArrayRange(elem, lo, hi)`, `Slice(elem)`, `String`, `Named(name)`, `FuncTy(params, ret, cc)`, `TypeOf(expr)`, `Infer` |

### `BinOp`, `UnOp`, and `Intrinsic` Tags

* **`BinOp`:** `Add`, `Sub`, `Mul`, `Div`, `Rem`, `FDiv`, `AddWrap`, `SubWrap`, `MulWrap`, `AddTrap`, `SubTrap`, `MulTrap`, `BitAnd`, `BitOr`, `BitXor`, `Shl`, `Shr`, `ShrU`, `RotL`, `RotR`, `Min`, `Max`, `LogAnd`, `LogOr`, `Eq`, `Ne`, `Lt`, `Le`, `Gt`, `Ge`
* **`UnOp`:** `Neg`, `Pos`, `LogNot`, `BitNot`
* **`Intrinsic(op, args)`:** `Abs`, `Sqrt`, `Floor`, `Ceil`, `Round`, `Trunc`, `Min`, `Max`, `Clz`, `Ctz`, `PopCnt`, `BSwap`, `BitRev`, `RotL`, `RotR`, `Len`, `Low`, `High`, `Print`, `Println`, `Alloc`, `Free`, `MemZero`, `MemCopy`, `IntToStr`, `FloatToStr`, `StrToInt`, `StrToFloat`, `ArgCount`, `ArgStr`

### `when` Type-Shape & Symbol-Kind Patterns

* **Primitives & Kinds:** `_`, `Void`, `Bool`, `Int`, `Int(bits, sign)`, `Float`, `Float(bits)`, `String`, `FuncTy`, `Numeric`, `Aggregate`, `Scalar`
* **Compounds & Binders:** `Ptr(P)`, `Slice(P)`, `Array(P)`, `Struct`, `Struct(T)`, `Struct("Name")`, `Union(T)`, `Enum(T)`
* **Symbol Predicates:** `is_type`, `is_func`, `is_const`, `is_var`
* **Combinators:** `P1 | P2` (disjunction), `!P` (negation), `(P)` (grouping), and `when x : P1 and y : P2` (conjunction)
