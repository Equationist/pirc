-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Ada declarative PML bootstrap specification -> PIR v1.0.0 HIR.

language "ada-bootstrap"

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
  line_comment   = "--"
  ident          = /[A-Za-z][A-Za-z0-9_]*/
  int_lit        = /0[xX][0-9A-Fa-f_]+|0[bB][01_]+|[0-9][0-9_]*/
  string_lit     = '"' escape_c '"'
  char_lit       = '\'' escape_c '\''
  keywords       = "with" "use" "pragma" "procedure" "function" "is" "begin"
                   "end" "return" "type" "subtype" "record" "array" "of"
                   "access" "constant" "in" "out" "range" "new" "if" "then"
                   "elsif" "else" "while" "for" "reverse" "loop" "case" "when"
                   "others" "exit" "null" "declare" "and" "or" "xor" "not"
                   "mod" "rem" "true" "false"

types
  | "boolean"             -> Bool
  | "character"           -> Int(8, Unsigned)
  | "short_short_integer" -> Int(8, Signed)
  | "short_integer"       -> Int(16, Signed)
  | "integer"             -> Int(32, Signed)
  | "natural"             -> Int(32, Signed)
  | "positive"            -> Int(32, Signed)
  | "long_integer"        -> Int(64, Signed)
  | "byte"                -> Int(8, Unsigned)
  | "unsigned_8"          -> Int(8, Unsigned)
  | "unsigned_16"         -> Int(16, Unsigned)
  | "unsigned_32"         -> Int(32, Unsigned)
  | "unsigned_64"         -> Int(64, Unsigned)
  | "float"               -> Float(32)
  | "long_float"          -> Float(64)
  | "address"             -> Ptr(Void)
  | "string"              -> String

operators expr
  | 11 postfix : "(" args:(expr sep ",") ")" -> Call(lhs, args)
               | "[" idx:expr "]"            -> Index(lhs, idx)
               | "." "all"                   -> Deref(lhs)
               | "." field:ident             -> Field(lhs, field)
  | 10 prefix  : "-"   -> UnOp(Neg, rhs)
               | "+"   -> UnOp(Pos, rhs)
               | "not" -> UnOp(LogNot, rhs)
               | "@"   -> AddrOf(rhs)
  |  9 left    : "*"   -> BinOp(Mul, lhs, rhs)
               | "/"   -> BinOp(Div, lhs, rhs)
               | "mod" -> BinOp(Rem, lhs, rhs)
               | "rem" -> BinOp(Rem, lhs, rhs)
  |  8 left    : "+"   -> BinOp(Add, lhs, rhs)
               | "-"   -> BinOp(Sub, lhs, rhs)
               | "&"   -> BinOp(Add, lhs, rhs)
  |  7 left    : "="   -> BinOp(Eq, lhs, rhs)
               | "/="  -> BinOp(Ne, lhs, rhs)
               | "<"   -> BinOp(Lt, lhs, rhs)
               | "<="  -> BinOp(Le, lhs, rhs)
               | ">"   -> BinOp(Gt, lhs, rhs)
               | ">="  -> BinOp(Ge, lhs, rhs)
  |  6 left    : "and" "then" -> BinOp(LogAnd, lhs, rhs)
               | "or" "else"  -> BinOp(LogOr, lhs, rhs)
               | "and"        -> BinOp(LogAnd, lhs, rhs)
               | "or"         -> BinOp(LogOr, lhs, rhs)
               | "xor"        -> BinOp(BitXor, lhs, rhs)

grammar start = program

program =
  | context_clause* "procedure" ident "is" decls:main_decl* "begin" stmts:stmt+ "end" ident? ";"
    -> @MainUnit(decls, stmts)

context_clause =
  | "with" (dotted_name sep+ ",") ";"                 -> None
  | "use" "type"? (dotted_name sep+ ",") ";"          -> None
  | "pragma" ident pragma_args? ";"                   -> None

dotted_name =
  | (ident sep+ ".")                                  -> None

pragma_args =
  | "(" (pragma_arg sep ",") ")"                      -> None

