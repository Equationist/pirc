-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- D (bootstrap subset) declarative PML specification -> PIR v1.0.0 HIR.
-- Compiles boot/stage0/d_s0*.d directly into verified PIR v1.0.0 HIR via pirboot.

language "d-bootstrap"

policy
  case_sensitive   = true
  int_overflow     = Wrap       -- Wrap | Trap | Unsafe
  int_div          = Trap       -- Trap | Wrap | Unsafe
  shift_oob        = Mask       -- Mask | Trap | Unsafe
  default_cc       = Internal   -- Internal | C
  aggregate_pass   = ByValue    -- ByValue | ByRef
  string_repr      = CStr       -- CStr | Slice | Pascal | Blaise
  array_base       = Zero       -- Zero | Explicit
  implicit_widen   = true
  auto_deref_field = true

lexer
  layout         = Free
  line_comment   = "//"
  block_comment  = "/*" .. "*/"
  block_comment  = "/+" .. "+/" nested
  ident          = /[A-Za-z_][A-Za-z0-9_]*/
  int_lit        = /0[xX][0-9A-Fa-f_]+[uUlL]*|0[bB][01_]+[uUlL]*|[0-9][0-9_]*[uUlL]*/
  string_lit     = '"' escape_c '"'
  raw_string_lit = '`' .. '`'
  char_lit       = '\'' escape_c '\''
  keywords       = "module" "import" "extern" "pragma" "struct" "union" "enum"
                   "alias" "const" "immutable" "auto" "static" "private" "public"
                   "ref" "out" "return" "if" "else" "while" "do" "for" "switch"
                   "final" "case" "default" "break" "continue" "scope" "cast"
                   "true" "false" "null" "is" "assert" "__gshared" "nothrow"
                   "pure" "nogc"

types
  | "void"      -> Void
  | "bool"      -> Bool
  | "byte"      -> Int(8, Signed)
  | "ubyte"     -> Int(8, Unsigned)
  | "char"      -> Int(8, Unsigned)
  | "short"     -> Int(16, Signed)
  | "ushort"    -> Int(16, Unsigned)
  | "wchar"     -> Int(16, Unsigned)
  | "int"       -> Int(32, Signed)
  | "uint"      -> Int(32, Unsigned)
  | "dchar"     -> Int(32, Unsigned)
  | "long"      -> Int(64, Signed)
  | "ulong"     -> Int(64, Unsigned)
  | "size_t"    -> IPtr(Unsigned)
  | "ptrdiff_t" -> IPtr(Signed)
  | "float"     -> Float(32)
  | "double"    -> Float(64)
  | "real"      -> Float(64)

operators ty atom = ty_atom
  | 10 postfix : "*"            -> Ptr(lhs)
               | "[" "]"        -> Slice(lhs)
               | "[" n:expr "]" -> Array(lhs, n)

