-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Pure declarative Oberon-07 (Project Oberon 2013) PML specification -> PIR v1.0.0 HIR.
-- Compiles frontends/oberon-pir directly from unmodified Oberon-07 sources into Stage 1
-- with zero Stage-0 compiler code.

language "oberon-07"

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
  block_comment  = "(*" .. "*)" nested
  ident          = /[A-Za-z][A-Za-z0-9]*/
  float_lit      = /[0-9]+\.[0-9]+([EDed][+-]?[0-9]+)?/
  int_lit        = /[0-9][0-9A-Fa-f]*[HhXx]|[0-9]+/
  string_lit     = '"' escape_raw '"'
  keywords       = "ARRAY" "BEGIN" "BY" "CASE" "CONST" "DIV" "DO" "ELSE"
                   "ELSIF" "END" "FALSE" "FOR" "IF" "IMPORT" "IN" "IS"
                   "MOD" "MODULE" "NIL" "OF" "OR" "POINTER" "PROCEDURE"
                   "RECORD" "REPEAT" "RETURN" "THEN" "TO" "TRUE" "TYPE"
                   "UNTIL" "VAR" "WHILE"

types
  | "BOOLEAN"   -> Bool
  | "CHAR"      -> Int(8, Unsigned)
  | "BYTE"      -> Int(8, Unsigned)
  | "INTEGER"   -> Int(32, Signed)
  | "LONGINT"   -> Int(32, Signed)
  | "REAL"      -> Float(32)
  | "LONGREAL"  -> Float(32)
  | "SET"       -> Int(32, Unsigned)

operators expr
  | 11 postfix : "(" args:(expr sep ",") ")"                -> Call(lhs, args)
               | "." field:ident                            -> Field(lhs, field)
               | "[" idxs:(expr sep+ ",") "]"               -> @MultiIndex(lhs, idxs)
               | "^"                                        -> Deref(lhs)
  | 10 prefix  : "-"   -> @OrNeg(rhs)
               | "+"   -> UnOp(Pos, rhs)
               | "~"   -> UnOp(LogNot, rhs)
  |  9 left    : "*"   -> @OrMul(lhs, rhs)
               | "/"   -> @OrRDiv(lhs, rhs)
               | "DIV" -> @OrDiv(lhs, rhs)
               | "MOD" -> @OrMod(lhs, rhs)
               | "&"   -> BinOp(LogAnd, lhs, rhs)
  |  8 left    : "+"   -> @OrAdd(lhs, rhs)
               | "-"   -> @OrSub(lhs, rhs)
               | "OR"  -> BinOp(LogOr, lhs, rhs)
  |  7 non     : "="   -> BinOp(Eq, lhs, rhs)
               | "#"   -> BinOp(Ne, lhs, rhs)
               | "<"   -> BinOp(Lt, lhs, rhs)
               | "<="  -> BinOp(Le, lhs, rhs)
               | ">"   -> BinOp(Gt, lhs, rhs)
               | ">="  -> BinOp(Ge, lhs, rhs)
               | "IN"  -> @OrIn(lhs, rhs)

grammar start = module_unit

module_unit =
  | "MODULE" "*"? name:ident ";" imps:import_clause? decls:decl_section* body:mod_body? "END" ident "."
    -> @OberonMod(name, imps, decls, body)

import_clause =
  | "IMPORT" items:(import_item sep+ ",") ";"
    -> items

import_item =
  | alias:ident ":=" orig:ident                      -> ImportAlias(alias, orig)
  | orig:ident                                       -> ImportAlias(orig, orig)

mod_body =
  | "BEGIN" s:stmt_seq                               -> s

decl_section =
  | "CONST" cs:const_def*                            -> cs
  | "TYPE" ts:type_def*                              -> ts
  | "VAR" vs:global_group*                           -> vs
  | p:proc_def                                       -> p

const_def =
  | name:ident "*"? "=" v:expr ";"                   -> ConstDecl(name, Infer, v)

