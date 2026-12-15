-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Pure declarative Modula-2 (PIM4 / MacMETH) PML specification -> PIR v1.0.0 HIR.
-- Compiles frontends/m2-pir directly from unmodified Modula-2 .DEF/.MOD sources
-- into Stage 1 with zero Stage-0 compiler code.

language "modula-2"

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
  float_lit      = /[0-9]+\.[0-9]+([EDed][+-]?[0-9]+)?/
  int_lit        = /[0-9][0-9A-Fa-f]*[Hh]|[0-7]+[BbCc]|[0-9]+[Dd]|[0-9]+/
  string_lit     = '"' escape_raw '"'
  string_lit     = '\'' escape_raw '\''
  keywords       = "AND" "ARRAY" "BEGIN" "BY" "CASE" "CONST" "DEFINITION"
                   "DIV" "DO" "ELSE" "ELSIF" "END" "EXIT" "EXPORT" "FALSE"
                   "FOR" "FORWARD" "FROM" "IF" "IMPLEMENTATION" "IMPORT" "IN"
                   "LOOP" "MOD" "MODULE" "NIL" "NOT" "OF" "OR" "POINTER"
                   "PROCEDURE" "QUALIFIED" "RECORD" "REPEAT" "RETURN" "SET"
                   "THEN" "TO" "TRUE" "TYPE" "UNTIL" "VAR" "WHILE" "WITH"

types
  | "BOOLEAN"   -> Bool
  | "CHAR"      -> Int(8, Unsigned)
  | "INTEGER"   -> Int(16, Signed)
  | "CARDINAL"  -> Int(16, Signed)
  | "WORD"      -> Int(16, Signed)
  | "BITSET"    -> Int(16, Unsigned)
  | "LONGINT"   -> Int(32, Signed)
  | "REAL"      -> Float(32)
  | "LONGREAL"  -> Float(64)
  | "ADDRESS"   -> IPtr(Unsigned)

operators expr
  | 11 postfix : "(" args:(expr sep ",") ")"                -> Call(lhs, args)
               | "." field:ident                            -> Field(lhs, field)
               | "[" idx:expr "]"                           -> Index(lhs, idx)
               | "^"                                        -> Deref(lhs)
  | 10 prefix  : "-"   -> UnOp(Neg, rhs)
               | "+"   -> UnOp(Pos, rhs)
               | "NOT" -> UnOp(LogNot, rhs)
               | "~"   -> UnOp(LogNot, rhs)
  |  9 left    : "*"   -> @M2Mul(lhs, rhs)
               | "/"   -> @M2RDiv(lhs, rhs)
               | "DIV" -> @M2Div(lhs, rhs)
               | "MOD" -> @M2Mod(lhs, rhs)
               | "AND" -> BinOp(LogAnd, lhs, rhs)
               | "&"   -> BinOp(LogAnd, lhs, rhs)
  |  8 left    : "+"   -> @M2Add(lhs, rhs)
               | "-"   -> @M2Sub(lhs, rhs)
               | "OR"  -> BinOp(LogOr, lhs, rhs)
  |  7 non     : "="   -> BinOp(Eq, lhs, rhs)
               | "#"   -> BinOp(Ne, lhs, rhs)
               | "<>"  -> BinOp(Ne, lhs, rhs)
               | "<"   -> BinOp(Lt, lhs, rhs)
               | "<="  -> @M2Le(lhs, rhs)
               | ">"   -> BinOp(Gt, lhs, rhs)
               | ">="  -> @M2Ge(lhs, rhs)
               | "IN"  -> @M2In(lhs, rhs)

grammar start = module_unit

module_unit =
  | "DEFINITION" "MODULE" name:ident ";" imps:import_clause* decls:def_section* "END" ident "."
    -> @M2DefMod(name, [..imps], [..decls])
  | "IMPLEMENTATION" "MODULE" name:ident ";" imps:import_clause* decls:decl_section* body:mod_body? "END" ident "."
    -> @M2ImplMod(name, [..imps], [..decls], body)
  | "MODULE" name:ident ";" imps:import_clause* decls:decl_section* body:mod_body? "END" ident "."
    -> @M2MainMod(name, [..imps], [..decls], body)

import_clause =
  | "FROM" mod:ident "IMPORT" items:(import_sym sep+ ",") ";"
    -> @ImportFromList(mod, items)
  | "IMPORT" mods:(ident sep+ ",") ";"
    -> @ImportModList(mods)

import_sym =
  | id:ident                                         -> id
  | type_keyword                                     -> "__sys_type"

