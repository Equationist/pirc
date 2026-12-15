# PIR Metalanguage (PML) — Language Specification

**Version:** 1.0.0  
**Companion Specifications:** [`docs/PIR.md`](./PIR.md) (PIR v1.0.0 Master Specification), [`docs/PAL.md`](./PAL.md) (Platform Abstraction Layer), [`docs/PML_TUTORIAL.md`](./PML_TUTORIAL.md) (Step-by-Step Pascal-S Tutorial)  
**Reference Implementation:** `pirboot` (`src/boot/`)

---

## 1. Architectural Philosophy & Declarative Model

**PML** (PIR Metalanguage) is a **strictly declarative** compiler specification language consumed by `pirboot` to translate source programs directly into verified **PIR v1.0.0 HIR** without hand-writing a lexer, parser, AST, semantic analyzer, or code generator in C.

PML is intentionally **not** an imperative scripting language:
- There are **no mutable variables**, **no assignments**, **no loops**, **no side effects**, and **no imperative control-flow statements** inside a `.pml` specification.
- Every `.pml` file consists solely of declarative specifications: semantic policy switches, token/regex definitions, Pratt operator precedence tables, packrat PEG grammar rules, static AST tree templates, and fixed-point algebraic term-rewriting rules.
- All compilation is **100% deterministic**: strings are deterministically interned, arena-allocated, and emitted without pointer-address ordering dependencies.

### 1.1. The Five-Stage `pirboot` Pipeline

```text
Source file(s)
   │
   ▼  Stage 1: Lexer             Driven by `lexer`, `policy`, `types`, and harvested symbols
TokenStream
   │
   ▼  Stage 2: PEG + Pratt       Packrat-memoized parser driven by `grammar` + `operators`
Raw AST (Core IL + @Sugar)
   │
   ▼  Stage 3: Structural        Top-down fixed-point rewriting of structural `rewrite` rules
   │           Rewriter & Hoist  (unguarded + `==`/`!=` guards), plus hoisting of `Lambda` & nested decls
   ▼  Stage 4: Sema & Typed      Declaration collection, type/layout resolution, bottom-up
   │           Rewriter          type-guarded `when` rewriting, and post-rewrite hoisting
Core IL AST                      Verified invariant: ZERO @Sugar nodes remain
   │
   ▼  Stage 5: PIR Emitter       Lowers Core IL + `policy` directly to PIR v1.0.0 HIR text
PIR v1.0.0 HIR (.pir)  ──▶  pirc (--verify-hir / --interp / -S / -c)
```

---

## 2. Lexical Structure of `.pml` Files

A `.pml` file is UTF-8 text tokenized according to the following rules:

* **Whitespace:** Spaces, tabs (`\t`), carriage returns (`\r`), and newlines (`\n`) separate tokens and are otherwise insignificant.
* **Comments:** `--` begins a line comment extending to the end of the line.
* **Identifiers:** `[A-Za-z_][A-Za-z0-9_]*`.
  * In templates and patterns, identifiers starting with an **uppercase letter** (`Add`, `Signed`, `Internal`, `Export`, `ByRef`) represent **Core IL constructors** (if matching a schema name in §11) or **enum tags**.
  * Identifiers starting with a **lowercase letter** (`lhs`, `body`, `t`) represent **capture variable references** (except boolean literals `true`, `false` and the template combinator `concat(...)`).
* **Sugar Node Identifiers (`@Name`):** `@` followed by `[A-Za-z_][A-Za-z0-9_]*` denotes a user-defined `@Sugar` AST node.
* **Precedence Qualifiers (`@N`):** `@` followed by digits `[0-9]+` attaches a minimum Pratt precedence to a grammar rule reference (e.g., `expr@8`).
* **Hygienic Gensyms (`$name`):** `$` followed by `[A-Za-z_][A-Za-z0-9_]*` generates a unique interned identifier scoped to a single template instantiation (see §9.4).
* **String Literals (`"..."`):** Double-quoted strings supporting escapes `\n`, `\r`, `\t`, `\\`, `\"`, `\'`, `\0`.
* **Character Literals (`'c'`):** Single-quoted single character supporting escapes `\n`, `\r`, `\t`, `\\`, `\'`, `\"`.
* **Regex Literals (`/.../`):** Slash-delimited anchored regular expressions used in `lexer` (`ident`, `int_lit`, `float_lit`, `token <name>`); `\/` escapes a literal slash.
* **Numeric Literals:** Optional leading `-` followed by decimal digits (`42`, `-1`) or decimal floats (`3.14`).
* **Punctuators:** `|`, `->`, `..`, `??`, `==`, `!=`, `=`, `:`, `,`, `(`, `)`, `[`, `]`, `?`, `*`, `+`, `&`, `!`.

---

## 3. Top-Level Structure & Modular `include`

A `.pml` specification is a sequence of top-level sections and directives in any order (though placing `policy` and `lexer` before `types`/`grammar` ensures `case_sensitive` is active when keywords and type names are canonicalized):

| Header | Purpose |
| :--- | :--- |
| `language "<name>"` | Declares the language name emitted in the PIR header comment. |
| `include "<rel/path.pml>"` | Parses and merges another `.pml` file into the current specification. |
| `policy` | Semantic lowering switches (§4). |
| `lexer` | Source tokenization specification (§5). |
| `types` | Surface type-keyword to Core IL type mappings (§6). |
| `operators <name> [atom = <rule>]` | Pratt operator precedence table (§7). |
| `grammar [start = <rule>]` | Packrat PEG grammar rules (§8). |
| `rewrite` | Structural and type-guarded algebraic rewrite rules (§10). |

### 3.1. `include` Resolution & Composition

* Relative paths in `include "sub/ops.pml"` resolve relative to the directory of the file containing the `include` directive; absolute paths are used verbatim.
* Nesting depth is bounded at `16` to prevent cyclic includes.
* All additive sections (`lexer` keywords/comments/strings, `types`, `operators`, `grammar`, `rewrite`) **append** cleanly across multiple sections and included files, and all collected punctuation symbols are merged and sorted longest-first after loading completes.

---

## 4. The `policy` Section

The `policy` section sets global language semantics as `key = Value` pairs:

