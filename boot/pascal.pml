-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Pure declarative ISO/IEC 7185 Standard Pascal PML specification -> PIR v1.0.0 HIR.
-- Compiles frontends/p5-pir/src/pcom.pas directly into Stage 1 (zero Stage-0 compiler code,
-- zero prebuilt Pascal binaries).

language "iso-pascal"

policy
  case_sensitive         = false
  int_overflow           = Wrap       -- Wrap | Trap | Unsafe
  int_div                = Trap       -- Trap | Wrap | Unsafe
  shift_oob              = Mask       -- Mask | Trap | Unsafe
  default_cc             = Internal   -- Internal | C
  aggregate_pass         = ByValue    -- ByValue | ByRef
  string_repr            = CStr       -- CStr | Slice | Pascal | Blaise
  array_base             = Explicit   -- Zero | Explicit
  implicit_widen         = true
  auto_deref_field       = true
  legacy_pascal_builtins = false

lexer
  layout         = Free
  preprocess     = C
  block_comment  = "{" .. "}"
  block_comment  = "(*" .. "*)"
  ident          = /[A-Za-z_][A-Za-z0-9_]*/
  float_lit      = /[0-9]+\.[0-9]+([eE][+-]?[0-9]+)?/
  int_lit        = /[0-9]+/
  string_lit     = '\'' escape_pascal '\''
  keywords       = "program" "label" "const" "type" "var" "packed" "array" "of"
                   "record" "set" "file" "procedure" "function" "forward"
                   "begin" "end" "if" "then" "else" "while" "do" "repeat"
                   "until" "for" "to" "downto" "case" "with" "goto"
                   "div" "mod" "and" "or" "not" "in" "true" "false" "nil"

types
  | "integer" -> Int(64, Signed)
  | "real"    -> Float(64)
  | "boolean" -> Bool
  | "char"    -> Int(8, Unsigned)
  | "text"    -> Named("__p5_text")

operators expr
  | 11 postfix : "(" args:(expr sep ",") ")"    -> Call(lhs, args)
               | "[" idxs:(expr sep+ ",") "]"   -> @IndexList(lhs, idxs)
               | "." field:word                 -> Field(lhs, field)
               | "^"                            -> Deref(lhs)
  | 10 prefix  : "not" -> UnOp(LogNot, rhs)
               | "-"   -> UnOp(Neg, rhs)
               | "+"   -> UnOp(Pos, rhs)
  |  9 left    : "*"   -> @PasMul(lhs, rhs)
               | "/"   -> BinOp(FDiv, lhs, rhs)
               | "div" -> BinOp(Div, lhs, rhs)
               | "mod" -> BinOp(Rem, lhs, rhs)
               | "and" -> BinOp(LogAnd, lhs, rhs)
  |  8 left    : "+"   -> @PasAdd(lhs, rhs)
               | "-"   -> @PasSub(lhs, rhs)
               | "or"  -> BinOp(LogOr, lhs, rhs)
  |  7 non     : "="   -> @PasEq(lhs, rhs)
               | "<>"  -> @PasNe(lhs, rhs)
               | "<"   -> @PasLt(lhs, rhs)
               | "<="  -> @PasLe(lhs, rhs)
               | ">"   -> @PasGt(lhs, rhs)
               | ">="  -> @PasGe(lhs, rhs)
               | "in"  -> @PasIn(lhs, rhs)

grammar start = program

