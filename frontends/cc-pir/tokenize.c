#include "slimcc.h"

typedef struct {
  int pos;
  int cnt;
} SlashPos;

struct SlashDelta {
  SlashPos *sp;
  int32_t capacity;
  int32_t len;
};

static File *current_file;

// True if the current position is at the beginning of a line
static bool at_bol;

// True if the current position follows a space character
static bool has_space;

static bool read_ucn(const char **new_pos, const char *p, uint32_t *val, bool *invalid);
static void canonicalize_newline(char *p);
static void remove_backslash_newline(char *p, SlashDelta *dlt);

#define Startswith2(p, x, y) ((*(p) == x) && ((p)[1] == y))
#define Startswith3(p, x, y, z) ((*(p) == x) && ((p)[1] == y) && ((p)[2] == z))

#define Is_c_ident(c) (Isalnum(c) || (c) == '_' || ((c) == '$' && (!is_iso_std || (current_file && current_file->is_syshdr))))

// Reports an error and exit.
void error(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fprintf(stderr, "\n");
  cleanup_exit(1);
}

void error_ice(const char *file, int32_t line) {
  error("internal error at %s:%" PRIi32, file, line);
}

static void verror_at(const char *filename, const char *input, int line_no,
                      const char *loc, const char *fmt, va_list ap) {
  // Find a line containing `loc`.
  const char *line = loc;
  while (input < line && line[-1] != '\n')
    line--;

  const char *end = loc;
  while (*end && *end != '\n')
    end++;

  // Print out the line.
  fprintf(stderr, "%s:%d: \n", filename, line_no);
  fprintf(stderr, "%.*s\n", (int)(end - line), line);

  // Show the error message.
  int pos = display_width(line, loc - line);

  fprintf(stderr, "%*s", pos, ""); // print pos spaces.
  fprintf(stderr, "^ ");
  vfprintf(stderr, fmt, ap);
  fprintf(stderr, "\n");
}

static void print_display_file(Token *tok, Token *tok2) {
  if (tok->display_line_no)
    if (tok2->file->file_no != tok->display_file_no || tok2->line_no != tok->display_line_no)
      fprintf(stderr, "%s:%d | ", display_files.data[tok->display_file_no],
              tok->display_line_no);
}

void verror_at_tok(Token *tok, const char *fmt, va_list ap) {
  if (tok->file->is_placeholder) {
    verror_at(tok->file->name, tok->loc, 1, tok->loc, fmt, ap);
  } else {
    if (!tok->origin)
      print_display_file(tok, tok);
    const char *contents = tok->file->contents;
    bool loc_in_file = false;
    if (contents && tok->loc >= contents) {
      size_t clen = strlen(contents);
      if ((size_t)(tok->loc - contents) <= clen)
        loc_in_file = true;
    }
    if (loc_in_file) {
      verror_at(tok->file->name, contents, tok->line_no, tok->loc, fmt, ap);
    } else if (tok->origin && tok->origin->file && tok->origin->file->contents &&
               tok->origin->loc >= tok->origin->file->contents &&
               (size_t)(tok->origin->loc - tok->origin->file->contents) <= strlen(tok->origin->file->contents)) {
      verror_at(tok->origin->file->name, tok->origin->file->contents,
                tok->origin->line_no, tok->origin->loc, fmt, ap);
      return;
    } else {
      verror_at(tok->file->name, tok->loc, tok->line_no, tok->loc, fmt, ap);
    }
  }

  if (tok->origin) {
    print_display_file(tok, tok->origin);
    notice_tok(tok->origin, "in expansion of macro");
  }
}

void error_at(const char *loc, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  if (!current_file || !current_file->contents) {
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    cleanup_exit(1);
  }
  int line_no = 1;
  for (const char *p = current_file->contents; p < loc; p++)
    if (*p == '\n')
      line_no++;

  verror_at(current_file->name, current_file->contents, line_no, loc, fmt, ap);
  va_end(ap);
  cleanup_exit(1);
}

void error_tok(Token *tok, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  verror_at_tok(tok, fmt, ap);
  va_end(ap);
  cleanup_exit(1);
}

void warn_tok(Token *tok, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  verror_at_tok(tok, fmt, ap);
  va_end(ap);
  if (opt_werror)
    cleanup_exit(1);
}

void notice_tok(Token *tok, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  verror_at_tok(tok, fmt, ap);
  va_end(ap);
}

bool equal(Token *tok, const char *op) {
  return strlen(op) == tok->len && !memcmp(tok->loc, op, tok->len);
}

bool equal_ext(Token *tok, const char *op) {
  char buf[64];
  snprintf(buf, 64, "__%s__", op);
  return equal(tok, op) || equal(tok, buf);
}

bool consume(Token **rest, Token *tok, const char *str) {
  if (equal(tok, str)) {
    *rest = tok->next;
    return true;
  }
  return false;
}

bool consume_tk(Token **rest, Token *tok, TokenKind kind) {
  if (tok->kind == kind) {
    *rest = tok->next;
    return true;
  }
  return false;
}

Token *skip_tk(Token *tok, TokenKind kind) {
  if (tok->kind == kind)
    return tok->next;

  static const char *const tbl[] = {
    // clang-format off
    [TK_LPAREN] = "(",
    [TK_RPAREN] = ")",
    [TK_COMMA] = ",",
    [TK_SEMI] = ";",
    [TK_COLON] = ":",
    [TK_DOT3] = "...",
    [TK_EQ] = "=",
    [TK_LCURLY] = "{",
    [TK_RCURLY] = "}",
    [TK_LBRACK] = "[",
    [TK_RBRACK] = "]",
    [TK_while] = "while",
    // clang-format on
  };

  if (kind < sizeof(tbl) / sizeof(*tbl)) {
    const char *str = tbl[kind];
    if (str)
      error_tok(tok, "expected '%s'", str);
  }
  error_tok(tok, "expected 'TokenKind %d'", kind);
}

static Token *new_token(TokenKind kind, const char *start, const char *end) {
  Token *tok;
  if ((tok = tok_freelist)) {
    tok_freelist = tok->next;
    memset(tok, 0, sizeof(Token));
  } else {
    tok = calloc(1, sizeof(Token));
  }
  tok->kind = kind;
  tok->loc = start;
  tok->len = end - start;
  tok->file = current_file;

  tok->at_bol = at_bol;
  tok->has_space = has_space;
  at_bol = has_space = false;

  tok->alloc_next = last_alloc_tok;
  last_alloc_tok = tok;
  return tok;
}

static Token *read_ident(const char *p) {
  const char *start = p;
  bool has_ucn = false;
  bool invalid = false;

  for (;;) {
    if (Is_c_ident(*p)) {
      p++;
      continue;
    }
    if (*p == '\\') {
      const char *q = p;
      uint32_t c = 0;
      bool ucn_inv = false;
      if (read_ucn(&q, p + 1, &c, &ucn_inv)) {
        if (ucn_inv) {
          if (p == start)
            return NULL;
          break;
        }
        if (c < 0xA0 || !(p == start ? is_ident1(c) : is_ident2(c))) {
          if (p == start)
            return new_token(TK_INVALID, start, q);
          invalid = true;
        }
        p = q;
        has_ucn = true;
        continue;
      }
      break;
    }
    if ((unsigned char)*p >= 128) {
      const char *pos;
      uint32_t c;
      if (!try_decode_utf8(&pos, p, &c)) {
        if (p == start)
          return new_token(TK_INVALID, start, p + 1);
        break;
      }
      if (!(p == start ? is_ident1(c) : is_ident2(c))) {
        if (p == start)
          return new_token(TK_INVALID, start, pos);
        break;
      }
      p = pos;
      continue;
    }
    break;
  }

  if (p == start)
    return NULL;

  if (invalid)
    return new_token(TK_INVALID, start, p);

  Token *tok = new_token(TK_IDENT, start, p);
  tok->has_ucn = has_ucn;
  return tok;
}

