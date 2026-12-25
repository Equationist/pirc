#include "slimcc.h"

typedef struct {
  Token *tok;
  Token *expanded;
} MacroArg;

typedef Token *macro_handler_fn(Token *);

typedef struct Macro Macro;
struct Macro {
  Token *stop_tok;
  Macro *locked_next;
  Token *params;
  Token *body;
  macro_handler_fn *handler;
  int arg_cnt;
  bool is_objlike;
  bool is_locked;
  bool has_va_arg;
  bool align;
};

typedef struct {
  Macro *m;
  MacroArg *args;
  bool omit_comma;
} MacroContext;

typedef struct {
  Token *tok;
  bool is_else;
  bool been_active;
} CondIncl;

static struct {
  CondIncl *data;
  int32_t capacity;
  int32_t cnt;
} cond_incl;
static int32_t incl_cond_base;
static int incl_depth;

static Macro *locked_macros;
static HashMap macros;
static HashMap pragma_once;
static HashMap include_guards;

Token *last_alloc_tok;
Token *tok_freelist;

static const char *base_file;
static const char *base_file_str;
struct tm *cur_time;

static Token *preprocess3(Token *tok);
static bool has_macro(Token *tok);
static bool expand_macro(Token **rest, Token *tok, Macro *m, bool is_root);
static Token *directives(Token **cur, Token *start, bool is_root);
static Token *subst(Token *tok, MacroContext *ctx);
static bool is_supported_attr(Token *tok);
static const char *supported_c_attr(Token **rest, Token *tok);
static void newline_to_space(Token *tok);
static Token *pragma_macro(Token *start);
static void undef_macro2(Token *tok);

#define Is_hash(tok) ((tok)->kind == TK_HASH && (tok)->at_bol)

static Token *skip_line(Token *tok) {
  if (tok->at_bol)
    return tok;
  if (is_iso_user_tok(tok))
    error_tok(tok, "extra tokens at end of preprocessor directive");
  warn_tok(tok, "extra token");
  while (!tok->at_bol)
    tok = tok->next;
  return tok;
}

static Token *get_line(Token **cur, Token *tok) {
  (*cur)->next = tok;
  do {
    (*cur) = tok;
    tok = tok->next;
  } while (!tok->at_bol);
  return tok;
}

#if EAGER_FREE
# define to_freelist(first, last) \
   do {                           \
     Token *x = first;            \
     Token *y = last->next;       \
     for (; x != y;) {            \
       Token *nxt = x->next;      \
       free(x);                   \
       x = nxt;                   \
     }                            \
   } while (0)
#else
# define to_freelist(first, last) \
   do {                           \
     last->next = tok_freelist;   \
     tok_freelist = first;        \
   } while (0)
#endif

static Token *copy_token(Token *tok) {
  Token *t;
  if ((t = tok_freelist))
    tok_freelist = t->next;
  else
    t = malloc(sizeof(Token));

  *t = *tok;
  t->alloc_next = last_alloc_tok;
  last_alloc_tok = t;
  return t;
}

static Token *new_eof(Token *tok) {
  Token *t = copy_token(tok);
  t->next = NULL;
  t->kind = TK_EOF;
  t->len = 0;
  t->at_bol = true;
  return t;
}

static Token *to_eof(Token *tok) {
  tok->kind = TK_EOF;
  tok->len = 0;
  tok->at_bol = true;
  return tok;
}

static Token *add_fmark2(Token *tok, int64_t line) {
  if (opt_E && !opt_dM && !opt_P) {
    Token *t = copy_token(tok);
    t->kind = TK_FMARK;
    t->len = 0;
    t->line_no = line;
    t->next = tok;
    return t;
  }
  return tok;
}

static Token *add_fmark(Token *tok) {
  return add_fmark2(tok, 1);
}

static Token *new_pmark(Token *tok) {
  Token *t = copy_token(tok);
  t->kind = TK_PMARK;
  t->len = 0;
  return t;
}

static void get_realpath(const char *path, char *buf) {
  if (!realpath(path, buf))
    error("failed to resolve realpath of %s: %s", path, strerror(errno));
}

static void push_macro_lock(Macro *m, Token *tok) {
  m->is_locked = true;
  m->stop_tok = tok;
  m->locked_next = locked_macros;
  locked_macros = m;
}

static void pop_macro_lock(Token *tok) {
  while (locked_macros && locked_macros->stop_tok == tok) {
    locked_macros->is_locked = false;
    locked_macros = locked_macros->locked_next;
  }
}

static void pop_macro_lock_until(Token *tok, Token *end) {
  for (; tok != end; tok = tok->next)
    pop_macro_lock(tok);
}

static Token *skip_cond_incl(Token *tok) {
  Token *start = tok;
  Token *last = NULL;
  int lvl = 0;
  for (; tok->kind != TK_EOF; last = tok, tok = tok->next) {
    if (tok->kind == TK_INCL_END)
      error_tok(tok, "unterminated conditional directive");
    if (Is_hash(tok) && !tok->next->at_bol) {
      if ((equal(tok->next, "if") ||
           equal(tok->next, "ifdef") ||
           equal(tok->next, "ifndef"))) {
        lvl++;
        tok = tok->next;
        continue;
      }
      if (lvl && equal(tok->next, "endif")) {
        lvl--;
        tok = tok->next;
        continue;
      }
      if (lvl == 0 && (equal(tok->next, "endif") ||
                       equal(tok->next, "else") ||
                       equal(tok->next, "elif") ||
                       equal(tok->next, "elifdef") ||
                       equal(tok->next, "elifndef")))
        break;
    }
  }
  if (last) {
    tok->alloc_next = start->alloc_next;
    to_freelist(start, last);
  }
  return tok;
}

static Token *copy_line(Token **rest, Token *tok) {
  Token head = {0};
  Token *cur = &head;

  for (; !tok->at_bol; tok = tok->next)
    cur = cur->next = copy_token(tok);

  cur->next = new_eof(tok);
  *rest = tok;
  return head.next;
}

static Token *split_line2(Token **rest, Token *tok, Token **last) {
  Token head = {.next = tok};
  Token *cur = &head;

  while (!cur->next->at_bol)
    cur = cur->next;

  if (last)
    *last = cur;
  *rest = cur->next;
  cur->next = new_eof(tok);
  return head.next;
}

static Token *split_line(Token **rest, Token *tok) {
  return split_line2(rest, tok, NULL);
}

static Token *split_paren2(Token **rest, Token *tok, Token *next) {
  Token *start = tok;
  Token head = {0};
  Token *cur = &head;

  int level = 0;
  while (!(level == 0 && tok->kind == TK_RPAREN)) {
    if (tok->kind == TK_LPAREN)
      level++;
    else if (tok->kind == TK_RPAREN)
      level--;
    else if (tok->kind == TK_EOF)
      error_tok(start, "unterminated list");

    cur = cur->next = tok;
    tok = tok->next;
  }
  *rest = tok->next;
  if (next)
    cur->next = next;
  else
    cur->next = to_eof(tok);
  return head.next;
}

static Token *split_paren(Token **rest, Token *tok) {
  return split_paren2(rest, tok, NULL);
}

static Token *split_paren_pop_locks(Token **rest, Token *start, Token *tok) {
  pop_macro_lock(start);
  pop_macro_lock(start->next);
  Token *orig_tok = tok;
  Token head = {0};
  Token *cur = &head;

  int level = 0;
  while (!(level == 0 && tok->kind == TK_RPAREN)) {
    pop_macro_lock(tok);
    if (tok->kind == TK_LPAREN)
      level++;
    else if (tok->kind == TK_RPAREN)
      level--;
    else if (tok->kind == TK_EOF)
      error_tok(orig_tok, "unterminated list");

    cur = cur->next = tok;
    tok = tok->next;
  }
  pop_macro_lock(tok);
  *rest = tok->next;
  cur->next = to_eof(tok);
  return head.next;
}

static Token *split_bracket(Token **rest, Token *tok) {
  Token *start = tok;
  Token head = {0};
  Token *cur = &head;

  int level = 0;
  while (!(level == 0 && tok->kind == TK_RBRACK)) {
    if (tok->kind == TK_LBRACK)
      level++;
    else if (tok->kind == TK_RBRACK)
      level--;
    else if (tok->kind == TK_EOF)
      error_tok(start, "unterminated list");

    cur = cur->next = tok;
    tok = tok->next;
  }
  *rest = tok->next;
  cur->next = to_eof(tok);
  return head.next;
}

static Token *find_last_tok(Token *tok) {
  if (tok->kind == TK_EOF)
    internal_error();
  while (tok->next->kind != TK_EOF)
    tok = tok->next;
  return tok;
}

static Token *tokenize_buf(const char *buf, Token *orig, Token **end) {
  if (orig->origin)
    orig = orig->origin;

  static File file = {.name = "<generated>", .is_placeholder = true};
  file.contents = buf;
  Token *tok = tokenize(&file, NULL, end);
  file.contents = NULL;

  for (Token *t = tok; t->kind != TK_EOF; t = t->next)
    t->origin = orig;
  return tok;
}

static Token *make_token(const char *str, Token *orig, Token *nxt) {
  Token *tok = tokenize_buf(str, orig, NULL);
  tok->at_bol = false;
  tok->next = nxt;
  return tok;
}

static Token *new_bool_int_token(bool b, Token *orig, Token *nxt) {
  return make_token(b ? "1" : "0", orig, nxt);
}

static Token *new_num_token(int64_t val, Token *orig, Token *nxt) {
  if (val < 0)
    internal_error();
  return make_token(arena_format(&cc1_arena, "%" PRIi64 "\n", val), orig, nxt);
}

static char *quote_string(const char *str) {
  size_t len = strlen(str);
  char *buf = arena_malloc(&cc1_arena, len * 2 + 3);
  char *q = buf;
  *q++ = '"';
  for (size_t i = 0; i < len; i++) {
    if (str[i] == '\\' || str[i] == '"') {
      *q++ = '\\';
      *q++ = str[i];
    } else if (str[i] == '\n') {
      *q++ = '\\';
      *q++ = 'n';
    } else if (str[i] == '\r') {
      *q++ = '\\';
      *q++ = 'r';
    } else if (str[i] == '\t') {
      *q++ = '\\';
      *q++ = 't';
    } else {
      *q++ = str[i];
    }
  }
  *q++ = '"';
  *q = '\0';
  return buf;
}

static Token *to_pp_eval_int(Token *tok, int64_t val) {
  tok->kind = TK_INTMAX_NUM;
  tok->ival = val;
  return tok;
}

static Token *handle_incl_end(Token *tok) {
  if (cond_incl.cnt != incl_cond_base)
    error_tok(cond_incl.data[cond_incl.cnt - 1].tok, "unterminated conditional directive");
  incl_cond_base = (int32_t)tok->ival;
  if (incl_depth > 0)
    incl_depth--;
  return tok->next;
}

static Token **pp_root_cur;
static Token *directives(Token **cur, Token *start, bool is_root);

static Token *exec_pragma_op(Token *tok) {
  Token *hash = pragma_macro(tok);
  Token emit_head = {0};
  Token *emit_cur = &emit_head;
  tok = directives(&emit_cur, hash, true);
  if (pp_root_cur && emit_head.next) {
    emit_cur->next = NULL;
    for (Token *t = emit_head.next; t; t = t->next) {
      Token *cp = malloc(sizeof(Token));
      *cp = *t;
      cp->next = NULL;
      cp->alloc_next = NULL;
      cp->origin = NULL;
      cp->is_root = true;
      t->is_root = false;
      *pp_root_cur = (*pp_root_cur)->next = cp;
    }
    Token *eol = calloc(1, sizeof(Token));
    eol->kind = TK_PMARK;
    eol->loc = "";
    eol->at_bol = true;
    eol->file = hash->file;
    eol->line_no = hash->line_no;
    eol->display_line_no = hash->display_line_no;
    eol->display_file_no = hash->display_file_no;
    eol->is_root = true;
    *pp_root_cur = (*pp_root_cur)->next = eol;
  }
  if (tok->kind == TK_PMARK)
    tok = tok->next;
  return tok;
}

static bool try_expand_nonroot(Token **tokp) {
  Token *tok = *tokp;
  if (tok->kind != TK_IDENT || tok->dont_expand)
    return false;
  Macro *m = hashmap_get2(&macros, tok->loc, tok->len);
  if (!m)
    return false;
  if (m->handler == &pragma_macro) {
    *tokp = exec_pragma_op(tok);
    return true;
  }
  return expand_macro(tokp, tok, m, false);
}

static Token *read_pp_const_expr(Token *tok) {
  Token head = {0};
  Token *cur = &head;
  Macro *start_m = locked_macros;

  for (; tok->kind != TK_EOF; pop_macro_lock(tok)) {
    if (tok->kind == TK_INCL_END) {
      tok = handle_incl_end(tok);
      continue;
    }
    if (try_expand_nonroot(&tok))
      continue;

    switch (tok->kind) {
    case TK_IDENT:
      if (equal(tok, "defined")) {
        Token *start = tok;
        tok = tok->next;
        bool has_paren = consume_tk(&tok, tok, TK_LPAREN);

        to_pp_eval_int(start, has_macro(tok));
        cur = cur->next = start;
        tok = tok->next;
        if (has_paren)
          tok = skip_tk(tok, TK_RPAREN);
        pop_macro_lock_until(start->next, tok);
        continue;
      }
      to_pp_eval_int(tok, equal(tok, "true") && opt_std >= STD_C23);
      break;
    case TK_PP_NUM:     tok->kind = TK_PP_NUM_PPEV; break;
    case TK_CHAR_LIT:
      if (tok->str_invalid)
        error_tok(tok, "invalid character literal");
      tok->kind = TK_CHAR_LIT_PPEV;
      break;
    case TK_INTMAX_NUM: break;
    default:
      if (tok->kind >= TK_PUNCT && tok->kind < TK_PUNCT_END)
        break;
      error_tok(tok, "invalid token in preprocessor expression");
    }

    cur = cur->next = tok;
    tok = tok->next;
  }
  cur->next = tok;

  if (start_m != locked_macros)
    internal_error();
  return head.next;
}

