-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Blaise (Object Pascal) declarative PML bootstrap specification -> PIR v1.0.0 HIR.

language "blaise-bootstrap"

policy
  case_sensitive   = false
  int_overflow     = Trap       -- Wrap | Trap | Unsafe
  int_div          = Trap       -- Trap | Wrap | Unsafe
  shift_oob        = Mask       -- Mask | Trap | Unsafe
  default_cc       = Internal   -- Internal | C
  aggregate_pass   = ByValue    -- ByValue | ByRef
  string_repr      = CStr       -- CStr | Slice | Pascal | Blaise
  array_base       = Explicit   -- Zero | Explicit
  implicit_widen   = true
  auto_deref_field = true

lexer
  layout         = Free
  line_comment   = "//"
  block_comment  = "{" .. "}" nested
  block_comment  = "(*" .. "*)"
  ident          = /[A-Za-z_][A-Za-z0-9_]*/
  int_lit        = /\$[0-9A-Fa-f]+|0[xX][0-9A-Fa-f]+|0[bB][01]+|[0-9]+/
  string_lit     = '\'' escape_pascal '\''
  keywords       = "program" "type" "record" "packed" "var" "const" "out"
                   "procedure" "function" "begin" "end" "if" "then" "else"
                   "while" "do" "repeat" "until" "for" "to" "downto" "case"
                   "of" "and" "or" "xor" "not" "div" "mod" "shl" "shr"
                   "true" "false" "nil" "external" "name" "varargs" "array"
                   "break" "continue" "exit" "defer"

types
  | "boolean"   -> Bool
  | "char"      -> Int(8, Unsigned)
  | "byte"      -> Int(8, Unsigned)
  | "uint8"     -> Int(8, Unsigned)
  | "int8"      -> Int(8, Signed)
  | "shortint"  -> Int(8, Signed)
  | "int16"     -> Int(16, Signed)
  | "smallint"  -> Int(16, Signed)
  | "uint16"    -> Int(16, Unsigned)
  | "word"      -> Int(16, Unsigned)
  | "int32"     -> Int(32, Signed)
  | "integer"   -> Int(32, Signed)
  | "longint"   -> Int(32, Signed)
  | "uint32"    -> Int(32, Unsigned)
  | "cardinal"  -> Int(32, Unsigned)
  | "int64"     -> Int(64, Signed)
  | "int"       -> Int(64, Signed)
  | "uint64"    -> Int(64, Unsigned)
  | "qword"     -> Int(64, Unsigned)
  | "ptrint"    -> IPtr(Signed)
  | "ptruint"   -> IPtr(Unsigned)
  | "float32"   -> Float(32)
  | "single"    -> Float(32)
  | "float64"   -> Float(64)
  | "double"    -> Float(64)
  | "real"      -> Float(64)
  | "pointer"   -> Ptr(Void)
  | "pchar"     -> Ptr(Int(8, Unsigned))
  | "string"    -> String

operators expr
  | 11 postfix : "." meth:ident "(" args:(expr sep ",") ")" -> @MethodCall(lhs, meth, args)
               | "(" args:(expr sep ",") ")"                -> Call(lhs, args)
               | "." field:ident                            -> Field(lhs, field)
               | "[" idx:expr "]"                           -> Index(lhs, idx)
               | "^"                                        -> Deref(lhs)
  | 10 prefix  : "-"   -> UnOp(Neg, rhs)
               | "+"   -> UnOp(Pos, rhs)
               | "not" -> UnOp(LogNot, rhs)
               | "@"   -> AddrOf(rhs)
  |  9 left    : "*"   -> BinOp(Mul, lhs, rhs)
               | "/"   -> BinOp(FDiv, lhs, rhs)
               | "div" -> BinOp(Div, lhs, rhs)
               | "mod" -> BinOp(Rem, lhs, rhs)
               | "and" -> BinOp(LogAnd, lhs, rhs)
               | "shl" -> BinOp(Shl, lhs, rhs)
               | "shr" -> BinOp(Shr, lhs, rhs)
  |  8 left    : "+"   -> BinOp(Add, lhs, rhs)
               | "-"   -> BinOp(Sub, lhs, rhs)
               | "or"  -> BinOp(LogOr, lhs, rhs)
               | "xor" -> BinOp(BitXor, lhs, rhs)
  |  7 non     : "="   -> BinOp(Eq, lhs, rhs)   | "<>" -> BinOp(Ne, lhs, rhs)
               | "<"   -> BinOp(Lt, lhs, rhs)   | "<=" -> BinOp(Le, lhs, rhs)
               | ">"   -> BinOp(Gt, lhs, rhs)   | ">=" -> BinOp(Ge, lhs, rhs)

grammar start = program

