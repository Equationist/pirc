-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Pure declarative Algol 68RS PML specification -> PIR v1.0.0 HIR.
-- Compiles frontends/a68-pir/src/{rscompiler.a68,a68_front.a68} directly into
-- Stage 1 (zero Stage-0 compiler code, zero prebuilt Algol 68 binaries).

language "algol68rs"

policy
  case_sensitive         = true
  int_overflow           = Wrap
  int_div                = Trap
  shift_oob              = Mask
  default_cc             = Internal
  aggregate_pass         = ByValue
  string_repr            = CStr
  array_base             = Explicit
  implicit_widen         = false
  auto_deref_field       = true
  logical_ops            = StrictBool
  implicit_zero_arg_call = true
  legacy_pascal_builtins = false

lexer
  layout         = Free
  block_comment  = "COMMENT" .. "COMMENT"
  block_comment  = "CO" .. "CO"
  block_comment  = "{" .. "}" nested
  token hex_str  = /16r"[^"]*"/
  token bold_id  = /[A-Z][A-Z0-9_]*/
  ident          = /[a-z][a-z0-9_]*|[A-Z][A-Z0-9_]*/
  int_lit        = /(2|4|8|16)r[0-9A-Fa-f]([0-9A-Fa-f]| [0-9A-Fa-f])*|[0-9]+/
  string_lit     = '"' escape_pascal '"'
  keywords       = "DECS" "PROGRAM" "CONTEXT" "USE" "KEEP" "FINISH"
                   "MODE" "STRUCT" "UNION" "PROC" "OP" "PRIO"
                   "REF" "VECTOR" "FLEX" "HEAP" "LOC"
                   "BEGIN" "END" "IF" "THEN" "ELIF" "ELSE" "FI"
                   "CASE" "IN" "OUSE" "OUT" "ESAC"
                   "FOR" "FROM" "BY" "TO" "WHILE" "DO" "OD" "FORALL"
                   "GOTO" "EXIT" "SKIP" "NIL" "EMPTY" "TRUE" "FALSE"
                   "OF" "AT" "ANDTH" "OREL" "AND" "OR" "NOT"
                   "IS" "ISNT" "ABS" "BIN" "REPR" "UPB" "LWB"
                   "SHL" "SHR" "OVER" "MOD"
                   "PLUSAB" "MINUSAB" "TIMESAB" "OVERAB" "MODAB" "DIVAB"
                   "ALIEN" "BIOP" "VOID" "INT" "BITS" "BOOL" "CHAR" "MODETAG"

types
  | "INT"  -> Int(64, Signed)
  | "BITS" -> Int(64, Unsigned)
  | "BOOL" -> Bool
  | "CHAR" -> Int(8, Unsigned)
  | "VOID" -> Void

operators expr atom = primary
  | 12 postfix : "[" tr:trim_spec "]"         -> @A68Trim(lhs, tr)
               | "[" idx:expr "]"             -> @A68Index(lhs, idx)
               | "(" args:(expr sep+ ",") ")" -> @A68Call(lhs, args)
  | 11 right   : "OF"                         -> @A68Sel(lhs, rhs)
  | 10 prefix  : "NOT"                        -> @A68Not(rhs)
               | "ABS"                        -> @A68Abs(rhs)
               | "BIN"                        -> @A68Bin(rhs)
               | "REPR"                       -> Cast(Int(8, Unsigned), @A68DerefVal(rhs))
               | "UPB"                        -> @A68Upb(rhs)
               | "LWB"                        -> @A68Lwb(rhs)
               | "MODETAG"                    -> Field(rhs, "tag")
               | "-"                          -> UnOp(Neg, @A68DerefVal(rhs))
               | "+"                          -> @A68DerefVal(rhs)
  |  8 left    : "SHL"                        -> BinOp(Shl, @A68DerefVal(lhs), @A68DerefVal(rhs))
               | "SHR"                        -> BinOp(ShrU, @A68DerefVal(lhs), @A68DerefVal(rhs))
  |  7 left    : "*"                          -> BinOp(Mul, @A68DerefVal(lhs), @A68DerefVal(rhs))
               | "OVER"                       -> BinOp(Div, @A68DerefVal(lhs), @A68DerefVal(rhs))
               | "%"                          -> BinOp(Div, @A68DerefVal(lhs), @A68DerefVal(rhs))
               | "MOD"                        -> @A68Mod(@A68DerefVal(lhs), @A68DerefVal(rhs))
               | "%*"                         -> @A68Mod(@A68DerefVal(lhs), @A68DerefVal(rhs))
               | "/"                          -> BinOp(FDiv, @A68DerefVal(lhs), @A68DerefVal(rhs))
  |  6 left    : "+"                          -> BinOp(Add, @A68DerefVal(lhs), @A68DerefVal(rhs))
               | "-"                          -> BinOp(Sub, @A68DerefVal(lhs), @A68DerefVal(rhs))
  |  5 left    : "<="                         -> @A68Le(lhs, rhs)
               | ">="                         -> @A68Ge(lhs, rhs)
               | "<"                          -> @A68Lt(lhs, rhs)
               | ">"                          -> @A68Gt(lhs, rhs)
  |  4 left    : "="                          -> @A68Eq(lhs, rhs)
               | "/="                         -> @A68Ne(lhs, rhs)
               | "IS"                         -> @A68Is(lhs, rhs)
               | "ISNT"                       -> @A68Isnt(lhs, rhs)
  |  3 left    : "ANDTH"                      -> BinOp(LogAnd, @A68DerefVal(lhs), @A68DerefVal(rhs))
               | "AND"                        -> @A68And(lhs, rhs)
  |  2 left    : "OREL"                       -> BinOp(LogOr, @A68DerefVal(lhs), @A68DerefVal(rhs))
               | "OR"                         -> @A68Or(lhs, rhs)
  |  1 right   : ":="                         -> @A68Assign(lhs, rhs)
               | "+:="                        -> @A68PlusAb(lhs, rhs)
               | "-:="                        -> @A68MinusAb(lhs, rhs)
               | "PLUSAB"                     -> @A68PlusAb(lhs, rhs)
               | "MINUSAB"                    -> @A68MinusAb(lhs, rhs)

grammar start = unit_file

unit_file =
  | "DECS" nm:ident "CONTEXT" "VOID" use_clause? ":" items:serial_items "KEEP" keep_list "FINISH" EOF
    -> @DecsModule(nm, items)
  | "PROGRAM" nm:ident "CONTEXT" "VOID" use_clause? "BEGIN" items:serial_items "END" "FINISH" EOF
    -> @ProgModule(nm, items)

use_clause =
  | "USE" (ident sep+ ",") -> None

keep_list =
  | (keep_item sep+ ",") -> None

keep_item =
  | ident "(" (ty sep+ ",") ")" -> None
  | bold_id "(" (ty sep+ ",") ")" -> None
  | ident                       -> None
  | bold_id                     -> None
  | "/="                        -> None

-- =========================================================================
-- Types (Modes)
-- =========================================================================

ty =
  | "REF" "VECTOR" "[" "]" elem:ty
    -> Slice(elem)
  | "REF" "[" "]" elem:ty
    -> @RowTy(elem)
  | "REF" inner:ty
    -> Ptr(inner)
  | "VECTOR" "[" "]" elem:ty
    -> Slice(elem)
  | "VECTOR" "[" sz:expr "]" elem:ty
    -> @SizedVecTy(elem, sz)
  | "[" lo:expr ":" hi:expr "]" elem:ty
    -> @SizedRowTy(elem, lo, hi)
  | "STRUCT" n:int_lit elem:ty
    -> ArrayRange(elem, LitInt(1), LitInt(n))
  | "STRUCT" "(" fs:(struct_field_grp sep+ ",") ")"
    -> StructTy([..fs], false)
  | "UNION" "(" (ty sep+ ",") ")"
    -> Named("__a68_union")
  | "PROC" "(" ps:(ty sep+ ",") ")" ret:ty
    -> FuncTy(ps, ret, Internal)
  | "PROC" ret:ty
    -> FuncTy([], ret, Internal)
  | tk:type_keyword
    -> tk
  | nm:bold_id
    -> Named(nm)

struct_field_grp =
  | t:ty ns:(ident sep+ ",") -> @FieldGroup(t, ns)

-- =========================================================================
-- Serial Clauses & Declarations
-- =========================================================================

serial_items =
  | pre:(serial_item sep+ ";") "EXIT" post:(serial_item sep+ ";") -> [@ExitSplit(pre, post)]
  | items:(serial_item sep+ ";")                                   -> items

serial_item =
  | lbl:ident ":" !("=") rest:serial_item -> @LblItem(lbl, rest)
  | d:decl                                -> d
  | u:expr                                -> @UnitItem(u)

decl =
  | "MODE" ms:(mode_def sep+ ",")
    -> @ModeDecls(ms)
  | "PROC" "(" ps:(ty sep+ ",") ")" ret:ty nm:ident "=" "ALIEN" sym:string_lit
    -> @AlienProc(nm, ps, ret, sym)
  | "PROC" ret:ty nm:ident "=" "ALIEN" sym:string_lit
    -> @AlienProc(nm, [], ret, sym)
  | "PROC" nm:ident "=" "(" ps:(param_grp sep+ ",") ")" ret:ty ":" body:expr
    -> @A68Proc(nm, [..ps], ret, body)
  | "PROC" nm:ident "=" ret:ty ":" body:expr
    -> @A68Proc(nm, [], ret, body)
  | "OP" "(" ps:(ty sep+ ",") ")" ret:ty nm:(bold_id | "MODETAG") "=" "BIOP" code:int_lit
    -> @BiopDecl(nm, ps, ret, code)
  | "OP" "/=" "=" "(" ps:(param_grp sep+ ",") ")" ret:ty ":" body:expr
    -> @A68Proc("__op_cat_ne", [..ps], ret, body)
  | ("HEAP" | "LOC") t:ty ds:(var_item sep+ ",")
    -> @VarDecls(t, ds)
  | t:ty ds:(var_item sep+ ",")
    -> @VarDecls(t, ds)

mode_def =
  | nm:bold_id "=" "STRUCT" "(" fs:(struct_field_grp sep+ ",") ")"
    -> TypeStruct(nm, [..fs], false)
  | nm:bold_id "=" "STRUCT" n:int_lit elem:ty
    -> TypeAlias(nm, ArrayRange(elem, LitInt(1), LitInt(n)))
  | nm:bold_id "=" "UNION" "(" (ty sep+ ",") ")"
    -> TypeAlias(nm, Named("__a68_union"))
  | nm:bold_id "=" t:ty
    -> @ModeAliasOrVec(nm, t)
  | nm:bold_id
    -> TypeStruct(nm, [], false)

param_grp =
  | t:ty ns:(ident sep+ ",") -> @ParamGroup(t, ns)

var_item =
  | nm:ident ":=" init:expr -> @VarInit(nm, init)
  | nm:ident "="  init:expr -> @IdInit(nm, init)
  | nm:ident                -> @VarUninit(nm)

-- =========================================================================
-- Trims / Slices
-- =========================================================================

trim_spec =
  | lo:expr? ":" hi:expr? "AT" at:expr -> @TrimAt(lo, hi, at)
  | lo:expr? ":" hi:expr?              -> @Trim(lo, hi)

-- =========================================================================
-- Primary Expressions & Clauses
-- =========================================================================

primary =
  | "BEGIN" items:serial_items "END"
    -> @SerialClause(items)
  | "IF" cond:serial_items "THEN" th:serial_items elifs:elif_part* el:("ELSE" serial_items)? "FI"
    -> @A68If(cond, th, elifs, el)
  | "CASE" scrut:serial_items "IN" arms:case_arms out:("OUT" serial_items)? "ESAC"
    -> @A68Case(scrut, arms, out)
  | "FORALL" v:ident "IN" seq:expr wh:("WHILE" serial_items)? "DO" body:serial_items "OD"
    -> @A68Forall(v, seq, wh, body)
  | fl:loop_clause
    -> fl
  | "GOTO" lbl:ident
    -> @A68Goto(lbl)
  | "SKIP"
    -> @A68Skip
  | "NIL"
    -> LitNull
  | "EMPTY"
    -> @A68Skip
  | "TRUE"
    -> LitBool(true)
  | "FALSE"
    -> LitBool(false)
  | "HEAP" t:ty
    -> @A68Gen(t)
  | "LOC" t:ty
    -> @A68Gen(t)
  | hs:hex_str_item+
    -> @A68HexStr(hs)
  | n:int_lit
    -> LitInt(n)
  | s:string_lit
    -> LitStr(s)
  | "(" ")"
    -> SliceLit(Int(64, Signed), LitNull, LitInt(0))
  | "(" ps:(param_grp sep+ ",") ")" ret:ty ":" body:expr
    -> BlockExpr([@LowerProc($lam, [..ps], ret, body)], AddrOf(Ident($lam)))
  | "(" cond:serial_items "!" th:serial_items "!" el:serial_items ")"
    -> Ternary(@SerialExpr(cond), @SerialExpr(th), @SerialExpr(el))
  | "(" first:expr "," rest:(expr sep+ ",") ")"
    -> @A68Tuple([first, ..rest])
  | "(" items:serial_items ")"
    -> @SerialClause(items)
  | t:ty "(" first:expr "," rest:(expr sep+ ",") ")"
    -> @A68CastTuple(t, [first, ..rest])
  | t:ty "(" e:expr ")"
    -> @A68Cast(t, e)
  | nm:ident
    -> Ident(nm)

hex_str_item =
  | h:hex_str -> LitStr(h)

elif_part =
  | "ELIF" cond:serial_items "THEN" th:serial_items -> @ElifArm(cond, th)

case_arms =
  | cs:(conf_arm sep+ ",") -> @ConfArms(cs)
  | vs:(expr sep+ ",")     -> @IntArms(vs)

conf_arm =
  | "(" t:ty nm:ident? ")" ":"? body:expr -> @ConfArm(t, nm, body)

loop_clause =
  | f:("FOR" ident)? fr:("FROM" expr)? by:("BY" expr)? to:("TO" expr)? wh:("WHILE" serial_items)? "DO" body:serial_items "OD"
    -> @A68Loop(f, fr, by, to, wh, body)

-- =========================================================================
-- Rewrite Rules
-- =========================================================================