static int64_t eval_pp_const_expr(Token *tok) {
  Token *start = tok;
  tok = read_pp_const_expr(tok);

  if (tok->kind == TK_EOF)
    error_tok(start, "no expression");

  arena_on(&ast_arena);

  Token *end;
  int64_t val = const_expr(&end, tok);

  arena_off(&ast_arena);

  if (end->kind != TK_EOF)
    error_tok(end, "extra token");
  return val;
}

static void push_cond_incl(Token *tok, bool active) {
  if (cond_incl.cnt == cond_incl.capacity)
    GrowArr(cond_incl.data, &cond_incl.capacity);

  int idx = cond_incl.cnt++;
  cond_incl.data[idx].tok = tok;
  cond_incl.data[idx].is_else = false;
  cond_incl.data[idx].been_active = active;
}

static bool get_cond_incl(CondIncl **cond) {
  if (cond_incl.cnt <= incl_cond_base)
    return false;

  *cond = &cond_incl.data[cond_incl.cnt - 1];
  return true;
}

static bool has_macro(Token *tok) {
  if (tok->kind != TK_IDENT)
    error_tok(tok, "expected an identifier");
  return hashmap_get2(&macros, tok->loc, tok->len);
}

static Macro *new_macro(const char *name, bool is_objlike) {
  Macro *m = arena_calloc(&pp_arena, sizeof(Macro));
  m->is_objlike = is_objlike;
  hashmap_put(&macros, name, m);
  return m;
}

void add_macro_param(Token **cur, Token *params, Token *tok) {
  for (Token *t = params; t != (*cur)->next; t = t->next)
    if (equal_tok(t, tok))
      error_tok(tok, "duplicated macro parameter");

  (*cur) = (*cur)->next = tok;
}

static bool is_predefined_macro_name(Token *tok) {
  return equal(tok, "__LINE__") || equal(tok, "__FILE__") ||
         equal(tok, "__DATE__") || equal(tok, "__TIME__") ||
         equal(tok, "__STDC__") || equal(tok, "__STDC_VERSION__") ||
         equal(tok, "__STDC_HOSTED__") || equal(tok, "_Pragma") ||
         equal(tok, "__STDC_UTF_16__") || equal(tok, "__STDC_UTF_32__") ||
         equal(tok, "__STDC_NO_COMPLEX__") || equal(tok, "__STDC_NO_ATOMICS__") ||
         equal(tok, "__STDC_NO_THREADS__") || equal(tok, "__STDC_NO_VLA__") ||
         equal(tok, "__STDC_ISO_10646__") || equal(tok, "__STDC_IEC_559__") ||
         equal(tok, "__STDC_IEC_60559_BFP__");
}

static Macro *new_funclike_macro(char *name, Token **rest, Token *tok) {
  Token head = {0};
  Token *cur = &head;
  Macro *m = new_macro(name, false);

  for (;;) {
    if (tok->at_bol || tok->kind == TK_EOF)
      error_tok(tok, "unterminated macro parameter list");
    if (consume_tk(rest, tok, TK_RPAREN))
      break;
    if (m->arg_cnt++) {
      tok = skip_tk(tok, TK_COMMA);
      if (tok->at_bol || tok->kind == TK_EOF)
        error_tok(tok, "unterminated macro parameter list");
    }

    if (tok->kind != TK_IDENT) {
      tok = skip_tk(tok, TK_DOT3);
      if (tok->at_bol)
        error_tok(tok, "unterminated macro parameter list");
      *rest = skip_tk(tok, TK_RPAREN);
      Token *va_args = arena_calloc(&pp_arena, sizeof(Token));
      va_args->loc = "__VA_ARGS__";
      va_args->len = 11;
      va_args->file = tok->file;
      add_macro_param(&cur, head.next, va_args);
      m->has_va_arg = true;
      break;
    }
    if (is_iso_user_tok(tok) && equal(tok, "__VA_ARGS__"))
      error_tok(tok, "'__VA_ARGS__' cannot be used as a macro parameter name");
    if ((opt_std >= STD_C23 || !is_iso_std) && equal(tok, "__VA_OPT__"))
      error_tok(tok, "'__VA_OPT__' cannot be used as a macro parameter name");
    if (!tok->next->at_bol && tok->next->kind == TK_DOT3) {
      if (is_iso_user_tok(tok))
        error_tok(tok, "named variadic macros are a GNU extension");
      if (tok->next->next->at_bol)
        error_tok(tok->next->next, "unterminated macro parameter list");
      *rest = skip_tk(tok->next->next, TK_RPAREN);
      add_macro_param(&cur, head.next, tok);
      m->has_va_arg = true;
      break;
    }
    add_macro_param(&cur, head.next, tok);
    tok = tok->next;
  }
  cur->next = NULL;
  m->params = head.next;
  return m;
}

static Macro *read_macro_name(Token **rest, Token *tok) {
  if (tok->kind != TK_IDENT)
    error_tok(tok, "macro name must be an identifier");
  if (is_iso_user_tok(tok)) {
    if (equal(tok, "defined"))
      error_tok(tok, "'defined' cannot be used as a macro name");
    if (equal(tok, "__VA_ARGS__"))
      error_tok(tok, "'__VA_ARGS__' cannot be used as a macro name");
    if (opt_std >= STD_C23 && equal(tok, "__VA_OPT__"))
      error_tok(tok, "'__VA_OPT__' cannot be used as a macro name");
    if (is_predefined_macro_name(tok))
      error_tok(tok, "redefining predefined macro '%.*s'", tok->len, tok->loc);
  }
  char *name = arena_copy_string(&pp_arena, tok->loc, tok->len);
  tok = tok->next;

  Macro *m;
  if (!tok->at_bol && !tok->has_space && tok->kind == TK_LPAREN)
    m = new_funclike_macro(name, &tok, tok->next);
  else
    m = new_macro(name, true);
  *rest = tok;
  return m;
}

static void chk_macro_startend(Token *first, Token *last) {
  if (first->kind != TK_EOF) {
    if (first->kind == TK_HASH2)
      error_tok(first, "'##' cannot appear at start of macro");
    if (last->kind == TK_HASH2)
      error_tok(last, "'##' cannot appear at end of macro");
  }
}

static bool macros_identical(Macro *a, Macro *b) {
  if (a->is_objlike != b->is_objlike || a->arg_cnt != b->arg_cnt ||
      a->has_va_arg != b->has_va_arg)
    return false;
  Token *pa = a->params, *pb = b->params;
  for (; pa && pb; pa = pa->next, pb = pb->next)
    if (!equal_tok(pa, pb))
      return false;
  if (pa || pb)
    return false;
  Token *ta = a->body, *tb = b->body;
  bool first = true;
  for (; ta && tb && ta->kind != TK_EOF && tb->kind != TK_EOF;
       ta = ta->next, tb = tb->next, first = false) {
    if (!first && ta->has_space != tb->has_space)
      return false;
    if (!equal_tok(ta, tb))
      return false;
  }
  return (!ta || ta->kind == TK_EOF) && (!tb || tb->kind == TK_EOF);
}

static void chk_macro_hash(Macro *m) {
  if (m->is_objlike)
    return;
  for (Token *t = m->body; t && t->kind != TK_EOF; t = t->next) {
    if (t->kind == TK_HASH) {
      Token *nxt = t->next;
      bool found = false;
      if (nxt && nxt->kind == TK_IDENT) {
        for (Token *p = m->params; p; p = p->next) {
          if (equal_tok(p, nxt)) {
            found = true;
            break;
          }
        }
        if (!found && m->has_va_arg &&
            (equal(nxt, "__VA_ARGS__") || ((opt_std >= STD_C23 || !is_iso_std) && equal(nxt, "__VA_OPT__"))))
          found = true;
      }
      if (!found)
        error_tok(t, "'#' is not followed by a macro parameter");
    }
  }
}

static void chk_macro_va_opt(Macro *m) {
  if ((opt_std < STD_C23 && is_iso_std) || !m->has_va_arg)
    return;
  for (Token *t = m->body; t && t->kind != TK_EOF; t = t->next) {
    if (t->kind == TK_IDENT && equal(t, "__VA_OPT__")) {
      if (t->next->kind != TK_LPAREN)
        error_tok(t, "'__VA_OPT__' must be followed by '('");
      int lvl = 1;
      Token *q = t->next->next;
      while (q->kind != TK_EOF && lvl > 0) {
        if (q->kind == TK_LPAREN)
          lvl++;
        else if (q->kind == TK_RPAREN)
          lvl--;
        else if (q->kind == TK_IDENT && equal(q, "__VA_OPT__"))
          error_tok(q, "nested '__VA_OPT__' is not allowed");
        if (lvl > 0)
          q = q->next;
      }
      if (lvl != 0)
        error_tok(t, "unterminated '__VA_OPT__'");
      t = q;
    }
  }
}

static void read_macro_definition(Token **rest, Token *tok) {
  if (tok->at_bol)
    error_tok(tok, "macro name must be an identifier");
  Token *name_tok = tok;
  Macro *old = (name_tok->kind == TK_IDENT)
                   ? hashmap_get2(&macros, name_tok->loc, name_tok->len)
                   : NULL;
  Macro *m = read_macro_name(&tok, tok);
  Token *last;
  m->body = split_line2(rest, tok, &last);

  chk_macro_startend(m->body, last);
  chk_macro_hash(m);
  chk_macro_va_opt(m);
  if (is_iso_user_tok(name_tok)) {
    if (m->is_objlike && m->body->kind != TK_EOF && !m->body->has_space)
      error_tok(m->body, "ISO C requires whitespace after the macro name");
    if (!m->has_va_arg) {
      for (Token *t = m->body; t && t->kind != TK_EOF; t = t->next) {
        if (t->kind == TK_IDENT && equal(t, "__VA_ARGS__"))
          error_tok(t, "'__VA_ARGS__' can only appear in the expansion of a variadic macro");
        if (opt_std >= STD_C23 && t->kind == TK_IDENT && equal(t, "__VA_OPT__"))
          error_tok(t, "'__VA_OPT__' can only appear in a variadic macro");
      }
    }
    if (old && !old->handler &&
        !(old->body && old->body->file && !strcmp(old->body->file->name, "<built-in>")) &&
        !macros_identical(old, m))
      error_tok(name_tok, "macro '%.*s' redefined", name_tok->len, name_tok->loc);
  }
}

static void read_macro_definition2(Token **rest, Token *tok) {
  if (tok->at_bol)
    error_tok(tok, "macro name must be an identifier");
  Token *start = tok;
  Macro *m = read_macro_name(&tok, tok);
  tok = skip_line(tok);

  Token head = {0};
  Token *cur = &head;
  for (;; tok = tok->next) {
    if (tok->kind == TK_EOF)
      error_tok(start, "unterminated list");
    if (Is_hash(tok) && equal(tok->next, "enddef"))
      break;
    cur = cur->next = tok;
    newline_to_space(cur);
  }
  cur->next = new_eof(start);
  m->body = head.next;
  *rest = skip_line(tok->next->next);

  chk_macro_startend(m->body, cur);
}

static Token *read_macro_arg_one(Token **rest, Token *tok, bool read_rest) {
  Token head = {0};
  Token *cur = &head;
  int level = 0;
  Token *start = tok;

  for (;;) {
    if (level == 0 && tok->kind == TK_RPAREN)
      break;
    if (level == 0 && !read_rest && tok->kind == TK_COMMA)
      break;

    if (tok->kind == TK_LPAREN)
      level++;
    else if (tok->kind == TK_RPAREN)
      level--;

    if (tok->kind == TK_EOF)
      error_tok(start, "unterminated list");

    cur = cur->next = copy_token(tok);
    tok = tok->next;
  }
  cur->next = new_eof(tok);
  *rest = tok;
  return head.next;
}

static MacroContext read_macro_args(Token *tok, Macro *m) {
  MacroContext ctx = {.m = m};
  ctx.args = calloc(m->arg_cnt, sizeof(MacroArg));

  for (int idx = 0; idx < m->arg_cnt; idx++) {
    bool is_va_arg = m->has_va_arg && (idx == m->arg_cnt - 1);

    MacroArg *ap = &ctx.args[idx];
    if (is_va_arg && tok->kind == TK_RPAREN) {
      if (is_iso_user_tok(tok) && opt_std < STD_C23 && idx > 0)
        error_tok(tok, "too few arguments for variadic macro");
      ctx.omit_comma = !(is_iso_std && idx == 0);
    } else if (idx)
      tok = skip_tk(tok, TK_COMMA);

    ap->tok = read_macro_arg_one(&tok, tok, is_va_arg);
  }

  skip_tk(tok, TK_RPAREN);
  return ctx;
}

static Token *scan_pragma_op(Token *start, Token **out_str, Token **copy_cur) {
  if (copy_cur)
    *copy_cur = (*copy_cur)->next = copy_token(start);
  Token *tok = start->next;
  for (int progress = 0;;) {
    if (tok->kind == TK_EOF)
      error_tok(start, "unterminated _Pragma sequence");
    pop_macro_lock(tok);
    if (try_expand_nonroot(&tok))
      continue;
    switch (progress++) {
    case 0:
      if (tok->kind != TK_LPAREN)
        error_tok(tok, "expected '('");
      break;
    case 1:
      if (tok->kind != TK_STR)
        error_tok(tok, "expected string literal");
      if (out_str)
        *out_str = tok;
      break;
    case 2:
      if (tok->kind != TK_RPAREN)
        error_tok(tok, "expected ')'");
      break;
    }
    if (copy_cur)
      *copy_cur = (*copy_cur)->next = copy_token(tok);
    tok = tok->next;
    if (progress == 3)
      return tok;
  }
}