program =
  | "program" ident ";" decls:section* main:compound "."
    -> Module([
         ..decls,
         Func(name="main", params=[], ret=Int(32, Signed),
              body=Block([main, Return(LitInt(0))]),
              cc=C, linkage=Export)
       ])

ty =
  | "^" t:ty                                         -> Ptr(t)
  | "array" "[" lo:expr ".." hi:expr "]" "of" t:ty   -> ArrayRange(t, lo, hi)
  | "array" "of" t:ty                                -> Slice(t)
  | t:type_keyword                                   -> t
  | id:ident                                         -> Named(id)

section =
  | "type" ts:type_def+                              -> ts
  | "const" cs:const_def+                            -> cs
  | "var" vs:global_group+                           -> vs
  | fn:routine_def                                   -> fn

type_def =
  | name:ident "=" "packed" "record" fs:record_member+ "end" ";"
    -> TypeStruct(name=name, fields=[..fs], packed=true)
  | name:ident "=" "record" fs:record_member+ "end" ";"
    -> TypeStruct(name=name, fields=[..fs], packed=false)
  | name:ident "=" "(" items:(enum_item sep+ ",") ")" ";"
    -> TypeEnum(name, items)
  | name:ident "=" t:ty ";"
    -> TypeAlias(name, t)

enum_item =
  | name:ident "=" v:expr                            -> EnumItem(name, v)
  | name:ident                                       -> EnumItem(name, None)

record_member =
  | "function" ident param_list? ":" ty ";"          -> None
  | "procedure" ident param_list? ";"                -> None
  | names:(ident sep+ ",") ":" t:ty ";"              -> @FieldGroup(names, t)

const_def =
  | name:ident ":" t:ty "=" v:expr ";"               -> ConstDecl(name, t, v)
  | name:ident "=" v:expr ";"                        -> ConstDecl(name, Infer, v)

global_group =
  | names:(ident sep+ ",") ":" t:ty ";"              -> @GlobalGroup(names, t)

local_vars =
  | "var" vs:local_group+                            -> vs

local_group =
  | names:(ident sep+ ",") ":" t:ty ";"              -> @LocalGroup(names, t)

param_list =
  | "(" ps:(param_group sep ";") ")"                 -> ps

param_group =
  | "var"   names:(ident sep+ ",") ":" t:ty          -> @ParamGroup(names, t, ByRef)
  | "out"   names:(ident sep+ ",") ":" t:ty          -> @ParamGroup(names, t, ByRef)
  | "const" names:(ident sep+ ",") ":" t:ty          -> @ParamGroup(names, t, ByVal)
  | names:(ident sep+ ",") ":" t:ty                  -> @ParamGroup(names, t, ByVal)

routine_def =
  -- External C ABI declarations (Blaise syntax: external 'c' name 'strlen'; [varargs;])
  | "function" name:ident ps:param_list? ":" ret:ty ";" "external" string_lit "name" sym:string_lit ";" "varargs" ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=ret, cc=C, varargs=true)
  | "function" name:ident ps:param_list? ":" ret:ty ";" "external" string_lit "name" sym:string_lit ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=ret, cc=C, varargs=false)
  | "procedure" name:ident ps:param_list? ";" "external" string_lit "name" sym:string_lit ";" "varargs" ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=Void, cc=C, varargs=true)
  | "procedure" name:ident ps:param_list? ";" "external" string_lit "name" sym:string_lit ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=Void, cc=C, varargs=false)
  | "function" name:ident ps:param_list? ":" ret:ty ";" "external" sym:string_lit ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=ret, cc=C, varargs=false)
  | "procedure" name:ident ps:param_list? ";" "external" sym:string_lit ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=Void, cc=C, varargs=false)

  -- Record methods: function TRec.Meth(...): Ret; ...
  | "function" owner:ident "." name:ident ps:param_list? ":" ret:ty ";" locals:local_vars? body:compound ";"
    -> @PascalFunc(Qual(owner, name), [Param("self", Ptr(Named(owner)), ByVal), ..ps], ret, [..locals], body)
  | "procedure" owner:ident "." name:ident ps:param_list? ";" locals:local_vars? body:compound ";"
    -> Func(name=Qual(owner, name), params=[Param("self", Ptr(Named(owner)), ByVal), ..ps], ret=Void,
            body=Block([..locals, body]), cc=Internal, linkage=Private)

  -- Regular functions and procedures
  | "function" name:ident ps:param_list? ":" ret:ty ";" locals:local_vars? body:compound ";"
    -> @PascalFunc(name, [..ps], ret, [..locals], body)
  | "procedure" name:ident ps:param_list? ";" locals:local_vars? body:compound ";"
    -> Func(name=name, params=[..ps], ret=Void,
            body=Block([..locals, body]), cc=Internal, linkage=Private)