type_def =
  | name:ident "*"? "=" "RECORD" base:rec_base? fs:field_list "END" ";"
    -> TypeStruct(name=name, fields=[..fs], packed=false, base=base)
  | name:ident "*"? "=" t:ty ";"
    -> TypeAlias(name, t)

rec_base =
  | "(" t:qual_type ")"                              -> t

field_list =
  | fs:(field_group sep ";" trailing)                -> fs

field_group =
  | names:(field_id sep+ ",") ":" t:ty               -> @FieldGroup(names, t)

field_id =
  | id:ident "*"?                                    -> id

global_group =
  | names:(field_id sep+ ",") ":" t:ty ";"           -> @GlobalGroup(names, t)

ty =
  | "POINTER" "TO" t:ty                              -> Ptr(t)
  | "ARRAY" dims:(expr sep+ ",") "OF" t:ty           -> @MultiArray(dims, t)
  | "ARRAY" "OF" t:ty                                -> Slice(t)
  | "RECORD" base:rec_base? fs:field_list "END"      -> StructTy(fields=[..fs], packed=false)
  | "PROCEDURE" ps:param_list? ret:ret_type?         -> FuncTy(params=[..ps], ret=ret ?? Void, cc=Internal)
  | t:type_keyword                                   -> t
  | t:qual_type                                      -> t

qual_type =
  | m:ident "." id:ident                             -> @QualType(m, id)
  | id:ident                                         -> Named(id)

formal_ty =
  | "ARRAY" "OF" t:formal_ty                         -> Slice(t)
  | "PROCEDURE" ps:param_list? ret:ret_type?         -> FuncTy(params=[..ps], ret=ret ?? Void, cc=Internal)
  | t:type_keyword                                   -> t
  | t:qual_type                                      -> t

param_list =
  | "(" ps:(param_group sep ";") ")"                 -> ps

param_group =
  | "VAR" names:(ident sep+ ",") ":" t:formal_ty     -> @VarParamGroup(names, t)
  | names:(ident sep+ ",") ":" t:formal_ty           -> @ValParamGroup(names, t)

ret_type =
  | ":" t:formal_ty                                  -> t

local_section =
  | "CONST" cs:local_const*                          -> cs
  | "TYPE" ts:type_def*                              -> ts
  | "VAR" vs:local_group*                            -> vs
  | p:proc_def                                       -> p

local_const =
  | name:ident "=" v:expr ";"                        -> ConstDecl(name, Infer, v)

local_group =
  | names:(ident sep+ ",") ":" t:ty ";"              -> @LocalGroup(names, t)

proc_def =
  | "PROCEDURE" "*"? name:ident "*"? ps:param_list? ret:ret_type? ";"
    locals:local_section* body:proc_body? ret_st:proc_ret? "END" ident ";"
    -> @ProcDecl(name, [..ps], ret ?? Void, [..locals], body ?? Nop, ret_st ?? Nop)

proc_body =
  | "BEGIN" s:stmt_seq                               -> s

proc_ret =
  | "RETURN" e:expr                                  -> Return(e)

stmt_seq =
  | stmts:(stmt sep ";" trailing)                    -> Block(stmts)

stmt =
  | "IF" c:expr "THEN" t:stmt_seq rest:if_tail       -> If(c, t, rest)
  | "WHILE" c:expr "DO" b:stmt_seq rest:while_tail   -> @WhileElsif(c, b, rest)
  | "REPEAT" b:stmt_seq "UNTIL" c:expr               -> @RepeatUntil(b, c)
  | "FOR" v:ident ":=" lo:expr "TO" hi:expr "BY" step:expr "DO" b:stmt_seq "END"
    -> @ForBy(v, lo, hi, step, b)
  | "FOR" v:ident ":=" lo:expr "TO" hi:expr "DO" b:stmt_seq "END"
    -> @ForTo(v, lo, hi, b)
  | "CASE" e:expr "OF" arms:(case_arm sep "|") "ELSE" def:stmt_seq "END"
    -> Switch(e, arms, def)
  | "CASE" e:expr "OF" arms:(case_arm sep "|") "END"
    -> Switch(e, arms, Nop)
  | lhs:expr ":=" rhs:expr                           -> Assign(lhs, rhs)
  | e:expr                                           -> @CallOrStmt(e)