pragma_arg =
  | ident "=>" expr                                   -> None
  | expr                                              -> None

ty =
  | "array" "(" lo:expr ".." hi:expr ")" "of" t:ty    -> ArrayRange(t, lo, hi)
  | "access" "all"? t:ty                              -> Ptr(t)
  | t:type_keyword                                    -> t
  | id:ident                                          -> Named(id)

main_decl =
  | d:type_decl                                       -> d
  | d:extern_decl                                     -> d
  | d:subprog_def                                     -> d
  | d:forward_decl                                    -> d
  | "pragma" ident pragma_args? ";"                   -> None
  | name:ident ":" "constant" t:ty ":=" v:expr ";"    -> ConstDecl(name, t, v)
  | name:ident ":" "constant" ":=" v:expr ";"         -> ConstDecl(name, Infer, v)
  | names:(ident sep+ ",") ":" t:ty ":=" v:expr ";"   -> @MainVar(names, t, v)
  | names:(ident sep+ ",") ":" t:ty ";"               -> @MainVar(names, t, None)

type_decl =
  | "type" name:ident "is" "record" fs:record_field+ "end" "record" ";"
    -> TypeStruct(name=name, fields=[..fs], packed=false)
  | "type" name:ident "is" "(" items:(enum_item sep+ ",") ")" ";"
    -> TypeEnum(name, items)
  | "type" name:ident "is" "array" "(" lo:expr ".." hi:expr ")" "of" t:ty ";"
    -> TypeAlias(name, ArrayRange(t, lo, hi))
  | "type" name:ident "is" "access" "all"? t:ty ";"
    -> TypeAlias(name, Ptr(t))
  | "type" name:ident "is" "new" t:ty ";"
    -> TypeAlias(name, t)
  | "type" name:ident "is" "range" expr ".." expr ";"
    -> TypeAlias(name, Int(32, Signed))
  | "subtype" name:ident "is" t:ty ("range" expr ".." expr)? ";"
    -> TypeAlias(name, t)

enum_item =
  | name:ident                                        -> EnumItem(name, None)

record_field =
  | "null" ";"                                        -> None
  | names:(ident sep+ ",") ":" t:ty (":=" expr)? ";"  -> @FieldGroup(names, t)

param_list =
  | "(" ps:(param_group sep ";") ")"                  -> ps

param_group =
  | names:(ident sep+ ",") ":" "in" "out" t:ty        -> @ParamGroup(names, t, ByRef)
  | names:(ident sep+ ",") ":" "out" t:ty             -> @ParamGroup(names, t, ByRef)
  | names:(ident sep+ ",") ":" "in" t:ty              -> @ParamGroup(names, t, ByVal)
  | names:(ident sep+ ",") ":" "access" t:ty          -> @ParamGroup(names, Ptr(t), ByVal)
  | names:(ident sep+ ",") ":" t:ty                   -> @ParamGroup(names, t, ByVal)

extern_decl =
  -- Ada 83/95 pragma Import(C, Name, "sym")
  | "function" name:ident ps:param_list? "return" ret:ty ";"
    "pragma" "import" "(" "c" "," ident "," ("external_name" "=>")? sym:string_lit "," "varargs" ")" ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=ret, cc=C, varargs=true)
  | "function" name:ident ps:param_list? "return" ret:ty ";"
    "pragma" "import" "(" "c" "," ident "," ("external_name" "=>")? sym:string_lit ")" ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=ret, cc=C, varargs=false)
  | "function" name:ident ps:param_list? "return" ret:ty ";"
    "pragma" "import" "(" "c" "," ident ")" ";"
    -> Extern(name=name, link=name, params=[..ps], ret=ret, cc=C, varargs=false)
  | "procedure" name:ident ps:param_list? ";"
    "pragma" "import" "(" "c" "," ident "," ("external_name" "=>")? sym:string_lit "," "varargs" ")" ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=Void, cc=C, varargs=true)
  | "procedure" name:ident ps:param_list? ";"
    "pragma" "import" "(" "c" "," ident "," ("external_name" "=>")? sym:string_lit ")" ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=Void, cc=C, varargs=false)
  | "procedure" name:ident ps:param_list? ";"
    "pragma" "import" "(" "c" "," ident ")" ";"
    -> Extern(name=name, link=name, params=[..ps], ret=Void, cc=C, varargs=false)

  -- Ada 2012 aspect syntax: with Import, Convention => C, External_Name => "sym";
  | "function" name:ident ps:param_list? "return" ret:ty
    "with" "import" "," "convention" "=>" "c" "," "external_name" "=>" sym:string_lit ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=ret, cc=C, varargs=false)
  | "procedure" name:ident ps:param_list?
    "with" "import" "," "convention" "=>" "c" "," "external_name" "=>" sym:string_lit ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=Void, cc=C, varargs=false)