program =
  | "program" ident prog_header_files? ";" decls:section* body:compound "."
    -> Module([
         TypeStruct("__p5_set", [FieldDecl("w", Array(Int(64, Unsigned), 4))], false),
         TypeStruct("__p5_text", [FieldDecl("p", Ptr(Int(8, Unsigned)))], false),
         ConstDecl("maxint", Int(64, Signed), LitInt(9223372036854775807)),

         -- Runtime Externs (backed by frontends/p5-pir/runtime/p5_pir_rt.c)
         Extern("__p5_std_input",  "__p5_std_input",  [], Ptr(Int(8, Unsigned)), C, false),
         Extern("__p5_std_output", "__p5_std_output", [], Ptr(Int(8, Unsigned)), C, false),
         Extern("__p5_std_prd",    "__p5_std_prd",    [], Ptr(Int(8, Unsigned)), C, false),
         Extern("__p5_std_prr",    "__p5_std_prr",    [], Ptr(Int(8, Unsigned)), C, false),
         Extern("__p5_fini",       "__p5_fini",       [], Void, C, false),
         Extern("__p5_rsf",        "__p5_rsf",        [Param("f", Ptr(Int(8, Unsigned)), ByVal)], Void, C, false),
         Extern("__p5_rwf",        "__p5_rwf",        [Param("f", Ptr(Int(8, Unsigned)), ByVal)], Void, C, false),
         Extern("__p5_eof",        "__p5_eof",        [Param("f", Ptr(Int(8, Unsigned)), ByVal)], Int(64, Signed), C, false),
         Extern("__p5_eln",        "__p5_eln",        [Param("f", Ptr(Int(8, Unsigned)), ByVal)], Int(64, Signed), C, false),
         Extern("__p5_get",        "__p5_get",        [Param("f", Ptr(Int(8, Unsigned)), ByVal)], Void, C, false),
         Extern("__p5_put",        "__p5_put",        [Param("f", Ptr(Int(8, Unsigned)), ByVal)], Void, C, false),
         Extern("__p5_boot_peek",  "__p5_boot_peek",  [Param("f", Ptr(Int(8, Unsigned)), ByVal)], Int(8, Unsigned), C, false),
         Extern("__p5_rln",        "__p5_rln",        [Param("f", Ptr(Int(8, Unsigned)), ByVal)], Void, C, false),
         Extern("__p5_wln",        "__p5_wln",        [Param("f", Ptr(Int(8, Unsigned)), ByVal)], Void, C, false),
         Extern("__p5_wri",        "__p5_wri",        [Param("f", Ptr(Int(8, Unsigned)), ByVal), Param("v", Int(64, Signed), ByVal), Param("w", Int(64, Signed), ByVal)], Void, C, false),
         Extern("__p5_wrc",        "__p5_wrc",        [Param("f", Ptr(Int(8, Unsigned)), ByVal), Param("c", Int(64, Signed), ByVal), Param("w", Int(64, Signed), ByVal)], Void, C, false),
         Extern("__p5_wrb",        "__p5_wrb",        [Param("f", Ptr(Int(8, Unsigned)), ByVal), Param("b", Int(64, Signed), ByVal), Param("w", Int(64, Signed), ByVal)], Void, C, false),
         Extern("__p5_wrs",        "__p5_wrs",        [Param("f", Ptr(Int(8, Unsigned)), ByVal), Param("s", Ptr(Int(8, Unsigned)), ByVal), Param("w", Int(64, Signed), ByVal), Param("l", Int(64, Signed), ByVal)], Void, C, false),
         Extern("__p5_wrr",        "__p5_wrr",        [Param("f", Ptr(Int(8, Unsigned)), ByVal), Param("r", Float(64), ByVal), Param("w", Int(64, Signed), ByVal)], Void, C, false),
         Extern("__p5_wrf",        "__p5_wrf",        [Param("f", Ptr(Int(8, Unsigned)), ByVal), Param("r", Float(64), ByVal), Param("w", Int(64, Signed), ByVal), Param("fr", Int(64, Signed), ByVal)], Void, C, false),
         Extern("__p5_boot_wrc_cstr",      "__p5_boot_wrc_cstr",      [Param("f", Ptr(Int(8, Unsigned)), ByVal), Param("s", String, ByVal), Param("w", Int(64, Signed), ByVal)], Void, C, false),
         Extern("__p5_boot_wrc_cstr_auto", "__p5_boot_wrc_cstr_auto", [Param("f", Ptr(Int(8, Unsigned)), ByVal), Param("s", String, ByVal)], Void, C, false),
         Extern("__p5_rdc",        "__p5_rdc",        [Param("f", Ptr(Int(8, Unsigned)), ByVal), Param("d", Ptr(Int(8, Unsigned)), ByVal)], Void, C, false),
         Extern("__p5_rdi",        "__p5_rdi",        [Param("f", Ptr(Int(8, Unsigned)), ByVal), Param("d", Ptr(Int(64, Signed)), ByVal)], Void, C, false),
         Extern("__p5_rdr",        "__p5_rdr",        [Param("f", Ptr(Int(8, Unsigned)), ByVal), Param("d", Ptr(Float(64)), ByVal)], Void, C, false),
         Extern("__p5_str_copy",   "__p5_str_copy",   [Param("dst", Ptr(Int(8, Unsigned)), ByVal), Param("len", Int(64, Signed), ByVal), Param("src", String, ByVal)], Void, C, false),
         Extern("__p5_cmp_mem",    "__p5_cmp_mem",    [Param("a", Ptr(Int(8, Unsigned)), ByVal), Param("b", Ptr(Int(8, Unsigned)), ByVal), Param("len", Int(64, Signed), ByVal)], Int(64, Signed), C, false),
         Extern("__p5_set_empty",  "__p5_set_empty",  [], Named("__p5_set"), C, false),
         Extern("__p5_set_elem",   "__p5_set_elem",   [Param("x", Int(64, Signed), ByVal)], Named("__p5_set"), C, false),
         Extern("__p5_set_range",  "__p5_set_range",  [Param("lo", Int(64, Signed), ByVal), Param("hi", Int(64, Signed), ByVal)], Named("__p5_set"), C, false),
         Extern("__p5_set_union",  "__p5_set_union",  [Param("a", Named("__p5_set"), ByVal), Param("b", Named("__p5_set"), ByVal)], Named("__p5_set"), C, false),
         Extern("__p5_set_inter",  "__p5_set_inter",  [Param("a", Named("__p5_set"), ByVal), Param("b", Named("__p5_set"), ByVal)], Named("__p5_set"), C, false),
         Extern("__p5_set_diff",   "__p5_set_diff",   [Param("a", Named("__p5_set"), ByVal), Param("b", Named("__p5_set"), ByVal)], Named("__p5_set"), C, false),
         Extern("__p5_set_in",     "__p5_set_in",     [Param("x", Int(64, Signed), ByVal), Param("s", Named("__p5_set"), ByVal)], Int(64, Signed), C, false),
         Extern("__p5_set_eq",     "__p5_set_eq",     [Param("a", Named("__p5_set"), ByVal), Param("b", Named("__p5_set"), ByVal)], Int(64, Signed), C, false),
         Extern("__p5_set_ne",     "__p5_set_ne",     [Param("a", Named("__p5_set"), ByVal), Param("b", Named("__p5_set"), ByVal)], Int(64, Signed), C, false),
         Extern("__p5_set_le",     "__p5_set_le",     [Param("a", Named("__p5_set"), ByVal), Param("b", Named("__p5_set"), ByVal)], Int(64, Signed), C, false),
         Extern("__p5_set_ge",     "__p5_set_ge",     [Param("a", Named("__p5_set"), ByVal), Param("b", Named("__p5_set"), ByVal)], Int(64, Signed), C, false),

         -- Standard header files
         Global("input",  Named("__p5_text"), None, false),
         Global("output", Named("__p5_text"), None, false),

         ..decls,

         Func(name="main", params=[], ret=Int(32, Signed),
              body=Block([
                Assign(Field(Ident("input"),  "p"), Call(Ident("__p5_std_input"),  [])),
                Assign(Field(Ident("output"), "p"), Call(Ident("__p5_std_output"), [])),
                Assign(Field(Ident("prd"),    "p"), Call(Ident("__p5_std_prd"),    [])),
                Assign(Field(Ident("prr"),    "p"), Call(Ident("__p5_std_prr"),    [])),
                Try(body, "__p5_exn", Nop),
                ExprStmt(Call(Ident("__p5_fini"), [])),
                Return(LitInt(0))
              ]),
              cc=C, linkage=Export)
       ])