if_tail =
  | "ELSIF" c:expr "THEN" t:stmt_seq rest:if_tail    -> If(c, t, rest)
  | "ELSE" e:stmt_seq "END"                          -> e
  | "END"                                            -> Nop

while_tail =
  | "ELSIF" c:expr "DO" b:stmt_seq rest:while_tail   -> If(c, b, rest)
  | "END"                                            -> Break(None)

case_arm =
  | pats:(case_pat sep+ ",") ":" body:stmt_seq       -> CaseArm(pats, body)

case_pat =
  | lo:expr ".." hi:expr                             -> CaseRange(lo, hi)
  | v:expr                                           -> CaseVal(v)

expr_atom =
  | "(" e:expr ")"                                   -> e
  | "{" elems:(set_elem sep ",") "}"                 -> @SetLit(elems)
  | "TRUE"                                           -> LitBool(true)
  | "FALSE"                                          -> LitBool(false)
  | "NIL"                                            -> LitNull
  | n:float_lit                                      -> Cast(Float(32), LitFloat(n))
  | n:int_lit                                        -> LitInt(n)
  | s:string_lit                                     -> LitStr(s)
  | t:type_keyword                                   -> t
  | id:ident                                         -> Ident(id)

set_elem =
  | lo:expr ".." hi:expr                             -> @SetRange(lo, hi)
  | e:expr                                           -> @SetSing(e)