operators expr atom = expr_atom
  | 14 postfix : "." "sizeof"                               -> SizeOf(lhs)
               | "." "alignof"                              -> AlignOf(lhs)
               | "." "length"                               -> Intrinsic(Len, [lhs])
               | "." meth:ident "(" args:(expr sep ",") ")" -> @MethodCall(lhs, meth, args)
               | "(" args:(expr sep ",") ")"                -> Call(lhs, args)
               | "." field:ident                            -> Field(lhs, field)
               | "[" lo:expr ".." hi:expr "]"               -> SliceExpr(lhs, lo, hi)
               | "[" idx:expr "]"                           -> Index(lhs, idx)
  | 13 prefix  : "cast" "(" t:ty ")" -> Cast(t, rhs)
               | "-"                 -> UnOp(Neg, rhs)
               | "+"                 -> UnOp(Pos, rhs)
               | "!"                 -> UnOp(LogNot, rhs)
               | "~"                 -> UnOp(BitNot, rhs)
               | "*"                 -> Deref(rhs)
               | "&"                 -> AddrOf(rhs)
  | 12 left    : "*"   -> BinOp(Mul, lhs, rhs)
               | "/"   -> BinOp(Div, lhs, rhs)
               | "%"   -> BinOp(Rem, lhs, rhs)
  | 11 left    : "+"   -> BinOp(Add, lhs, rhs)
               | "-"   -> BinOp(Sub, lhs, rhs)
  | 10 left    : "<<"  -> BinOp(Shl, lhs, rhs)
               | ">>"  -> BinOp(Shr, lhs, rhs)
               | ">>>" -> BinOp(ShrU, lhs, rhs)
  |  9 left    : "<="  -> BinOp(Le, lhs, rhs)
               | ">="  -> BinOp(Ge, lhs, rhs)
               | "<"   -> BinOp(Lt, lhs, rhs)
               | ">"   -> BinOp(Gt, lhs, rhs)
  |  8 left    : "=="  -> BinOp(Eq, lhs, rhs)
               | "!="  -> BinOp(Ne, lhs, rhs)
               | "!" "is" -> BinOp(Ne, lhs, rhs)
               | "is"  -> BinOp(Eq, lhs, rhs)
  |  7 left    : "&"   -> BinOp(BitAnd, lhs, rhs)
  |  6 left    : "^"   -> BinOp(BitXor, lhs, rhs)
  |  5 left    : "|"   -> BinOp(BitOr, lhs, rhs)
  |  4 left    : "&&"  -> BinOp(LogAnd, lhs, rhs)
  |  3 left    : "||"  -> BinOp(LogOr, lhs, rhs)
  |  2 right   : "?" t:expr ":" -> Ternary(lhs, t, rhs)

grammar start = program

program =
  | decls:top_decl* EOF -> Module([..decls])

ty_atom =
  | "const" "(" t:ty ")"     -> t
  | "immutable" "(" t:ty ")" -> t
  | t:type_keyword           -> t
  | id:ident                 -> Named(id)

qual_ident =
  | (ident sep+ ".") -> None

top_decl =
  | "module" qual_ident ";"                                           -> None
  | "import" qual_ident ";"                                           -> None
  | "extern" "(" "C" ")" "{" ds:extern_c_decl* "}"                    -> ds
  | d:extern_c_decl_prefixed                                          -> d
  | "struct" name:ident "{" ms:struct_member* "}"                     -> @StructDef(name, ms)
  | "union" name:ident "{" fs:field_decl* "}"                         -> TypeUnion(name, [..fs])
  | "enum" name:ident (":" ty)? "{" items:(enum_item sep "," trailing) "}" -> TypeEnum(name, items)
  | "enum" t:ty name:ident "=" v:expr ";"                             -> ConstDecl(name, t, v)
  | "enum" name:ident "=" v:expr ";"                                  -> ConstDecl(name, Infer, v)
  | "alias" name:ident "=" t:ty ";"                                   -> TypeAlias(name, t)
  | storage_qual* ret:ty name:ident "(" ps:param_list ")" func_attr* body:block
    -> @FuncDef(name, ps, ret, body)
  | storage_qual* ret:ty name:ident "(" ps:param_list ")" func_attr* ";"
    -> None
  | storage_qual* t:ty name:ident "=" v:expr ";"                      -> Global(name, t, v, false, Private)
  | storage_qual* t:ty name:ident ";"                                 -> Global(name, t, None, false, Private)

storage_qual =
  | "static"           -> None
  | "private"          -> None
  | "public"           -> None
  | "__gshared"        -> None
  | "const" !("(")     -> None
  | "immutable" !("(") -> None

func_attr =
  | "nothrow"    -> None
  | "pure"       -> None
  | "@" ident    -> None