prog_header_files =
  | "(" (ident sep+ ",") ")" -> None

section =
  | "label" (int_lit sep+ ",") ";"  -> None
  | "const" cs:const_def+           -> cs
  | "type"  ts:type_def+            -> ts
  | "var"   vs:var_group+           -> vs
  | fn:subprog_def                  -> fn

const_def =
  | name:ident "=" v:const_expr ";" -> ConstDecl(name, Infer, v)

const_expr =
  | "-" x:const_atom -> UnOp(Neg, x)
  | "+" x:const_atom -> UnOp(Pos, x)
  | x:const_atom     -> x

const_atom =
  | "(" e:const_expr ")" -> e
  | "true"               -> LitBool(true)
  | "false"              -> LitBool(false)
  | "nil"                -> LitNull
  | n:float_lit          -> LitFloat(n)
  | n:int_lit            -> LitInt(n)
  | s:string_lit         -> LitStr(s)
  | id:ident             -> Ident(id)

type_def =
  | name:ident "=" "packed"? "record" fs:field_list "end" ";"
    -> TypeStruct(name=name, fields=[..fs], packed=false)
  | name:ident "=" "(" items:(enum_item sep+ ",") ")" ";"
    -> TypeEnum(name, items)
  | name:ident "=" t:ty ";"
    -> TypeAlias(name, t)

enum_item =
  | name:ident -> EnumItem(name, None)

field_list =
  | fs:field_items v:variant_part? -> [..fs, ..v]

field_items =
  | f:field_group ";" rest:field_items -> [..f, ..rest]
  | f:field_group ";"?                 -> f
  | -> []

field_group =
  | !"case" !"end" !")" names:(word sep+ ",") ":" t:ty -> @FieldGroup(names, t)

variant_part =
  | "case" tag:word ":" t:ty "of" arms:(variant_arm sep+ ";" trailing)
    -> [FieldDecl(tag, t), FieldDecl("", UnionTy([..@FilterNonEmptyVariants(arms)]))]
  | "case" ty "of" arms:(variant_arm sep+ ";" trailing)
    -> [FieldDecl("", UnionTy([..@FilterNonEmptyVariants(arms)]))]

variant_arm =
  | (const_expr sep+ ",") ":" "(" fs:field_list? ")" -> @VariantArm(fs)

ty =
  | "^" t:ty                                              -> Ptr(t)
  | "packed"? "array" "[" dims:(dim_range sep+ ",") "]" "of" elem:ty
    -> @ArrayDims(dims, elem)
  | "packed"? "set" "of" set_base_ty                      -> Named("__p5_set")
  | "packed"? "record" fs:field_list "end"                -> StructTy([..fs], false)
  | "packed"? "file" "of" ty                              -> Named("__p5_text")
  | "(" items:(enum_item sep+ ",") ")"                    -> @InlineEnum(items)
  | lo:const_expr ".." hi:const_expr                      -> @SubrangeTy(lo, hi)
  | t:type_keyword                                        -> t
  | id:ident                                              -> Named(id)

set_base_ty =
  | const_expr ".." const_expr -> None
  | "(" (ident sep+ ",") ")"   -> None
  | type_keyword               -> None
  | ident                      -> None

dim_range =
  | lo:const_expr ".." hi:const_expr -> @Range(lo, hi)
  | "char"                           -> @Range(LitInt(0), LitInt(255))
  | "disprange"                      -> @Range(LitInt(0), Ident("displimit"))
  | id:ident                         -> @Range(LitInt(0), Ident(id))

var_group =
  | names:(ident sep+ ",") ":" t:ty ";" -> @GlobalGroup(names, t)