static Token *expand_tok_ex(Token *tok, bool defer_pragma) {
  Token head = {0};
  Token *cur = &head;
  Macro *start_m = locked_macros;

  for (; tok->kind != TK_EOF; pop_macro_lock(tok)) {
    if (tok->kind == TK_INCL_END) {
      tok = handle_incl_end(tok);
      continue;
    }
    if (!defer_pragma) {
      if (try_expand_nonroot(&tok))
        continue;
    } else if (tok->kind == TK_IDENT && !tok->dont_expand) {
      Macro *m = hashmap_get2(&macros, tok->loc, tok->len);
      if (m && m->handler == &pragma_macro) {
        /* C17 6.10.3.4p3 / 6.10.9: Do not execute _Pragma(...) eagerly during
         * macro argument prescan; validate syntax (catching bare _Pragma) and
         * keep it in the expanded argument tokens for rescanning. */
        tok = scan_pragma_op(tok, NULL, &cur);
        continue;
      }
      if (m && expand_macro(&tok, tok, m, false))
        continue;
    }

    cur = cur->next = copy_token(tok);
    tok = tok->next;
  }
  cur->next = new_eof(tok);

  if (start_m != locked_macros)
    internal_error();
  return head.next;
}

static Token *expand_tok(Token *tok) {
  return expand_tok_ex(tok, false);
}

static Token *expand_arg(MacroArg *arg) {
  if (arg->expanded)
    return arg->expanded;

  return arg->expanded = expand_tok_ex(arg->tok, true);
}

static bool has_non_empty_va_arg(MacroContext *ctx, MacroArg **arg_p) {
  if (ctx->m->has_va_arg) {
    MacroArg *va = &ctx->args[ctx->m->arg_cnt - 1];
    if (arg_p)
      *arg_p = va;
    return expand_arg(va)->kind != TK_EOF;
  }
  return false;
}

static MacroArg *find_arg(Token **rest, Token *tok, MacroContext *ctx) {
  if (tok->kind != TK_IDENT)
    return NULL;

  int idx = 0;
  for (Token *t = ctx->m->params; t; t = t->next) {
    if (equal_tok(t, tok)) {
      if (rest)
        *rest = tok->next;
      return &ctx->args[idx];
    }
    idx++;
  }

  if ((opt_std >= STD_C23 || !is_iso_std) && ctx->m->has_va_arg &&
      equal(tok, "__VA_OPT__") && tok->next->kind == TK_LPAREN) {
    MacroArg *arg = arena_malloc(&pp_arena, sizeof(MacroArg));
    arg->tok = read_macro_arg_one(&tok, tok->next->next, true);
    if (arg->tok->kind != TK_EOF) {
      Token *last = arg->tok;
      while (last->next->kind != TK_EOF)
        last = last->next;
      chk_macro_startend(arg->tok, last);
    }

    if (has_non_empty_va_arg(ctx, NULL))
      arg->tok = subst(arg->tok, ctx);
    else
      arg->tok = new_eof(tok);

    arg->expanded = arg->tok;
    if (rest)
      *rest = tok->next;
    return arg;
  }
  return NULL;
}

// Concatenates all tokens in `tok` and returns a new string.
static char *join_tokens(Token *tok, Token *end, bool is_stringize) {
  // Compute the length of the resulting token.
  size_t len = is_stringize ? 3 : 1;

  for (Token *t = tok; t != end; t = t->next) {
    if (t->has_space && t != tok)
      len++;

    const char *sloc = (is_stringize && t->kind == TK_IDENT && t->ucn_loc) ? t->ucn_loc : t->loc;
    int slen = (is_stringize && t->kind == TK_IDENT && t->ucn_loc) ? t->ucn_len : t->len;
    if (is_stringize) {
      if (t->kind == TK_STR || t->kind == TK_CHAR_LIT) {
        for (int i = 0; i < slen; i++) {
          if (sloc[i] == '\\' || sloc[i] == '"')
            len++;
          len++;
        }
        continue;
      }
    }
    len += slen;
  }

  char *buf = arena_malloc(&cc1_arena, len);
  size_t pos = 0;
  if (is_stringize)
    buf[pos++] = '"';

  for (Token *t = tok; t != end; t = t->next) {
    if (t->has_space && t != tok)
      buf[pos++] = ' ';

    const char *sloc = (is_stringize && t->kind == TK_IDENT && t->ucn_loc) ? t->ucn_loc : t->loc;
    int slen = (is_stringize && t->kind == TK_IDENT && t->ucn_loc) ? t->ucn_len : t->len;
    if (is_stringize) {
      if (t->kind == TK_STR || t->kind == TK_CHAR_LIT) {
        for (int i = 0; i < slen; i++) {
          if (sloc[i] == '\\' || sloc[i] == '"')
            buf[pos++] = '\\';
          buf[pos++] = sloc[i];
        }
        continue;
      }
    }
    memcpy(buf + pos, sloc, slen);
    pos += slen;
  }

  if (is_stringize)
    buf[pos++] = '"';

  buf[pos] = '\0';
  return buf;
}

static Token *stringize(Token **rest, Token *start, MacroContext *ctx) {
  MacroArg *arg = find_arg(rest, start->next, ctx);
  if (!arg)
    error_tok(start->next, "'#' is not followed by a macro parameter");

  Token *tok = arg->tok;
  Token head = {0};
  Token *cur = &head;
  for (; tok->kind != TK_EOF; tok = tok->next)
    if (tok->kind != TK_PMARK)
      cur = cur->next = tok;
  cur->next = tok;

  return make_token(join_tokens(head.next, tok, true), start, start->next);
}

static void align_token(Token *tok1, Token *tok2) {
  tok1->at_bol = tok2->at_bol;
  tok1->has_space = tok2->has_space;
}

static void newline_to_space(Token *tok) {
  if (tok->at_bol) {
    tok->at_bol = false;
    tok->has_space = true;
  }
}

// Concatenate two tokens to create a new token.
static Token *paste(Token *lhs, Token *rhs) {
  char *buf = arena_format(&cc1_arena, "%.*s%.*s", lhs->len, lhs->loc, rhs->len, rhs->loc);

  Token *tok = tokenize_buf(buf, lhs, NULL);
  align_token(tok, lhs);

  if (tok->kind == TK_EOF || tok->kind == TK_INVALID || tok->next->kind != TK_EOF)
    error_tok(lhs, "pasting forms '%s', an invalid token", buf);
  if (tok->origin == lhs)
    tok->origin = copy_token(lhs);

  Token *t = lhs->alloc_next;
  *lhs = *tok;
  lhs->alloc_next = t;
  return lhs;
}

// Replace func-like macro parameters with given arguments.
static Token *subst(Token *tok, MacroContext *ctx) {
  Token head = {0};
  Token *cur = &head;

  while (tok->kind != TK_EOF) {
    Token *start = tok;

    if (tok->kind == TK_HASH) {
      cur = cur->next = stringize(&tok, tok, ctx);
      align_token(cur, start);
      continue;
    }

    if (tok->kind == TK_COMMA && tok->next->kind == TK_HASH2 && ctx->m->has_va_arg) {
      MacroArg *arg = find_arg(NULL, tok->next->next, ctx);
      if (arg && (arg == &ctx->args[ctx->m->arg_cnt - 1])) {
        if (is_iso_user_tok(tok) &&
            (ctx->omit_comma || arg->tok->kind != TK_EOF))
          error_tok(tok, "GNU ', ## __VA_ARGS__' extension is not allowed in ISO C");
        if (ctx->omit_comma) {
          tok = tok->next->next->next;
          continue;
        }
        cur = cur->next = copy_token(tok);
        if (arg->tok->kind == TK_EOF)
          tok = tok->next->next->next;
        else
          tok = tok->next->next;
        continue;
      }
    }

    if (consume_tk(&tok, tok, TK_HASH2)) {
      if (cur == &head)
        error_tok(start, "'##' cannot appear at start of macro");
      if (tok->kind == TK_EOF)
        error_tok(start, "'##' cannot appear at end of macro");
      if (cur->kind == TK_PMARK) {
        bool sp = cur->has_space;
        if (tok->kind == TK_HASH) {
          cur = cur->next = stringize(&tok, tok, ctx);
          cur->has_space = sp;
          continue;
        }
        MacroArg *arg = find_arg(&tok, tok, ctx);
        if (arg) {
          if (arg->tok->kind == TK_EOF)
            continue;
          bool first_t = true;
          for (Token *t = arg->tok; t->kind != TK_EOF; t = t->next) {
            cur = cur->next = copy_token(t);
            if (first_t) {
              cur->has_space = sp;
              first_t = false;
            }
          }
          continue;
        }
        cur = cur->next = copy_token(tok);
        cur->has_space = sp;
        tok = tok->next;
        continue;
      }

      if (tok->kind == TK_HASH) {
        cur = paste(cur, stringize(&tok, tok, ctx));
        continue;
      }

      MacroArg *arg = find_arg(&tok, tok, ctx);
      if (arg) {
        if (arg->tok->kind == TK_EOF)
          continue;

        if (arg->tok->kind != TK_PMARK)
          cur = paste(cur, arg->tok);

        for (Token *t = arg->tok->next; t->kind != TK_EOF; t = t->next)
          cur = cur->next = copy_token(t);
        continue;
      }
      cur = paste(cur, tok);
      tok = tok->next;
      continue;
    }

    MacroArg *arg = find_arg(&tok, tok, ctx);
    if (arg) {
      Token *t = tok->kind == TK_HASH2 ? arg->tok : expand_arg(arg);

      if (t->kind == TK_EOF) {
        cur = cur->next = new_pmark(t);
        align_token(cur, start);
        continue;
      }
      cur = cur->next = copy_token(t);
      align_token(cur, start);

      while ((t = t->next)->kind != TK_EOF)
        cur = cur->next = copy_token(t);
      continue;
    }

    if (!is_iso_std && equal(tok, "__VA_TAIL__") && consume_tk(&tok, tok->next, TK_LPAREN)) {
      Macro *tail_m = NULL;
      Token *rparen = NULL;
      if (tok->kind == TK_RPAREN) {
        tail_m = ctx->m;
        rparen = tok;
        tok = tok->next;
      } else if (tok->kind == TK_IDENT) {
        tail_m = hashmap_get2(&macros, tok->loc, tok->len);
        rparen = tok->next;
        tok = skip_tk(tok->next, TK_RPAREN);
      }
      if (!(tail_m && tail_m->arg_cnt && (!tail_m->has_va_arg || tail_m->arg_cnt > 1)))
        error_tok(start,
                  "expected function-like macro with at least one named parameter");

      static int va_tail_depth = 0;
      if (va_tail_depth >= 256)
        error_tok(start, "__VA_TAIL__ recursion limit exceeded");

      MacroArg *vaarg;
      if (!has_non_empty_va_arg(ctx, &vaarg)) {
        cur = cur->next = new_pmark(tok);
        continue;
      }
      Token *tail_arg_tok = copy_line(&(Token *){0}, vaarg->expanded);
      find_last_tok(tail_arg_tok)->next = rparen;

      MacroContext tail_ctx = read_macro_args(tail_arg_tok, tail_m);
      for (int i = 0; i < tail_m->arg_cnt; i++)
        tail_ctx.args[i].expanded = tail_ctx.args[i].tok;

      va_tail_depth++;
      cur->next = subst(tail_m->body, &tail_ctx);
      va_tail_depth--;
      free(tail_ctx.args);
      cur = find_last_tok(cur);
      continue;
    }

    cur = cur->next = copy_token(tok);
    tok = tok->next;
    continue;
  }

  cur->next = tok;
  return head.next;
}

static Token *insert_objlike(Token *tok, Token *stop_tok, Token *orig) {
  Token head = {0};
  Token *cur = &head;
  if (orig->origin)
    orig = orig->origin;

  for (; tok->kind != TK_EOF; tok = tok->next) {
    if (consume_tk(&tok, tok, TK_HASH2))
      paste(cur, tok);
    else
      cur = cur->next = copy_token(tok);

    cur->origin = orig;
    cur->is_root = true;
  }
  cur->next = stop_tok;
  return head.next;
}

static Token *insert_funclike(Token *tok, Token *stop_tok, Token *orig) {
  Token head = {0};
  Token *cur = &head;
  if (orig->origin)
    orig = orig->origin;

  bool space = false;
  for (; tok->kind != TK_EOF; tok = tok->next) {
    if (tok->kind == TK_PMARK) {
      space |= tok->has_space;
      continue;
    }
    cur = cur->next = tok;
    cur->origin = orig;
    cur->is_root = true;
    cur->has_space |= space;
    space = false;
  }
  if (space && stop_tok && stop_tok->kind != TK_EOF)
    stop_tok->has_space = true;
  cur->next = stop_tok;
  return head.next;
}

static Token *prepare_funclike_args(Token *start) {
  pop_macro_lock(start);

  Token *cur = start;
  int lvl = 0;
  for (Token *tok = start->next;;) {
    if (tok->kind == TK_EOF)
      error_tok(start, "unterminated list");

    if (tok->kind == TK_INCL_END) {
      tok = handle_incl_end(tok);
      continue;
    }

    if (!locked_macros) {
      if (Is_hash(tok)) {
        tok = directives(&cur, tok, false);
        continue;
      }
    } else {
      pop_macro_lock(tok);
      if (tok->kind == TK_IDENT) {
        Macro *m = hashmap_get2(&macros, tok->loc, tok->len);
        if (m && m->is_locked)
          tok->dont_expand = true;
      }
    }

    cur = cur->next = tok;
    newline_to_space(cur);

    if (lvl == 0 && tok->kind == TK_RPAREN)
      break;

    if (tok->kind == TK_LPAREN)
      lvl++;
    else if (tok->kind == TK_RPAREN)
      lvl--;

    tok = tok->next;
  }
  return cur->next;
}

static void free_funclike_args(Token *tok, Token *stop_tok) {
  while (tok != stop_tok) {
    Token *start = tok;
    Token *last = NULL;
    while (tok != stop_tok && tok->next->alloc_next == tok) {
      last = tok;
      tok = tok->next;
    }
    if (last) {
      tok->alloc_next = start->alloc_next;
      to_freelist(start, last);
      continue;
    }
    tok = tok->next;
  }
}

