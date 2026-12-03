# `pirboot` — Declarative Frontend Bootstrapper Specification (`.pbl`)

**Version:** 0.1.0  
**Companion Specification:** [`docs/PIR.md`](./PIR.md) (PIR v1.0.0)

---

## 1. Purpose & Design Philosophy

`pirboot` is a zero-dependency, strict-C99 declarative compiler-front-end bootstrapper targeting **PIR v1.0.0 HIR**. Its goal is to compile presumed-valid source programs (especially Stage-0 self-hosted compilers and experimental languages) to verified PIR HIR using **only a C99 compiler** (`cc` → `pirc` + `pirboot`) and a human-readable **`.pbl` (PIR Bootstrap Language)** specification file.

Key design principles:

1. **PIR-Aligned Syntax:** Uses PIR's visual conventions (`//` comments, bareword keywords, `{ ... }` blocks, `->` arrows, `func` declarations, `@`/`%`/`.` PIR sigils inside quasiquotes) paired with concise ML/OCaml-style pattern matching.
2. **No Type-Checker Required (Only Type Propagation):** Skips static correctness proofs and error recovery, while providing scoped symbol tables, AST rewrites, and multi-pass lowering so typed PIR HIR (`add.i32` vs `fadd.f64`, `div_s` vs `div_u`, `field_ptr`, `byval`/`retbuf`) is emitted accurately.
3. **Real-World Bootstrap Features Built In:** Packrat PEG + Pratt operator precedence, case-insensitive lexing, nested comments, conditional-compilation directives (`{$IFDEF}`, `#ifdef`, `-D`), multi-file parsing (`parse_file`), and direct calls into portable C99 runtime shims.
4. **PIR Hygiene by Construction:** Built-in multi-stream PIR emission automatically hoists local `alloca`s to `.entry`, deduplicates module-level `type`/`sig`/`extern`/`data` declarations, generates deterministic `%t` / `.L` names, and guards against emitting instructions after block terminators.

---

## 2. Structure of a `.pbl` Specification

A `.pbl` file consists of top-level sections in any order:

```text
lexer { ... }         // Token regexes, skip/comment rules, keywords, case sensitivity
directives { ... }    // Optional conditional compilation directives ({$IFDEF}, #ifdef, etc.)
grammar { ... }       // Packrat PEG + Pratt operator-precedence rules -> AST nodes
rewrite { ... }       // Optional AST-to-AST desugaring patterns
table <name> = map | scoped_map
pipeline { ... }      // Ordered list of lowering passes to execute on the root AST
func <name>(...) -> { ... }   // Helper functions
rule <pass> <Pattern> -> { ... }  // Pattern-matched lowering / analysis rules
```

### 2.1. `lexer` Section

```text
lexer {
  case_insensitive false          // true for Pascal/Blaise/Ada; false by default
  skip /[\s]+/
  skip /\/\/[^\n]*/
  skip block("/*", "*/")          // non-nested delimited comment
  skip nested("{", "}")           // nested delimited comment

  token FLOAT  /[0-9]+\.[0-9]+([eE][+-]?[0-9]+)?(f32|f64)?/
  token INT    /0x[0-9a-fA-F]+[a-zA-Z0-9_]*|0b[01]+[a-zA-Z0-9_]*|[0-9]+[a-zA-Z0-9_]*/
  token STR    /"([^"\\]|\\.)*"/
  token CHAR   /'([^'\\]|\\.)*'/
  token IDENT  /[A-Za-z_][A-Za-z0-9_]*/

  keywords "fn", "let", "if", "else", "for", "return", "struct", "export"
}
```

* **Automatic Punctuation Registration:** Any non-identifier string literal referenced in `grammar` (e.g., `"=="`, `"::"`, `"..."`, `"+="`, `":="`) is automatically registered in the lexer and matched using **longest-match-first**.
* **Reserved vs. Soft Keywords:** Words listed in `keywords` are lexed as keyword tokens and never match `IDENT`. Alphabetic string literals appearing in `grammar` that are *not* in `keywords` act as **soft keywords** (matching `IDENT` with equal text, respecting `case_insensitive`).
* **Token Priority:** Directives (if configured) > skip/comments > longest-match among `token` regexes and punctuation literals (ties broken by declaration order; `token` rules earlier in `lexer` win over later ones).
* **Regex Subset:** Literals, `.` (any char except `\n`), `[abc]`, `[a-z]`, `[^...]`, `\s`, `\S`, `\d`, `\D`, `\w`, `\W`, `\n`, `\r`, `\t`, `\\`, `\/`, `*`, `+`, `?`, `|`, `(...)`.

### 2.2. `directives` Section (Conditional Compilation)