local_section =
  | "label" (int_lit sep+ ",") ";"  -> None
  | "const" cs:const_def+           -> cs
  | "type"  ts:type_def+            -> ts
  | "var"   vs:local_group+         -> vs
  | fn:subprog_def                  -> fn

local_group =
  | names:(ident sep+ ",") ":" t:ty ";" -> @LocalGroup(names, t)

param_list =
  | "(" ps:(param_group sep ";") ")" -> ps

param_group =
  | "var" names:(ident sep+ ",") ":" t:ty -> @ParamGroup(names, t, ByRef)
  | names:(ident sep+ ",") ":" t:ty       -> @ParamGroup(names, t, ByVal)

subprog_def =
  | "function" ident param_list? ":" ty ";" "forward" ";" -> None
  | "procedure" ident param_list? ";" "forward" ";"       -> None
  | "function" name:ident ps:param_list? ":" ret:ty ";"
    locals:local_section* body:compound ";"
    -> @PascalFunc(name, [..ps], ret, [..locals], body)
  | "procedure" name:ident ps:param_list? ";"
    locals:local_section* body:compound ";"
    -> Func(name=name, params=[..ps], ret=Void,
            body=Block([..locals, body]), cc=Internal, linkage=Private)

compound =
  | "begin" stmts:(stmt_opt sep ";") "end" -> Block(stmts)

stmt_opt =
  | s:stmt -> s
  |        -> Nop

stmt =
  | n:int_lit ":" s:stmt_opt                                    -> @LabeledStmt(n, s)
  | b:compound                                                  -> b
  | "if" c:expr "then" t:stmt_opt "else" e:stmt_opt             -> If(c, t, e)
  | "if" c:expr "then" t:stmt_opt                               -> If(c, t, Nop)
  | "while" c:expr "do" b:stmt_opt                              -> While(c, b)
  | "repeat" bs:(stmt_opt sep ";") "until" c:expr               -> @RepeatUntil(bs, c)
  | "for" v:ident ":=" lo:expr "to" hi:expr "do" b:stmt_opt     -> @ForTo(v, lo, hi, b)
  | "for" v:ident ":=" hi:expr "downto" lo:expr "do" b:stmt_opt -> @ForDownto(v, hi, lo, b)
  | "case" e:expr "of" arms:(case_arm sep+ ";" trailing) "end"  -> Switch(e, arms, Nop)
  | "with" ws:(expr sep+ ",") "do" b:stmt_opt                   -> @WithList(ws, b)
  | "goto" n:int_lit                                            -> @GotoNum(n)
  | "writeln" "(" args:(write_arg sep+ ",") ")"                 -> @WritelnArgs(args)
  | "writeln"                                                   -> ExprStmt(Call(Ident("__p5_wln"), [Field(Ident("output"), "p")]))
  | "write"   "(" args:(write_arg sep+ ",") ")"                 -> @WriteArgs(args)
  | "readln"  "(" args:(expr sep+ ",") ")"                      -> @ReadlnArgs(args)
  | "readln"                                                    -> ExprStmt(Call(Ident("__p5_rln"), [Field(Ident("input"), "p")]))
  | "read"    "(" args:(expr sep+ ",") ")"                      -> @ReadArgs(args)
  | "new"     "(" p:expr ("," expr)* ")"                        -> @PasNew(p)
  | "dispose" "(" p:expr ("," expr)* ")"                        -> @PasDispose(p)
  | "reset"   "(" f:expr ")"                                    -> ExprStmt(Call(Ident("__p5_rsf"), [Field(f, "p")]))
  | "rewrite" "(" f:expr ")"                                    -> ExprStmt(Call(Ident("__p5_rwf"), [Field(f, "p")]))
  | "get"     "(" f:expr ")"                                    -> ExprStmt(Call(Ident("__p5_get"), [Field(f, "p")]))
  | "put"     "(" f:expr ")"                                    -> ExprStmt(Call(Ident("__p5_put"), [Field(f, "p")]))
  | lhs:expr ":=" rhs:expr                                      -> @PasAssign(lhs, rhs)
  | e:expr                                                      -> ExprStmt(e)

write_arg =
  | e:expr ":" w:expr ":" f:expr -> @WArgWF(e, w, f)
  | e:expr ":" w:expr            -> @WArgW(e, w)
  | e:expr                       -> @WArg(e)

case_arm =
  | pats:(case_pat sep+ ",") ":" body:stmt_opt -> CaseArm(pats, body)

case_pat =
  | lo:const_expr ".." hi:const_expr -> CaseRange(lo, hi)
  | v:const_expr                     -> CaseVal(v)

set_elem =
  | lo:expr ".." hi:expr -> @SetRange(lo, hi)
  | e:expr               -> @SetSingle(e)

expr_atom =
  | "[" items:(set_elem sep ",") "]" -> @SetLit(items)
  | "(" e:expr ")"                   -> e
  | "true"                           -> LitBool(true)
  | "false"                          -> LitBool(false)
  | "nil"                            -> LitNull
  | n:float_lit                      -> LitFloat(n)
  | n:int_lit                        -> LitInt(n)
  | s:string_lit                     -> LitStr(s)
  | id:ident                         -> Ident(id)