extern_c_decl_prefixed =
  | "pragma" "(" "mangle" "," sym:string_lit ")" "extern" "(" "C" ")" ret:ty name:ident "(" ps:c_param_list "," "..." ")" func_attr* ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=ret, cc=C, varargs=true)
  | "pragma" "(" "mangle" "," sym:string_lit ")" "extern" "(" "C" ")" ret:ty name:ident "(" ps:c_param_list ")" func_attr* ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=ret, cc=C, varargs=false)
  | "extern" "(" "C" ")" ret:ty name:ident "(" ps:param_list ")" func_attr* body:block
    -> Func(name=name, params=[..ps], ret=ret, body=body, cc=C, linkage=Export)
  | "extern" "(" "C" ")" ret:ty name:ident "(" ps:c_param_list "," "..." ")" func_attr* ";"
    -> Extern(name=name, link=name, params=[..ps], ret=ret, cc=C, varargs=true)
  | "extern" "(" "C" ")" ret:ty name:ident "(" ps:c_param_list ")" func_attr* ";"
    -> Extern(name=name, link=name, params=[..ps], ret=ret, cc=C, varargs=false)

extern_c_decl =
  | "pragma" "(" "mangle" "," sym:string_lit ")" ret:ty name:ident "(" ps:c_param_list "," "..." ")" func_attr* ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=ret, cc=C, varargs=true)
  | "pragma" "(" "mangle" "," sym:string_lit ")" ret:ty name:ident "(" ps:c_param_list ")" func_attr* ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=ret, cc=C, varargs=false)
  | ret:ty name:ident "(" ps:param_list ")" func_attr* body:block
    -> Func(name=name, params=[..ps], ret=ret, body=body, cc=C, linkage=Export)
  | ret:ty name:ident "(" ps:c_param_list "," "..." ")" func_attr* ";"
    -> Extern(name=name, link=name, params=[..ps], ret=ret, cc=C, varargs=true)
  | ret:ty name:ident "(" ps:c_param_list ")" func_attr* ";"
    -> Extern(name=name, link=name, params=[..ps], ret=ret, cc=C, varargs=false)

struct_member =
  | ret:ty name:ident "(" ps:param_list ")" func_attr* body:block -> @StructMethod(name, ps, ret, body)
  | f:field_decl                                                  -> f

field_decl =
  | t:ty names:(ident sep+ ",") ";" -> @FieldGroup(names, t)

enum_item =
  | name:ident "=" v:expr -> EnumItem(name, v)
  | name:ident            -> EnumItem(name, None)

param_list =
  | ps:(param sep ",") -> ps

c_param_list =
  | ps:(c_param sep ",") -> ps

param =
  | "ref" t:ty name:ident -> Param(name, t, ByRef)
  | "out" t:ty name:ident -> Param(name, t, ByRef)
  | t:ty name:ident       -> Param(name, t, ByVal)

c_param =
  | "ref" t:ty name:ident -> Param(name, t, ByRef)
  | t:ty name:ident       -> Param(name, t, ByVal)
  | t:ty                  -> Param($p, t, ByVal)

block =
  | "{" stmts:stmt* "}" -> Block([..stmts])

stmt =
  | b:block                                                                     -> b
  | ";"                                                                         -> Nop
  | "if" "(" c:expr ")" t:stmt "else" e:stmt                                    -> If(c, t, e)
  | "if" "(" c:expr ")" t:stmt                                                  -> If(c, t, Nop)
  | "while" "(" c:expr ")" b:stmt                                               -> While(c, b)
  | "do" b:stmt "while" "(" c:expr ")" ";"                                      -> @DoWhile(b, c)
  | "for" "(" init:for_init ";" cond:expr? ";" step:for_step? ")" b:stmt        -> @ForLoop(init, cond, step, b)
  | "final"? "switch" "(" e:expr ")" "{" arms:case_arm* def:default_arm? "}"    -> @Switch(e, arms, def ?? Nop)
  | "scope" "(" "exit" ")" s:stmt                                               -> Defer(s)
  | "return" e:expr ";"                                                         -> Return(e)
  | "return" ";"                                                                -> Return(None)
  | "break" ";"                                                                 -> Break(None)
  | "continue" ";"                                                              -> Continue(None)
  | "assert" "(" c:expr ")" ";"                                                 -> Assert(c)
  | "auto" name:ident "=" v:expr ";"                                            -> Let(name, Infer, v)
  | "const" !("(") name:ident "=" v:expr ";"                                    -> Let(name, Infer, v)
  | "const" !("(") t:ty name:ident "=" v:expr ";"                               -> Let(name, t, v)
  | t:ty name:ident "=" v:expr ";"                                              -> Let(name, t, v)
  | t:ty name:ident ";"                                                         -> Let(name, t, None)
  | s:assign_stmt ";"                                                           -> s
  | e:expr ";"                                                                  -> ExprStmt(e)

