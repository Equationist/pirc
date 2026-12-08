-- Comprehensive Wave-2 Declarative PML Generalization Test Spec
-- Exercises:
--   layout = Newlines + line_continue = "\"
--   token <name> = /regex/ (custom lexer tokens) + fallback-safe char_lit
--   Ada base#digits# and Intel/M2 trailing H hex literals
--   operators ty (suffix T*, T[], right-assoc T -> R)
--   [..init, last] & [first, ..mid, last] list patterns
--   when a == b / when a != b structural guards
--   when s : Slice(E) / Ptr(E) type-node binding (TPAT_VAR -> SizeOf(E))
--   TupleTy / TupleLit / TupleGet, anonymous StructTy / UnionTy
--   Lambda (0-arg and N-arg) + nested Func inside Block
--   Int(128, Signed), Float(16), VolatileLoad, VolatileStore, module-level Asm

language "pml-general"

policy
  case_sensitive   = true
  int_overflow     = Wrap
  int_div          = Trap
  shift_oob        = Mask
  default_cc       = Internal
  aggregate_pass   = ByValue
  string_repr      = CStr
  array_base       = Zero
  implicit_widen   = true
  auto_deref_field = true

lexer
  layout        = Newlines
  line_continue = "\\"
  line_comment  = "//"
  block_comment = "/*" .. "*/" nested
  token label_tok = /'[a-z][a-z0-9_]*/
  token ctor_tok  = /[A-Z][A-Za-z0-9_]*/
  ident         = /[a-z_][A-Za-z0-9_]*/
  int_lit       = /[0-9]+#[0-9A-Fa-f_]+#|0[xX][0-9A-Fa-f_]+|[0-9][0-9A-Fa-f_]*[Hh]|[0-9][0-9_]*/
  float_lit     = /[0-9]+\.[0-9]+/
  string_lit    = '"' escape_c '"'
  char_lit      = '\'' escape_c '\''
  keywords      = "fn" "let" "return" "if" "else" "while" "break" "continue"
                  "struct" "union" "asm" "print" "println" "elemsize" "ptrsize"
                  "vload" "vstore" "firstlast" "distinct" "true" "false"

types
  | "void" -> Void
  | "bool" -> Bool
  | "u8"   -> Int(8, Unsigned)
  | "i32"  -> Int(32, Signed)
  | "i64"  -> Int(64, Signed)
  | "i128" -> Int(128, Signed)
  | "f16"  -> Float(16)
  | "f32"  -> Float(32)
  | "f64"  -> Float(64)
  | "str"  -> String

operators ty atom = ty_atom
  | 20 postfix : "*"       -> Ptr(lhs)
  | 20 postfix : "[" "]"   -> Slice(lhs)
  | 10 right   : "->"      -> FuncTy([Param("_", lhs, ByVal)], rhs, Internal)

operators expr atom = atom
  | 90 postfix : "(" args:(expr sep ",") ")"          -> Call(lhs, args)
  | 90 postfix : "[" idx:expr "]"                     -> Index(lhs, idx)
  | 90 postfix : "[" lo:expr? ".." hi:expr? "]"       -> SliceExpr(lhs, lo ?? None, hi ?? None)
  | 90 postfix : "." idx:int_lit                      -> TupleGet(lhs, idx)
  | 90 postfix : "." f:ident                          -> Field(lhs, f)
  | 80 prefix  : "-"                                  -> UnOp(Neg, rhs)
  | 80 prefix  : "*"                                  -> Deref(rhs)
  | 80 prefix  : "&"                                  -> AddrOf(rhs)
  | 70 left    : "*"                                  -> BinOp(Mul, lhs, rhs)
  | 70 left    : "/"                                  -> BinOp(Div, lhs, rhs)
  | 60 left    : "+"                                  -> BinOp(Add, lhs, rhs)
  | 60 left    : "-"                                  -> BinOp(Sub, lhs, rhs)
  | 50 non     : "=="                                 -> BinOp(Eq, lhs, rhs)
  | 50 non     : "!="                                 -> BinOp(Ne, lhs, rhs)
  | 50 non     : "<"                                  -> BinOp(Lt, lhs, rhs)
  | 50 non     : "<="                                 -> BinOp(Le, lhs, rhs)
  | 50 non     : ">"                                  -> BinOp(Gt, lhs, rhs)
  | 50 non     : ">="                                 -> BinOp(Ge, lhs, rhs)

grammar start = program

program =
  | NEWLINE* ds:(top_decl sep NEWLINE*) NEWLINE* EOF -> Module([..ds])

top_decl =
  | "asm" s:string_lit -> Asm(s)
  | f:fn_decl          -> f

fn_decl =
  | "fn" n:ident "(" ps:(param sep ",") ")" ret:("->" ty)? b:fn_body
      -> Func(n, ps, ret ?? Void, b, Internal, Export)

param =
  | n:ident ":" t:ty -> Param(n, t, ByVal)

fn_body =
  | "{" NEWLINE* ss:(stmt sep NEWLINE+) NEWLINE* "}" -> @ImplicitBlock(ss)