mod_body =
  | "BEGIN" s:stmt_seq                               -> s

def_section =
  | "CONST" cs:const_def*                            -> cs
  | "TYPE" ts:type_def*                              -> ts
  | "VAR" vs:global_group*                           -> vs
  | p:proc_proto                                     -> p

decl_section =
  | "CONST" cs:const_def*                            -> cs
  | "TYPE" ts:type_def*                              -> ts
  | "VAR" vs:global_group*                           -> vs
  | p:proc_def                                       -> p

const_def =
  | name:ident "=" v:const_expr ";"                  -> ConstDecl(name, Infer, v)

-- Pure constant expressions (evaluated before Phase-2 typed rewrites)
const_expr =
  | lhs:const_term "+" rhs:const_expr                -> BinOp(Add, lhs, rhs)
  | lhs:const_term "-" rhs:const_expr                -> BinOp(Sub, lhs, rhs)
  | t:const_term                                     -> t

const_term =
  | lhs:const_unary "*" rhs:const_term               -> BinOp(Mul, lhs, rhs)
  | lhs:const_unary "DIV" rhs:const_term             -> BinOp(Div, lhs, rhs)
  | lhs:const_unary "MOD" rhs:const_term             -> BinOp(Rem, lhs, rhs)
  | u:const_unary                                    -> u

const_unary =
  | "-" x:const_unary                                -> UnOp(Neg, x)
  | "+" x:const_unary                                -> UnOp(Pos, x)
  | a:const_atom                                     -> a

const_atom =
  | "(" e:const_expr ")"                             -> e
  | "TRUE"                                           -> LitBool(true)
  | "FALSE"                                          -> LitBool(false)
  | "NIL"                                            -> LitNull
  | n:float_lit                                      -> LitFloat(n)
  | n:int_lit                                        -> LitInt(n)
  | s:string_lit                                     -> LitStr(s)
  | id:ident                                         -> Ident(id)

type_def =
  | name:ident "=" "RECORD" fs:field_list "END" ";"
    -> TypeStruct(name=name, fields=[..fs], packed=false)
  | name:ident "=" "(" items:(enum_item sep+ ",") ")" ";"
    -> TypeEnum(name, items)
  | name:ident "=" t:ty ";"
    -> TypeAlias(name, t)

enum_item =
  | name:ident                                       -> EnumItem(name, None)

field_list =
  | fs:(field_item sep ";" trailing)                 -> fs

field_item =
  | "CASE" tag:ident ":" t:ty "OF" "|"? arms:(var_arm sep "|") "END"
    -> [FieldDecl(tag, t), ..arms]
  | names:(ident sep+ ",") ":" t:ty
    -> @FieldGroup(names, t)

var_arm =
  | labels:(case_pat sep+ ",") ":" fs:field_list     -> fs

global_group =
  | names:(ident sep+ ",") ":" t:ty ";"              -> @GlobalGroup(names, t)

ty =
  | "POINTER" "TO" t:ty                              -> Ptr(t)
  | "ARRAY" "[" lo:const_expr ".." hi:const_expr "]" "OF" t:ty
    -> ArrayRange(t, lo, hi)
  | "ARRAY" "OF" t:ty                                -> Slice(t)
  | "RECORD" fs:field_list "END"                     -> StructTy(fields=[..fs], packed=false)
  | t:type_keyword                                   -> t
  | m:ident "." id:ident                             -> Qual(m, id)
  | id:ident                                         -> Named(id)

formal_ty =
  | "ARRAY" "OF" t:formal_ty                         -> Slice(t)
  | t:type_keyword                                   -> t
  | m:ident "." id:ident                             -> Qual(m, id)
  | id:ident                                         -> Named(id)

param_list =
  | "(" ps:(param_group sep ";") ")"                 -> ps

param_group =
  | "VAR" names:(ident sep+ ",") ":" t:formal_ty     -> @VarParamGroup(names, t)
  | names:(ident sep+ ",") ":" t:formal_ty           -> @ValParamGroup(names, t)

ret_type =
  | ":" t:formal_ty                                  -> t

proc_proto =
  | "PROCEDURE" name:ident ps:param_list? ret:ret_type? ";"
    -> @ProcProto(name, [..ps], ret ?? Void)

local_section =
  | "CONST" cs:const_def*                            -> cs
  | "TYPE" ts:type_def*                              -> ts
  | "VAR" vs:local_group*                            -> vs
  | p:proc_def                                       -> p