static bool expand_macro(Token **rest, Token *tok, Macro *m, bool is_root) {
  if (m->is_locked) {
    tok->dont_expand = true;
    return false;
  }

  // Built-in dynamic macro application such as __LINE__
  if (m->handler) {
    if (m->handler == &pragma_macro && !is_root)
      return false;

    *rest = m->handler(tok);
    if (m->align)
      align_token(*rest, tok);
    return true;
  }

  // If a funclike macro token is not followed by an argument list,
  // treat it as a normal identifier.
  if (!m->is_objlike && tok->next->kind != TK_LPAREN)
    return false;

  if (!m->is_objlike && m->body->kind == TK_EOF && equal(tok, "__attribute__")) {
    const char *slash = strrchr(m->body->file->name, '/');
    if (slash && !strcmp(slash + 1, "cdefs.h")) {
      push_macro_lock(m, prepare_funclike_args(tok->next));
      return true;
    }
  }

  Token *stop_tok, *free_alloc_end;

  if (m->is_objlike) {
    stop_tok = tok->next;
    free_alloc_end = last_alloc_tok;

    *rest = insert_objlike(m->body, stop_tok, tok);
  } else {
    stop_tok = prepare_funclike_args(tok->next);
    free_alloc_end = last_alloc_tok;

    MacroContext ctx = read_macro_args(tok->next->next, m);

    if (is_root)
      free_funclike_args(tok->next, stop_tok);

    *rest = insert_funclike(subst(m->body, &ctx), stop_tok, tok);
    free(ctx.args);
  }

  if (*rest != stop_tok) {
    push_macro_lock(m, stop_tok);
    align_token(*rest, tok);
  } else {
    if ((*rest)->kind != TK_HASH)
      (*rest)->at_bol |= tok->at_bol;
    (*rest)->has_space |= tok->has_space;
  }

  {
    Token head = {0};
    Token *cur = &head;

    for (Token *t = last_alloc_tok; t != free_alloc_end;) {
      if (t->is_root) {
        t->is_root = false;
        cur = cur->alloc_next = t;
        t = t->alloc_next;
        continue;
      }
      Token *nxt = t->alloc_next;
      to_freelist(t, t);
      t = nxt;
    }
    cur->alloc_next = free_alloc_end;
    last_alloc_tok = head.alloc_next;
  }
  return true;
}

static void format_path(char *buf, const char *p1, const char *p2) {
  if (PATH_MAX <= snprintf(buf, PATH_MAX, "%s/%s", p1, p2))
    error("include path too long");
}

static const char *search_include_paths2(const char *filename, const char *dir,
                                         InclIdx *idx, bool noalloc) {
  if (filename[0] == '/') {
    *idx = INCL_ABS;
    return filename;
  }

  char pathbuf[PATH_MAX];

  if (*idx <= INCL_REL) {
    if (dir) {
      char *dir2 = strdup(dir);
      format_path(pathbuf, dirname(dir2), filename);
      free(dir2);

      if (file_exists(pathbuf)) {
        *idx = INCL_REL;
        return noalloc ? (void *)1 : arena_strdup(&cc1_arena, pathbuf);
      }

      for (int i = 0; i < iquote_paths.len; i++) {
        format_path(pathbuf, iquote_paths.data[i], filename);

        if (file_exists(pathbuf)) {
          *idx = INCL_REL;
          return noalloc ? (void *)1 : arena_strdup(&cc1_arena, pathbuf);
        }
      }
    }
    *idx = 0;
  }

  for (; *idx < include_paths.len; (*idx)++) {
    format_path(pathbuf, include_paths.data[*idx], filename);

    if (file_exists(pathbuf))
      return noalloc ? (void *)1 : arena_strdup(&cc1_arena, pathbuf);
  }

  // macOS framework header search: #include <Framework/Header.h>
  // -> <fw_dir>/Framework.framework/Headers/Header.h
  const char *slash = strchr(filename, '/');
  if (slash && slash > filename && slash[1] != '\0') {
    size_t fw_len = (size_t)(slash - filename);
    const char *hdr = slash + 1;

    // Also check sub-frameworks when included from inside an umbrella .framework
    if (dir && *idx <= include_paths.len) {
      const char *fw_marker = strstr(dir, ".framework/");
      if (fw_marker) {
        size_t umb_len = (size_t)(fw_marker - dir) + strlen(".framework");
        if (PATH_MAX > snprintf(pathbuf, PATH_MAX, "%.*s/Frameworks/%.*s.framework/Headers/%s",
                                (int)umb_len, dir, (int)fw_len, filename, hdr) &&
            file_exists(pathbuf)) {
          *idx = include_paths.len + framework_paths.len;
          return noalloc ? (void *)1 : arena_strdup(&cc1_arena, pathbuf);
        }
      }
    }

    int fw_start = *idx > include_paths.len ? *idx - include_paths.len : 0;
    for (int i = fw_start; i < framework_paths.len; i++) {
      if (PATH_MAX <= snprintf(pathbuf, PATH_MAX, "%s/%.*s.framework/Headers/%s",
                               framework_paths.data[i], (int)fw_len, filename, hdr))
        continue;
      if (file_exists(pathbuf)) {
        *idx = include_paths.len + i;
        return noalloc ? (void *)1 : arena_strdup(&cc1_arena, pathbuf);
      }
    }
  }
  return NULL;
}

static const char *search_include_paths(const char *filename, const char *dir) {
  return search_include_paths2(filename, dir, &(InclIdx){INCL_REL}, false);
}

static char *read_filename(Token **rest, Token *tok, const char **dir) {
  // Pattern 3: #include FOO
  // In this case FOO must be macro-expanded to either
  // a single string token or a sequence of "<" ... ">".
  bool is_expanded = false;
  if (tok->kind == TK_IDENT) {
    tok = expand_tok(tok);
    is_expanded = true;
  }

  char *filename = NULL;
  if ((tok->kind == TK_STR && tok->loc[0] == '"') ||
      (tok->kind == TK_INVALID && tok->len >= 2 &&
       tok->loc[0] == '"' && tok->loc[tok->len - 1] == '"')) {
    // Pattern 1: #include "foo.h"
    // A double-quoted filename for #include is a special kind of
    // token, and we don't want to interpret any escape sequences in it.
    // For example, "\f" in "C:\foo" is not a formfeed character but
    // just two non-control characters, backslash and f.
    // So we don't want to use token->str.
    filename = arena_copy_string(&cc1_arena, tok->loc + 1, tok->len - 2);
    *dir = (tok->origin ? tok->origin : tok)->file->name;
  } else if (!is_expanded && tok->loc && tok->loc[0] == '<') {
    // Pattern 2 (raw source): scan <h-char-sequence> directly to first '>' before newline.
    Token *start = tok;
    const char *p = start->loc + 1;
    while (*p && *p != '>' && *p != '\n')
      p++;
    if (*p != '>')
      error_tok(tok, "expected '>'");
    filename = arena_copy_string(&cc1_arena, start->loc + 1, (size_t)(p - (start->loc + 1)));
    while (tok->kind != TK_EOF && tok->file == start->file) {
      const char *tloc = tok->ucn_loc ? tok->ucn_loc : tok->loc;
      int tlen = tok->ucn_loc ? tok->ucn_len : tok->len;
      if (tloc < start->loc || tloc + tlen > p)
        break;
      tok = tok->next;
    }
    if (tok->kind != TK_EOF && tok->file == start->file) {
      const char *tloc = tok->ucn_loc ? tok->ucn_loc : tok->loc;
      int tlen = tok->ucn_loc ? tok->ucn_len : tok->len;
      if (tloc >= start->loc && tloc <= p && tloc + tlen > p + 1)
        error_tok(tok, "extra token");
    }
  } else if (tok->kind == TK_LANGLE) {
    // Pattern 2 (macro-expanded): #include FOO -> <...>
    Token *start = tok;
    tok = tok->next;
    for (; tok->kind != TK_RANGLE; tok = tok->next)
      if (tok->kind == TK_EOF)
        error_tok(tok, "expected '>'");
    filename = join_tokens(start->next, tok, false);
  }

  if (filename && *filename != '\0') {
    if (rest)
      *rest = tok->next;
    else
      skip_line(tok->next);
    return filename;
  }
  error_tok(tok, "expected a filename");
}

static char *read_include_filename(Token *tok, const char **dir) {
  return read_filename(NULL, tok, dir);
}

static Token *include_file(Token *tok, const char *path, Token *filename_tok, InclIdx idx) {
  if (incl_depth >= 200)
    error_tok(filename_tok, "#include nested too deeply");

  char realpathbuf[PATH_MAX];
  get_realpath(path, realpathbuf);

  if (hashmap_get(&pragma_once, realpathbuf))
    return tok;

  char *guard_name = hashmap_get(&include_guards, path);
  if (guard_name && hashmap_get(&macros, guard_name))
    return tok;

  bool is_syshdr = filename_tok->file->is_syshdr || in_sysincl_path(idx);
  Token *end = NULL;
  Token *start = tokenize_file_ex(path, filename_tok, &end, is_syshdr);
  start->file->incl_idx = idx;
  start->file->is_syshdr = is_syshdr;
  add_dep_file(path, start->file->is_syshdr);

  if (!end) {
    Token *t = add_fmark(start);
    if (t == start)
      return tok;
    t->next = tok;
    return t;
  }

  if (Is_hash(start) &&
      equal(start->next, "ifndef") &&
      start->next->next->kind == TK_IDENT &&
      equal(end, "endif"))
    start->next->is_incl_guard = end->is_incl_guard = true;

  Token *iend = copy_token(end);
  iend->kind = TK_INCL_END;
  iend->len = 0;
  iend->at_bol = true;
  iend->ival = incl_cond_base;
  iend->next = tok;
  incl_cond_base = cond_incl.cnt;
  incl_depth++;
  end->next = iend;
  return add_fmark(start);
}

static Token *embed_file(Token *cont, Token *tok, const char *path, Token *start) {
  tok = expand_tok(tok);
  Token *limit_seq = NULL;
  Token *if_empty_seq = NULL;
  Token *prefix_seq = NULL;
  Token *suffix_seq = NULL;

  for (;;) {
    if (equal(tok, "limit") || equal(tok, "__limit__")) {
      if (limit_seq)
        error_tok(tok, "duplicate 'limit' embed parameter");
      tok = skip_paren(limit_seq = skip_tk(tok->next, TK_LPAREN));
    } else if (equal(tok, "if_empty") || equal(tok, "__if_empty__")) {
      if (if_empty_seq)
        error_tok(tok, "duplicate 'if_empty' embed parameter");
      tok = skip_paren(if_empty_seq = skip_tk(tok->next, TK_LPAREN));
    } else if (equal(tok, "prefix") || equal(tok, "__prefix__")) {
      if (prefix_seq)
        error_tok(tok, "duplicate 'prefix' embed parameter");
      tok = skip_paren(prefix_seq = skip_tk(tok->next, TK_LPAREN));
    } else if (equal(tok, "suffix") || equal(tok, "__suffix__")) {
      if (suffix_seq)
        error_tok(tok, "duplicate 'suffix' embed parameter");
      tok = skip_paren(suffix_seq = skip_tk(tok->next, TK_LPAREN));
    } else {
      break;
    }
  }
  Token *dummy;
  int64_t limit = 0;
  if (limit_seq) {
    limit = eval_pp_const_expr(split_paren2(&dummy, limit_seq, NULL));
    if (limit < 0)
      error_tok(limit_seq, "embed limit cannot be negative");
  }

  if (!cont) {
    enum { EMBED_NOT_FOUND = 0, EMBED_FOUND = 1, EMBED_EMPTY = 2 };

    if (tok->kind != TK_EOF)
      return new_num_token(EMBED_NOT_FOUND, start, NULL);

    FILE *fp;
    if (!path || !(fp = fopen(path, "r")))
      return new_num_token(EMBED_NOT_FOUND, start, NULL);
    bool is_empty = !fread(&(char){0}, 1, sizeof(char), fp);
    fclose(fp);
    if (is_empty || (limit_seq && limit == 0))
      return new_num_token(EMBED_EMPTY, start, NULL);
    return new_num_token(EMBED_FOUND, start, NULL);
  }
  if (tok->kind != TK_EOF)
    error_tok(start, "unknown embed parameter");

  FILE *fp;
  if (!path || !(fp = fopen(path, "r")))
    error_tok(start, "%s: cannot open file: %s", path, strerror(errno));

  Token head = {0};
  Token *cur = &head;
  for (; !limit_seq || limit > 0; limit--) {
    unsigned char buf;
    if (!fread(&buf, 1, sizeof(buf), fp))
      break;

    if (cur != &head)
      cur = cur->next = make_token(",", start, NULL);

    cur = cur->next = new_num_token(buf, start, NULL);
  }
  fclose(fp);
  if (cur == &head) {
    if (if_empty_seq)
      return split_paren2(&dummy, if_empty_seq, cont);
    return cont;
  }
  if (prefix_seq)
    head.next = split_paren2(&dummy, prefix_seq, head.next);
  if (suffix_seq)
    cur->next = split_paren2(&dummy, suffix_seq, cont);
  else
    cur->next = cont;
  return head.next;
}