for_init =
  | "auto" name:ident "=" v:expr -> Let(name, Infer, v)
  | t:ty name:ident "=" v:expr   -> Let(name, t, v)
  | s:assign_stmt                -> s
  | e:expr                       -> ExprStmt(e)
  |                              -> Nop

for_step =
  | s:assign_stmt -> s
  | e:expr        -> ExprStmt(e)

assign_stmt =
  | lhs:expr "="    rhs:expr -> Assign(lhs, rhs)
  | lhs:expr "+="   rhs:expr -> Assign(lhs, BinOp(Add, lhs, rhs))
  | lhs:expr "-="   rhs:expr -> Assign(lhs, BinOp(Sub, lhs, rhs))
  | lhs:expr "*="   rhs:expr -> Assign(lhs, BinOp(Mul, lhs, rhs))
  | lhs:expr "/="   rhs:expr -> Assign(lhs, BinOp(Div, lhs, rhs))
  | lhs:expr "%="   rhs:expr -> Assign(lhs, BinOp(Rem, lhs, rhs))
  | lhs:expr "&="   rhs:expr -> Assign(lhs, BinOp(BitAnd, lhs, rhs))
  | lhs:expr "|="   rhs:expr -> Assign(lhs, BinOp(BitOr, lhs, rhs))
  | lhs:expr "^="   rhs:expr -> Assign(lhs, BinOp(BitXor, lhs, rhs))
  | lhs:expr "<<="  rhs:expr -> Assign(lhs, BinOp(Shl, lhs, rhs))
  | lhs:expr ">>="  rhs:expr -> Assign(lhs, BinOp(Shr, lhs, rhs))
  | lhs:expr ">>>=" rhs:expr -> Assign(lhs, BinOp(ShrU, lhs, rhs))
  | "++" lhs:expr            -> Assign(lhs, BinOp(Add, lhs, LitInt(1)))
  | "--" lhs:expr            -> Assign(lhs, BinOp(Sub, lhs, LitInt(1)))
  | lhs:expr "++"            -> Assign(lhs, BinOp(Add, lhs, LitInt(1)))
  | lhs:expr "--"            -> Assign(lhs, BinOp(Sub, lhs, LitInt(1)))

case_arm =
  | pats:case_label+ stmts:case_stmt* -> CaseArm([..pats], Block(stmts))

case_label =
  | "case" vs:(case_pat sep+ ",") ":" -> vs

case_pat =
  | lo:expr ":" ".." "case" hi:expr -> CaseRange(lo, hi)
  | v:expr                          -> CaseVal(v)

default_arm =
  | "default" ":" stmts:case_stmt* -> Block(stmts)

case_stmt =
  | !"case" !"default" !"}" s:stmt -> s

expr_atom =
  | "(" e:expr ")"            -> e
  | "true"                    -> LitBool(true)
  | "false"                   -> LitBool(false)
  | "null"                    -> LitNull
  | n:float_lit               -> LitFloat(n)
  | n:int_lit                 -> LitInt(n)
  | c:char_lit                -> LitChar(c)
  | s:string_lit              -> LitStr(s)
  | t:type_keyword            -> t
  | id:ident                  -> Ident(id)