local_group =
  | names:(ident sep+ ",") ":" t:ty ";"              -> @LocalGroup(names, t)

proc_def =
  | "PROCEDURE" ident param_list? ret_type? ";" "FORWARD" ";"
    -> None
  | "PROCEDURE" name:ident ps:param_list? ret:ret_type? ";"
    locals:local_section* body:mod_body? "END" ident ";"
    -> Func(name=name, params=[..ps], ret=ret ?? Void,
            body=Block([..locals, body ?? Nop]), cc=Internal, linkage=Private)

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
  | "CASE" e:expr "OF" "|"? arms:(case_arm sep "|") "ELSE" def:stmt_seq "END"
    -> Switch(e, arms, def)
  | "CASE" e:expr "OF" "|"? arms:(case_arm sep "|") "END"
    -> Switch(e, arms, Nop)
  | "WITH" e:expr "DO" b:stmt_seq "END"              -> With(e, b)
  | "RETURN" e:expr                                  -> Return(e)
  | "RETURN"                                         -> Return(None)
  | "EXIT"                                           -> Break(None)
  | lhs:expr ":=" rhs:expr                           -> Assign(lhs, rhs)
  | e:expr                                           -> @CallOrStmt(e)

if_tail =
  | "ELSIF" c:expr "THEN" t:stmt_seq rest:if_tail    -> If(c, t, rest)
  | "ELSE" e:stmt_seq "END"                          -> e
  | "END"                                            -> Nop

case_arm =
  | pats:(case_pat sep+ ",") ":" body:stmt_seq       -> CaseArm(pats, body)

case_pat =
  | lo:const_expr ".." hi:const_expr                 -> CaseRange(lo, hi)
  | v:const_expr                                     -> CaseVal(v)

expr_atom =
  | "(" e:expr ")"                                   -> e
  | "{" "}"                                          -> Cast(Int(16, Unsigned), LitInt(0))
  | "TRUE"                                           -> LitBool(true)
  | "FALSE"                                          -> LitBool(false)
  | "NIL"                                            -> LitNull
  | n:float_lit                                      -> Cast(Float(32), LitFloat(n))
  | n:int_lit                                        -> LitInt(n)
  | s:string_lit                                     -> LitStr(s)
  | t:type_keyword                                   -> t
  | id:ident                                         -> Ident(id)