static int from_hex(char c) {
  if (Inrange(c, '0', '9'))
    return c - '0';
  if (Inrange(c, 'a', 'f'))
    return c - 'a' + 10;
  return c - 'A' + 10;
}

static int read_punct(const char *p, TokenKind *k) {
  switch (*p) {
  case '(': return *k = TK_LPAREN, 1;
  case ')': return *k = TK_RPAREN, 1;
  case ',': return *k = TK_COMMA, 1;
  case ';': return *k = TK_SEMI, 1;
  case '?': return *k = TK_QMARK, 1;
  case '[': return *k = TK_LBRACK, 1;
  case ']': return *k = TK_RBRACK, 1;
  case '{': return *k = TK_LCURLY, 1;
  case '}': return *k = TK_RCURLY, 1;
  case '~': return *k = TK_BITNOT, 1;
  case '@':
  case '`': return *k = TK_PUNCT, 1;
  case '!': return (p[1] == '=') ? (*k = TK_NOT_EQ, 2) : (*k = TK_NOT, 1);
  case '*': return (p[1] == '=') ? (*k = TK_MUL_EQ, 2) : (*k = TK_MUL, 1);
  case '/': return (p[1] == '=') ? (*k = TK_DIV_EQ, 2) : (*k = TK_DIV, 1);
  case '^': return (p[1] == '=') ? (*k = TK_XOR_EQ, 2) : (*k = TK_XOR, 1);
  case '=': return (p[1] == '=') ? (*k = TK_EQ2, 2) : (*k = TK_EQ, 1);
  case '#': return (p[1] == '#') ? (*k = TK_HASH2, 2) : (*k = TK_HASH, 1);
  case '.': return Startswith2(p + 1, '.', '.') ? (*k = TK_DOT3, 3) : (*k = TK_DOT, 1);
  case '&':
    switch (p[1]) {
    case '&': return *k = TK_AND2, 2;
    case '=': return *k = TK_AND_EQ, 2;
    default:  return *k = TK_AND, 1;
    }
  case '+':
    switch (p[1]) {
    case '+': return *k = TK_ADD2, 2;
    case '=': return *k = TK_ADD_EQ, 2;
    default:  return *k = TK_ADD, 1;
    }
  case '-':
    switch (p[1]) {
    case '>': return *k = TK_ARROW, 2;
    case '-': return *k = TK_SUB2, 2;
    case '=': return *k = TK_SUB_EQ, 2;
    default:  return *k = TK_SUB, 1;
    }
  case '|':
    switch (p[1]) {
    case '|': return *k = TK_OR2, 2;
    case '=': return *k = TK_OR_EQ, 2;
    default:  return *k = TK_OR, 1;
    }
  case ':':
    if (opt_std >= STD_C94 && p[1] == '>')
      return *k = TK_RBRACK, 2;
    return (p[1] == ':') ? (*k = TK_COLON2, 2) : (*k = TK_COLON, 1);
  case '%':
    if (opt_std >= STD_C94) {
      switch (p[1]) {
      case '>': return *k = TK_RCURLY, 2;
      case ':':
        return Startswith2(p + 2, '%', ':') ? (*k = TK_HASH2, 4) : (*k = TK_HASH, 2);
      }
    }
    return (p[1] == '=') ? (*k = TK_REM_EQ, 2) : (*k = TK_REM, 1);
  case '<':
    if (opt_std >= STD_C94) {
      switch (p[1]) {
      case '%': return *k = TK_LCURLY, 2;
      case ':': return *k = TK_LBRACK, 2;
      }
    }
    switch (p[1]) {
    case '<': return (p[2] == '=') ? (*k = TK_LANGLE2_EQ, 3) : (*k = TK_LANGLE2, 2);
    case '=': return *k = TK_LANGLE_EQ, 2;
    default:  return *k = TK_LANGLE, 1;
    }
  case '>':
    switch (p[1]) {
    case '>': return (p[2] == '=') ? (*k = TK_RANGLE2_EQ, 3) : (*k = TK_RANGLE2, 2);
    case '=': return *k = TK_RANGLE_EQ, 2;
    default:  return *k = TK_RANGLE, 1;
    }
  }
  return 0;
}