rewrite
  | @FieldGroup([], _) -> []
  | @FieldGroup([name, ..rest], t) ->
      [ FieldDecl(name, t), ..@FieldGroup(rest, t) ]

  | @StructDef(name, ms) ->
      [ TypeStruct(name=name, fields=@KeepFields(ms), packed=false),
        ..@KeepMethods(name, ms) ]

  | @KeepFields([]) -> []
  | @KeepFields([@StructMethod(_, _, _, _), ..rest]) -> @KeepFields(rest)
  | @KeepFields([@FieldGroup(names, t), ..rest]) ->
      [ ..@FieldGroup(names, t), ..@KeepFields(rest) ]
  | @KeepFields([f, ..rest]) -> [ f, ..@KeepFields(rest) ]

  | @KeepMethods(_, []) -> []
  | @KeepMethods(owner, [@StructMethod(mname, ps, ret, body), ..rest]) ->
      [ Func(name=Qual(owner, mname),
             params=[Param("self", Ptr(Named(owner)), ByVal), ..ps],
             ret=ret, body=body, cc=Internal, linkage=Private),
        ..@KeepMethods(owner, rest) ]
  | @KeepMethods(owner, [_, ..rest]) -> @KeepMethods(owner, rest)

  | @FuncDef("main", ps, ret, body) ->
      Func(name="main", params=[..ps], ret=ret, body=body, cc=C, linkage=Export)
  | @FuncDef(name, ps, ret, body) ->
      Func(name=name, params=[..ps], ret=ret, body=body, cc=Internal, linkage=Private)

  | @DoWhile(body, cond) ->
      While(LitBool(true), Block([body, If(UnOp(LogNot, cond), Break(None), Nop)]))

  | @ForLoop(init, None, None, body) ->
      Block([init, While(LitBool(true), body)])
  | @ForLoop(init, cond, None, body) ->
      Block([init, While(cond, body)])
  | @ForLoop(init, None, step, body) ->
      Block([
        init,
        Let($first, Bool, LitBool(true)),
        While(BlockExpr([
                If(Ident($first),
                   Assign(Ident($first), LitBool(false)),
                   step)
              ], LitBool(true)),
              body)
      ])
  | @ForLoop(init, cond, step, body) ->
      Block([
        init,
        Let($first, Bool, LitBool(true)),
        While(BlockExpr([
                If(Ident($first),
                   Assign(Ident($first), LitBool(false)),
                   step)
              ], cond),
              body)
      ])

  | @Switch(e, arms, def) ->
      Labeled($sw, Switch(e, @SwArms($sw, arms), @SwStmt($sw, def)))

  | @SwArms(_, []) -> []
  | @SwArms(lbl, [CaseArm(pats, body), ..rest]) ->
      [ CaseArm(pats, @SwStmt(lbl, body)), ..@SwArms(lbl, rest) ]

  | @SwList(_, []) -> []
  | @SwList(lbl, [s, ..rest]) -> [ @SwStmt(lbl, s), ..@SwList(lbl, rest) ]

  | @SwStmt(lbl, Break(None)) -> Break(lbl)
  | @SwStmt(lbl, Block(stmts)) -> Block(@SwList(lbl, stmts))
  | @SwStmt(lbl, If(c, t, e)) -> If(c, @SwStmt(lbl, t), @SwStmt(lbl, e))
  | @SwStmt(_, other) -> other

  | Field(e, item) when e : Enum(_) -> Ident(item)

  | Index(base, idx) when base : Slice(_) ->
      Index(Field(base, "ptr"), idx)

  | @MethodCall(recv, meth, args) when recv : Struct(T) ->
      Call(Qual(T, meth), [ AddrOf(recv), ..args ])

  | @MethodCall(recv, meth, args) when recv : Ptr(Struct(T)) ->
      Call(Qual(T, meth), [ recv, ..args ])