| Key | Allowed Values | Default | Semantic Effect |
| :--- | :--- | :--- | :--- |
| `case_sensitive` | `true`, `false` | `true` | When `false`, identifiers, keywords, type names, fields, and symbols are canonicalized to lowercase during lexing, matching, and semantic lookup. |
| `int_overflow` | `Wrap`, `Trap`, `Unsafe` | `Wrap` | Selects PIR flags on `BinOp(Add\|Sub\|Mul)`: default wrapping (no flag), `[trap_s]`/`[trap_u]`, or `[unsafe_s]`/`[unsafe_u]`. |
| `int_div` | `Trap`, `Wrap`, `Unsafe` | `Trap` | Selects PIR flags on `BinOp(Div\|Rem)`: default trapping (no flag), `[wrap]`, or `[unsafe]`. |
| `shift_oob` | `Mask`, `Trap`, `Unsafe` | `Mask` | Selects PIR flags on `BinOp(Shl\|Shr\|ShrU)`: default modulo-width masking (no flag), `[trap]`, or `[unsafe]`. |
| `default_cc` | `Internal`, `C` | `Internal` | Default calling convention for `Func` and `FuncTy` when `cc` is omitted (`Extern` defaults to `C`). |
| `aggregate_pass` | `ByValue`, `ByRef` | `ByValue` | Default aggregate parameter passing semantics. |
| `string_repr` | `CStr`, `Slice`, `Pascal`, `Blaise` | `CStr` | `CStr`: NUL-terminated `ptr` (`strlen`/`strcmp`). `Slice`: fat `(ptr, iptr)` struct aggregate with `.ptr`/`.len`, `memcmp` comparison, and `%.*s` printing. `Pascal`: 256-byte length-prefixed `ShortString` (`array(256, i8)`, byte 0 = length `0..255`, 1-based chars `s[1..len]`). |
| `array_base` | `Zero`, `Explicit` | `Zero` | `Zero`: 0-based `Array(elem, len)`. `Explicit`: honors `ArrayRange(elem, lo, hi)` lower bounds on indexing (automatically subtracting `lo`). |
| `implicit_widen` | `true`, `false` | `true` | When `true`, integer arithmetic on sub-32-bit types widens to at least 32 bits (`i32`/`u32`). |
| `auto_deref_field` | `true`, `false` | `false` | When `true`, `Field(p, f)` on a `Ptr(Struct)` or `Ptr(Union)` automatically dereferences `p` before accessing field `f`. |
| `logical_ops` | `StrictBool`, `Truthy` | `StrictBool` | `StrictBool`: `LogAnd`/`LogOr` short-circuit on `Bool` and fall back to bitwise ops on integers; `LogNot` complements non-`Bool` ints (Pascal/Modula-2 style). `Truthy`: `LogAnd`/`LogOr`/`LogNot` always coerce any scalar, pointer, or float operand to `Bool` (`!= 0`/`!= null`) with short-circuiting (C-like). |
| `implicit_zero_arg_call` | `true`, `false` | `true` | When `true`, referencing a 0-parameter function identifier automatically calls it (Pascal/Modula-2/Oberon). When `false`, it evaluates to the function pointer value (C-like). |
| `array_decay` | `true`, `false` | `false` | When `true`, fixed `Array(T, N)` values decay automatically to `Ptr(T)` in pointer coercions, pointer arithmetic, varargs calls, and truthiness tests (C-like). |
| `switch_break` | `true`, `false` | `false` | When `true`, bare `Break(None)` inside a `Switch` exits the `Switch` instead of the enclosing loop, while `Continue(None)` still targets the enclosing loop (C/D/Go style). |
| `legacy_pascal_builtins` | `true`, `false` | `true` | Gates built-in Pascal fallback calls (`writeln`, `write`, `inc`, `dec`, etc.) when no matching declaration exists. Set `false` for C-like specs to rely strictly on `Extern` and `Intrinsic`. |
| `struct_tags_are_types` | `true`, `false` | `true` | Controls whether `TypeStruct`/`TypeUnion`/`TypeEnum` names automatically register as parse-time `type_name`s alongside `TypeAlias`. Set `false` for C where `struct Foo` lives in the tag namespace and only `typedef` (`TypeAlias`) introduces a bare `type_name`. |

---

## 5. The `lexer` Section

The `lexer` section configures how `pirboot` scans source files into tokens:

```pml
lexer
  layout                  = Free | Indented | Newlines
  preprocess              = None | C | Pascal
  ignore_system_includes  = false
  octal_leading_zero      = false
  concat_adjacent_strings = false
  line_continue           = "\\"
  line_comment            = "//"
  block_comment           = "/*" .. "*/" [nested]
  token lifetime          = /'[a-z][a-z0-9_]*/
  token upper_id          = /[A-Z][A-Za-z0-9_]*/
  ident                   = /[A-Za-z_][A-Za-z0-9_]*/
  int_lit                 = /[0-9]+#[0-9A-Fa-f_]+#|0[xX][0-9A-Fa-f_]+|0[bB][01_]+|0[oO][0-7_]+|[0-9][0-9A-Fa-f_]*[Hh]|[0-9][0-9_]*/
  float_lit               = /[0-9]+\.[0-9]+([eE][+-]?[0-9]+)?/
  string_lit              = '"' escape_c '"'
  raw_string_lit          = '`' .. '`'
  char_lit                = '\'' escape_c '\''
  keywords                = "fn" "let" "if" "else" "while" "return"
```

### 5.1. Declarative Preprocessing, Layout Modes & Lexer Flags

* **`preprocess = None | C | Pascal` (default `None`):** Runs a strictly declarative source preprocessor before lexing:
  * `C`: Supports `#include "..."` / `#include <...>` (searching relative to the current file and CLI `-I` paths), object-like and function-like `#define` (with `#` stringification, `##` token pasting, and hide-set recursion prevention), `#undef`, `#ifdef`/`#ifndef`/`#if`/`#elif`/`#else`/`#endif` (with `defined(...)` and full integer constant expression evaluation), `#error`, `#pragma`/`#line`, `\` line continuations, and predefined `__PIRBOOT__`, `__LINE__`, `__FILE__` plus CLI `-D` macros.
  * `Pascal`: Supports case-insensitive `{$I file}` / `{$INCLUDE file}`, `{$DEFINE NAME}`, `{$UNDEF NAME}`, `{$IFDEF NAME}` / `{$IFNDEF NAME}` / `{$ELSE}` / `{$ENDIF}`.
* **`ignore_system_includes = true | false`:** When `true` under `preprocess = C`, missing `#include <...>` system headers (not found in `-I` directories) are skipped instead of failing.
* **`octal_leading_zero = true | false`:** When `true`, integer literals beginning with `0` followed by octal digits (e.g., `0755`, `010`) parse in base 8 (C-style).
* **`concat_adjacent_strings = true | false`:** When `true`, consecutive `TOK_STRING` tokens (`"hello " "world"`) are concatenated into one `TOK_STRING` preserving embedded `\0` bytes.

* **`Free` (default):** All spaces, tabs, `\r`, and `\n` are skipped.
* **`Indented`:** Tracks an indentation stack (tabs expand to 4 spaces). Blank lines and comment-only lines are ignored.
  * When leading indentation increases at the start of a logical line, emits `INDENT`.
  * When indentation decreases, emits one `DEDENT` per popped level.
  * End of a non-empty logical line emits `NEWLINE` (deduplicated after `NEWLINE`/`INDENT`).
  * Inside balanced `(...)` or `[...]`, `NEWLINE`/`INDENT`/`DEDENT` generation is automatically suspended so multi-line expressions and parameter lists need no line-continuation markers.
  * At end-of-file, any open indentation levels are flushed with trailing `NEWLINE` and `DEDENT` tokens before `EOF`.
* **`Newlines`:** Emits deduplicated `NEWLINE` tokens on line breaks outside balanced `(...)` and `[...]` (plus a trailing `NEWLINE` before `EOF`), **without** tracking indentation or emitting `INDENT`/`DEDENT`. Ideal for Go-, Swift-, Ruby-, Lua-, or BASIC-style newline-terminated grammars.
* **`line_continue = "<str>"`:** When `<str>` (typically `"\\"`) is followed by optional spaces/tabs and a newline (`\r?\n`), the continuation marker and newline are skipped completely without emitting `NEWLINE` or triggering indentation tracking. If `<str>` is not followed by end-of-line, it falls through normally as an ordinary token.

### 5.2. Comments

* Up to 8 `line_comment = "<prefix>"` entries may be declared.
* Up to 8 `block_comment = "<open>" .. "<close>" [nested]` entries may be declared. Adding `nested` tracks comment nesting depth cleanly (e.g., Modula-2 `(* ... *)`, Rust `/* ... */`, Pascal `{ ... }`).

### 5.3. Anchored Regex Subset (`ident`, `int_lit`, `float_lit`, `token`)

`pirboot`'s built-in lexer regex engine supports:
* Literals, `.` (any non-newline char), escapes `\d` (digit), `\w` (`[A-Za-z0-9_]`), `\s` (whitespace), `\<char>`
* Character classes `[a-z0-9_]` and negated classes `[^...]`
* Quantifiers `*`, `+`, `?` (greedy with backtracking)
* Grouping `(...)` and alternation `|` (longest match wins)