block =
  | "{" NEWLINE* ss:(stmt sep NEWLINE+) NEWLINE* "}" -> Block(ss)

stmt =
  | f:fn_decl                                     -> f
  | "let" n:ident t:(":" ty)? "=" e:expr          -> Let(n, t ?? Infer, e)
  | "return" e:expr?                              -> Return(e ?? None)
  | lbl:label_tok ":" "while" c:expr b:block      -> Labeled(lbl, While(c, b))
  | "while" c:expr b:block                        -> While(c, b)
  | "break" lbl:label_tok?                        -> Break(lbl ?? None)
  | "continue" lbl:label_tok?                     -> Continue(lbl ?? None)
  | "if" c:expr t:block el:("else" block)?        -> If(c, t, el ?? Nop)
  | "vstore" "(" p:expr "," v:expr ")"            -> VolatileStore(p, v)
  | "println" "(" args:(expr sep ",") ")"         -> ExprStmt(Intrinsic(Println, args))
  | lhs:expr "=" rhs:expr                         -> Assign(lhs, rhs)
  | e:expr                                        -> ExprStmt(e)

ty_atom =
  | t:type_keyword                                    -> t
  | "[" t:ty ";" n:int_lit "]"                        -> Array(t, n)
  | "struct" "{" fs:(field_decl sep "," trailing) "}" -> StructTy(fs, false)
  | "union"  "{" fs:(field_decl sep "," trailing) "}" -> UnionTy(fs)
  | "fn" "(" ps:(ty sep ",") ")" "->" r:ty            -> FuncTy(ps, r, Internal)
  | "(" first:ty "," rest:(ty sep+ ",") ")"           -> TupleTy([first, ..rest])
  | "(" t:ty ")"                                      -> t
  | n:ctor_tok                                        -> Named(n)

field_decl =
  | n:ident ":" t:ty -> FieldDecl(n, t)

atom =
  | "fn" "(" ps:(param sep ",") ")" "->" r:ty "=>" e:expr
      -> Lambda(ps, r, e, Internal)
  | "fn" "(" ps:(param sep ",") ")" "->" r:ty b:fn_body
      -> Lambda(ps, r, b, Internal)
  | "elemsize" "(" e:expr ")"                         -> @ElemSize(e)
  | "ptrsize" "(" e:expr ")"                          -> @PtrSize(e)
  | "vload" "(" p:expr ")"                            -> VolatileLoad(p)
  | "firstlast" "(" es:(expr sep+ ",") ")"            -> @FirstLast(es)
  | "distinct" "(" a:expr "," b:expr ")"              -> @Distinct(a, b)
  | t:ty_struct_lit "{" NEWLINE* fs:(field_init sep ("," NEWLINE*) trailing) NEWLINE* "}" -> StructLit(t, fs)
  | "(" first:expr "," rest:(expr sep+ ",") ")"       -> TupleLit([first, ..rest])
  | "(" e:expr ")"                                    -> e
  | "[" es:(expr sep+ ",") "]"                        -> ArrayLit(es)
  | "true"                                            -> LitBool(true)
  | "false"                                           -> LitBool(false)
  | f:float_lit                                       -> LitFloat(f)
  | n:int_lit                                         -> LitInt(n)
  | c:char_lit                                        -> LitChar(c)
  | s:string_lit                                      -> LitStr(s)
  | k:ctor_tok                                        -> @CtorTag(k)
  | n:ident                                           -> Ident(n)

ty_struct_lit =
  | "struct" "{" fs:(field_decl sep "," trailing) "}" -> StructTy(fs, false)
  | "union"  "{" fs:(field_decl sep "," trailing) "}" -> UnionTy(fs)

field_init =
  | n:ident ":" v:expr -> FieldInit(n, v)

rewrite
  -- Export main with C calling convention
  | Func("main", ps, r, b, Internal, lk) -> Func("main", ps, r, b, C, lk)

  -- Implicit final expression return using suffix rest pattern [..init, last]
  | @ImplicitBlock([..init, ExprStmt(last)]) -> Block([..init, Return(last)])
  | @ImplicitBlock(ss)                       -> Block(ss)

  -- Prefix+suffix list pattern [first, ..mid, last]
  | @FirstLast([first, .._, last]) -> BinOp(Add, first, last)
  | @FirstLast([only])             -> only

  -- Structural == and != guards (Phase 1)
  | Assign(a, b) when a == b       -> Nop
  | @Distinct(a, b) when a != b    -> LitInt(1)
  | @Distinct(a, b)                -> LitInt(0)

  -- Uppercase constructor tag sugar (proves custom token `ctor_tok`)
  | @CtorTag("Some")               -> LitInt(1)
  | @CtorTag("None")               -> LitInt(0)

  -- Type-node binding via TPAT_VAR (Phase 2)
  | @ElemSize(s) when s : Slice(E) -> SizeOf(E)
  | @PtrSize(p)  when p : Ptr(E)   -> SizeOf(E)