Supports real-world self-hosted compiler directives (such as Blaise's `{$IFDEF DARWIN}` / `{$ELSE}` / `{$ENDIF}` or C-style `#ifdef`):

```text
directives {
  prefix "{$"
  suffix "}"            // use "\n" for line-terminated directives like #ifdef
  case_insensitive true
  ifdef  "IFDEF"
  ifndef "IFNDEF"
  else   "ELSE"
  endif  "ENDIF"
  define "DEFINE"
  undef  "UNDEF"
}
```

* Evaluated directly inside the lexer with an arbitrary-depth conditional stack.
* Inactive branches skip all tokens (respecting nested comments/strings so directives inside comments are ignored, while still honoring nested `ifdef`/`ifndef`/`else`/`endif` directives).
* Symbols defined via CLI (`-D NAME` or `-D NAME=VALUE`) seed the directive table and are also readable in rules via `defined(name)` and `define_val(name)`.

### 2.3. `grammar` Section (Packrat PEG + Pratt Precedence)

Rules define ordered-choice Parsing Expression Grammars:

```text
grammar {
  start := decls:top_decl* -> Program(decls)

  top_decl := fn_decl | type_decl | global_decl

  fn_decl :=
    exp:"export"? "fn" name:IDENT "(" params:sep_end_by(param, ",") ")"
    ret:type_expr "=" body:block ";"
    -> Fn(exp, name, params, ret, body)

  expr := pratt(atom) {
    postfix 90: "(" args:sep_end_by(expr, ",") ")" -> Call($lhs, args)
    postfix 90: "." field:IDENT                    -> Field($lhs, field)
    postfix 90: "[" idx:expr "]"                   -> Index($lhs, idx)
    postfix 90: ":" ty:type_expr                   -> Cast($lhs, ty)
    prefix  80: "-" | "!" | "~" | "&" | "*"        -> UnOp($op, $rhs)
    left    70: "*" | "/" | "%"                    -> BinOp($op, $lhs, $rhs)
    left    60: "+" | "-"                          -> BinOp($op, $lhs, $rhs)
    left    50: "<<" | ">>"                        -> BinOp($op, $lhs, $rhs)
    left    40: "<" | "<=" | ">" | ">="            -> BinOp($op, $lhs, $rhs)
    left    35: "==" | "!="                        -> BinOp($op, $lhs, $rhs)
    left    20: "&&"                               -> LogicAnd($lhs, $rhs)
    left    10: "||"                               -> LogicOr($lhs, $rhs)
    right    5: "=" | "+=" | "-=" | "*=" | "/="    -> Assign($op, $lhs, $rhs)
  }
}
```

**PEG Operators:**

| Syntax | Meaning | Result |
| :--- | :--- | :--- |
| `"lit"` | Match literal punctuation, keyword, or soft keyword | Matched string |
| `TOKEN` | Match lexer token kind (`IDENT`, `INT`, `STR`, ...) | Token lexeme string |
| `rule` | Invoke grammar rule (packrat-memoized per `(rule, pos)`) | Rule result |
| `e1 e2` | Sequence | Last item (or `->` action) |
| `e1 \| e2` | Ordered choice (first match wins) | Matched branch result |
| `e?` | Optional | Result or `nil` |
| `e*` / `e+` | Zero-or-more / one-or-more | List |
| `sep_by(e, s)` / `sep_by1(e, s)` | Separated list (0+ / 1+) | List |
| `sep_end_by(e, s)` / `sep_end_by1(e, s)` | Separated list allowing optional trailing separator | List |
| `&e` / `!e` | Positive / negative lookahead (consumes nothing) | `nil` |
| `x:e` | Bind result of `e` to `x` for the branch's `->` action | Same as `e` |
| `-> expr` | Action constructing an AST node `Tag(a, b)`, list, map, or value | Action value |

**Pratt Operator Clauses:**

* `prefix <prec>: "op1" | "op2" -> expr` (binds `$op`, `$rhs`)
* `prefix <prec>: <peg_seq> -> expr` (binds `$rhs` after prefix PEG; or custom prefix expression)
* `postfix <prec>: <peg_seq> -> expr` (binds `$lhs` and all named captures)
* `left <prec>: "op1" | "op2" -> expr` (binds `$op`, `$lhs`, `$rhs`)
* `right <prec>: "op1" | "op2" -> expr` (binds `$op`, `$lhs`, `$rhs`)
* `infix_left <prec>: <peg_seq> -> expr` (general PEG infix, e.g., ternary `? t:expr : f:expr`)

Every constructed AST node automatically records source `file_id`, `line`, and `col` from the starting token of the match.

### 2.4. `rewrite` Section (AST Desugaring)

Optional bottom-up rewrite pass run after parsing and before `pipeline`:

```text
rewrite {
  CompoundAssign(op, lhs, rhs) -> Assign("=", lhs, BinOp(op, lhs, rhs))
}
```

### 2.5. Tables, Pipeline, Functions & Rules

* **Global tables:** `table name = map` (persistent key-value map).
* **Lexically scoped tables:** `table vars = scoped_map` (shadowed inside `scope { ... }`).
* **Pipeline:**
  ```text
  pipeline {
    pass collect_types
    pass collect_decls
    pass emit_module
  }
  ```
  Each `pass <name>` invokes `rule <name>` on the root AST node.
* **Rules & Pattern Matching:**
  Multiple `rule <mode> <Pattern> [when <guard>] -> <body_or_expr>` clauses are tried in top-to-bottom declaration order (just like OCaml `match` arms).
  Supported patterns:
  * `_` (wildcard)
  * `ident` (binds variable)
  * Literals (`42`, `"+"`, `true`, `false`, `nil`)
  * `Tag(p1, p2, ...)` (matches AST node tag and arity)
  * `[p1, p2, ...]` (matches fixed-length list) or `[head, ..tail]`
  * `p1 | p2` (or-pattern for literals/tags)

* **Dynamic Context:**
  `with ctx(key: val, ...) { ... }` pushes a scoped dynamic context frame readable via `ctx.key` (returns `nil` if unset). Ideal for loop `break`/`continue` labels, enclosing function return type, and `defer` stacks.

### 2.6. PIR Quasiquotes & Multi-Stream Emitter

All PIR emission targets a structured module builder with deterministic ordering:

| Construct | Behavior |
| :--- | :--- |
| `pir { ... }` | Interpolates `$(expr)` and appends PIR instruction(s) to the current basic block. Automatically ignores dead instructions after a terminator, and marks the current block terminated when emitting `ret`, `jmp`, `br`, `switch`, `trap`, `unreachable`, `tailcall`, `tailcall_indirect`, `invoke`, `invoke_indirect`, `resume`. |
| `pir_module { ... }` | Appends top-level PIR lines (`target`, `type`, `sig`, `global`, `data`, `tls`, `extern func`). |
| `pir_decl_once(key) { ... }` | Like `pir_module`, but emitted at most once per unique `key`. |
| `pir_func(header) { ... }` | Emits `<header> {\n.entry:\n ... }` with a dedicated `.entry` `alloca` buffer and block list. |
| `alloca_entry(pir_ty, align)` | Hoists `%sN = alloca <pir_ty>, align <align>` to `.entry` and returns `"%sN"`. |
| `alloca_bytes(nbytes, align)` | Hoists `%sN = alloca.ptr <nbytes>, align <align>` to `.entry` and returns `"%sN"`. |
| `label(lbl)` | Begins a new basic block `<lbl>:` (resets `terminated = false`). |
| `fallthrough(lbl)` | If current block is not terminated, emits `jmp <lbl>` and marks terminated. |
| `is_terminated()` | Returns `true` if the current basic block has already emitted a terminator. |
| `intern_str(bytes)` | Deduplicates and emits `@.str.N = data align 1 { ... }` (exact raw bytes), returns `"@.str.N"`. |
| `intern_cstr(bytes)` | Deduplicates and emits NUL-terminated `@.cstr.N = data align 1 { ..., 0 }`, returns `"@.cstr.N"`. |
| `fresh(prefix)` | Returns a unique deterministic identifier (`fresh("%t")` → `"%t0"`, `"%t1"`, ...). |

### 2.7. Built-In Standard Functions

* **Types & Conversion:** `is_nil`, `is_bool`, `is_int`, `is_float`, `is_str`, `is_list`, `is_map`, `is_node`, `to_str`, `parse_int`, `parse_float`, `fmt_f32_hex`, `fmt_f64_hex`, `node_tag`, `node_line`, `node_col`, `node_args`
* **Strings:** `len`, `substr`, `index_of`, `starts_with`, `ends_with`, `split`, `join`, `replace`, `lower`, `upper`, `unescape`, `escape_pir`, `decode_rune`, `ord`, `chr`, `hex`
* **Collections:** `push`, `pop`, `has`, `keys`, `del`, `slice`, `concat`, `reverse`
* **Bitwise / Math:** `bit_and`, `bit_or`, `bit_xor`, `bit_shl`, `bit_shr`, `bit_not`, `align_up`
* **Environment & Multi-File:** `target_triple`, `target_ptr_bytes`, `target_is_big_endian`, `defined`, `define_val`, `source_file`, `search_paths`, `file_exists`, `dir_of`, `join_path`, `parse_file`, `error`, `warn`, `eprint`

---

## 3. CLI Usage

```sh
# Emit PIR v1.0.0 HIR text from a language spec + source file(s):
./build/pirboot boot/hare.pbl tests/hare/01_arith_and_bits.ha -o /tmp/out.pir

# Pass -D defines, module search paths, target triple, and verify via pirc:
./build/pirboot boot/hare.pbl -D MAGIC_NUM=42 -I tests/hare \
    --target=aarch64-apple-darwin tests/hare/12_init_fini_and_defines.ha -o /tmp/t12.pir
./build/pirc --verify-hir /tmp/t12.pir
```
