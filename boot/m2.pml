-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Modula-2 (PIM4) declarative PML bootstrap specification -> PIR v1.0.0 HIR.

language "m2-bootstrap"

policy
  case_sensitive   = true
  int_overflow     = Wrap       -- Wrap | Trap | Unsafe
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
  block_comment  = "(*" .. "*)" nested
  ident          = /[A-Za-z_][A-Za-z0-9_]*/
  int_lit        = /0[xX][0-9A-Fa-f]+|[0-9]+/
  string_lit     = '"' escape_c '"'
  char_lit       = '\'' escape_c '\''
  keywords       = "MODULE" "IMPORT" "FROM" "CONST" "TYPE" "VAR" "RECORD"
                   "ARRAY" "OF" "POINTER" "TO" "PROCEDURE" "FORWARD"
                   "EXTERNAL" "VARARGS" "BEGIN" "END" "IF" "THEN" "ELSIF"
                   "ELSE" "WHILE" "DO" "REPEAT" "UNTIL" "LOOP" "EXIT"
                   "FOR" "BY" "CASE" "RETURN" "AND" "OR" "NOT" "DIV" "MOD"
                   "TRUE" "FALSE" "NIL" "SHL" "SHR" "BAND" "BOR" "BXOR"

types
  | "BOOLEAN"   -> Bool
  | "CHAR"      -> Int(8, Unsigned)
  | "BYTE"      -> Int(8, Unsigned)
  | "INT8"      -> Int(8, Signed)
  | "INTEGER"   -> Int(32, Signed)
  | "INT16"     -> Int(16, Signed)
  | "CARDINAL"  -> Int(32, Unsigned)
  | "INT32"     -> Int(32, Signed)
  | "LONGINT"   -> Int(64, Signed)
  | "INT64"     -> Int(64, Signed)
  | "UINT64"    -> Int(64, Unsigned)
  | "REAL"      -> Float(32)
  | "LONGREAL"  -> Float(64)
  | "ADDRESS"   -> Ptr(Void)
  | "PCHAR"     -> Ptr(Int(8, Unsigned))
  | "STRING"    -> String

operators expr
  | 11 postfix : "(" args:(expr sep ",") ")"                -> Call(lhs, args)
               | "." field:ident                            -> Field(lhs, field)
               | "[" idx:expr "]"                           -> Index(lhs, idx)
               | "^"                                        -> Deref(lhs)
  | 10 prefix  : "-"   -> UnOp(Neg, rhs)
               | "+"   -> UnOp(Pos, rhs)
               | "NOT" -> UnOp(LogNot, rhs)
               | "~"   -> UnOp(LogNot, rhs)
               | "@"   -> AddrOf(rhs)
  |  9 left    : "*"    -> BinOp(Mul, lhs, rhs)
               | "/"    -> BinOp(FDiv, lhs, rhs)
               | "DIV"  -> BinOp(Div, lhs, rhs)
               | "MOD"  -> BinOp(Rem, lhs, rhs)
               | "AND"  -> BinOp(LogAnd, lhs, rhs)
               | "&"    -> BinOp(LogAnd, lhs, rhs)
               | "SHL"  -> BinOp(Shl, lhs, rhs)
               | "SHR"  -> BinOp(Shr, lhs, rhs)
               | "BAND" -> BinOp(BitAnd, lhs, rhs)
  |  8 left    : "+"    -> BinOp(Add, lhs, rhs)
               | "-"    -> BinOp(Sub, lhs, rhs)
               | "OR"   -> BinOp(LogOr, lhs, rhs)
               | "BOR"  -> BinOp(BitOr, lhs, rhs)
               | "BXOR" -> BinOp(BitXor, lhs, rhs)
  |  7 non     : "="    -> BinOp(Eq, lhs, rhs)
               | "#"    -> BinOp(Ne, lhs, rhs)
               | "<>"   -> BinOp(Ne, lhs, rhs)
               | "<"    -> BinOp(Lt, lhs, rhs)
               | "<="   -> BinOp(Le, lhs, rhs)
               | ">"    -> BinOp(Gt, lhs, rhs)
               | ">="   -> BinOp(Ge, lhs, rhs)

grammar start = program

program =
  | "MODULE" ident ";" decls:section* "BEGIN" body:stmt_seq "END" ident "."
    -> Module([
         ..decls,
         Func(name="main", params=[], ret=Int(32, Signed),
              body=Block([body, Return(LitInt(0))]),
              cc=C, linkage=Export)
       ])

ty =
  | "POINTER" "TO" t:ty                              -> Ptr(t)
  | "ARRAY" "[" lo:expr ".." hi:expr "]" "OF" t:ty   -> ArrayRange(t, lo, hi)
  | t:type_keyword                                   -> t
  | id:ident                                         -> Named(id)

section =
  | "CONST" cs:const_def+                            -> cs
  | "TYPE" ts:type_def+                              -> ts
  | "VAR" vs:global_group+                           -> vs
  | fn:proc_def                                      -> fn

type_def =
  | name:ident "=" "RECORD" fs:field_group+ "END" ";"
    -> TypeStruct(name=name, fields=[..fs], packed=false)
  | name:ident "=" "(" items:(enum_item sep+ ",") ")" ";"
    -> TypeEnum(name, items)
  | name:ident "=" t:ty ";"
    -> TypeAlias(name, t)

enum_item =
  | name:ident                                       -> EnumItem(name, None)

field_group =
  | names:(ident sep+ ",") ":" t:ty ";"              -> @FieldGroup(names, t)

const_def =
  | name:ident "=" v:expr ";"                        -> ConstDecl(name, Infer, v)

global_group =
  | names:(ident sep+ ",") ":" t:ty ";"              -> @GlobalGroup(names, t)