forward_decl =
  | "function" ident param_list? "return" ty ";"      -> None
  | "procedure" ident param_list? ";"                 -> None

subprog_def =
  | "function" name:ident ps:param_list? "return" ret:ty "is"
    locals:local_decl* "begin" body:stmt+ "end" ident? ";"
    -> Func(name=name, params=[..ps], ret=ret,
            body=Block([..locals, ..body]), cc=Internal, linkage=Private)
  | "procedure" name:ident ps:param_list? "is"
    locals:local_decl* "begin" body:stmt+ "end" ident? ";"
    -> Func(name=name, params=[..ps], ret=Void,
            body=Block([..locals, ..body]), cc=Internal, linkage=Private)

local_decl =
  | "pragma" ident pragma_args? ";"                   -> None
  | name:ident ":" "constant" t:ty ":=" v:expr ";"    -> Let(name, t, v)
  | name:ident ":" "constant" ":=" v:expr ";"         -> Let(name, Infer, v)
  | names:(ident sep+ ",") ":" t:ty ":=" v:expr ";"   -> @LocalGroup(names, t, v)
  | names:(ident sep+ ",") ":" t:ty ";"               -> @LocalGroup(names, t, None)

stmt =
  | "if" c:expr "then" t:stmt+ rest:if_tail           -> If(c, Block(t), rest)
  | "while" c:expr "loop" b:stmt+ "end" "loop" ";"    -> While(c, Block(b))
  | "for" v:ident "in" "reverse" lo:expr ".." hi:expr "loop" b:stmt+ "end" "loop" ";"
    -> @ForRev(v, lo, hi, Block(b))
  | "for" v:ident "in" lo:expr ".." hi:expr "loop" b:stmt+ "end" "loop" ";"
    -> @ForLoop(v, lo, hi, Block(b))
  | "loop" b:stmt+ "end" "loop" ";"                   -> While(LitBool(true), Block(b))
  | "case" e:expr "is" arms:case_arm* def:case_others? "end" "case" ";"
    -> Switch(e, arms, def)
  | "return" e:expr ";"                               -> Return(e)
  | "return" ";"                                      -> Return(None)
  | "exit" "when" c:expr ";"                          -> If(c, Break(None), Nop)
  | "exit" ";"                                        -> Break(None)
  | "null" ";"                                        -> Nop
  | "declare" ls:local_decl* "begin" b:stmt+ "end" ";" -> Block([..ls, ..b])
  | "begin" b:stmt+ "end" ";"                         -> Block(b)
  | lhs:expr ":=" rhs:expr ";"                        -> Assign(lhs, rhs)
  | e:expr ";"                                        -> ExprStmt(e)

if_tail =
  | "elsif" c:expr "then" t:stmt+ rest:if_tail        -> If(c, Block(t), rest)
  | "else" e:stmt+ "end" "if" ";"                     -> Block(e)
  | "end" "if" ";"                                    -> Nop

case_arm =
  | "when" !"others" pats:(case_pat sep+ "|") "=>" b:stmt+
    -> CaseArm(pats, Block(b))

case_others =
  | "when" "others" "=>" b:stmt+                      -> Block(b)

case_pat =
  | lo:expr ".." hi:expr                              -> CaseRange(lo, hi)
  | v:expr                                            -> CaseVal(v)

