-- Indentation-sensitive mini-language spec to test layout = Indented,
-- Defer LIFO semantics, case_sensitive = true, and C-style escapes.

language "indent-test"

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
  layout         = Indented
  line_comment   = "#"
  ident          = /[A-Za-z_][A-Za-z0-9_]*/
  int_lit        = /[0-9]+/
  string_lit     = '"' escape_c '"'
  keywords       = "def" "return" "if" "else" "while" "let" "defer" "true" "false"

types
  | "i32" -> Int(32, Signed)
  | "i64" -> Int(64, Signed)
  | "str" -> String

operators expr
  | 11 postfix : "(" args:(expr sep ",") ")" -> Call(lhs, args)
  |  9 left    : "*" -> BinOp(Mul, lhs, rhs)
  |  8 left    : "+" -> BinOp(Add, lhs, rhs)
               | "-" -> BinOp(Sub, lhs, rhs)
  |  7 non     : "<" -> BinOp(Lt, lhs, rhs)
               | "==" -> BinOp(Eq, lhs, rhs)

grammar start = module

module =
  | fns:func_def+
    -> Module([ ..fns ])

func_def =
  | "def" name:ident "(" ps:(param sep ",") ")" "->" ret:ty ":" NEWLINE INDENT body:stmt+ DEDENT
    -> Func(name=name, params=ps, ret=ret, body=Block(body), cc=C, linkage=Export)

param =
  | name:ident ":" t:ty -> Param(name, t, ByVal)

ty =
  | t:type_keyword -> t

stmt =
  | "let" name:ident "=" v:expr NEWLINE
    -> Let(name, Infer, v)
  | "defer" s:simple_stmt NEWLINE
    -> Defer(s)
  | "return" e:expr NEWLINE
    -> Return(e)
  | "while" c:expr ":" NEWLINE INDENT bs:stmt+ DEDENT
    -> While(c, Block(bs))
  | "if" c:expr ":" NEWLINE INDENT ts:stmt+ DEDENT "else" ":" NEWLINE INDENT es:stmt+ DEDENT
    -> If(c, Block(ts), Block(es))
  | "if" c:expr ":" NEWLINE INDENT ts:stmt+ DEDENT
    -> If(c, Block(ts), Nop)
  | s:simple_stmt NEWLINE
    -> s

simple_stmt =
  | lhs:expr "=" rhs:expr -> Assign(lhs, rhs)
  | e:expr                -> ExprStmt(e)

expr_atom =
  | "(" e:expr ")"  -> e
  | n:int_lit       -> LitInt(n)
  | s:string_lit    -> LitStr(s)
  | id:ident        -> Ident(id)