rewrite
  -- ---- 1. Import Helpers ----
  | ImportFrom("SYSTEM", _) -> None
  | ImportAlias(_, "SYSTEM") -> None

  | @ImportFromList(_, []) -> []
  | @ImportFromList(mod, [sym, ..rest]) ->
      [ ImportFrom(mod, sym), ..@ImportFromList(mod, rest) ]

  | @ImportModList([]) -> []
  | @ImportModList([mod, ..rest]) ->
      [ ImportAlias(mod, mod), ..@ImportModList(rest) ]

  -- ---- 2. Module Lowering (M2RT C bridge, DEF, IMPL, Main) ----
  | @M2DefMod("M2RT", _, decls) ->
      Module([
        Extern("M2__M2RT__Init", "M2__M2RT__Init",
               [Param("argc", Int(32, Signed), ByVal),
                Param("argv", Ptr(Ptr(Int(8, Unsigned))), ByVal)],
               Void, C, false),
        Namespace("M2RT", [], [
          ..@M2RTDecls(decls),
          Func("init", [], Void, Block([]), Internal, Private)
        ])
      ])

  | @M2DefMod(name, imps, decls) ->
      Module([
        Namespace(name, imps, [..@DefDecls(decls)])
      ])

  | @M2ImplMod(name, imps, decls, body) ->
      Module([
        Namespace(name, imps, [
          Global("__inited", Bool, LitBool(false), false),
          ..decls,
          Func("init", [], Void,
               Block([
                 If(UnOp(LogNot, Ident("__inited")),
                    Block([
                      Assign(Ident("__inited"), LitBool(true)),
                      ..@ImpInits(imps),
                      body ?? Nop
                    ]),
                    Nop)
               ]),
               Internal, Private)
        ])
      ])

  | @M2MainMod(name, imps, decls, body) ->
      Module([
        Namespace(name, imps, [
          Global("__inited", Bool, LitBool(false), false),
          ..decls,
          Func("init", [], Void,
               Block([
                 If(UnOp(LogNot, Ident("__inited")),
                    Block([
                      Assign(Ident("__inited"), LitBool(true)),
                      ..@ImpInits(imps),
                      body ?? Nop
                    ]),
                    Nop)
               ]),
               Internal, Private),
          Func("main",
               [Param("argc", Int(32, Signed), ByVal),
                Param("argv", Ptr(Ptr(Int(8, Unsigned))), ByVal)],
               Int(32, Signed),
               Block([
                 ExprStmt(Call(Ident("M2__M2RT__Init"), [Ident("argc"), Ident("argv")])),
                 ExprStmt(Call(Ident("init"), [])),
                 Return(LitInt(0))
               ]),
               C, Export)
        ])
      ])

  | @DefDecls([]) -> []
  | @DefDecls([@ProcProto(_, _, _), ..rest]) -> @DefDecls(rest)
  | @DefDecls([other, ..rest]) -> [ other, ..@DefDecls(rest) ]

  -- Module init call list (deduplicated at runtime by each module's __inited flag)
  | @ImpInits([]) -> []
  | @ImpInits([ImportAlias(_, "SYSTEM"), ..rest]) -> @ImpInits(rest)
  | @ImpInits([ImportAlias(_, "M2RT"), ..rest])   -> @ImpInits(rest)
  | @ImpInits([ImportFrom("SYSTEM", _), ..rest])  -> @ImpInits(rest)
  | @ImpInits([ImportFrom("M2RT", _), ..rest])    -> @ImpInits(rest)
  | @ImpInits([ImportAlias(_, target), ..rest]) ->
      [ ExprStmt(Call(Ident(concat(target, "__init")), [])), ..@ImpInits(rest) ]
  | @ImpInits([ImportFrom(target, _), ..rest]) ->
      [ ExprStmt(Call(Ident(concat(target, "__init")), [])), ..@ImpInits(rest) ]

  -- M2RT procedure prototype -> C ABI Extern + open-array HIGH unpacking wrapper
  | @M2RTDecls([]) -> []
  | @M2RTDecls([@ProcProto(pname, ps, ret), ..rest]) ->
      [ Extern(concat("__c_", pname), concat("M2__M2RT__", pname),
               @M2RTParams(ps), @M2RTType(ret), C, false),
        Func(pname, ps, ret,
             Block([@M2RTForward(concat("__c_", pname), ps, ret)]),
             Internal, Private),
        ..@M2RTDecls(rest) ]
  | @M2RTDecls([other, ..rest]) -> [ other, ..@M2RTDecls(rest) ]

  | @M2RTType(IPtr(_)) -> Ptr(Void)
  | @M2RTType(t)       -> t

  | @M2RTParams([]) -> []
  | @M2RTParams([Param(n, Slice(elem), _), ..rest]) ->
      [ Param(concat(n, "_p"), Ptr(elem), ByVal),
        Param(concat(n, "_h"), Int(32, Signed), ByVal),
        ..@M2RTParams(rest) ]
  | @M2RTParams([Param(n, IPtr(_), m), ..rest]) ->
      [ Param(n, Ptr(Void), m), ..@M2RTParams(rest) ]
  | @M2RTParams([Param(n, t, m), ..rest]) ->
      [ Param(n, t, m), ..@M2RTParams(rest) ]

  | @M2RTArgs([]) -> []
  | @M2RTArgs([Param(n, Slice(_), _), ..rest]) ->
      [ Field(Ident(n), "ptr"),
        Cast(Int(32, Signed), BinOp(Sub, Field(Ident(n), "len"), LitInt(1))),
        ..@M2RTArgs(rest) ]
  | @M2RTArgs([Param(n, IPtr(_), _), ..rest]) ->
      [ Cast(Ptr(Void), Ident(n)), ..@M2RTArgs(rest) ]
  | @M2RTArgs([Param(n, _, _), ..rest]) ->
      [ Ident(n), ..@M2RTArgs(rest) ]

  | @M2RTForward(cname, ps, Void) ->
      ExprStmt(Call(Ident(cname), @M2RTArgs(ps)))
  | @M2RTForward(cname, ps, IPtr(s)) ->
      Return(Cast(IPtr(s), Call(Ident(cname), @M2RTArgs(ps))))
  | @M2RTForward(cname, ps, _) ->
      Return(Call(Ident(cname), @M2RTArgs(ps)))

  -- ---- 3. Declaration Helpers ----
  | @FieldGroup([], _) -> []
  | @FieldGroup([name, ..rest], t) ->
      [ FieldDecl(name, t), ..@FieldGroup(rest, t) ]

  | @GlobalGroup([], _) -> []
  | @GlobalGroup([name, ..rest], t) ->
      [ Global(name, t, None, false), ..@GlobalGroup(rest, t) ]

  | @LocalGroup([], _) -> []
  | @LocalGroup([name, ..rest], t) ->
      [ Let(name, t, None), ..@LocalGroup(rest, t) ]

  -- Open arrays (Slice) pass descriptor by value; other VAR params pass ByRef
  | @VarParamGroup([], _) -> []
  | @VarParamGroup([name, ..rest], Slice(elem)) ->
      [ Param(name, Slice(elem), ByVal), ..@VarParamGroup(rest, Slice(elem)) ]
  | @VarParamGroup([name, ..rest], t) ->
      [ Param(name, t, ByRef), ..@VarParamGroup(rest, t) ]

  | @ValParamGroup([], _) -> []
  | @ValParamGroup([name, ..rest], t) ->
      [ Param(name, t, ByVal), ..@ValParamGroup(rest, t) ]

  -- ---- 4. Control Flow ----
  | @RepeatUntil(body, cond) ->
      While(LitBool(true), Block([ body, If(cond, Break(None), Nop) ]))

  | @ForTo(v, lo, hi, body) ->
      Block([
        Let($cur, Int(32, Signed), lo),
        Let($hi, Int(32, Signed), hi),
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

  | @ForBy(v, lo, hi, step, body) ->
      Block([
        Let($cur, Int(64, Signed), lo),
        Let($hi, Int(64, Signed), hi),
        Let($st, Int(64, Signed), step),
        While(BinOp(LogOr,
                BinOp(LogAnd, BinOp(Gt, Ident($st), LitInt(0)), BinOp(Le, Ident($cur), Ident($hi))),
                BinOp(LogAnd, BinOp(Lt, Ident($st), LitInt(0)), BinOp(Ge, Ident($cur), Ident($hi)))),
              Block([
                Assign(Ident(v), Ident($cur)),
                Assign(Ident($cur), BinOp(Add, Ident($cur), Ident($st))),
                body
              ]))
      ])

  -- ---- 5. Standard Procedures & Functions (Structural) ----
  | @CallOrStmt(Call(Ident("INC"), [x]))    -> Assign(x, BinOp(Add, x, LitInt(1)))
  | @CallOrStmt(Call(Ident("INC"), [x, n])) -> Assign(x, BinOp(Add, x, n))
  | @CallOrStmt(Call(Ident("DEC"), [x]))    -> Assign(x, BinOp(Sub, x, LitInt(1)))
  | @CallOrStmt(Call(Ident("DEC"), [x, n])) -> Assign(x, BinOp(Sub, x, n))
  | @CallOrStmt(Ident("HALT"))              -> ExprStmt(Call(Ident("M2RT__Halt"), [LitInt(0)]))
  | @CallOrStmt(Call(Ident("HALT"), []))    -> ExprStmt(Call(Ident("M2RT__Halt"), [LitInt(0)]))
  | @CallOrStmt(Call(Ident("HALT"), [c]))   -> ExprStmt(Call(Ident("M2RT__Halt"), [c]))
  | @CallOrStmt(e)                          -> ExprStmt(e)

  | Call(Ident("CHR"), [x])    -> Cast(Int(8, Unsigned), x)
  | Call(Ident("CAP"), [x])    ->
      BlockExpr([Let($c, Int(8, Unsigned), x)],
                Ternary(BinOp(LogAnd, BinOp(Ge, Ident($c), LitInt(97)), BinOp(Le, Ident($c), LitInt(122))),
                        Cast(Int(8, Unsigned), BinOp(Sub, Ident($c), LitInt(32))),
                        Ident($c)))
  | Call(Ident("ODD"), [x])    -> BinOp(Ne, BinOp(BitAnd, Cast(Int(32, Signed), x), LitInt(1)), LitInt(0))
  | Call(Ident("ABS"), [x])    -> Intrinsic(Abs, [x])
  | Call(Ident("FLOAT"), [x])  -> Cast(Float(32), x)
  | Call(Ident("FLOATD"), [x]) -> Cast(Float(64), x)
  | Call(Ident("HIGH"), [x])   -> Cast(Int(16, Signed), BinOp(Sub, Cast(Int(32, Signed), Intrinsic(Len, [x])), LitInt(1)))
  | Call(Ident("MAX"), [Int(8, Unsigned)]) -> Cast(Int(8, Unsigned), LitInt(255))
  | Call(Ident("SIZE"), [t])   -> Cast(Int(16, Signed), SizeOf(t))
  | Call(Ident("ADR"), [x])    -> Cast(IPtr(Unsigned), AddrOf(x))

  | @M2In(x, s) ->
      BlockExpr([
        Let($v, Int(32, Signed), x),
        Let($m, Int(16, Unsigned), s)
      ],
      BinOp(LogAnd,
            BinOp(LogAnd, BinOp(Ge, Ident($v), LitInt(0)), BinOp(Lt, Ident($v), LitInt(16))),
            BinOp(Ne, BinOp(BitAnd, BinOp(ShrU, Ident($m), Cast(Int(16, Unsigned), Ident($v))),
                            Cast(Int(16, Unsigned), LitInt(1))),
                  Cast(Int(16, Unsigned), LitInt(0)))))

  -- ---- 6. Phase-2 Type-Guided Rewrites (BITSET, LONG/SHORT, ORD, VAL, DIV/MOD, CHAR) ----
  | Call(Ident("ORD"), [x]) when x : String ->
      Cast(Int(16, Signed), Index(x, LitInt(0)))
  | Call(Ident("ORD"), [x]) when x : _ ->
      Cast(Int(16, Signed), x)

  | Call(Ident("LONG"), [x]) when x : Float(32) -> Cast(Float(64), x)
  | Call(Ident("LONG"), [x]) when x : _         -> Cast(Int(32, Signed), x)

  | Call(Ident("SHORT"), [x]) when x : Float(64) -> Cast(Float(32), x)
  | Call(Ident("SHORT"), [x]) when x : _         -> Cast(Int(16, Signed), x)

  | Call(Ident("VAL"), [t, x]) when t : E -> Cast(E, x)

  -- BITSET (Int(16, Unsigned)) vs numeric operators
  | @M2Add(a, b) when a : Int(16, Unsigned) -> BinOp(BitOr, a, b)
  | @M2Add(a, b) when a : _                 -> BinOp(Add, a, b)

  | @M2Sub(a, b) when a : Int(16, Unsigned) -> BinOp(BitAnd, a, UnOp(BitNot, b))
  | @M2Sub(a, b) when a : _                 -> BinOp(Sub, a, b)

  | @M2Mul(a, b) when a : Int(16, Unsigned) -> BinOp(BitAnd, a, b)
  | @M2Mul(a, b) when a : _                 -> BinOp(Mul, a, b)

  | @M2RDiv(a, b) when a : Int(16, Unsigned) -> BinOp(BitXor, a, b)
  | @M2RDiv(a, b) when a : _                 -> BinOp(FDiv, a, b)

  | @M2Le(a, b) when a : Int(16, Unsigned) ->
      BinOp(Eq, BinOp(BitAnd, a, UnOp(BitNot, b)), Cast(Int(16, Unsigned), LitInt(0)))
  | @M2Le(a, b) when a : _ ->
      BinOp(Le, a, b)

  | @M2Ge(a, b) when a : Int(16, Unsigned) ->
      BinOp(Eq, BinOp(BitAnd, b, UnOp(BitNot, a)), Cast(Int(16, Unsigned), LitInt(0)))
  | @M2Ge(a, b) when a : _ ->
      BinOp(Ge, a, b)

  -- PIM4 floored DIV and MOD
  | @M2Div(a, b) when a : _ ->
      BlockExpr([
        Let($x, Int(32, Signed), a),
        Let($y, Int(32, Signed), b),
        Let($q, Int(32, Signed), BinOp(Div, Ident($x), Ident($y))),
        Let($r, Int(32, Signed), BinOp(Rem, Ident($x), Ident($y)))
      ], Ternary(BinOp(Lt, Ident($r), LitInt(0)), BinOp(Sub, Ident($q), LitInt(1)), Ident($q)))

  | @M2Mod(a, b) when a : _ ->
      BlockExpr([
        Let($x, Int(32, Signed), a),
        Let($y, Int(32, Signed), b),
        Let($r, Int(32, Signed), BinOp(Rem, Ident($x), Ident($y)))
      ], Ternary(BinOp(Lt, Ident($r), LitInt(0)), BinOp(Add, Ident($r), Ident($y)), Ident($r)))

  -- Single-char string literals compared with CHAR (Int(8, Unsigned))
  | BinOp(op, a, b) when a : Int(8, Unsigned) and b : String ->
      BinOp(op, a, Index(b, LitInt(0)))
  | BinOp(op, a, b) when a : String and b : Int(8, Unsigned) ->
      BinOp(op, Index(a, LitInt(0)), b)