expr_atom =
  | t:type_keyword "(" e:expr ")"                     -> Cast(t, e)
  | t:type_keyword                                    -> t
  | "(" e:expr ")"                                    -> e
  | "true"                                            -> LitBool(true)
  | "false"                                           -> LitBool(false)
  | "null"                                            -> LitNull
  | n:float_lit                                       -> LitFloat(n)
  | n:int_lit                                         -> LitInt(n)
  | c:char_lit                                        -> LitChar(c)
  | s:string_lit                                      -> LitStr(s)
  | id:ident                                          -> Ident(id)

rewrite
  -- Top-level main procedure: hoist decls to Module and run variable initializers in main
  | @MainUnit(decls, stmts) ->
      Module([
        ..@ExtractDecls(decls),
        Func(name="main", params=[], ret=Int(32, Signed),
             body=Block([..@ExtractInits(decls), ..stmts, Return(LitInt(0))]),
             cc=C, linkage=Export)
      ])

  | @ExtractDecls([]) -> []
  | @ExtractDecls([@MainVar(names, t, _), ..rest]) ->
      [ ..@GlobalGroup(names, t), ..@ExtractDecls(rest) ]
  | @ExtractDecls([d, ..rest]) ->
      [ d, ..@ExtractDecls(rest) ]

  | @ExtractInits([]) -> []
  | @ExtractInits([@MainVar(_, _, None), ..rest]) ->
      @ExtractInits(rest)
  | @ExtractInits([@MainVar(names, _, init), ..rest]) ->
      [ ..@InitGroup(names, init), ..@ExtractInits(rest) ]
  | @ExtractInits([_, ..rest]) ->
      @ExtractInits(rest)

  | @InitGroup([], _) -> []
  | @InitGroup([name, ..rest], init) ->
      [ Assign(Ident(name), init), ..@InitGroup(rest, init) ]

  -- Unpack multi-name declarations recursively
  | @FieldGroup([], _) -> []
  | @FieldGroup([name, ..rest], t) ->
      [ FieldDecl(name, t), ..@FieldGroup(rest, t) ]

  | @GlobalGroup([], _) -> []
  | @GlobalGroup([name, ..rest], t) ->
      [ Global(name, t, None, false), ..@GlobalGroup(rest, t) ]

  | @LocalGroup([], _, _) -> []
  | @LocalGroup([name, ..rest], t, init) ->
      [ Let(name, t, init), ..@LocalGroup(rest, t, init) ]

  | @ParamGroup([], _, _) -> []
  | @ParamGroup([name, ..rest], t, mode) ->
      [ Param(name, t, mode), ..@ParamGroup(rest, t, mode) ]

  -- Ada for I in lo .. hi loop (implicitly declares loop variable I; safe at INT_MAX)
  | @ForLoop(v, lo, hi, body) ->
      Block([
        Let($cur, Infer, lo),
        Let($hi, Infer, hi),
        Let($go, Bool, BinOp(Le, Ident($cur), Ident($hi))),
        While(Ident($go),
              Block([
                Let(v, Infer, Ident($cur)),
                If(BinOp(Eq, Ident($cur), Ident($hi)),
                   Assign(Ident($go), LitBool(false)),
                   Assign(Ident($cur), BinOp(Add, Ident($cur), LitInt(1)))),
                body
              ]))
      ])

  -- Ada for I in reverse lo .. hi loop (safe at INT_MIN)
  | @ForRev(v, lo, hi, body) ->
      Block([
        Let($cur, Infer, hi),
        Let($lo, Infer, lo),
        Let($go, Bool, BinOp(Ge, Ident($cur), Ident($lo))),
        While(Ident($go),
              Block([
                Let(v, Infer, Ident($cur)),
                If(BinOp(Eq, Ident($cur), Ident($lo)),
                   Assign(Ident($go), LitBool(false)),
                   Assign(Ident($cur), BinOp(Sub, Ident($cur), LitInt(1)))),
                body
              ]))
      ])

  -- Ada uses parentheses A(I) for both calls and array/string indexing
  | Call(base, [idx]) when base : Array(_) ->
      Index(base, idx)

  | Call(base, [idx]) when base : String ->
      Index(base, idx)