// Read #line arguments
static void read_line_marker(Token **rest, Token *tok, bool is_line_dir) {
  Token *start = tok;
  Token *raw = split_line(rest, tok);
  Token *last = start;
  for (Token *t = raw; t->kind != TK_EOF; t = t->next) {
    if (t->file == start->file)
      last = t;
  }
  tok = expand_tok(raw);

  int64_t line_no = 0;
  if (tok->kind != TK_PP_NUM)
    error_tok(tok, "invalid line marker");
  for (int i = 0; i < tok->len; i++) {
    if (!Isdigit(tok->loc[i]) || line_no > (INT64_MAX - 9) / 10)
      error_tok(tok, "invalid line marker");
    line_no = line_no * 10 + (tok->loc[i] - '0');
  }
  if (is_iso_user_tok(start) && is_line_dir && (line_no <= 0 || line_no > 2147483647))
    error_tok(tok, "invalid line marker");

  /* Physical line immediately following the #line directive itself (C17 6.10.4p2). */
  int64_t next_phys = (int64_t)last->line_no + (int64_t)last->display_line_no + 1;
  start->file->line_delta = line_no - next_phys;

  tok = tok->next;
  if (tok->kind == TK_EOF)
    return;

  if (tok->kind != TK_STR)
    error_tok(tok, "filename expected");
  if (tok->str_invalid)
    error_tok(tok, "invalid string literal in #line directive");
  if (is_iso_user_tok(start) && is_line_dir && tok->loc[0] != '"')
    error_tok(tok, "invalid filename in #line directive");

  if (is_iso_user_tok(start) && is_line_dir && tok->next->kind != TK_EOF)
    error_tok(tok->next, "extra tokens at end of #line directive");

  start->file->display_file_no = add_display_file(tok->str);
  *rest = add_fmark2(*rest, next_phys);
}

static void finalize_tok2(Token *tok, Token *orig) {
  tok->display_file_no = orig->file->display_file_no;
  int64_t lno = (int64_t)orig->file->line_delta + (int64_t)orig->line_no + (int64_t)orig->display_line_no;
  if (lno > INT_MAX)
    lno = INT_MAX;
  else if (lno < INT_MIN)
    lno = INT_MIN;
  tok->display_line_no = (int)lno;
  tok->is_root = true;
}

static void finalize_tok(Token *tok) {
  Token *orig;
  if (tok->origin) {
    orig = tok->origin;
    orig->is_root = true;
  } else {
    orig = tok;
  }
  finalize_tok2(tok, orig);
}

void preprocess2(Token *tok, Token **cur) {
  Macro *start_m = locked_macros;
  Token **saved_root_cur = pp_root_cur;
  pp_root_cur = cur;

  for (; tok->kind != TK_EOF; pop_macro_lock(tok)) {
    if (tok->kind == TK_INCL_END) {
      tok = handle_incl_end(tok);
      continue;
    }
    if (tok->kind == TK_IDENT && !tok->dont_expand) {
      Macro *m = hashmap_get2(&macros, tok->loc, tok->len);
      if (m && expand_macro(&tok, tok, m, true))
        continue;
    }

    if (Is_hash(tok) && (!locked_macros || tok->is_pragma_op)) {
      tok = directives(cur, tok, true);
      continue;
    }

    finalize_tok(tok);

    (*cur) = (*cur)->next = tok;
    tok = tok->next;
  }
  (*cur)->next = tok;

  CondIncl *cond;
  if (get_cond_incl(&cond))
    error_tok(cond->tok, "unterminated conditional directive");

  if (start_m != locked_macros)
    internal_error();
  pp_root_cur = saved_root_cur;
}

static Token *pass_line(Token **cur, Token *tok) {
  Token *start = tok;
  tok = get_line(cur, start);

  for (Token *t = start; t != tok; t = t->next)
    finalize_tok(t);

  return tok;
}

static Token *directives(Token **cur, Token *start, bool is_root) {
  Token *tok = start->next;

  if (tok->at_bol)
    return tok;

  if (equal(tok, "embed")) {
    if (is_iso_user_tok(start) && opt_std < STD_C23)
      error_tok(tok, "'#embed' is a C23 extension");
    Token *file_tok = tok->next;
    Token *cont;
    const char *dir = NULL;
    char *filename = read_filename(&tok, split_line(&cont, file_tok), &dir);
    const char *path = search_include_paths(filename, dir);
    if (ignore_missing_dep(path, filename, file_tok))
      return cont;
    return embed_file(cont, tok, path, file_tok);
  }

  if (equal(tok, "include")) {
    Token *file_tok = tok->next;
    const char *dir = NULL;
    char *filename = read_include_filename(split_line(&tok, file_tok), &dir);

    InclIdx idx = INCL_REL;
    const char *path = search_include_paths2(filename, dir, &idx, false);
    if (ignore_missing_dep(path, filename, file_tok))
      return tok;
    return include_file(tok, path, file_tok, idx);
  }

  if (equal(tok, "include_next")) {
    if (is_iso_user_tok(start))
      error_tok(tok, "'#include_next' is a GNU extension");
    Token *file_tok = tok->next;
    const char *dir = NULL;
    char *filename = read_include_filename(split_line(&tok, file_tok), &dir);

    InclIdx idx = file_tok->file->incl_idx + 1;
    const char *path = search_include_paths2(filename, dir, &idx, false);
    if (ignore_missing_dep(path, filename, file_tok))
      return tok;
    return include_file(tok, path, file_tok, idx);
  }

  if (equal(tok, "define")) {
    read_macro_definition(&tok, tok->next);
    return tok;
  }

  if (equal(tok, "def")) {
    if (is_iso_user_tok(start))
      error_tok(tok, "'#def' is not a standard preprocessor directive");
    read_macro_definition2(&tok, tok->next);
    return tok;
  }

  if (equal(tok, "undef")) {
    tok = tok->next;
    if (tok->at_bol || tok->kind != TK_IDENT)
      error_tok(tok, "macro name must be an identifier");
    if (is_iso_user_tok(tok)) {
      if (equal(tok, "defined"))
        error_tok(tok, "'defined' cannot be used as a macro name");
      if (equal(tok, "__VA_ARGS__"))
        error_tok(tok, "'__VA_ARGS__' cannot be used as a macro name");
      if (opt_std >= STD_C23 && equal(tok, "__VA_OPT__"))
        error_tok(tok, "'__VA_OPT__' cannot be used as a macro name");
      if (is_predefined_macro_name(tok))
        error_tok(tok, "undefining predefined macro '%.*s'", tok->len, tok->loc);
    }
    undef_macro2(tok);
    return skip_line(tok->next);
  }

  if (equal(tok, "if")) {
    bool active = eval_pp_const_expr(split_line(&tok, tok->next));
    push_cond_incl(start, active);
    if (!active)
      return skip_cond_incl(tok);
    return tok;
  }

  if (equal(tok, "ifdef") || equal(tok, "ifndef")) {
    bool is_ifndef = (tok->loc[2] == 'n');
    if (tok->next->at_bol)
      error_tok(tok, "expected an identifier");
    bool active = has_macro(tok->next) ^ is_ifndef;
    push_cond_incl(tok, active);
    tok = skip_line(tok->next->next);
    if (!active)
      return skip_cond_incl(tok);
    return tok;
  }

  if (equal(tok, "elif")) {
    CondIncl *cond;
    if (!get_cond_incl(&cond) || cond->is_else)
      error_tok(start, "stray #elif");
    cond->tok->is_incl_guard = false;

    if (!cond->been_active && eval_pp_const_expr(split_line(&tok, tok->next))) {
      cond->been_active = true;
      return tok;
    }
    return skip_cond_incl(tok);
  }

  if (equal(tok, "elifdef") || equal(tok, "elifndef")) {
    bool is_neg = (tok->loc[4] == 'n');
    const char *dname = is_neg ? "#elifndef" : "#elifdef";
    if (opt_std < STD_C23 && is_iso_user_tok(start))
      error_tok(tok, "'%s' is a C23 extension", dname);
    CondIncl *cond;
    if (!get_cond_incl(&cond) || cond->is_else)
      error_tok(start, "stray %s", dname);
    cond->tok->is_incl_guard = false;

    if (!cond->been_active) {
      if (tok->next->at_bol || tok->next->kind != TK_IDENT)
        error_tok(tok->next, "macro name must be an identifier");
      if (!tok->next->next->at_bol && tok->next->next->kind != TK_EOF &&
          is_iso_user_tok(start))
        error_tok(tok->next->next, "extra tokens at end of %s directive", dname);
      if (has_macro(tok->next) ^ is_neg) {
        cond->been_active = true;
        return skip_line(tok->next->next);
      }
    }
    return skip_cond_incl(tok);
  }

  if (equal(tok, "else")) {
    CondIncl *cond;
    if (!get_cond_incl(&cond) || cond->is_else)
      error_tok(start, "stray #else");
    cond->tok->is_incl_guard = false;
    cond->is_else = true;

    tok = skip_line(tok->next);

    if (cond->been_active)
      return skip_cond_incl(tok);
    return tok;
  }

  if (equal(tok, "endif")) {
    CondIncl *cond;
    if (!get_cond_incl(&cond))
      error_tok(start, "stray #endif");

    if (tok->is_incl_guard && cond->tok->is_incl_guard && tok->file == cond->tok->file) {
      Token *name_tok = cond->tok->next;
      char *guard_name = arena_copy_string(&pp_arena, name_tok->loc, name_tok->len);
      hashmap_put(&include_guards, tok->file->name, guard_name);
    }

    cond_incl.cnt--;
    return skip_line(tok->next);
  }

  if (equal(tok, "line")) {
    read_line_marker(&tok, tok->next, true);
    return tok;
  }

  if (tok->kind == TK_PP_NUM) {
    if (is_iso_user_tok(start) && !start->file->is_preprocessed)
      error_tok(tok, "GNU linemarker directive is not allowed in ISO C");
    read_line_marker(&tok, tok, false);
    return tok;
  }

  if (equal(tok, "error"))
    error_tok(tok, "error");

  if (equal(tok, "warning")) {
    if (is_iso_user_tok(start) && opt_std < STD_C23)
      error_tok(tok, "'#warning' is a C23 extension");
    warn_tok(tok, "warning");
    do {
      tok = tok->next;
    } while (!tok->at_bol);
    return tok;
  }

  if (is_root) {
    if (equal(tok, "pragma")) {
      if (!tok->next->at_bol && equal(tok->next, "once")) {
        Token *orig = tok->origin ? tok->origin : tok;
        if (orig->file && !orig->file->is_placeholder && strcmp(orig->file->name, "-") != 0) {
          char realpathbuf[PATH_MAX];
          if (realpath(orig->file->name, realpathbuf))
            hashmap_put(&pragma_once, arena_strdup(&cc1_arena, realpathbuf), (void *)1);
        }
        return skip_line(tok->next->next);
      }
      if (!tok->next->at_bol && equal(tok->next, "pack") && !tok->next->next->at_bol) {
        Token *rest = NULL;
        Token *args = expand_tok(split_line(&rest, tok->next->next));
        Token *pack_tok = tok->next;
        finalize_tok(start);
        finalize_tok(tok);
        finalize_tok(pack_tok);
        *cur = (*cur)->next = start;
        *cur = (*cur)->next = tok;
        *cur = (*cur)->next = pack_tok;
        for (Token *t = args; t->kind != TK_EOF; t = t->next) {
          t->at_bol = false;
          finalize_tok(t);
          *cur = (*cur)->next = t;
        }
        return rest;
      }
      return pass_line(cur, start);
    }
  }

  error_tok(tok, "invalid preprocessor directive");
}

void define_macro_cli(const char *str) {
  static File file = {.name = "<command-line>", .is_placeholder = true};
  const char *eq = strchr(str, '=');
  if (eq) {
    char *lhs = arena_copy_string(&pp_arena, str, (size_t)(eq - str));
    file.contents = lhs;
    Token *tok = tokenize(&file, NULL, NULL);
    Macro *m = read_macro_name(&tok, tok);
    if (tok->kind != TK_EOF)
      error_tok(tok, "invalid macro name in -D option");

    file.contents = eq + 1;
    Token *body = tokenize(&file, NULL, NULL);
    Token *last = body;
    if (body->kind != TK_EOF) {
      body->has_space = true;
      while (last->next && last->next->kind != TK_EOF)
        last = last->next;
    }
    m->body = body;
    chk_macro_startend(m->body, last);
    chk_macro_hash(m);
    file.contents = NULL;
    return;
  }

  file.contents = str;
  Token *tok = tokenize(&file, NULL, NULL);
  Macro *m = read_macro_name(&tok, tok);
  if (tok->kind != TK_EOF)
    error_tok(tok, "invalid macro name in -D option");

  Token *one = make_token("1", tok, tok);
  one->has_space = true;
  m->body = one;
  file.contents = NULL;
}

void define_macro(const char *name, const char *buf) {
  static File file = {.name = "<built-in>", .is_placeholder = true};
  file.contents = buf;
  new_macro(name, true)->body = tokenize(&file, NULL, NULL);
  file.contents = NULL;
}

void undef_macro(const char *name) {
  hashmap_delete(&macros, name);
}

static void undef_macro2(Token *tok) {
  hashmap_delete2(&macros, tok->loc, tok->len);
}

static void add_builtin(const char *name, macro_handler_fn *fn, bool align) {
  Macro *m = new_macro(name, true);
  m->handler = fn;
  m->align = align;
}

static Token *file_macro(Token *start) {
  Token *tok = start;
  if (tok->origin)
    tok = tok->origin;

  const char *name = display_files.data[tok->file->display_file_no];
  return make_token(quote_string(name), start, start->next);
}

static Token *line_macro(Token *start) {
  Token *tok = start;
  if (tok->origin)
    tok = tok->origin;
  int64_t val = tok->line_no;
  val += tok->display_line_no;
  val += tok->file->line_delta;
  if (val < 0)
    val = 0;
  return new_num_token(val, tok, start->next);
}

// __COUNTER__ is expanded to serial values starting from 0.
static Token *counter_macro(Token *start) {
  static uint32_t i;
  if (i > 2147483648)
    error_tok(start, "__COUNTER__ exceeded 2147483648");
  return new_num_token(i++, start, start->next);
}

// __DATE__ is expanded to the current date, e.g. "May 17 2020".
static Token *date_macro(Token *start) {
  static char *str;
  if (!str) {
    if (!cur_time)
      cur_time = localtime(&(time_t){time(NULL)});

    static const char mon[][4] = {
      "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
    };
    str = arena_format(&cc1_arena, "\"%s %2d %d\"", mon[cur_time->tm_mon],
                       cur_time->tm_mday, cur_time->tm_year + 1900);
  }
  return make_token(str, start, start->next);
}