TokenKind ident_keyword(Token *tok) {
  static HashMap map;

  if (map.capacity == 0) {
    hashmap_put(&map, "return", (void *)TK_return);
    hashmap_put(&map, "if", (void *)TK_if);
    hashmap_put(&map, "else", (void *)TK_else);
    hashmap_put(&map, "for", (void *)TK_for);
    hashmap_put(&map, "while", (void *)TK_while);
    hashmap_put(&map, "do", (void *)TK_do);
    hashmap_put(&map, "goto", (void *)TK_goto);
    hashmap_put(&map, "break", (void *)TK_break);
    hashmap_put(&map, "continue", (void *)TK_continue);
    hashmap_put(&map, "switch", (void *)TK_switch);
    hashmap_put(&map, "case", (void *)TK_case);
    hashmap_put(&map, "default", (void *)TK_default);
    hashmap_put(&map, "sizeof", (void *)TK_sizeof);
    hashmap_put(&map, "_Generic", (void *)TK_Generic);
    hashmap_put(&map, "_Countof", (void *)TK_Countof);

    hashmap_put(&map, "__func__", (void *)TK_FUNCTION);
    hashmap_put(&map, "__FUNCTION__", (void *)TK_FUNCTION);

    hashmap_put(&map, "__label__", (void *)TK_GNU_label);
    hashmap_put(&map, "__extension__", (void *)TK_extension);

    if (opt_std >= STD_C23)
      hashmap_put(&map, "alignof", (void *)TK_alignof);
    hashmap_put(&map, "__alignof", (void *)TK_alignof);
    hashmap_put(&map, "__alignof__", (void *)TK_alignof);
    hashmap_put(&map, "_Alignof", (void *)TK_alignof);

    if (opt_gnu_keywords)
      hashmap_put(&map, "asm", (void *)TK_asm);
    hashmap_put(&map, "__asm", (void *)TK_asm);
    hashmap_put(&map, "__asm__", (void *)TK_asm);

    if (opt_std >= STD_C23)
      hashmap_put(&map, "static_assert", (void *)TK_static_assert);
    hashmap_put(&map, "_Static_assert", (void *)TK_static_assert);

    if (opt_std >= STD_C23) {
      hashmap_put(&map, "true", (void *)TK_true);
      hashmap_put(&map, "false", (void *)TK_false);
      hashmap_put(&map, "nullptr", (void *)TK_nullptr);
    }

    if (opt_fdefer_ts)
      hashmap_put(&map, "defer", (void *)TK_defer);
    if (!is_iso_std || opt_std >= STD_C23)
      hashmap_put(&map, "_Defer", (void *)TK_defer);

    hashmap_put(&map, "void", (void *)TK_void);
    hashmap_put(&map, "char", (void *)TK_char);
    hashmap_put(&map, "short", (void *)TK_short);
    hashmap_put(&map, "int", (void *)TK_int);
    hashmap_put(&map, "long", (void *)TK_long);
    if (!is_iso_std)
      hashmap_put(&map, "__int128", (void *)TK_int128);
    hashmap_put(&map, "float", (void *)TK_float);
    hashmap_put(&map, "double", (void *)TK_double);
    if (opt_std >= STD_C99 || !is_iso_std) {
      hashmap_put(&map, "_Complex", (void *)TK_Complex);
      hashmap_put(&map, "_Imaginary", (void *)TK_Imaginary);
    }
    hashmap_put(&map, "__complex", (void *)TK_Complex);
    hashmap_put(&map, "__complex__", (void *)TK_Complex);
    hashmap_put(&map, "unsigned", (void *)TK_unsigned);
    hashmap_put(&map, "struct", (void *)TK_struct);
    hashmap_put(&map, "union", (void *)TK_union);
    hashmap_put(&map, "enum", (void *)TK_enum);
    hashmap_put(&map, "typedef", (void *)TK_typedef);
    hashmap_put(&map, "static", (void *)TK_static);
    hashmap_put(&map, "extern", (void *)TK_extern);
    hashmap_put(&map, "auto", (void *)TK_auto);
    hashmap_put(&map, "register", (void *)TK_register);
    hashmap_put(&map, "_Atomic", (void *)TK_Atomic);
    hashmap_put(&map, "_Noreturn", (void *)TK_Noreturn);
    hashmap_put(&map, "_BitInt", (void *)TK_BitInt);

    hashmap_put(&map, "__auto_type", (void *)TK_auto_type);

    if (opt_std >= STD_C23)
      hashmap_put(&map, "alignas", (void *)TK_alignas);
    hashmap_put(&map, "_Alignas", (void *)TK_alignas);

    if (opt_std >= STD_C23)
      hashmap_put(&map, "bool", (void *)TK_bool);
    hashmap_put(&map, "_Bool", (void *)TK_bool);

    hashmap_put(&map, "const", (void *)TK_const);
    hashmap_put(&map, "__const", (void *)TK_const);
    hashmap_put(&map, "__const__", (void *)TK_const);

    if (opt_std >= STD_C23)
      hashmap_put(&map, "constexpr", (void *)TK_constexpr);

    if (opt_std >= STD_C99 || opt_gnu_keywords)
      hashmap_put(&map, "inline", (void *)TK_inline);
    hashmap_put(&map, "__inline", (void *)TK_inline);
    hashmap_put(&map, "__inline__", (void *)TK_inline);

    if (opt_std >= STD_C99)
      hashmap_put(&map, "restrict", (void *)TK_restrict);
    hashmap_put(&map, "__restrict", (void *)TK_restrict);
    hashmap_put(&map, "__restrict__", (void *)TK_restrict);

    hashmap_put(&map, "signed", (void *)TK_signed);
    hashmap_put(&map, "__signed", (void *)TK_signed);
    hashmap_put(&map, "__signed__", (void *)TK_signed);

    if (opt_std >= STD_C23 || opt_gnu_keywords)
      hashmap_put(&map, "typeof", (void *)TK_typeof);
    hashmap_put(&map, "__typeof", (void *)TK_typeof);
    hashmap_put(&map, "__typeof__", (void *)TK_typeof);

    if (opt_std >= STD_C23)
      hashmap_put(&map, "typeof_unqual", (void *)TK_typeof_unqual);
    hashmap_put(&map, "__typeof_unqual", (void *)TK_typeof_unqual);
    hashmap_put(&map, "__typeof_unqual__", (void *)TK_typeof_unqual);

    if (opt_std >= STD_C23)
      hashmap_put(&map, "thread_local", (void *)TK_thread_local);
    hashmap_put(&map, "_Thread_local", (void *)TK_thread_local);
    hashmap_put(&map, "__thread", (void *)TK_thread_local);

    hashmap_put(&map, "volatile", (void *)TK_volatile);
    hashmap_put(&map, "__volatile", (void *)TK_volatile);
    hashmap_put(&map, "__volatile__", (void *)TK_volatile);
  }

  void *val = hashmap_get2(&map, tok->loc, tok->len);
  return val ? (TokenKind)(intptr_t)val : TK_IDENT;
}

static void chk_delimit_end(const char **p, bool *invalid) {
  if (**p == '}') {
    *p += 1;
    return;
  }
  *invalid = true;
}

static bool read_ucn(const char **new_pos, const char *p, uint32_t *val, bool *invalid) {
  if (!Casecmp(*p, 'u'))
    return false;

  int len = (*p == 'u') ? 4 : 8;

  bool has_brace = p[1] == '{';
  if (has_brace && (*p == 'U' || (is_iso_std && opt_std < STD_C2Y)))
    *invalid = true;
  p += 1 + has_brace;

  const char *digits_start = p;
  const char *end = p + len;
  uint64_t c = 0;
  for (; has_brace || p != end; p++) {
    if (!Isxdigit(*p))
      break;
    c = (c << 4) | from_hex(*p);
    if (c >> 32)
      *invalid = true;
  }

  if (has_brace) {
    if (p == digits_start)
      *invalid = true;
    chk_delimit_end(&p, invalid);
  } else if (p != end) {
    *invalid = true;
  }
  if ((c >= 0xD800 && c <= 0xDFFF) || (c > 0x10FFFF) ||
      (is_iso_std && opt_std < STD_C23 && c < 0xA0 && c != 0x24 && c != 0x40 && c != 0x60))
    *invalid = true;

  *val = *invalid ? 0 : c;
  *new_pos = p;
  return true;
}

static uint32_t read_escape_seq(const char **new_pos, const char *p, bool *invalid) {
  if (Inrange(*p, '0', '7')) {
    uint32_t c = *p++ - '0';
    if (Inrange(*p, '0', '7')) {
      c = (c << 3) + (*p++ - '0');
      if (Inrange(*p, '0', '7'))
        c = (c << 3) + (*p++ - '0');
    }
    *new_pos = p;
    return c;
  }

  if (*p == 'o' && p[1] == '{') {
    if (is_iso_std && opt_std < STD_C2Y)
      *invalid = true;
    p += 2;
    if (!Inrange(*p, '0', '7'))
      *invalid = true;

    uint64_t c = 0;
    for (; Inrange(*p, '0', '7'); p++) {
      c = (c << 3) + *p - '0';
      if (c >> 32)
        *invalid = true;
    }

    chk_delimit_end(&p, invalid);
    *new_pos = p;
    return c;
  }

  if (*p == 'x') {
    bool has_brace = p[1] == '{';
    if (has_brace && is_iso_std && opt_std < STD_C2Y)
      *invalid = true;
    p += 1 + has_brace;

    if (!Isxdigit(*p))
      *invalid = true;

    uint64_t c = 0;
    for (; Isxdigit(*p); p++) {
      c = (c << 4) + from_hex(*p);
      if (c >> 32)
        *invalid = true;
    }

    if (has_brace)
      chk_delimit_end(&p, invalid);
    *new_pos = p;
    return c;
  }

  uint32_t c;
  if (read_ucn(new_pos, p, &c, invalid))
    return c;

  if (*p == '\0' || *p == '\n') {
    *new_pos = p;
    *invalid = true;
    return 0;
  }

  *new_pos = p + 1;

  switch (*p) {
  case 'a': return '\a';
  case 'b': return '\b';
  case 't': return '\t';
  case 'n': return '\n';
  case 'v': return '\v';
  case 'f': return '\f';
  case 'r': return '\r';
  // [GNU] \e for the ASCII escape character is a GNU C extension.
  case 'e':
    if (is_iso_std)
      *invalid = true;
    return 27;
  case '\'':
  case '"':
  case '?':
  case '\\':
    return *p;
  default:
    if (is_iso_std)
      *invalid = true;
    return *p;
  }
}

