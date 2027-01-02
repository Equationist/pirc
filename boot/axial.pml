-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Pure declarative Axial (v0) bootstrap PML specification -> PIR v1.0.0 HIR.
--
-- Supports the complete Axial v0 LL(1) surface syntax and lowers a rich,
-- self-hosting bootstrap subset directly to verified PIR v1.0.0 HIR via pirboot:
--   * Lexical structure: case-sensitive identifiers, --/--- comments, Ada/VHDL
--     based integer literals (2#, 8#, 10#, 16#), decimal underscores, unit
--     literals (64_KB, 8_MB, 500_ms), floats (range-safe vs 0..10), Unicode
--     Character ('a'), ASCII byte (b'a'), UTF-8 String ("..."), byte slices (b"..."),
--     and all 79 reserved keywords (with soft contextual keywords).
--   * Types: u8..u64, usize, i8..i64, isize, f32/f64, FiniteF32/FiniteF64,
--     Boolean, Character, Unit, Never, String (Slice repr), Array[T, N], Slice[T],
--     Reference[T], FixedVector[T, N], distinct derived types, ranged type annotations,
--     records (with named & positional construction + layout parsing),
--     scoped unit enums, and tagged sum-type enums with variant payloads.
--   * Modules: multi-file stateless `module` namespaces (`import ... as ...`),
--     `type module`, `view module`, and `region module` with static dispatch
--     methods (`self.foo(...)`, `obj.foo(...)`, `Type.foo(...)`) and C FFI
--     (`external`).
--   * Operators & numeric semantics: all 11 precedence levels, trapping default
--     arithmetic (+, -, *, /, %), wrapping (+%, -%, *%), saturating (+|, -|, *|),
--     non-associative comparisons, short-circuit `and`/`or`/`not`, bitwise ops,
--     explicit conversions `T(x)` / `T.truncate(x)` / `bit_cast[T](x)`,
--     indexing `a[i]`, slicing `a[lo .. hi]`, and `clamp`/`sqrt`/`abs`/`min`/`max`.
--   * Control flow: `if`/`elsif`/`else`, `loop`, empty- & overflow-safe strided
--     `for i in lo .. hi [by K] loop`, exhaustive `match` (scalars, ranges,
--     OR-patterns, byte/String slices, unit enums, tagged enum destructuring, `_`),
--     `exit [when]`, `continue [when]`, `return`, `tail return`, `defer` (LIFO),
--     `check ... else ...`, `assert`, `require` (runtime assert), `pass`, and
--     lexical `region` blocks.
--
-- Deferred to the full Axial front-end (beyond monomorphic declarative PML):
--   parametric generic monomorphization, Tier 1+2 static verification proofs,
--   borrow/exclusivity & definite-init checking, CTFE of user functions,
--   bitfield packing from `layout(...)`, Sather `iterator` state machines,
--   `task module` / `parallel` concurrency, and `Project.build` manifests.

language "axial-bootstrap"

policy
  case_sensitive         = true
  int_overflow           = Trap       -- Checked arithmetic by default; +%/-%/*% wrap
  int_div                = Trap       -- Division/modulo by zero traps
  shift_oob              = Trap       -- Out-of-range shift count traps
  default_cc             = Internal   -- Internal for Axial; C for external/main
  aggregate_pass         = ByValue
  string_repr            = Slice      -- Fat (pointer, length) UTF-8 slice matching Axial String
  array_base             = Zero
  implicit_widen         = false      -- Preserve exact widths for +%/-%/*% & u8/u16 ops
  auto_deref_field       = true       -- Seamless self.field through self: Ptr(Struct)
  logical_ops            = StrictBool -- `and`, `or`, `not` operate on `Boolean`
  implicit_zero_arg_call = false      -- Axial calls always require `(...)`
  array_decay            = false
  switch_break           = false      -- `exit` leaves enclosing loop, not `match`
  legacy_pascal_builtins = false
  struct_tags_are_types  = true

lexer
  layout            = Free
  line_comment      = "--"
  token unit_suffix = /_[A-Za-z]+/
  ident             = /[A-Za-z][A-Za-z0-9_]*/
  float_lit         = /[0-9](_?[0-9])*\.[0-9](_?[0-9])*([eE][+-]?[0-9](_?[0-9])*)?/
  int_lit           = /(16|10|8|2)#[0-9A-Fa-f](_?[0-9A-Fa-f])*#|[0-9](_?[0-9])*/
  string_lit        = '"' escape_c '"'
  char_lit          = '\'' escape_c '\''
  -- All 79 reserved keywords from Axial v0 §1.3
  keywords          = "public" "module" "type" "region" "task" "view" "contract"
                      "implements" "requires" "import" "as"
                      "function" "routine" "iterator" "constant" "variable"
                      "static" "state" "record" "enum" "distinct" "opaque"
                      "layout" "entry" "sync" "run" "external"
                      "monotonic" "ghost" "property" "invariant" "require"
                      "ensure" "decreases" "by" "yield_budget" "yield_ensure"
                      "old" "range" "check" "assert"
                      "in" "inout" "out" "move" "into" "using" "self"
                      "self_region" "result" "default"
                      "is" "end" "if" "then" "elsif" "else" "match" "when"
                      "loop" "for" "exit" "continue" "return" "tail" "yield"
                      "defer" "pass"
                      "select" "accept" "reply" "parallel" "do" "reduce"
                      "and" "or" "not" "true" "false"

types
  | "u8"        -> Int(8, Unsigned)
  | "u16"       -> Int(16, Unsigned)
  | "u32"       -> Int(32, Unsigned)
  | "u64"       -> Int(64, Unsigned)
  | "usize"     -> IPtr(Unsigned)
  | "i8"        -> Int(8, Signed)
  | "i16"       -> Int(16, Signed)
  | "i32"       -> Int(32, Signed)
  | "i64"       -> Int(64, Signed)
  | "isize"     -> IPtr(Signed)
  | "f32"       -> Float(32)
  | "f64"       -> Float(64)
  | "FiniteF32" -> Float(32)
  | "FiniteF64" -> Float(64)
  | "Boolean"   -> Bool
  | "Character" -> Int(32, Unsigned)
  | "Unit"      -> Void
  | "Never"     -> Void
  | "String"    -> String

-- Operator precedence table matching Axial v0 §1.5 (11 levels)
operators expr atom = primary_expr
  | 11 postfix : "." "as_bytes" "(" ")"                          -> SliceLit(Int(8, Unsigned), Field(lhs, "ptr"), Field(lhs, "len"))
               | "." "truncate" "(" e:expr ")"                   -> @TruncateCall(lhs, e)
               | "." "len"                                       -> @LegacyAttr(lhs, "len")
               | "." "ptr"                                       -> @LegacyAttr(lhs, "ptr")
               | "." field:ident                                 -> Field(lhs, field)
               | "(" args:(call_arg sep ",") ")"                 -> @CallExpr(lhs, [..args])
               | "[" lo:expr ".." hi:expr "]"                    -> SliceExpr(lhs, lo, hi)
               | "[" idx:expr "]"                                -> Index(lhs, idx)
               | "?"                                             -> @TryOp(lhs)
  | 10 prefix  : "not" -> UnOp(LogNot, rhs)
               | "-"   -> UnOp(Neg, rhs)
               | "~"   -> UnOp(BitNot, rhs)
  |  9 left    : "*%"  -> BinOp(MulWrap, lhs, rhs)
               | "*|"  -> @SatMul(lhs, rhs)
               | "*"   -> BinOp(Mul, lhs, rhs)
               | "/"   -> BinOp(Div, lhs, rhs)
               | "%"   -> BinOp(Rem, lhs, rhs)
  |  8 left    : "+%"  -> BinOp(AddWrap, lhs, rhs)
               | "-%"  -> BinOp(SubWrap, lhs, rhs)
               | "+|"  -> @SatAdd(lhs, rhs)
               | "-|"  -> @SatSub(lhs, rhs)
               | "+"   -> BinOp(Add, lhs, rhs)
               | "-"   -> BinOp(Sub, lhs, rhs)
  |  7 left    : "<<"  -> BinOp(Shl, lhs, rhs)
               | ">>"  -> BinOp(Shr, lhs, rhs)
  |  6 left    : "&"   -> BinOp(BitAnd, lhs, rhs)
  |  5 left    : "^"   -> BinOp(BitXor, lhs, rhs)
  |  4 left    : "|"   -> BinOp(BitOr, lhs, rhs)
  |  3 non     : "="   -> BinOp(Eq, lhs, rhs)
               | "!="  -> BinOp(Ne, lhs, rhs)
               | "<="  -> BinOp(Le, lhs, rhs)
               | ">="  -> BinOp(Ge, lhs, rhs)
               | "<"   -> BinOp(Lt, lhs, rhs)
               | ">"   -> BinOp(Gt, lhs, rhs)
  |  2 left    : "and" -> BinOp(LogAnd, lhs, rhs)
  |  1 left    : "or"  -> BinOp(LogOr, lhs, rhs)

grammar start = compilation_unit

-- =========================================================================
-- 1. Compilation Unit & Imports
-- =========================================================================

compilation_unit =
  | imps:import_decl* items:top_item* EOF -> @CompUnit([..imps], [..items])

import_decl =
  | "import" p:import_path "as" alias:ident ";" -> @ImportAs(p, alias)
  | "import" p:import_path ";"                  -> @ImportPlain(p)

import_path =
  | a:ident "." b:ident "." c:ident "." d:ident -> @ImpPath(concat(a, "__", b, "__", c, "__", d), d)
  | a:ident "." b:ident "." c:ident             -> @ImpPath(concat(a, "__", b, "__", c), c)
  | a:ident "." b:ident                         -> @ImpPath(concat(a, "__", b), b)
  | a:ident                                     -> @ImpPath(a, a)

top_item =
  | "public"? d:top_decl -> d

top_decl =
  | d:module_decl         -> d
  | d:type_or_type_module -> d
  | d:contract_decl       -> d
  | d:callable_decl       -> d
  | d:constant_decl       -> d
  | d:static_backing_decl -> d

-- =========================================================================
-- 2. Unified Modules & Contracts
-- =========================================================================

module_decl =
  | "region" "module" name:mod_name generic_params? impl_clause* "is" ms:module_member* "end" "module" ";"
    -> @RegionModule(name, [..ms])
  | "task" "module" name:mod_name generic_params? impl_clause* "is" ms:module_member* "end" "module" ";"
    -> @TypeModule(name, [..ms])
  | "view" "module" name:mod_name generic_params? impl_clause* "is" ms:module_member* "end" "module" ";"
    -> @TypeModule(name, [..ms])
  | "module" name:mod_name generic_params? impl_clause* "is" ms:module_member* "end" "module" ";"
    -> @StatelessModule(name, [..ms])

type_or_type_module =
  | "type" "module" name:mod_name generic_params? impl_clause* "is" ms:module_member* "end" "module" ";"
    -> @TypeModule(name, [..ms])
  | "type" name:ident generic_params? "is" td:type_def
    -> @NamedTypeDef(name, td)

mod_name =
  | a:ident "." b:ident "." c:ident "." d:ident -> concat(a, "__", b, "__", c, "__", d)
  | a:ident "." b:ident "." c:ident             -> concat(a, "__", b, "__", c)
  | a:ident "." b:ident                         -> concat(a, "__", b)
  | a:ident                                     -> a

impl_clause =
  | "implements" type_ref when_clause? -> None

when_clause =
  | "when" (type_bound sep+ "and") -> None

type_bound =
  | ident ":" (type_ref sep+ "+") -> None

module_member =
  | s:state_block             -> s
  | r:run_block               -> r
  | "public"? d:module_item   -> d

module_item =
  | d:callable_decl           -> d
  | d:entry_decl              -> d
  | d:ghost_prop_def          -> d
  | d:type_or_type_module     -> d
  | d:constant_decl           -> d
  | d:static_backing_decl     -> d

state_block =
  | "state" fs:state_item* "end" "state" ";" -> @StateBlock([..fs])

state_item =
  | invariant_clause -> None
  | f:state_field    -> f

state_field =
  | name:ident ":" "inout" t:type_expr ";" -> @StateFieldMut(name, t)
  | name:ident ":" "in" t:type_expr ";"    -> FieldDecl(name, t)
  | name:ident ":" t:type_expr ";"         -> FieldDecl(name, t)

invariant_clause =
  | "invariant" expr ";" -> None

contract_decl =
  | "contract" ident generic_params? ("requires" (type_ref sep+ ","))? "is"
    contract_member* "end" "contract" ";"
    -> None

contract_member =
  | "monotonic"? "ghost" "property" ident ":" type_expr ";" -> None
  | "type" ident (":" (type_ref sep+ "+"))? ";"              -> None
  | invariant_clause                                        -> None
  | ("function" | "routine" | "iterator") callable_head ";" -> None

ghost_prop_def =
  | "monotonic"? "ghost" "property" ident ":" type_expr "is" expr ";" -> None

-- =========================================================================
-- 3. Callables, Entries, Generics & Static Backings
-- =========================================================================

callable_decl =
  | "function" h:callable_head "is" "external" ";"
    -> @ExternHead(h)
  | "function" h:callable_head "is" body:stmt* "end" "function" ";"
    -> @CallableDef(h, body)
  | "routine" h:callable_head "is" "external" ";"
    -> @ExternHead(h)
  | "routine" h:callable_head "is" body:stmt* "end" "routine" ";"
    -> @CallableDef(h, body)
  | "iterator" h:callable_head "is" "external" ";"
    -> @ExternHead(h)
  | "iterator" h:callable_head "is" body:stmt* "end" "iterator" ";"
    -> @CallableDef(h, body)

callable_head =
  | name:ident generic_params? "(" ps:(param sep ",") ")" ret:("->" type_expr)?
    when_clause? cs:contract_clause*
    -> @Head(name, ps, ret ?? Void, [..cs])

contract_clause =
  | "require" c:expr                     -> Assert(c)
  | "ensure" expr                        -> None
  | "decreases" expr ("by" ident)?       -> None
  | "yield_budget" ident "=>" expr       -> None
  | "yield_ensure" expr                  -> None

entry_decl =
  | "sync"? "entry" ident "(" (param sep ",") ")" ("->" type_expr)? ";" -> None

run_block =
  | "run" "(" ps:(param sep ",") ")" "is" body:stmt* "end" "run" ";"
    -> @CallableDef(@Head("run", ps, Void, []), body)

generic_params =
  | "[" (generic_param sep+ ",") "]" -> None

generic_param =
  | "constant" ident ":" type_expr                                 -> None
  | ident (":" (type_ref sep+ "+"))? (":=" type_expr)?             -> None

param =
  | "in" "self"                                    -> @SelfParam
  | "inout" "self"                                 -> @SelfParam
  | "out" "self"                                   -> @SelfParam
  | "move" "self"                                  -> @SelfParam
  | "into" "self"                                  -> @SelfParam
  | "inout" name:ident ":" t:type_expr             -> Param(name, t, ByRef)
  | "out" name:ident ":" t:type_expr               -> Param(name, t, ByRef)
  | "in" name:ident ":" t:type_expr                -> Param(name, t, ByVal)
  | "move" name:ident ":" t:type_expr              -> Param(name, t, ByVal)
  | "into" name:ident ":" t:type_expr              -> Param(name, t, ByVal)
  | name:ident ":" t:type_expr (":=" expr)?        -> Param(name, t, ByVal)
  | name:ident "=>" expr                           -> Param(name, IPtr(Unsigned), ByVal)

constant_decl =
  | "constant" name:ident ":" t:type_expr ":=" v:expr ";" -> ConstDecl(name, t, v)
  | "constant" name:ident ":=" v:expr ";"                 -> ConstDecl(name, Infer, v)

static_backing_decl =
  | "static" ident name:ident ":" t:type_expr ";" -> Global(name, t, None, false, Private)

-- =========================================================================
-- 4. Types & Bit-Exact Layouts
-- =========================================================================

type_def =
  | "record" items:record_item* record_layout? "end" "record" ";" -> @DefRecord([..items])
  | "enum" vs:(variant sep+ "," trailing) enum_layout? "end" "enum" ";" -> @DefEnum(vs)
  | "distinct" t:type_expr ";"                                    -> @DefAlias(t)
  | "opaque" ";"                                                  -> @DefAlias(Ptr(Void))
  | t:type_expr ";"                                               -> @DefAlias(t)

record_item =
  | invariant_clause        -> None
  | f:record_field          -> f

record_field =
  | name:ident ":" t:type_expr ";" -> FieldDecl(name, t)

variant =
  | name:ident "(" fs:(variant_field sep+ "," trailing) ")" -> @VariantFields(name, fs)
  | name:ident                                              -> @VariantUnit(name)

variant_field =
  | name:ident ":" t:type_expr -> FieldDecl(name, t)

type_expr =
  | "region"                                                          -> Ptr(Void)
  | "Array" "[" t:type_expr "," n:expr "]"                            -> Array(t, n)
  | "Slice" "[" t:type_expr "]"                                       -> Slice(t)
  | "Reference" "[" t:type_expr "]"                                   -> Ptr(t)
  | "FixedVector" "[" t:type_expr "," n:expr "]"                      -> StructTy([FieldDecl("data", Array(t, n)), FieldDecl("length", IPtr(Unsigned))], false)
  | base:type_ref ("range" expr ".." expr)? ("|" type_ref)*           -> base

type_ref =
  | t:type_keyword                                                    -> t
  | m:ident "." id:ident type_brackets?                               -> Qual(m, id)
  | id:ident type_brackets?                                           -> Named(id)

type_brackets =
  | "[" (type_bracket_item sep+ ",") "]" -> None

type_bracket_item =
  | "using" "=>" type_ref                              -> None
  | type_expr ("range" expr ".." expr)?                -> None
  | expr (".." expr | "range" expr ".." expr | "=>" expr)? -> None

record_layout =
  | "layout" "(" (layout_opt sep+ ",") ")" record_layout_item* -> None

record_layout_item =
  | ident ident ident expr (".." expr)? ("=>" ident)? ";" -> None

enum_layout =
  | "layout" "(" (layout_opt sep+ ",") ")" enum_layout_item* -> None

enum_layout_item =
  | ident "=>" expr ";" -> None

layout_opt =
  | ident "=>" int_lit ident -> None
  | ident "=>" ident         -> None
  | ident                    -> None

-- =========================================================================
-- 5. Statements
-- =========================================================================

stmt =
  | "constant" name:ident ":" t:type_expr ":=" v:expr ";"  -> @LetStmt(name, t, v)
  | "constant" name:ident ":" t:type_expr ";"              -> Let(name, t, None)
  | "constant" name:ident ":=" v:expr ";"                  -> @LetStmt(name, Infer, v)
  | "variable" name:ident ":" t:type_expr ":=" v:expr ";"  -> @LetStmt(name, t, v)
  | "variable" name:ident ":" t:type_expr ";"              -> Let(name, t, None)
  | "variable" name:ident ":=" v:expr ";"                  -> @LetStmt(name, Infer, v)
  | "_" ":=" e:expr ";"                                    -> ExprStmt(e)
  | "if" c:expr "then" t:stmt* rest:if_tail                -> If(c, Block(t), rest)
  | "match" e:expr "is" arms:match_arm+ "end" "match" ";"  -> @Match(e, arms)
  | "loop" invariant_clause* b:stmt* "end" "loop" ";"      -> While(LitBool(true), Block(b))
  | "for" v:ident "in" lo:expr ".." hi:expr "by" step:expr "loop" b:stmt* "end" "loop" ";"
    -> @ForByLoop(v, lo, hi, step, Block(b))
  | "for" v:ident "in" lo:expr ".." hi:expr "loop" b:stmt* "end" "loop" ";"
    -> @ForLoop(v, lo, hi, Block(b))
  | "exit" "when" c:expr ";"                               -> If(c, Break(None), Nop)
  | "exit" ";"                                             -> Break(None)
  | "continue" "when" c:expr ";"                           -> If(c, Continue(None), Nop)
  | "continue" ";"                                         -> Continue(None)
  | "tail"? "return" e:expr ";"                            -> Return(e)
  | "tail"? "return" ";"                                   -> Return(None)
  | "yield" e:expr ";"                                     -> ExprStmt(e)
  | "defer" e:expr ";"                                     -> Defer(ExprStmt(e))
  | "assert" c:expr ";"                                    -> Assert(c)
  | "pass" ";"                                             -> Nop
  | "reply" "(" "move"? e:expr ")" ";"                     -> Return(e)
  | "check" c:expr "else" s:check_else                     -> If(UnOp(LogNot, c), s, Nop)
  | "region" r:ident ":" ident "(" (call_arg sep ",") ")" "is" b:stmt* "end" "region" ";"
    -> Block([Let(r, Ptr(Void), LitNull), ..b])
  | "select" select_arm+ "end" "select" ";"                -> Nop
  | "parallel" parallel_tail "end" "parallel" ";"          -> Nop
  | lhs:expr ":=" rhs:expr ";"                             -> @AssignStmt(lhs, rhs)
  | e:expr ";"                                             -> ExprStmt(e)

if_tail =
  | "elsif" c:expr "then" t:stmt* rest:if_tail -> If(c, Block(t), rest)
  | "else" e:stmt* "end" "if" ";"              -> Block(e)
  | "end" "if" ";"                             -> Nop

check_else =
  | "tail"? "return" e:expr ";" -> Return(e)
  | "tail"? "return" ";"        -> Return(None)
  | "exit" "when" c:expr ";"    -> If(c, Break(None), Nop)
  | "exit" ";"                  -> Break(None)
  | "continue" "when" c:expr ";" -> If(c, Continue(None), Nop)
  | "continue" ";"              -> Continue(None)

select_arm =
  | "when" "accept" ident "(" (accept_param sep ",") ")" "=>" stmt* -> None
  | "when" ident ("(" expr ")")? "=>" stmt*                         -> None

accept_param =
  | "move"? ident -> None

parallel_tail =
  | "for" ident "in" expr (".." expr)? reduce_clause* "loop" stmt* -> None
  | "do" stmt* ("and" stmt*)*                                     -> None

reduce_clause =
  | "reduce" "(" (reduce_item sep+ ",") ")" -> None

reduce_item =
  | ident "=>" ("+" | "*" | "&" | "|" | "^" | ident) -> None

-- =========================================================================
-- 6. Patterns & Expressions
-- =========================================================================

match_arm =
  | "when" pats:(single_pat sep+ "|") "=>" b:stmt* -> @MatchArm(pats, Block(b))

single_pat =
  | "_"                                                        -> @PatWild
  | ("variable" | "move") id:ident                             -> @PatBind(id)
  | lo:pat_lit ".." hi:pat_lit                                 -> @PatRange(lo, hi)
  | v:pat_lit                                                  -> @PatVal(v)
  | q:pat_qual "(" ps:(single_pat sep ",") ")"                 -> @PatVariant(q, ps)
  | q:pat_qual                                                 -> @PatIdent(q)

pat_qual =
  | a:ident "." b:ident "." c:ident -> @QPat(Field(Field(Ident(a), b), c), c)
  | a:ident "." b:ident             -> @QPat(Field(Ident(a), b), b)
  | a:ident                         -> @QPat(Ident(a), a)

pat_lit =
  | "b" c:char_lit     -> LitChar(c)
  | "b" s:string_lit   -> LitStr(s)
  | "-" n:int_lit      -> UnOp(Neg, LitInt(n))
  | n:int_lit          -> LitInt(n)
  | c:char_lit         -> LitChar(c)
  | s:string_lit       -> LitStr(s)
  | "true"             -> LitBool(true)
  | "false"            -> LitBool(false)

call_arg =
  | "into" "=>" e:expr                 -> e
  | "using" "=>" type_ref              -> None
  | call_mode e:expr                   -> e
  | name:ident "=>" call_mode? e:expr  -> FieldInit(name, e)
  | e:expr                             -> e

call_mode =
  | "in"    -> None
  | "inout" -> None
  | "out"   -> None
  | "move"  -> None

primary_expr =
  | "bit_cast" "[" t:type_expr "]" "(" e:expr ")" -> BitCast(t, e)
  | "b" c:char_lit                                -> Cast(Int(8, Unsigned), LitChar(c))
  | "b" s:string_lit                              -> SliceLit(Int(8, Unsigned), Field(LitStr(s), "ptr"), Field(LitStr(s), "len"))
  | t:type_keyword "(" e:expr ")"                 -> Cast(t, e)
  | t:type_keyword                                -> t
  | "old" "(" e:expr ")"                          -> e
  | "(" e:expr ")"                                -> e
  | "[" es:(expr sep+ ",") "]"                    -> ArrayLit(es)
  | "true"                                        -> LitBool(true)
  | "false"                                       -> LitBool(false)
  | "default"                                     -> @Default
  | "self"                                        -> Ident("self")
  | "self_region"                                 -> Ident("self_region")
  | "result"                                      -> Ident("result")
  | f:float_lit                                   -> LitFloat(f)
  | n:int_lit u:unit_suffix                       -> @UnitLit(n, u)
  | n:int_lit                                     -> LitInt(n)
  | c:char_lit                                    -> Cast(Int(32, Unsigned), LitChar(c))
  | s:string_lit                                  -> LitStr(s)
  | id:ident                                      -> Ident(id)

-- =========================================================================
-- 7. Algebraic Rewrite Rules (Phase 1 Structural & Phase 2 Type-Guided)
-- =========================================================================

rewrite
  -- ---- 7.1 Compilation Unit, Imports & Namespaces ----
  | @ImportAs(@ImpPath(target, _), alias)  -> ImportAlias(alias, target)
  | @ImportPlain(@ImpPath(target, leaf))   -> ImportAlias(leaf, target)

  | @CompUnit([], items) ->
      Module([..@LowerTopItems([], items)])

  | @CompUnit(imps, items) ->
      Module([..@AttachImports(imps, items)])

  | @AttachImports(_, []) -> []
  | @AttachImports(imps, [@StatelessModule(name, ms), ..rest]) ->
      [ Namespace(name, imps, [..@LowerModMembers(ms)]),
        ..@AttachImports(imps, rest) ]
  | @AttachImports(imps, items) ->
      [ Namespace($unit, imps, [..@LowerTopItems(imps, items)]) ]

  | @LowerTopItems(_, []) -> []
  | @LowerTopItems(imps, [@StatelessModule(name, ms), ..rest]) ->
      [ Namespace(name, imps, [..@LowerModMembers(ms)]),
        ..@LowerTopItems(imps, rest) ]
  | @LowerTopItems(imps, [item, ..rest]) ->
      [ item, ..@LowerTopItems(imps, rest) ]

  | @LowerModMembers([]) -> []
  | @LowerModMembers([m, ..rest]) -> [ m, ..@LowerModMembers(rest) ]

  -- ---- 7.2 Unit Literals & Explicit Conversions ----
  | @UnitLit(n, "_B")  -> LitInt(n)
  | @UnitLit(n, "_KB") -> BinOp(Mul, LitInt(n), LitInt(1024))
  | @UnitLit(n, "_MB") -> BinOp(Mul, LitInt(n), LitInt(1048576))
  | @UnitLit(n, "_GB") -> BinOp(Mul, LitInt(n), LitInt(1073741824))
  | @UnitLit(n, "_s")  -> BinOp(Mul, LitInt(n), LitInt(1000))
  | @UnitLit(n, "_ms") -> LitInt(n)
  | @UnitLit(n, "_us") -> LitInt(n)
  | @UnitLit(n, "_ns") -> LitInt(n)
  | @UnitLit(n, _)     -> LitInt(n)

  | @TruncateCall(t, e) -> Cast(t, e)

  -- ---- 7.3 `default` Initialization & Assignment ----
  | @LetStmt(name, ty, @Default) -> Let(name, ty, None)
  | @LetStmt(name, ty, val)      -> Let(name, ty, val)

  | @AssignStmt(lhs, @Default)   -> @AssignDefault(lhs)
  | @AssignStmt(lhs, rhs)        -> Assign(lhs, rhs)

  -- ---- 7.4 Type Definitions: Records, Unit Enums, Tagged Sum-Type Enums ----
  | @NamedTypeDef(name, @DefAlias(t)) ->
      TypeAlias(name, t)

  | @NamedTypeDef(name, @DefRecord([])) ->
      TypeStruct(name=name, fields=[FieldDecl("__unit", Int(8, Unsigned))], packed=false)
  | @NamedTypeDef(name, @DefRecord(fs)) ->
      TypeStruct(name=name, fields=fs, packed=false)

  | @NamedTypeDef(name, @DefEnum(vs)) ->
      @ClassifyEnum(name, vs, vs)

  -- If any variant carries fields -> tagged sum-type struct + union + ctors
  | @ClassifyEnum(name, [], all_vs) ->
      TypeEnum(name=name, items=@UnitEnumItems(all_vs), base=Int(32, Signed), scoped=true)
  | @ClassifyEnum(name, [@VariantFields(_, _), .._], all_vs) ->
      [ TypeEnum(name=concat(name, "__Tag"), items=@TagEnumItems(all_vs), base=Int(32, Signed), scoped=true),
        TypeStruct(name=name,
                   fields=[
                     FieldDecl("__tag", Int(32, Signed)),
                     FieldDecl("__u", UnionTy(@VariantUnionFields(all_vs)))
                   ],
                   packed=false),
        ..@VariantCtors(name, all_vs) ]
  | @ClassifyEnum(name, [@VariantUnit(_), ..rest], all_vs) ->
      @ClassifyEnum(name, rest, all_vs)

  | @UnitEnumItems([]) -> []
  | @UnitEnumItems([@VariantUnit(vn), ..rest]) ->
      [ EnumItem(vn, None), ..@UnitEnumItems(rest) ]

  | @TagEnumItems([]) -> []
  | @TagEnumItems([@VariantUnit(vn), ..rest]) ->
      [ EnumItem(vn, None), ..@TagEnumItems(rest) ]
  | @TagEnumItems([@VariantFields(vn, _), ..rest]) ->
      [ EnumItem(vn, None), ..@TagEnumItems(rest) ]

  | @VariantUnionFields([]) -> []
  | @VariantUnionFields([@VariantUnit(_), ..rest]) ->
      @VariantUnionFields(rest)
  | @VariantUnionFields([@VariantFields(vn, fs), ..rest]) ->
      [ FieldDecl(vn, StructTy(fs, false)), ..@VariantUnionFields(rest) ]

  | @VariantCtors(_, []) -> []
  | @VariantCtors(ename, [@VariantUnit(vn), ..rest]) ->
      [ Global(concat(ename, "__", vn), Named(ename),
               StructLit(Named(ename), [FieldInit("__tag", Field(Ident(concat(ename, "__Tag")), vn))]),
               true, Private),
        ..@VariantCtors(ename, rest) ]
  | @VariantCtors(ename, [@VariantFields(vn, fs), ..rest]) ->
      [ Func(name=concat(ename, "__", vn),
             params=@FieldsToParams(fs),
             ret=Named(ename),
             body=Block([
               Let($ev, Named(ename), None),
               Assign(Field(Ident($ev), "__tag"), Field(Ident(concat(ename, "__Tag")), vn)),
               ..@AssignVariantFields($ev, vn, fs),
               Return(Ident($ev))
             ]),
             cc=Internal, linkage=Private),
        ..@VariantCtors(ename, rest) ]

  | @FieldsToParams([]) -> []
  | @FieldsToParams([FieldDecl(fn, ft), ..rest]) ->
      [ Param(fn, ft, ByVal), ..@FieldsToParams(rest) ]

  | @AssignVariantFields(_, _, []) -> []
  | @AssignVariantFields(ev, vn, [FieldDecl(fn, _), ..rest]) ->
      [ Assign(Field(Field(Field(Ident(ev), "__u"), vn), fn), Ident(fn)),
        ..@AssignVariantFields(ev, vn, rest) ]

  -- ---- 7.5 `type module`, `view module`, `region module` Lowering ----
  | @StateFieldMut(name, Slice(elem)) -> FieldDecl(name, Slice(elem))
  | @StateFieldMut(name, t)           -> FieldDecl(name, Ptr(t))

  | @TypeModule(name, ms) ->
      [ TypeStruct(name=name, fields=@NonEmptyFields(@ExtractStateFields(ms)), packed=false),
        ..@ExtractModItems(name, ms) ]

  | @RegionModule(name, ms) ->
      [ TypeStruct(name=name,
                   fields=[FieldDecl("self_region", Ptr(Void)), ..@ExtractStateFields(ms)],
                   packed=false),
        ..@ExtractModItems(name, ms) ]

  | @NonEmptyFields([]) -> [ FieldDecl("__unit", Int(8, Unsigned)) ]
  | @NonEmptyFields(fs) -> fs

  | @ExtractStateFields([]) -> []
  | @ExtractStateFields([@StateBlock(fs), ..rest]) ->
      [ ..fs, ..@ExtractStateFields(rest) ]
  | @ExtractStateFields([_, ..rest]) ->
      @ExtractStateFields(rest)

  | @ExtractModItems(_, []) -> []
  | @ExtractModItems(owner, [@StateBlock(_), ..rest]) ->
      @ExtractModItems(owner, rest)
  | @ExtractModItems(owner, [@CallableDef(@Head(fn, ps, ret, reqs), body), ..rest]) ->
      [ Func(name=concat(owner, "__", fn),
             params=@BindSelfParams(owner, ps),
             ret=ret,
             body=Block([..reqs, ..body]),
             cc=Internal, linkage=Private),
        ..@ExtractModItems(owner, rest) ]
  | @ExtractModItems(owner, [@ExternHead(@Head(fn, ps, ret, _)), ..rest]) ->
      [ Extern(name=concat(owner, "__", fn), link=fn,
               params=@BindSelfParams(owner, ps), ret=ret, cc=C, varargs=false),
        ..@ExtractModItems(owner, rest) ]
  | @ExtractModItems(owner, [ConstDecl(cn, ct, cv), ..rest]) ->
      [ ConstDecl(concat(owner, "__", cn), ct, cv),
        ..@ExtractModItems(owner, rest) ]
  | @ExtractModItems(owner, [other, ..rest]) ->
      [ other, ..@ExtractModItems(owner, rest) ]

  | @BindSelfParams(_, []) -> []
  | @BindSelfParams(owner, [@SelfParam, ..rest]) ->
      [ Param("self", Ptr(Named(owner)), ByVal), ..@BindSelfParams(owner, rest) ]
  | @BindSelfParams(owner, [p, ..rest]) ->
      [ p, ..@BindSelfParams(owner, rest) ]

  -- ---- 7.6 Top-Level Functions, Routines, Externals & `main` ----
  | @ExternHead(@Head(name, ps, ret, _)) ->
      Extern(name=name, link=name, params=ps, ret=ret, cc=C, varargs=false)

  | @CallableDef(@Head("main", ps, Void, reqs), body) ->
      Func(name="main", params=ps, ret=Int(32, Signed),
           body=Block([..reqs, ..body, Return(LitInt(0))]),
           cc=C, linkage=Export)
  | @CallableDef(@Head("main", ps, ret, reqs), body) ->
      Func(name="main", params=ps, ret=ret,
           body=Block([..reqs, ..body]),
           cc=C, linkage=Export)
  | @CallableDef(@Head(name, ps, ret, reqs), body) ->
      Func(name=name, params=ps, ret=ret,
           body=Block([..reqs, ..body]),
           cc=Internal, linkage=Private)

  -- ---- 7.7 Empty-Safe, Overflow-Safe Ada/Axial `for` Loops ----
  | @ForLoop(v, lo, hi, body) ->
      Block([
        Let($lo, Infer, lo),
        Let($hi, Infer, hi),
        Let($cur, TypeOf(BinOp(Add, Ident($lo), Ident($hi))), Ident($lo)),
        Let($end, TypeOf(BinOp(Add, Ident($lo), Ident($hi))), Ident($hi)),
        Let($go, Bool, BinOp(Le, Ident($cur), Ident($end))),
        While(Ident($go),
              Block([
                Let(v, Infer, Ident($cur)),
                If(BinOp(Eq, Ident($cur), Ident($end)),
                   Assign(Ident($go), LitBool(false)),
                   Assign(Ident($cur), BinOp(Add, Ident($cur), LitInt(1)))),
                body
              ]))
      ])

  | @ForByLoop(v, lo, hi, step, body) ->
      Block([
        Let($lo, Infer, lo),
        Let($hi, Infer, hi),
        Let($st, Infer, step),
        Let($cur, TypeOf(BinOp(Add, Ident($lo), Ident($hi))), Ident($lo)),
        Let($end, TypeOf(BinOp(Add, Ident($lo), Ident($hi))), Ident($hi)),
        Let($go, Bool, BinOp(Le, Ident($cur), Ident($end))),
        While(Ident($go),
              Block([
                Let(v, Infer, Ident($cur)),
                If(BinOp(Le, BinOp(Sub, Ident($end), Ident($cur)), BinOp(Sub, Ident($st), LitInt(1))),
                   Assign(Ident($go), LitBool(false)),
                   Assign(Ident($cur), BinOp(Add, Ident($cur), Ident($st)))),
                body
              ]))
      ])

  -- ---- 7.8 Built-in Math & Bootstrap Intrinsics ----
  | @CallExpr(Ident("clamp"), [x, lo, hi]) ->
      Intrinsic(Min, [Intrinsic(Max, [@UnwrapArg(x), @UnwrapArg(lo)]), @UnwrapArg(hi)])
  | @CallExpr(Ident("min"), [a, b])   -> Intrinsic(Min, [@UnwrapArg(a), @UnwrapArg(b)])
  | @CallExpr(Ident("max"), [a, b])   -> Intrinsic(Max, [@UnwrapArg(a), @UnwrapArg(b)])
  | @CallExpr(Ident("abs"), [x])      -> Intrinsic(Abs, [@UnwrapArg(x)])
  | @CallExpr(Ident("sqrt"), [x])     -> Intrinsic(Sqrt, [@UnwrapArg(x)])
  | @CallExpr(Ident("print"), args)   -> Intrinsic(Print, @StripNamed(args))
  | @CallExpr(Ident("println"), args) -> Intrinsic(Println, @StripNamed(args))
  | @CallExpr(Ident("alloc"), [n])    -> Intrinsic(Alloc, [@UnwrapArg(n)])
  | @CallExpr(Ident("realloc"), [p, n]) -> Intrinsic(Realloc, [@UnwrapArg(p), @UnwrapArg(n)])
  | @CallExpr(Ident("free"), [p])     -> Intrinsic(Free, [@UnwrapArg(p)])
  | @CallExpr(Ident("arg_count"), []) -> Intrinsic(ArgCount, [])
  | @CallExpr(Ident("arg_str"), [i])  -> Intrinsic(ArgStr, [@UnwrapArg(i)])

  | @UnwrapArg(FieldInit(_, v)) -> v
  | @UnwrapArg(v)               -> v

  | @StripNamed([]) -> []
  | @StripNamed([FieldInit(_, v), ..rest]) -> [ v, ..@StripNamed(rest) ]
  | @StripNamed([v, ..rest])               -> [ v, ..@StripNamed(rest) ]

  -- ---- 7.9 Phase-2 Type-Guided Rewrites ----

  -- Readable built-in attributes: `.length` and `.pointer` on Slice, String, Array
  | Field(base, "length") when base : Slice(_)       -> Field(base, "len")
  | Field(base, "length") when base : Ptr(Slice(_))  -> Field(base, "len")
  | Field(base, "length") when base : String         -> Field(base, "len")
  | Field(base, "length") when base : Ptr(String)    -> Field(base, "len")
  | Field(base, "length") when base : Array(_)       -> Cast(IPtr(Unsigned), Intrinsic(Len, [base]))
  | Field(base, "length") when base : Ptr(Array(_))  -> Cast(IPtr(Unsigned), Intrinsic(Len, [Deref(base)]))

  | Field(base, "pointer") when base : Slice(_)      -> Field(base, "ptr")
  | Field(base, "pointer") when base : Ptr(Slice(_)) -> Field(base, "ptr")
  | Field(base, "pointer") when base : String        -> Field(base, "ptr")
  | Field(base, "pointer") when base : Ptr(String)   -> Field(base, "ptr")

  -- Reject removed `.len` / `.ptr` attributes on Slice, String, Array (allow on user records/modules)
  | @LegacyAttr(base, "len") when base : Slice(_)       -> Field(base, "__removed_attr_len__use_length")
  | @LegacyAttr(base, "len") when base : Ptr(Slice(_))  -> Field(base, "__removed_attr_len__use_length")
  | @LegacyAttr(base, "len") when base : String         -> Field(base, "__removed_attr_len__use_length")
  | @LegacyAttr(base, "len") when base : Ptr(String)    -> Field(base, "__removed_attr_len__use_length")
  | @LegacyAttr(base, "len") when base : Array(_)       -> Field(base, "__removed_attr_len__use_length")
  | @LegacyAttr(base, "len") when base : Ptr(Array(_))  -> Field(base, "__removed_attr_len__use_length")

  | @LegacyAttr(base, "ptr") when base : Slice(_)       -> Field(base, "__removed_attr_ptr__use_pointer")
  | @LegacyAttr(base, "ptr") when base : Ptr(Slice(_))  -> Field(base, "__removed_attr_ptr__use_pointer")
  | @LegacyAttr(base, "ptr") when base : String         -> Field(base, "__removed_attr_ptr__use_pointer")
  | @LegacyAttr(base, "ptr") when base : Ptr(String)    -> Field(base, "__removed_attr_ptr__use_pointer")

  | @LegacyAttr(base, item) when base : is_type and base : Struct(T) ->
      Qual(T, item)
  | @CallExpr(@LegacyAttr(recv, meth), args) when recv : !is_type and recv : Struct(T) ->
      Call(Qual(T, meth), [ AddrOf(recv), ..@StripNamed(args) ])
  | @CallExpr(@LegacyAttr(recv, meth), args) when recv : !is_type and recv : Ptr(Struct(T)) ->
      Call(Qual(T, meth), [ recv, ..@StripNamed(args) ])
  | @LegacyAttr(base, item) when base : _ ->
      Field(base, item)

  -- `default` assignment to any typed place
  | @AssignDefault(lhs) when lhs : E ->
      Block([Let($z, E, None), Assign(lhs, Ident($z))])

  -- Static member / 0-field tagged enum variant / type-module constant: `Type.Item`
  | Field(base, item) when base : is_type and base : Struct(T) ->
      Qual(T, item)

  -- Instance method calls: `obj.method(args)` / `self.method(args)`
  | @CallExpr(Field(recv, meth), args) when recv : !is_type and recv : Struct(T) ->
      Call(Qual(T, meth), [ AddrOf(recv), ..@StripNamed(args) ])
  | @CallExpr(Field(recv, meth), args) when recv : !is_type and recv : Ptr(Struct(T)) ->
      Call(Qual(T, meth), [ recv, ..@StripNamed(args) ])

  -- Record construction: `Point(x => 1, y => 2)` or `Point(1, 2)`
  | @CallExpr(fn, args) when fn : is_type and fn : Struct(T) ->
      StructLit(Named(T), args)

  -- Distinct / alias explicit numeric conversion: `ExprId(idx)`
  | @CallExpr(fn, [arg]) when fn : is_type and fn : !Struct and fn : E ->
      Cast(E, @UnwrapArg(arg))

  -- Regular function / associated function / tagged enum variant constructor call
  | @CallExpr(fn, args) when fn : !is_type ->
      Call(fn, @StripNamed(args))

  -- Postfix `?` propagation on Result-like structs with `__tag` / `__u.Ok`
  | @TryOp(expr) when expr : Struct(T) ->
      BlockExpr([
        Let($res, Named(T), expr),
        If(BinOp(Ne, Field(Ident($res), "__tag"), LitInt(0)),
           Return(Ident($res)),
           Nop)
      ], TupleGet(Field(Field(Ident($res), "__u"), "Ok"), 0))

  -- Saturating arithmetic (+|, -|, *|)
  | @SatAdd(a, b) when a : Int(_, Unsigned) and a : E ->
      BlockExpr([
        Let($x, E, a),
        Let($y, E, b),
        Let($s, E, BinOp(AddWrap, Ident($x), Ident($y)))
      ], Ternary(BinOp(Lt, Ident($s), Ident($x)),
                 UnOp(BitNot, Cast(E, LitInt(0))),
                 Ident($s)))

  | @SatSub(a, b) when a : Int(_, Unsigned) and a : E ->
      BlockExpr([
        Let($x, E, a),
        Let($y, E, b)
      ], Ternary(BinOp(Lt, Ident($x), Ident($y)),
                 Cast(E, LitInt(0)),
                 BinOp(SubWrap, Ident($x), Ident($y))))

  | @SatAdd(a, b) when a : Int(8, Signed) ->
      BlockExpr([Let($r, Int(32, Signed), BinOp(Add, Cast(Int(32, Signed), a), Cast(Int(32, Signed), b)))],
                Cast(Int(8, Signed), Intrinsic(Min, [Intrinsic(Max, [Ident($r), LitInt(-128)]), LitInt(127)])))
  | @SatAdd(a, b) when a : Int(16, Signed) ->
      BlockExpr([Let($r, Int(32, Signed), BinOp(Add, Cast(Int(32, Signed), a), Cast(Int(32, Signed), b)))],
                Cast(Int(16, Signed), Intrinsic(Min, [Intrinsic(Max, [Ident($r), LitInt(-32768)]), LitInt(32767)])))
  | @SatAdd(a, b) when a : Int(32, Signed) ->
      BlockExpr([Let($r, Int(64, Signed), BinOp(Add, Cast(Int(64, Signed), a), Cast(Int(64, Signed), b)))],
                Cast(Int(32, Signed), Intrinsic(Min, [Intrinsic(Max, [Ident($r), LitInt(-2147483648)]), LitInt(2147483647)])))
  | @SatAdd(a, b) when a : Int(64, Signed) ->
      BlockExpr([Let($r, Int(128, Signed), BinOp(AddWrap, Cast(Int(128, Signed), a), Cast(Int(128, Signed), b)))],
                Cast(Int(64, Signed), Intrinsic(Min, [Intrinsic(Max, [Ident($r), Cast(Int(128, Signed), BinOp(SubWrap, LitInt(-9223372036854775807), LitInt(1)))]), Cast(Int(128, Signed), LitInt(9223372036854775807))])))

  | @SatSub(a, b) when a : Int(8, Signed) ->
      BlockExpr([Let($r, Int(32, Signed), BinOp(Sub, Cast(Int(32, Signed), a), Cast(Int(32, Signed), b)))],
                Cast(Int(8, Signed), Intrinsic(Min, [Intrinsic(Max, [Ident($r), LitInt(-128)]), LitInt(127)])))
  | @SatSub(a, b) when a : Int(16, Signed) ->
      BlockExpr([Let($r, Int(32, Signed), BinOp(Sub, Cast(Int(32, Signed), a), Cast(Int(32, Signed), b)))],
                Cast(Int(16, Signed), Intrinsic(Min, [Intrinsic(Max, [Ident($r), LitInt(-32768)]), LitInt(32767)])))
  | @SatSub(a, b) when a : Int(32, Signed) ->
      BlockExpr([Let($r, Int(64, Signed), BinOp(Sub, Cast(Int(64, Signed), a), Cast(Int(64, Signed), b)))],
                Cast(Int(32, Signed), Intrinsic(Min, [Intrinsic(Max, [Ident($r), LitInt(-2147483648)]), LitInt(2147483647)])))
  | @SatSub(a, b) when a : Int(64, Signed) ->
      BlockExpr([Let($r, Int(128, Signed), BinOp(SubWrap, Cast(Int(128, Signed), a), Cast(Int(128, Signed), b)))],
                Cast(Int(64, Signed), Intrinsic(Min, [Intrinsic(Max, [Ident($r), Cast(Int(128, Signed), BinOp(SubWrap, LitInt(-9223372036854775807), LitInt(1)))]), Cast(Int(128, Signed), LitInt(9223372036854775807))])))

  | @SatMul(a, b) when a : Int(8, Unsigned) ->
      BlockExpr([Let($r, Int(32, Unsigned), BinOp(MulWrap, Cast(Int(32, Unsigned), a), Cast(Int(32, Unsigned), b)))],
                Cast(Int(8, Unsigned), Intrinsic(Min, [Ident($r), Cast(Int(32, Unsigned), LitInt(255))])))
  | @SatMul(a, b) when a : Int(16, Unsigned) ->
      BlockExpr([Let($r, Int(64, Unsigned), BinOp(MulWrap, Cast(Int(64, Unsigned), a), Cast(Int(64, Unsigned), b)))],
                Cast(Int(16, Unsigned), Intrinsic(Min, [Ident($r), Cast(Int(64, Unsigned), LitInt(65535))])))
  | @SatMul(a, b) when a : Int(32, Unsigned) ->
      BlockExpr([Let($r, Int(64, Unsigned), BinOp(MulWrap, Cast(Int(64, Unsigned), a), Cast(Int(64, Unsigned), b)))],
                Cast(Int(32, Unsigned), Intrinsic(Min, [Ident($r), Cast(Int(64, Unsigned), LitInt(4294967295))])))
  | @SatMul(a, b) when a : Int(8, Signed) ->
      BlockExpr([Let($r, Int(32, Signed), BinOp(MulWrap, Cast(Int(32, Signed), a), Cast(Int(32, Signed), b)))],
                Cast(Int(8, Signed), Intrinsic(Min, [Intrinsic(Max, [Ident($r), LitInt(-128)]), LitInt(127)])))
  | @SatMul(a, b) when a : Int(16, Signed) ->
      BlockExpr([Let($r, Int(32, Signed), BinOp(MulWrap, Cast(Int(32, Signed), a), Cast(Int(32, Signed), b)))],
                Cast(Int(16, Signed), Intrinsic(Min, [Intrinsic(Max, [Ident($r), LitInt(-32768)]), LitInt(32767)])))
  | @SatMul(a, b) when a : Int(32, Signed) ->
      BlockExpr([Let($r, Int(64, Signed), BinOp(MulWrap, Cast(Int(64, Signed), a), Cast(Int(64, Signed), b)))],
                Cast(Int(32, Signed), Intrinsic(Min, [Intrinsic(Max, [Ident($r), LitInt(-2147483648)]), LitInt(2147483647)])))
  | @SatMul(a, b) when a : Int(64, Signed) ->
      BlockExpr([Let($r, Int(128, Signed), BinOp(MulWrap, Cast(Int(128, Signed), a), Cast(Int(128, Signed), b)))],
                Cast(Int(64, Signed), Intrinsic(Min, [Intrinsic(Max, [Ident($r), Cast(Int(128, Signed), BinOp(SubWrap, LitInt(-9223372036854775807), LitInt(1)))]), Cast(Int(128, Signed), LitInt(9223372036854775807))])))

  -- ---- 7.10 Exhaustive `match` Lowering (Tagged Enums, Slices, Scalars) ----
  | @Match(scrut, arms) when scrut : Struct(T) ->
      Block([
        Let($scrut, Named(T), scrut),
        Switch(Field(Ident($scrut), "__tag"),
               @EnumMatchArms(T, $scrut, arms),
               @MatchDefault($scrut, arms))
      ])

  | @Match(scrut, arms) when scrut : Slice(Int(8, Unsigned)) ->
      Block([
        Let($scrut, String, Cast(String, scrut)),
        Switch(Ident($scrut),
               @ScalarMatchArms(arms),
               @MatchDefault($scrut, arms))
      ])

  | @Match(scrut, arms) when scrut : _ ->
      Block([
        Let($scrut, Infer, scrut),
        Switch(Ident($scrut),
               @ScalarMatchArms(arms),
               @MatchDefault($scrut, arms))
      ])

  -- Tagged enum arms (with payload destructuring via TupleGet)
  | @EnumMatchArms(_, _, []) -> []
  | @EnumMatchArms(tname, sv, [@MatchArm([@PatWild], _), ..rest]) ->
      @EnumMatchArms(tname, sv, rest)
  | @EnumMatchArms(tname, sv, [@MatchArm([@PatBind(_)], _), ..rest]) ->
      @EnumMatchArms(tname, sv, rest)
  | @EnumMatchArms(tname, sv, [@MatchArm([@PatVariant(@QPat(_, vn), ps)], body), ..rest]) ->
      [ CaseArm([CaseVal(Field(Ident(concat(tname, "__Tag")), vn))],
                Block([..@BindPayload(Field(Field(Ident(sv), "__u"), vn), ps, 0), body])),
        ..@EnumMatchArms(tname, sv, rest) ]
  | @EnumMatchArms(tname, sv, [@MatchArm(pats, body), ..rest]) ->
      [ CaseArm(@EnumTagPats(tname, pats), body),
        ..@EnumMatchArms(tname, sv, rest) ]

  | @EnumTagPats(_, []) -> []
  | @EnumTagPats(tname, [@PatIdent(@QPat(_, vn)), ..rest]) ->
      [ CaseVal(Field(Ident(concat(tname, "__Tag")), vn)), ..@EnumTagPats(tname, rest) ]
  | @EnumTagPats(tname, [@PatVariant(@QPat(_, vn), _), ..rest]) ->
      [ CaseVal(Field(Ident(concat(tname, "__Tag")), vn)), ..@EnumTagPats(tname, rest) ]
  | @EnumTagPats(tname, [_, ..rest]) ->
      @EnumTagPats(tname, rest)

  | @BindPayload(_, [], _) -> []
  | @BindPayload(u, [@PatWild, ..rest], idx) ->
      @BindPayload(u, rest, @NextIdx(idx))
  | @BindPayload(u, [@PatBind(vn), ..rest], idx) ->
      [ Let(vn, Infer, TupleGet(u, idx)), ..@BindPayload(u, rest, @NextIdx(idx)) ]
  | @BindPayload(u, [@PatIdent(@QPat(_, vn)), ..rest], idx) ->
      [ Let(vn, Infer, TupleGet(u, idx)), ..@BindPayload(u, rest, @NextIdx(idx)) ]

  | @NextIdx(0)  -> 1
  | @NextIdx(1)  -> 2
  | @NextIdx(2)  -> 3
  | @NextIdx(3)  -> 4
  | @NextIdx(4)  -> 5
  | @NextIdx(5)  -> 6
  | @NextIdx(6)  -> 7
  | @NextIdx(7)  -> 8
  | @NextIdx(8)  -> 9
  | @NextIdx(9)  -> 10
  | @NextIdx(10) -> 11
  | @NextIdx(11) -> 12
  | @NextIdx(12) -> 13
  | @NextIdx(13) -> 14
  | @NextIdx(14) -> 15
  | @NextIdx(15) -> 16

  -- Scalar / Unit Enum / String / Byte-Slice arms
  | @ScalarMatchArms([]) -> []
  | @ScalarMatchArms([@MatchArm([@PatWild], _), ..rest]) ->
      @ScalarMatchArms(rest)
  | @ScalarMatchArms([@MatchArm([@PatBind(_)], _), ..rest]) ->
      @ScalarMatchArms(rest)
  | @ScalarMatchArms([@MatchArm(pats, body), ..rest]) ->
      [ CaseArm(@ScalarPats(pats), body), ..@ScalarMatchArms(rest) ]

  | @ScalarPats([]) -> []
  | @ScalarPats([@PatRange(lo, hi), ..rest]) ->
      [ CaseRange(lo, hi), ..@ScalarPats(rest) ]
  | @ScalarPats([@PatVal(v), ..rest]) ->
      [ CaseVal(v), ..@ScalarPats(rest) ]
  | @ScalarPats([@PatIdent(@QPat(expr, _)), ..rest]) ->
      [ CaseVal(expr), ..@ScalarPats(rest) ]
  | @ScalarPats([_, ..rest]) ->
      @ScalarPats(rest)

  -- Default arm extraction (`_` or catch-all binding)
  | @MatchDefault(_, []) -> Nop
  | @MatchDefault(_, [@MatchArm([@PatWild], body), .._]) -> body
  | @MatchDefault(sv, [@MatchArm([@PatBind(vn)], body), .._]) ->
      Block([Let(vn, Infer, Ident(sv)), body])
  | @MatchDefault(sv, [_, ..rest]) ->
      @MatchDefault(sv, rest)