// __TIME__ is expanded to the current time, e.g. "13:34:03".
static Token *time_macro(Token *start) {
  static char *str;
  if (!str) {
    if (!cur_time)
      cur_time = localtime(&(time_t){time(NULL)});

    str = arena_format(&cc1_arena, "\"%02d:%02d:%02d\"", cur_time->tm_hour,
                       cur_time->tm_min, cur_time->tm_sec);
  }
  return make_token(str, start, start->next);
}

// __TIMESTAMP__ is expanded to a string describing the last
// modification time of the current file. E.g.
// "Fri Jul 24 01:32:50 2020"
static Token *timestamp_macro(Token *start) {
  static File *last_file;
  static const char *str;
  if (!str || last_file != start->file) {
    last_file = start->file;
    struct stat st;
    if (stat(start->file->name, &st) != 0) {
      str = "\"??? ??? ?? ??:??:?? ????\"";
    } else {
      char buf[30];
      ctime_r(&st.st_mtime, &buf[1]);
      buf[0] = buf[25] = '\"';
      buf[26] = '\0';
      str = arena_strdup(&cc1_arena, buf);
    }
  }
  return make_token(str, start, start->next);
}

static Token *base_file_macro(Token *start) {
  if (!base_file_str)
    base_file_str = quote_string(base_file);
  return make_token(base_file_str, start, start->next);
}

static Token *pragma_macro(Token *start) {
  Token *str_tok = NULL;
  Token *tok = scan_pragma_op(start, &str_tok, NULL);
  const char *s = str_tok->loc;
  const char *e = s + str_tok->len;
  if (s + 1 < e && s[0] == 'u' && s[1] == '8')
    s += 2;
  else if (s < e && (*s == 'L' || *s == 'u' || *s == 'U'))
    s++;
  if (s < e && *s == '"') s++;
  if (e > s && e[-1] == '"') e--;
  char *buf = arena_malloc(&cc1_arena, (size_t)(e - s) + 16);
  char *q = buf;
  memcpy(q, "#pragma ", 8);
  q += 8;
  while (s < e) {
    if (*s == '\\' && s + 1 < e && (s[1] == '"' || s[1] == '\\'))
      s++;
    *q++ = *s++;
  }
  *q = '\0';

  Token *end;
  Token *hash = tokenize_buf(buf, start, &end);
  hash->at_bol = true;
  hash->is_pragma_op = true;
  if (!tok->at_bol) {
    Token *eol = new_pmark(tok);
    eol->at_bol = true;
    eol->has_space = tok->has_space;
    eol->next = tok;
    end->next = eol;
  } else {
    end->next = tok;
  }
  return hash;
}

static Token *has_include_impl(Token *start, bool is_next) {
  Token *file_tok = skip_tk(start->next, TK_LPAREN);
  InclIdx idx = is_next ? (file_tok->file->incl_idx + 1) : INCL_REL;
  const char *dir = NULL;
  Token *end;
  char *filename = read_include_filename(split_paren_pop_locks(&end, start, file_tok), &dir);
  bool found = search_include_paths2(filename, dir, &idx, true);
  return new_bool_int_token(found, start, end);
}

static Token *has_include_macro(Token *start) {
  return has_include_impl(start, false);
}

static Token *has_include_next_macro(Token *start) {
  return has_include_impl(start, true);
}

static Token *has_embed_macro(Token *start) {
  Token *tok = skip_tk(start->next, TK_LPAREN);
  Token *end;

  const char *dir = NULL;
  char *filename = read_filename(&tok, split_paren_pop_locks(&end, start, tok), &dir);
  const char *path = search_include_paths(filename, dir);
  Token *tok2 = embed_file(NULL, tok, path, start->next->next);
  tok2->next = end;
  return tok2;
}

static Token *has_attribute_macro(Token *start) {
  Token *tok = skip_tk(start->next, TK_LPAREN);
  Token *end;
  Token *arg = expand_tok(split_paren_pop_locks(&end, start, tok));

  bool val = is_supported_attr(arg);
  if (arg->next->kind != TK_EOF)
    error_tok(arg->next, "expected ')'");

  return new_bool_int_token(val, start, end);
}

static Token *has_c_attribute_macro(Token *start) {
  Token *tok = skip_tk(start->next, TK_LPAREN);
  Token *end;
  Token *arg = expand_tok(split_paren_pop_locks(&end, start, tok));

  const char *str = supported_c_attr(&arg, arg);
  if (arg->next->kind != TK_EOF)
    error_tok(arg->next, "expected ')'");

  return make_token(str ? str : "0", start, end);
}

static Token *has_builtin_macro(Token *start) {
  Token *tok = skip_tk(start->next, TK_LPAREN);
  Token *end;
  Token *arg = expand_tok(split_paren_pop_locks(&end, start, tok));
  if (arg->kind != TK_IDENT)
    error_tok(arg, "expected builtin name");
  if (arg->next->kind != TK_EOF)
    error_tok(arg->next, "expected ')'");

  bool has_it = equal(arg, "__builtin_alloca") ||
                equal(arg, "__builtin_complex") ||
                equal(arg, "__builtin_constant_p") ||
                equal(arg, "__builtin_expect") ||
                equal(arg, "__builtin_expect_with_probability") ||
                equal(arg, "__builtin_offsetof") ||
                equal(arg, "__builtin_add_overflow") ||
                equal(arg, "__builtin_sub_overflow") ||
                equal(arg, "__builtin_mul_overflow") ||
                equal(arg, "__builtin_types_compatible_p") ||
                equal(arg, "__builtin_unreachable") ||
                equal(arg, "__builtin_c23_va_start") ||
                equal(arg, "__builtin_va_start") ||
                equal(arg, "__builtin_va_copy") ||
                equal(arg, "__builtin_va_end") ||
                equal(arg, "__builtin_va_arg");

  if (!has_it && !is_strict_iso_std()) {
    has_it = equal(arg, "__builtin_assume") ||
             equal(arg, "__builtin_unpredictable") ||
             equal(arg, "__builtin_clz") ||
             equal(arg, "__builtin_clzl") ||
             equal(arg, "__builtin_clzll") ||
             equal(arg, "__builtin_ctz") ||
             equal(arg, "__builtin_ctzl") ||
             equal(arg, "__builtin_ctzll") ||
             equal(arg, "__builtin_popcount") ||
             equal(arg, "__builtin_popcountl") ||
             equal(arg, "__builtin_popcountll") ||
             equal(arg, "__builtin_ffs") ||
             equal(arg, "__builtin_ffsl") ||
             equal(arg, "__builtin_ffsll") ||
             equal(arg, "__builtin_parity") ||
             equal(arg, "__builtin_parityl") ||
             equal(arg, "__builtin_parityll") ||
             equal(arg, "__builtin_bswap16") ||
             equal(arg, "__builtin_bswap32") ||
             equal(arg, "__builtin_bswap64") ||
             equal(arg, "__builtin_bitreverse8") ||
             equal(arg, "__builtin_bitreverse16") ||
             equal(arg, "__builtin_bitreverse32") ||
             equal(arg, "__builtin_bitreverse64") ||
             equal(arg, "__builtin_rotateleft8") ||
             equal(arg, "__builtin_rotateleft16") ||
             equal(arg, "__builtin_rotateleft32") ||
             equal(arg, "__builtin_rotateleft64") ||
             equal(arg, "__builtin_rotateright8") ||
             equal(arg, "__builtin_rotateright16") ||
             equal(arg, "__builtin_rotateright32") ||
             equal(arg, "__builtin_rotateright64") ||
             equal(arg, "__builtin_prefetch") ||
             equal(arg, "__builtin_trap") ||
             equal(arg, "__builtin_bzero") ||
             equal(arg, "__builtin_memcpy") ||
             equal(arg, "__builtin_memmove") ||
             equal(arg, "__builtin_memset") ||
             equal(arg, "__builtin_memcmp") ||
             equal(arg, "__builtin_strlen") ||
             equal(arg, "__builtin_strcmp") ||
             equal(arg, "__builtin_strncmp") ||
             equal(arg, "__builtin_strcpy") ||
             equal(arg, "__builtin_strncpy") ||
             equal(arg, "__builtin_strchr") ||
             equal(arg, "__builtin_strrchr") ||
             equal(arg, "__builtin_abs") ||
             equal(arg, "__builtin_labs") ||
             equal(arg, "__builtin_llabs") ||
             equal(arg, "__builtin_fabs") ||
             equal(arg, "__builtin_fabsf") ||
             equal(arg, "__builtin_fabsl") ||
             equal(arg, "__builtin_sqrt") ||
             equal(arg, "__builtin_sqrtf") ||
             equal(arg, "__builtin_sqrtl") ||
             equal(arg, "__builtin_floor") ||
             equal(arg, "__builtin_floorf") ||
             equal(arg, "__builtin_floorl") ||
             equal(arg, "__builtin_ceil") ||
             equal(arg, "__builtin_ceilf") ||
             equal(arg, "__builtin_ceill") ||
             equal(arg, "__builtin_trunc") ||
             equal(arg, "__builtin_truncf") ||
             equal(arg, "__builtin_truncl") ||
             equal(arg, "__builtin_round") ||
             equal(arg, "__builtin_roundf") ||
             equal(arg, "__builtin_roundl") ||
             equal(arg, "__builtin_fmin") ||
             equal(arg, "__builtin_fminf") ||
             equal(arg, "__builtin_fminl") ||
             equal(arg, "__builtin_fmax") ||
             equal(arg, "__builtin_fmaxf") ||
             equal(arg, "__builtin_fmaxl") ||
             equal(arg, "__builtin_fma") ||
             equal(arg, "__builtin_fmaf") ||
             equal(arg, "__builtin_fmal") ||
             equal(arg, "__builtin_copysign") ||
             equal(arg, "__builtin_copysignf") ||
             equal(arg, "__builtin_copysignl") ||
             equal(arg, "__builtin_inf") ||
             equal(arg, "__builtin_inff") ||
             equal(arg, "__builtin_infl") ||
             equal(arg, "__builtin_huge_val") ||
             equal(arg, "__builtin_huge_valf") ||
             equal(arg, "__builtin_huge_vall") ||
             equal(arg, "__builtin_nan") ||
             equal(arg, "__builtin_nanf") ||
             equal(arg, "__builtin_nanl") ||
             equal(arg, "__atomic_load_n") ||
             equal(arg, "__atomic_load") ||
             equal(arg, "__atomic_store_n") ||
             equal(arg, "__atomic_store") ||
             equal(arg, "__atomic_exchange_n") ||
             equal(arg, "__atomic_exchange") ||
             equal(arg, "__atomic_compare_exchange_n") ||
             equal(arg, "__atomic_compare_exchange") ||
             equal(arg, "__atomic_fetch_add") ||
             equal(arg, "__atomic_fetch_sub") ||
             equal(arg, "__atomic_fetch_and") ||
             equal(arg, "__atomic_fetch_or") ||
             equal(arg, "__atomic_fetch_xor") ||
             equal(arg, "__atomic_fetch_nand") ||
             equal(arg, "__atomic_add_fetch") ||
             equal(arg, "__atomic_sub_fetch") ||
             equal(arg, "__atomic_and_fetch") ||
             equal(arg, "__atomic_or_fetch") ||
             equal(arg, "__atomic_xor_fetch") ||
             equal(arg, "__atomic_nand_fetch") ||
             equal(arg, "__atomic_thread_fence") ||
             equal(arg, "__atomic_signal_fence") ||
             equal(arg, "__atomic_test_and_set") ||
             equal(arg, "__atomic_clear") ||
             equal(arg, "__sync_fetch_and_add") ||
             equal(arg, "__sync_fetch_and_sub") ||
             equal(arg, "__sync_fetch_and_or") ||
             equal(arg, "__sync_fetch_and_and") ||
             equal(arg, "__sync_fetch_and_xor") ||
             equal(arg, "__sync_fetch_and_nand") ||
             equal(arg, "__sync_add_and_fetch") ||
             equal(arg, "__sync_sub_and_fetch") ||
             equal(arg, "__sync_or_and_fetch") ||
             equal(arg, "__sync_and_and_fetch") ||
             equal(arg, "__sync_xor_and_fetch") ||
             equal(arg, "__sync_nand_and_fetch") ||
             equal(arg, "__sync_bool_compare_and_swap") ||
             equal(arg, "__sync_val_compare_and_swap") ||
             equal(arg, "__sync_lock_test_and_set") ||
             equal(arg, "__sync_lock_release") ||
             equal(arg, "__sync_synchronize");
  }

  return new_bool_int_token(has_it, start, end);
}

static Token *has_extension_macro(Token *start) {
  Token *tok = skip_tk(start->next, TK_LPAREN);
  Token *end;
  Token *arg = expand_tok(split_paren_pop_locks(&end, start, tok));
  if (arg->kind != TK_IDENT)
    error_tok(arg, "expected extension name");
  if (arg->next->kind != TK_EOF)
    error_tok(arg->next, "expected ')'");

  // Check clang/include/clang/Basic/Features.def, gcc/c/c-objc-common.cc
  bool has_it = equal(arg, "c_alignas") ||
                equal(arg, "c_alignof") ||
                equal(arg, "c_atomic") ||
                equal(arg, "c_generic_selections") ||
                equal(arg, "c_static_assert") ||
                equal(arg, "c_thread_local") ||
                equal(arg, "cxx_binary_literals") ||
                equal(arg, "c_fixed_enum") ||
                equal(arg, "c_countof");

  return new_bool_int_token(has_it, start, end);
}