**Defaults & Parsing Rules:**
* `ident` defaults to `/[A-Za-z_][A-Za-z0-9_]*/`.
* `int_lit` defaults to `/0[xX][0-9A-Fa-f]+|[0-9]+/`. Underscores (`_`) are stripped before conversion. Supported integer bases:
  * Hexadecimal: `0x`/`0X`/`$` prefix, or Modula-2/Intel trailing `H`/`h` suffix (`0FFH`, `1Ah`)
  * Binary: `0b`/`0B`/`%` prefix
  * Octal: `0o`/`0O` prefix
  * Ada based literals: `<base>#<digits>#` for any base `2..36` (e.g. `16#FF#`, `2#1010_0101#`)
  * Decimal: all other integer literals
* `float_lit` is checked **before** `int_lit`. When omitted, the built-in float scanner matches `<digits>.<digits>[eE[+-]<digits>]` and `<digits>[eE[+-]<digits>]` while **never** consuming `..` range tokens (so `1..10` lexes cleanly as `1`, `..`, `10`!).
* **Custom Declarative Tokens (`token <name> = /regex/`):** Up to 32 named custom tokens may be declared in `lexer` (e.g., Rust lifetimes `/'[a-z][a-z0-9_]*/`, Haskell/ML uppercase constructors `/[A-Z][A-Za-z0-9_]*/`, Zig builtins `/@[A-Za-z_][A-Za-z0-9_]*/`, PHP/Ruby sigils `/\$[A-Za-z_][A-Za-z0-9_]*/`).
  * Custom tokens are tried in declaration order and emit `TOK_CUSTOM`, matched directly by `<name>` in `grammar` and `operators` (producing `NODE_STR`).
  * If a custom token match begins with `[A-Za-z_]`, exact `keywords`, `types` entries, and strictly longer `ident` matches still take precedence so keywords and maximal-munch identifiers are never split.

### 5.4. String and Character Literals

* **`string_lit = <open> <escape_mode> <close>`:** Up to 8 string specs (including `raw_string_lit`) may be declared; longer opening delimiters are tried first (so `"""` matches before `"`).
  * `escape_c`: Standard C escapes `\n`, `\r`, `\t`, `\a`, `\b`, `\f`, `\v`, `\\`, `\"`, `\'`, `\?`, 1–3 digit octal `\0`..`\377`, hex `\xHH`, and Unicode `\uXXXX` (UTF-8 encoded).
  * `escape_pascal`: Doubled closing quote (`''` → `'`), plus adjacent Pascal `#NN` / `#$HH` character codes (e.g., `'hello'#10'world'`).
  * `escape_raw`: No escape processing; newlines are permitted verbatim.