rewrite
  -- ---- 1. Qualified types (SYSTEM.ADDRESS -> IPtr(Unsigned)) & pseudo-module SYSTEM ----
  | ImportAlias(_, "SYSTEM") -> None
  | @QualType("SYSTEM", "ADDRESS") -> IPtr(Unsigned)
  | @QualType(m, id)               -> Qual(m, id)

  -- ---- 2. Module lowering: ORRT (C runtime bridge) vs regular Oberon modules ----
  | @OberonMod("ORRT", _, decls, _) ->
      Module([
        Extern("OR__ORRT__Init", "OR__ORRT__Init",
               [Param("argc", Int(32, Signed), ByVal),
                Param("argv", Ptr(Ptr(Int(8, Unsigned))), ByVal)],
               Void, C, false),
        Extern("__or_strcmp", "strcmp",
               [Param("a", Ptr(Int(8, Unsigned)), ByVal),
                Param("b", Ptr(Int(8, Unsigned)), ByVal)],
               Int(32, Signed), C, false),
        Namespace("ORRT", [], [
          ..@ORRTDecls(decls),
          Func("init", [], Void, Block([]), Internal, Private)
        ])
      ])

  | @OberonMod("ORPir", imps, decls, body) ->
      Module([
        Namespace("ORPir", imps ?? [], [
          Global("__inited", Bool, LitBool(false), false),
          ..@ModDecls(decls),
          Func("init", [], Void,
               Block([
                 If(UnOp(LogNot, Ident("__inited")),
                    Block([
                      Assign(Ident("__inited"), LitBool(true)),
                      ..@ImpInits(imps ?? []),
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
                 ExprStmt(Call(Ident("OR__ORRT__Init"), [Ident("argc"), Ident("argv")])),
                 ExprStmt(Call(Ident("init"), [])),
                 Return(LitInt(0))
               ]),
               C, Export)
        ])
      ])

  | @OberonMod(name, imps, decls, body) ->
      Module([
        Namespace(name, imps ?? [], [
          Global("__inited", Bool, LitBool(false), false),
          ..@ModDecls(decls),
          Func("init", [], Void,
               Block([
                 If(UnOp(LogNot, Ident("__inited")),
                    Block([
                      Assign(Ident("__inited"), LitBool(true)),
                      ..@ImpInits(imps ?? []),
                      body ?? Nop
                    ]),
                    Nop)
               ]),
               Internal, Private)
        ])
      ])

  | @ImpInits([]) -> []
  | @ImpInits([ImportAlias(_, "SYSTEM"), ..rest]) -> @ImpInits(rest)
  | @ImpInits([ImportAlias(_, "ORRT"), ..rest])   -> @ImpInits(rest)
  | @ImpInits([ImportAlias(_, target), ..rest]) ->
      [ ExprStmt(Call(Ident(concat(target, "__init")), [])), ..@ImpInits(rest) ]

  -- ORRT procedure -> C ABI Extern + Slice-unpacking wrapper
  | @ORRTDecls([]) -> []
  | @ORRTDecls([@ProcDecl(pname, ps, ret, _, _, _), ..rest]) ->
      [ Extern(concat("__c_", pname), concat("OR__ORRT__", pname),
               @ORRTParams(ps), @ORRTType(ret), C, false),
        Func(pname, ps, ret,
             Block([@ORRTForward(concat("__c_", pname), ps, ret)]),
             Internal, Private),
        ..@ORRTDecls(rest) ]
  | @ORRTDecls([other, ..rest]) -> [ other, ..@ORRTDecls(rest) ]

  | @ORRTType(IPtr(_)) -> Ptr(Void)
  | @ORRTType(t)       -> t

  | @ORRTParams([]) -> []
  | @ORRTParams([Param(n, Slice(elem), _), ..rest]) ->
      [ Param(concat(n, "_p"), Ptr(elem), ByVal),
        Param(concat(n, "_n"), Int(32, Signed), ByVal),
        ..@ORRTParams(rest) ]
  | @ORRTParams([Param(n, IPtr(_), m), ..rest]) ->
      [ Param(n, Ptr(Void), m), ..@ORRTParams(rest) ]
  | @ORRTParams([Param(n, t, m), ..rest]) -> [ Param(n, t, m), ..@ORRTParams(rest) ]

  | @ORRTArgs([]) -> []
  | @ORRTArgs([Param(n, Slice(_), _), ..rest]) ->
      [ Field(Ident(n), "ptr"),
        Cast(Int(32, Signed), Field(Ident(n), "len")),
        ..@ORRTArgs(rest) ]
  | @ORRTArgs([Param(n, IPtr(_), _), ..rest]) ->
      [ Cast(Ptr(Void), Ident(n)), ..@ORRTArgs(rest) ]
  | @ORRTArgs([Param(n, t, m), ..rest]) ->
      [ Ident(n), ..@ORRTArgs(rest) ]

  | @ORRTForward(cname, ps, Void) ->
      ExprStmt(Call(Ident(cname), @ORRTArgs(ps)))
  | @ORRTForward(cname, ps, IPtr(s)) ->
      Return(Cast(IPtr(s), Call(Ident(cname), @ORRTArgs(ps))))
  | @ORRTForward(cname, ps, _) ->
      Return(Call(Ident(cname), @ORRTArgs(ps)))

  -- Regular module procedure lowering
  | @ModDecls([]) -> []
  | @ModDecls([@ProcDecl(pname, ps, ret, locals, body, ret_st), ..rest]) ->
      [ Func(pname, ps, ret, Block([..@ModDecls(locals), body, ret_st]), Internal, Private),
        ..@ModDecls(rest) ]
  | @ModDecls([other, ..rest]) -> [ other, ..@ModDecls(rest) ]

  | @ProcDecl(pname, ps, ret, locals, body, ret_st) ->
      Func(pname, ps, ret, Block([..@ModDecls(locals), body, ret_st]), Internal, Private)

  -- ---- 3. Declaration & Array / Indexing Helpers ----
  | @FieldGroup([], _) -> []
  | @FieldGroup([name, ..rest], t) ->
      [ FieldDecl(name, t), ..@FieldGroup(rest, t) ]

  | @GlobalGroup([], _) -> []
  | @GlobalGroup([name, ..rest], t) ->
      [ Global(name, t, None, false), ..@GlobalGroup(rest, t) ]

  | @LocalGroup([], _) -> []
  | @LocalGroup([name, ..rest], t) ->
      [ Let(name, t, None), ..@LocalGroup(rest, t) ]

  -- Open arrays (Slice) are passed by descriptor value (ptr + len); other VAR params use ByRef
  | @VarParamGroup([], _) -> []
  | @VarParamGroup([name, ..rest], Slice(elem)) ->
      [ Param(name, Slice(elem), ByVal), ..@VarParamGroup(rest, Slice(elem)) ]
  | @VarParamGroup([name, ..rest], t) ->
      [ Param(name, t, ByRef), ..@VarParamGroup(rest, t) ]

  | @ValParamGroup([], _) -> []
  | @ValParamGroup([name, ..rest], t) ->
      [ Param(name, t, ByVal), ..@ValParamGroup(rest, t) ]

  | @MultiArray([dim], elem) -> Array(elem, dim)
  | @MultiArray([dim, ..rest], elem) -> Array(@MultiArray(rest, elem), dim)

  | @MultiIndex(base, [idx]) -> Index(base, idx)
  | @MultiIndex(base, [idx, ..rest]) -> @MultiIndex(Index(base, idx), rest)

  -- ---- 4. Control Flow ----
  | @WhileElsif(c, b, rest) ->
      While(LitBool(true), If(c, b, rest))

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

  -- ---- 5. Sets & Bit Operations ----
  | @SetLit([]) -> Cast(Int(32, Unsigned), LitInt(0))
  | @SetLit([e]) -> e
  | @SetLit([e, ..rest]) -> BinOp(BitOr, e, @SetLit(rest))

  | @SetSing(e) -> BinOp(Shl, Cast(Int(32, Unsigned), LitInt(1)), Cast(Int(32, Unsigned), e))
  | @SetRange(lo, hi) ->
      BlockExpr([
        Let($a, Int(32, Signed), lo),
        Let($b, Int(32, Signed), hi)
      ],
      Ternary(BinOp(Le, Ident($a), Ident($b)),
              BinOp(BitAnd,
                    BinOp(Shl, Cast(Int(32, Unsigned), LitInt(-1)), Cast(Int(32, Unsigned), Ident($a))),
                    BinOp(ShrU, Cast(Int(32, Unsigned), LitInt(-1)),
                          Cast(Int(32, Unsigned), BinOp(Sub, LitInt(31), Ident($b))))),
              Cast(Int(32, Unsigned), LitInt(0))))

  | @OrIn(x, s) ->
      BlockExpr([
        Let($v, Int(32, Signed), x),
        Let($m, Int(32, Unsigned), s)
      ],
      BinOp(LogAnd,
            BinOp(LogAnd, BinOp(Ge, Ident($v), LitInt(0)), BinOp(Lt, Ident($v), LitInt(32))),
            BinOp(Ne, BinOp(BitAnd, BinOp(ShrU, Ident($m), Cast(Int(32, Unsigned), Ident($v))),
                            Cast(Int(32, Unsigned), LitInt(1))),
                  Cast(Int(32, Unsigned), LitInt(0)))))

  -- ---- 6. Standard Procedures & Functions (Structural) ----
  | @CallOrStmt(Call(Ident("INC"), [x]))    -> Assign(x, BinOp(Add, x, LitInt(1)))
  | @CallOrStmt(Call(Ident("INC"), [x, n])) -> Assign(x, BinOp(Add, x, n))
  | @CallOrStmt(Call(Ident("DEC"), [x]))    -> Assign(x, BinOp(Sub, x, LitInt(1)))
  | @CallOrStmt(Call(Ident("DEC"), [x, n])) -> Assign(x, BinOp(Sub, x, n))
  | @CallOrStmt(Call(Ident("INCL"), [s, n])) ->
      Assign(s, BinOp(BitOr, s, BinOp(Shl, Cast(Int(32, Unsigned), LitInt(1)), Cast(Int(32, Unsigned), n))))
  | @CallOrStmt(Call(Ident("EXCL"), [s, n])) ->
      Assign(s, BinOp(BitAnd, s, UnOp(BitNot, BinOp(Shl, Cast(Int(32, Unsigned), LitInt(1)), Cast(Int(32, Unsigned), n)))))
  | @CallOrStmt(Call(Ident("ASSERT"), [c])) -> Assert(c)
  | @CallOrStmt(Call(Ident("NEW"), [p]))    -> @OrNew(p)
  | @CallOrStmt(e)                          -> ExprStmt(e)

  | Call(Ident("CHR"), [x])    -> Cast(Int(8, Unsigned), x)
  | Call(Ident("ODD"), [x])    -> BinOp(Ne, BinOp(BitAnd, Cast(Int(32, Signed), x), LitInt(1)), LitInt(0))
  | Call(Ident("ABS"), [x])    -> Intrinsic(Abs, [x])
  | Call(Ident("FLT"), [x])    -> Cast(Float(32), x)
  | Call(Ident("FLOOR"), [x])  -> Cast(Int(32, Signed), Intrinsic(Floor, [x]))
  | Call(Ident("LEN"), [x])    -> Cast(Int(32, Signed), Intrinsic(Len, [x]))
  | Call(Ident("LSL"), [x, n]) -> BinOp(Shl, Cast(Int(32, Signed), x), Cast(Int(32, Signed), n))
  | Call(Ident("ASR"), [x, n]) -> BinOp(Shr, Cast(Int(32, Signed), x), Cast(Int(32, Signed), n))
  | Call(Ident("ROR"), [x, n]) -> BinOp(RotR, Cast(Int(32, Signed), x), Cast(Int(32, Signed), n))
  | Call(Field(Ident("SYSTEM"), "ADR"), [x]) -> Cast(IPtr(Unsigned), AddrOf(x))

  -- ---- 7. Phase-2 Type-Guided Rewrites (SET vs INT/REAL, ORD, NEW, SYSTEM.VAL, Type Guards, Strings) ----
  | @OrNew(p) when p : Ptr(E) ->
      Block([
        Assign(p, Cast(Ptr(E), Intrinsic(Alloc, [SizeOf(E)]))),
        ExprStmt(Intrinsic(MemZero, [p, SizeOf(E)]))
      ])

  | Call(Ident("ORD"), [x]) when x : String ->
      Cast(Int(32, Signed), Index(x, LitInt(0)))
  | Call(Ident("ORD"), [x]) when x : _ ->
      Cast(Int(32, Signed), x)

  | Call(Field(Ident("SYSTEM"), "VAL"), [t, x]) when t : Int(32, Signed) and x : Float ->
      BitCast(Int(32, Signed), Cast(Float(32), x))
  | Call(Field(Ident("SYSTEM"), "VAL"), [t, x]) when t : Float(32) and x : Int ->
      BitCast(Float(32), Cast(Int(32, Signed), x))
  | Call(Field(Ident("SYSTEM"), "VAL"), [t, x]) when t : E ->
      Cast(E, x)

  -- Oberon type guard: mod(Module) -> Cast(Module, mod)
  | Call(x, [t]) when t : is_type and t : E ->
      Cast(E, x)

  -- SET vs arithmetic operators
  | @OrNeg(a) when a : Int(32, Unsigned) -> UnOp(BitNot, a)
  | @OrNeg(a) when a : _                 -> UnOp(Neg, a)

  | @OrAdd(a, b) when a : Int(32, Unsigned) -> BinOp(BitOr, a, b)
  | @OrAdd(a, b) when a : _                 -> BinOp(Add, a, b)

  | @OrSub(a, b) when a : Int(32, Unsigned) -> BinOp(BitAnd, a, UnOp(BitNot, b))
  | @OrSub(a, b) when a : _                 -> BinOp(Sub, a, b)

  | @OrMul(a, b) when a : Int(32, Unsigned) -> BinOp(BitAnd, a, b)
  | @OrMul(a, b) when a : _                 -> BinOp(Mul, a, b)

  | @OrRDiv(a, b) when a : Int(32, Unsigned) -> BinOp(BitXor, a, b)
  | @OrRDiv(a, b) when a : _                 -> Cast(Float(32), BinOp(FDiv, a, b))

  -- Euclidean DIV and MOD (constant-safe for ConstDecl via structural LitInt fallback)
  | @OrDiv(LitInt(a), LitInt(b)) -> BinOp(Div, LitInt(a), LitInt(b))
  | @OrMod(LitInt(a), LitInt(b)) -> BinOp(Rem, LitInt(a), LitInt(b))
  | @OrDiv(a, b) when a : _ ->
      BlockExpr([
        Let($x, Int(32, Signed), a),
        Let($y, Int(32, Signed), b),
        Let($q, Int(32, Signed), BinOp(Div, Ident($x), Ident($y))),
        Let($r, Int(32, Signed), BinOp(Rem, Ident($x), Ident($y)))
      ], Ternary(BinOp(Lt, Ident($r), LitInt(0)), BinOp(Sub, Ident($q), LitInt(1)), Ident($q)))
  | @OrMod(a, b) when a : _ ->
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

  -- NUL-terminated CHAR array / open-array string comparisons -> strcmp
  | BinOp(op, a, b) when a : Array(Int(8, Unsigned)) and b : Array(Int(8, Unsigned)) ->
      BinOp(op, Call(Ident("__or_strcmp"), [AddrOf(Index(a, LitInt(0))), AddrOf(Index(b, LitInt(0)))]), LitInt(0))
  | BinOp(op, a, b) when a : Array(Int(8, Unsigned)) and b : String ->
      BinOp(op, Call(Ident("__or_strcmp"), [AddrOf(Index(a, LitInt(0))), b]), LitInt(0))
  | BinOp(op, a, b) when a : String and b : Array(Int(8, Unsigned)) ->
      BinOp(op, Call(Ident("__or_strcmp"), [a, AddrOf(Index(b, LitInt(0)))]), LitInt(0))
  | BinOp(op, a, b) when a : Slice(Int(8, Unsigned)) and b : Slice(Int(8, Unsigned)) ->
      BinOp(op, Call(Ident("__or_strcmp"), [Field(a, "ptr"), Field(b, "ptr")]), LitInt(0))
  | BinOp(op, a, b) when a : Slice(Int(8, Unsigned)) and b : String ->
      BinOp(op, Call(Ident("__or_strcmp"), [Field(a, "ptr"), b]), LitInt(0))
  | BinOp(op, a, b) when a : String and b : Slice(Int(8, Unsigned)) ->
      BinOp(op, Call(Ident("__or_strcmp"), [a, Field(b, "ptr")]), LitInt(0))
  | BinOp(op, a, b) when a : Array(Int(8, Unsigned)) and b : Slice(Int(8, Unsigned)) ->
      BinOp(op, Call(Ident("__or_strcmp"), [AddrOf(Index(a, LitInt(0))), Field(b, "ptr")]), LitInt(0))
  | BinOp(op, a, b) when a : Slice(Int(8, Unsigned)) and b : Array(Int(8, Unsigned)) ->
      BinOp(op, Call(Ident("__or_strcmp"), [Field(a, "ptr"), AddrOf(Index(b, LitInt(0)))]), LitInt(0))
