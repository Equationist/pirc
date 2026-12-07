-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Kite: Example simplified language specified declaratively in PML -> PIR v1.0.0 HIR.
-- Built step-by-step in docs/PML_TUTORIAL.md.

language "kite"

policy
  case_sensitive   = true
  int_overflow     = Trap       -- Wrap | Trap | Unsafe
  int_div          = Trap       -- Trap | Wrap | Unsafe
  shift_oob        = Mask       -- Mask | Trap | Unsafe
  default_cc       = Internal   -- Internal | C
  aggregate_pass   = ByValue    -- ByValue | ByRef
  string_repr      = CStr       -- CStr | Slice
  array_base       = Zero       -- Zero | Explicit
  implicit_widen   = true
  auto_deref_field = true

lexer
  layout         = Free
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

types
  | "void" -> Void
  | "bool" -> Bool
  | "u8"   -> Int(8, Unsigned)
  | "i32"  -> Int(32, Signed)
  | "i64"  -> Int(64, Signed)
  | "f64"  -> Float(64)
  | "str"  -> String
  | "ptr"  -> Ptr(Void)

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
  -- Method definition: fn Type.method(params) -> Ret { body }
  | "fn" owner:ident "." name:word "(" ps:(param sep "," trailing) ")" ret:("->" ty)? body:block
    -> Func(name=Qual(owner, name),
            params=[Param("self", Ptr(Named(owner)), ByVal), ..ps],
            ret=ret ?? Void, body=body, cc=Internal, linkage=Private)
  -- Entry point: fn main() -> i32 { ... }
  | "fn" "main" "(" ")" ret:("->" ty)? body:block
    -> Func(name="main", params=[], ret=ret ?? Int(32, Signed),
            body=body, cc=C, linkage=Export)
  -- Regular function
  | "fn" name:ident "(" ps:(param sep "," trailing) ")" ret:("->" ty)? body:block
    -> Func(name=name, params=ps, ret=ret ?? Void, body=body, cc=Internal, linkage=Private)

param =
  | "ref" name:ident ":" t:ty -> Param(name, t, ByRef)
  | name:ident ":" t:ty       -> Param(name, t, ByVal)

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

rewrite
  -- Structural desugaring: half-open range loop `for i in lo..hi { body }`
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

  -- Hygienic compound assignment (evaluates lhs address exactly once!)
  | @CompoundAssign(op, lhs, rhs) ->
      Block([
        Let($p, Infer, AddrOf(lhs)),
        Assign(Deref(Ident($p)), BinOp(op, Deref(Ident($p)), rhs))
      ])

  -- Type-shape guarded method dispatch on struct values and struct pointers
  | @MethodCall(recv, meth, args) when recv : Struct(T) ->
      Call(Qual(T, meth), [AddrOf(recv), ..args])

  | @MethodCall(recv, meth, args) when recv : Ptr(Struct(T)) ->
      Call(Qual(T, meth), [recv, ..args])