void init_macros(void) {
  define_macro("__slimcc__", "1");

  define_macro("__STDC_EMBED_EMPTY__", "2");
  define_macro("__STDC_EMBED_FOUND__", "1");
  define_macro("__STDC_EMBED_NOT_FOUND__", "0");
  define_macro("__STDC_HOSTED__", "1");
  define_macro("__STDC__", "1");

  define_macro("__C99_MACRO_WITH_VA_ARGS", "1");
  if (pir_tinfo.loaded) {
    define_macro("__USER_LABEL_PREFIX__", pir_tinfo.sym_prefix);
  } else {
    define_macro("__USER_LABEL_PREFIX__",
                 (opt_pir_target && strstr(opt_pir_target, "darwin")) ? "_" : "");
  }

  // Target OS macros driven by pirc --print-target-info (frontend-independent)
  if (pir_tinfo.loaded) {
    if (!strcmp(pir_tinfo.obj_format, "elf"))
      define_macro("__ELF__", "1");

    if (!strcmp(pir_tinfo.os, "linux")) {
      define_macro("__unix", "1");
      define_macro("__unix__", "1");
      define_macro("__linux__", "1");
      define_macro("__linux", "1");
      define_macro("__gnu_linux__", "1");
      if (!is_iso_std) {
        define_macro("linux", "1");
        define_macro("unix", "1");
      }
    } else if (!strcmp(pir_tinfo.os, "macos")) {
      define_macro("__unix", "1");
      define_macro("__unix__", "1");
      define_macro("__APPLE__", "1");
      define_macro("__MACH__", "1");
      define_macro("__APPLE_CC__", "6000");
    } else if (!strcmp(pir_tinfo.os, "freebsd")) {
      define_macro("__unix", "1");
      define_macro("__unix__", "1");
      define_macro("__FreeBSD__", "14");
    } else if (!strcmp(pir_tinfo.os, "openbsd")) {
      define_macro("__unix", "1");
      define_macro("__unix__", "1");
      define_macro("__OpenBSD__", "1");
    } else if (!strcmp(pir_tinfo.os, "netbsd")) {
      define_macro("__unix", "1");
      define_macro("__unix__", "1");
      define_macro("__NetBSD__", "1");
    } else if (!strcmp(pir_tinfo.os, "dragonfly")) {
      define_macro("__unix", "1");
      define_macro("__unix__", "1");
      define_macro("__DragonFly__", "1");
    } else if (!strcmp(pir_tinfo.os, "windows")) {
      define_macro("_WIN32", "1");
      if (pir_tinfo.ptr_bytes == 8)
        define_macro("_WIN64", "1");
    }
  } else if (!opt_pir_target ||
             (!strstr(opt_pir_target, "windows") && !strstr(opt_pir_target, "mingw") &&
              !strstr(opt_pir_target, "elf") && !strstr(opt_pir_target, "eabi") &&
              !strstr(opt_pir_target, "none"))) {
    define_macro("__unix", "1");
    define_macro("__unix__", "1");
  }

  define_macro("__ORDER_BIG_ENDIAN__", "4321");
  define_macro("__ORDER_LITTLE_ENDIAN__", "1234");
  if (pir_tinfo.loaded) {
    if (pir_tinfo.is_big_endian) {
      define_macro("__BYTE_ORDER__", "4321");
      define_macro("__BIG_ENDIAN__", "1");
    } else {
      define_macro("__BYTE_ORDER__", "1234");
      define_macro("__LITTLE_ENDIAN__", "1");
    }
  } else {
    define_macro("__BYTE_ORDER__", "1234");
  }

  define_macro("__CHAR_BIT__", "8");
  define_macro("__BITINT_MAXWIDTH__", "65535");

  if (pir_tinfo.loaded) {
    const char *a = pir_tinfo.arch;
    if (!strcmp(a, "x86_64")) {
      define_macro("__x86_64__", "1");
      define_macro("__x86_64", "1");
      define_macro("__amd64__", "1");
      define_macro("__amd64", "1");
      /* Scalar FP math on x86_64 always uses SSE/SSE2 registers (no x87).
       * Note: Do NOT predefine __SSE2__, __SSE4_1__, __SSE4_2__, __AVX2__,
       * __AVX512F__, __BMI__, __BMI2__, __POPCNT__, __LZCNT__, or __FMA__:
       * cc-pir does not ship <emmintrin.h>/<immintrin.h>/<x86intrin.h>, and
       * upstream libraries (zstd, xxhash, opus, libpng, stb, libbf) include
       * missing intrinsic headers or emit _mm* intrinsics when those are set. */
      define_macro("__SSE_MATH__", "1");
      define_macro("__SSE2_MATH__", "1");
      if (pir_tinfo.has_hw_fma) {
        define_macro("__FP_FAST_FMA", "1");
        define_macro("__FP_FAST_FMAF", "1");
      }
    } else if (!strcmp(a, "aarch64")) {
      define_macro("__aarch64__", "1");
      define_macro("__arm64__", "1");
      define_macro("__arm64", "1");
      define_macro("__ARM_64BIT_STATE", "1");
      define_macro("__ARM_ARCH", "8");
      define_macro("__ARM_ARCH_ISA_A64", "1");
      define_macro("__ARM_FEATURE_UNALIGNED", "1");
      define_macro("__ARM_FEATURE_CLZ", "1");
      define_macro("__ARM_FEATURE_IDIV", "1");
      if (pir_tinfo.has_hw_fp)
        define_macro("__ARM_FP", "0xE");
      if (pir_tinfo.has_hw_fma)
        define_macro("__ARM_FEATURE_FMA", "1");
      define_macro("__AARCH64EL__", "1");
    } else if (!strcmp(a, "i386")) {
      define_macro("__i386__", "1");
      define_macro("__i386", "1");
    } else if (!strcmp(a, "riscv64")) {
      define_macro("__riscv", "1");
      define_macro("__riscv_xlen", "64");
    } else if (!strncmp(a, "riscv32", 7)) {
      define_macro("__riscv", "1");
      define_macro("__riscv_xlen", "32");
    } else if (!strcmp(a, "powerpc64le")) {
      define_macro("__powerpc__", "1");
      define_macro("__powerpc64__", "1");
      define_macro("__PPC64__", "1");
    } else if (!strcmp(a, "powerpc")) {
      define_macro("__powerpc__", "1");
      define_macro("__PPC__", "1");
    } else if (!strcmp(a, "sparc64")) {
      define_macro("__sparc__", "1");
      define_macro("__sparc64__", "1");
      define_macro("__arch64__", "1");
    } else if (!strcmp(a, "sparc")) {
      define_macro("__sparc__", "1");
    } else if (!strcmp(a, "mips64") || !strcmp(a, "mips64el")) {
      define_macro("__mips__", "1");
      define_macro("__mips64", "1");
    } else if (!strcmp(a, "mips") || !strcmp(a, "mipsel")) {
      define_macro("__mips__", "1");
    } else if (!strcmp(a, "s390x")) {
      define_macro("__s390__", "1");
      define_macro("__s390x__", "1");
    } else if (!strcmp(a, "loongarch64")) {
      define_macro("__loongarch__", "1");
      define_macro("__loongarch64", "1");
    } else if (!strcmp(a, "m68k")) {
      define_macro("__m68k__", "1");
    } else if (!strcmp(a, "xtensa")) {
      define_macro("__xtensa__", "1");
    } else if (!strcmp(a, "armv7") || !strcmp(a, "thumbv7em") ||
               !strcmp(a, "thumbv7m") || !strcmp(a, "thumbv6m")) {
      define_macro("__arm__", "1");
      define_macro("__ARMEL__", "1");
      if (strncmp(a, "thumb", 5) == 0)
        define_macro("__thumb__", "1");
      if (strncmp(a, "thumbv7", 7) == 0)
        define_macro("__thumb2__", "1");
    } else if (!strcmp(a, "avr")) {
      define_macro("__AVR__", "1");
      define_macro("__AVR", "1");
    } else if (!strcmp(a, "msp430")) {
      define_macro("__MSP430__", "1");
    } else if (!strcmp(a, "pic18")) {
      define_macro("__PIC18__", "1");
    } else if (!strcmp(a, "pic16")) {
      define_macro("__PIC16__", "1");
    } else if (!strcmp(a, "i8051")) {
      define_macro("__MCS51__", "1");
    } else if (!strcmp(a, "z80")) {
      define_macro("__Z80__", "1");
    } else if (!strcmp(a, "stm8")) {
      define_macro("__STM8__", "1");
    } else if (!strcmp(a, "mos6502")) {
      define_macro("__MOS6502__", "1");
    } else if (!strcmp(a, "mos65816")) {
      define_macro("__MOS65816__", "1");
    } else if (!strcmp(a, "i8086")) {
      define_macro("__I8086__", "1");
      define_macro("__IA16__", "1");
    } else if (!strcmp(a, "pic24")) {
      define_macro("__PIC24__", "1");
    } else if (!strcmp(a, "wasm32")) {
      define_macro("__wasm32__", "1");
    } else if (!strcmp(a, "wasm64")) {
      define_macro("__wasm64__", "1");
    }
  } else if (is_x64_pir_target()) {
    define_macro("__x86_64__", "1");
    define_macro("__x86_64", "1");
    define_macro("__amd64__", "1");
    define_macro("__amd64", "1");
    define_macro("__SSE_MATH__", "1");
    define_macro("__SSE2_MATH__", "1");
    define_macro("__LITTLE_ENDIAN__", "1");
  } else if (is_ilp32_pir_target()) {
    define_macro("__LITTLE_ENDIAN__", "1");
  } else if (is_ip16_pir_target()) {
    define_macro("__LITTLE_ENDIAN__", "1");
  } else if (opt_pir_target &&
             (strncmp(opt_pir_target, "aarch64", 7) == 0 ||
              strncmp(opt_pir_target, "arm64", 5) == 0)) {
    define_macro("__aarch64__", "1");
    define_macro("__arm64__", "1");
    define_macro("__arm64", "1");
    define_macro("__ARM_64BIT_STATE", "1");
    define_macro("__ARM_ARCH", "8");
    define_macro("__ARM_ARCH_ISA_A64", "1");
    define_macro("__ARM_FEATURE_UNALIGNED", "1");
    define_macro("__ARM_FEATURE_CLZ", "1");
    define_macro("__ARM_FEATURE_IDIV", "1");
    define_macro("__ARM_FP", "0xE");
    define_macro("__ARM_FEATURE_FMA", "1");
    define_macro("__LITTLE_ENDIAN__", "1");
    define_macro("__AARCH64EL__", "1");
  } else {
    define_macro("__LITTLE_ENDIAN__", "1");
  }
  define_macro("__CC_PIR__", "1");

  if (!is_iso_std) {
    if (pir_ptr_size() == 8)
      define_macro("__SIZEOF_INT128__", "16");
  }

  if (!is_strict_iso_std()) {
    define_macro("__ATOMIC_RELAXED", "0");
    define_macro("__ATOMIC_CONSUME", "1");
    define_macro("__ATOMIC_ACQUIRE", "2");
    define_macro("__ATOMIC_RELEASE", "3");
    define_macro("__ATOMIC_ACQ_REL", "4");
    define_macro("__ATOMIC_SEQ_CST", "5");
    define_macro("__GCC_ATOMIC_BOOL_LOCK_FREE", "2");
    define_macro("__GCC_ATOMIC_CHAR_LOCK_FREE", "2");
    define_macro("__GCC_ATOMIC_SHORT_LOCK_FREE", "2");
    define_macro("__GCC_ATOMIC_INT_LOCK_FREE", "2");
    define_macro("__GCC_ATOMIC_LONG_LOCK_FREE", "2");
    define_macro("__GCC_ATOMIC_LLONG_LOCK_FREE", "2");
    define_macro("__GCC_ATOMIC_POINTER_LOCK_FREE", "2");
    if (pir_ptr_size() >= 4) {
      define_macro("__GCC_HAVE_SYNC_COMPARE_AND_SWAP_1", "1");
      define_macro("__GCC_HAVE_SYNC_COMPARE_AND_SWAP_2", "1");
      define_macro("__GCC_HAVE_SYNC_COMPARE_AND_SWAP_4", "1");
      if (pir_ptr_size() == 8)
        define_macro("__GCC_HAVE_SYNC_COMPARE_AND_SWAP_8", "1");
    }
  }

  add_builtin("__DATE__", date_macro, true);
  add_builtin("__TIME__", time_macro, true);
  add_builtin("__FILE__", file_macro, true);
  add_builtin("__LINE__", line_macro, true);
  add_builtin("__COUNTER__", counter_macro, true);
  add_builtin("__TIMESTAMP__", timestamp_macro, true);
  add_builtin("__BASE_FILE__", base_file_macro, true);

  add_builtin("_Pragma", pragma_macro, false);

  add_builtin("__has_attribute", has_attribute_macro, true);
  add_builtin("__has_c_attribute", has_c_attribute_macro, true);
  add_builtin("__has_builtin", has_builtin_macro, true);
  add_builtin("__has_extension", has_extension_macro, true);
  add_builtin("__has_feature", has_extension_macro, true);
  add_builtin("__has_include", has_include_macro, true);
  add_builtin("__has_include_next", has_include_next_macro, true);
  add_builtin("__has_embed", has_embed_macro, true);
}

void dump_defines(FILE *out) {
  for (int32_t i = 0; i < macros.capacity; i++) {
    HashEntry *ent = &macros.buckets[i];
    if (!ent->key || ent->key == TOMBSTONE)
      continue;

    Macro *m = ent->val;
    if (m->handler)
      continue;

    fprintf(out, "#define %.*s", ent->keylen, ent->key);
    if (!m->is_objlike) {
      fprintf(out, "(");
      for (Token *t = m->params; t; t = t->next) {
        if (t != m->params)
          fprintf(out, ",");
        if (equal(t, "__VA_ARGS__"))
          break;
        fprintf(out, "%.*s", t->len, t->loc);
      }
      fprintf(out, m->has_va_arg ? "...)" : ")");
    }
    for (Token *t = m->body; t; t = t->next) {
      if (t->has_space || t == m->body)
        fprintf(out, " ");
      fprintf(out, "%.*s", t->len, t->loc);
    }
    fprintf(out, "\n");
  }
}

typedef enum {
  STR_NONE,
  STR_UTF8,
  STR_UTF16,
  STR_UTF32,
  STR_WIDE,
} StringKind;