local_section =
  | "CONST" cs:local_const+                          -> cs
  | "VAR" vs:local_group+                            -> vs

local_const =
  | name:ident "=" v:expr ";"                        -> Let(name, Infer, v)

local_group =
  | names:(ident sep+ ",") ":" t:ty ";"              -> @LocalGroup(names, t)

param_list =
  | "(" ps:(param_group sep ";") ")"                 -> ps

param_group =
  | "VAR" names:(ident sep+ ",") ":" t:ty            -> @ParamGroup(names, t, ByRef)
  | names:(ident sep+ ",") ":" t:ty                  -> @ParamGroup(names, t, ByVal)

proc_def =
  -- External C ABI declarations for Stage 0 libc bridge
  | "PROCEDURE" name:ident ps:param_list? ":" ret:ty ";" "EXTERNAL" sym:string_lit "VARARGS" ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=ret, cc=C, varargs=true)
  | "PROCEDURE" name:ident ps:param_list? ":" ret:ty ";" "EXTERNAL" sym:string_lit ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=ret, cc=C, varargs=false)
  | "PROCEDURE" name:ident ps:param_list? ";" "EXTERNAL" sym:string_lit "VARARGS" ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=Void, cc=C, varargs=true)
  | "PROCEDURE" name:ident ps:param_list? ";" "EXTERNAL" sym:string_lit ";"
    -> Extern(name=name, link=sym, params=[..ps], ret=Void, cc=C, varargs=false)
  -- Forward declarations (pirboot resolves all funcs in module scope)
  | "PROCEDURE" ident param_list? ":" ty ";" "FORWARD" ";"
    -> None
  | "PROCEDURE" ident param_list? ";" "FORWARD" ";"
    -> None
  -- Regular functions and procedures
  | "PROCEDURE" name:ident ps:param_list? ":" ret:ty ";"
    locals:local_section* "BEGIN" body:stmt_seq "END" ident ";"
    -> Func(name=name, params=[..ps], ret=ret,
            body=Block([..locals, body]), cc=Internal, linkage=Private)
  | "PROCEDURE" name:ident ps:param_list? ";"
    locals:local_section* "BEGIN" body:stmt_seq "END" ident ";"
    -> Func(name=name, params=[..ps], ret=Void,
            body=Block([..locals, body]), cc=Internal, linkage=Private)

stmt_seq =
  | stmts:(stmt sep ";" trailing)                    -> Block(stmts)

stmt =
  | "IF" c:expr "THEN" t:stmt_seq rest:if_tail       -> If(c, t, rest)
  | "WHILE" c:expr "DO" b:stmt_seq "END"             -> While(c, b)
  | "REPEAT" b:stmt_seq "UNTIL" c:expr               -> @RepeatUntil(b, c)
  | "LOOP" b:stmt_seq "END"                          -> While(LitBool(true), b)
  | "FOR" v:ident ":=" lo:expr "TO" hi:expr "BY" step:expr "DO" b:stmt_seq "END"
    -> @ForBy(v, lo, hi, step, b)
  | "FOR" v:ident ":=" lo:expr "TO" hi:expr "DO" b:stmt_seq "END"
    -> @ForTo(v, lo, hi, b)
  | "CASE" e:expr "OF" arms:(case_arm sep "|") "ELSE" def:stmt_seq "END"
    -> Switch(e, arms, def)
  | "CASE" e:expr "OF" arms:(case_arm sep "|") "END"
    -> Switch(e, arms, Nop)
  | "RETURN" e:expr                                  -> Return(e)
  | "RETURN"                                         -> Return(None)
  | "EXIT"                                           -> Break(None)
  | lhs:expr ":=" rhs:expr                           -> Assign(lhs, rhs)
  | e:expr                                           -> ExprStmt(e)

if_tail =
  | "ELSIF" c:expr "THEN" t:stmt_seq rest:if_tail    -> If(c, t, rest)
  | "ELSE" e:stmt_seq "END"                          -> e
  | "END"                                            -> Nop

case_arm =
  | pats:(case_pat sep+ ",") ":" body:stmt_seq       -> CaseArm(pats, body)

case_pat =
  | lo:expr ".." hi:expr                             -> CaseRange(lo, hi)
  | v:expr                                           -> CaseVal(v)

expr_atom =
  | t:type_keyword "(" e:expr ")"                    -> Cast(t, e)
  | t:type_keyword                                   -> t
  | "(" e:expr ")"                                   -> e
  | "TRUE"                                           -> LitBool(true)
  | "FALSE"                                          -> LitBool(false)
  | "NIL"                                            -> LitNull
  | n:float_lit                                      -> LitFloat(n)
  | n:int_lit                                        -> LitInt(n)
  | c:char_lit                                       -> LitChar(c)
  | s:string_lit                                     -> LitStr(s)
  | id:ident                                         -> Ident(id)

rewrite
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

  | @RepeatUntil(body, cond) ->
      While(LitBool(true),
            Block([ body, If(cond, Break(None), Nop) ]))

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

  | @ForBy(v, lo, hi, step, body) ->
      Block([
        Let($cur, Infer, lo),
        Let($hi, Infer, hi),
        Let($st, Infer, step),
        While(BinOp(LogOr,
                BinOp(LogAnd, BinOp(Gt, Ident($st), LitInt(0)), BinOp(Le, Ident($cur), Ident($hi))),
                BinOp(LogAnd, BinOp(Lt, Ident($st), LitInt(0)), BinOp(Ge, Ident($cur), Ident($hi)))),
              Block([
                Assign(Ident(v), Ident($cur)),
                Assign(Ident($cur), BinOp(Add, Ident($cur), Ident($st))),
                body
              ]))
      ])