compound =
  | "begin" stmts:(stmt sep ";" trailing) "end"      -> Block(stmts)

stmt =
  | b:compound                                       -> b
  | "if" c:expr "then" t:stmt "else" e:stmt          -> If(c, t, e)
  | "if" c:expr "then" t:stmt                        -> If(c, t, Nop)
  | "while" c:expr "do" b:stmt                       -> While(c, b)
  | "repeat" bs:(stmt sep ";" trailing) "until" c:expr
                                                     -> @RepeatUntil(bs, c)
  | "for" v:ident ":=" lo:expr "to" hi:expr "do" b:stmt
                                                     -> @ForTo(v, lo, hi, b)
  | "for" v:ident ":=" lo:expr "downto" hi:expr "do" b:stmt
                                                     -> @ForDownto(v, lo, hi, b)
  | "case" e:expr "of" arms:case_arm+ "else" def:(stmt sep ";" trailing) "end"
                                                     -> Switch(e, arms, Block(def))
  | "case" e:expr "of" arms:case_arm+ "end"          -> Switch(e, arms, Nop)
  | "exit" "(" e:expr ")"                            -> Return(e)
  | "exit"                                           -> Return(None)
  | "break"                                          -> Break(None)
  | "continue"                                       -> Continue(None)
  | "defer" s:stmt                                   -> Defer(s)
  | lhs:expr ":=" rhs:expr                           -> Assign(lhs, rhs)
  | e:expr                                           -> ExprStmt(e)

case_arm =
  | pats:(case_pat sep+ ",") ":" body:stmt ";"       -> CaseArm(pats, body)

case_pat =
  | lo:expr ".." hi:expr                             -> CaseRange(lo, hi)
  | v:expr                                           -> CaseVal(v)

expr_atom =
  | t:type_keyword "(" e:expr ")"                    -> Cast(t, e)
  | t:type_keyword                                   -> t
  | "(" e:expr ")"                                   -> e
  | "true"                                           -> LitBool(true)
  | "false"                                          -> LitBool(false)
  | "nil"                                            -> LitNull
  | n:float_lit                                      -> LitFloat(n)
  | n:int_lit                                        -> LitInt(n)
  | s:string_lit                                     -> LitStr(s)
  | id:ident                                         -> Ident(id)

rewrite
  -- Unpack multi-name declarations recursively using pure pattern matching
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

  -- Pascal implicit `result` return variable
  | @PascalFunc(name, params, ret, locals, body) ->
      Func(name=name, params=params, ret=ret, cc=Internal, linkage=Private,
           body=Block([
             Let("result", ret, None),
             ..locals,
             body,
             Return(Ident("result"))
           ]))

  -- repeat .. until cond
  | @RepeatUntil(stmts, cond) ->
      While(LitBool(true),
            Block([ ..stmts, If(cond, Break(None), Nop) ]))

  -- for v := lo to hi do body (hygienic $cur/$hi/$go; safe on Continue and at INT_MAX)
  | @ForTo(v, lo, hi, body) ->
      Block([
        Let($cur, Infer, lo),
        Let($hi, Infer, hi),
        Let($go, Bool, BinOp(Le, Ident($cur), Ident($hi))),
        While(Ident($go),
              Block([
                Assign(Ident(v), Ident($cur)),
                If(BinOp(Eq, Ident($cur), Ident($hi)),
                   Assign(Ident($go), LitBool(false)),
                   Assign(Ident($cur), BinOp(Add, Ident($cur), LitInt(1)))),
                body
              ]))
      ])

  -- for v := hi downto lo do body (safe on Continue and at INT_MIN / 0)
  | @ForDownto(v, hi, lo, body) ->
      Block([
        Let($cur, Infer, hi),
        Let($lo, Infer, lo),
        Let($go, Bool, BinOp(Ge, Ident($cur), Ident($lo))),
        While(Ident($go),
              Block([
                Assign(Ident(v), Ident($cur)),
                If(BinOp(Eq, Ident($cur), Ident($lo)),
                   Assign(Ident($go), LitBool(false)),
                   Assign(Ident($cur), BinOp(Sub, Ident($cur), LitInt(1)))),
                body
              ]))
      ])

  -- Type-shape guarded desugaring for slices & record method calls
  | Index(base, idx) when base : Slice(_) ->
      Index(Field(base, "ptr"), idx)

  | @MethodCall(recv, meth, args) when recv : Struct(T) ->
      Call(Qual(T, meth), [ AddrOf(recv), ..args ])

  | @MethodCall(recv, meth, args) when recv : Ptr(Struct(T)) ->
      Call(Qual(T, meth), [ recv, ..args ])