static StringKind getStringKind(Token *tok) {
  if (tok->len >= 2 && !strncmp(tok->loc, "u8", 2))
    return STR_UTF8;

  switch (tok->loc[0]) {
  case '"': return STR_NONE;
  case 'u': return STR_UTF16;
  case 'U': return STR_UTF32;
  case 'L': return STR_WIDE;
  }
  internal_error();
}

// Concatenate adjacent string literals into a single string literal
// as per the C spec.
static void join_adjacent_string_literals(Token *tok) {
  Token *end = tok->next->next;
  while (end->kind == TK_STR)
    end = end->next;

  // If regular string literals are adjacent to wide string literals,
  // regular string literals are converted to the wide type.
  StringKind kind = getStringKind(tok);
  Type *basety = tok->ty->base;

  for (Token *t = tok->next; t != end; t = t->next) {
    StringKind k = getStringKind(t);
    if (kind == STR_NONE) {
      kind = k;
      basety = t->ty->base;
    } else if (k != STR_NONE && kind != k) {
      error_tok(t, "unsupported non-standard concatenation of string literals");
    }
  }

  if (basety->size > 1)
    for (Token *t = tok; t != end; t = t->next)
      if (t->ty->base->size == 1)
        tokenize_string_literal(t, basety);

  // Concatenate adjacent string literals.
  bool any_invalid = tok->str_invalid;
  int len = tok->ty->array_len;
  for (Token *t = tok->next; t != end; t = t->next) {
    any_invalid |= t->str_invalid;
    len = len + t->ty->array_len - 1;
  }

  char *buf = calloc(basety->size, len);

  int i = 0;
  for (Token *t = tok; t != end; t = t->next) {
    memcpy(buf + i, t->str, t->ty->size);
    i = i + t->ty->size - t->ty->base->size;
  }

  tok->ty = array_of(basety, len);
  tok->str = buf;
  tok->str_invalid = any_invalid;
  tok->next = end;
}

static bool is_gnu_attr(Token *tok) {
#define PutAttr(str)                             \
  do {                                           \
    hashmap_put(&map, str, (void *)1);           \
    hashmap_put(&map, "__" str "__", (void *)1); \
  } while (0)

  static HashMap map;
  if (map.capacity == 0) {
    PutAttr("alias");
    PutAttr("aligned");
    PutAttr("always_inline");
    PutAttr("cleanup");
    PutAttr("const");
    PutAttr("gnu_inline");
    PutAttr("noinline");
    PutAttr("noreturn");
    PutAttr("packed");
    PutAttr("pure");
    PutAttr("returns_twice");
    PutAttr("section");
    PutAttr("used");
    PutAttr("weak");

    if (!is_iso_std) {
      PutAttr("constructor");
      PutAttr("destructor");
      PutAttr("transparent_union");
    }
  }
  return hashmap_get2(&map, tok->loc, tok->len);
}

static bool is_supported_attr(Token *tok) {
  if (tok->kind != TK_IDENT)
    error_tok(tok, "expected attribute name");

  return is_gnu_attr(tok);
}

static const char *supported_c_attr(Token **rest, Token *tok) {
  Token *vendor = NULL;
  if (tok->kind == TK_IDENT && tok->next->kind == TK_COLON2) {
    vendor = tok;
    tok = tok->next->next;
  }
  *rest = tok;

  if (tok->kind != TK_IDENT)
    error_tok(tok, "expected attribute name");

  if (vendor && equal_ext(vendor, "gnu") && is_gnu_attr(tok))
    return "1";

  if (!vendor && (equal_ext(tok, "noreturn") || equal_ext(tok, "_Noreturn")))
    return "202311L";

  return NULL;
}

static void filter_attr(Token *tok, Token **lst, bool is_bracket) {
  bool first = true;
  for (;; first = false) {
    bool has_comma = false;
    while (consume_tk(&tok, tok, TK_COMMA))
      has_comma = true;

    if (tok->kind == TK_EOF)
      break;
    if (!first && !has_comma)
      error_tok(tok, "expected ','");

    bool is_supported;
    if (is_bracket)
      is_supported = supported_c_attr(&tok, tok);
    else
      is_supported = is_supported_attr(tok) ||
                     (!is_iso_user_tok(tok) && equal_ext(tok, "transparent_union"));

    Token *start = tok;
    if (consume_tk(&tok, tok->next, TK_LPAREN))
      tok = skip_paren(tok);
    else
      tok = tok->next;

    if (!is_bracket && is_iso_user_tok(start) &&
        (equal_ext(start, "constructor") ||
         equal_ext(start, "destructor") ||
         equal_ext(start, "transparent_union")))
      error_tok(start, "'%.*s' attribute is a GNU extension", start->len, start->loc);

    if (is_supported) {
      Token head = {0};
      Token *cur = &head;
      for (Token *t = start; t != tok; t = t->next)
        cur = cur->next = copy_token(t);
      cur->next = new_eof(tok);

      *lst = (*lst)->attr_next = preprocess3(head.next);
      (*lst)->kind = is_bracket ? TK_BATTR : TK_ATTR;
      (*lst)->attr_next = NULL;
    }
  }
}

static void stash_attr(Token *tok, Token *head, Token **attr_cur) {
  tok->attr_next = head->attr_next;
  head->attr_next = NULL;
  *attr_cur = head;
}

static Token *free_line(Token *start, Token *tok) {
  while (!tok->next->at_bol)
    tok = tok->next;
  Token *nxt = tok->next;
  to_freelist(start, tok);
  return nxt;
}

static Token *preprocess3(Token *tok) {
  Token head = {0};
  Token *cur = &head;

  Token attr_head = {0};
  Token *attr_cur = &attr_head;

  while (tok->kind != TK_EOF) {
    Token *start = tok;
    if (equal(tok, "__attribute__") || equal(tok, "__attribute")) {
      tok = skip_tk(tok->next, TK_LPAREN);
      tok = skip_tk(tok, TK_LPAREN);
      Token *list = split_paren(&tok, tok);
      filter_attr(list, &attr_cur, false);

      Token *free_end = tok;
      tok = skip_tk(tok, TK_RPAREN);
      to_freelist(start, free_end);
      continue;
    }

    if (tok->kind == TK_LBRACK && consume_tk(&tok, tok->next, TK_LBRACK)) {
      if (is_iso_user_tok(start) && opt_std < STD_C23)
        error_tok(start, "C23 '[[]]' attributes are not allowed in ISO C17");
      Token *list = split_bracket(&tok, tok);
      filter_attr(list, &attr_cur, true);

      Token *free_end = tok;
      tok = skip_tk(tok, TK_RBRACK);
      to_freelist(start, free_end);
      continue;
    }

    if (Is_hash(tok) && (!tok->origin || tok->is_pragma_op) && consume(&tok, tok->next, "pragma")) {
      if (tok->at_bol) {
        to_freelist(start, start->next);
        continue;
      }
      if (equal(tok, "pack")) {
        Token *lp = tok->next;
        Token *end = NULL;
        if (!lp->at_bol && lp->kind == TK_LPAREN) {
          int lvl = 1;
          for (Token *t = lp->next; !t->at_bol && t->kind != TK_EOF; t = t->next) {
            if (t->kind == TK_LPAREN)
              lvl++;
            else if (t->kind == TK_RPAREN && --lvl == 0) {
              end = t->next;
              break;
            }
          }
        }
        if (!end) {
          warn_tok(tok, "malformed #pragma pack");
          tok = free_line(start, tok);
          continue;
        }
        tok->kind = TK_PRAGMA;
        tok->at_bol = true;

        for (Token *t = tok; t != end; t = t->next) {
          t->attr_next = NULL;
          cur = cur->next = t;
        }
        stash_attr(tok, &attr_head, &attr_cur);

        to_freelist(start, start->next);
        if (!end->at_bol) {
          warn_tok(end, "extra token");
          end = free_line(end, end);
        }
        tok = end;
        continue;
      }
      if (equal(tok, "STDC") && !tok->next->at_bol && equal(tok->next, "FP_CONTRACT")) {
        Token *mode = tok->next->next;
        if (!mode->at_bol &&
            (equal(mode, "ON") || equal(mode, "OFF") || equal(mode, "DEFAULT"))) {
          Token *end = mode->next;
          tok->kind = TK_PRAGMA;
          tok->at_bol = true;
          for (Token *t = tok; t != end; t = t->next) {
            t->attr_next = NULL;
            cur = cur->next = t;
          }
          stash_attr(tok, &attr_head, &attr_cur);
          to_freelist(start, start->next);
          if (!end->at_bol) {
            warn_tok(end, "extra token");
            end = free_line(end, end);
          }
          tok = end;
          continue;
        }
      }
      if (tok->at_bol) {
        to_freelist(start, start->next);
        continue;
      }
      if (equal(tok, "message"))
        notice_tok(tok, "#pragma message");

      tok = free_line(start, tok);
      continue;
    }

    if (tok->kind == TK_PMARK) {
      Token *nxt = tok->next;
      to_freelist(tok, tok);
      tok = nxt;
      continue;
    }

    switch (tok->kind) {
    case TK_IDENT:
      if (tok->has_ucn)
        convert_ucn_ident(tok);
      else
        tok->kind = ident_keyword(tok);
      break;
    case TK_STR:
      if (tok->next->kind == TK_STR)
        join_adjacent_string_literals(tok);
      if (tok->str_invalid)
        error_tok(tok, "invalid string literal");
      break;
    case TK_CHAR_LIT:
      if (tok->str_invalid)
        error_tok(tok, "invalid character literal");
      break;
    case TK_PUNCT:
    case TK_INVALID: {
      error_tok(tok, "invalid token");
    }
    }

    stash_attr(tok, &attr_head, &attr_cur);
    cur = cur->next = tok;
    tok = tok->next;
    continue;
  }
  tok->attr_next = NULL;
  cur->next = tok;
  return head.next;
}

static void include_files_cli(StringArray *arr, Token **cur) {
  for (int i = 0; i < arr->len; i++) {
    const char *path = search_include_paths(arr->data[i], ".");
    if (ignore_missing_dep(path, arr->data[i], NULL))
      continue;

    add_dep_file(path, false);
    preprocess2(add_fmark(tokenize_file(path, NULL, NULL)), cur);
  }
}

Token *preprocess(const char *file, StringArray *incls, StringArray *imacros) {
  ty_eval_int = ty_intmax_t;

  base_file = file;
  add_dep_file(file, false);

  Token head = {0};
  Token *cur = &head;

  include_files_cli(imacros, &cur);
  cur = &head;

  include_files_cli(incls, &cur);

  preprocess2(add_fmark(tokenize_file(file, NULL, NULL)), &cur);

  cur = cur->next;
  cur->is_root = true;

  return head.next;
}

Token *prepare_parse(Token *tok) {
  {
    Token *cur;
    const char *va_defs;
    if (pir_tinfo.loaded) {
      if (!strcmp(pir_tinfo.arch, "x86_64") && pir_tinfo.va_list_size == 24)
        va_defs = "typedef struct { unsigned int gp_offset; unsigned int fp_offset; void *overflow_arg_area; void *reg_save_area; } __builtin_va_list[1];";
      else if (!strcmp(pir_tinfo.arch, "aarch64") && pir_tinfo.va_list_size == 32)
        va_defs = "typedef struct __va_list { void *__stack; void *__gr_top; void *__vr_top; int __gr_offs; int __vr_offs; } __builtin_va_list;";
      else if (!strcmp(pir_tinfo.arch, "s390x") && pir_tinfo.va_list_size == 32)
        va_defs = "typedef struct __va_list_tag { long __gpr; long __fpr; void *__overflow_arg_area; void *__reg_save_area; } __builtin_va_list[1];";
      else if (!strcmp(pir_tinfo.arch, "powerpc") && pir_tinfo.va_list_size == 12)
        va_defs = "typedef struct __va_list_tag { unsigned char gpr; unsigned char fpr; unsigned short reserved; void *overflow_arg_area; void *reg_save_area; } __builtin_va_list[1];";
      else
        va_defs = "typedef char *__builtin_va_list;";
    } else {
      bool is_arm64_linux = !is_x64_pir_target() && !is_ilp32_pir_target() &&
                            !is_ip16_pir_target() &&
                            opt_pir_target && strstr(opt_pir_target, "linux") != NULL;
      va_defs = is_x64_pir_target()
        ? "typedef struct { unsigned int gp_offset; unsigned int fp_offset; void *overflow_arg_area; void *reg_save_area; } __builtin_va_list[1];"
        : is_arm64_linux
        ? "typedef struct __va_list { void *__stack; void *__gr_top; void *__vr_top; int __gr_offs; int __vr_offs; } __builtin_va_list;"
        : "typedef char *__builtin_va_list;";
    }
    const char *int128_defs = (!is_iso_std && pir_ptr_size() == 8)
      ? "typedef unsigned __int128 __uint128_t;"
        "typedef __int128 __int128_t;"
      : "typedef struct { unsigned long long __lo, __hi; } __attribute__((aligned(16))) __uint128_t;"
        "typedef struct { unsigned long long __lo, __hi; } __attribute__((aligned(16))) __int128_t;";
    char *builtins_src = format("%s%s", va_defs, int128_defs);
    Token *head = tokenize(new_file("slimcc_builtins", builtins_src),
                           NULL, &cur);

    for (Token *t = head; t; t = t->next)
      finalize_tok2(t, t);

    cur->next = tok;
    tok = head;
  }

#if !EAGER_FREE
  if (!(free_alloc = check_mem_usage()))
    return preprocess3(tok);
#endif

  Token *t = tok;
  for (t = last_alloc_tok; t;) {
    Token *tmp = t;
    t = t->alloc_next;

    if (!tmp->is_root)
      free(tmp);
  }

  tok = preprocess3(tok);

  for (t = tok_freelist; t;) {
    Token *tmp = t;
    t = t->next;
    free(tmp);
  }

  free(macros.buckets);
  free(pragma_once.buckets);
  free(include_guards.buckets);
  free(cond_incl.data);
  return tok;
}
