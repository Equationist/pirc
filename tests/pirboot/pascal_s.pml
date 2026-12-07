-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Pascal-S (Niklaus Wirth, 1975) declarative PML specification -> PIR v1.0.0 HIR.
-- Built step-by-step in docs/PML_TUTORIAL.md.

language "pascal-s"

policy
  case_sensitive   = false      -- Pascal-S is case-insensitive (`BEGIN` == `begin`)
  int_overflow     = Trap       -- Checked arithmetic -> PIR [trap_s]
  int_div          = Trap       -- Division by zero traps -> PIR [trap]
  shift_oob        = Mask
  default_cc       = Internal
  aggregate_pass   = ByValue    -- Records and arrays pass by value unless `var`
  string_repr      = CStr       -- NUL-terminated C strings for easy output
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

types
  | "integer" -> Int(32, Signed)
  | "real"    -> Float(64)
  | "boolean" -> Bool
  | "char"    -> Int(8, Unsigned)
  | "string"  -> String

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

compound =
  | "begin" stmts:(stmt sep ";" trailing) "end" -> Block(stmts)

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

rewrite
  -- 1. Unpack multi-name declarations recursively
  | @FieldGroup([], _) -> []
  | @FieldGroup([name, ..rest], t) ->
      [ FieldDecl(name, t), ..@FieldGroup(rest, t) ]

  | @GlobalGroup([], _) -> []
  | @GlobalGroup([name, ..rest], t) ->
      [ Global(name, t, None, false), ..@GlobalGroup(rest, t) ]

  | @LocalGroup([], _) -> []
  | @LocalGroup([name, ..rest], t) ->
      [ Let(name, t, None), ..@LocalGroup(rest, t) ]

  | @ParamGroup([], _, _) -> []
  | @ParamGroup([name, ..rest], t, mode) ->
      [ Param(name, t, mode), ..@ParamGroup(rest, t, mode) ]

  -- 2. Multi-dimensional Pascal arrays: array [1..2, 1..3] of T -> ArrayRange(ArrayRange(T, 1, 3), 1, 2)
  | @ArrayDims([], elem) -> elem
  | @ArrayDims([@Range(lo, hi), ..rest], elem) ->
      ArrayRange(@ArrayDims(rest, elem), lo, hi)

  -- 3. Multi-dimensional indexing: m[i, j] -> @Subscript(@Subscript(m, i), j)
  | @IndexList(base, []) -> base
  | @IndexList(base, [idx, ..rest]) ->
      @IndexList(@Subscript(base, idx), rest)

  -- 4. Pascal-S function return convention: assigning to the function's own name
  | @PascalFunc(name, params, ret, locals, body) ->
      Func(name=name, params=params, ret=ret, cc=Internal, linkage=Private,
           body=Block([
             Let(name, ret, None),
             ..locals,
             body,
             Return(Ident(name))
           ]))

  -- 5. Hygienic control-flow and helper desugaring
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

  -- Hygienic sqr(x): evaluates x exactly once using BlockExpr
  | @Sqr(x) ->
      BlockExpr([ Let($v, Infer, x) ], BinOp(Mul, Ident($v), Ident($v)))

  -- 6. Type-shape guarded indexing: Pascal strings are 1-based; arrays use ArrayRange bounds
  | @Subscript(base, idx) when base : String ->
      Index(base, BinOp(Sub, idx, LitInt(1)))

  | @Subscript(base, idx) when base : Array(_) | Ptr(_) ->
      Index(base, idx)