// Find a closing double-quote.
static const char *string_literal_end(const char *p) {
  const char *start = p;
  for (; *p != '"'; p++) {
    if (*p == '\n' || *p == '\0')
      error_at(start, "unclosed string literal");
    if (*p == '\\') {
      if (p[1] == '\n' || p[1] == '\0')
        error_at(start, "unclosed string literal");
      p++;
    }
  }
  return p;
}

static Token *read_string_literal(const char *start, const char *quote, Type *ty) {
  const char *end = string_literal_end(quote + 1);
  char *buf = calloc(1, end - quote);
  int len = 0;
  bool invalid = false;

  for (const char *p = quote + 1; p < end;) {
    if (*p == '\\') {
      uint32_t c;
      if (read_ucn(&p, p + 1, &c, &invalid)) {
        len += encode_utf8(&buf[len], c);
        continue;
      }
      c = read_escape_seq(&p, p + 1, &invalid);
      if (c >> 8)
        invalid = true;
      buf[len++] = (uint8_t)c;
      continue;
    }
    if ((unsigned char)*p >= 128) {
      const char *q;
      uint32_t c;
      if (!try_decode_utf8(&q, p, &c) || q > end) {
        invalid = true;
        buf[len++] = *p++;
      } else {
        while (p < q)
          buf[len++] = *p++;
      }
      continue;
    }
    buf[len++] = *p++;
  }
  Token *tok = new_token(TK_STR, start, end + 1);
  if (invalid) {
    free(buf);
    tok->str_invalid = true;
    tok->ty = array_of(ty, 1);
    tok->str = calloc(1, 1);
    return tok;
  }
  tok->ty = array_of(ty, len + 1);
  tok->str = buf;
  return tok;
}

// Read a UTF-8-encoded string literal and transcode it in UTF-16.
//
// UTF-16 is yet another variable-width encoding for Unicode. Code
// points smaller than U+10000 are encoded in 2 bytes. Code points
// equal to or larger than that are encoded in 4 bytes. Each 2 bytes
// in the 4 byte sequence is called "surrogate", and a 4 byte sequence
// is called a "surrogate pair".
static void put_u16_target(uint8_t *dst, uint16_t v) {
  if (pir_tinfo.is_big_endian) {
    dst[0] = (uint8_t)(v >> 8);
    dst[1] = (uint8_t)(v & 0xffu);
  } else {
    dst[0] = (uint8_t)(v & 0xffu);
    dst[1] = (uint8_t)(v >> 8);
  }
}

static void put_u32_target(uint8_t *dst, uint32_t v) {
  if (pir_tinfo.is_big_endian) {
    dst[0] = (uint8_t)(v >> 24);
    dst[1] = (uint8_t)((v >> 16) & 0xffu);
    dst[2] = (uint8_t)((v >> 8) & 0xffu);
    dst[3] = (uint8_t)(v & 0xffu);
  } else {
    dst[0] = (uint8_t)(v & 0xffu);
    dst[1] = (uint8_t)((v >> 8) & 0xffu);
    dst[2] = (uint8_t)((v >> 16) & 0xffu);
    dst[3] = (uint8_t)(v >> 24);
  }
}

static Token *read_utf16_string_literal(const char *start, const char *quote, Type *ty) {
  const char *end = string_literal_end(quote + 1);
  uint8_t *buf = calloc(2, end - start);
  int len = 0;
  bool invalid = false;

  for (const char *p = quote + 1; p < end;) {
    uint32_t c;
    bool is_non_ucn_esc = false;
    if (*p == '\\') {
      if (!read_ucn(&p, p + 1, &c, &invalid)) {
        c = read_escape_seq(&p, p + 1, &invalid);
        is_non_ucn_esc = true;
      }
    } else {
      const char *q;
      if (!try_decode_utf8(&q, p, &c) || q > end) {
        invalid = true;
        p++;
        continue;
      }
      p = q;
    }

    if (c < 0x10000) {
      // Encode a code point in 2 bytes.
      put_u16_target(buf + (size_t)len * 2, (uint16_t)c);
      len++;
      continue;
    }
    if (!is_non_ucn_esc && c <= 0x10ffff) {
      // Encode a code point in 4 bytes.
      c -= 0x10000;
      put_u16_target(buf + (size_t)len * 2, (uint16_t)(0xd800 + (c >> 10)));
      len++;
      put_u16_target(buf + (size_t)len * 2, (uint16_t)(0xdc00 + (c & 0x3ff)));
      len++;
      continue;
    }
    invalid = true;
  }
  Token *tok = new_token(TK_STR, start, end + 1);
  if (invalid) {
    free(buf);
    tok->str_invalid = true;
    tok->ty = array_of(ty, 1);
    tok->str = calloc(2, 1);
    return tok;
  }
  tok->ty = array_of(ty, len + 1);
  tok->str = (char *)buf;
  return tok;
}

// Read a UTF-8-encoded string literal and transcode it in UTF-32.
//
// UTF-32 is a fixed-width encoding for Unicode. Each code point is
// encoded in 4 bytes.
static Token *read_utf32_string_literal(const char *start, const char *quote, Type *ty) {
  const char *end = string_literal_end(quote + 1);
  uint8_t *buf = calloc(4, end - quote);
  int len = 0;
  bool invalid = false;

  for (const char *p = quote + 1; p < end;) {
    if (*p == '\\') {
      uint32_t c = read_escape_seq(&p, p + 1, &invalid);
      put_u32_target(buf + (size_t)len * 4, c);
      len++;
    } else {
      const char *q;
      uint32_t c;
      if (!try_decode_utf8(&q, p, &c) || q > end) {
        invalid = true;
        p++;
      } else {
        put_u32_target(buf + (size_t)len * 4, c);
        len++;
        p = q;
      }
    }
  }
  Token *tok = new_token(TK_STR, start, end + 1);
  if (invalid) {
    free(buf);
    tok->str_invalid = true;
    tok->ty = array_of(ty, 1);
    tok->str = calloc(4, 1);
    return tok;
  }
  tok->ty = array_of(ty, len + 1);
  tok->str = (char *)buf;
  return tok;
}

