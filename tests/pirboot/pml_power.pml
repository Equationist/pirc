-- Comprehensive declarative PML test spec exercising:
--   include, STR_SLICE, multi-file source, raw strings (triple-quoted + backtick),
--   word builtin, expr@prec, generalized sep, ?? coalescing, concat(),
--   chained/negated/disjunctive `when` guards + `is_type`,
--   BlockExpr, Ternary, TypeOf, Try/Throw, Labeled, FuncTy/call_indirect,
--   ArrayLit, StructLit, SliceLit, SliceExpr, BitCast, AlignOf, Assert, Intrinsic,
--   rich Global initializers.

language "pml-power"

policy
  case_sensitive   = true
  int_overflow     = Trap
  int_div          = Trap
  shift_oob        = Mask
  default_cc       = Internal
  aggregate_pass   = ByValue
  string_repr      = Slice
  array_base       = Zero
  implicit_widen   = true
  auto_deref_field = true

lexer
  layout         = Free
  line_comment   = "//"
  block_comment  = "/*" .. "*/" nested
  ident          = /[A-Za-z_][A-Za-z0-9_]*/
  int_lit        = /0[xX][0-9A-Fa-f_]+|0[bB][01_]+|0[oO][0-7_]+|[0-9][0-9_]*/
  string_lit     = '"' escape_c '"'
  raw_string_lit = "\"\"\"" .. "\"\"\""
  raw_string_lit = '`' .. '`'
  char_lit       = '\'' escape_c '\''
  keywords       = "fn" "struct" "type" "global" "let" "if" "else" "while" "return"
                   "break" "continue" "defer" "try" "catch" "throw" "assert"
                   "bitcast" "sizeof" "alignof" "slice" "true" "false" "null"
                   "as" "print" "println" "len" "min" "max" "clz" "ctz"
                   "popcnt" "bswap" "rotl" "rotr" "abs" "int2str" "str2int"

include "pml_power_inc.pml"

grammar start = unit

unit =
  | decls:decl* -> Module([..decls])

decl =
  | "struct" name:ident "{" fs:(field_decl sep ("," | ";") trailing) "}"
    -> TypeStruct(name=name, fields=fs, packed=false)
  | "type" name:ident "=" t:ty ";"
    -> TypeAlias(name, t)
  | "global" name:ident ":" t:ty "=" v:expr ";"
    -> Global(name, t, v, false)
  | "fn" owner:ident "." name:word "(" ps:(param sep ",") ")" ret:("->" ty)? body:block
    -> Func(name=concat(owner, "__", name),
            params=[Param("self", Ptr(Named(owner)), ByVal), ..ps],
            ret=ret ?? Void, body=body, cc=Internal, linkage=Private)
  | "fn" "main" "(" ")" ret:("->" ty)? body:block
    -> Func(name="main", params=[], ret=ret ?? Int(32, Signed),
            body=body, cc=C, linkage=Export)
  | "fn" name:ident "(" ps:(param sep ",") ")" ret:("->" ty)? body:block
    -> Func(name=name, params=ps, ret=ret ?? Void, body=body, cc=Internal, linkage=Private)

field_decl =
  | name:word ":" t:ty -> FieldDecl(name, t)

ty =
  | "fn" "(" ps:(ty sep ",") ")" ret:("->" ty)? -> FuncTy(ps, ret ?? Void, Internal)
  | "*" t:ty                                    -> Ptr(t)
  | "[" n:expr "]" t:ty                         -> Array(t, n)
  | "[" "]" t:ty                                -> Slice(t)
  | t:type_keyword                              -> t
  | id:ident                                    -> Named(id)

param =
  | name:ident ":" t:ty -> Param(name, t, ByVal)

block =
  | "{" stmts:stmt* "}" -> Block(stmts)