* **`raw_string_lit = <open> .. <close>`:** Shorthand for an `escape_raw` string spec supporting both single-char (`'` `` ` `` `'`) and multi-char (`"\"\"\"" .. "\"\"\""`) delimiters.
* **`char_lit = <quote> <escape_mode> <quote>` (Fallback-Safe):** Produces `TOK_CHAR` only when a single character or valid escape sequence closes with `<quote>` on the same line (e.g., `'A'`, `'\n'`, `'\x41'`, `''''`). Otherwise it falls through without error to custom tokens or punctuators, enabling `'a'` character literals to coexist seamlessly with Rust `'outer:` lifetimes, Ada `Arr'First` attributes, ML `'a` type variables, and Lisp `'(...)` quotes.

### 5.5. Keywords, Contextual Keywords & Auto-Collected Symbols

* Words listed in `keywords = "..." "..."` are lexed as `TOK_KEYWORD` and **cannot** match the `ident` PEG atom.
* Words appearing in `types` (and not in `keywords`) are lexed as `TOK_TYPE_KW`.
* Any word used as a string literal `"foo"` in `grammar` or `operators` **without** listing `"foo"` in `keywords` acts as a **contextual (soft) keyword**: literal `"foo"` matches `TOK_IDENT` (respecting `case_sensitive`), while `ident` still accepts `foo` in identifier positions.
* All non-word string literals in `grammar` and `operators` (e.g., `:=`, `<>`, `..`, `+=`, `>>>`, `.*`, `->`) are **automatically collected**, deduplicated, and sorted longest-first for greedy tokenization.

### 5.6. Tokenization Priority Order

At each source position, the lexer matches in strict order:
1. Indentation / whitespace / `line_continue` (`LAYOUT_INDENTED`, `LAYOUT_NEWLINES`, or `LAYOUT_FREE`)
2. Line comments, then block comments
3. String literals (`string_lits`, longest open delimiter first)
4. Fallback-safe character literal (`char_lit`, if single char/escape closes on same line)
5. Custom regex tokens (`token <name> = /regex/`, in declaration order)
6. Float literal (`float_lit` or range-safe default)
7. Integer literal (`int_lit`)
8. Identifier / keyword / type keyword (`ident` regex, classified against `keywords` and `types`)
9. Longest-matching auto-collected punctuator/operator (`TOK_SYM`)
10. Fallback single-character symbol (`TOK_SYM`)

---

## 6. The `types` Section

The `types` section maps surface type names to Core IL type templates:

```pml
types
  | "integer" -> Int(32, Signed)
  | "real"    -> Float(64)
  | "boolean" -> Bool
  | "char"    -> Int(8, Unsigned)
  | "string"  -> String
```

* Every entry is matched by the built-in PEG atom `type_keyword` (evaluating its template directly to the corresponding Core IL `NODE_TY_*` node).
* Every entry is also automatically registered as `SYM_TYPE` in the global semantic scope so `SizeOf`, `AlignOf`, `Low`/`High`, and `is_type` guards recognize built-in type names uniformly alongside user-defined structs, enums, unions, and aliases.

---

## 7. The `operators` Section (Pratt Precedence Climbing)

An `operators` section defines a Pratt expression parser rule:

```pml
operators expr [atom = primary]
  | <prec> <assoc> : <peg_seq> -> <tmpl>
                   | <peg_seq> -> <tmpl>
```

* If `atom = <rule>` is omitted, the parser looks for `<name>_atom` (e.g., `expr_atom`), falling back to `atom` or `primary`.
* Multiple `operators` tables with distinct names may exist in one specification — for example, a second `operators ty atom = ty_atom` table cleanly parses postfix (`T*`, `T[]`) and right-associative (`T -> R`) type syntax without left recursion!
* Precedence `<prec>` is a non-negative integer (clamped to `0..63` for packrat memoization); **higher numbers bind tighter**.

### 7.1. Associativity Modes

| Associativity | Bound Variables | RHS Min Precedence | Behavior |
| :--- | :--- | :--- | :--- |
| `prefix` | `rhs` (+ PEG captures) | `prec` | Tried before the atom rule; supports right-recursive chaining (`--x`, `not not b`). |
| `postfix` | `lhs` (+ PEG captures) | *(none)* | Repeatedly attaches to the right of `lhs` (`f(x)`, `a[i]`, `p.f`, `x as T`, `a[lo..hi]`). |
| `left` | `lhs`, `rhs` (+ PEG captures) | `prec + 1` | Left-associative infix (`a - b - c` → `(a - b) - c`). |
| `right` | `lhs`, `rhs` (+ PEG captures) | `prec` | Right-associative infix or mixfix/ternary (`a ? b : c ? d : e`). |
| `non` | `lhs`, `rhs` (+ PEG captures) | `prec + 1` | Non-associative: forbids another operator at the **same** precedence `prec` (rejects `a < b < c`), while still allowing lower-precedence operators (accepts `a < b && c < d`). |

### 7.2. Precedence-Parameterized Calls (`expr@prec`)

Any PEG rule may invoke an operator table at a specific minimum precedence using `expr@N`:
```pml
| lhs:expr@8 "=" rhs:expr -> Assign(lhs, rhs)
```
Calls to `(op_table, min_prec, pos)` are packrat-memoized in `O(1)` amortized time.

---

## 8. The `grammar` Section (Packrat PEG)

The `grammar` section declares the entry rule (`start = <rule>`) and ordered-choice PEG rules:

```pml
grammar start = program

rule_name =
  | <peg_seq> -> <tmpl>
  | <peg_seq> -> <tmpl>
```

A single-arm rule may omit the leading `|`. Every `(rule_id, token_pos)` parse attempt is packrat-memoized for guaranteed linear-time backtracking.

### 8.1. Built-In PEG Token Atoms

| Atom | Matches | Produced AST Value |
| :--- | :--- | :--- |
| `ident` | `TOK_IDENT` | `NODE_STR` (token text) |
| `word` | `TOK_IDENT` or `TOK_TYPE_KW` | `NODE_STR` (useful for field/method names that may share a type name) |
| `int_lit` | `TOK_INT` | `NODE_INT` (`ival`) |
| `float_lit` | `TOK_FLOAT` | `NODE_FLOAT` (`fval`) |
| `string_lit` | `TOK_STRING` | `NODE_STR` (unescaped text, exact byte length in `ival`) |
| `char_lit` | `TOK_CHAR` | `NODE_INT` (byte code `0..255`) |
| `type_keyword` | `TOK_TYPE_KW` (or keyword in `types`) | Evaluated Core IL type node from `types` |
| `type_name` | `TOK_IDENT` matching a previously declared `TypeAlias` (and `TypeStruct`/`TypeUnion`/`TypeEnum` when `struct_tags_are_types = true`) | `NODE_STR` (enables declarative C `typedef` disambiguation, with automatic backtrack rollback and epoch-tagged packrat memoization) |
| `INDENT` | `TOK_INDENT` | `NODE_NONE` |
| `DEDENT` | `TOK_DEDENT` | `NODE_NONE` |
| `NEWLINE` | `TOK_NEWLINE` | `NODE_NONE` |
| `EOF` | `TOK_EOF` (does not consume) | `NODE_NONE` |
| `<custom_token>` | `TOK_CUSTOM` declared by `token <name> = /regex/` | `NODE_STR` (matched token text) |

### 8.2. PEG Combinators & Capture Semantics

| Syntax | Meaning | Result Value |
| :--- | :--- | :--- |
| `"lit"` | Exact token match (`TOK_IDENT`, `TOK_KEYWORD`, `TOK_TYPE_KW`, or `TOK_SYM`; respects `case_sensitive`) | `NODE_STR` |
| `rule` / `expr@N` | Invoke grammar rule or Pratt table at `min_prec = N` | Rule's evaluated template |
| `name:e` | Bind result of `e` to capture variable `name` (valid in the arm's `-> <tmpl>`) | Same as `e` |
| `e1 e2 ...` | Sequence | Last non-literal sub-result (or last result if all literals) |
| `(e1 \| e2)` | Ordered choice (first succeeding alternative wins) | Winning alternative's result |
| `e?` | Optional (0 or 1) | Result of `e`, or `NULL` if absent |
| `e*` / `e+` | Zero-or-more / one-or-more (guards against zero-width infinite loops) | `NODE_LIST` of matched items |
| `(e sep d [trailing])` | 0+ items separated by `d` (string literal or any PEG atom, e.g. `("," \| ";")` or `NEWLINE`); optional `trailing` consumes a final dangling `d` | `NODE_LIST` |
| `(e sep+ d [trailing])` | Same as `sep`, requiring at least 1 item (alias: `sep_plus`) | `NODE_LIST` |
| `&e` / `!e` | Zero-width positive / negative lookahead | `NULL` (does not advance position) |

---

## 9. Static Tree Templates

Static tree templates are shared across `types`, `operators`, `grammar`, and `rewrite` right-hand sides. They construct AST nodes purely declaratively:

### 9.1. Literals, Variables, and Tags
* **Strings:** `"main"` → `NODE_STR`
* **Integers / Floats / Booleans:** `0`, `3.14`, `true`, `false` → `NODE_INT` / `NODE_FLOAT` / `NODE_BOOL`
* **Lowercase capture variable:** `body` → value bound to `body` (or `NULL` if unbound optional)
* **Uppercase enum tag:** `Signed`, `Unsigned`, `Add`, `ByVal`, `ByRef`, `Internal`, `C`, `Export`, `Private`, `Extern` → `NODE_TAG` (unless an uppercase `when`-guard variable is bound in scope: `Struct(T)`/`Union(T)`/`Enum(T)` bind a `NODE_STR` name, while bare type variables like `E` in `Slice(E)` bind a `NODE_TY_*` type node!)

### 9.2. Constructors (Positional & Named Slots)
* **Core IL Node:** `Func(name=n, params=ps, ret=r, body=b, cc=Internal, linkage=Private)` or positional `BinOp(Add, lhs, rhs)`. Omitted slots default to `NULL`.
* **Sugar Node:** `@ForTo(v, lo, hi, body)` — arbitrary tag name and positional arity.

### 9.3. Lists & Universal Splicing (`..`)
* `[a, b, c]` constructs a `NODE_LIST`.
* `..expr` inside `[ ... ]` **universally splices** `expr`:
  * If `expr` is `NULL` or `NODE_NONE`: inserts nothing.
  * If `expr` is a `NODE_LIST`: recursively flattens all elements into the enclosing list.
  * Otherwise: appends `expr` as a single element.

### 9.4. Hygienic Fresh Identifiers (`$name`)
* `$cur`, `$hi`, `$p` generate fresh unique interned identifiers of the form `__g<id>_<name>`.
* Within a **single** template evaluation, every occurrence of `$cur` resolves to the **same** fresh name; separate rule applications (such as nested `for` loops) receive distinct `<id>` values, guaranteeing complete hygiene.

### 9.5. Pure Template Combinators (`??` and `concat`)
* **Optional Coalescing (`a ?? b`):** Evaluates `a`; if `a` is `NULL` or `NODE_NONE` (such as an omitted `ret:("->" ty)?` capture), evaluates and returns `b`.
* **Symbol / String Composition (`concat(a, b, ...)`):** Concatenates the string representations of `NODE_STR`, `NODE_TAG`, `NODE_IDENT`, `NODE_INT`, and `NODE_LIT_STR` arguments into a single interned `NODE_STR` (e.g., `concat(owner, "__", meth)`).
* **Grouping:** `(tmpl)` may parenthesize any template expression.

---

## 10. The Algebraic `rewrite` Engine

The `rewrite` section defines pure tree-to-tree transformation rules:

```pml
rewrite
  | <pattern> -> <tmpl>
  | <pattern> when <guard> [and <guard2> ...] -> <tmpl>
```

### 10.1. Two-Phase Fixed-Point Execution & Hoisting

1. **Phase 1 — Structural Rewriting (Unguarded & `==`/`!=`-Only Rules):**
   * Runs immediately after parsing, before semantic analysis.
   * Executes all rules that have no `:` type-shape guard (both unguarded rules and rules using only structural `when a == pat` / `when a != pat` guards).
   * Traverses the AST top-down; the first matching rule replaces the node, then recurses and flattens nested `NODE_LIST`s / strips `NODE_NONE`s inside lists.
   * Repeats until a fixed point is reached (limit: `512` iterations; non-terminating rewrite loops report an error).
2. **Hoisting Pass (`boot_hoist_nested`):**
   * Automatically hoists non-capturing `Lambda(params, ret, body, cc)` expressions to module-level `Private` functions (`__lambda_N`), replacing each lambda expression with `AddrOf(Ident("__lambda_N"))`.
   * Also lifts any nested `Func`, `TypeStruct`, `TypeUnion`, `TypeEnum`, `TypeAlias`, or `ConstDecl` declarations placed inside a `Block` or `BlockExpr` up to `Module.decls` (replacing them in-place with `Nop`).
3. **Declaration Collection (`sema_collect_decls`):**
   * Collects top-level structs, unions, enums, constants, type aliases (multi-pass for out-of-order chains), globals, externs, and functions, and computes target memory layouts.
4. **Phase 2 — Type-Aware Rewriting (`:` Type-Guarded Rules):**
   * Runs if any rule carries a `when x : TypePat` guard (which may also be chained with `and y == pat` / `and y != pat`).
   * Traverses the AST bottom-up while maintaining lexical scopes (`Func` and `Lambda` parameters, `Block`, `BlockExpr`, `Let`, `Try` catch variables) so expression types and symbol kinds are exact.
   * After each typed rewrite iteration that changes the tree, Phase 1 structural rewriting re-runs automatically on any newly synthesized `@Sugar` nodes. Repeats to fixed point (limit: `128` iterations), followed by a second hoisting pass for any `Lambda` or nested declaration generated during Phase 2.
5. **Post-Rewrite Verification Invariant:**
   * `boot_verify_no_sugar` walks the entire tree and rejects any remaining `@Sugar` node with source line and column diagnostics.

### 10.2. Pattern Syntax

| Pattern | Matches |
| :--- | :--- |
| `_` | Any node (wildcard) |
| `x` (lowercase) | Any node, binding `x`. Repeating `x` in the same pattern requires structural equality (`nodes_equal`) |
| `"str"`, `42`, `true`, `false`, `Tag` | Exact literal or enum tag match |
| `None` | `NULL` or `NODE_NONE` |
| `Node(p1, p2)` / `Node(slot=p)` | Core IL node (unspecified slots act as `_`) |
| `@Sugar(p1, p2)` | Sugar node with exact tag and arity |
| `[]`, `[p1, p2]` | Exact-length list match |
| `[head, ..tail]`, `[..init, last]`, `[first, ..mid, last]`, `[.._]` | List pattern with a single `..rest` (or `.._`) slice at **any** position (prefix, middle, or suffix); `rest` binds the middle `NODE_LIST` |

### 10.3. `when` Guards (Structural `==`/`!=` & Type-Shape / Symbol-Kind)

A `when` clause may conjoin any mix of structural and type guards with `and` (`when x : Int and y != LitInt(0)`):

* **Structural Comparison Guards (Phase 1 when no `:` guard is present):**
  * `when v == <pat>` — succeeds iff the node bound to `v` matches `<pat>` (including another bound pattern variable, e.g., `when a == b`, or a constructor/literal pattern like `when last == Return(_)`).
  * `when v != <pat>` — succeeds iff the node bound to `v` does **not** match `<pat>` (e.g., `when a != b`, `when last != Return(_)`).
* **Type-Shape & Symbol-Kind Guards (`when v : <type_pat>`, Phase 2):**
  Within `<type_pat>`, `|` denotes disjunction, `!` denotes negation, and `(...)` groups sub-patterns:

| Type / Symbol Pattern | Matches | Binds |
| :--- | :--- | :--- |
| `_` | Any type | — |
| `Void`, `Bool`, `String`, `FuncTy` | Exact type kind | — |
| `Int` / `Int(bits, sign)` | `TY_INT` or `TY_IPTR`; optional `bits` (`8`\|`16`\|`32`\|`64`\|`128`\|`_`) and `sign` (`Signed`\|`Unsigned`\|`_`) | — |
| `Float` / `Float(bits)` | `TY_FLOAT`; optional `bits` (`16`\|`32`\|`64`\|`_`) | — |
| `Numeric` | `Int` or `Float` | — |
| `Aggregate` | `Struct` (including tuples), `Union`, `Array`, or `Slice` | — |
| `Scalar` | `Bool`, `Int`, `IPtr`, `Float`, `Ptr`, `Enum`, or `FuncTy` | — |
| `Ptr(P)`, `Slice(P)`, `Array(P)` | Pointer / slice / array whose element matches `P` (omit `(P)` for any element) | Binds inside `P` |
| `Struct`, `Struct(T)`, `Struct("Name")` | Struct type (optionally matching exact name or binding struct name to `T`) | `T` → `NODE_STR` |
| `Union`, `Union(T)`, `Union("Name")` | Union type | `T` → `NODE_STR` |
| `Enum`, `Enum(T)`, `Enum("Name")` | Enum type | `T` → `NODE_STR` |
| `E` (bare type variable) | Any resolved type; converts it back to a usable Core IL `NODE_TY_*` AST node (usable in `SizeOf(E)`, `Cast(E, v)`, `Let("x", E, ...)`, `Ptr(E)`) | `E` → `NODE_TY_*` |
| `is_type` | Symbol resolves to `SYM_TYPE` (or node is already a `NODE_TY_*`) | — |
| `is_func` | Symbol resolves to `SYM_FUNC` | — |
| `is_const` | Symbol resolves to `SYM_CONST` or `SYM_ENUM_VAL` | — |
| `is_var` | Symbol resolves to `SYM_VAR`, `SYM_PARAM`, or `SYM_GLOBAL` | — |
| `P1 \| P2` | Disjunction (first matching branch keeps its bindings) | Winning branch |
| `!P` | Negation (succeeds iff `P` fails; does not leak bindings) | — |

---

## 11. Complete Core IL Reference

Every `.pml` specification ultimately lowers source programs to the fixed, typed **Core IL**, which `pirboot` emits directly into PIR v1.0.0 HIR.

### 11.1. Top-Level Declarations

| Constructor | Slots (Positional Order) | Semantics & PIR Lowering |
| :--- | :--- | :--- |
| `Module` | `decls` (list) | Root AST node of a compilation unit. |
| `Namespace` | `name`, `imports` (list of `ImportAlias` / `ImportFrom`), `decls` (list) | Scoped module/namespace: merges split interface/implementation units sharing `name` (e.g. `.DEF` + `.MOD`), mangles top-level declarations (and enum items) as `<name>__<decl>`, rewrites intra-module references while respecting lexical scopes, resolves `alias.sym` / `Qual(alias, sym)` via `ImportAlias` and unqualified imports (plus enum items) via `ImportFrom`, and flattens into the enclosing `Module`. |
| `ImportAlias` | `alias`, `target` | Maps an imported namespace alias to its canonical module name inside `Namespace`. |
| `ImportFrom` | `target`, `name` | Imports an unqualified symbol (and its enumerators, if `name` is a `TypeEnum`) from namespace `target` into the current `Namespace`. |
| `Func` | `name`, `params`, `ret`, `body`, `cc`, `linkage` | Defines a function (`name` may be `Str` or `Qual(owner, meth)` mangled as `owner__meth`). `cc`: `Internal`\|`C`; `linkage`: `Private`\|`Export`. Aggregate returns use hidden `%__ret` (`retbuf(@T)` for `cc "c"`, `ptr` for `cc "internal"`). Scalar params spill to entry-block `alloca`s so parameters are assignable. |
| `Extern` | `name`, `link`, `params`, `ret`, `cc`, `varargs` | Declares an external procedure (`.proc extern @<link> (...) : <ret>, cc "c"`). `varargs`: `true`\|`false`. |
| `Param` | `name`, `ty`, `mode` | Function parameter. `mode`: `ByVal` (default) or `ByRef` (passed as `ptr`, lvalue-bound at call sites). |
| `TypeStruct` | `name`, `fields` (list of `FieldDecl`), `packed` (`bool`), `base` (optional) | Emits `.type @Name, struct` (or `packed`) ... `.endtype` with target-accurate C or packed layout; when `base` is provided, inherits all fields of the base struct as a layout-compatible prefix. |
| `TypeUnion` | `name`, `fields` (list of `FieldDecl`) | Emits `.type @Name, union` ... `.endtype` (all fields at offset 0). |
| `TypeAlias` | `name`, `ty` | Defines a named type alias (resolved via multi-pass fixed point for out-of-order chains). |
| `TypeEnum` | `name`, `items` (list of `EnumItem`), `base` (optional), `scoped` (optional bool) | Enum type (defaults to 32-bit signed `Int(32, Signed)`, or custom integer `base`); defines enumerators in global scope unless `scoped=true`. Both scoped and unscoped enums support qualified `EnumName.Item` (`Field`/`Qual`) access in runtime and constant expressions. |
| `EnumItem` | `name`, `val` | Enumerator declaration (`val` may be `None` or a constant integer expression). |
| `FieldDecl` | `name`, `ty` | Struct or union field declaration. An empty `""` or `None` name declares an **anonymous embedded** `struct`/`union` whose inner fields are transparently accessible on the enclosing aggregate (supporting C11 anonymous unions and overlapping Pascal variant records). |
| `Global` | `name`, `ty`, `init`, `is_const`, `linkage` | Module global (`Private` prefixes `g_`; `Export`/`Extern` preserves exact symbol; `ty` may be `Infer` or unsized `Array(elem, Infer)`). Supports full recursive constant initializers: scalars, floats, strings, `StructLit`, `TupleLit`, nested `ArrayLit`, char arrays from `LitStr`, `SliceLit`, `STR_PASCAL`, function pointers, and `&global`/`&arr[k]`/`&obj.field` pointer relocations with constant offsets. |
| `ConstDecl` | `name`, `ty`, `val` | Compile-time constant (`Infer` infers type from `val`); folded into constant expressions (`Array` bounds, `CaseVal`/`CaseRange`, `EnumItem`) and materialized inline as PIR `const`. |
| `Asm` | `text` (`str`) | Module-level verbatim assembly emitted as PIR `.asm "..."`. |

*(Note: `Func`, `TypeStruct`, `TypeUnion`, `TypeEnum`, `TypeAlias`, and `ConstDecl` may also appear inside a `Block` or `BlockExpr` and are automatically hoisted to module scope. Nested `Func`s that read or mutate enclosing function parameters or locals automatically synthesize a stack-allocated display frame with `Defer`-based save/restore, supporting arbitrary nesting depth and recursion.)*

### 11.2. Statements

| Constructor | Slots | Semantics & PIR Lowering |
| :--- | :--- | :--- |
| `Block` | `stmts` (list) | Introduces a lexical scope; runs any `Defer` statements registered in this block in LIFO order on normal exit. |
| `Let` | `name`, `ty`, `init` | Local variable allocated via hoisted entry-block `alloca`. If `ty` is `Infer`, inferred from `init`; if `ty` is unsized `Array(elem, Infer)`, length is inferred from `ArrayLit` or `LitStr`. If `ty` is an explicit `Array` or `TupleTy`/`Struct` and `init` is `ArrayLit`/`TupleLit`, elements are coerced and stored directly into the slot. If `init` is `None`, zero-initialized (`memset` for aggregates, `0`/`0.0`/`null` for scalars). |
| `StaticLet` | `name`, `ty`, `init` | Function-local persistent variable automatically hoisted to a uniquely mangled `Private` module-level `Global` with lexical-scope reference rewriting (C `static` locals / Pascal typed local `const`). |
| `If` | `cond`, `then`, `else` | Coerces `cond` to `Bool`, emits `br` + merge block (`else` may be `Nop`/`None`). |
| `While` | `cond`, `body` | Condition-tested loop with `Break`/`Continue` targets. |
| `Labeled` | `label`, `stmt` | Attaches a label to a `While` loop (supports labeled `Break(lbl)` and `Continue(lbl)`) or any `Block`/statement (supports labeled `Break(lbl)`). |
| `Label` / `Goto` | `name` | Function-local unstructured jump target (`Label`) and transfer (`Goto`), automatically unwinding any active `Defer`s from inner scopes. |
| `Switch` | `expr`, `arms` (list of `CaseArm`), `default` | Integer/enum scrutinees emit native PIR `switch.i64` supporting discrete values (`CaseVal`) and inclusive ranges (`CaseRange(lo, hi)`). String scrutinees emit chained `strcmp`/`memcmp` comparisons. When `policy switch_break = true`, bare `Break(None)` exits the `Switch`. |
| `CaseArm` | `pats` (list), `body` | One branch of a `Switch`. |
| `CaseVal` / `CaseRange` | `expr` / `lo`, `hi` | Constant value or inclusive `lo..hi` range pattern for `CaseArm`. |
| `Fallthrough` | *(none)* | Inside a `Switch` `CaseArm`, jumps directly to the next arm (or `default` block). |
| `Assign` | `lhs`, `rhs` | Evaluates `lhs` as an addressable lvalue and stores `rhs` (`memcpy` for aggregates, coerced `store` for scalars, honoring packed `align 1`). |
| `ExprStmt` | `expr` | Evaluates `expr` for side effects and discards its value. |
| `Return` | `expr` | Evaluates `expr` (or loads `result` if bare `Return(None)` inside a non-void function with a local `result` variable), runs all active `Defer`s in LIFO order, copies aggregate return to `%__ret` if needed, and emits `ret`. |
| `Break` / `Continue` | `label` | Jumps to matching enclosing labeled loop/block (or innermost loop if `label` is `None`), unwinding all intermediate `Defer`s. |
| `Defer` | `stmt` | Registers `stmt` for LIFO execution when leaving the enclosing block (via fallthrough, `Return`, `Break`, `Continue`, or `Throw`). |
| `With` | `expr`, `body` | Opens a named struct/record (or pointer-to-struct) expression's fields into lexical scope for `body`, evaluating `expr`'s address once on entry and supporting nested `With` blocks. |
| `Try` | `body`, `exn`, `catch` | Structured exception handler: user/indirect calls inside `body` emit PIR `invoke` / `invoke_indirect` unwinding to the catch landing pad, which binds `exn: Ptr(Void)` and executes `catch`. Link native binaries with `runtime/pir_rt.c`. |
| `Throw` | `expr` | Raises an exception (coercing non-pointers via `inttoptr.ptr`). Inside an enclosing `Try`, runs defers down to the `Try` and jumps to its catch pad; otherwise runs all defers and emits PIR `resume`. |
| `Trap` | *(none)* | Emits PIR `trap` (unconditional abort terminator). |
| `Assert` | `cond` | Emits `cmp_eq.i8 %cond, 0` followed by PIR `trap_if`. |
| `VolatileStore` | `ptr`, `val` | Emits PIR `store.<T> %val, %ptr, align <n> [volatile]` (or `memcpy ... [volatile]` for aggregates) for MMIO / hardware registers. |
| `Nop` | *(none)* | No-operation statement. |

### 11.3. Expressions

| Constructor | Slots | Semantics & PIR Lowering |
| :--- | :--- | :--- |
| `BinOp` | `op` (tag), `lhs`, `rhs` | Binary operations (§11.5). Short-circuiting `LogAnd`/`LogOr` on `Bool` operands; bitwise on integers. String `+` concatenates; string comparisons use `strcmp` (`CStr`) or `memcmp`+length (`Slice`). Pointer `+/-` uses `elem_ptr`. |
| `UnOp` | `op` (tag), `rhs` | `Neg` (`neg`/`fneg`), `Pos` (no-op), `LogNot` (`cmp_eq.i8 0` on `Bool`, `not` on int), `BitNot` (`not`). |
| `Ternary` | `cond`, `then`, `else` | Short-circuiting conditional expression supporting both scalars and aggregates. |
| `BlockExpr` | `stmts` (list), `result` | Scoped statement sequence returning the value of `result` (runs block `Defer`s after evaluating `result`). Enables hygienic expression-level desugaring (`sqr(x)`, `++x`). |
| `Lambda` | `params`, `ret`, `body`, `cc` | Non-capturing anonymous function (`body` may be a `Block` or a single expression). Hoisted to a `Private` function `@__lambda_N` and replaced with `AddrOf(Ident("__lambda_N"))` (safe for 0-arg thunks and `call_indirect`). |
| `Call` | `callee`, `args` (list) | Direct call (`call`/`invoke`), indirect function-pointer call (`call_indirect`/`invoke_indirect` with auto-deduplicated `.sig @__sig_N`), or Pascal-style built-in/type-cast call. If a local variable shadows a global function name (e.g., Pascal-S return variable `Fact := k * Fact(k - 1)`), calls resolve to the global function cleanly unless the local variable itself holds a function pointer. |
| `Intrinsic` | `op` (tag), `args` (list) | Language-agnostic declarative intrinsics (§11.6). |
| `Field` | `base`, `field` | Struct/union field access (`field_ptr`), slice `.ptr`/`.len`, or `STR_SLICE` `.ptr`/`.len`. Honors `auto_deref_field`. |
| `TupleGet` | `base`, `index` | Positional field access (`field_ptr`) on a tuple or struct by constant integer index (`0`, `1`, ...). Honors `auto_deref_field`. |
| `Index` | `base`, `idx` | Indexes `Array` (subtracting `arr_lo`), `Ptr`, `Slice`, or `String` (`elem_ptr`). |
| `SliceExpr` | `base`, `lo`, `hi` | Subslices an `Array`, `Slice`, `Ptr`, or `String` into `Slice(elem)` (`lo == None` → `0`; `hi == None` → container length). |
| `Deref` / `AddrOf` | `expr` | Dereferences a pointer / takes the address of an lvalue (materializing rvalues to a stack slot if needed). |
| `VolatileLoad` | `ptr` | Emits PIR `load.<T> %ptr, align <n> [volatile]` for MMIO / volatile memory reads. |
| `Cast` / `BitCast` | `ty`, `expr` | Numeric/pointer coercion (`sext`, `zext`, `trunc`, `fpext`, `fptrunc`, `sitofp`, `uitofp`, default-saturating `fptosi`/`fptoui`, `ptrtoint`, `inttoptr`) vs. zero-cost PIR `bitcast`. |
| `SizeOf` / `AlignOf` | `arg` | Compile-time `i64` byte size or alignment of a type node, type identifier, or expression. |
| `OffsetOf` | `ty`, `field` | Compile-time `i64` byte offset of `field` inside `ty` (including through anonymous embedded `struct`/`union` fields); usable in constant expressions. |
| `AssignExpr` | `lhs`, `rhs` | Expression-valued assignment: evaluates `lhs` lvalue once, stores coerced `rhs`, and returns the stored value. |
| `CompoundAssign` | `op` (tag), `lhs`, `rhs` | Single-evaluation compound assignment (`Add`, `Sub`, `Mul`, `Div`, `Rem`, `BitAnd`, `BitOr`, `BitXor`, `Shl`, `Shr`, `ShrU`, including pointer `Add`/`Sub`): evaluates `lhs` address once, updates it in place, and returns the new value. |
| `StepExpr` | `op` (tag), `lhs` | Single-evaluation increment/decrement expression (`PreInc`, `PostInc`, `PreDec`, `PostDec`) supporting integers, floats, and pointers (`elem_ptr`). |
| `Qual` | `prefix`, `name` | Qualified symbol (`owner__name`) for methods and namespaced routines. |
| `Ident` | `name` | Identifier lookup: local scopes (including implicit `self.<field>` inside methods when a `self: Ptr(Struct)` parameter is in scope), then global scope (constants, enums, globals, functions). |
| `LitInt`, `LitFloat`, `LitStr`, `LitChar`, `LitBool`, `LitNull` | `val` (none for `LitNull`) | Scalar & string literals. |
| `ArrayLit` | `elems` (list) | Stack-allocated fixed array initialized element-by-element (also usable as constant global initializer). |
| `StructLit` | `ty`, `fields` (list) | Zero-initializes a struct/union slot and assigns named `FieldInit(name, val)` or positional fields. |
| `FieldInit` | `name`, `val` | Named field initializer inside `StructLit`. |
| `TupleLit` | `elems` (list) | Stack-allocated anonymous tuple struct (`@__tuple_N`) initialized element-by-element (stored directly with coercion when initializing a typed `Let` or `Return`). |
| `SliceLit` | `elem`, `ptr`, `len` | Constructs a `(ptr, iptr)` `Slice(elem)` struct value. |

### 11.4. Type Expressions

| Constructor | Slots | Resolved Type |
| :--- | :--- | :--- |
| `Void` / `Bool` / `String` | *(none)* | `TY_VOID`, `TY_BOOL` (`i8`), `TY_STRING` (`ptr` or `(ptr, iptr)` slice struct) |
| `Int` | `bits` (`8`\|`16`\|`32`\|`64`\|`128`), `sign` (`Signed`\|`Unsigned`) | Fixed-width integer (`i8`..`i128`) |
| `IPtr` | `sign` (`Signed`\|`Unsigned`) | Target pointer-width integer (PIR `iptr`) |
| `Float` | `bits` (`16`\|`32`\|`64`) | IEEE 754 `f16`, `f32`, or `f64` |
| `Ptr` | `elem` | Typed pointer (PIR `ptr`) |
| `Array` | `elem`, `len` (const expr or `Infer`) | 0-based fixed array `array(len, elem)` (use `Infer` or `None` to infer length from an `ArrayLit` or `LitStr` initializer) |
| `ArrayRange` | `elem`, `lo`, `hi` (const exprs) | Explicit-bound array `array(hi - lo + 1, elem)` with lower bound `lo` |
| `Slice` | `elem` | Fat slice struct (`@__slice_<elem>` with fields `ptr`, `iptr`) |
| `Named` | `name` | Lookup `SYM_TYPE` in scope |
| `FuncTy` | `params` (list of types or `Param`), `ret`, `cc` | First-class function pointer type |
| `TupleTy` | `elems` (list of types) | Auto-deduplicated anonymous tuple struct (`@__tuple_N`, fields `_0`, `_1`, ...) |
| `StructTy` | `fields` (list of `FieldDecl`), `packed` (`bool`) | Auto-deduplicated anonymous inline struct (`@__anon_s_N`) |
| `UnionTy` | `fields` (list of `FieldDecl`) | Auto-deduplicated anonymous inline union (`@__anon_u_N`) |
| `TypeOf` | `expr` | Resolves to the inferred type of `expr` |
| `Infer` | *(none)* | Inferred from initializer expression |

### 11.5. `BinOp` Tag Reference

| Category | Tags |
| :--- | :--- |
| **Policy-Checked Arithmetic** | `Add`, `Sub`, `Mul`, `Div`, `Rem`, `FDiv` (always `fdiv.f64`) |
| **Explicit Overflow Overrides** | `AddWrap`, `SubWrap`, `MulWrap` (default wrapping, no flag), `AddTrap`, `SubTrap`, `MulTrap` (`[trap_s]`/`[trap_u]`) |
| **Bitwise & Shifts** | `BitAnd`, `BitOr`, `BitXor`, `Shl`, `Shr` (arithmetic for signed, logical for unsigned), `ShrU` (always logical `shr`), `RotL`, `RotR` |
| **Min / Max** | `Min`, `Max` |
| **Logical** | `LogAnd`, `LogOr` (short-circuiting on `Bool`; bitwise on integers) |
| **Comparisons** | `Eq`, `Ne`, `Lt`, `Le`, `Gt`, `Ge` |

### 11.6. `Intrinsic(op, args)` Reference

| Tag | Arity | Return Type | PIR / Runtime Lowering |
| :--- | :---: | :--- | :--- |
| `Abs` | 1 | `typeof(x)` | `abs.<I>` or `fabs.<F>` |
| `Sqrt` | 1 | `f64` | `fsqrt.f64` |
| `Floor`, `Ceil`, `Round` | 1 | `i64` | `floor`/`ceil`/`round.f64` + `fptosi.i64` (default saturating) |
| `Trunc` | 1 | `i64` | `fptosi.i64` (default saturating) |
| `Min`, `Max` | 2 | common arith | `min_s`/`min_u`/`fmin`, `max_s`/`max_u`/`fmax` |
| `Clz`, `Ctz`, `PopCnt`, `BSwap`, `BitRev` | 1 | `typeof(x)` | `clz`, `ctz`, `popcnt`, `bswap`, `bitrev` |
| `RotL`, `RotR` | 2 | `typeof(x)` | `rotl`, `rotr` |
| `Len` | 1 | `i64` | Constant `arr_len` (`Array`), `.len` (`Slice`/`STR_SLICE`), or `@strlen` (`CStr`) |
| `Low`, `High` | 1 | `i64` | Array lower/upper index bound or integer type min/max |
| `Print`, `Println` | N | `void` | Typed `@printf` dispatch (plus `@putchar(10)` for `Println`) |
| `Alloc` / `Realloc` / `Free` | 1 / 2 / 1 | `ptr` / `ptr` / `void` | `@malloc` / `@realloc` / `@free` |
| `MemZero` / `MemCopy` / `MemMove` / `MemCmp` | 2 / 3 / 3 / 3 | `void` / `void` / `void` / `i32` | PIR `memset` / `memcpy` / `memmove` / `@memcmp` |
| `Exit` | 1 | `void` | `@exit(code)` |
| `IntToStr` / `FloatToStr` | 1 | `String` | `@malloc` + `@snprintf` (returns `CStr` or `STR_SLICE`) |
| `StrToInt` / `StrToFloat` | 1 | `i64` / `f64` | `@strtol(..., 10)` / `@strtod` |
| `ArgCount` / `ArgStr` | 0 / 1 | `i32` / `String` | Synthesizes `@__boot_argc`/`@__boot_argv` capture in `@main` |

---

## 12. `pirboot` CLI & Multi-File Compilation

```text
Usage: pirboot <spec.pml> <source> [<source2> ...] [options]
Options:
  -o <file>           Write PIR v1.0.0 HIR output to <file> (default: stdout)
  -I <dir>            Add preprocessor include search directory
  -D <name>[=<val>]   Predefine a preprocessor macro
  --target=<triple>   Emit PIR target triple and set target pointer width (2, 4, or 8 bytes)
  --dump-tokens       Dump lexed source tokens and exit
  --dump-ast          Dump raw parsed AST (before rewrites) and exit
  --dump-ir           Dump lowered Core IL AST (after rewrites & sugar check) and exit
  -h, --help          Show help
```

When multiple source files are supplied (`pirboot spec.pml lib.src main.src -o out.pir`), `pirboot` lexes, parses, and structurally rewrites each source file independently, merges all top-level `Module` declarations in argument order into one `Module`, and then runs declaration collection, type-aware rewriting, sugar verification, and PIR emission across the combined program.

---

## 13. Formal EBNF Grammar of `.pml`

```ebnf
pml_file      = { top_item } ;
top_item      = language_decl | include_decl | policy_sec | lexer_sec
              | types_sec | operators_sec | grammar_sec | rewrite_sec ;

language_decl = "language" STRING ;
include_decl  = "include" STRING ;

policy_sec    = "policy" { IDENT "=" IDENT } ;

lexer_sec     = "lexer" { lexer_entry } ;
lexer_entry   = "layout" "=" ( "Free" | "Indented" | "Newlines" )
              | "preprocess" "=" ( "None" | "C" | "Pascal" )
              | ( "ignore_system_includes" | "octal_leading_zero" | "concat_adjacent_strings" ) "=" ( "true" | "false" )
              | "line_continue" "=" STRING
              | "line_comment" "=" STRING
              | "block_comment" "=" STRING ".." STRING [ "nested" ]
              | "token" IDENT "=" REGEX
              | ( "ident" | "int_lit" | "float_lit" ) "=" REGEX
              | "string_lit" "=" ( CHAR | STRING ) escape_mode ( CHAR | STRING )
              | "raw_string_lit" "=" ( CHAR | STRING ) ".." ( CHAR | STRING )
              | "char_lit" "=" ( CHAR | STRING ) escape_mode ( CHAR | STRING )
              | "keywords" "=" { STRING } ;
escape_mode   = "escape_c" | "escape_pascal" | "escape_raw" ;

types_sec     = "types" { "|" STRING "->" tmpl } ;

operators_sec = "operators" IDENT [ "atom" "=" IDENT ] { op_arm } ;
op_arm        = "|" [ INT op_assoc ":" ] peg_seq "->" tmpl ;
op_assoc      = "postfix" | "prefix" | "left" | "right" | "non" ;

grammar_sec   = "grammar" [ "start" "=" IDENT ] { grammar_rule } ;
grammar_rule  = IDENT "=" ( { "|" peg_seq "->" tmpl } | peg_seq "->" tmpl ) ;

peg_choice    = peg_seq { "|" peg_seq } ;
peg_seq       = { peg_atom } ;
peg_atom      = ( "&" | "!" ) peg_atom
              | [ IDENT ":" ] peg_base { "?" | "*" | "+" } ;
peg_base      = STRING
              | IDENT [ AT_INT ]
              | "(" peg_choice [ ( "sep" [ "+" ] | "sep_plus" ) ( STRING | peg_atom ) [ "trailing" ] ] ")" ;

rewrite_sec   = "rewrite" { "|" pat [ when_clause ] "->" tmpl } ;
when_clause   = "when" guard_item { "and" guard_item } ;
guard_item    = IDENT ":" type_pat
              | IDENT ( "==" | "!=" ) pat ;

pat           = "_" | "true" | "false" | STRING | INT
              | "[" [ pat_list_el { "," pat_list_el } ] "]"
              | ( IDENT | AT_IDENT ) [ "(" [ pat_arg { "," pat_arg } ] ")" ] ;
pat_list_el   = ".." ( IDENT | "_" ) | pat ;
pat_arg       = [ IDENT "=" ] pat ;

type_pat      = type_pat_atom { "|" type_pat_atom } ;
type_pat_atom = "!" type_pat_atom
              | "(" type_pat ")"
              | "_" | "Void" | "Bool" | "String" | "FuncTy" | "Numeric" | "Aggregate" | "Scalar"
              | "is_type" | "is_func" | "is_const" | "is_var"
              | "Int" [ "(" ( INT | "_" ) [ "," ( "Signed" | "Unsigned" | "_" ) ] ")" ]
              | "Float" [ "(" ( INT | "_" ) ")" ]
              | ( "Ptr" | "Slice" | "Array" ) [ "(" type_pat ")" ]
              | ( "Struct" | "Union" | "Enum" ) [ "(" ( STRING | IDENT | "_" ) ")" ]
              | IDENT ;

tmpl          = tmpl_atom { "??" tmpl_atom } ;
tmpl_atom     = "(" tmpl ")"
              | "[" [ tmpl_el { "," tmpl_el } ] "]"
              | "concat" "(" [ tmpl { "," tmpl } ] ")"
              | DOLLAR_IDENT | STRING | INT | FLOAT | "true" | "false"
              | ( IDENT | AT_IDENT ) [ "(" [ tmpl_arg { "," tmpl_arg } ] ")" ] ;
tmpl_el       = [ ".." ] tmpl ;
tmpl_arg      = [ IDENT "=" ] tmpl ;
```