static Token *read_char_literal(const char *start) {
  const char *p = start + 1;
  if (*p == '\'') {
    Token *tok = new_token(TK_CHAR_LIT, start, p + 1);
    tok->str_invalid = true;
    tok->ty = ty_int;
    return tok;
  }

  uint64_t val = 0;
  bool is_multi = false;
  bool invalid = false;
  for (;;) {
    if (*p == '\0' || *p == '\n')
      error_at(start, "unclosed character literal");

    uint32_t c, lim;
    if (*p == '\\') {
      if (read_ucn(&p, p + 1, &c, &invalid)) {
        lim = is_iso_std ? 128 : 256;
      } else {
        c = read_escape_seq(&p, p + 1, &invalid);
        lim = 256;
      }
    } else {
      const char *q;
      if (!try_decode_utf8(&q, p, &c)) {
        invalid = true;
        c = (unsigned char)*p++;
      } else {
        p = q;
      }
      lim = 128;
    }
    val = (val << 8) | c;
    if (val >> 32 || c >= lim)
      invalid = true;

    if (*p == '\'')
      break;
    is_multi = true;
  }

  if (invalid) {
    Token *tok = new_token(TK_CHAR_LIT, start, p + 1);
    tok->str_invalid = true;
    tok->ty = ty_int;
    return tok;
  }

  if (!is_multi && !ty_pchar->is_unsigned)
    val = (uint32_t)(int8_t)val;

  Token *tok = new_token(TK_CHAR_LIT, start, p + 1);
  tok->ival = val;
  tok->ty = ty_int;
  return tok;
}

static Token *read_unicode_char_literal(const char *start, const char *quote, Type *ty) {
  bool invalid = false;
  const char *p = quote + 1;
  if (*p == '\'') {
    Token *tok = new_token(TK_CHAR_LIT, start, p + 1);
    tok->str_invalid = true;
    tok->ty = ty;
    return tok;
  }
  if (*p == '\0' || *p == '\n')
    error_at(start, "unclosed character literal");

  uint32_t c;
  bool is_hex_oct = (*p == '\\' && (Inrange(p[1], '0', '7') || p[1] == 'x' || p[1] == 'o'));
  if (*p == '\\') {
    c = read_escape_seq(&p, p + 1, &invalid);
  } else {
    const char *q;
    if (!try_decode_utf8(&q, p, &c)) {
      invalid = true;
      c = 0;
      p++;
    } else {
      p = q;
    }
  }

  if (*p != '\'') {
    while (*p && *p != '\'' && *p != '\n') {
      if (*p == '\\' && p[1] && p[1] != '\n')
        p += 2;
      else
        p++;
    }
    if (*p != '\'')
      error_at(start, "unclosed character literal");
    Token *tok = new_token(TK_CHAR_LIT, start, p + 1);
    tok->str_invalid = true;
    tok->ty = ty;
    return tok;
  }

  if (start[0] == 'u' && start[1] == '8' && c > (is_hex_oct ? 0xFFu : 0x7Fu))
    invalid = true;

  if (invalid) {
    Token *tok = new_token(TK_CHAR_LIT, start, p + 1);
    tok->str_invalid = true;
    tok->ty = ty;
    return tok;
  }

  Token *tok = new_token(TK_CHAR_LIT, start, p + 1);
  tok->ival = c;
  tok->ty = ty;
  return tok;
}

// The definition of the numeric literal at the preprocessing stage
// is more relaxed than the definition of that at the later stages.
// In order to handle that, a numeric literal is tokenized as a
// "pp-number" token first and then converted to a regular number
// token after preprocessing.
static Token *new_pp_number(const char *start, const char *p) {
  bool after_ucn = false;
  for (;;) {
    if (Is_c_ident(*p) || *p == '.') {
      p++;
      after_ucn = false;
      continue;
    }
    if (!after_ucn && (*p == '+' || *p == '-') && (Casecmp(p[-1], 'e') || Casecmp(p[-1], 'p'))) {
      p++;
      continue;
    }
    if (*p == '\'' && (Isalnum(p[1]) || p[1] == '_') && opt_std >= STD_C23) {
      p += 2;
      after_ucn = false;
      continue;
    }
    if (*p == '\\' && (p[1] == 'u' || p[1] == 'U')) {
      const char *q = p;
      uint32_t c;
      bool inv = false;
      if (read_ucn(&q, p + 1, &c, &inv) && !inv && c >= 0xA0 && is_ident2(c)) {
        p = q;
        after_ucn = true;
        continue;
      }
    }
    if ((unsigned char)*p >= 128) {
      const char *q = p;
      uint32_t c;
      if (try_decode_utf8(&q, p, &c) && is_ident2(c)) {
        p = q;
        after_ucn = false;
        continue;
      }
    }
    break;
  }
  return new_token(TK_PP_NUM, start, p);
}

static void push_digit(BitBuf **_data, size_t *_cnt32, int base, int digit) {
  size_t cnt32 = *_cnt32;
  BitBuf *data = *_data;

  uint64_t accum = digit;
  for (size_t i = 0; i < cnt32; i++) {
    accum += (uint64_t)base * (&data->as32)[i];
    (&data->as32)[i] = (uint32_t)accum;
    accum >>= 32;
  }
  if (accum) {
    if ((cnt32 & 1) == 0)
      data = realloc(data, (cnt32 / 2 + 1) * sizeof(BitBuf));
    (&data->as32)[cnt32++] = (uint32_t)accum;
  }
  *_data = data;
  *_cnt32 = cnt32;
}

static bool convert_pp_bitint(const char *begin, const char *end, Node *node, int base,
                              bool is_unsigned) {
  BitBuf *data = calloc(1, sizeof(BitBuf));
  size_t cnt32 = 1;

  for (const char *p = begin; p != end; p++) {
    int digit;
    if (*p >= 'a')
      digit = *p - 'a' + 10;
    else if (*p >= 'A')
      digit = *p - 'A' + 10;
    else
      digit = *p - '0';

    if (digit >= base)
      return false;

    push_digit(&data, &cnt32, base, digit);
  }

  int64_t bit_width = 0;
  uint32_t top_limb = (&data->as32)[cnt32 - 1];
  if (top_limb) {
#ifndef Clz64
    for (int i = 0; i < 32; i++)
      if (top_limb & (1ULL << i))
        bit_width = i + 1;
#else
    bit_width = 64 - Clz64(top_limb);
#endif
    bit_width += (cnt32 - 1) * 32 + !is_unsigned;
  } else {
    bit_width = (is_unsigned || opt_std > STD_C23) ? 1 : 2;
  }

  node->ty = new_bitint(bit_width, node->tok);
  node->ty->is_unsigned = is_unsigned;

  size_t cnt64 = (bit_width + 63) / 64;
  size_t need_bytes = (size_t)node->ty->size;
  if (cnt64 * sizeof(uint64_t) > need_bytes)
    need_bytes = cnt64 * sizeof(uint64_t);
  size_t cur_bytes = cnt32 * sizeof(uint32_t);
  if (need_bytes > cur_bytes) {
    data = realloc(data, need_bytes);
    memset((char *)data + cur_bytes, 0, need_bytes - cur_bytes);
  }

  node->num.bitint_data = data;
  return true;
}