stmt =
  | "let" name:ident t:(":" ty)? "=" v:expr ";" -> Let(name, t ?? Infer, v)
  | "if" c:expr t:block "else" e:block          -> If(c, t, e)
  | "if" c:expr t:block                         -> If(c, t, Nop)
  | lbl:ident ":" "while" c:expr b:block        -> Labeled(lbl, While(c, b))
  | "while" c:expr b:block                      -> While(c, b)
  | "try" b:block "catch" ex:ident cb:block     -> Try(b, ex, cb)
  | "throw" e:expr ";"                          -> Throw(e)
  | "defer" s:stmt                              -> Defer(s)
  | "assert" "(" c:expr ")" ";"                 -> Assert(c)
  | "return" e:expr? ";"                        -> Return(e ?? None)
  | "break" lbl:ident? ";"                      -> Break(lbl ?? None)
  | "continue" lbl:ident? ";"                   -> Continue(lbl ?? None)
  | lhs:expr@8 "=" rhs:expr ";"                 -> Assign(lhs, rhs)
  | e:expr ";"                                  -> ExprStmt(e)

field_init =
  | name:word ":" v:expr -> FieldInit(name, v)

expr_atom =
  | "println" "(" args:(expr sep ",") ")"          -> Intrinsic(Println, args)
  | "print" "(" args:(expr sep ",") ")"            -> Intrinsic(Print, args)
  | "len" "(" e:expr ")"                           -> Intrinsic(Len, [e])
  | "min" "(" a:expr "," b:expr ")"                -> Intrinsic(Min, [a, b])
  | "max" "(" a:expr "," b:expr ")"                -> Intrinsic(Max, [a, b])
  | "clz" "(" e:expr ")"                           -> Intrinsic(Clz, [e])
  | "ctz" "(" e:expr ")"                           -> Intrinsic(Ctz, [e])
  | "popcnt" "(" e:expr ")"                        -> Intrinsic(PopCnt, [e])
  | "bswap" "(" e:expr ")"                         -> Intrinsic(BSwap, [e])
  | "rotl" "(" a:expr "," b:expr ")"               -> Intrinsic(RotL, [a, b])
  | "rotr" "(" a:expr "," b:expr ")"               -> Intrinsic(RotR, [a, b])
  | "abs" "(" e:expr ")"                           -> Intrinsic(Abs, [e])
  | "int2str" "(" e:expr ")"                       -> Intrinsic(IntToStr, [e])
  | "str2int" "(" e:expr ")"                       -> Intrinsic(StrToInt, [e])
  | "bitcast" "(" t:ty "," e:expr ")"              -> BitCast(t, e)
  | "slice" "(" t:ty "," p:expr "," n:expr ")"     -> SliceLit(t, p, n)
  | "sizeof" "(" t:ty ")"                          -> SizeOf(t)
  | "alignof" "(" t:ty ")"                         -> AlignOf(t)
  | "{" stmts:stmt* "=>" res:expr "}"              -> BlockExpr(stmts, res)
  | t:type_keyword "(" e:expr ")"                  -> Cast(t, e)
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
  -- Hygienic prefix ++x using BlockExpr + TypeOf
  | @PreInc(target) ->
      BlockExpr([
        Let($p, Infer, AddrOf(target)),
        Let($next, TypeOf(target), BinOp(Add, Deref(Ident($p)), LitInt(1))),
        Assign(Deref(Ident($p)), Ident($next))
      ], Ident($next))

  -- Declarative cast disambiguation using symbol-kind guard `is_type`
  | Call(Ident(tname), [arg]) when tname : is_type ->
      Cast(Named(tname), arg)

  -- Method dispatch with chained/disjunctive guards
  | @MethodCall(recv, meth, args) when recv : Struct(T) ->
      Call(Qual(T, meth), [AddrOf(recv), ..args])

  | @MethodCall(recv, meth, args) when recv : Ptr(Struct(T)) ->
      Call(Qual(T, meth), [recv, ..args])

  -- Polymorphic container length via disjunctive guard `Array(_) | Slice(_) | String`
  | @CountOf(x) when x : Array(_) | Slice(_) | String ->
      Intrinsic(Len, [x])