rewrite
  -- 0. Disambiguate global type `constant` from nested procedure `constant`
  | TypeStruct("constant", fs, pk) -> TypeStruct("__ty_constant", fs, pk)
  | Named("constant")              -> Named("__ty_constant")

  -- 1. Declaration unpacking
  | @FieldGroup([], _) -> []
  | @FieldGroup([name, ..rest], t) ->
      [ FieldDecl(name, t), ..@FieldGroup(rest, t) ]

  | @GlobalGroup([], _) -> []
  | @GlobalGroup([name, ..rest], @InlineEnum(items)) ->
      [ TypeEnum($en, items), Global(name, Named($en), None, false), ..@GlobalGroup(rest, Named($en)) ]
  | @GlobalGroup([name, ..rest], t) ->
      [ Global(name, t, None, false), ..@GlobalGroup(rest, t) ]

  | @LocalGroup([], _) -> []
  | @LocalGroup([name, ..rest], @InlineEnum(items)) ->
      [ TypeEnum($en, items), Let(name, Named($en), None), ..@LocalGroup(rest, Named($en)) ]
  | @LocalGroup([name, ..rest], t) ->
      [ Let(name, t, None), ..@LocalGroup(rest, t) ]

  | @ParamGroup([], _, _) -> []
  | @ParamGroup([name, ..rest], t, mode) ->
      [ Param(name, t, mode), ..@ParamGroup(rest, t, mode) ]

  -- 2. Variant record arms (filter empty `()` arms)
  | @FilterNonEmptyVariants([]) -> []
  | @FilterNonEmptyVariants([@VariantArm(None), ..rest]) ->
      @FilterNonEmptyVariants(rest)
  | @FilterNonEmptyVariants([@VariantArm([]), ..rest]) ->
      @FilterNonEmptyVariants(rest)
  | @FilterNonEmptyVariants([@VariantArm(fs), ..rest]) ->
      [ FieldDecl("", StructTy([..fs], false)), ..@FilterNonEmptyVariants(rest) ]

  -- 3. Subrange types & multi-dimensional arrays
  | @SubrangeTy(LitStr(_), _) -> Int(8, Unsigned)
  | @SubrangeTy(_, _)         -> Int(64, Signed)

  | @ArrayDims([], elem) -> elem
  | @ArrayDims([@Range(lo, hi), ..rest], elem) ->
      ArrayRange(@ArrayDims(rest, elem), lo, hi)

  | @IndexList(base, []) -> base
  | @IndexList(base, [idx, ..rest]) ->
      @IndexList(Index(base, idx), rest)

  -- 4. Multi-record with: with a, b do s -> With(a, With(b, s))
  | @WithList([e], body) -> With(e, body)
  | @WithList([e, ..rest], body) -> With(e, @WithList(rest, body))

  -- 5. Labels & Goto (99 is interprocedural abort label in pcom.pas)
  | @LabeledStmt(99, s) -> s
  | @LabeledStmt(n, s)  -> Block([Label(concat("L_", n)), s])
  | @GotoNum(99)        -> Throw(LitInt(99))
  | @GotoNum(n)         -> Goto(concat("L_", n))

  -- 6. Function return convention: assigning to function's own name
  -- Place return slot in an inner Block after nested locals so nested functions
  -- calling the outer function recursively don't capture the return variable.
  | @PascalFunc(name, params, ret, locals, body) ->
      Func(name=name, params=params, ret=ret, cc=Internal, linkage=Private,
           body=Block([
             ..locals,
             Block([
               Let(name, ret, None),
               body,
               Return(Ident(name))
             ])
           ]))

  -- 7. Control flow desugaring
  | @RepeatUntil(stmts, cond) ->
      While(LitBool(true),
            Block([ ..stmts, If(cond, Break(None), Nop) ]))

  | @ForTo(v, lo, hi, body) ->
      Block([
        Let($cur, Int(64, Signed), @CharOrInt(lo)),
        Let($hi,  Int(64, Signed), @CharOrInt(hi)),
        Let($go,  Bool, BinOp(Le, Ident($cur), Ident($hi))),
        While(Ident($go),
              Block([
                Assign(Ident(v), Ident($cur)),
                If(BinOp(Eq, Ident($cur), Ident($hi)),
                   Assign(Ident($go), LitBool(false)),
                   Assign(Ident($cur), BinOp(Add, Ident($cur), LitInt(1)))),
                body
              ]))
      ])

  | @ForDownto(v, hi, lo, body) ->
      Block([
        Let($cur, Int(64, Signed), @CharOrInt(hi)),
        Let($lo,  Int(64, Signed), @CharOrInt(lo)),
        Let($go,  Bool, BinOp(Ge, Ident($cur), Ident($lo))),
        While(Ident($go),
              Block([
                Assign(Ident(v), Ident($cur)),
                If(BinOp(Eq, Ident($cur), Ident($lo)),
                   Assign(Ident($go), LitBool(false)),
                   Assign(Ident($cur), BinOp(Sub, Ident($cur), LitInt(1)))),
                body
              ]))
      ])

  -- 8. Set literals: [e1, e2..e3, ...] -> nested __p5_set_union calls
  | @SetLit([]) -> Call(Ident("__p5_set_empty"), [])
  | @SetLit([@SetSingle(e)]) ->
      Call(Ident("__p5_set_elem"), [Cast(Int(64, Signed), @CharOrInt(e))])
  | @SetLit([@SetRange(lo, hi)]) ->
      Call(Ident("__p5_set_range"), [Cast(Int(64, Signed), @CharOrInt(lo)),
                                     Cast(Int(64, Signed), @CharOrInt(hi))])
  | @SetLit([first, ..rest]) ->
      Call(Ident("__p5_set_union"), [@SetLit([first]), @SetLit(rest)])

  -- 9. Built-in standard functions
  | Call(Ident("eof"), [f])  -> BinOp(Ne, Call(Ident("__p5_eof"), [Field(f, "p")]), LitInt(0))
  | Call(Ident("eof"), [])   -> BinOp(Ne, Call(Ident("__p5_eof"), [Field(Ident("input"), "p")]), LitInt(0))
  | Call(Ident("eoln"), [f]) -> BinOp(Ne, Call(Ident("__p5_eln"), [Field(f, "p")]), LitInt(0))
  | Call(Ident("eoln"), [])  -> BinOp(Ne, Call(Ident("__p5_eln"), [Field(Ident("input"), "p")]), LitInt(0))
  | Call(Ident("chr"), [x])  -> Cast(Int(8, Unsigned), x)
  | Call(Ident("abs"), [x])  -> Intrinsic(Abs, [x])
  | Call(Ident("odd"), [x])  -> BinOp(Ne, BinOp(BitAnd, Cast(Int(64, Signed), x), LitInt(1)), LitInt(0))
  | Call(Ident("succ"), [x]) -> BinOp(Add, x, LitInt(1))
  | Call(Ident("pred"), [x]) -> BinOp(Sub, x, LitInt(1))

  -- 10. Write / Writeln / Read / Readln unpacking
  | @WriteArgs([@WArg(f), ..rest]) when f : Struct("__p5_text") ->
      Block([..@WriteItems(Field(f, "p"), rest)])
  | @WriteArgs(items) when items : _ ->
      Block([..@WriteItems(Field(Ident("output"), "p"), items)])

  | @WritelnArgs([@WArg(f), ..rest]) when f : Struct("__p5_text") ->
      Block([..@WriteItems(Field(f, "p"), rest),
             ExprStmt(Call(Ident("__p5_wln"), [Field(f, "p")]))])
  | @WritelnArgs(items) when items : _ ->
      Block([..@WriteItems(Field(Ident("output"), "p"), items),
             ExprStmt(Call(Ident("__p5_wln"), [Field(Ident("output"), "p")]))])

  | @WriteItems(_, []) -> []
  | @WriteItems(fp, [item, ..rest]) ->
      [ @WriteOne(fp, item), ..@WriteItems(fp, rest) ]

  | @ReadArgs([f, ..rest]) when f : Struct("__p5_text") ->
      Block([..@ReadItems(Field(f, "p"), rest)])
  | @ReadArgs(items) when items : _ ->
      Block([..@ReadItems(Field(Ident("input"), "p"), items)])

  | @ReadlnArgs([f, ..rest]) when f : Struct("__p5_text") ->
      Block([..@ReadItems(Field(f, "p"), rest),
             ExprStmt(Call(Ident("__p5_rln"), [Field(f, "p")]))])
  | @ReadlnArgs(items) when items : _ ->
      Block([..@ReadItems(Field(Ident("input"), "p"), items),
             ExprStmt(Call(Ident("__p5_rln"), [Field(Ident("input"), "p")]))])

  | @ReadItems(_, []) -> []
  | @ReadItems(fp, [v, ..rest]) ->
      [ @ReadOne(fp, v), ..@ReadItems(fp, rest) ]

  -- 11. Phase-2 Type-Guided Rewrites

  -- File buffer deref vs pointer deref
  | Deref(f) when f : Struct("__p5_text") ->
      Call(Ident("__p5_boot_peek"), [Field(f, "p")])

  -- new(p) / dispose(p)
  | @PasNew(p) when p : Ptr(E) ->
      Block([
        Assign(p, Cast(Ptr(E), Intrinsic(Alloc, [SizeOf(E)]))),
        ExprStmt(Intrinsic(MemZero, [p, SizeOf(E)]))
      ])
  | @PasDispose(p) when p : _ ->
      ExprStmt(Intrinsic(Free, [p]))

  -- ord(x)
  | Call(Ident("ord"), [x]) when x : String ->
      Cast(Int(64, Signed), Index(x, LitInt(0)))
  | Call(Ident("ord"), [x]) when x : _ ->
      Cast(Int(64, Signed), x)

  -- Char-or-int coercion for set elements & ranges
  | @CharOrInt(x) when x : String -> Index(x, LitInt(0))
  | @CharOrInt(x) when x : _      -> x

  -- Packed char array assignment from string literal (space-padded, NO NUL truncation!)
  | @PasAssign(lhs, rhs) when lhs : Array(Int(8, Unsigned)) and rhs : String ->
      ExprStmt(Call(Ident("__p5_str_copy"), [AddrOf(lhs), SizeOf(lhs), rhs]))
  | @PasAssign(lhs, rhs) when lhs : Int(8, Unsigned) and rhs : String ->
      Assign(lhs, Index(rhs, LitInt(0)))
  | @PasAssign(lhs, rhs) when lhs : _ ->
      Assign(lhs, rhs)

  -- Passing string literals to fixed char-array value params in pcom.pas (`restr`)
  | Call(Ident("strequri"), [s, b]) when s : String ->
      BlockExpr([
        Let($tmp, Named("restr"), None),
        ExprStmt(Call(Ident("__p5_str_copy"), [AddrOf(Ident($tmp)), SizeOf(Named("restr")), s]))
      ], Call(Ident("strequri"), [Ident($tmp), b]))

  | Call(Ident("strassvr"), [a, s]) when s : String ->
      BlockExpr([
        Let($tmp, Named("restr"), None),
        ExprStmt(Call(Ident("__p5_str_copy"), [AddrOf(Ident($tmp)), SizeOf(Named("restr")), s]))
      ], Call(Ident("strassvr"), [a, Ident($tmp)]))

  -- Read items (typed)
  | @ReadOne(fp, v) when v : Int(8, Unsigned) ->
      ExprStmt(Call(Ident("__p5_rdc"), [fp, AddrOf(v)]))
  | @ReadOne(fp, v) when v : Float(_) ->
      ExprStmt(Call(Ident("__p5_rdr"), [fp, AddrOf(v)]))
  | @ReadOne(fp, v) when v : _ ->
      ExprStmt(Call(Ident("__p5_rdi"), [fp, AddrOf(v)]))

  -- Write items (typed, with/without width & fraction)
  | @WriteOne(fp, @WArg(e)) when e : String ->
      ExprStmt(Call(Ident("__p5_boot_wrc_cstr_auto"), [fp, e]))
  | @WriteOne(fp, @WArgW(e, w)) when e : String ->
      ExprStmt(Call(Ident("__p5_boot_wrc_cstr"), [fp, e, Cast(Int(64, Signed), w)]))

  | @WriteOne(fp, @WArg(e)) when e : Array(Int(8, Unsigned)) ->
      ExprStmt(Call(Ident("__p5_wrs"), [fp, AddrOf(e), SizeOf(e), SizeOf(e)]))
  | @WriteOne(fp, @WArgW(e, w)) when e : Array(Int(8, Unsigned)) ->
      ExprStmt(Call(Ident("__p5_wrs"), [fp, AddrOf(e), Cast(Int(64, Signed), w), SizeOf(e)]))

  | @WriteOne(fp, @WArg(e)) when e : Int(8, Unsigned) ->
      ExprStmt(Call(Ident("__p5_wrc"), [fp, Cast(Int(64, Signed), e), LitInt(1)]))
  | @WriteOne(fp, @WArgW(e, w)) when e : Int(8, Unsigned) ->
      ExprStmt(Call(Ident("__p5_wrc"), [fp, Cast(Int(64, Signed), e), Cast(Int(64, Signed), w)]))

  | @WriteOne(fp, @WArg(e)) when e : Bool ->
      ExprStmt(Call(Ident("__p5_wrb"), [fp, Cast(Int(64, Signed), e), LitInt(5)]))
  | @WriteOne(fp, @WArgW(e, w)) when e : Bool ->
      ExprStmt(Call(Ident("__p5_wrb"), [fp, Cast(Int(64, Signed), e), Cast(Int(64, Signed), w)]))

  | @WriteOne(fp, @WArg(e)) when e : Float(_) ->
      ExprStmt(Call(Ident("__p5_wrr"), [fp, Cast(Float(64), e), LitInt(22)]))
  | @WriteOne(fp, @WArgW(e, w)) when e : Float(_) ->
      ExprStmt(Call(Ident("__p5_wrr"), [fp, Cast(Float(64), e), Cast(Int(64, Signed), w)]))
  | @WriteOne(fp, @WArgWF(e, w, fr)) when e : Float(_) ->
      ExprStmt(Call(Ident("__p5_wrf"), [fp, Cast(Float(64), e), Cast(Int(64, Signed), w), Cast(Int(64, Signed), fr)]))

  | @WriteOne(fp, @WArg(e)) when e : _ ->
      ExprStmt(Call(Ident("__p5_wri"), [fp, Cast(Int(64, Signed), e), LitInt(11)]))
  | @WriteOne(fp, @WArgW(e, w)) when e : _ ->
      ExprStmt(Call(Ident("__p5_wri"), [fp, Cast(Int(64, Signed), e), Cast(Int(64, Signed), w)]))

  -- Set operators vs arithmetic / relational operators
  | @PasAdd(a, b) when a : Struct("__p5_set") -> Call(Ident("__p5_set_union"), [a, b])
  | @PasAdd(a, b) when a : _                  -> BinOp(Add, a, b)

  | @PasSub(a, b) when a : Struct("__p5_set") -> Call(Ident("__p5_set_diff"), [a, b])
  | @PasSub(a, b) when a : _                  -> BinOp(Sub, a, b)

  | @PasMul(a, b) when a : Struct("__p5_set") -> Call(Ident("__p5_set_inter"), [a, b])
  | @PasMul(a, b) when a : _                  -> BinOp(Mul, a, b)

  | @PasIn(x, s) when x : String ->
      BinOp(Ne, Call(Ident("__p5_set_in"), [Cast(Int(64, Signed), Index(x, LitInt(0))), s]), LitInt(0))
  | @PasIn(x, s) when x : _ ->
      BinOp(Ne, Call(Ident("__p5_set_in"), [Cast(Int(64, Signed), x), s]), LitInt(0))

  -- Equality / Relational (Sets, Packed Char Arrays, Char vs 1-char String, Normal scalars)
  | @PasEq(a, b) when a : Struct("__p5_set") -> BinOp(Ne, Call(Ident("__p5_set_eq"), [a, b]), LitInt(0))
  | @PasEq(a, b) when a : Array(Int(8, Unsigned)) and b : Array(Int(8, Unsigned)) ->
      BinOp(Eq, Call(Ident("__p5_cmp_mem"), [AddrOf(a), AddrOf(b), SizeOf(a)]), LitInt(0))
  | @PasEq(a, b) when a : Int(8, Unsigned) and b : String -> BinOp(Eq, a, Index(b, LitInt(0)))
  | @PasEq(a, b) when a : String and b : Int(8, Unsigned) -> BinOp(Eq, Index(a, LitInt(0)), b)
  | @PasEq(a, b) when a : _ -> BinOp(Eq, a, b)

  | @PasNe(a, b) when a : Struct("__p5_set") -> BinOp(Ne, Call(Ident("__p5_set_ne"), [a, b]), LitInt(0))
  | @PasNe(a, b) when a : Array(Int(8, Unsigned)) and b : Array(Int(8, Unsigned)) ->
      BinOp(Ne, Call(Ident("__p5_cmp_mem"), [AddrOf(a), AddrOf(b), SizeOf(a)]), LitInt(0))
  | @PasNe(a, b) when a : Int(8, Unsigned) and b : String -> BinOp(Ne, a, Index(b, LitInt(0)))
  | @PasNe(a, b) when a : String and b : Int(8, Unsigned) -> BinOp(Ne, Index(a, LitInt(0)), b)
  | @PasNe(a, b) when a : _ -> BinOp(Ne, a, b)

  | @PasLe(a, b) when a : Struct("__p5_set") -> BinOp(Ne, Call(Ident("__p5_set_le"), [a, b]), LitInt(0))
  | @PasLe(a, b) when a : Array(Int(8, Unsigned)) and b : Array(Int(8, Unsigned)) ->
      BinOp(Le, Call(Ident("__p5_cmp_mem"), [AddrOf(a), AddrOf(b), SizeOf(a)]), LitInt(0))
  | @PasLe(a, b) when a : Int(8, Unsigned) and b : String -> BinOp(Le, a, Index(b, LitInt(0)))
  | @PasLe(a, b) when a : String and b : Int(8, Unsigned) -> BinOp(Le, Index(a, LitInt(0)), b)
  | @PasLe(a, b) when a : _ -> BinOp(Le, a, b)

  | @PasGe(a, b) when a : Struct("__p5_set") -> BinOp(Ne, Call(Ident("__p5_set_ge"), [a, b]), LitInt(0))
  | @PasGe(a, b) when a : Array(Int(8, Unsigned)) and b : Array(Int(8, Unsigned)) ->
      BinOp(Ge, Call(Ident("__p5_cmp_mem"), [AddrOf(a), AddrOf(b), SizeOf(a)]), LitInt(0))
  | @PasGe(a, b) when a : Int(8, Unsigned) and b : String -> BinOp(Ge, a, Index(b, LitInt(0)))
  | @PasGe(a, b) when a : String and b : Int(8, Unsigned) -> BinOp(Ge, Index(a, LitInt(0)), b)
  | @PasGe(a, b) when a : _ -> BinOp(Ge, a, b)

  | @PasLt(a, b) when a : Array(Int(8, Unsigned)) and b : Array(Int(8, Unsigned)) ->
      BinOp(Lt, Call(Ident("__p5_cmp_mem"), [AddrOf(a), AddrOf(b), SizeOf(a)]), LitInt(0))
  | @PasLt(a, b) when a : Int(8, Unsigned) and b : String -> BinOp(Lt, a, Index(b, LitInt(0)))
  | @PasLt(a, b) when a : String and b : Int(8, Unsigned) -> BinOp(Lt, Index(a, LitInt(0)), b)
  | @PasLt(a, b) when a : _ -> BinOp(Lt, a, b)

  | @PasGt(a, b) when a : Array(Int(8, Unsigned)) and b : Array(Int(8, Unsigned)) ->
      BinOp(Gt, Call(Ident("__p5_cmp_mem"), [AddrOf(a), AddrOf(b), SizeOf(a)]), LitInt(0))
  | @PasGt(a, b) when a : Int(8, Unsigned) and b : String -> BinOp(Gt, a, Index(b, LitInt(0)))
  | @PasGt(a, b) when a : String and b : Int(8, Unsigned) -> BinOp(Gt, Index(a, LitInt(0)), b)
  | @PasGt(a, b) when a : _ -> BinOp(Gt, a, b)

  -- Index with char literal or string literal
  | Index(base, idx) when idx : String ->
      Index(base, Index(idx, LitInt(0)))