static bool convert_pp_int(const char *loc, int len, Node *node) {
  const char *p = loc;
  const char *p_end = loc + len;

  // Read a binary, octal, decimal or hexadecimal number.
  int base = 10;
  if (*p == '0') {
    if (Casecmp(p[1], 'x') && Isxdigit(p[2])) {
      p += 2;
      base = 16;
    } else if (Casecmp(p[1], 'b') && (p[2] == '0' || p[2] == '1')) {
      if (is_iso_std && opt_std < STD_C23)
        return false;
      p += 2;
      base = 2;
    } else {
      if (Casecmp(p[1], 'o') && Inrange(p[2], '0', '7')) {
        if (is_iso_std)
          return false;
        p += 2;
      }
      base = 8;
    }
  }

  const char *digit_begin = p;
  errno = 0;
  uint64_t val = strtoull(p, (char **)&p, base);
  bool overflow = (errno == ERANGE);
  const char *digit_end = p;

  bool u = false;
  bool ll = false;
  bool l = false;
  bool wb = false;

  if (Casecmp(*p, 'u'))
    u = true, p++;

  if (Casecmp(*p, 'l')) {
    if (*p == p[1])
      ll = true, p += 2;
    else
      l = true, p += 1;
  } else if (Startswith2(p, 'w', 'b') || Startswith2(p, 'W', 'B')) {
    wb = true, p += 2;
  }

  if (!u && Casecmp(*p, 'u'))
    u = true, p++;

  if (p != p_end)
    return false;
  if (wb && is_iso_std && opt_std < STD_C23)
    return false;
  if (!node)
    return true;
  if (wb)
    return convert_pp_bitint(digit_begin, digit_end, node, base, u);
  bool is_sys = node->tok && node->tok->file && node->tok->file->is_syshdr;
  if (overflow && is_iso_std && !is_sys)
    return false;
  if (base == 10 && !u && val > INT64_MAX && is_iso_std && !is_sys)
    return false;

  Type *ty;
  if (ty_int->size == 2 && ty_long->size == 4) {
    if (ll && u)
      ty = ty_ullong;
    else if (l && u)
      ty = (val > UINT32_MAX) ? ty_ullong : ty_ulong;
    else if (u)
      ty = (val > UINT32_MAX) ? ty_ullong : (val > UINT16_MAX) ? ty_ulong : ty_uint;
    else if (ll)
      ty = (val > INT64_MAX) ? ty_ullong : ty_llong;
    else if (l) {
      if (val > INT64_MAX)
        ty = ty_ullong;
      else if (val > UINT32_MAX)
        ty = ty_llong;
      else if (val > INT32_MAX)
        ty = (base == 10) ? ty_llong : ty_ulong;
      else
        ty = ty_long;
    } else {
      if (val > INT64_MAX)
        ty = ty_ullong;
      else if (val > UINT32_MAX)
        ty = ty_llong;
      else if (val > INT32_MAX)
        ty = (base == 10) ? ty_llong : ty_ulong;
      else if (val > UINT16_MAX)
        ty = ty_long;
      else if (val > INT16_MAX)
        ty = (base == 10) ? ty_long : ty_uint;
      else
        ty = ty_int;
    }
  } else if (ty_long->size == 4) {
    if (ll && u)
      ty = ty_ullong;
    else if (l && u)
      ty = (val > UINT32_MAX) ? ty_ullong : ty_ulong;
    else if (u)
      ty = (val > UINT32_MAX) ? ty_ullong : ty_uint;
    else if (ll)
      ty = (val > INT64_MAX) ? ty_ullong : ty_llong;
    else if (l) {
      if (val > INT64_MAX)
        ty = ty_ullong;
      else if (val > UINT32_MAX)
        ty = ty_llong;
      else if (val > INT32_MAX)
        ty = (base == 10) ? ty_llong : ty_ulong;
      else
        ty = ty_long;
    } else {
      if (val > INT64_MAX)
        ty = ty_ullong;
      else if (val > UINT32_MAX)
        ty = ty_llong;
      else if (val > INT32_MAX)
        ty = (base == 10) ? ty_llong : ty_uint;
      else
        ty = ty_int;
    }
  } else {
    Type *max_ty = (base == 10) ? ty_ullong : ty_ulong;
    if (ll && u)
      ty = ty_ullong;
    else if (l && u)
      ty = ty_ulong;
    else if (u)
      ty = (val > UINT32_MAX) ? ty_ulong : ty_uint;
    else if (ll)
      ty = (val > INT64_MAX) ? ty_ullong : ty_llong;
    else if (l)
      ty = (val > INT64_MAX) ? max_ty : ty_long;
    else if (val > INT64_MAX)
      ty = max_ty;
    else if (val > UINT32_MAX)
      ty = ty_long;
    else if (val > INT32_MAX)
      ty = (base == 10) ? ty_long : ty_uint;
    else
      ty = ty_int;
  }

  node->num.val = val;
  node->ty = ty;
  return true;
}

static const char *filter_digit_sep(Token *tok, int *len) {
  if (opt_std < STD_C23) {
    *len = tok->len;
    return tok->loc;
  }

  static size_t buflen;
  static char *buf;

  if (tok->len >= buflen) {
    buflen = tok->len + 1;
    buf = realloc(buf, buflen);
  }
  int cnt = 0;
  bool is_hex = (tok->len >= 2 && tok->loc[0] == '0' && (tok->loc[1] == 'x' || tok->loc[1] == 'X'));
  bool is_bin = (tok->len >= 2 && tok->loc[0] == '0' && (tok->loc[1] == 'b' || tok->loc[1] == 'B'));
  bool in_exp = false;
  for (int i = 0; i < tok->len; i++) {
    char c = tok->loc[i];
    if ((!is_hex && (c == 'e' || c == 'E')) || (is_hex && (c == 'p' || c == 'P')))
      in_exp = true;
    if (c == '\'') {
      bool valid = (i > 0 && i + 1 < tok->len);
      if (valid) {
        char prev = tok->loc[i - 1];
        char next = tok->loc[i + 1];
        if (prev == '\'' || next == '\'')
          valid = false;
        else if (is_hex && !in_exp)
          valid = (i > 2) &&
                  ((prev >= '0' && prev <= '9') || (prev >= 'a' && prev <= 'f') || (prev >= 'A' && prev <= 'F')) &&
                  ((next >= '0' && next <= '9') || (next >= 'a' && next <= 'f') || (next >= 'A' && next <= 'F'));
        else if (is_bin && !in_exp)
          valid = (i > 2) && (prev == '0' || prev == '1') && (next == '0' || next == '1');
        else
          valid = (prev >= '0' && prev <= '9') && (next >= '0' && next <= '9');
      }
      if (!valid)
        error_tok(tok, "invalid digit separator in numeric literal");
      continue;
    }
    buf[cnt++] = c;
  }
  buf[cnt] = '\0';
  *len = cnt;
  return buf;
}

bool is_pp_token_int(Token *tok) {
  int len;
  const char *p = filter_digit_sep(tok, &len);

  return convert_pp_int(p, len, NULL);
}