rewrite
  -- -----------------------------------------------------------------------
  -- 1. Top-level DECS & PROGRAM modules
  -- -----------------------------------------------------------------------
  | @DecsModule("rscompiler", items) ->
      Module([
        TypeStruct("__a68_union", [
          FieldDecl("tag", Int(64, Signed)),
          FieldDecl("iv",  Int(64, Signed)),
          FieldDecl("pv",  Ptr(Void))
        ], false),
        TypeStruct("__a68_row_int", [
          FieldDecl("ptr", Ptr(Int(64, Signed))),
          FieldDecl("lwb", Int(64, Signed)),
          FieldDecl("upb", Int(64, Signed))
        ], false),
        TypeStruct("__a68_row_mde", [
          FieldDecl("ptr", Ptr(Named("__a68_union"))),
          FieldDecl("lwb", Int(64, Signed)),
          FieldDecl("upb", Int(64, Signed))
        ], false),
        TypeStruct("__a68_cs_entry", [
          FieldDecl("type",  Int(64, Signed)),
          FieldDecl("value", Int(64, Signed))
        ], false),
        TypeStruct("__a68_row_cs", [
          FieldDecl("ptr", Ptr(Named("__a68_cs_entry"))),
          FieldDecl("lwb", Int(64, Signed)),
          FieldDecl("upb", Int(64, Signed))
        ], false),
        TypeStruct("__a68_nse", [
          FieldDecl("nse", Int(64, Signed))
        ], false),
        Extern("__a68_rt_init_args", "__a68_rt_init_args",
               [Param("argc", Int(32, Signed), ByVal), Param("argv", Ptr(String), ByVal)],
               Void, C, false),
        Extern("__a68_boot_hex", "__a68_boot_hex",
               [Param("parts", Ptr(String), ByVal), Param("n", Int(64, Signed), ByVal)],
               Slice(Int(8, Unsigned)), C, false),
        Extern("__a68_boot_box", "__a68_boot_box",
               [Param("src", Ptr(Void), ByVal), Param("sz", Int(64, Signed), ByVal)],
               Ptr(Void), C, false),
        Extern("__a68_boot_alloc_zero", "__a68_boot_alloc_zero",
               [Param("sz", Int(64, Signed), ByVal)],
               Ptr(Void), C, false),
        Extern("__a68_boot_cstr_to_vec", "__a68_boot_cstr_to_vec",
               [Param("s", String, ByVal)],
               Slice(Int(8, Unsigned)), C, false),
        Extern("__a68_boot_cstr_to_id", "__a68_boot_cstr_to_id",
               [Param("dst", Ptr(Int(8, Unsigned)), ByVal), Param("s", String, ByVal)],
               Void, C, false),
        ..@TopDecls(items)
      ])

  | @ProgModule(_, items) ->
      Module([
        ..@ProgExterns(items),
        ..@ProgTypes(items),
        ..@ProgVars(items),
        ..@ProgProcs(items),
        Func(name="main",
             params=[Param("__argc", Int(32, Signed), ByVal),
                     Param("__argv", Ptr(String), ByVal)],
             ret=Int(32, Signed),
             body=Block([
               ExprStmt(Call(Ident("__a68_rt_init_args"), [Ident("__argc"), Ident("__argv")])),
               ..@ProgMainStmts(items),
               Return(LitInt(0))
             ]),
             cc=C, linkage=Export)
      ])

  -- Extract top-level items from DECS rscompiler
  | @TopDecls([]) -> []
  | @TopDecls([@ModeDecls(ms), ..rest]) -> [..@FilterModeDecls(ms), ..@TopDecls(rest)]
  | @TopDecls([@A68Proc(nm, ps, ret, body), ..rest]) ->
      [@LowerProc(nm, ps, ret, body), ..@TopDecls(rest)]
  | @TopDecls([@VarDecls(t, ds), ..rest]) ->
      [..@TopVars(t, ds), ..@TopDecls(rest)]
  | @TopDecls([@UnitItem(@A68Skip), ..rest]) -> @TopDecls(rest)
  | @TopDecls([@UnitItem(u), ..rest]) ->
      -- Top-level init statements in rscompiler (up1/down1/skip/nil/empty)
      [..@TopInitStmt(u), ..@TopDecls(rest)]

  | @TopInitStmt(@A68Assign(Field(Ident("up1"), "up"), LitBool(true))) -> []
  | @TopInitStmt(@A68Assign(Field(Ident("down1"), "up"), LitBool(false))) -> []
  | @TopInitStmt(@A68Assign(Field(Ident("empty"), "nse"), LitInt(1))) -> []
  | @TopInitStmt(@A68Assign(Field(Ident("skip"), "nse"), LitInt(2))) -> []
  | @TopInitStmt(@A68Assign(Field(Ident("nil"), "nse"), LitInt(3))) -> []
  | @TopInitStmt(_) -> []

  | @TopVars(_, []) -> []
  | @TopVars(t, [@IdInit("up", Ident("up1")), ..rest]) ->
      [Global("up", Named("__a68_union"), None, false), ..@TopVars(t, rest)]
  | @TopVars(t, [@IdInit("down", Ident("down1")), ..rest]) ->
      [Global("down", Named("__a68_union"), None, false), ..@TopVars(t, rest)]
  | @TopVars(t, [@VarInit("up", Ident("up1")), ..rest]) ->
      [Global("up", Named("__a68_union"), None, false), ..@TopVars(t, rest)]
  | @TopVars(t, [@VarInit("down", Ident("down1")), ..rest]) ->
      [Global("down", Named("__a68_union"), None, false), ..@TopVars(t, rest)]
  | @TopVars(Int(64, Signed), [@IdInit(nm, v), ..rest]) ->
      [ConstDecl(nm, Int(64, Signed), v), ..@TopVars(Int(64, Signed), rest)]
  | @TopVars(Int(64, Unsigned), [@IdInit(nm, v), ..rest]) ->
      [ConstDecl(nm, Int(64, Unsigned), v), ..@TopVars(Int(64, Unsigned), rest)]
  | @TopVars(Int(8, Unsigned), [@IdInit(nm, LitStr(s)), ..rest]) ->
      [ConstDecl(nm, Int(8, Unsigned), @CharFromStr(s)), ..@TopVars(Int(8, Unsigned), rest)]
  | @TopVars(@SizedVecTy(elem, _), [@VarUninit(nm), ..rest]) ->
      [Global(nm, Slice(elem), None, false), ..@TopVars(Slice(elem), rest)]
  | @TopVars(t, [@VarInit(nm, init), ..rest]) ->
      [Global(nm, t, @GlobalInit(t, init), false), ..@TopVars(t, rest)]
  | @TopVars(t, [@IdInit(nm, init), ..rest]) ->
      [Global(nm, t, @GlobalInit(t, init), false), ..@TopVars(t, rest)]
  | @TopVars(t, [@VarUninit(nm), ..rest]) ->
      [Global(nm, t, None, false), ..@TopVars(t, rest)]

  | @GlobalInit(Slice(_), _) -> None
  | @GlobalInit(_, LitNull) -> LitNull
  | @GlobalInit(_, LitInt(n)) -> LitInt(n)
  | @GlobalInit(_, UnOp(Neg, LitInt(n))) -> UnOp(Neg, LitInt(n))
  | @GlobalInit(_, LitBool(b)) -> LitBool(b)
  | @GlobalInit(_, _) -> None

  -- Filter forward empty TypeStruct("AMODELIST", []) / TypeStruct("VALUE", [])
  | @FilterModeDecls([]) -> []
  | @FilterModeDecls([TypeStruct(_, [], false), ..rest]) -> @FilterModeDecls(rest)
  | @FilterModeDecls([@ModeAliasOrVec(nm, @SizedVecTy(elem, _)), ..rest]) ->
      [TypeAlias(nm, Slice(elem)), ..@FilterModeDecls(rest)]
  | @FilterModeDecls([@ModeAliasOrVec(nm, t), ..rest]) ->
      [TypeAlias(nm, t), ..@FilterModeDecls(rest)]
  | @FilterModeDecls([m, ..rest]) -> [m, ..@FilterModeDecls(rest)]

  -- Extract sections from PROGRAM a68_pir (chunked by 4 for scale)
  | @ProgExterns([]) -> []
  | @ProgExterns([a, b, c, d, ..rest]) ->
      [..@OneProgExtern(a), ..@OneProgExtern(b), ..@OneProgExtern(c), ..@OneProgExtern(d), ..@ProgExterns(rest)]
  | @ProgExterns([x, ..rest]) -> [..@OneProgExtern(x), ..@ProgExterns(rest)]
  | @OneProgExtern(@AlienProc(nm, ps, ret, sym)) -> [Extern(nm, sym, @AnonParams(ps), ret, C, false)]
  | @OneProgExtern(_) -> []

  | @ProgTypes([]) -> []
  | @ProgTypes([a, b, c, d, ..rest]) ->
      [..@OneProgType(a), ..@OneProgType(b), ..@OneProgType(c), ..@OneProgType(d), ..@ProgTypes(rest)]
  | @ProgTypes([x, ..rest]) -> [..@OneProgType(x), ..@ProgTypes(rest)]
  | @OneProgType(@ModeDecls(ms)) -> @FilterModeDecls(ms)
  | @OneProgType(_) -> []

  | @ProgVars([]) -> []
  | @ProgVars([a, b, c, d, ..rest]) ->
      [..@OneProgVar(a), ..@OneProgVar(b), ..@OneProgVar(c), ..@OneProgVar(d), ..@ProgVars(rest)]
  | @ProgVars([x, ..rest]) -> [..@OneProgVar(x), ..@ProgVars(rest)]
  | @OneProgVar(@VarDecls(t, ds)) -> @TopVars(t, ds)
  | @OneProgVar(_) -> []

  | @ProgProcs([]) -> []
  | @ProgProcs([a, b, c, d, ..rest]) ->
      [..@OneProgProc(a), ..@OneProgProc(b), ..@OneProgProc(c), ..@OneProgProc(d), ..@ProgProcs(rest)]
  | @ProgProcs([x, ..rest]) -> [..@OneProgProc(x), ..@ProgProcs(rest)]
  | @OneProgProc(@A68Proc(nm, ps, ret, body)) -> [@LowerProc(nm, ps, ret, body)]
  | @OneProgProc(_) -> []

  | @ProgMainStmts([]) -> []
  | @ProgMainStmts([a, b, c, d, ..rest]) ->
      [..@OneProgMain(a), ..@OneProgMain(b), ..@OneProgMain(c), ..@OneProgMain(d), ..@ProgMainStmts(rest)]
  | @ProgMainStmts([x, ..rest]) -> [..@OneProgMain(x), ..@ProgMainStmts(rest)]
  | @OneProgMain(@AlienProc(_, _, _, _)) -> []
  | @OneProgMain(@ModeDecls(_)) -> []
  | @OneProgMain(@A68Proc(_, _, _, _)) -> []
  | @OneProgMain(@VarDecls(Int(64, Signed), [@IdInit(_, _)])) -> []
  | @OneProgMain(@VarDecls(Int(64, Unsigned), [@IdInit(_, _)])) -> []
  | @OneProgMain(@VarDecls(t, ds)) -> @ProgVarInits(t, ds)
  | @OneProgMain(x) -> @LowerStmtItem(x)

  | @ProgVarInits(_, []) -> []
  | @ProgVarInits(Int(64, Signed), [@IdInit(_, _), ..rest]) -> @ProgVarInits(Int(64, Signed), rest)
  | @ProgVarInits(Int(64, Unsigned), [@IdInit(_, _), ..rest]) -> @ProgVarInits(Int(64, Unsigned), rest)
  | @ProgVarInits(@SizedVecTy(elem, sz), [@VarUninit(nm), ..rest]) ->
      [Assign(Ident(nm), @AllocVec(elem, sz)), ..@ProgVarInits(@SizedVecTy(elem, sz), rest)]
  | @ProgVarInits(@SizedVecTy(elem, sz), [@VarInit(nm, init), ..rest]) ->
      [Assign(Ident(nm), @AllocVecInit(elem, sz, init)), ..@ProgVarInits(@SizedVecTy(elem, sz), rest)]
  | @ProgVarInits(t, [@VarInit(nm, init), ..rest]) ->
      [Assign(Ident(nm), @CoerceTo(t, init)), ..@ProgVarInits(t, rest)]
  | @ProgVarInits(t, [@IdInit(nm, init), ..rest]) ->
      [Assign(Ident(nm), @CoerceTo(t, init)), ..@ProgVarInits(t, rest)]
  | @ProgVarInits(t, [@VarUninit(_), ..rest]) -> @ProgVarInits(t, rest)

  | @AnonParams([]) -> []
  | @AnonParams([t, ..rest]) -> [Param($p, t, ByVal), ..@AnonParams(rest)]

  -- -----------------------------------------------------------------------
  -- 2. Mode helpers (Struct fields, Params, Row types, BIOP)
  -- -----------------------------------------------------------------------
  | @FieldGroup(_, []) -> []
  | @FieldGroup(t, [n, ..rest]) -> [FieldDecl(n, t), ..@FieldGroup(t, rest)]

  | @ParamGroup(_, []) -> []
  | @ParamGroup(t, [n, ..rest]) -> [Param(n, t, ByVal), ..@ParamGroup(t, rest)]

  | @RowTy(Int(64, Signed))       -> Named("__a68_row_int")
  | @RowTy(Named("MDE"))          -> Named("__a68_row_mde")
  | @RowTy(Named("__a68_union"))  -> Named("__a68_row_mde")
  | @RowTy(StructTy(_, false))    -> Named("__a68_row_cs")
  | @RowTy(Named("__a68_cs_entry")) -> Named("__a68_row_cs")

  | StructTy([FieldDecl("nse", Int(64, Signed))], false) -> Named("__a68_nse")
  | StructTy([FieldDecl("type", Int(64, Signed)), FieldDecl("value", Int(64, Signed))], false)
      -> Named("__a68_cs_entry")

  | @BiopDecl(_, _, _, _) -> Nop

  -- -----------------------------------------------------------------------
  -- 3. Procedure Lowering (including compile init & non-local GOTO Try)
  -- -----------------------------------------------------------------------
  | @LowerProc("compile", ps, ret, @SerialClause(items)) ->
      Func(name="compile", params=ps, ret=ret,
           body=Block([
             ..@HoistTryDecls(items),
             Try(Block([
               Assign(Field(Ident("up1"), "up"), LitBool(true)),
               Assign(Field(Ident("down1"), "up"), LitBool(false)),
               Assign(Ident("up"), @UniteBox(LitInt(23), Ident("up1"))),
               Assign(Ident("down"), @UniteBox(LitInt(23), Ident("down1"))),
               Assign(Field(Ident("xwass"), "w"), LitInt(1)),
               Assign(Field(Ident("xwandth"), "w"), LitInt(2)),
               Assign(Field(Ident("xworel"), "w"), LitInt(3)),
               Assign(Field(Ident("xwindex"), "w"), LitInt(4)),
               Assign(Field(Ident("xwplusabetc"), "w"), LitInt(5)),
               Assign(Field(Ident("xwforall"), "w"), LitInt(6)),
               Assign(Field(Ident("xwloop"), "w"), LitInt(7)),
               Assign(Field(Ident("empty"), "nse"), LitInt(1)),
               Assign(Field(Ident("skip"), "nse"), LitInt(2)),
               Assign(Field(Ident("nil"), "nse"), LitInt(3)),
               Assign(Field(Ident("opervoid"), "fn"), LitInt(19)),
               Assign(Field(Ident("opervoid"), "m"), LitInt(5)),
               Assign(Field(Ident("opervoid"), "param"), LitInt(0)),
               Assign(Field(Ident("controlsemi"), "fn"), LitInt(25)),
               Assign(Field(Ident("controlsemi"), "m"), LitInt(0)),
               Assign(Field(Ident("controlsemi"), "props"), Cast(Int(64, Unsigned), LitInt(256))),
               Assign(Field(Ident("controlsemi"), "param"), LitInt(0)),
               ..@HoistTryExecRet(ret, items)
             ]), "__a68_exn",
             Switch(Cast(Int(64, Signed), Ident("__a68_exn")), [
               CaseArm([CaseVal(LitInt(1001))], Goto("endcompile")),
               CaseArm([CaseVal(LitInt(1002))], Goto("endcompile2"))
             ], Throw(Ident("__a68_exn"))))
           ]),
           cc=Internal, linkage=Private)

  | @LowerProc("faultp", ps, ret, @SerialClause(items)) ->
      Func(name="faultp", params=ps, ret=ret,
           body=Block([
             ..@HoistTryDecls(items),
             Try(Block([..@HoistTryExecRet(ret, items)]), "__a68_exn",
             Switch(Cast(Int(64, Signed), Ident("__a68_exn")), [
               CaseArm([CaseVal(LitInt(1003))], Goto("endf"))
             ], Throw(Ident("__a68_exn"))))
           ]),
           cc=Internal, linkage=Private)

  | @LowerProc("equality", ps, ret, @SerialClause(items)) ->
      Func(name="equality", params=ps, ret=ret,
           body=Block([
             ..@HoistTryDecls(items),
             Try(Block([..@HoistTryExecRet(ret, items)]), "__a68_exn",
             Switch(Cast(Int(64, Signed), Ident("__a68_exn")), [
               CaseArm([CaseVal(LitInt(1004))], Goto("exit"))
             ], Throw(Ident("__a68_exn"))))
           ]),
           cc=Internal, linkage=Private)

  | @LowerProc("range", ps, ret, @SerialClause(items)) ->
      Func(name="range", params=ps, ret=ret,
           body=Block([
             ..@HoistTryDecls(items),
             Try(Block([..@HoistTryExecRet(ret, items)]), "__a68_exn",
             Switch(Cast(Int(64, Signed), Ident("__a68_exn")), [
               CaseArm([CaseVal(LitInt(1005))], Goto("exitsc")),
               CaseArm([CaseVal(LitInt(1007))], Goto("scstart"))
             ], Throw(Ident("__a68_exn"))))
           ]),
           cc=Internal, linkage=Private)

  | @LowerProc("checkinsert", ps, ret, @SerialClause(items)) ->
      Func(name="checkinsert", params=ps, ret=ret,
           body=Block([
             ..@HoistTryDecls(items),
             Try(Block([..@HoistTryExecRet(ret, items)]), "__a68_exn",
             Switch(Cast(Int(64, Signed), Ident("__a68_exn")), [
               CaseArm([CaseVal(LitInt(1004))], Goto("exit"))
             ], Throw(Ident("__a68_exn"))))
           ]),
           cc=Internal, linkage=Private)

  | @LowerProc("reader", ps, ret, @SerialClause(items)) ->
      Func(name="reader", params=ps, ret=ret,
           body=Block([
             ..@HoistTryDecls(items),
             Try(Block([..@HoistTryExecRet(ret, items)]), "__a68_exn",
             Switch(Cast(Int(64, Signed), Ident("__a68_exn")), [
               CaseArm([CaseVal(LitInt(1004))], Goto("exit"))
             ], Throw(Ident("__a68_exn"))))
           ]),
           cc=Internal, linkage=Private)

  | @LowerProc("informat", ps, ret, @SerialClause(items)) ->
      Func(name="informat", params=ps, ret=ret,
           body=Block([
             ..@HoistTryDecls(items),
             Try(Block([..@HoistTryExecRet(ret, items)]), "__a68_exn",
             Switch(Cast(Int(64, Signed), Ident("__a68_exn")), [
               CaseArm([CaseVal(LitInt(1004))], Goto("exit"))
             ], Throw(Ident("__a68_exn"))))
           ]),
           cc=Internal, linkage=Private)

  -- Hoist direct declarations (VarDecls, A68Proc, ModeDecls) out of Try so
  -- pirboot's boot_hoist_nested captures all locals into the display frame!
  | @HoistTryDecls([]) -> []
  | @HoistTryDecls([@ExitSplit(pre, post)]) ->
      [..@HoistTryDecls(pre), ..@HoistTryDecls(post)]
  | @HoistTryDecls([a, b, c, d, ..rest]) ->
      [..@OneTryDecl(a), ..@OneTryDecl(b), ..@OneTryDecl(c), ..@OneTryDecl(d), ..@HoistTryDecls(rest)]
  | @HoistTryDecls([x, ..rest]) -> [..@OneTryDecl(x), ..@HoistTryDecls(rest)]

  | @OneTryDecl(@LblItem(_, rest))         -> @OneTryDecl(rest)
  | @OneTryDecl(@VarDecls(t, ds))          -> @LocalVarDeclsOnly(t, ds)
  | @OneTryDecl(@A68Proc(nm, ps, r, b))    -> [@LowerProc(nm, ps, r, b)]
  | @OneTryDecl(@ModeDecls(ms))            -> @FilterModeDecls(ms)
  | @OneTryDecl(@BiopDecl(_, _, _, _))     -> []
  | @OneTryDecl(_)                         -> []

  | @LocalVarDeclsOnly(_, []) -> []
  | @LocalVarDeclsOnly(@SizedVecTy(elem, _), [@VarUninit(nm), ..rest]) ->
      [Let(nm, Slice(elem), None), ..@LocalVarDeclsOnly(@SizedVecTy(elem, None), rest)]
  | @LocalVarDeclsOnly(@SizedVecTy(elem, _), [@VarInit(nm, _), ..rest]) ->
      [Let(nm, Slice(elem), None), ..@LocalVarDeclsOnly(@SizedVecTy(elem, None), rest)]
  | @LocalVarDeclsOnly(@SizedVecTy(elem, _), [@IdInit(nm, _), ..rest]) ->
      [Let(nm, Slice(elem), None), ..@LocalVarDeclsOnly(@SizedVecTy(elem, None), rest)]
  | @LocalVarDeclsOnly(@SizedRowTy(Int(64, Signed), _, _), [@VarUninit(nm), ..rest]) ->
      [Let(nm, Named("__a68_row_int"), None), ..@LocalVarDeclsOnly(@SizedRowTy(Int(64, Signed), None, None), rest)]
  | @LocalVarDeclsOnly(t, [@VarInit(nm, _), ..rest]) ->
      [Let(nm, t, None), ..@LocalVarDeclsOnly(t, rest)]
  | @LocalVarDeclsOnly(t, [@IdInit(nm, _), ..rest]) ->
      [Let(nm, t, None), ..@LocalVarDeclsOnly(t, rest)]
  | @LocalVarDeclsOnly(t, [@VarUninit(nm), ..rest]) ->
      [Let(nm, t, None), ..@LocalVarDeclsOnly(t, rest)]

  | @HoistTryExecRet(Void, [@ExitSplit(pre, post)]) ->
      [..@HoistTryExec(pre), Goto($void_exit), ..@HoistTryExec(post), Label($void_exit)]
  | @HoistTryExecRet(Void, items) -> @HoistTryExec(items)
  | @HoistTryExecRet(ret, [@ExitSplit(pre, post)]) ->
      [..@HoistTryExecRet(ret, pre), ..@HoistTryExecRet(ret, post)]
  | @HoistTryExecRet(_, []) -> []
  | @HoistTryExecRet(ret, [@UnitItem(last)]) ->
      [Return(@CoerceTo(ret, last))]
  | @HoistTryExecRet(ret, [@LblItem(lbl, rest)]) ->
      [Label(lbl), ..@HoistTryExecRet(ret, [rest])]
  | @HoistTryExecRet(ret, [a, b, c, d, e, ..rest]) ->
      [..@OneTryExec(a), ..@OneTryExec(b), ..@OneTryExec(c), ..@OneTryExec(d),
       ..@HoistTryExecRet(ret, [e, ..rest])]
  | @HoistTryExecRet(ret, [first, ..rest]) ->
      [..@OneTryExec(first), ..@HoistTryExecRet(ret, rest)]

  | @HoistTryExec([]) -> []
  | @HoistTryExec([a, b, c, d, ..rest]) ->
      [..@OneTryExec(a), ..@OneTryExec(b), ..@OneTryExec(c), ..@OneTryExec(d), ..@HoistTryExec(rest)]
  | @HoistTryExec([x, ..rest]) -> [..@OneTryExec(x), ..@HoistTryExec(rest)]

  | @OneTryExec(@LblItem(lbl, rest))     -> [Label(lbl), ..@OneTryExec(rest)]
  | @OneTryExec(@VarDecls(t, ds))        -> @LocalVarInitsOnly(t, ds)
  | @OneTryExec(@A68Proc(_, _, _, _))    -> []
  | @OneTryExec(@ModeDecls(_))           -> []
  | @OneTryExec(@BiopDecl(_, _, _, _))   -> []
  | @OneTryExec(@UnitItem(u))            -> [@ExprAsStmt(u)]

  | @LocalVarInitsOnly(_, []) -> []
  | @LocalVarInitsOnly(@SizedVecTy(elem, sz), [@VarUninit(nm), ..rest]) ->
      [Assign(Ident(nm), @AllocVec(elem, sz)), ..@LocalVarInitsOnly(@SizedVecTy(elem, sz), rest)]
  | @LocalVarInitsOnly(@SizedVecTy(elem, sz), [@VarInit(nm, init), ..rest]) ->
      [Assign(Ident(nm), @AllocVecInit(elem, sz, init)), ..@LocalVarInitsOnly(@SizedVecTy(elem, sz), rest)]
  | @LocalVarInitsOnly(@SizedVecTy(elem, sz), [@IdInit(nm, init), ..rest]) ->
      [Assign(Ident(nm), @AllocVecInit(elem, sz, init)), ..@LocalVarInitsOnly(@SizedVecTy(elem, sz), rest)]
  | @LocalVarInitsOnly(@SizedRowTy(Int(64, Signed), lo, hi), [@VarUninit(nm), ..rest]) ->
      [Assign(Ident(nm), @AllocRowInt(lo, hi)), ..@LocalVarInitsOnly(@SizedRowTy(Int(64, Signed), lo, hi), rest)]
  | @LocalVarInitsOnly(t, [@VarInit(nm, init), ..rest]) ->
      [Assign(Ident(nm), @CoerceTo(t, init)), ..@LocalVarInitsOnly(t, rest)]
  | @LocalVarInitsOnly(t, [@IdInit(nm, init), ..rest]) ->
      [Assign(Ident(nm), @CoerceTo(t, init)), ..@LocalVarInitsOnly(t, rest)]
  | @LocalVarInitsOnly(t, [@VarUninit(nm), ..rest]) ->
      @LocalVarInitsOnly(t, rest)

  | @LowerProc(nm, ps, ret, body) ->
      Func(name=nm, params=ps, ret=ret,
           body=@ProcBody(ret, body),
           cc=Internal, linkage=Private)

  | @ProcBody(Void, @SerialClause(items)) ->
      Block([..@LowerStmts(items)])
  | @ProcBody(Void, e) ->
      Block([@ExprAsStmt(e)])
  | @ProcBody(ret, @SerialClause(items)) ->
      @LowerReturnSerial(ret, items)
  | @ProcBody(ret, e) ->
      Block([Return(@CoerceTo(ret, e))])

  -- Non-local GOTO targets
  | @A68Goto("endcompile")  -> Throw(LitInt(1001))
  | @A68Goto("endcompile2") -> Throw(LitInt(1002))
  | @A68Goto("endf")        -> Throw(LitInt(1003))
  | @A68Goto("exit")        -> Throw(LitInt(1004))
  | @A68Goto("exitsc")      -> Throw(LitInt(1005))
  | @A68Goto("scstart")     -> Throw(LitInt(1007))
  | @A68Goto(lbl)           -> Goto(lbl)

  -- -----------------------------------------------------------------------
  -- 4. Serial Clauses (Statements, Value Expressions, EXIT Completers)
  -- -----------------------------------------------------------------------
  -- Serial clause in expression position (single unit vs multi-statement)
  | @SerialClause([@UnitItem(u)]) -> u
  | @SerialClause([@ExitSplit(pre, post)]) -> @SerialExpr([@ExitSplit(pre, post)])
  | @SerialClause(items) -> @SerialExpr(items)

  | @SerialExpr([@ExitSplit(pre, [..pinit, @LblItem(lbl, @UnitItem(last))])]) ->
      BlockExpr([
        Let($res, Infer, @SerialExpr(pre)),
        Goto($exit_end),
        ..@LowerStmts(pinit),
        Label(lbl),
        Assign(Ident($res), last),
        Label($exit_end)
      ], Ident($res))
  | @SerialExpr([@ExitSplit(pre, [..pinit, @UnitItem(last)])]) ->
      BlockExpr([
        Let($res, Infer, @SerialExpr(pre)),
        Goto($exit_end),
        ..@LowerStmts(pinit),
        Assign(Ident($res), last),
        Label($exit_end)
      ], Ident($res))
  | @SerialExpr([@UnitItem(u)]) -> u
  | @SerialExpr([..init, @UnitItem(last)]) ->
      BlockExpr([..@LowerStmts(init)], last)
  | @SerialExpr([..init, @LblItem(lbl, @UnitItem(last))]) ->
      BlockExpr([..@LowerStmts(init), Label(lbl)], last)
  | @SerialExpr(items) ->
      BlockExpr([..@LowerStmts(items)], LitInt(0))

  -- Return-position serial clause (handles EXIT cleanly with explicit Return)
  | @LowerReturnSerial(ret, [@ExitSplit(pre, post)]) ->
      Block([
        ..@LowerReturnStmts(ret, pre),
        ..@LowerReturnStmts(ret, post)
      ])
  | @LowerReturnSerial(ret, items) ->
      Block([..@LowerReturnStmts(ret, items)])

  | @LowerReturnStmts(_, []) -> []
  | @LowerReturnStmts(ret, [@UnitItem(last)]) ->
      [Return(@CoerceTo(ret, last))]
  | @LowerReturnStmts(ret, [@LblItem(lbl, rest)]) ->
      [Label(lbl), ..@LowerReturnStmts(ret, [rest])]
  | @LowerReturnStmts(ret, [a, b, c, d, e, ..rest]) ->
      [..@LowerStmtItem(a), ..@LowerStmtItem(b), ..@LowerStmtItem(c), ..@LowerStmtItem(d),
       ..@LowerReturnStmts(ret, [e, ..rest])]
  | @LowerReturnStmts(ret, [first, ..rest]) ->
      [..@LowerStmtItem(first), ..@LowerReturnStmts(ret, rest)]

  -- Statement list lowering (void context)
  | @LowerStmts([]) -> []
  | @LowerStmts([@ExitSplit(pre, post)]) ->
      [..@LowerStmts(pre), Goto($void_exit), ..@LowerStmts(post), Label($void_exit)]
  | @LowerStmts([a, b, c, d, ..rest]) ->
      [..@LowerStmtItem(a), ..@LowerStmtItem(b), ..@LowerStmtItem(c), ..@LowerStmtItem(d),
       ..@LowerStmts(rest)]
  | @LowerStmts([x, ..rest]) ->
      [..@LowerStmtItem(x), ..@LowerStmts(rest)]

  | @LowerStmtItem(@LblItem(lbl, rest)) -> [Label(lbl), ..@LowerStmtItem(rest)]
  | @LowerStmtItem(@ModeDecls(ms))      -> @FilterModeDecls(ms)
  | @LowerStmtItem(@A68Proc(nm, ps, ret, body)) -> [@LowerProc(nm, ps, ret, body)]
  | @LowerStmtItem(@BiopDecl(_, _, _, _)) -> []
  | @LowerStmtItem(@VarDecls(t, ds))    -> @LocalVars(t, ds)
  | @LowerStmtItem(@UnitItem(u))        -> [@ExprAsStmt(u)]

  | @InitList([]) -> []
  | @InitList([_]) -> []
  | @InitList([x, ..rest]) -> [x, ..@InitList(rest)]

  | @LastExpr([@UnitItem(u)]) -> u
  | @LastExpr([@LblItem(_, rest)]) -> @LastExpr([rest])
  | @LastExpr([_, ..rest]) -> @LastExpr(rest)

  -- Local variable declarations
  | @LocalVars(_, []) -> []
  | @LocalVars(@SizedVecTy(elem, sz), [@VarUninit(nm), ..rest]) ->
      [Let(nm, Slice(elem), @AllocVec(elem, sz)),
       ..@LocalVars(@SizedVecTy(elem, sz), rest)]
  | @LocalVars(@SizedVecTy(elem, sz), [@VarInit(nm, init), ..rest]) ->
      [Let(nm, Slice(elem), @AllocVecInit(elem, sz, init)),
       ..@LocalVars(@SizedVecTy(elem, sz), rest)]
  | @LocalVars(@SizedVecTy(elem, sz), [@IdInit(nm, init), ..rest]) ->
      [Let(nm, Slice(elem), @AllocVecInit(elem, sz, init)),
       ..@LocalVars(@SizedVecTy(elem, sz), rest)]
  | @LocalVars(@SizedRowTy(Int(64, Signed), lo, hi), [@VarUninit(nm), ..rest]) ->
      [Let(nm, Named("__a68_row_int"), @AllocRowInt(lo, hi)),
       ..@LocalVars(@SizedRowTy(Int(64, Signed), lo, hi), rest)]
  | @LocalVars(@SizedRowTy(Named("__a68_cs_entry"), lo, hi), [@VarUninit(nm), ..rest]) ->
      [Let(nm, Named("__a68_row_cs"), @AllocRowCs(lo, hi)),
       ..@LocalVars(@SizedRowTy(Named("__a68_cs_entry"), lo, hi), rest)]
  | @LocalVars(@SizedRowTy(StructTy(_, false), lo, hi), [@VarUninit(nm), ..rest]) ->
      [Let(nm, Named("__a68_row_cs"), @AllocRowCs(lo, hi)),
       ..@LocalVars(@SizedRowTy(Named("__a68_cs_entry"), lo, hi), rest)]
  | @LocalVars(Ptr(Ptr(t)), [@IdInit(nm, @A68Assign(@A68Gen(Ptr(_)), init)), ..rest]) ->
      [Let(nm, Ptr(t), @CoerceTo(Ptr(t), init)), ..@LocalVars(Ptr(Ptr(t)), rest)]
  | @LocalVars(t, [@VarInit(nm, init), ..rest]) ->
      [Let(nm, t, @CoerceTo(t, init)), ..@LocalVars(t, rest)]
  | @LocalVars(t, [@IdInit(nm, init), ..rest]) ->
      [Let(nm, t, @CoerceTo(t, init)), ..@LocalVars(t, rest)]
  | @LocalVars(t, [@VarUninit(nm), ..rest]) ->
      [Let(nm, t, @DefaultInit(t)), ..@LocalVars(t, rest)]

  | @DefaultInit(Named("MODEMEM")) -> @AllocVec(Ptr(Int(64, Signed)), BinOp(Add, Ident("nomem"), LitInt(10)))
  | @DefaultInit(Named("IDMEM"))   -> @AllocVec(Ptr(Named("IDDEC")), BinOp(Add, Ident("noids"), LitInt(10)))
  | @DefaultInit(_)                -> None

  -- Dynamic vector / row allocation helpers
  | @AllocVec(elem, sz) ->
      BlockExpr([
        Let($n, Int(64, Signed), @A68DerefVal(sz)),
        Let($p, Ptr(elem), Cast(Ptr(elem), Call(Ident("__a68_boot_alloc_zero"),
                                                [BinOp(Mul, Ident($n), SizeOf(elem))])))
      ], SliceLit(elem, Ident($p), Ident($n)))

  | @AllocVecInit(elem, sz, init) ->
      BlockExpr([
        Let($v, Slice(elem), @AllocVec(elem, sz)),
        Let($src, Slice(elem), @CoerceTo(Slice(elem), init)),
        ExprStmt(Intrinsic(MemCopy, [Field(Ident($v), "ptr"), Field(Ident($src), "ptr"),
                                     BinOp(Mul, Field(Ident($v), "len"), SizeOf(elem))]))
      ], Ident($v))

  | @AllocRowInt(lo, hi) ->
      BlockExpr([
        Let($lo, Int(64, Signed), @A68DerefVal(lo)),
        Let($hi, Int(64, Signed), @A68DerefVal(hi)),
        Let($n,  Int(64, Signed), BinOp(Add, BinOp(Sub, Ident($hi), Ident($lo)), LitInt(1))),
        Let($p,  Ptr(Int(64, Signed)), Cast(Ptr(Int(64, Signed)),
                 Call(Ident("__a68_boot_alloc_zero"), [BinOp(Mul, Ident($n), SizeOf(Int(64, Signed)))])))
      ], StructLit(Named("__a68_row_int"), [
           FieldInit("ptr", Ident($p)),
           FieldInit("lwb", Ident($lo)),
           FieldInit("upb", Ident($hi))
         ]))

  | @AllocRowCs(lo, hi) ->
      BlockExpr([
        Let($lo, Int(64, Signed), @A68DerefVal(lo)),
        Let($hi, Int(64, Signed), @A68DerefVal(hi)),
        Let($n,  Int(64, Signed), BinOp(Add, BinOp(Sub, Ident($hi), Ident($lo)), LitInt(1))),
        Let($p,  Ptr(Named("__a68_cs_entry")), Cast(Ptr(Named("__a68_cs_entry")),
                 Call(Ident("__a68_boot_alloc_zero"), [BinOp(Mul, Ident($n), SizeOf(Named("__a68_cs_entry")))])))
      ], StructLit(Named("__a68_row_cs"), [
           FieldInit("ptr", Ident($p)),
           FieldInit("lwb", Ident($lo)),
           FieldInit("upb", Ident($hi))
         ]))

  -- -----------------------------------------------------------------------
  -- 5. Control Flow: IF, CASE (Integer & Conformity), LOOP, FORALL
  -- -----------------------------------------------------------------------
  -- Preserve slice/trim assignment in Phase 1 before Phase 2 rewrites @A68Trim!
  | @A68AssignStmt(@A68Trim(base, tr), rhs) -> @A68TrimAssign(base, tr, rhs)
  | @A68Assign(@A68Trim(base, tr), rhs)     -> @A68TrimAssignExpr(base, tr, rhs)

  -- Statement-position IF / CASE / LOOP / FORALL / GOTO / SKIP / ASSIGN
  | @ExprAsStmt(@A68Skip) -> Nop
  | @ExprAsStmt(@A68Goto(l)) -> @A68Goto(l)
  | @ExprAsStmt(Throw(e)) -> Throw(e)
  | @ExprAsStmt(Goto(l))  -> Goto(l)
  | @ExprAsStmt(@A68If(c, th, elifs, el)) -> @A68IfStmt(c, th, elifs, el)
  | @ExprAsStmt(@A68Case(s, @IntArms(vs), out)) -> @A68IntCaseStmt(s, vs, out)
  | @ExprAsStmt(@A68Case(s, @ConfArms(cs), out)) -> @A68ConfCaseStmt(s, cs, out)
  | @ExprAsStmt(@A68Loop(f, fr, by, to, wh, body)) -> @LowerLoop(f, fr, by, to, wh, body)
  | @ExprAsStmt(@A68Forall(v, seq, wh, body)) -> @LowerForall(v, seq, wh, body)
  | @ExprAsStmt(@SerialClause(items)) -> Block([..@LowerStmts(items)])
  | @ExprAsStmt(@A68Assign(lhs, rhs)) -> @A68AssignStmt(lhs, rhs)
  | @ExprAsStmt(@A68PlusAb(lhs, rhs)) -> @A68PlusAbStmt(lhs, rhs)
  | @ExprAsStmt(@A68MinusAb(lhs, rhs)) -> @A68MinusAbStmt(lhs, rhs)
  | @ExprAsStmt(e) -> ExprStmt(e)

  -- IF statement (Algol 68 enquiry clause declarations stay in scope across THEN/ELIF/ELSE!)
  | @A68IfStmt([..init, @UnitItem(last)], th, elifs, el) when init != [] ->
      Block([..@LowerStmts(init), @A68IfStmt([@UnitItem(last)], th, elifs, el)])
  | @A68IfStmt([@LblItem(lbl, rest)], th, elifs, el) ->
      Block([Label(lbl), @A68IfStmt([rest], th, elifs, el)])
  | @A68IfStmt([@UnitItem(c)], th, [], None) ->
      If(@A68DerefVal(c), Block([..@LowerStmts(th)]), Nop)
  | @A68IfStmt([@UnitItem(c)], th, [], el) ->
      If(@A68DerefVal(c), Block([..@LowerStmts(th)]), Block([..@LowerStmts(el)]))
  | @A68IfStmt([@UnitItem(c)], th, [@ElifArm(ec, eth), ..rest], el) ->
      If(@A68DerefVal(c), Block([..@LowerStmts(th)]), @A68IfStmt(ec, eth, rest, el))

  -- IF expression (value-yielding, preserving enquiry clause scope)
  | @A68If([..init, @UnitItem(last)], th, elifs, el) when init != [] ->
      BlockExpr([..@LowerStmts(init)], @A68If([@UnitItem(last)], th, elifs, el))
  | @A68If([@LblItem(lbl, rest)], th, elifs, el) ->
      BlockExpr([Label(lbl)], @A68If([rest], th, elifs, el))
  | @A68If([@UnitItem(c)], th, [], None) ->
      BlockExpr([If(@A68DerefVal(c), Block([..@LowerStmts(th)]), Nop)], LitInt(0))
  | @A68If([@UnitItem(c)], th, [], el) ->
      Ternary(@A68DerefVal(c), @SerialExpr(th), @SerialExpr(el))
  | @A68If([@UnitItem(c)], th, [@ElifArm(ec, eth), ..rest], el) ->
      Ternary(@A68DerefVal(c), @SerialExpr(th), @A68If(ec, eth, rest, el))

  -- Integer CASE statement (1-based arms, chunked by 8 for unlimited arity)
  | @A68IntCaseStmt([..init, @UnitItem(last)], vs, out) when init != [] ->
      Block([..@LowerStmts(init), @A68IntCaseStmt([@UnitItem(last)], vs, out)])
  | @A68IntCaseStmt([@LblItem(lbl, rest)], vs, out) ->
      Block([Label(lbl), @A68IntCaseStmt([rest], vs, out)])
  | @A68IntCaseStmt([@UnitItem(s)], vs, None) ->
      Switch(@A68DerefVal(s), @IntCaseArmsStmt(LitInt(1), vs), Nop)
  | @A68IntCaseStmt([@UnitItem(s)], vs, out) ->
      Switch(@A68DerefVal(s), @IntCaseArmsStmt(LitInt(1), vs), Block([..@LowerStmts(out)]))

  | @IntCaseArmsStmt(_, []) -> []
  | @IntCaseArmsStmt(base, [a, b, c, d, e, f, g, h, ..rest]) ->
      [CaseArm([CaseVal(base)],                        @ExprAsStmt(a)),
       CaseArm([CaseVal(BinOp(Add, base, LitInt(1)))], @ExprAsStmt(b)),
       CaseArm([CaseVal(BinOp(Add, base, LitInt(2)))], @ExprAsStmt(c)),
       CaseArm([CaseVal(BinOp(Add, base, LitInt(3)))], @ExprAsStmt(d)),
       CaseArm([CaseVal(BinOp(Add, base, LitInt(4)))], @ExprAsStmt(e)),
       CaseArm([CaseVal(BinOp(Add, base, LitInt(5)))], @ExprAsStmt(f)),
       CaseArm([CaseVal(BinOp(Add, base, LitInt(6)))], @ExprAsStmt(g)),
       CaseArm([CaseVal(BinOp(Add, base, LitInt(7)))], @ExprAsStmt(h)),
       ..@IntCaseArmsStmt(BinOp(Add, base, LitInt(8)), rest)]
  | @IntCaseArmsStmt(base, [v, ..rest]) ->
      [CaseArm([CaseVal(base)], @ExprAsStmt(v)), ..@IntCaseArmsStmt(BinOp(Add, base, LitInt(1)), rest)]

  -- Integer CASE expression (value-yielding)
  | @A68Case([..init, @UnitItem(last)], arms, out) when init != [] ->
      BlockExpr([..@LowerStmts(init)], @A68Case([@UnitItem(last)], arms, out))
  | @A68Case([@LblItem(lbl, rest)], arms, out) ->
      BlockExpr([Label(lbl)], @A68Case([rest], arms, out))
  | @A68Case([@UnitItem(s)], @IntArms(vs), out) ->
      BlockExpr([
        Let($sw, Int(64, Signed), @A68DerefVal(s))
      ], @IntCaseChain(Ident($sw), LitInt(1), vs, out))

  | @IntCaseChain(_, _, [], None) -> LitInt(0)
  | @IntCaseChain(_, _, [], out)  -> @SerialExpr(out)
  | @IntCaseChain(sw, idx, [v], None) -> v
  | @IntCaseChain(sw, idx, [v, ..rest], out) ->
      Ternary(BinOp(Eq, sw, idx), v, @IntCaseChain(sw, BinOp(Add, idx, LitInt(1)), rest, out))

  -- Conformity CASE statement
  | @A68ConfCaseStmt([..init, @UnitItem(last)], cs, out) when init != [] ->
      Block([..@LowerStmts(init), @A68ConfCaseStmt([@UnitItem(last)], cs, out)])
  | @A68ConfCaseStmt([@LblItem(lbl, rest)], cs, out) ->
      Block([Label(lbl), @A68ConfCaseStmt([rest], cs, out)])
  | @A68ConfCaseStmt([@UnitItem(s)], cs, out) ->
      Block([
        Let($u, Named("__a68_union"), @A68DerefVal(s)),
        Switch(Field(Ident($u), "tag"), @ConfArmsStmt(Ident($u), cs), @OptOutStmt(out))
      ])

  | @OptOutStmt(None) -> Nop
  | @OptOutStmt(out)  -> Block([..@LowerStmts(out)])

  | @ConfArmsStmt(_, []) -> []
  | @ConfArmsStmt(u, [@ConfArm(t, None, body), ..rest]) ->
      [CaseArm([CaseVal(@UnionTag(t))], @ExprAsStmt(body)), ..@ConfArmsStmt(u, rest)]
  | @ConfArmsStmt(u, [@ConfArm(t, nm, body), ..rest]) ->
      [CaseArm([CaseVal(@UnionTag(t))],
               Block([Let(nm, t, @UnpackUnion(t, u)), @ExprAsStmt(body)])),
       ..@ConfArmsStmt(u, rest)]

  -- Conformity CASE expression (value-yielding)
  | @A68Case([@UnitItem(s)], @ConfArms(cs), out) ->
      BlockExpr([
        Let($u, Named("__a68_union"), @A68DerefVal(s))
      ], @ConfChainExpr(Ident($u), cs, out))

  | @ConfChainExpr(_, [], None) -> LitInt(0)
  | @ConfChainExpr(_, [], out)  -> @SerialExpr(out)
  | @ConfChainExpr(u, [@ConfArm(t, None, body), ..rest], out) ->
      Ternary(BinOp(Eq, Field(u, "tag"), @UnionTag(t)),
              body, @ConfChainExpr(u, rest, out))
  | @ConfChainExpr(u, [@ConfArm(t, nm, body), ..rest], out) ->
      Ternary(BinOp(Eq, Field(u, "tag"), @UnionTag(t)),
              BlockExpr([Let(nm, t, @UnpackUnion(t, u))], body),
              @ConfChainExpr(u, rest, out))

  -- Loops: FOR / FROM / BY / TO / WHILE / DO / OD
  | @A68Loop(f, fr, by, to, wh, body) ->
      BlockExpr([@LowerLoop(f, fr, by, to, wh, body)], LitInt(0))

  -- Infinite DO ... OD or WHILE cond DO ... OD (preserving WHILE enquiry clause scope!)
  | @LowerLoop(None, None, None, None, None, body) ->
      While(LitBool(true), Block([..@LowerStmts(body)]))
  | @LowerLoop(None, None, None, None, [..init, @UnitItem(last)], body) when init != [] ->
      While(LitBool(true), Block([
        ..@LowerStmts(init),
        If(@A68DerefVal(last), Block([..@LowerStmts(body)]), Break(None))
      ]))
  | @LowerLoop(None, None, None, None, wh, body) ->
      While(@A68DerefVal(@SerialExpr(wh)), Block([..@LowerStmts(body)]))
  -- TO n DO ... OD (no FOR var)
  | @LowerLoop(None, fr, by, to, wh, body) ->
      @LowerLoop($iv, fr, by, to, wh, body)
  -- Full FOR v FROM lo BY step TO hi WHILE cond DO body OD
  | @LowerLoop(v, fr, by, to, wh, body) ->
      Block([
        Let(v, Int(64, Signed), @A68DerefVal(fr ?? LitInt(1))),
        Let($step, Int(64, Signed), @A68DerefVal(by ?? LitInt(1))),
        ..@LoopToGuard(v, Ident($step), to, wh, body)
      ])

  | @LoopToGuard(v, step, None, None, body) ->
      [While(LitBool(true), Block([..@LowerStmts(body), Assign(Ident(v), BinOp(Add, Ident(v), step))]))]
  | @LoopToGuard(v, step, None, wh, body) ->
      [While(@A68DerefVal(@SerialExpr(wh)),
             Block([..@LowerStmts(body), Assign(Ident(v), BinOp(Add, Ident(v), step))]))]
  | @LoopToGuard(v, step, to, None, body) ->
      [Let($hi, Int(64, Signed), @A68DerefVal(to)),
       While(Ternary(BinOp(Ge, step, LitInt(0)),
                     BinOp(Le, Ident(v), Ident($hi)),
                     BinOp(Ge, Ident(v), Ident($hi))),
             Block([..@LowerStmts(body), Assign(Ident(v), BinOp(Add, Ident(v), step))]))]
  | @LoopToGuard(v, step, to, wh, body) ->
      [Let($hi, Int(64, Signed), @A68DerefVal(to)),
       While(BinOp(LogAnd,
                   Ternary(BinOp(Ge, step, LitInt(0)),
                           BinOp(Le, Ident(v), Ident($hi)),
                           BinOp(Ge, Ident(v), Ident($hi))),
                   @A68DerefVal(@SerialExpr(wh))),
             Block([..@LowerStmts(body), Assign(Ident(v), BinOp(Add, Ident(v), step))]))]

  -- FORALL v IN seq (WHILE wh)? DO body OD
  | @A68Forall(v, seq, wh, body) ->
      BlockExpr([@LowerForall(v, seq, wh, body)], LitInt(0))

  | @LowerForall(v, seq, None, body) ->
      Block([
        Let($seq, Infer, seq),
        Let($idx, Int(64, Signed), LitInt(0)),
        While(BinOp(Lt, Ident($idx), Field(Ident($seq), "len")),
              Block([
                Let(v, Infer, Index(Field(Ident($seq), "ptr"), Ident($idx))),
                ..@LowerStmts(body),
                Assign(Ident($idx), BinOp(Add, Ident($idx), LitInt(1)))
              ]))
      ])
  | @LowerForall(v, seq, wh, body) ->
      Block([
        Let($seq, Infer, seq),
        Let($idx, Int(64, Signed), LitInt(0)),
        While(BinOp(Lt, Ident($idx), Field(Ident($seq), "len")),
              Block([
                Let(v, Infer, Index(Field(Ident($seq), "ptr"), Ident($idx))),
                If(@A68DerefVal(@SerialExpr(wh)),
                   Block([..@LowerStmts(body), Assign(Ident($idx), BinOp(Add, Ident($idx), LitInt(1)))]),
                   Break(None))
              ]))
      ])

  -- -----------------------------------------------------------------------
  -- 6. Union Tag Table (Universal Tag IDs for __a68_union)
  -- -----------------------------------------------------------------------
  | @UnionTag(Int(64, Signed))          -> LitInt(1)
  | @UnionTag(Named("PRIMITIVE"))       -> LitInt(1)
  | @UnionTag(Bool)                     -> LitInt(2)
  | @UnionTag(Ptr(Named("UNN")))        -> LitInt(3)
  | @UnionTag(Ptr(Named("PROCP")))      -> LitInt(4)
  | @UnionTag(Ptr(Named("STRCT")))      -> LitInt(5)
  | @UnionTag(Ptr(Named("ISTRUCT")))    -> LitInt(6)
  | @UnionTag(Ptr(Named("PRC")))        -> LitInt(7)
  | @UnionTag(Ptr(Named("VCTOR")))      -> LitInt(8)
  | @UnionTag(Ptr(Named("ARRAY")))      -> LitInt(9)
  | @UnionTag(Ptr(Named("STEN")))       -> LitInt(10)
  | @UnionTag(Ptr(Named("AMODE")))      -> LitInt(11)
  | @UnionTag(Named("SAMEAS"))          -> LitInt(12)
  | @UnionTag(Ptr(Named("LABEL")))      -> LitInt(13)
  | @UnionTag(Named("__a68_nse"))       -> LitInt(14)
  | @UnionTag(Named("XGEN"))            -> LitInt(15)
  | @UnionTag(Named("XSTRING"))         -> LitInt(16)
  | @UnionTag(Named("XFORMAT"))         -> LitInt(17)
  | @UnionTag(Named("XNUMBER"))         -> LitInt(18)
  | @UnionTag(Named("XALIEN"))          -> LitInt(19)
  | @UnionTag(Named("XCODE"))           -> LitInt(20)
  | @UnionTag(Named("XIDDEC"))          -> LitInt(21)
  | @UnionTag(Named("XLABDEC"))         -> LitInt(22)
  | @UnionTag(Named("XEDIT"))           -> LitInt(23)
  | @UnionTag(Named("XOPER"))           -> LitInt(24)
  | @UnionTag(Named("XCHARPOS"))        -> LitInt(25)
  | @UnionTag(Named("XWARN"))           -> LitInt(26)
  | @UnionTag(Named("XCONTROL"))        -> LitInt(27)
  | @UnionTag(Named("XSIZES"))          -> LitInt(28)
  | @UnionTag(Slice(Named("MDE")))      -> LitInt(29)
  | @UnionTag(Slice(Named("__a68_union"))) -> LitInt(29)
  | @UnionTag(Named("XPRAG"))           -> LitInt(30)
  | @UnionTag(Named("XMODINFO"))        -> LitInt(31)
  | @UnionTag(Named("XSPEC"))           -> LitInt(32)
  | @UnionTag(Named("XOPENMODULE"))     -> LitInt(33)
  | @UnionTag(Named("XCLOSEMODULE"))    -> LitInt(34)
  | @UnionTag(Named("XTMODULE"))        -> LitInt(35)
  | @UnionTag(Named("XTDEC"))           -> LitInt(36)
  | @UnionTag(Named("XCALLMODULE"))     -> LitInt(37)
  | @UnionTag(Named("XCLOSURE"))        -> LitInt(38)
  | @UnionTag(Named("XINTERF"))         -> LitInt(39)
  | @UnionTag(Named("XKEEPS"))          -> LitInt(40)
  | @UnionTag(Slice(Int(64, Signed)))   -> LitInt(40)
  | @UnionTag(Named("XTDTYPE"))         -> LitInt(41)
  | @UnionTag(Named("XBUTYPE"))         -> LitInt(42)
  | @UnionTag(Named("XCOMPTYPE"))       -> LitInt(43)
  | @UnionTag(Named("XROUTINE"))        -> LitInt(44)
  | @UnionTag(Ptr(Named("RDEN")))       -> LitInt(44)
  | @UnionTag(Named("XCHARS"))          -> LitInt(45)
  | @UnionTag(Slice(Int(8, Unsigned)))  -> LitInt(46)
  | @UnionTag(Slice(Named("CAT")))      -> LitInt(47)
  | @UnionTag(Ptr(Named("OPER")))       -> LitInt(48)
  | @UnionTag(Ptr(Named("CLOSURE")))    -> LitInt(49)
  | @UnionTag(Ptr(Named("PROXYL")))     -> LitInt(50)
  | @UnionTag(Ptr(Named("IDDEC")))      -> LitInt(51)
  | @UnionTag(Ptr(Named("INDIC")))      -> LitInt(52)
  | @UnionTag(Named("ONEOP"))           -> LitInt(53)

  | @UnpackUnion(Int(64, Signed), u)    -> Field(u, "iv")
  | @UnpackUnion(Named("PRIMITIVE"), u) -> Field(u, "iv")
  | @UnpackUnion(Bool, u)               -> BinOp(Ne, Field(u, "iv"), LitInt(0))
  | @UnpackUnion(Ptr(t), u)             -> Cast(Ptr(t), Field(u, "pv"))
  | @UnpackUnion(Named("XROUTINE"), u)  -> Cast(Ptr(Named("RDEN")), Field(u, "pv"))
  | @UnpackUnion(t, u)                  -> Deref(Cast(Ptr(t), Field(u, "pv")))

  | @UniteInt(tag, val) ->
      StructLit(Named("__a68_union"), [
        FieldInit("tag", tag),
        FieldInit("iv",  Cast(Int(64, Signed), val)),
        FieldInit("pv",  LitNull)
      ])
  | @UnitePtr(tag, val) ->
      StructLit(Named("__a68_union"), [
        FieldInit("tag", tag),
        FieldInit("iv",  LitInt(0)),
        FieldInit("pv",  Cast(Ptr(Void), val))
      ])
  | @UniteBox(tag, val) ->
      BlockExpr([
        Let($tmp, Infer, val),
        Let($bp, Ptr(Void), Call(Ident("__a68_boot_box"), [AddrOf(Ident($tmp)), SizeOf(Ident($tmp))]))
      ], StructLit(Named("__a68_union"), [
           FieldInit("tag", tag),
           FieldInit("iv",  LitInt(0)),
           FieldInit("pv",  Ident($bp))
         ]))

  -- -----------------------------------------------------------------------
  -- 7. Structural Helpers (Hex strings, Generators, Casts, Constants)
  -- -----------------------------------------------------------------------
  | @A68HexStr(hs) ->
      BlockExpr([
        Let($arr, Array(String, Infer), ArrayLit([..hs, LitNull]))
      ], Call(Ident("__a68_boot_hex"), [AddrOf(Index(Ident($arr), LitInt(0))), LitInt(0)]))

  | @A68Gen(@SizedVecTy(elem, sz)) -> @AllocVec(elem, sz)
  | @A68Gen(Named("MODEMEM")) ->
      BlockExpr([
        Let($p, Ptr(Slice(Ptr(Int(64, Signed)))),
            Cast(Ptr(Slice(Ptr(Int(64, Signed)))),
                 Call(Ident("__a68_boot_alloc_zero"), [SizeOf(Slice(Ptr(Int(64, Signed))))]))),
        Assign(Deref(Ident($p)), @AllocVec(Ptr(Int(64, Signed)), BinOp(Add, Ident("nomem"), LitInt(10))))
      ], Ident($p))
  | @A68Gen(Named("IDMEM")) ->
      BlockExpr([
        Let($p, Ptr(Slice(Ptr(Named("IDDEC")))),
            Cast(Ptr(Slice(Ptr(Named("IDDEC")))),
                 Call(Ident("__a68_boot_alloc_zero"), [SizeOf(Slice(Ptr(Named("IDDEC"))))]))),
        Assign(Deref(Ident($p)), @AllocVec(Ptr(Named("IDDEC")), BinOp(Add, Ident("noids"), LitInt(10))))
      ], Ident($p))
  | @A68Gen(t) ->
      Cast(Ptr(t), Call(Ident("__a68_boot_alloc_zero"), [SizeOf(t)]))

  -- HEAP/LOC T := init
  | @A68Assign(@A68Gen(@SizedVecTy(elem, sz)), rhs) ->
      @AllocVecInit(elem, sz, rhs)
  | @A68Assign(@A68Gen(t), @A68Tuple(es)) ->
      BlockExpr([
        Let($p, Ptr(t), Cast(Ptr(t), Call(Ident("__a68_boot_alloc_zero"), [SizeOf(t)]))),
        Assign(Deref(Ident($p)), StructLit(t, es))
      ], Ident($p))
  | @A68Assign(@A68Gen(t), rhs) ->
      BlockExpr([
        Let($p, Ptr(t), Cast(Ptr(t), Call(Ident("__a68_boot_alloc_zero"), [SizeOf(t)]))),
        @A68AssignStmt(Deref(Ident($p)), rhs)
      ], Ident($p))

  -- Explicit casts & struct constructors
  | @A68CastTuple(t, es) -> @MakeStruct(t, es)
  | @A68Cast(@RowTy(Named("MDE")), e) -> @VecToRowMde(e)
  | @A68Cast(@RowTy(Named("__a68_union")), e) -> @VecToRowMde(e)
  | @A68Cast(Named("__a68_row_mde"), e) -> @VecToRowMde(e)
  | @A68Cast(Ptr(t), LitNull) -> Cast(Ptr(t), LitNull)
  | @A68Cast(Ptr(Ptr(t)), e) -> Deref(e)
  | @A68Cast(Ptr(t), e) -> @CastRefExpr(Ptr(t), e)
  | @A68Cast(t, e) -> @MakeStruct(t, [e])

  | @VecToRowMde(e) ->
      BlockExpr([
        Let($v, Slice(Named("__a68_union")), e)
      ], StructLit(Named("__a68_row_mde"), [
           FieldInit("ptr", Field(Ident($v), "ptr")),
           FieldInit("lwb", LitInt(1)),
           FieldInit("upb", Field(Ident($v), "len"))
         ]))

  -- Field selection: field OF base -> Field(base, field)
  | @A68Sel(Ident(fld), base) -> @A68Field(base, fld)

  | @CharFromStr(s) -> Index(LitStr(s), LitInt(0))

  -- -----------------------------------------------------------------------
  -- 8. Phase-2 Type-Guided Rewrites
  -- -----------------------------------------------------------------------

  -- Deref pointer-to-pointer for field access & auto-deref REF INT / REF BOOL
  | @A68Field(base, fld) when base : Ptr(Ptr(_)) -> Field(Deref(base), fld)
  | @A68Field(base, fld) when base : _           -> Field(base, fld)

  | @A68DerefVal(x) when x : Ptr(Int)  -> Deref(x)
  | @A68DerefVal(x) when x : Ptr(Bool) -> Deref(x)
  | @A68DerefVal(x) when x : _         -> x

  | @CastRefExpr(Ptr(_), e) when e : Ptr(_)  -> Deref(e)
  | @CastRefExpr(Ptr(_), e) when e : !Ptr(_) -> AddrOf(e)
  | @CastRefExpr(t, e)      when e : _       -> Cast(t, e)

  -- Monadic operators
  | @A68Not(x) when x : Int(64, Unsigned) -> UnOp(BitNot, x)
  | @A68Not(x) when x : _                 -> UnOp(LogNot, @A68DerefVal(x))

  | @A68Abs(x) when x : String            -> Cast(Int(64, Signed), Index(x, LitInt(0)))
  | @A68Abs(x) when x : Int(8, Unsigned)  -> Cast(Int(64, Signed), x)
  | @A68Abs(x) when x : Int(64, Unsigned) -> Cast(Int(64, Signed), x)
  | @A68Abs(x) when x : Bool              -> Cast(Int(64, Signed), x)
  | @A68Abs(x) when x : _                 -> Intrinsic(Abs, [@A68DerefVal(x)])

  | @A68Bin(x) when x : _ -> Cast(Int(64, Unsigned), @A68DerefVal(x))

  | @A68Upb(x) when x : Slice(_)                  -> Field(x, "len")
  | @A68Upb(x) when x : Ptr(Slice(_))             -> Field(Deref(x), "len")
  | @A68Upb(x) when x : Struct("__a68_row_int")   -> Field(x, "upb")
  | @A68Upb(x) when x : Struct("__a68_row_mde")   -> Field(x, "upb")
  | @A68Upb(x) when x : Struct("__a68_row_cs")    -> Field(x, "upb")
  | @A68Upb(x) when x : Array(_)                  -> Intrinsic(Len, [x])
  | @A68Upb(x) when x : String                    -> Intrinsic(Len, [x])

  | @A68Lwb(x) when x : Struct("__a68_row_int")   -> Field(x, "lwb")
  | @A68Lwb(x) when x : Struct("__a68_row_mde")   -> Field(x, "lwb")
  | @A68Lwb(x) when x : Struct("__a68_row_cs")    -> Field(x, "lwb")
  | @A68Lwb(x) when x : _                         -> LitInt(1)

  -- Algol 68 MOD (non-negative remainder)
  | @A68Mod(a, b) when a : _ ->
      BlockExpr([
        Let($a, Int(64, Signed), a),
        Let($b, Int(64, Signed), b),
        Let($r, Int(64, Signed), BinOp(Rem, Ident($a), Ident($b)))
      ], Ternary(BinOp(Lt, Ident($r), LitInt(0)),
                 BinOp(Add, Ident($r), Intrinsic(Abs, [Ident($b)])),
                 Ident($r)))

  -- Bitwise vs Boolean AND / OR
  | @A68And(a, b) when a : Int(64, Unsigned) -> BinOp(BitAnd, a, b)
  | @A68And(a, b) when a : _                 -> BinOp(LogAnd, @A68DerefVal(a), @A68DerefVal(b))

  | @A68Or(a, b) when a : Int(64, Unsigned)  -> BinOp(BitOr, a, b)
  | @A68Or(a, b) when a : _                  -> BinOp(LogOr, @A68DerefVal(a), @A68DerefVal(b))

  -- Comparisons (BITS subset >=/<=, ID memcmp, OP /= on REF CAT, CHAR/REF CHAR vs 1-char string)
  | @A68Ge(a, b) when a : Int(64, Unsigned) ->
      BinOp(Eq, BinOp(BitAnd, a, b), b)
  | @A68Ge(a, b) when a : Int(8, Unsigned) and b : String ->
      BinOp(Ge, a, Index(b, LitInt(0)))
  | @A68Ge(a, b) when a : Ptr(Int(8, Unsigned)) and b : String ->
      BinOp(Ge, Deref(a), Index(b, LitInt(0)))
  | @A68Ge(a, b) when a : _ ->
      BinOp(Ge, @A68DerefVal(a), @A68DerefVal(b))

  | @A68Le(a, b) when a : Int(64, Unsigned) ->
      BinOp(Eq, BinOp(BitAnd, a, b), a)
  | @A68Le(a, b) when a : Int(8, Unsigned) and b : String ->
      BinOp(Le, a, Index(b, LitInt(0)))
  | @A68Le(a, b) when a : Ptr(Int(8, Unsigned)) and b : String ->
      BinOp(Le, Deref(a), Index(b, LitInt(0)))
  | @A68Le(a, b) when a : _ ->
      BinOp(Le, @A68DerefVal(a), @A68DerefVal(b))

  | @A68Lt(a, b) when a : Int(8, Unsigned) and b : String ->
      BinOp(Lt, a, Index(b, LitInt(0)))
  | @A68Lt(a, b) when a : Ptr(Int(8, Unsigned)) and b : String ->
      BinOp(Lt, Deref(a), Index(b, LitInt(0)))
  | @A68Lt(a, b) when a : _ ->
      BinOp(Lt, @A68DerefVal(a), @A68DerefVal(b))

  | @A68Gt(a, b) when a : Int(8, Unsigned) and b : String ->
      BinOp(Gt, a, Index(b, LitInt(0)))
  | @A68Gt(a, b) when a : Ptr(Int(8, Unsigned)) and b : String ->
      BinOp(Gt, Deref(a), Index(b, LitInt(0)))
  | @A68Gt(a, b) when a : _ ->
      BinOp(Gt, @A68DerefVal(a), @A68DerefVal(b))

  | @A68Eq(a, b) when a : Array(Int(8, Unsigned)) and b : Array(Int(8, Unsigned)) ->
      BinOp(Eq, Intrinsic(MemCmp, [AddrOf(a), AddrOf(b), SizeOf(a)]), LitInt(0))
  | @A68Eq(a, b) when a : Ptr(Array(Int(8, Unsigned))) and b : Array(Int(8, Unsigned)) ->
      BinOp(Eq, Intrinsic(MemCmp, [a, AddrOf(b), SizeOf(b)]), LitInt(0))
  | @A68Eq(a, b) when a : Array(Int(8, Unsigned)) and b : Ptr(Array(Int(8, Unsigned))) ->
      BinOp(Eq, Intrinsic(MemCmp, [AddrOf(a), b, SizeOf(a)]), LitInt(0))
  | @A68Eq(a, b) when a : Int(8, Unsigned) and b : String ->
      BinOp(Eq, a, Index(b, LitInt(0)))
  | @A68Eq(a, b) when a : String and b : Int(8, Unsigned) ->
      BinOp(Eq, Index(a, LitInt(0)), b)
  | @A68Eq(a, b) when a : Ptr(Int(8, Unsigned)) and b : String ->
      BinOp(Eq, Deref(a), Index(b, LitInt(0)))
  | @A68Eq(a, b) when a : String and b : Ptr(Int(8, Unsigned)) ->
      BinOp(Eq, Index(a, LitInt(0)), Deref(b))
  | @A68Eq(a, b) when a : _ ->
      BinOp(Eq, @A68DerefVal(a), @A68DerefVal(b))

  | @A68Ne(a, b) when a : Struct("CAT") and b : Struct("CAT") ->
      Call(Ident("__op_cat_ne"), [AddrOf(a), AddrOf(b)])
  | @A68Ne(a, b) when a : Ptr(Struct("CAT")) and b : Struct("CAT") ->
      Call(Ident("__op_cat_ne"), [a, AddrOf(b)])
  | @A68Ne(a, b) when a : Struct("CAT") and b : Ptr(Struct("CAT")) ->
      Call(Ident("__op_cat_ne"), [AddrOf(a), b])
  | @A68Ne(a, b) when a : Ptr(Struct("CAT")) and b : Ptr(Struct("CAT")) ->
      Call(Ident("__op_cat_ne"), [a, b])
  | @A68Ne(a, b) when a : Array(Int(8, Unsigned)) and b : Array(Int(8, Unsigned)) ->
      BinOp(Ne, Intrinsic(MemCmp, [AddrOf(a), AddrOf(b), SizeOf(a)]), LitInt(0))
  | @A68Ne(a, b) when a : Ptr(Array(Int(8, Unsigned))) and b : Array(Int(8, Unsigned)) ->
      BinOp(Ne, Intrinsic(MemCmp, [a, AddrOf(b), SizeOf(b)]), LitInt(0))
  | @A68Ne(a, b) when a : Array(Int(8, Unsigned)) and b : Ptr(Array(Int(8, Unsigned))) ->
      BinOp(Ne, Intrinsic(MemCmp, [AddrOf(a), b, SizeOf(a)]), LitInt(0))
  | @A68Ne(a, b) when a : Int(8, Unsigned) and b : String ->
      BinOp(Ne, a, Index(b, LitInt(0)))
  | @A68Ne(a, b) when a : String and b : Int(8, Unsigned) ->
      BinOp(Ne, Index(a, LitInt(0)), b)
  | @A68Ne(a, b) when a : Ptr(Int(8, Unsigned)) and b : String ->
      BinOp(Ne, Deref(a), Index(b, LitInt(0)))
  | @A68Ne(a, b) when a : String and b : Ptr(Int(8, Unsigned)) ->
      BinOp(Ne, Index(a, LitInt(0)), Deref(b))
  | @A68Ne(a, b) when a : _ ->
      BinOp(Ne, @A68DerefVal(a), @A68DerefVal(b))

  -- Identity comparison IS / ISNT (handles Ptr(Ptr(T)) vs Ptr(T), Slice vs NIL)
  | @A68Is(a, b) when a : Slice(_) -> BinOp(Eq, Field(a, "ptr"), LitNull)
  | @A68Is(a, b) when a : Ptr(Ptr(_)) and b : Ptr(_) -> BinOp(Eq, Deref(a), b)
  | @A68Is(a, b) when a : _ -> BinOp(Eq, a, b)

  | @A68Isnt(a, b) when a : Slice(_) -> BinOp(Ne, Field(a, "ptr"), LitNull)
  | @A68Isnt(a, b) when a : Ptr(Ptr(_)) and b : Ptr(_) -> BinOp(Ne, Deref(a), b)
  | @A68Isnt(a, b) when a : _ -> BinOp(Ne, a, b)

  -- Indexing (1-based for Slice & String, explicit lwb for rows, ArrayRange handles own base)
  | @A68Index(base, idx) when base : Slice(_) ->
      Index(Field(base, "ptr"), BinOp(Sub, @A68DerefVal(idx), LitInt(1)))
  | @A68Index(base, idx) when base : Ptr(Slice(_)) ->
      Index(Field(Deref(base), "ptr"), BinOp(Sub, @A68DerefVal(idx), LitInt(1)))
  | @A68Index(base, idx) when base : Struct("__a68_row_int") ->
      Index(Field(base, "ptr"), BinOp(Sub, @A68DerefVal(idx), Field(base, "lwb")))
  | @A68Index(base, idx) when base : Struct("__a68_row_mde") ->
      Index(Field(base, "ptr"), BinOp(Sub, @A68DerefVal(idx), Field(base, "lwb")))
  | @A68Index(base, idx) when base : Struct("__a68_row_cs") ->
      Index(Field(base, "ptr"), BinOp(Sub, @A68DerefVal(idx), Field(base, "lwb")))
  | @A68Index(base, idx) when base : String ->
      Index(base, BinOp(Sub, @A68DerefVal(idx), LitInt(1)))
  | @A68Index(base, idx) when base : _ ->
      Index(base, @A68DerefVal(idx))

  -- Trimming / Slicing (1-based lo..hi)
  | @A68Trim(base, @Trim(lo, hi)) when base : Slice(E) ->
      BlockExpr([
        Let($b, Slice(E), base),
        Let($lo, Int(64, Signed), @A68DerefVal(lo ?? LitInt(1))),
        Let($hi, Int(64, Signed), @A68DerefVal(hi ?? Field(Ident($b), "len"))),
        Let($len, Int(64, Signed), BinOp(Add, BinOp(Sub, Ident($hi), Ident($lo)), LitInt(1)))
      ], SliceLit(E,
                  AddrOf(Index(Field(Ident($b), "ptr"), BinOp(Sub, Ident($lo), LitInt(1)))),
                  Ternary(BinOp(Lt, Ident($len), LitInt(0)), LitInt(0), Ident($len))))

  | @A68Trim(base, @Trim(lo, hi)) when base : Ptr(Slice(E)) ->
      BlockExpr([
        Let($b, Slice(E), Deref(base)),
        Let($lo, Int(64, Signed), @A68DerefVal(lo ?? LitInt(1))),
        Let($hi, Int(64, Signed), @A68DerefVal(hi ?? Field(Ident($b), "len"))),
        Let($len, Int(64, Signed), BinOp(Add, BinOp(Sub, Ident($hi), Ident($lo)), LitInt(1)))
      ], SliceLit(E,
                  AddrOf(Index(Field(Ident($b), "ptr"), BinOp(Sub, Ident($lo), LitInt(1)))),
                  Ternary(BinOp(Lt, Ident($len), LitInt(0)), LitInt(0), Ident($len))))

  | @A68Trim(base, @Trim(lo, hi)) when base : Array(E) ->
      BlockExpr([
        Let($lo, Int(64, Signed), @A68DerefVal(lo ?? LitInt(1))),
        Let($hi, Int(64, Signed), @A68DerefVal(hi ?? Intrinsic(Len, [base]))),
        Let($len, Int(64, Signed), BinOp(Add, BinOp(Sub, Ident($hi), Ident($lo)), LitInt(1)))
      ], SliceLit(E,
                  AddrOf(Index(base, Ident($lo))),
                  Ternary(BinOp(Lt, Ident($len), LitInt(0)), LitInt(0), Ident($len))))

  | @A68Trim(base, @TrimAt(lo, hi, at)) when base : Struct("__a68_row_mde") ->
      BlockExpr([
        Let($b, Named("__a68_row_mde"), base),
        Let($lo, Int(64, Signed), @A68DerefVal(lo ?? Field(Ident($b), "lwb"))),
        Let($hi, Int(64, Signed), @A68DerefVal(hi ?? Field(Ident($b), "upb"))),
        Let($at, Int(64, Signed), @A68DerefVal(at)),
        Let($len, Int(64, Signed), BinOp(Add, BinOp(Sub, Ident($hi), Ident($lo)), LitInt(1)))
      ], StructLit(Named("__a68_row_mde"), [
           FieldInit("ptr", AddrOf(Index(Field(Ident($b), "ptr"), BinOp(Sub, Ident($lo), Field(Ident($b), "lwb"))))),
           FieldInit("lwb", Ident($at)),
           FieldInit("upb", BinOp(Sub, BinOp(Add, Ident($at), Ident($len)), LitInt(1)))
         ]))

  -- Compound assignment statements & expressions
  | @A68PlusAbStmt(lhs, rhs) when lhs : Ptr(Int) ->
      Assign(Deref(lhs), BinOp(Add, Deref(lhs), @A68DerefVal(rhs)))
  | @A68PlusAbStmt(lhs, rhs) when lhs : _ ->
      Assign(lhs, BinOp(Add, lhs, @A68DerefVal(rhs)))

  | @A68MinusAbStmt(lhs, rhs) when lhs : Ptr(Int) ->
      Assign(Deref(lhs), BinOp(Sub, Deref(lhs), @A68DerefVal(rhs)))
  | @A68MinusAbStmt(lhs, rhs) when lhs : _ ->
      Assign(lhs, BinOp(Sub, lhs, @A68DerefVal(rhs)))

  | @A68PlusAb(lhs, rhs) when lhs : Ptr(Int) ->
      BlockExpr([Assign(Deref(lhs), BinOp(Add, Deref(lhs), @A68DerefVal(rhs)))], Deref(lhs))
  | @A68PlusAb(lhs, rhs) when lhs : _ ->
      BlockExpr([Assign(lhs, BinOp(Add, lhs, @A68DerefVal(rhs)))], lhs)

  | @A68MinusAb(lhs, rhs) when lhs : Ptr(Int) ->
      BlockExpr([Assign(Deref(lhs), BinOp(Sub, Deref(lhs), @A68DerefVal(rhs)))], Deref(lhs))
  | @A68MinusAb(lhs, rhs) when lhs : _ ->
      BlockExpr([Assign(lhs, BinOp(Sub, lhs, @A68DerefVal(rhs)))], lhs)

  -- Assignments (statement form): slice copy, union uniting, REF coercion, tuple-to-struct
  | @A68TrimAssignExpr(base, tr, rhs) when rhs : String ->
      BlockExpr([
        Let($dst, Slice(Int(8, Unsigned)), @A68Trim(base, tr)),
        ExprStmt(Intrinsic(MemCopy, [Field(Ident($dst), "ptr"), rhs, Field(Ident($dst), "len")]))
      ], Ident($dst))
  | @A68TrimAssignExpr(base, tr, rhs) when base : Slice(E) ->
      BlockExpr([
        Let($dst, Slice(E), @A68Trim(base, tr)),
        Let($src, Slice(E), @CoerceTo(Slice(E), rhs)),
        ExprStmt(Intrinsic(MemCopy, [Field(Ident($dst), "ptr"), Field(Ident($src), "ptr"),
                                     BinOp(Mul, Field(Ident($dst), "len"), SizeOf(E))]))
      ], Ident($dst))
  | @A68TrimAssign(base, tr, rhs) when rhs : String ->
      Block([
        Let($dst, Slice(Int(8, Unsigned)), @A68Trim(base, tr)),
        ExprStmt(Intrinsic(MemCopy, [Field(Ident($dst), "ptr"), rhs, Field(Ident($dst), "len")]))
      ])
  | @A68TrimAssign(base, tr, rhs) when base : Slice(E) ->
      Block([
        Let($dst, Slice(E), @A68Trim(base, tr)),
        Let($src, Slice(E), @CoerceTo(Slice(E), rhs)),
        ExprStmt(Intrinsic(MemCopy, [Field(Ident($dst), "ptr"), Field(Ident($src), "ptr"),
                                     BinOp(Mul, Field(Ident($dst), "len"), SizeOf(E))]))
      ])
  | @A68TrimAssign(base, tr, rhs) when base : Ptr(Slice(E)) ->
      Block([
        Let($dst, Slice(E), @A68Trim(base, tr)),
        Let($src, Slice(E), @CoerceTo(Slice(E), rhs)),
        ExprStmt(Intrinsic(MemCopy, [Field(Ident($dst), "ptr"), Field(Ident($src), "ptr"),
                                     BinOp(Mul, Field(Ident($dst), "len"), SizeOf(E))]))
      ])
  | @A68TrimAssign(base, tr, rhs) when base : Array(E) ->
      Block([
        Let($dst, Slice(E), @A68Trim(base, tr)),
        Let($src, Slice(E), @CoerceTo(Slice(E), rhs)),
        ExprStmt(Intrinsic(MemCopy, [Field(Ident($dst), "ptr"), Field(Ident($src), "ptr"),
                                     BinOp(Mul, Field(Ident($dst), "len"), SizeOf(E))]))
      ])
  | @A68AssignStmt(@A68Index(Ident("modes"), idx), rhs) ->
      Assign(@A68Index(Ident("modes"), idx), @CoerceTo(Named("__a68_union"), rhs))
  | @A68AssignStmt(@A68Index(Ident("modemem"), idx), rhs) ->
      Assign(@A68Index(Ident("modemem"), idx), rhs)
  | @A68AssignStmt(Ident("r"), @A68Field(b, "vecmode")) ->
      Assign(Ident("r"), AddrOf(@A68Field(b, "vecmode")))
  | @A68AssignStmt(Ident("r"), @A68Field(b, "imode")) ->
      Assign(Ident("r"), AddrOf(@A68Field(b, "imode")))
  | @A68AssignStmt(Ident("r"), @A68Field(b, "deproc")) ->
      Assign(Ident("r"), AddrOf(@A68Field(b, "deproc")))
  | @A68AssignStmt(Ident("r"), @A68Field(b, "mode")) ->
      Assign(Ident("r"), AddrOf(@A68Field(b, "mode")))
  | @A68AssignStmt(Ident("mp"), @A68Field(b, "modeproc")) ->
      Assign(Ident("mp"), AddrOf(@A68Field(b, "modeproc")))
  | @A68AssignStmt(Ident("mp"), Field(b, "modeproc")) ->
      Assign(Ident("mp"), AddrOf(Field(b, "modeproc")))
  | @A68AssignStmt(lhs, rhs) when lhs : Ptr(Int(8, Unsigned)) and rhs : String ->
      Assign(Deref(lhs), Index(rhs, LitInt(0)))
  | @A68AssignStmt(lhs, rhs) when lhs : Ptr(Int) and rhs : Ptr(Int) ->
      Assign(Deref(lhs), Deref(rhs))
  | @A68AssignStmt(lhs, rhs) when lhs : Ptr(Int) and rhs : Int ->
      Assign(Deref(lhs), rhs)
  | @A68AssignStmt(lhs, rhs) when lhs : Ptr(Bool) and rhs : Ptr(Bool) ->
      Assign(Deref(lhs), Deref(rhs))
  | @A68AssignStmt(lhs, rhs) when lhs : Ptr(Bool) and rhs : Bool ->
      Assign(Deref(lhs), rhs)
  | @A68AssignStmt(lhs, rhs) when lhs : Ptr(Array(Int(8, Unsigned))) and rhs : Array(Int(8, Unsigned)) ->
      Assign(Deref(lhs), rhs)
  | @A68AssignStmt(lhs, @A68Tuple(es)) when lhs : Ptr(Struct(S)) ->
      Assign(Deref(lhs), StructLit(Named(S), es))
  | @A68AssignStmt(Ident("am"), Ternary(c, th, el)) ->
      Assign(Deref(Ident("am")), Ternary(c, @CoerceTo(Named("AMODE"), th), @CoerceTo(Named("AMODE"), el)))
  | @A68AssignStmt(lhs, rhs) when lhs : Ptr(Struct("VALUE")) and rhs : Struct("VALUE") ->
      Assign(Deref(lhs), @CoerceTo(Named("VALUE"), rhs))
  | @A68AssignStmt(lhs, LitNull) when lhs : Ptr(Ptr(Struct("LABEL"))) ->
      Assign(Deref(lhs), Cast(Ptr(Named("LABEL")), LitNull))
  | @A68AssignStmt(lhs, rhs) when lhs : Ptr(Ptr(Struct("LABEL"))) and rhs : Ptr(Struct("LABEL")) ->
      Assign(Deref(lhs), rhs)
  | @A68AssignStmt(lhs, rhs) when lhs : E ->
      Assign(lhs, @CoerceTo(E, rhs))

  -- Expression-valued assignment: returns value (or Ptr for Ptr(Struct) := tuple)
  | @A68Assign(Ident("globvlist"), @A68Tuple(es)) ->
      BlockExpr([
        Let($p, Ptr(Named("VLIST")), Call(Ident("globvlist"), [])),
        Assign(Deref(Ident($p)), StructLit(Named("VLIST"), es))
      ], Ident($p))
  | @A68Assign(Ident("globvlist"), rhs) when rhs : Ptr(Ptr(Struct("VLIST"))) ->
      BlockExpr([
        Let($p, Ptr(Named("VLIST")), Call(Ident("globvlist"), [])),
        Assign(Deref(Ident($p)), Deref(Deref(rhs)))
      ], Ident($p))
  | @A68Assign(Ident("globvlist"), rhs) when rhs : Ptr(Struct("VLIST")) ->
      BlockExpr([
        Let($p, Ptr(Named("VLIST")), Call(Ident("globvlist"), [])),
        Assign(Deref(Ident($p)), Deref(rhs))
      ], Ident($p))
  | @A68Assign(lhs, @A68Tuple(es)) when lhs : Ptr(Struct(S)) ->
      BlockExpr([
        Let($p, Ptr(Named(S)), lhs),
        Assign(Deref(Ident($p)), StructLit(Named(S), es))
      ], Ident($p))
  | @A68Assign(Ident("mp"), @A68Field(b, "modeproc")) ->
      BlockExpr([Assign(Ident("mp"), AddrOf(@A68Field(b, "modeproc")))], Ident("mp"))
  | @A68Assign(Ident("mp"), Field(b, "modeproc")) ->
      BlockExpr([Assign(Ident("mp"), AddrOf(Field(b, "modeproc")))], Ident("mp"))
  | @A68Assign(lhs, rhs) when lhs : Ptr(Int) and rhs : Ptr(Int) ->
      BlockExpr([Let($v, Int(64, Signed), Deref(rhs)), Assign(Deref(lhs), Ident($v))], Ident($v))
  | @A68Assign(lhs, rhs) when lhs : Ptr(Int) and rhs : Int ->
      BlockExpr([Let($v, Int(64, Signed), rhs), Assign(Deref(lhs), Ident($v))], Ident($v))
  | @A68Assign(lhs, rhs) when lhs : Ptr(Bool) and rhs : Ptr(Bool) ->
      BlockExpr([Let($v, Bool, Deref(rhs)), Assign(Deref(lhs), Ident($v))], Ident($v))
  | @A68Assign(lhs, rhs) when lhs : Ptr(Bool) and rhs : Bool ->
      BlockExpr([Let($v, Bool, rhs), Assign(Deref(lhs), Ident($v))], Ident($v))
  | @A68Assign(lhs, rhs) when lhs : E ->
      BlockExpr([Let($v, E, @CoerceTo(E, rhs)), Assign(lhs, Ident($v))], Ident($v))

  -- -----------------------------------------------------------------------
  -- 9. Universal Type Coercion @CoerceTo(TargetType, Expr)
  -- -----------------------------------------------------------------------
  -- Special: assignment / compound-assignment yielding REF T when Ptr(T) is expected (Phase 1!)
  | @CoerceTo(Ptr(t), @A68MinusAb(lhs, rhs)) ->
      BlockExpr([@A68MinusAbStmt(lhs, rhs)], @CoerceTo(Ptr(t), lhs))
  | @CoerceTo(Ptr(t), @A68PlusAb(lhs, rhs)) ->
      BlockExpr([@A68PlusAbStmt(lhs, rhs)], @CoerceTo(Ptr(t), lhs))
  | @CoerceTo(Ptr(t), @A68Assign(lhs, rhs)) ->
      BlockExpr([@A68AssignStmt(lhs, rhs)], @CoerceTo(Ptr(t), lhs))

  -- Special: tuple literal -> Struct or Slice or Array
  | @CoerceTo(t, @A68Tuple(es)) when t : Struct(_) -> StructLit(t, es)
  | @CoerceTo(Slice(elem), @A68Tuple(es)) ->
      BlockExpr([
        Let($arr, Array(elem, Infer), ArrayLit(@CoerceList(elem, es))),
        Let($n, Int(64, Signed), Intrinsic(Len, [Ident($arr)])),
        Let($p, Ptr(elem), Cast(Ptr(elem), Call(Ident("__a68_boot_box"),
                                                [AddrOf(Ident($arr)), BinOp(Mul, Ident($n), SizeOf(elem))])))
      ], SliceLit(elem, Ident($p), Ident($n)))
  | @CoerceTo(Array(elem, _), @A68Tuple(es)) ->
      ArrayLit(@CoerceList(elem, es))
  | @CoerceTo(ArrayRange(elem, _, _), @A68Tuple(es)) ->
      ArrayLit(@CoerceList(elem, es))

  -- String literal -> CHAR / Slice(CHAR) / ID
  | @CoerceTo(Int(8, Unsigned), LitStr(s)) -> Index(LitStr(s), LitInt(0))
  | @CoerceTo(Slice(elem), LitNull) ->
      SliceLit(elem, LitNull, LitInt(0))
  | @CoerceTo(Slice(Int(8, Unsigned)), s) when s : String ->
      Call(Ident("__a68_boot_cstr_to_vec"), [s])
  | @CoerceTo(Slice(Int(8, Unsigned)), s) when s : Array(Int(8, Unsigned)) ->
      SliceLit(Int(8, Unsigned), AddrOf(s), SizeOf(s))
  | @CoerceTo(Slice(Int(8, Unsigned)), s) when s : Ptr(Array(Int(8, Unsigned))) ->
      SliceLit(Int(8, Unsigned), Cast(Ptr(Int(8, Unsigned)), s), LitInt(32))
  | @CoerceTo(Slice(elem), e) when e : Ptr(Slice(_)) -> Deref(e)

  -- Distribute @CoerceTo into Ternary and BlockExpr (Phase 1 AND Phase 2!)
  | @CoerceTo(t, Ternary(c, th, el)) ->
      Ternary(c, @CoerceTo(t, th), @CoerceTo(t, el))
  | @CoerceTo(t, BlockExpr(stmts, res)) ->
      BlockExpr(stmts, @CoerceTo(t, res))
  | @CoerceTo(t, Ternary(c, th, el)) when c : _ ->
      Ternary(c, @CoerceTo(t, th), @CoerceTo(t, el))
  | @CoerceTo(t, BlockExpr(stmts, res)) when res : _ ->
      BlockExpr(stmts, @CoerceTo(t, res))

  -- Coerce 0-arg function symbol to function pointer when target is FuncTy, else deprocedure!
  | @CoerceTo(FuncTy(_, _, _), e) when e : is_func -> AddrOf(e)
  | @CoerceTo(t, e) when t : !FuncTy and e : is_func -> Call(e, [])
  | ExprStmt(e) when e : FuncTy and e : !is_func   -> ExprStmt(Call(e, []))
  | Field(e, f) when e : is_func                   -> Field(Call(e, []), f)

  -- Pointer coercions (T -> Ptr(T), Ptr(Ptr(T)) -> Ptr(T), Ptr(T) -> T)
  | @CoerceTo(t, e)           when t : Struct(_) and t : !Struct("__a68_union") and e : Ptr(Struct(_)) -> Deref(e)
  | @CoerceTo(Ptr(Ptr(_)), e) when e : Ptr(Ptr(_)) -> e
  | @CoerceTo(Ptr(Ptr(_)), e) when e : Ptr(_)      -> AddrOf(e)
  | @CoerceTo(Ptr(_), e)      when e : Ptr(Ptr(_)) -> Deref(e)
  | @CoerceTo(Ptr(_), e)      when e : Ptr(_)      -> e
  | @CoerceTo(Ptr(_), e)      when e : !Ptr(_)     -> AddrOf(e)
  | @CoerceTo(Int(64, Signed), e) when e : Ptr(Int(64, Signed)) -> Deref(e)
  | @CoerceTo(Bool, e) when e : Ptr(Bool) -> Deref(e)

  -- Union uniting coercions into __a68_union!
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("__a68_union") -> e
  | @CoerceTo(t, UnOp(LogNot, x)) when t : Struct("__a68_union")                 -> @UniteInt(LitInt(2), UnOp(LogNot, x))
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Bool                  -> @UniteInt(LitInt(2), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Int                   -> @UniteInt(LitInt(1), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Struct("UNN"))    -> @UnitePtr(LitInt(3), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Struct("PROCP"))  -> @UnitePtr(LitInt(4), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Struct("STRCT"))  -> @UnitePtr(LitInt(5), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("STRCT")       -> @UniteBox(LitInt(5), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Struct("ISTRUCT"))-> @UnitePtr(LitInt(6), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Struct("PRC"))    -> @UnitePtr(LitInt(7), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Struct("VCTOR"))  -> @UnitePtr(LitInt(8), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("VCTOR")       -> @UniteBox(LitInt(8), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Struct("ARRAY"))  -> @UnitePtr(LitInt(9), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("ARRAY")       -> @UniteBox(LitInt(9), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Struct("STEN"))   -> @UnitePtr(LitInt(10), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Struct("AMODE"))  -> @UnitePtr(LitInt(11), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("SAMEAS")      -> @UniteBox(LitInt(12), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Struct("LABEL"))  -> @UnitePtr(LitInt(13), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("__a68_nse")   -> @UniteBox(LitInt(14), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XGEN")        -> @UniteBox(LitInt(15), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XSTRING")     -> @UniteBox(LitInt(16), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XFORMAT")     -> @UniteBox(LitInt(17), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XNUMBER")     -> @UniteBox(LitInt(18), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XALIEN")      -> @UniteBox(LitInt(19), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XCODE")       -> @UniteBox(LitInt(20), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XIDDEC")      -> @UniteBox(LitInt(21), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XLABDEC")     -> @UniteBox(LitInt(22), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XEDIT")       -> @UniteBox(LitInt(23), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XOPER")       -> @UniteBox(LitInt(24), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XCHARPOS")    -> @UniteBox(LitInt(25), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XWARN")       -> @UniteBox(LitInt(26), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XCONTROL")    -> @UniteBox(LitInt(27), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XSIZES")      -> @UniteBox(LitInt(28), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Slice(Struct("__a68_union")) -> @UniteBox(LitInt(29), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XPRAG")       -> @UniteBox(LitInt(30), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XMODINFO")    -> @UniteBox(LitInt(31), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XSPEC")       -> @UniteBox(LitInt(32), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XOPENMODULE") -> @UniteBox(LitInt(33), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XCLOSEMODULE")-> @UniteBox(LitInt(34), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XTMODULE")    -> @UniteBox(LitInt(35), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XTDEC")       -> @UniteBox(LitInt(36), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XCALLMODULE") -> @UniteBox(LitInt(37), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XCLOSURE")    -> @UniteBox(LitInt(38), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XINTERF")     -> @UniteBox(LitInt(39), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Slice(Int(64, Signed))-> @UniteBox(LitInt(40), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XTDTYPE")     -> @UniteBox(LitInt(41), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XBUTYPE")     -> @UniteBox(LitInt(42), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XCOMPTYPE")   -> @UniteBox(LitInt(43), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Struct("RDEN"))   -> @UnitePtr(LitInt(44), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("XCHARS")      -> @UniteBox(LitInt(45), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Slice(Int(8, Unsigned))-> @UniteBox(LitInt(46), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Slice(Struct("CAT"))  -> @UniteBox(LitInt(47), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Struct("OPER"))   -> @UnitePtr(LitInt(48), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Struct("CLOSURE"))-> @UnitePtr(LitInt(49), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Struct("PROXYL")) -> @UnitePtr(LitInt(50), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Struct("IDDEC"))  -> @UnitePtr(LitInt(51), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Struct("INDIC"))  -> @UnitePtr(LitInt(52), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("ONEOP")       -> @UniteBox(LitInt(53), e)

  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("RDEN")      -> @UniteBox(LitInt(44), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("LABEL")     -> @UniteBox(LitInt(13), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("IDDEC")     -> @UniteBox(LitInt(51), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("INDIC")     -> @UniteBox(LitInt(52), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("PRC")       -> @UniteBox(LitInt(7), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("UNN")       -> @UniteBox(LitInt(3), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("PROCP")     -> @UniteBox(LitInt(4), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("ISTRUCT")   -> @UniteBox(LitInt(6), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("STEN")      -> @UniteBox(LitInt(10), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("AMODE")     -> @UniteBox(LitInt(11), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("OPER")      -> @UniteBox(LitInt(48), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("CLOSURE")   -> @UniteBox(LitInt(49), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Struct("PROXYL")    -> @UniteBox(LitInt(50), e)
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Bool)           -> @UniteInt(LitInt(2), Deref(e))
  | @CoerceTo(t, e) when t : Struct("__a68_union") and e : Ptr(Int(64, Signed))-> @UniteInt(LitInt(1), Deref(e))

  -- Default pass-through coercion (never drop union coercion prematurely!)
  | @CoerceTo(t, e) when t : !Struct("__a68_union") and e : _ -> e

  | @CoerceList(_, []) -> []
  | @CoerceList(elem, [x, ..rest]) -> [@CoerceTo(elem, x), ..@CoerceList(elem, rest)]

  -- Struct literals containing __a68_union fields (INDIC, XSPEC, SUBLIST, KEEPLIST)
  | StructLit(Named("INDIC"), [nm, lv, sc, u, rest]) when u : !Struct("__a68_union") ->
      StructLit(Named("INDIC"), [nm, lv, sc, @CoerceTo(Named("__a68_union"), u), rest])
  | StructLit(Named("XSPEC"), [f, no, nl, ng, u]) when u : !Struct("__a68_union") ->
      StructLit(Named("XSPEC"), [f, no, nl, ng, @CoerceTo(Named("__a68_union"), u)])
  | StructLit(Named("SUBLIST"), [pr, lv, a, rest]) when a : !Struct("__a68_union") ->
      StructLit(Named("SUBLIST"), [pr, lv, @CoerceTo(Named("__a68_union"), a), rest])
  | StructLit(Named("KEEPLIST"), [u, rest]) when u : !Struct("__a68_union") ->
      StructLit(Named("KEEPLIST"), [@CoerceTo(Named("__a68_union"), u), rest])

  -- Nested struct tuples inside StructLit (CONCHECK, VLIST, CONTEXHT, XCALLMODULE, PROCLIST)
  | StructLit(Named("CONCHECK"), [@A68Tuple(cs), sc, rest]) ->
      StructLit(Named("CONCHECK"), [StructLit(Named("CAT"), cs), sc, rest])
  | StructLit(Named("VLIST"), [@A68Tuple(vs), tp, rest]) ->
      StructLit(Named("VLIST"), [StructLit(Named("VALUE"), vs), tp, rest])
  | StructLit(Named("XCALLMODULE"), [@A68Tuple(bp), kset, keeps, last]) ->
      StructLit(Named("XCALLMODULE"), [StructLit(Named("INTPAIR"), bp), kset, @CoerceTo(Slice(Int(64, Signed)), keeps), last])
  | StructLit(Named("PROCLIST"), [@A68Tuple(ps), n, pm, rest]) ->
      StructLit(Named("PROCLIST"), [StructLit(Named("PROCP"), ps), n, pm, rest])
  | StructLit(Named("CONTEXHT"), [@A68Tuple(ls), @A68Tuple(gs), rest]) ->
      StructLit(Named("CONTEXHT"), [StructLit(Named("CAT"), ls), StructLit(Named("CAT"), gs), rest])
  | StructLit(Named("CONTEXHT"), [@A68Tuple(ls), g, rest]) ->
      StructLit(Named("CONTEXHT"), [StructLit(Named("CAT"), ls), g, rest])
  | StructLit(Named("CONTEXHT"), [l, @A68Tuple(gs), rest]) ->
      StructLit(Named("CONTEXHT"), [l, StructLit(Named("CAT"), gs), rest])

  -- Struct literals containing REF struct fields where REF REF is passed (deref!)
  | StructLit(Named("IDDEC"), [nm, dn, lv, md, sc, rest]) when rest : Ptr(Ptr(_)) ->
      StructLit(Named("IDDEC"), [nm, dn, lv, md, sc, Deref(rest)])
  | StructLit(Named("INDIC"), [nm, lv, sc, u, rest]) when rest : Ptr(Ptr(_)) ->
      StructLit(Named("INDIC"), [nm, lv, sc, u, Deref(rest)])
  | StructLit(Named("RIDIDLIST"), [rid, id, rest]) when id : Ptr(Ptr(_)) ->
      StructLit(Named("RIDIDLIST"), [rid, Deref(id), rest])
  | StructLit(Named("VLIST"), [v, tp, rest]) when rest : Ptr(Ptr(_)) ->
      StructLit(Named("VLIST"), [v, tp, Deref(rest)])
  | StructLit(Named("MODELIST"), [m, rest]) when rest : Ptr(Ptr(_)) ->
      StructLit(Named("MODELIST"), [m, Deref(rest)])
  | StructLit(Named("SELIST"), [m, fn, nm, rest]) when rest : Ptr(Ptr(_)) ->
      StructLit(Named("SELIST"), [m, fn, nm, Deref(rest)])
  | StructLit(Named("KEEPLIST"), [u, rest]) when rest : Ptr(Ptr(_)) ->
      StructLit(Named("KEEPLIST"), [u, Deref(rest)])
  | StructLit(Named("PROXYL"), [nm, id, rest]) when rest : Ptr(Ptr(_)) ->
      StructLit(Named("PROXYL"), [nm, id, Deref(rest)])
  | StructLit(Named("LABEL"), [nm, ln, st, rest]) when rest : Ptr(Ptr(_)) ->
      StructLit(Named("LABEL"), [nm, ln, st, Deref(rest)])

  -- Struct literals containing REF struct fields (XIDDEC, XLABDEC, XTDEC, SELIST, STRCT)
  | StructLit(Named("XIDDEC"), [tp, id]) when id : !Ptr(_) ->
      StructLit(Named("XIDDEC"), [tp, @CoerceTo(Ptr(Named("IDDEC")), id)])
  | StructLit(Named("XLABDEC"), [lb, ns]) when lb : !Ptr(_) ->
      StructLit(Named("XLABDEC"), [@CoerceTo(Ptr(Named("LABEL")), lb), ns])
  | StructLit(Named("XTDEC"), [bu, lv, id]) when id : !Ptr(_) ->
      StructLit(Named("XTDEC"), [bu, lv, @CoerceTo(Ptr(Named("IDDEC")), id)])
  | StructLit(Named("SELIST"), [m, fn, nm, rs]) when rs : !Ptr(_) ->
      StructLit(Named("SELIST"), [m, fn, nm, @CoerceTo(Ptr(Named("SELIST")), rs)])
  | StructLit(Named("STRCT"), [rd, df, sl]) when sl : !Ptr(_) ->
      StructLit(Named("STRCT"), [rd, df, @CoerceTo(Ptr(Named("SELIST")), sl)])
  | @MakeStruct(t, es) when t : Struct(_) -> StructLit(t, es)

  -- Function calls: Phase-1 argument coercions (before display hoisting!)
  | @A68Call(Ident("output"), [op, ll]) ->
      Call(Ident("output"), [@CoerceTo(Named("__a68_union"), op), @A68DerefVal(ll)])
  | @A68Call(Ident("addtokl"), [ki]) ->
      Call(Ident("addtokl"), [@CoerceTo(Named("__a68_union"), ki)])
  | @A68Call(Ident("input"), [buf, sz]) ->
      Call(Ident("input"), [buf, @CoerceTo(Ptr(Int(64, Signed)), sz)])
  | @A68Call(Ident("f_readline"), [buf, sz]) ->
      Call(Ident("f_readline"), [buf, @CoerceTo(Ptr(Int(64, Signed)), sz)])
  | @A68Call(Ident("state"), [rd, m]) ->
      Call(Ident("state"), [@CoerceTo(Ptr(Int(64, Signed)), rd), @A68DerefVal(m)])
  | @A68Call(Ident("findbiop"), [lm, rm, ans, bp]) ->
      Call(Ident("findbiop"), [
        @CoerceTo(Ptr(Int(64, Signed)), lm),
        @CoerceTo(Ptr(Int(64, Signed)), rm),
        @CoerceTo(Ptr(Int(64, Signed)), ans),
        @CoerceTo(Ptr(Int(64, Signed)), bp)
      ])
  | @A68Call(Ident("subd"), [m]) ->
      Call(Ident("subd"), [@CoerceTo(Ptr(Int(64, Signed)), m)])
  | @A68Call(Ident("simplespec"), [bu, ids, inds, ndno, sc, ka]) ->
      Call(Ident("simplespec"), [bu, ids, inds, @CoerceTo(Ptr(Int(64, Signed)), ndno), @A68DerefVal(sc), ka])
  | @A68Call(Ident("remember"), [mp]) ->
      Call(Ident("remember"), [@CoerceTo(Ptr(Int(64, Signed)), mp)])
  | @A68Call(Ident("scopel"), [l, e]) ->
      Call(Ident("scopel"), [@CoerceTo(Ptr(Ptr(Named("LABEL"))), l), @CoerceTo(Ptr(Ptr(Named("LABEL"))), e)])
  | @A68Call(Ident("f_mod_details"), [nm, mt, sp, ot, oym, ln, lf, llv, gn, gf, glv]) ->
      Call(Ident("f_mod_details"), [
        @CoerceTo(Ptr(Named("ID")), nm), @A68DerefVal(mt), sp,
        @CoerceTo(Ptr(Int(64, Signed)), ot), @CoerceTo(Ptr(Int(64, Signed)), oym),
        @CoerceTo(Ptr(Named("ID")), ln), @CoerceTo(Ptr(Named("ID")), lf), @CoerceTo(Ptr(Int(64, Signed)), llv),
        @CoerceTo(Ptr(Named("ID")), gn), @CoerceTo(Ptr(Named("ID")), gf), @CoerceTo(Ptr(Int(64, Signed)), glv)
      ])
  | @A68Call(Ident("f_give_spec"), [mn, fn, ym, sno, snl, sng]) ->
      Call(Ident("f_give_spec"), [
        @CoerceTo(Ptr(Named("ID")), mn), @CoerceTo(Ptr(Named("ID")), fn), @A68DerefVal(ym),
        @CoerceTo(Ptr(Int(64, Signed)), sno), @CoerceTo(Ptr(Int(64, Signed)), snl), @CoerceTo(Ptr(Int(64, Signed)), sng)
      ])
  | @A68Call(Ident("f_save_spec"), [sf, no, nl, ng, ka]) ->
      Call(Ident("f_save_spec"), [@CoerceTo(Ptr(Named("ID")), sf), @A68DerefVal(no), @A68DerefVal(nl), @A68DerefVal(ng), ka])
  | @A68Call(Ident("b_puts"), [bid, s]) ->
      Call(Ident("b_puts"), [@A68DerefVal(bid), @CoerceTo(Slice(Int(8, Unsigned)), s)])
  | @A68Call(Ident("b_putl"), [bid, s]) ->
      Call(Ident("b_putl"), [@A68DerefVal(bid), @CoerceTo(Slice(Int(8, Unsigned)), s)])
  | @A68Call(Ident("b_putc"), [bid, ch]) ->
      Call(Ident("b_putc"), [@A68DerefVal(bid), @CoerceTo(Int(8, Unsigned), ch)])
  | @A68Call(Ident("b_putid"), [bid, id]) ->
      Call(Ident("b_putid"), [@A68DerefVal(bid), @CoerceTo(Ptr(Named("ID")), id)])
  | @A68Call(Ident("b_putsan"), [bid, s]) ->
      Call(Ident("b_putsan"), [@A68DerefVal(bid), @CoerceTo(Slice(Int(8, Unsigned)), s)])
  | @A68Call(Ident("b_putesc"), [bid, s]) ->
      Call(Ident("b_putesc"), [@A68DerefVal(bid), @CoerceTo(Slice(Int(8, Unsigned)), s)])
  | @A68Call(Ident("f_err"), [s]) ->
      Call(Ident("f_err"), [@CoerceTo(Slice(Int(8, Unsigned)), s)])
  | @A68Call(Ident("f_parse_f64"), [s]) ->
      Call(Ident("f_parse_f64"), [@CoerceTo(Slice(Int(8, Unsigned)), s)])
  | @A68Call(Ident("f_parse_f32"), [s]) ->
      Call(Ident("f_parse_f32"), [@CoerceTo(Slice(Int(8, Unsigned)), s)])
  | @A68Call(Ident("p_alloca_ty"), [ty, al]) ->
      Call(Ident("p_alloca_ty"), [@CoerceTo(Slice(Int(8, Unsigned)), ty), @A68DerefVal(al)])
  | @A68Call(Ident("p_reg_extc"), [sym, pm]) ->
      Call(Ident("p_reg_extc"), [@CoerceTo(Slice(Int(8, Unsigned)), sym), @A68DerefVal(pm)])
  | @A68Call(Ident("p_call_dir_sym"), [sym, rm, args, na, iv, mt]) ->
      Call(Ident("p_call_dir_sym"), [
        @CoerceTo(Slice(Int(8, Unsigned)), sym), @A68DerefVal(rm),
        @CoerceTo(Slice(Int(64, Signed)), args), @A68DerefVal(na),
        @A68DerefVal(iv), @A68DerefVal(mt)
      ])
  | @A68Call(Ident("p_call_dir_rout"), [ri, rm, args, na, iv]) ->
      Call(Ident("p_call_dir_rout"), [
        @A68DerefVal(ri), @A68DerefVal(rm),
        @CoerceTo(Slice(Int(64, Signed)), args), @A68DerefVal(na), @A68DerefVal(iv)
      ])
  | @A68Call(Ident("p_call_ind"), [pm, cl, args, na]) ->
      Call(Ident("p_call_ind"), [
        @A68DerefVal(pm), @A68DerefVal(cl),
        @CoerceTo(Slice(Int(64, Signed)), args), @A68DerefVal(na)
      ])
  | @A68Call(Ident("p_call_oper"), [rm, fnv, args, na]) ->
      Call(Ident("p_call_oper"), [
        @A68DerefVal(rm), @A68DerefVal(fnv),
        @CoerceTo(Slice(Named("PVAL")), args), @A68DerefVal(na)
      ])
  | @A68Call(Ident("p_vec_eq"), [a, b]) ->
      Call(Ident("p_vec_eq"), [@CoerceTo(Slice(Int(8, Unsigned)), a), @CoerceTo(Slice(Int(8, Unsigned)), b)])
  | @A68Call(Ident("p_vec_cat"), [a, b]) ->
      Call(Ident("p_vec_cat"), [@CoerceTo(Slice(Int(8, Unsigned)), a), @CoerceTo(Slice(Int(8, Unsigned)), b)])
  | @A68Call(Ident("p_copy_vec"), [s]) ->
      Call(Ident("p_copy_vec"), [@CoerceTo(Slice(Int(8, Unsigned)), s)])
  | @A68Call(Ident("f_id"), [id]) ->
      Call(Ident("f_id"), [@CoerceTo(Ptr(Named("ID")), id)])
  | @A68Call(Ident("faultchars"), [msg]) ->
      Call(Ident("faultchars"), [@CoerceTo(Slice(Int(8, Unsigned)), msg)])
  | @A68Call(Ident("faultp"), [n, m1, m2, id]) ->
      Call(Ident("faultp"), [@A68DerefVal(n), @A68DerefVal(m1), @A68DerefVal(m2), @CoerceTo(Ptr(Named("ID")), id)])
  | @A68Call(Ident("findproxy"), [id]) ->
      Call(Ident("findproxy"), [@CoerceTo(Ptr(Named("ID")), id)])
  | @A68Call(Ident("bumodule"), [id, n]) ->
      Call(Ident("bumodule"), [@CoerceTo(Ptr(Named("ID")), id), @A68DerefVal(n)])
  | @A68Call(Ident("rs"), [id]) ->
      Call(Ident("rs"), [@CoerceTo(Ptr(Named("ID")), id)])
  | @A68Call(Ident("treatspec"), [nm, p, ym]) ->
      Call(Ident("treatspec"), [@CoerceTo(Ptr(Named("ID")), nm), @CoerceTo(Ptr(Named("ID")), p), @A68DerefVal(ym)])
  | @A68Call(Ident("makekeepinfo"), [kl, kb, ka, dn, mn]) ->
      Call(Ident("makekeepinfo"), [
        kl, @A68DerefVal(kb),
        @CoerceTo(Slice(Int(8, Unsigned)), ka),
        @CoerceTo(Slice(Int(64, Signed)), dn),
        @CoerceTo(Slice(Int(64, Signed)), mn)
      ])
  | @A68Call(Ident("compile"), args) ->
      Call(Ident("compile"), args)
  | @A68Call(Ident("range"), [ext, rdn, indn, se]) ->
      Call(Ident("range"), [ext, rdn, indn, @CoerceTo(Ptr(Bool), se)])
  | @A68Call(callee, args) when callee : _ ->
      Call(callee, @DerefScalarArgs(args))

  | @DerefScalarArgs([]) -> []
  | @DerefScalarArgs([a, ..rest]) -> [@A68DerefVal(a), ..@DerefScalarArgs(rest)]