void convert_pp_number(Token *tok, Node *node) {
  if (tok->kind == TK_CHAR_LIT) {
    if (tok->ty->size < 8 && ((uint64_t)tok->ival >> (tok->ty->size * 8)))
      error_tok(tok, "character too large for literal type");
    node->num.val = eval_sign_extend(tok->ty, tok->ival);
    node->ty = tok->ty;
    return;
  }

  int len;
  const char *p = filter_digit_sep(tok, &len);

  if (convert_pp_int(p, len, node))
    return;

  // If it's not an integer, it must be a floating point constant.
  bool is_hex = (len >= 2 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X'));
  if (is_hex) {
    if (!memchr(p, 'p', len) && !memchr(p, 'P', len))
      error_tok(tok, "hexadecimal floating constant requires an exponent");
  } else if (!memchr(p, '.', len) && !memchr(p, 'e', len) && !memchr(p, 'E', len)) {
    error_tok(tok, "invalid integer constant");
  }

  char *end;
  long_double_t val = strtod(p, &end);
  Type *ty = ty_double;
  bool is_imag = false;
  bool seen_flt_suf = false;

  while (end < &p[len]) {
    if (!seen_flt_suf && (*end == 'f' || *end == 'F')) {
      val = strtof(p, NULL);
      ty = ty_float;
      seen_flt_suf = true;
      end++;
    } else if (!seen_flt_suf && (*end == 'l' || *end == 'L')) {
#ifndef BOOTSTRAP_NO_LDOUBLE
      val = strtold(p, NULL);
#endif
      ty = ty_ldouble;
      seen_flt_suf = true;
      end++;
    } else if (!is_imag && (*end == 'i' || *end == 'I' || *end == 'j' || *end == 'J') &&
               (!is_iso_std || (tok->file && tok->file->is_syshdr))) {
      is_imag = true;
      end++;
    } else {
      break;
    }
  }

  if (&p[len] != end)
    error_tok(tok, "invalid numeric constant");

  if (is_imag) {
    node->num.fval = 0;
    node->num.fval_im = val;
    node->ty = (ty == ty_float) ? ty_cfloat : (ty == ty_ldouble) ? ty_cldouble : ty_cdouble;
  } else {
    node->num.fval = val;
    node->num.fval_im = 0;
    node->ty = ty;
  }
}

// Initialize line info for all tokens.
static void add_line_numbers(Token *tok, File *file, SlashDelta *dlt) {
  const char *start = file->contents;
  const char *p = start;
  int n = 1;

  const char *delta_pos = (dlt && dlt->sp) ? (dlt->sp[0].pos + start) : NULL;
  int delta_cnt = 0;
  int idx = 0;
  do {
    if (p == delta_pos) {
      delta_cnt = dlt->sp[idx++].cnt;

      if (idx < dlt->len)
        delta_pos = dlt->sp[idx].pos + start;
    }
    if (p == tok->loc) {
      tok->line_no = n;
      tok->display_line_no = delta_cnt;
      tok = tok->next;
    }
    if (*p == '\n')
      n++;
  } while (*p++);

  if (dlt)
    free(dlt->sp);
}

void tokenize_string_literal(Token *tok, Type *basety) {
  File *saved_file = current_file;
  if (tok->file)
    current_file = tok->file;
  Token *tok2;
  if (basety->size == 2)
    tok2 = read_utf16_string_literal(tok->loc, tok->loc, basety);
  else
    tok2 = read_utf32_string_literal(tok->loc, tok->loc, basety);
  current_file = saved_file;
  if (tok2->kind == TK_INVALID || tok2->str_invalid)
    error_tok(tok, "invalid string literal");
  tok->str_invalid = false;
  tok->ty = tok2->ty;
  tok->str = tok2->str;
}

static void convert_ucn_ident_impl(Token *tok, bool strict) {
  const char *p = tok->loc;
  const char *end = p + tok->len;
  char *buf = arena_calloc(&cc1_arena, (size_t)tok->len + 1);
  char *q = buf;

  while (p < end) {
    if (*p != '\\') {
      *q++ = *p++;
      continue;
    }
    bool invalid = false;
    uint32_t c;
    if (!read_ucn(&p, p + 1, &c, &invalid) || invalid || c < 0xA0 ||
        !(q == buf ? is_ident1(c) : is_ident2(c)) || p > end) {
      if (strict)
        error_tok(tok, "invalid universal character name");
      return;
    }
    q += encode_utf8(q, c);
  }
  if (!tok->ucn_loc) {
    tok->ucn_loc = tok->loc;
    tok->ucn_len = tok->len;
  }
  tok->loc = buf;
  tok->len = q - buf;
  tok->has_ucn = false;
}

void convert_ucn_ident(Token *tok) {
  convert_ucn_ident_impl(tok, true);
}

static void try_convert_ucn_ident(Token *tok) {
  convert_ucn_ident_impl(tok, false);
}

Token *tokenize(File *file, SlashDelta *delta, Token **end) {
  current_file = file;

  const char *p = file->contents;
  Token head = {0};
  Token *cur = &head;

  at_bol = true;
  has_space = false;

  while (*p) {
    // Skip newline.
    if (*p == '\n') {
      p++;
      at_bol = true;
      has_space = false;
      continue;
    }

    // Skip whitespace characters.
    if (*p == ' ' || *p == '\t' || *p == '\v' || *p == '\f') {
      for (char c = *p; *(++p) == c;)
        ;
      has_space = true;
      continue;
    }

    // Skip line comments.
    if (Startswith2(p, '/', '/')) {
      p += 2;
      while (*p && *p != '\n')
        p++;
      has_space = true;
      continue;
    }

    // Skip block comments.
    if (Startswith2(p, '/', '*')) {
      const char *q = p + 2;
      for (; *q; q++)
        if (Startswith2(q, '*', '/'))
          break;
      if (!*q)
        error_at(p, "unclosed block comment");
      p = q + 2;
      has_space = true;
      continue;
    }

    // Numeric literal
    const char *p2 = (*p == '.') ? p + 1 : p;
    if (Isdigit(*p2)) {
      cur = cur->next = new_pp_number(p, p2 + 1);
      p += cur->len;
      continue;
    }

    // Punctuators
    if (!Isalpha(*p)) {
      TokenKind k;
      int len = read_punct(p, &k);
      if (len) {
        cur = cur->next = new_token(k, p, p + len);
        p += len;
        continue;
      }
    }

    // String literal
    if (*p == '"') {
      cur = cur->next = read_string_literal(p, p, ty_pchar);
      p += cur->len;
      continue;
    }

    // UTF-8 string literal
    if (Startswith3(p, 'u', '8', '\"') && (!is_iso_std || opt_std >= STD_C11)) {
      if (opt_std >= STD_C23)
        cur = cur->next = read_string_literal(p, p + 2, ty_uchar);
      else
        cur = cur->next = read_string_literal(p, p + 2, ty_pchar);
      p += cur->len;
      continue;
    }

    // UTF-16 string literal
    if (Startswith2(p, 'u', '\"') && (!is_iso_std || opt_std >= STD_C11)) {
      cur = cur->next = read_utf16_string_literal(p, p + 1, ty_char16_t);
      p += cur->len;
      continue;
    }

    // Wide string literal
    if (Startswith2(p, 'L', '\"')) {
      cur = cur->next = (ty_wchar_t->size == 2)
        ? read_utf16_string_literal(p, p + 1, ty_wchar_t)
        : read_utf32_string_literal(p, p + 1, ty_wchar_t);
      p += cur->len;
      continue;
    }

    // UTF-32 string literal
    if (Startswith2(p, 'U', '\"') && (!is_iso_std || opt_std >= STD_C11)) {
      cur = cur->next = read_utf32_string_literal(p, p + 1, ty_char32_t);
      p += cur->len;
      continue;
    }

    // Character literal
    if (*p == '\'') {
      cur = cur->next = read_char_literal(p);
      p += cur->len;
      continue;
    }

    // UTF-8 character literal
    if (Startswith3(p, 'u', '8', '\'') && opt_std >= STD_C23) {
      cur = cur->next = read_unicode_char_literal(p, p + 2, ty_uchar);
      p += cur->len;
      continue;
    }

    // UTF-16 character literal
    if (Startswith2(p, 'u', '\'') && (!is_iso_std || opt_std >= STD_C11)) {
      cur = cur->next = read_unicode_char_literal(p, p + 1, ty_char16_t);
      p += cur->len;
      continue;
    }

    // Wide character literal
    if (Startswith2(p, 'L', '\'')) {
      cur = cur->next = read_unicode_char_literal(p, p + 1, ty_wchar_t);
      p += cur->len;
      continue;
    }

    // UTF-32 character literal
    if (Startswith2(p, 'U', '\'') && (!is_iso_std || opt_std >= STD_C11)) {
      cur = cur->next = read_unicode_char_literal(p, p + 1, ty_char32_t);
      p += cur->len;
      continue;
    }

    // Identifier or keyword
    Token *ident = read_ident(p);
    if (ident) {
      cur = cur->next = ident;
      p += cur->len;
      continue;
    }

    if (*p == '\\' || *p == '$') {
      cur = cur->next = new_token(TK_PUNCT, p, p + 1);
      p++;
      continue;
    }

    cur = cur->next = new_token(TK_INVALID, p, p + 1);
    p++;
  }

  if (end && cur != &head)
    *end = cur;
  cur->next = new_token(TK_EOF, p, p);
  cur->next->at_bol = true;
  add_line_numbers(head.next, file, delta);
  for (Token *t = head.next; t->kind != TK_EOF; t = t->next) {
    if (t->kind == TK_IDENT && t->has_ucn)
      try_convert_ucn_ident(t);
  }
  return head.next;
}

Token *tokenize_file(const char *path, Token *tok, Token **end) {
  return tokenize_file_ex(path, tok, end, false);
}

Token *tokenize_file_ex(const char *path, Token *tok, Token **end, bool is_syshdr) {
  FILE *fp;

  if (strcmp(path, "-") == 0) {
    // By convention, read from stdin if a given filename is "-".
    fp = stdin;
  } else {
    fp = fopen(path, "r");
    if (!fp) {
      if (tok)
        error_tok(tok, "%s: cannot open file: %s", path, strerror(errno));
      error("%s: cannot open file: %s", path, strerror(errno));
    }
    struct stat st;
    if (fstat(fileno(fp), &st) == 0 && S_ISDIR(st.st_mode)) {
      fclose(fp);
      if (tok)
        error_tok(tok, "%s: is a directory", path);
      error("%s: is a directory", path);
    }
  }

  char *buf;
  size_t buflen;
  FILE *out = open_memstream(&buf, &buflen);

  // Read the entire file.
  for (;;) {
    char buf2[4096];
    int n = fread(buf2, 1, sizeof(buf2), fp);
    if (n == 0) {
      if (ferror(fp)) {
        if (fp != stdin)
          fclose(fp);
        fclose(out);
        free(buf);
        if (tok)
          error_tok(tok, "%s: read error: %s", path, strerror(errno));
        error("%s: read error: %s", path, strerror(errno));
      }
      break;
    }
    fwrite(buf2, 1, n, out);
  }

  if (fp != stdin)
    fclose(fp);

  // Make sure that the last line is properly terminated with '\n'.
  fflush(out);
  if (buflen > 0 && memchr(buf, '\0', buflen))
    error("%s: embedded null character in input", path);
  bool appended_nl = (buflen == 0 || (buf[buflen - 1] != '\n' && buf[buflen - 1] != '\r'));
  if (appended_nl)
    fputc('\n', out);
  fputc('\0', out);
  fclose(out);

  // Wipe BOM markers
  if (Startswith3(buf, (char)0xef, (char)0xbb, (char)0xbf))
    buf[0] = buf[1] = buf[2] = ' ';

  canonicalize_newline(buf);

  if (is_iso_std && opt_std < STD_C23) {
    char *p = strstr(buf, "??");
    if (p) {
      char *q = p;
      while (*p) {
        if (p[0] == '?' && p[1] == '?') {
          char rep = 0;
          switch (p[2]) {
          case '=':  rep = '#';  break;
          case '/':  rep = '\\'; break;
          case '\'': rep = '^';  break;
          case '(':  rep = '[';  break;
          case ')':  rep = ']';  break;
          case '!':  rep = '|';  break;
          case '<':  rep = '{';  break;
          case '>':  rep = '}';  break;
          case '-':  rep = '~';  break;
          }
          if (rep) {
            *q++ = rep;
            p += 3;
            continue;
          }
        }
        *q++ = *p++;
      }
      *q = '\0';
    }
  }

  SlashDelta dlt = {0};
  if (appended_nl) {
    size_t n = strlen(buf);
    if (n >= 2 && buf[n - 1] == '\n' && buf[n - 2] == '\\') {
      /* Preserve a bare trailing '\\' (or '??/') at EOF without a real newline. */
      buf[n - 1] = '\0';
      remove_backslash_newline(buf, &dlt);
      size_t m = strlen(buf);
      buf[m] = '\n';
      buf[m + 1] = '\0';
    } else {
      remove_backslash_newline(buf, &dlt);
    }
  } else {
    remove_backslash_newline(buf, &dlt);
  }

  File *f = new_file(path, buf);
  f->is_syshdr = is_syshdr;
  size_t plen = strlen(path);
  if (plen >= 2 && path[plen - 2] == '.' && path[plen - 1] == 'i')
    f->is_preprocessed = true;
  return tokenize(f, &dlt, end);
}

int add_display_file(const char *path) {
  static HashMap map;
  HashEntry *ent = hashmap_get_or_insert(&map, path, strlen(path));
  int *idx = ent->val;
  if (idx)
    return *idx;

  strarray_push(&display_files, path);

  idx = ent->val = arena_malloc(&pp_arena, sizeof(*idx));
  *idx = display_files.len - 1;
  return *idx;
}

File *new_file(const char *name, const char *contents) {
  File *file = calloc(1, sizeof(File));
  file->name = name;
  file->file_no = file->display_file_no = add_display_file(name);
  file->contents = contents;
  file->incl_idx = INCL_ABS;
  return file;
}

// Replaces \r or \r\n with \n.
static void canonicalize_newline(char *p) {
  char *first = strchr(p, '\r');
  if (first) {
    char *q = p = first;

    while (*p) {
      if (*p == '\r') {
        *q++ = '\n';
        p += (p[1] == '\n') + 1;
        continue;
      }
      *q++ = *p++;
    }

    *q = '\0';
  }
}

static void delta_push(SlashDelta *dlt, int pos, int cnt) {
  if (!dlt->sp) {
    dlt->sp = malloc(8 * sizeof(SlashPos));
    dlt->capacity = 8;
  } else {
    if (dlt->sp[dlt->len - 1].pos == pos) {
      dlt->sp[dlt->len - 1].cnt = cnt;
      return;
    }
  }
  if (dlt->capacity == dlt->len)
    GrowArr(dlt->sp, &dlt->capacity);

  dlt->sp[dlt->len].pos = pos;
  dlt->sp[dlt->len].cnt = cnt;
  dlt->len++;
}

static void remove_backslash_newline(char *start, SlashDelta *dlt) {
  char *p = strstr(start, "\\\n");
  if (p) {
    char *q = p;
    int n = 0;

    do {
      if (Startswith2(p, '\\', '\n')) {
        p += 2;
        n++;
        delta_push(dlt, q - start, n);
        continue;
      }
      if (n && *p == '\n') {
        for (; n > 0; n--)
          *q++ = '\n';
        delta_push(dlt, q - start, 0);
      }
      *q++ = *p++;
    } while (*p);

    *q = '\0';
  }
}
