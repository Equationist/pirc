/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Arena, deterministic string interner, Core IL node tables, and .pml parser/loader.
 */

#include "boot/boot.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================================= */
/* Bump Arena                                                                */
/* ========================================================================= */

void boot_arena_init(BootArena *a, size_t chunk_size) {
    a->head = NULL;
    a->default_chunk_size = chunk_size ? chunk_size : (64 * 1024);
}

void boot_arena_destroy(BootArena *a) {
    BootArenaChunk *c = a->head;
    while (c) {
        BootArenaChunk *next = c->next;
        free(c);
        c = next;
    }
    a->head = NULL;
}

void *boot_arena_alloc(BootArena *a, size_t size, size_t align) {
    if (align < 1) align = 1;
    if (size == 0) size = 1;
    if ((align & (align - 1)) != 0) {
        size_t p = 1;
        while (p < align) p <<= 1;
        align = p;
    }

    BootArenaChunk *c = a->head;
    size_t aligned_used = 0;
    if (c) {
        uintptr_t base = (uintptr_t)(c->data + c->used);
        uintptr_t aligned = (base + (uintptr_t)(align - 1)) & ~(uintptr_t)(align - 1);
        aligned_used = c->used + (size_t)(aligned - base);
    }
    if (!c || aligned_used + size > c->cap) {
        size_t cap = a->default_chunk_size;
        if (cap < size + align) cap = size + align + 4096;
        BootArenaChunk *nc = (BootArenaChunk *)malloc(sizeof(BootArenaChunk) + cap);
        if (!nc) {
            fprintf(stderr, "pirboot: out of memory\n");
            abort();
        }
        nc->next = a->head;
        nc->cap = cap;
        nc->used = 0;
        a->head = nc;
        c = nc;
        uintptr_t base = (uintptr_t)(c->data);
        uintptr_t aligned = (base + (uintptr_t)(align - 1)) & ~(uintptr_t)(align - 1);
        aligned_used = (size_t)(aligned - base);
    }
    void *ptr = c->data + aligned_used;
    memset(ptr, 0, size);
    c->used = aligned_used + size;
    return ptr;
}

char *boot_arena_strndup(BootArena *a, const char *s, size_t len) {
    char *p = (char *)boot_arena_alloc(a, len + 1, 1);
    if (len > 0) memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

char *boot_arena_strdup(BootArena *a, const char *s) {
    return boot_arena_strndup(a, s, strlen(s));
}

/* ========================================================================= */
/* Deterministic FNV-1a String Interner                                      */
/* ========================================================================= */

static uint32_t fnv1a_hash(const char *s, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned char)s[i];
        h *= 16777619u;
    }
    return h ? h : 1u;
}

void intern_init(InternTable *t, BootArena *arena, uint32_t init_cap) {
    uint32_t cap = 64;
    while (cap < init_cap) cap <<= 1;
    t->arena = arena;
    t->cap = cap;
    t->count = 0;
    t->buckets = (InternEntry *)calloc(cap, sizeof(InternEntry));
    if (!t->buckets) abort();
}

static void intern_grow(InternTable *t) {
    uint32_t new_cap = t->cap * 2;
    InternEntry *nb = (InternEntry *)calloc(new_cap, sizeof(InternEntry));
    if (!nb) abort();
    uint32_t mask = new_cap - 1;
    for (uint32_t i = 0; i < t->cap; i++) {
        if (t->buckets[i].str) {
            uint32_t idx = t->buckets[i].hash & mask;
            while (nb[idx].str) idx = (idx + 1) & mask;
            nb[idx] = t->buckets[i];
        }
    }
    free(t->buckets);
    t->buckets = nb;
    t->cap = new_cap;
}

const char *intern_n(InternTable *t, const char *s, size_t len) {
    if ((t->count + 1) * 10 >= t->cap * 7) intern_grow(t);
    uint32_t h = fnv1a_hash(s, len);
    uint32_t mask = t->cap - 1;
    uint32_t idx = h & mask;
    while (t->buckets[idx].str) {
        if (t->buckets[idx].hash == h &&
            t->buckets[idx].len == (uint32_t)len &&
            memcmp(t->buckets[idx].str, s, len) == 0) {
            return t->buckets[idx].str;
        }
        idx = (idx + 1) & mask;
    }
    char *copy = boot_arena_strndup(t->arena, s, len);
    t->buckets[idx].str = copy;
    t->buckets[idx].len = (uint32_t)len;
    t->buckets[idx].hash = h;
    t->buckets[idx].id = ++t->count;
    return copy;
}

const char *intern_s(InternTable *t, const char *s) {
    return intern_n(t, s, strlen(s));
}

const char *intern_fmt(InternTable *t, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) {
        va_end(ap2);
        abort();
    }
    size_t len = (size_t)need;
    char stack_buf[256];
    char *buf = (len < sizeof(stack_buf)) ? stack_buf : (char *)malloc(len + 1u);
    if (!buf) {
        va_end(ap2);
        abort();
    }
    int wrote = vsnprintf(buf, len + 1u, fmt, ap2);
    va_end(ap2);
    if (wrote < 0 || (size_t)wrote != len) {
        if (buf != stack_buf) free(buf);
        abort();
    }
    const char *res = intern_n(t, buf, len);
    if (buf != stack_buf) free(buf);
    return res;
}

const char *intern_lower_n(InternTable *t, const char *s, size_t len) {
    char stack_buf[256];
    char *buf = (len < sizeof(stack_buf)) ? stack_buf : (char *)malloc(len + 1);
    if (!buf) abort();
    for (size_t i = 0; i < len; i++) {
        buf[i] = (char)tolower((unsigned char)s[i]);
    }
    buf[len] = '\0';
    const char *res = intern_n(t, buf, len);
    if (buf != stack_buf) free(buf);
    return res;
}

/* ========================================================================= */
/* Core IL Node Helpers & Slot Metadata                                      */
/* ========================================================================= */

Node *node_new(BootArena *a, NodeKind kind, uint32_t nkids) {
    Node *n = (Node *)boot_arena_alloc(a, sizeof(Node), _Alignof(Node));
    n->kind = kind;
    n->nkids = nkids;
    if (nkids > 0) {
        n->kids = (Node **)boot_arena_alloc(a, sizeof(Node *) * nkids, _Alignof(Node *));
    }
    return n;
}

Node *node_str(BootArena *a, const char *s) {
    Node *n = node_new(a, NODE_STR, 0);
    n->tag = s;
    return n;
}

Node *node_int(BootArena *a, int64_t v) {
    Node *n = node_new(a, NODE_INT, 0);
    n->ival = v;
    return n;
}

Node *node_float(BootArena *a, double v) {
    Node *n = node_new(a, NODE_FLOAT, 0);
    n->fval = v;
    return n;
}

Node *node_bool(BootArena *a, bool v) {
    Node *n = node_new(a, NODE_BOOL, 0);
    n->ival = v ? 1 : 0;
    return n;
}

Node *node_tag(BootArena *a, const char *tag) {
    Node *n = node_new(a, NODE_TAG, 0);
    n->tag = tag;
    return n;
}

typedef struct NodeSchema {
    NodeKind kind;
    const char *name;
    uint32_t nslots;
    const char *slots[6];
} NodeSchema;

static const NodeSchema NODE_SCHEMAS[] = {
    { NODE_NONE,           "None",       0, {NULL} },
    { NODE_LIST,           "List",       0, {NULL} },
    { NODE_SUGAR,          "Sugar",      0, {NULL} },
    { NODE_STR,            "Str",        0, {NULL} },
    { NODE_INT,            "IntVal",     0, {NULL} },
    { NODE_FLOAT,          "FloatVal",   0, {NULL} },
    { NODE_BOOL,           "BoolVal",    0, {NULL} },
    { NODE_TAG,            "Tag",        0, {NULL} },

    { NODE_MODULE,         "Module",     1, {"decls"} },
    { NODE_NAMESPACE,      "Namespace",  3, {"name", "imports", "decls"} },
    { NODE_IMPORT_ALIAS,   "ImportAlias",2, {"alias", "target"} },
    { NODE_IMPORT_FROM,    "ImportFrom", 2, {"target", "name"} },
    { NODE_FUNC,           "Func",       6, {"name", "params", "ret", "body", "cc", "linkage"} },
    { NODE_EXTERN,         "Extern",     6, {"name", "link", "params", "ret", "cc", "varargs"} },
    { NODE_PARAM,          "Param",      3, {"name", "ty", "mode"} },
    { NODE_TYPE_STRUCT,    "TypeStruct", 4, {"name", "fields", "packed", "base"} },
    { NODE_TYPE_UNION,     "TypeUnion",  2, {"name", "fields"} },
    { NODE_TYPE_ALIAS,     "TypeAlias",  2, {"name", "ty"} },
    { NODE_TYPE_ENUM,      "TypeEnum",   4, {"name", "items", "base", "scoped"} },
    { NODE_ENUM_ITEM,      "EnumItem",   2, {"name", "val"} },
    { NODE_FIELD_DECL,     "FieldDecl",  2, {"name", "ty"} },
    { NODE_GLOBAL,         "Global",     5, {"name", "ty", "init", "is_const", "linkage"} },
    { NODE_CONST_DECL,     "ConstDecl",  3, {"name", "ty", "val"} },
    { NODE_ASM,            "Asm",        1, {"text"} },

    { NODE_BLOCK,          "Block",      1, {"stmts"} },
    { NODE_LET,            "Let",        3, {"name", "ty", "init"} },
    { NODE_STATIC_LET,     "StaticLet",  3, {"name", "ty", "init"} },
    { NODE_IF,             "If",         3, {"cond", "then", "else"} },
    { NODE_WHILE,          "While",      2, {"cond", "body"} },
    { NODE_LABELED,        "Labeled",    2, {"label", "stmt"} },
    { NODE_LABEL,          "Label",      1, {"name"} },
    { NODE_GOTO,           "Goto",       1, {"name"} },
    { NODE_SWITCH,         "Switch",     3, {"expr", "arms", "default"} },
    { NODE_CASE_ARM,       "CaseArm",    2, {"pats", "body"} },
    { NODE_CASE_VAL,       "CaseVal",    1, {"expr"} },
    { NODE_CASE_RANGE,     "CaseRange",  2, {"lo", "hi"} },
    { NODE_FALLTHROUGH,    "Fallthrough",0, {NULL} },
    { NODE_ASSIGN,         "Assign",     2, {"lhs", "rhs"} },
    { NODE_EXPR_STMT,      "ExprStmt",   1, {"expr"} },
    { NODE_RETURN,         "Return",     1, {"expr"} },
    { NODE_BREAK,          "Break",      1, {"label"} },
    { NODE_CONTINUE,       "Continue",   1, {"label"} },
    { NODE_DEFER,          "Defer",      1, {"stmt"} },
    { NODE_WITH,           "With",       2, {"expr", "body"} },
    { NODE_TRY,            "Try",        3, {"body", "exn", "catch"} },
    { NODE_THROW,          "Throw",      1, {"expr"} },
    { NODE_TRAP,           "Trap",       0, {NULL} },
    { NODE_ASSERT,         "Assert",     1, {"cond"} },
    { NODE_VOLATILE_STORE, "VolatileStore", 2, {"ptr", "val"} },
    { NODE_NOP,            "Nop",        0, {NULL} },

    { NODE_BINOP,          "BinOp",      3, {"op", "lhs", "rhs"} },
    { NODE_UNOP,           "UnOp",       2, {"op", "rhs"} },
    { NODE_TERNARY,        "Ternary",    3, {"cond", "then", "else"} },
    { NODE_BLOCK_EXPR,     "BlockExpr",  2, {"stmts", "result"} },
    { NODE_LAMBDA,         "Lambda",     4, {"params", "ret", "body", "cc"} },
    { NODE_CALL,           "Call",       2, {"callee", "args"} },
    { NODE_INTRINSIC,      "Intrinsic",  2, {"op", "args"} },
    { NODE_FIELD,          "Field",      2, {"base", "field"} },
    { NODE_TUPLE_GET,      "TupleGet",   2, {"base", "index"} },
    { NODE_INDEX,          "Index",      2, {"base", "idx"} },
    { NODE_SLICE_EXPR,     "SliceExpr",  3, {"base", "lo", "hi"} },
    { NODE_DEREF,          "Deref",      1, {"expr"} },
    { NODE_VOLATILE_LOAD,  "VolatileLoad", 1, {"ptr"} },
    { NODE_ADDR_OF,        "AddrOf",     1, {"expr"} },
    { NODE_CAST,           "Cast",       2, {"ty", "expr"} },
    { NODE_BITCAST,        "BitCast",    2, {"ty", "expr"} },
    { NODE_SIZEOF,         "SizeOf",     1, {"arg"} },
    { NODE_ALIGNOF,        "AlignOf",    1, {"arg"} },
    { NODE_OFFSETOF,       "OffsetOf",   2, {"ty", "field"} },
    { NODE_ASSIGN_EXPR,    "AssignExpr", 2, {"lhs", "rhs"} },
    { NODE_COMPOUND_ASSIGN,"CompoundAssign", 3, {"op", "lhs", "rhs"} },
    { NODE_STEP_EXPR,      "StepExpr",   2, {"op", "lhs"} },
    { NODE_QUAL,           "Qual",       2, {"prefix", "name"} },
    { NODE_IDENT,          "Ident",      1, {"name"} },
    { NODE_LIT_INT,        "LitInt",     1, {"val"} },
    { NODE_LIT_FLOAT,      "LitFloat",   1, {"val"} },
    { NODE_LIT_STR,        "LitStr",     1, {"val"} },
    { NODE_LIT_CHAR,       "LitChar",    1, {"val"} },
    { NODE_LIT_BOOL,       "LitBool",    1, {"val"} },
    { NODE_LIT_NULL,       "LitNull",    0, {NULL} },
    { NODE_ARRAY_LIT,      "ArrayLit",   1, {"elems"} },
    { NODE_STRUCT_LIT,     "StructLit",  2, {"ty", "fields"} },
    { NODE_FIELD_INIT,     "FieldInit",  2, {"name", "val"} },
    { NODE_TUPLE_LIT,      "TupleLit",   1, {"elems"} },
    { NODE_SLICE_LIT,      "SliceLit",   3, {"elem", "ptr", "len"} },

    { NODE_TY_VOID,        "Void",       0, {NULL} },
    { NODE_TY_BOOL,        "Bool",       0, {NULL} },
    { NODE_TY_INT,         "Int",        2, {"bits", "sign"} },
    { NODE_TY_IPTR,        "IPtr",       1, {"sign"} },
    { NODE_TY_FLOAT,       "Float",      1, {"bits"} },
    { NODE_TY_PTR,         "Ptr",        1, {"elem"} },
    { NODE_TY_ARRAY,       "Array",      2, {"elem", "len"} },
    { NODE_TY_ARRAY_RANGE, "ArrayRange", 3, {"elem", "lo", "hi"} },
    { NODE_TY_SLICE,       "Slice",      1, {"elem"} },
    { NODE_TY_STRING,      "String",     0, {NULL} },
    { NODE_TY_NAMED,       "Named",      1, {"name"} },
    { NODE_TY_FUNC,        "FuncTy",     3, {"params", "ret", "cc"} },
    { NODE_TY_TUPLE,       "TupleTy",    1, {"elems"} },
    { NODE_TY_STRUCT_ANON, "StructTy",   2, {"fields", "packed"} },
    { NODE_TY_UNION_ANON,  "UnionTy",    1, {"fields"} },
    { NODE_TY_TYPEOF,      "TypeOf",     1, {"expr"} },
    { NODE_TY_INFER,       "Infer",      0, {NULL} }
};

static const size_t NODE_SCHEMA_COUNT = sizeof(NODE_SCHEMAS) / sizeof(NODE_SCHEMAS[0]);

const char *node_kind_name(NodeKind k) {
    for (size_t i = 0; i < NODE_SCHEMA_COUNT; i++) {
        if (NODE_SCHEMAS[i].kind == k) return NODE_SCHEMAS[i].name;
    }
    return "Unknown";
}

bool node_kind_from_name(const char *name, NodeKind *out_kind) {
    for (size_t i = 0; i < NODE_SCHEMA_COUNT; i++) {
        if (strcmp(NODE_SCHEMAS[i].name, name) == 0) {
            *out_kind = NODE_SCHEMAS[i].kind;
            return true;
        }
    }
    return false;
}

int32_t node_slot_index(NodeKind k, const char *field_name) {
    for (size_t i = 0; i < NODE_SCHEMA_COUNT; i++) {
        if (NODE_SCHEMAS[i].kind == k) {
            for (uint32_t s = 0; s < NODE_SCHEMAS[i].nslots; s++) {
                if (NODE_SCHEMAS[i].slots[s] &&
                    strcmp(NODE_SCHEMAS[i].slots[s], field_name) == 0) {
                    return (int32_t)s;
                }
            }
            return -1;
        }
    }
    return -1;
}

uint32_t node_min_slots(NodeKind k) {
    for (size_t i = 0; i < NODE_SCHEMA_COUNT; i++) {
        if (NODE_SCHEMAS[i].kind == k) return NODE_SCHEMAS[i].nslots;
    }
    return 0;
}

void node_dump(const Node *n, FILE *out, int indent) {
    for (int i = 0; i < indent; i++) fputc(' ', out);
    if (!n) {
        fprintf(out, "NULL\n");
        return;
    }
    switch ((int)n->kind) {
    case NODE_STR:
        fprintf(out, "\"%s\"\n", n->tag ? n->tag : "");
        return;
    case NODE_INT:
        fprintf(out, "%lld\n", (long long)n->ival);
        return;
    case NODE_FLOAT:
        fprintf(out, "%g\n", n->fval);
        return;
    case NODE_BOOL:
        fprintf(out, "%s\n", n->ival ? "true" : "false");
        return;
    case NODE_TAG:
        fprintf(out, "#%s\n", n->tag ? n->tag : "");
        return;
    case NODE_LIST:
        fprintf(out, "[\n");
        for (uint32_t i = 0; i < n->nkids; i++) {
            node_dump(n->kids[i], out, indent + 2);
        }
        for (int i = 0; i < indent; i++) fputc(' ', out);
        fprintf(out, "]\n");
        return;
    case NODE_SUGAR:
        fprintf(out, "@%s(\n", n->tag ? n->tag : "?");
        for (uint32_t i = 0; i < n->nkids; i++) {
            node_dump(n->kids[i], out, indent + 2);
        }
        for (int i = 0; i < indent; i++) fputc(' ', out);
        fprintf(out, ")\n");
        return;
    default:
        if (n->nkids == 0) {
            fprintf(out, "%s\n", node_kind_name(n->kind));
        } else {
            fprintf(out, "%s(\n", node_kind_name(n->kind));
            for (uint32_t i = 0; i < n->nkids; i++) {
                node_dump(n->kids[i], out, indent + 2);
            }
            for (int i = 0; i < indent; i++) fputc(' ', out);
            fprintf(out, ")\n");
        }
        return;
    }
}

/* ========================================================================= */
/* .pml Lexer                                                                */
/* ========================================================================= */

typedef enum PmlTokKind {
    PT_EOF = 0,
    PT_IDENT,
    PT_AT_IDENT,    /* @SugarName */
    PT_AT_INT,      /* @prec (for expr@prec Pratt calls) */
    PT_DOLLAR_IDENT,/* $gensym */
    PT_STR,         /* "..." */
    PT_CHAR,        /* '\'' */
    PT_REGEX,       /* /.../ */
    PT_INT,
    PT_FLOAT,
    PT_PIPE,        /* | */
    PT_ARROW,       /* -> */
    PT_DOTDOT,      /* .. */
    PT_EQEQ,        /* == */
    PT_BANGEQ,      /* != */
    PT_EQ,          /* = */
    PT_COLON,       /* : */
    PT_COMMA,       /* , */
    PT_LPAREN,      /* ( */
    PT_RPAREN,      /* ) */
    PT_LBRACK,      /* [ */
    PT_RBRACK,      /* ] */
    PT_QMARKQMARK,  /* ?? */
    PT_QMARK,       /* ? */
    PT_STAR,        /* * */
    PT_PLUS,        /* + */
    PT_AMP,         /* & */
    PT_BANG         /* ! */
} PmlTokKind;

typedef struct PmlTok {
    PmlTokKind kind;
    const char *text;
    int64_t ival;
    double fval;
    uint32_t line;
    uint32_t col;
} PmlTok;

typedef struct PmlParser {
    PmlSpec *spec;
    const char *src;
    const char *filename;
    FILE *err;
    PmlTok *toks;
    uint32_t ntoks;
    uint32_t pos;
    bool failed;
    /* Collected non-alphanumeric symbol literals from grammar/operators */
    const char **syms;
    uint32_t nsyms;
    uint32_t sym_cap;
} PmlParser;

static void pml_error(PmlParser *p, uint32_t line, uint32_t col, const char *fmt, ...) {
    if (p->failed) return;
    p->failed = true;
    fprintf(p->err, "%s:%u:%u: pml error: ", p->filename, line, col);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(p->err, fmt, ap);
    va_end(ap);
    fputc('\n', p->err);
}

static bool pml_lex_all(PmlParser *p) {
    uint32_t cap = 1024;
    PmlTok *toks = (PmlTok *)malloc(sizeof(PmlTok) * cap);
    if (!toks) abort();
    uint32_t n = 0;

    const char *s = p->src;
    size_t i = 0;
    uint32_t line = 1;
    uint32_t col = 1;

    while (s[i] != '\0') {
        char c = s[i];
        if (c == ' ' || c == '\t' || c == '\r') {
            i++;
            col++;
            continue;
        }
        if (c == '\n') {
            i++;
            line++;
            col = 1;
            continue;
        }
        /* -- line comment */
        if (c == '-' && s[i + 1] == '-') {
            while (s[i] && s[i] != '\n') i++;
            continue;
        }

        if (n + 2 >= cap) {
            cap *= 2;
            toks = (PmlTok *)realloc(toks, sizeof(PmlTok) * cap);
            if (!toks) abort();
        }

        PmlTok tok;
        memset(&tok, 0, sizeof(tok));
        tok.line = line;
        tok.col = col;

        if (c == '-' && s[i + 1] == '>') {
            tok.kind = PT_ARROW;
            tok.text = intern_s(&p->spec->intern, "->");
            i += 2;
            col += 2;
        } else if (c == '.' && s[i + 1] == '.') {
            tok.kind = PT_DOTDOT;
            tok.text = intern_s(&p->spec->intern, "..");
            i += 2;
            col += 2;
        } else if (c == '|') {
            tok.kind = PT_PIPE; tok.text = intern_s(&p->spec->intern, "|"); i++; col++;
        } else if (c == '=' && s[i + 1] == '=') {
            tok.kind = PT_EQEQ; tok.text = intern_s(&p->spec->intern, "=="); i += 2; col += 2;
        } else if (c == '!' && s[i + 1] == '=') {
            tok.kind = PT_BANGEQ; tok.text = intern_s(&p->spec->intern, "!="); i += 2; col += 2;
        } else if (c == '=') {
            tok.kind = PT_EQ; tok.text = intern_s(&p->spec->intern, "="); i++; col++;
        } else if (c == ':') {
            tok.kind = PT_COLON; tok.text = intern_s(&p->spec->intern, ":"); i++; col++;
        } else if (c == ',') {
            tok.kind = PT_COMMA; tok.text = intern_s(&p->spec->intern, ","); i++; col++;
        } else if (c == '(') {
            tok.kind = PT_LPAREN; tok.text = intern_s(&p->spec->intern, "("); i++; col++;
        } else if (c == ')') {
            tok.kind = PT_RPAREN; tok.text = intern_s(&p->spec->intern, ")"); i++; col++;
        } else if (c == '[') {
            tok.kind = PT_LBRACK; tok.text = intern_s(&p->spec->intern, "["); i++; col++;
        } else if (c == ']') {
            tok.kind = PT_RBRACK; tok.text = intern_s(&p->spec->intern, "]"); i++; col++;
        } else if (c == '?' && s[i + 1] == '?') {
            tok.kind = PT_QMARKQMARK;
            tok.text = intern_s(&p->spec->intern, "??");
            i += 2;
            col += 2;
        } else if (c == '?') {
            tok.kind = PT_QMARK; tok.text = intern_s(&p->spec->intern, "?"); i++; col++;
        } else if (c == '*') {
            tok.kind = PT_STAR; tok.text = intern_s(&p->spec->intern, "*"); i++; col++;
        } else if (c == '+') {
            tok.kind = PT_PLUS; tok.text = intern_s(&p->spec->intern, "+"); i++; col++;
        } else if (c == '&') {
            tok.kind = PT_AMP; tok.text = intern_s(&p->spec->intern, "&"); i++; col++;
        } else if (c == '!') {
            tok.kind = PT_BANG; tok.text = intern_s(&p->spec->intern, "!"); i++; col++;
        } else if (c == '"') {
            i++; col++;
            char buf[4096];
            size_t blen = 0;
            while (s[i] && s[i] != '"') {
                char ch = s[i++];
                col++;
                if (ch == '\\' && s[i]) {
                    char e = s[i++]; col++;
                    switch (e) {
                    case 'n': ch = '\n'; break;
                    case 'r': ch = '\r'; break;
                    case 't': ch = '\t'; break;
                    case '\\': ch = '\\'; break;
                    case '"': ch = '"'; break;
                    case '\'': ch = '\''; break;
                    case '0': ch = '\0'; break;
                    default: ch = e; break;
                    }
                }
                if (blen + 1 < sizeof(buf)) buf[blen++] = ch;
            }
            if (s[i] != '"') {
                pml_error(p, tok.line, tok.col, "unterminated string literal");
                free(toks);
                return false;
            }
            i++; col++;
            tok.kind = PT_STR;
            tok.text = intern_n(&p->spec->intern, buf, blen);
        } else if (c == '\'') {
            i++; col++;
            char ch = '\0';
            if (s[i] == '\\' && s[i + 1]) {
                i++; col++;
                char e = s[i++]; col++;
                switch (e) {
                case 'n': ch = '\n'; break;
                case 'r': ch = '\r'; break;
                case 't': ch = '\t'; break;
                case '\\': ch = '\\'; break;
                case '\'': ch = '\''; break;
                case '"': ch = '"'; break;
                default: ch = e; break;
                }
            } else if (s[i] && s[i] != '\'') {
                ch = s[i++]; col++;
            }
            if (s[i] != '\'') {
                pml_error(p, tok.line, tok.col, "unterminated char literal");
                free(toks);
                return false;
            }
            i++; col++;
            tok.kind = PT_CHAR;
            tok.ival = (unsigned char)ch;
            char tmp[2] = { ch, '\0' };
            tok.text = intern_n(&p->spec->intern, tmp, 1);
        } else if (c == '/') {
            i++; col++;
            char buf[4096];
            size_t blen = 0;
            while (s[i] && s[i] != '/' && s[i] != '\n') {
                if (s[i] == '\\' && s[i + 1]) {
                    if (blen + 2 < sizeof(buf)) {
                        buf[blen++] = s[i];
                        buf[blen++] = s[i + 1];
                    }
                    i += 2; col += 2;
                } else {
                    if (blen + 1 < sizeof(buf)) buf[blen++] = s[i];
                    i++; col++;
                }
            }
            if (s[i] != '/') {
                pml_error(p, tok.line, tok.col, "unterminated regex literal");
                free(toks);
                return false;
            }
            i++; col++;
            tok.kind = PT_REGEX;
            tok.text = intern_n(&p->spec->intern, buf, blen);
        } else if (c == '@' && (isalpha((unsigned char)s[i + 1]) || s[i + 1] == '_')) {
            i++; col++;
            size_t start = i;
            while (isalnum((unsigned char)s[i]) || s[i] == '_') { i++; col++; }
            tok.kind = PT_AT_IDENT;
            tok.text = intern_n(&p->spec->intern, s + start, i - start);
        } else if (c == '@' && isdigit((unsigned char)s[i + 1])) {
            i++; col++;
            size_t start = i;
            while (isdigit((unsigned char)s[i])) { i++; col++; }
            char *tmp = boot_arena_strndup(&p->spec->arena, s + start, i - start);
            tok.kind = PT_AT_INT;
            tok.ival = strtoll(tmp, NULL, 10);
            tok.text = intern_s(&p->spec->intern, tmp);
        } else if (c == '$' && (isalpha((unsigned char)s[i + 1]) || s[i + 1] == '_')) {
            i++; col++;
            size_t start = i;
            while (isalnum((unsigned char)s[i]) || s[i] == '_') { i++; col++; }
            tok.kind = PT_DOLLAR_IDENT;
            tok.text = intern_n(&p->spec->intern, s + start, i - start);
        } else if (isdigit((unsigned char)c) || (c == '-' && isdigit((unsigned char)s[i + 1]))) {
            size_t start = i;
            if (c == '-') { i++; col++; }
            while (isdigit((unsigned char)s[i])) { i++; col++; }
            bool is_float = false;
            if (s[i] == '.' && isdigit((unsigned char)s[i + 1])) {
                is_float = true;
                i++; col++;
                while (isdigit((unsigned char)s[i])) { i++; col++; }
            }
            char *tmp = boot_arena_strndup(&p->spec->arena, s + start, i - start);
            if (is_float) {
                tok.kind = PT_FLOAT;
                tok.fval = strtod(tmp, NULL);
            } else {
                tok.kind = PT_INT;
                tok.ival = strtoll(tmp, NULL, 10);
            }
            tok.text = intern_s(&p->spec->intern, tmp);
        } else if (isalpha((unsigned char)c) || c == '_') {
            size_t start = i;
            while (isalnum((unsigned char)s[i]) || s[i] == '_') { i++; col++; }
            tok.kind = PT_IDENT;
            tok.text = intern_n(&p->spec->intern, s + start, i - start);
        } else {
            pml_error(p, tok.line, tok.col, "unexpected character '%c' (0x%02x)", c, (unsigned char)c);
            free(toks);
            return false;
        }
        toks[n++] = tok;
    }

    PmlTok eof_tok;
    memset(&eof_tok, 0, sizeof(eof_tok));
    eof_tok.kind = PT_EOF;
    eof_tok.line = line;
    eof_tok.col = col;
    toks[n++] = eof_tok;

    p->toks = toks;
    p->ntoks = n;
    p->pos = 0;
    return true;
}

static const PmlTok *peek(const PmlParser *p, uint32_t off) {
    uint32_t idx = p->pos + off;
    if (idx >= p->ntoks) return &p->toks[p->ntoks - 1];
    return &p->toks[idx];
}

static const PmlTok *advance(PmlParser *p) {
    const PmlTok *t = peek(p, 0);
    if (p->pos + 1 < p->ntoks) p->pos++;
    return t;
}

static bool is_ident(const PmlTok *t, const char *kw) {
    return t->kind == PT_IDENT && strcmp(t->text, kw) == 0;
}

static bool expect_tok(PmlParser *p, PmlTokKind k, const char *desc) {
    const PmlTok *t = peek(p, 0);
    if (t->kind != k) {
        pml_error(p, t->line, t->col, "expected %s, got '%s'", desc, t->text ? t->text : "<eof>");
        return false;
    }
    advance(p);
    return true;
}

static bool is_section_start(const PmlParser *p) {
    const PmlTok *t = peek(p, 0);
    if (t->kind != PT_IDENT) return false;
    if (strcmp(t->text, "language") == 0 ||
        strcmp(t->text, "include") == 0 ||
        strcmp(t->text, "policy") == 0 ||
        strcmp(t->text, "lexer") == 0 ||
        strcmp(t->text, "types") == 0 ||
        strcmp(t->text, "operators") == 0 ||
        strcmp(t->text, "grammar") == 0 ||
        strcmp(t->text, "rewrite") == 0) {
        /* Make sure it's not a grammar rule named e.g. `types =` */
        if (peek(p, 1)->kind == PT_EQ) return false;
        return true;
    }
    return false;
}

static void register_symbol(PmlParser *p, const char *sym) {
    if (!sym || sym[0] == '\0') return;
    /* Only register non-word punctuation/operators */
    if (isalpha((unsigned char)sym[0]) || sym[0] == '_') return;
    for (uint32_t i = 0; i < p->nsyms; i++) {
        if (strcmp(p->syms[i], sym) == 0) return;
    }
    if (p->nsyms >= p->sym_cap) {
        p->sym_cap = p->sym_cap ? p->sym_cap * 2 : 64;
        p->syms = (const char **)realloc(p->syms, sizeof(const char *) * p->sym_cap);
        if (!p->syms) abort();
    }
    p->syms[p->nsyms++] = sym;
}

/* ========================================================================= */
/* Template Parser (shared by types, operators, grammar, rewrite)            */
/* ========================================================================= */

static Tmpl *tmpl_new(BootArena *a, TmplKind k) {
    Tmpl *t = (Tmpl *)boot_arena_alloc(a, sizeof(Tmpl), _Alignof(Tmpl));
    t->kind = k;
    return t;
}

static Tmpl *parse_tmpl(PmlParser *p);

static Tmpl *parse_tmpl_ctor_args(PmlParser *p, NodeKind nk, const char *sugar_tag) {
    Tmpl *t = tmpl_new(&p->spec->arena, TMPL_NODE);
    t->node_kind = nk;
    t->name = sugar_tag;

    if (peek(p, 0)->kind != PT_LPAREN) {
        if (nk != NODE_SUGAR) {
            uint32_t min_s = node_min_slots(nk);
            t->nkids = min_s;
            if (min_s > 0) {
                t->kids = (Tmpl **)boot_arena_alloc(&p->spec->arena, sizeof(Tmpl *) * min_s, _Alignof(Tmpl *));
            }
        }
        return t;
    }
    advance(p); /* '(' */

    Tmpl *args[32];
    const char *arg_names[32];
    uint32_t nargs = 0;
    bool has_named = false;

    while (peek(p, 0)->kind != PT_RPAREN && peek(p, 0)->kind != PT_EOF && !p->failed) {
        if (nargs >= 32) {
            pml_error(p, peek(p, 0)->line, peek(p, 0)->col, "too many constructor arguments");
            return NULL;
        }
        const char *aname = NULL;
        if (peek(p, 0)->kind == PT_IDENT && peek(p, 1)->kind == PT_EQ) {
            aname = advance(p)->text;
            advance(p); /* '=' */
            has_named = true;
        }
        Tmpl *val = parse_tmpl(p);
        if (!val) return NULL;
        args[nargs] = val;
        arg_names[nargs] = aname;
        nargs++;
        if (peek(p, 0)->kind == PT_COMMA) {
            advance(p);
        } else {
            break;
        }
    }
    if (!expect_tok(p, PT_RPAREN, "')'")) return NULL;

    if (nk == NODE_SUGAR) {
        t->nkids = nargs;
        if (nargs > 0) {
            t->kids = (Tmpl **)boot_arena_alloc(&p->spec->arena, sizeof(Tmpl *) * nargs, _Alignof(Tmpl *));
            memcpy(t->kids, args, sizeof(Tmpl *) * nargs);
        }
        return t;
    }

    uint32_t nslots = node_min_slots(nk);
    if (nargs > nslots && !has_named) nslots = nargs;
    t->nkids = nslots;
    if (nslots > 0) {
        t->kids = (Tmpl **)boot_arena_alloc(&p->spec->arena, sizeof(Tmpl *) * nslots, _Alignof(Tmpl *));
    }
    uint32_t pos_idx = 0;
    for (uint32_t i = 0; i < nargs; i++) {
        if (arg_names[i]) {
            int32_t slot = node_slot_index(nk, arg_names[i]);
            if (slot < 0) {
                pml_error(p, peek(p, 0)->line, peek(p, 0)->col,
                          "unknown named field '%s' for %s", arg_names[i], node_kind_name(nk));
                return NULL;
            }
            t->kids[(uint32_t)slot] = args[i];
        } else {
            if (pos_idx < nslots) {
                t->kids[pos_idx++] = args[i];
            }
        }
    }
    return t;
}

static Tmpl *parse_tmpl_atom(PmlParser *p) {
    const PmlTok *tok = peek(p, 0);
    if (tok->kind == PT_LPAREN) {
        advance(p);
        Tmpl *inner = parse_tmpl(p);
        if (!inner) return NULL;
        if (!expect_tok(p, PT_RPAREN, "')'")) return NULL;
        return inner;
    }
    if (tok->kind == PT_LBRACK) {
        advance(p);
        Tmpl *items[256];
        uint32_t n = 0;
        while (peek(p, 0)->kind != PT_RBRACK && peek(p, 0)->kind != PT_EOF && !p->failed) {
            if (n >= 256) {
                pml_error(p, peek(p, 0)->line, peek(p, 0)->col, "template list too long");
                return NULL;
            }
            if (peek(p, 0)->kind == PT_DOTDOT) {
                advance(p);
                Tmpl *inner = parse_tmpl(p);
                if (!inner) return NULL;
                Tmpl *sp = tmpl_new(&p->spec->arena, TMPL_SPLICE);
                sp->nkids = 1;
                sp->kids = (Tmpl **)boot_arena_alloc(&p->spec->arena, sizeof(Tmpl *), _Alignof(Tmpl *));
                sp->kids[0] = inner;
                items[n++] = sp;
            } else {
                Tmpl *el = parse_tmpl(p);
                if (!el) return NULL;
                items[n++] = el;
            }
            if (peek(p, 0)->kind == PT_COMMA) {
                advance(p);
            } else {
                break;
            }
        }
        if (!expect_tok(p, PT_RBRACK, "']'")) return NULL;
        Tmpl *lt = tmpl_new(&p->spec->arena, TMPL_LIST);
        lt->nkids = n;
        if (n > 0) {
            lt->kids = (Tmpl **)boot_arena_alloc(&p->spec->arena, sizeof(Tmpl *) * n, _Alignof(Tmpl *));
            memcpy(lt->kids, items, sizeof(Tmpl *) * n);
        }
        return lt;
    }

    if (tok->kind == PT_AT_IDENT) {
        advance(p);
        return parse_tmpl_ctor_args(p, NODE_SUGAR, tok->text);
    }

    if (tok->kind == PT_DOLLAR_IDENT) {
        advance(p);
        Tmpl *t = tmpl_new(&p->spec->arena, TMPL_GENSYM);
        t->name = tok->text;
        return t;
    }

    if (tok->kind == PT_STR) {
        advance(p);
        Tmpl *t = tmpl_new(&p->spec->arena, TMPL_STR);
        t->name = tok->text;
        return t;
    }

    if (tok->kind == PT_INT) {
        advance(p);
        Tmpl *t = tmpl_new(&p->spec->arena, TMPL_INT);
        t->ival = tok->ival;
        return t;
    }

    if (tok->kind == PT_FLOAT) {
        advance(p);
        Tmpl *t = tmpl_new(&p->spec->arena, TMPL_FLOAT);
        t->fval = tok->fval;
        return t;
    }

    if (tok->kind == PT_IDENT) {
        advance(p);
        if (strcmp(tok->text, "true") == 0) {
            Tmpl *t = tmpl_new(&p->spec->arena, TMPL_BOOL);
            t->ival = 1;
            return t;
        }
        if (strcmp(tok->text, "false") == 0) {
            Tmpl *t = tmpl_new(&p->spec->arena, TMPL_BOOL);
            t->ival = 0;
            return t;
        }
        if (strcmp(tok->text, "concat") == 0 && peek(p, 0)->kind == PT_LPAREN) {
            advance(p); /* '(' */
            Tmpl *args[32];
            uint32_t nargs = 0;
            while (peek(p, 0)->kind != PT_RPAREN && peek(p, 0)->kind != PT_EOF && !p->failed) {
                if (nargs >= 32) {
                    pml_error(p, peek(p, 0)->line, peek(p, 0)->col, "too many concat arguments");
                    return NULL;
                }
                Tmpl *arg = parse_tmpl(p);
                if (!arg) return NULL;
                args[nargs++] = arg;
                if (peek(p, 0)->kind == PT_COMMA) advance(p);
                else break;
            }
            if (!expect_tok(p, PT_RPAREN, "')'")) return NULL;
            Tmpl *ct = tmpl_new(&p->spec->arena, TMPL_CONCAT);
            ct->nkids = nargs;
            if (nargs > 0) {
                ct->kids = (Tmpl **)boot_arena_alloc(&p->spec->arena, sizeof(Tmpl *) * nargs, _Alignof(Tmpl *));
                memcpy(ct->kids, args, sizeof(Tmpl *) * nargs);
            }
            return ct;
        }
        NodeKind nk;
        if (node_kind_from_name(tok->text, &nk)) {
            return parse_tmpl_ctor_args(p, nk, NULL);
        }
        /* Uppercase bareword -> enum/tag (Signed, Unsigned, Add, C, Internal, Export, Private, ByRef, ...) */
        if (isupper((unsigned char)tok->text[0])) {
            Tmpl *t = tmpl_new(&p->spec->arena, TMPL_TAG);
            t->name = tok->text;
            return t;
        }
        /* Lowercase identifier -> capture variable reference */
        Tmpl *t = tmpl_new(&p->spec->arena, TMPL_VAR);
        t->name = tok->text;
        return t;
    }

    pml_error(p, tok->line, tok->col, "unexpected token '%s' in template", tok->text ? tok->text : "<eof>");
    return NULL;
}

static Tmpl *parse_tmpl(PmlParser *p) {
    Tmpl *lhs = parse_tmpl_atom(p);
    if (!lhs) return NULL;
    while (peek(p, 0)->kind == PT_QMARKQMARK && !p->failed) {
        advance(p);
        Tmpl *rhs = parse_tmpl_atom(p);
        if (!rhs) return NULL;
        Tmpl *c = tmpl_new(&p->spec->arena, TMPL_COALESCE);
        c->nkids = 2;
        c->kids = (Tmpl **)boot_arena_alloc(&p->spec->arena, sizeof(Tmpl *) * 2, _Alignof(Tmpl *));
        c->kids[0] = lhs;
        c->kids[1] = rhs;
        lhs = c;
    }
    return lhs;
}

/* ========================================================================= */
/* PEG Expression Parser                                                     */
/* ========================================================================= */

static PegExpr *peg_new(BootArena *a, PegKind k) {
    PegExpr *e = (PegExpr *)boot_arena_alloc(a, sizeof(PegExpr), _Alignof(PegExpr));
    e->kind = k;
    e->rule_id = -1;
    return e;
}

static PegExpr *parse_peg_choice(PmlParser *p, bool in_parens);

static bool is_builtin_rule(const char *name, BuiltinTokKind *out) {
    if (strcmp(name, "ident") == 0) { *out = BTOK_IDENT; return true; }
    if (strcmp(name, "word") == 0) { *out = BTOK_WORD; return true; }
    if (strcmp(name, "int_lit") == 0) { *out = BTOK_INT_LIT; return true; }
    if (strcmp(name, "float_lit") == 0) { *out = BTOK_FLOAT_LIT; return true; }
    if (strcmp(name, "string_lit") == 0) { *out = BTOK_STRING_LIT; return true; }
    if (strcmp(name, "char_lit") == 0) { *out = BTOK_CHAR_LIT; return true; }
    if (strcmp(name, "type_keyword") == 0) { *out = BTOK_TYPE_KEYWORD; return true; }
    if (strcmp(name, "type_name") == 0) { *out = BTOK_TYPE_NAME; return true; }
    if (strcmp(name, "INDENT") == 0) { *out = BTOK_INDENT; return true; }
    if (strcmp(name, "DEDENT") == 0) { *out = BTOK_DEDENT; return true; }
    if (strcmp(name, "NEWLINE") == 0) { *out = BTOK_NEWLINE; return true; }
    if (strcmp(name, "EOF") == 0) { *out = BTOK_EOF; return true; }
    return false;
}

static PegExpr *parse_peg_atom(PmlParser *p) {
    const PmlTok *tok = peek(p, 0);

    if (tok->kind == PT_AMP || tok->kind == PT_BANG) {
        PmlTokKind pk = tok->kind;
        advance(p);
        PegExpr *sub = parse_peg_atom(p);
        if (!sub) return NULL;
        PegExpr *e = peg_new(&p->spec->arena, pk == PT_AMP ? PEG_AND : PEG_NOT);
        e->nitems = 1;
        e->items = (PegExpr **)boot_arena_alloc(&p->spec->arena, sizeof(PegExpr *), _Alignof(PegExpr *));
        e->items[0] = sub;
        return e;
    }

    const char *bind = NULL;
    if (tok->kind == PT_IDENT && peek(p, 1)->kind == PT_COLON) {
        bind = advance(p)->text;
        advance(p); /* ':' */
        tok = peek(p, 0);
    }

    PegExpr *base = NULL;
    if (tok->kind == PT_STR) {
        advance(p);
        register_symbol(p, tok->text);
        base = peg_new(&p->spec->arena, PEG_LIT);
        base->text = tok->text;
    } else if (tok->kind == PT_IDENT) {
        advance(p);
        BuiltinTokKind bt;
        if (is_builtin_rule(tok->text, &bt)) {
            base = peg_new(&p->spec->arena, PEG_BUILTIN);
            base->btok = bt;
            base->text = tok->text;
        } else {
            base = peg_new(&p->spec->arena, PEG_RULE);
            base->text = tok->text;
            if (peek(p, 0)->kind == PT_AT_INT) {
                base->min_prec = (int32_t)advance(p)->ival;
            }
        }
    } else if (tok->kind == PT_LPAREN) {
        advance(p);
        PegExpr *inner = parse_peg_choice(p, true);
        if (!inner) return NULL;
        /* Check for (inner sep <delim> [trailing]) or (inner sep+ <delim> [trailing]) */
        if (is_ident(peek(p, 0), "sep") || is_ident(peek(p, 0), "sep_plus")) {
            bool plus = is_ident(peek(p, 0), "sep_plus");
            advance(p);
            if (!plus && peek(p, 0)->kind == PT_PLUS) {
                plus = true;
                advance(p);
            }
            const PmlTok *dt = peek(p, 0);
            PegExpr *sep_e = NULL;
            const char *sep_txt = NULL;
            if (dt->kind == PT_STR) {
                advance(p);
                register_symbol(p, dt->text);
                sep_txt = dt->text;
                sep_e = peg_new(&p->spec->arena, PEG_LIT);
                sep_e->text = dt->text;
            } else {
                sep_e = parse_peg_atom(p);
                if (!sep_e) return NULL;
            }
            bool trail = false;
            if (is_ident(peek(p, 0), "trailing")) {
                trail = true;
                advance(p);
            }
            if (!expect_tok(p, PT_RPAREN, "')'")) return NULL;
            base = peg_new(&p->spec->arena, plus ? PEG_SEP_PLUS : PEG_SEP);
            base->text = sep_txt;
            base->sep_expr = sep_e;
            base->allow_trailing_sep = trail;
            base->nitems = 1;
            base->items = (PegExpr **)boot_arena_alloc(&p->spec->arena, sizeof(PegExpr *), _Alignof(PegExpr *));
            base->items[0] = inner;
        } else {
            if (!expect_tok(p, PT_RPAREN, "')'")) return NULL;
            base = inner;
        }
    } else {
        pml_error(p, tok->line, tok->col, "unexpected token '%s' in PEG expression", tok->text ? tok->text : "<eof>");
        return NULL;
    }

    /* Postfix quantifiers: ?, *, + */
    while (peek(p, 0)->kind == PT_QMARK || peek(p, 0)->kind == PT_STAR || peek(p, 0)->kind == PT_PLUS) {
        PmlTokKind qk = advance(p)->kind;
        PegKind pk = (qk == PT_QMARK) ? PEG_OPT : (qk == PT_STAR) ? PEG_STAR : PEG_PLUS;
        PegExpr *wrap = peg_new(&p->spec->arena, pk);
        wrap->nitems = 1;
        wrap->items = (PegExpr **)boot_arena_alloc(&p->spec->arena, sizeof(PegExpr *), _Alignof(PegExpr *));
        wrap->items[0] = base;
        base = wrap;
    }

    if (bind) base->bind_name = bind;
    return base;
}

static bool can_start_peg_atom(const PmlParser *p, bool in_parens) {
    const PmlTok *t = peek(p, 0);
    if (t->kind == PT_ARROW || t->kind == PT_PIPE || t->kind == PT_EOF) return false;
    if (in_parens && (t->kind == PT_RPAREN || is_ident(t, "sep") || is_ident(t, "sep_plus"))) {
        return false;
    }
    return t->kind == PT_STR || t->kind == PT_IDENT || t->kind == PT_LPAREN ||
           t->kind == PT_AMP || t->kind == PT_BANG;
}

static PegExpr *parse_peg_seq(PmlParser *p, bool in_parens) {
    PegExpr *items[64];
    uint32_t n = 0;
    while (can_start_peg_atom(p, in_parens) && !p->failed) {
        if (n >= 64) {
            pml_error(p, peek(p, 0)->line, peek(p, 0)->col, "PEG sequence too long");
            return NULL;
        }
        PegExpr *a = parse_peg_atom(p);
        if (!a) return NULL;
        items[n++] = a;
    }
    if (n == 0) {
        PegExpr *empty = peg_new(&p->spec->arena, PEG_SEQ);
        return empty;
    }
    if (n == 1) return items[0];
    PegExpr *seq = peg_new(&p->spec->arena, PEG_SEQ);
    seq->nitems = n;
    seq->items = (PegExpr **)boot_arena_alloc(&p->spec->arena, sizeof(PegExpr *) * n, _Alignof(PegExpr *));
    memcpy(seq->items, items, sizeof(PegExpr *) * n);
    return seq;
}

static PegExpr *parse_peg_choice(PmlParser *p, bool in_parens) {
    PegExpr *alts[32];
    uint32_t n = 0;
    PegExpr *first = parse_peg_seq(p, in_parens);
    if (!first) return NULL;
    alts[n++] = first;
    while (in_parens && peek(p, 0)->kind == PT_PIPE && !p->failed) {
        advance(p);
        if (n >= 32) {
            pml_error(p, peek(p, 0)->line, peek(p, 0)->col, "too many inline choices");
            return NULL;
        }
        PegExpr *next = parse_peg_seq(p, in_parens);
        if (!next) return NULL;
        alts[n++] = next;
    }
    if (n == 1) return alts[0];
    PegExpr *ch = peg_new(&p->spec->arena, PEG_CHOICE);
    ch->nitems = n;
    ch->items = (PegExpr **)boot_arena_alloc(&p->spec->arena, sizeof(PegExpr *) * n, _Alignof(PegExpr *));
    memcpy(ch->items, alts, sizeof(PegExpr *) * n);
    return ch;
}

/* ========================================================================= */
/* Rewrite Pattern & Type-Shape Guard Parser                                 */
/* ========================================================================= */

static Pat *pat_new(BootArena *a, PatKind k) {
    Pat *pt = (Pat *)boot_arena_alloc(a, sizeof(Pat), _Alignof(Pat));
    pt->kind = k;
    return pt;
}

static Pat *parse_pat(PmlParser *p);

static Pat *parse_pat_ctor(PmlParser *p, NodeKind nk, const char *sugar_tag) {
    Pat *pt = pat_new(&p->spec->arena, PAT_NODE);
    pt->node_kind = nk;
    pt->name = sugar_tag;

    if (peek(p, 0)->kind != PT_LPAREN) {
        if (nk != NODE_SUGAR) {
            uint32_t nslots = node_min_slots(nk);
            pt->nkids = nslots;
            if (nslots > 0) {
                pt->kids = (Pat **)boot_arena_alloc(&p->spec->arena, sizeof(Pat *) * nslots, _Alignof(Pat *));
                for (uint32_t i = 0; i < nslots; i++) pt->kids[i] = pat_new(&p->spec->arena, PAT_WILD);
            }
        }
        return pt;
    }
    advance(p); /* '(' */

    Pat *args[32];
    const char *arg_names[32];
    uint32_t nargs = 0;
    bool has_named = false;
    while (peek(p, 0)->kind != PT_RPAREN && peek(p, 0)->kind != PT_EOF && !p->failed) {
        if (nargs >= 32) {
            pml_error(p, peek(p, 0)->line, peek(p, 0)->col, "too many pattern arguments");
            return NULL;
        }
        const char *aname = NULL;
        if (peek(p, 0)->kind == PT_IDENT && peek(p, 1)->kind == PT_EQ) {
            aname = advance(p)->text;
            advance(p);
            has_named = true;
        }
        Pat *sub = parse_pat(p);
        if (!sub) return NULL;
        args[nargs] = sub;
        arg_names[nargs] = aname;
        nargs++;
        if (peek(p, 0)->kind == PT_COMMA) advance(p);
        else break;
    }
    if (!expect_tok(p, PT_RPAREN, "')'")) return NULL;

    if (nk == NODE_SUGAR) {
        pt->nkids = nargs;
        if (nargs > 0) {
            pt->kids = (Pat **)boot_arena_alloc(&p->spec->arena, sizeof(Pat *) * nargs, _Alignof(Pat *));
            memcpy(pt->kids, args, sizeof(Pat *) * nargs);
        }
        return pt;
    }

    uint32_t nslots = node_min_slots(nk);
    if (nargs > nslots && !has_named) nslots = nargs;
    pt->nkids = nslots;
    if (nslots > 0) {
        pt->kids = (Pat **)boot_arena_alloc(&p->spec->arena, sizeof(Pat *) * nslots, _Alignof(Pat *));
        for (uint32_t i = 0; i < nslots; i++) pt->kids[i] = pat_new(&p->spec->arena, PAT_WILD);
    }
    uint32_t pos_idx = 0;
    for (uint32_t i = 0; i < nargs; i++) {
        if (arg_names[i]) {
            int32_t slot = node_slot_index(nk, arg_names[i]);
            if (slot < 0) {
                pml_error(p, peek(p, 0)->line, peek(p, 0)->col,
                          "unknown pattern field '%s' for %s", arg_names[i], node_kind_name(nk));
                return NULL;
            }
            pt->kids[(uint32_t)slot] = args[i];
        } else if (pos_idx < nslots) {
            pt->kids[pos_idx++] = args[i];
        }
    }
    return pt;
}

static Pat *parse_pat(PmlParser *p) {
    const PmlTok *tok = peek(p, 0);

    if (tok->kind == PT_LBRACK) {
        advance(p);
        Pat *items[64];
        uint32_t n = 0;
        const char *rest_var = NULL;
        uint32_t rest_pos = 0;
        bool has_rest = false;
        while (peek(p, 0)->kind != PT_RBRACK && peek(p, 0)->kind != PT_EOF && !p->failed) {
            if (peek(p, 0)->kind == PT_DOTDOT) {
                if (has_rest) {
                    pml_error(p, peek(p, 0)->line, peek(p, 0)->col,
                              "at most one '..' rest pattern allowed in list pattern");
                    return NULL;
                }
                advance(p);
                const PmlTok *rv = peek(p, 0);
                if (rv->kind != PT_IDENT) {
                    pml_error(p, rv->line, rv->col, "expected variable or '_' after '..' in list pattern");
                    return NULL;
                }
                advance(p);
                has_rest = true;
                rest_pos = n;
                rest_var = (strcmp(rv->text, "_") == 0) ? NULL : rv->text;
            } else {
                if (n >= 64) {
                    pml_error(p, peek(p, 0)->line, peek(p, 0)->col, "list pattern too long");
                    return NULL;
                }
                Pat *el = parse_pat(p);
                if (!el) return NULL;
                items[n++] = el;
            }
            if (peek(p, 0)->kind == PT_COMMA) advance(p);
            else break;
        }
        if (!expect_tok(p, PT_RBRACK, "']'")) return NULL;
        Pat *lp = pat_new(&p->spec->arena, PAT_LIST);
        lp->nkids = n;
        if (n > 0) {
            lp->kids = (Pat **)boot_arena_alloc(&p->spec->arena, sizeof(Pat *) * n, _Alignof(Pat *));
            memcpy(lp->kids, items, sizeof(Pat *) * n);
        }
        lp->has_rest = has_rest;
        lp->rest_var = rest_var;
        lp->rest_pos = rest_pos;
        return lp;
    }

    if (tok->kind == PT_AT_IDENT) {
        advance(p);
        return parse_pat_ctor(p, NODE_SUGAR, tok->text);
    }

    if (tok->kind == PT_STR) {
        advance(p);
        Pat *pt = pat_new(&p->spec->arena, PAT_STR);
        pt->name = tok->text;
        return pt;
    }

    if (tok->kind == PT_INT) {
        advance(p);
        Pat *pt = pat_new(&p->spec->arena, PAT_INT);
        pt->ival = tok->ival;
        return pt;
    }

    if (tok->kind == PT_IDENT) {
        advance(p);
        if (strcmp(tok->text, "_") == 0) {
            return pat_new(&p->spec->arena, PAT_WILD);
        }
        if (strcmp(tok->text, "true") == 0 || strcmp(tok->text, "false") == 0) {
            Pat *pt = pat_new(&p->spec->arena, PAT_BOOL);
            pt->ival = (strcmp(tok->text, "true") == 0) ? 1 : 0;
            return pt;
        }
        NodeKind nk;
        if (node_kind_from_name(tok->text, &nk)) {
            return parse_pat_ctor(p, nk, NULL);
        }
        if (isupper((unsigned char)tok->text[0])) {
            Pat *pt = pat_new(&p->spec->arena, PAT_TAG);
            pt->name = tok->text;
            return pt;
        }
        Pat *pt = pat_new(&p->spec->arena, PAT_VAR);
        pt->name = tok->text;
        return pt;
    }

    pml_error(p, tok->line, tok->col, "unexpected token '%s' in rewrite pattern", tok->text ? tok->text : "<eof>");
    return NULL;
}

static TypePat *parse_type_pat(PmlParser *p);

static TypePat *parse_type_pat_atom(PmlParser *p) {
    const PmlTok *tok = peek(p, 0);
    if (tok->kind == PT_BANG) {
        advance(p);
        TypePat *sub = parse_type_pat_atom(p);
        if (!sub) return NULL;
        TypePat *tp = (TypePat *)boot_arena_alloc(&p->spec->arena, sizeof(TypePat), _Alignof(TypePat));
        tp->kind = TPAT_NOT;
        tp->inner = sub;
        return tp;
    }
    if (tok->kind == PT_LPAREN) {
        advance(p);
        TypePat *sub = parse_type_pat(p);
        if (!sub) return NULL;
        if (!expect_tok(p, PT_RPAREN, "')'")) return NULL;
        return sub;
    }
    if (tok->kind != PT_IDENT) {
        pml_error(p, tok->line, tok->col, "expected type pattern");
        return NULL;
    }
    advance(p);
    TypePat *tp = (TypePat *)boot_arena_alloc(&p->spec->arena, sizeof(TypePat), _Alignof(TypePat));
    if (strcmp(tok->text, "_") == 0) {
        tp->kind = TPAT_ANY;
    } else if (strcmp(tok->text, "Void") == 0) {
        tp->kind = TPAT_VOID;
    } else if (strcmp(tok->text, "Bool") == 0) {
        tp->kind = TPAT_BOOL;
    } else if (strcmp(tok->text, "Int") == 0) {
        tp->kind = TPAT_INT;
        if (peek(p, 0)->kind == PT_LPAREN) {
            advance(p);
            const PmlTok *b = peek(p, 0);
            if (b->kind == PT_INT) {
                tp->match_bits = (int32_t)advance(p)->ival;
            } else if (is_ident(b, "_")) {
                advance(p);
            }
            if (peek(p, 0)->kind == PT_COMMA) {
                advance(p);
                const PmlTok *sg = peek(p, 0);
                if (is_ident(sg, "Signed")) { tp->match_sign = 1; advance(p); }
                else if (is_ident(sg, "Unsigned")) { tp->match_sign = -1; advance(p); }
                else if (is_ident(sg, "_")) { advance(p); }
            }
            if (!expect_tok(p, PT_RPAREN, "')'")) return NULL;
        }
    } else if (strcmp(tok->text, "Float") == 0) {
        tp->kind = TPAT_FLOAT;
        if (peek(p, 0)->kind == PT_LPAREN) {
            advance(p);
            const PmlTok *b = peek(p, 0);
            if (b->kind == PT_INT) {
                tp->match_bits = (int32_t)advance(p)->ival;
            } else if (is_ident(b, "_")) {
                advance(p);
            }
            if (!expect_tok(p, PT_RPAREN, "')'")) return NULL;
        }
    } else if (strcmp(tok->text, "String") == 0) {
        tp->kind = TPAT_STRING;
    } else if (strcmp(tok->text, "FuncTy") == 0) {
        tp->kind = TPAT_FUNC;
    } else if (strcmp(tok->text, "Numeric") == 0) {
        tp->kind = TPAT_NUMERIC;
    } else if (strcmp(tok->text, "Aggregate") == 0) {
        tp->kind = TPAT_AGGREGATE;
    } else if (strcmp(tok->text, "Scalar") == 0) {
        tp->kind = TPAT_SCALAR;
    } else if (strcmp(tok->text, "is_type") == 0) {
        tp->kind = TPAT_IS_TYPE;
    } else if (strcmp(tok->text, "is_func") == 0) {
        tp->kind = TPAT_IS_FUNC;
    } else if (strcmp(tok->text, "is_const") == 0) {
        tp->kind = TPAT_IS_CONST;
    } else if (strcmp(tok->text, "is_var") == 0) {
        tp->kind = TPAT_IS_VAR;
    } else if (strcmp(tok->text, "Ptr") == 0) {
        tp->kind = TPAT_PTR;
        if (peek(p, 0)->kind == PT_LPAREN) {
            advance(p);
            tp->inner = parse_type_pat(p);
            if (!expect_tok(p, PT_RPAREN, "')'")) return NULL;
        }
    } else if (strcmp(tok->text, "Slice") == 0) {
        tp->kind = TPAT_SLICE;
        if (peek(p, 0)->kind == PT_LPAREN) {
            advance(p);
            tp->inner = parse_type_pat(p);
            if (!expect_tok(p, PT_RPAREN, "')'")) return NULL;
        }
    } else if (strcmp(tok->text, "Array") == 0) {
        tp->kind = TPAT_ARRAY;
        if (peek(p, 0)->kind == PT_LPAREN) {
            advance(p);
            tp->inner = parse_type_pat(p);
            if (!expect_tok(p, PT_RPAREN, "')'")) return NULL;
        }
    } else if (strcmp(tok->text, "Struct") == 0 || strcmp(tok->text, "Union") == 0 ||
               strcmp(tok->text, "Enum") == 0) {
        tp->kind = (strcmp(tok->text, "Struct") == 0) ? TPAT_STRUCT :
                   (strcmp(tok->text, "Union") == 0) ? TPAT_UNION : TPAT_ENUM;
        if (peek(p, 0)->kind == PT_LPAREN) {
            advance(p);
            const PmlTok *arg = peek(p, 0);
            if (arg->kind == PT_STR) {
                tp->exact_name = advance(p)->text;
            } else if (arg->kind == PT_IDENT) {
                const char *vn = advance(p)->text;
                if (strcmp(vn, "_") != 0) tp->bind_name = vn;
            }
            if (!expect_tok(p, PT_RPAREN, "')'")) return NULL;
        }
    } else {
        tp->kind = TPAT_VAR;
        tp->bind_name = tok->text;
    }
    return tp;
}

static TypePat *parse_type_pat(PmlParser *p) {
    TypePat *lhs = parse_type_pat_atom(p);
    if (!lhs) return NULL;
    while (peek(p, 0)->kind == PT_PIPE && !p->failed) {
        advance(p);
        TypePat *rhs = parse_type_pat_atom(p);
        if (!rhs) return NULL;
        TypePat *orp = (TypePat *)boot_arena_alloc(&p->spec->arena, sizeof(TypePat), _Alignof(TypePat));
        orp->kind = TPAT_OR;
        orp->lhs = lhs;
        orp->rhs = rhs;
        lhs = orp;
    }
    return lhs;
}

/* ========================================================================= */
/* Section Parsers                                                           */
/* ========================================================================= */

static bool parse_policy_section(PmlParser *p) {
    Policy *pol = &p->spec->policy;
    while (peek(p, 0)->kind == PT_IDENT && !is_section_start(p) && !p->failed) {
        const PmlTok *key = advance(p);
        if (!expect_tok(p, PT_EQ, "'='")) return false;
        const PmlTok *val = advance(p);
        if (strcmp(key->text, "case_sensitive") == 0) {
            pol->case_sensitive = is_ident(val, "true");
        } else if (strcmp(key->text, "int_overflow") == 0) {
            if (is_ident(val, "Trap")) pol->int_overflow = OVF_TRAP;
            else if (is_ident(val, "Unsafe")) pol->int_overflow = OVF_UNSAFE;
            else pol->int_overflow = OVF_WRAP;
        } else if (strcmp(key->text, "int_div") == 0) {
            if (is_ident(val, "Wrap")) pol->int_div = OVF_WRAP;
            else if (is_ident(val, "Unsafe")) pol->int_div = OVF_UNSAFE;
            else pol->int_div = OVF_TRAP;
        } else if (strcmp(key->text, "shift_oob") == 0) {
            if (is_ident(val, "Trap")) pol->shift_oob = SHIFT_TRAP;
            else if (is_ident(val, "Unsafe")) pol->shift_oob = SHIFT_UNSAFE;
            else pol->shift_oob = SHIFT_MASK;
        } else if (strcmp(key->text, "default_cc") == 0) {
            pol->default_cc = is_ident(val, "C") ? CC_C : CC_INTERNAL;
        } else if (strcmp(key->text, "aggregate_pass") == 0) {
            pol->aggregate_pass = is_ident(val, "ByRef") ? AGG_BY_REF : AGG_BY_VALUE;
        } else if (strcmp(key->text, "string_repr") == 0) {
            if (is_ident(val, "Slice")) pol->string_repr = STR_SLICE;
            else if (is_ident(val, "Pascal")) pol->string_repr = STR_PASCAL;
            else if (is_ident(val, "Blaise")) pol->string_repr = STR_BLAISE;
            else pol->string_repr = STR_CSTR;
        } else if (strcmp(key->text, "array_base") == 0) {
            pol->array_base = is_ident(val, "Explicit") ? ARR_BASE_EXPLICIT : ARR_BASE_ZERO;
        } else if (strcmp(key->text, "implicit_widen") == 0) {
            pol->implicit_widen = is_ident(val, "true");
        } else if (strcmp(key->text, "auto_deref_field") == 0) {
            pol->auto_deref_field = is_ident(val, "true");
        } else if (strcmp(key->text, "logical_ops") == 0) {
            if (is_ident(val, "Truthy")) pol->logical_ops = LOG_TRUTHY;
            else pol->logical_ops = LOG_STRICT_BOOL;
        } else if (strcmp(key->text, "implicit_zero_arg_call") == 0) {
            pol->implicit_zero_arg_call = is_ident(val, "true");
        } else if (strcmp(key->text, "array_decay") == 0) {
            pol->array_decay = is_ident(val, "true");
        } else if (strcmp(key->text, "switch_break") == 0) {
            pol->switch_break = is_ident(val, "true");
        } else if (strcmp(key->text, "legacy_pascal_builtins") == 0) {
            pol->legacy_pascal_builtins = is_ident(val, "true");
        } else if (strcmp(key->text, "struct_tags_are_types") == 0) {
            pol->struct_tags_are_types = is_ident(val, "true");
        } else {
            pml_error(p, key->line, key->col, "unknown policy key '%s'", key->text);
            return false;
        }
    }
    return !p->failed;
}

static bool parse_lexer_section(PmlParser *p) {
    LexerSpec *lx = &p->spec->lexer;
    uint32_t kw_cap = 128;
    const char **kws = (const char **)malloc(sizeof(const char *) * kw_cap);
    if (!kws) abort();
    uint32_t nkws = 0;

    while (peek(p, 0)->kind == PT_IDENT && !is_section_start(p) && !p->failed) {
        const PmlTok *key = advance(p);
        if (strcmp(key->text, "token") == 0) {
            const PmlTok *tname = peek(p, 0);
            if (tname->kind != PT_IDENT) {
                pml_error(p, tname->line, tname->col, "expected custom token name after 'token'");
                free(kws);
                return false;
            }
            advance(p);
            if (!expect_tok(p, PT_EQ, "'='")) { free(kws); return false; }
            const PmlTok *re = peek(p, 0);
            if (re->kind != PT_REGEX) {
                pml_error(p, re->line, re->col, "expected /regex/ for custom token '%s'", tname->text);
                free(kws);
                return false;
            }
            advance(p);
            if (lx->n_custom_tokens >= 32) {
                pml_error(p, tname->line, tname->col, "too many custom tokens (max 32)");
                free(kws);
                return false;
            }
            lx->custom_tokens[lx->n_custom_tokens].name = tname->text;
            lx->custom_tokens[lx->n_custom_tokens].regex = re->text;
            lx->n_custom_tokens++;
            continue;
        }
        if (!expect_tok(p, PT_EQ, "'='")) { free(kws); return false; }
        if (strcmp(key->text, "layout") == 0) {
            const PmlTok *v = advance(p);
            if (is_ident(v, "Indented")) lx->layout = LAYOUT_INDENTED;
            else if (is_ident(v, "Newlines")) lx->layout = LAYOUT_NEWLINES;
            else lx->layout = LAYOUT_FREE;
        } else if (strcmp(key->text, "preprocess") == 0) {
            const PmlTok *v = advance(p);
            if (is_ident(v, "C")) lx->preprocess = PREPROC_C;
            else if (is_ident(v, "Pascal")) lx->preprocess = PREPROC_PASCAL;
            else lx->preprocess = PREPROC_NONE;
        } else if (strcmp(key->text, "ignore_system_includes") == 0) {
            const PmlTok *v = advance(p);
            lx->ignore_system_includes = is_ident(v, "true");
        } else if (strcmp(key->text, "octal_leading_zero") == 0) {
            const PmlTok *v = advance(p);
            lx->octal_leading_zero = is_ident(v, "true");
        } else if (strcmp(key->text, "concat_adjacent_strings") == 0) {
            const PmlTok *v = advance(p);
            lx->concat_adjacent_strings = is_ident(v, "true");
        } else if (strcmp(key->text, "line_continue") == 0) {
            const PmlTok *v = advance(p);
            if (v->kind != PT_STR) {
                pml_error(p, v->line, v->col, "expected string for line_continue");
                free(kws);
                return false;
            }
            lx->line_continue = v->text;
        } else if (strcmp(key->text, "line_comment") == 0) {
            const PmlTok *v = advance(p);
            if (v->kind != PT_STR) {
                pml_error(p, v->line, v->col, "expected string for line_comment");
                free(kws);
                return false;
            }
            if (lx->n_line_comments < 8) lx->line_comments[lx->n_line_comments++] = v->text;
        } else if (strcmp(key->text, "block_comment") == 0) {
            const PmlTok *op = advance(p);
            if ((op->kind != PT_STR && op->kind != PT_CHAR) || !op->text) {
                pml_error(p, op->line, op->col, "expected string or char delimiter for block_comment open");
                free(kws);
                return false;
            }
            if (!expect_tok(p, PT_DOTDOT, "'..'")) { free(kws); return false; }
            const PmlTok *cl = advance(p);
            if ((cl->kind != PT_STR && cl->kind != PT_CHAR) || !cl->text) {
                pml_error(p, cl->line, cl->col, "expected string or char delimiter for block_comment close");
                free(kws);
                return false;
            }
            bool nested = false;
            if (is_ident(peek(p, 0), "nested")) {
                advance(p);
                nested = true;
            }
            if (lx->n_block_comments < 8) {
                BlockCommentSpec *bc = &lx->block_comments[lx->n_block_comments++];
                bc->open = op->text;
                bc->close = cl->text;
                bc->nested = nested;
            }
        } else if (strcmp(key->text, "ident") == 0) {
            const PmlTok *v = advance(p);
            if ((v->kind != PT_REGEX && v->kind != PT_STR) || !v->text) {
                pml_error(p, v->line, v->col, "expected regex for ident");
                free(kws);
                return false;
            }
            lx->ident_re = v->text;
        } else if (strcmp(key->text, "int_lit") == 0) {
            const PmlTok *v = advance(p);
            if ((v->kind != PT_REGEX && v->kind != PT_STR) || !v->text) {
                pml_error(p, v->line, v->col, "expected regex for int_lit");
                free(kws);
                return false;
            }
            lx->int_re = v->text;
        } else if (strcmp(key->text, "float_lit") == 0) {
            const PmlTok *v = advance(p);
            if ((v->kind != PT_REGEX && v->kind != PT_STR) || !v->text) {
                pml_error(p, v->line, v->col, "expected regex for float_lit");
                free(kws);
                return false;
            }
            lx->float_re = v->text;
        } else if (strcmp(key->text, "string_lit") == 0) {
            const PmlTok *q1 = advance(p);
            if ((q1->kind != PT_STR && q1->kind != PT_CHAR) || !q1->text) {
                pml_error(p, q1->line, q1->col, "expected opening quote for string_lit");
                free(kws);
                return false;
            }
            const PmlTok *esc = advance(p);
            if (esc->kind != PT_IDENT || !esc->text) {
                pml_error(p, esc->line, esc->col, "expected escape mode identifier for string_lit");
                free(kws);
                return false;
            }
            const PmlTok *q2 = advance(p);
            if ((q2->kind != PT_STR && q2->kind != PT_CHAR) || !q2->text) {
                pml_error(p, q2->line, q2->col, "expected closing quote for string_lit");
                free(kws);
                return false;
            }
            char qch = (char)(q1->kind == PT_CHAR ? q1->ival : (unsigned char)q1->text[0]);
            EscapeMode em = ESC_C;
            bool phash = false;
            if (is_ident(esc, "escape_pascal")) {
                em = ESC_PASCAL;
                phash = true;
            } else if (is_ident(esc, "escape_raw")) {
                em = ESC_RAW;
            }
            if (lx->n_string_lits == 0) {
                lx->string_quote = qch;
                lx->string_escape = em;
                lx->string_pascal_hash = phash;
            }
            if (lx->n_string_lits < 8) {
                StringLitSpec *sl = &lx->string_lits[lx->n_string_lits++];
                sl->open = q1->text;
                sl->close = q2->text;
                sl->escape = em;
                sl->pascal_hash = phash;
            }
        } else if (strcmp(key->text, "raw_string_lit") == 0) {
            const PmlTok *op = advance(p);
            if ((op->kind != PT_STR && op->kind != PT_CHAR) || !op->text) {
                pml_error(p, op->line, op->col, "expected opening delimiter for raw_string_lit");
                free(kws);
                return false;
            }
            if (!expect_tok(p, PT_DOTDOT, "'..'")) { free(kws); return false; }
            const PmlTok *cl = advance(p);
            if ((cl->kind != PT_STR && cl->kind != PT_CHAR) || !cl->text) {
                pml_error(p, cl->line, cl->col, "expected closing delimiter for raw_string_lit");
                free(kws);
                return false;
            }
            if (lx->n_string_lits < 8) {
                StringLitSpec *sl = &lx->string_lits[lx->n_string_lits++];
                sl->open = op->text;
                sl->close = cl->text;
                sl->escape = ESC_RAW;
                sl->pascal_hash = false;
            }
        } else if (strcmp(key->text, "char_lit") == 0) {
            const PmlTok *q1 = advance(p);
            if ((q1->kind != PT_STR && q1->kind != PT_CHAR) || !q1->text) {
                pml_error(p, q1->line, q1->col, "expected opening quote for char_lit");
                free(kws);
                return false;
            }
            const PmlTok *esc = advance(p);
            if (esc->kind != PT_IDENT || !esc->text) {
                pml_error(p, esc->line, esc->col, "expected escape mode identifier for char_lit");
                free(kws);
                return false;
            }
            const PmlTok *q2 = advance(p);
            if ((q2->kind != PT_STR && q2->kind != PT_CHAR) || !q2->text) {
                pml_error(p, q2->line, q2->col, "expected closing quote for char_lit");
                free(kws);
                return false;
            }
            (void)q2;
            lx->char_quote = (char)(q1->kind == PT_CHAR ? q1->ival : (unsigned char)q1->text[0]);
            if (is_ident(esc, "escape_pascal")) lx->char_escape = ESC_PASCAL;
            else lx->char_escape = ESC_C;
        } else if (strcmp(key->text, "keywords") == 0) {
            while (peek(p, 0)->kind == PT_STR) {
                const char *kw = advance(p)->text;
                if (!p->spec->policy.case_sensitive) {
                    kw = intern_lower_n(&p->spec->intern, kw, strlen(kw));
                }
                if (nkws >= kw_cap) {
                    kw_cap *= 2;
                    kws = (const char **)realloc(kws, sizeof(const char *) * kw_cap);
                    if (!kws) abort();
                }
                kws[nkws++] = kw;
            }
        } else {
            pml_error(p, key->line, key->col, "unknown lexer key '%s'", key->text);
            free(kws);
            return false;
        }
    }

    if (nkws > 0) {
        uint32_t old_n = lx->n_keywords;
        const char **nkw = (const char **)boot_arena_alloc(
            &p->spec->arena, sizeof(const char *) * (old_n + nkws), _Alignof(const char *));
        if (old_n > 0) memcpy(nkw, lx->keywords, sizeof(const char *) * old_n);
        memcpy(nkw + old_n, kws, sizeof(const char *) * nkws);
        lx->keywords = nkw;
        lx->n_keywords = old_n + nkws;
    }
    free(kws);
    return !p->failed;
}

static bool parse_types_section(PmlParser *p) {
    uint32_t cap = 64;
    TypeMapEntry *entries = (TypeMapEntry *)malloc(sizeof(TypeMapEntry) * cap);
    if (!entries) abort();
    uint32_t n = 0;
    while (peek(p, 0)->kind == PT_PIPE && !p->failed) {
        advance(p);
        const PmlTok *kw = peek(p, 0);
        if (kw->kind != PT_STR) {
            pml_error(p, kw->line, kw->col, "expected type keyword string");
            free(entries);
            return false;
        }
        advance(p);
        if (!expect_tok(p, PT_ARROW, "'->'")) { free(entries); return false; }
        Tmpl *tm = parse_tmpl(p);
        if (!tm) { free(entries); return false; }
        const char *k = kw->text;
        if (!p->spec->policy.case_sensitive) {
            k = intern_lower_n(&p->spec->intern, k, strlen(k));
        }
        if (n >= cap) {
            cap *= 2;
            entries = (TypeMapEntry *)realloc(entries, sizeof(TypeMapEntry) * cap);
            if (!entries) abort();
        }
        entries[n].keyword = k;
        entries[n].tmpl = tm;
        n++;
    }
    uint32_t old_n = p->spec->ntypes;
    TypeMapEntry *nt = (TypeMapEntry *)boot_arena_alloc(
        &p->spec->arena, sizeof(TypeMapEntry) * ((old_n + n) ? (old_n + n) : 1), _Alignof(TypeMapEntry));
    if (old_n > 0) memcpy(nt, p->spec->types, sizeof(TypeMapEntry) * old_n);
    if (n > 0) memcpy(nt + old_n, entries, sizeof(TypeMapEntry) * n);
    p->spec->types = nt;
    p->spec->ntypes = old_n + n;
    free(entries);
    return !p->failed;
}

static bool parse_operators_section(PmlParser *p) {
    const PmlTok *rname = peek(p, 0);
    if (rname->kind != PT_IDENT) {
        pml_error(p, rname->line, rname->col, "expected expression rule name after 'operators'");
        return false;
    }
    advance(p);

    const char *atom_rule = NULL;
    bool explicit_atom = false;
    if (is_ident(peek(p, 0), "atom")) {
        advance(p);
        if (!expect_tok(p, PT_EQ, "'='")) return false;
        const PmlTok *at = peek(p, 0);
        if (at->kind != PT_IDENT || !at->text) {
            pml_error(p, at->line, at->col, "expected atom rule name after 'atom ='");
            return false;
        }
        atom_rule = advance(p)->text;
        explicit_atom = true;
    } else {
        atom_rule = intern_fmt(&p->spec->intern, "%s_atom", rname->text);
    }

    OpArm arms[256];
    uint32_t narms = 0;
    int32_t cur_prec = 0;
    OpAssoc cur_assoc = OP_LEFT;
    bool have_band = false;

    while (peek(p, 0)->kind == PT_PIPE && !p->failed) {
        advance(p);
        /* Check if starting a new precedence band: <int> <assoc> : */
        if (peek(p, 0)->kind == PT_INT && peek(p, 1)->kind == PT_IDENT && peek(p, 2)->kind == PT_COLON) {
            cur_prec = (int32_t)advance(p)->ival;
            const PmlTok *as = advance(p);
            advance(p); /* ':' */
            if (strcmp(as->text, "postfix") == 0) cur_assoc = OP_POSTFIX;
            else if (strcmp(as->text, "prefix") == 0) cur_assoc = OP_PREFIX;
            else if (strcmp(as->text, "left") == 0) cur_assoc = OP_LEFT;
            else if (strcmp(as->text, "right") == 0) cur_assoc = OP_RIGHT;
            else if (strcmp(as->text, "non") == 0) cur_assoc = OP_NON;
            else {
                pml_error(p, as->line, as->col, "unknown operator associativity '%s'", as->text);
                return false;
            }
            have_band = true;
        }
        if (!have_band) {
            pml_error(p, peek(p, 0)->line, peek(p, 0)->col, "expected precedence band '<prec> <assoc> :'");
            return false;
        }
        PegExpr *expr = parse_peg_seq(p, false);
        if (!expr) return false;
        if (!expect_tok(p, PT_ARROW, "'->'")) return false;
        Tmpl *act = parse_tmpl(p);
        if (!act) return false;
        if (narms < 256) {
            arms[narms].prec = cur_prec;
            arms[narms].assoc = cur_assoc;
            arms[narms].expr = expr;
            arms[narms].action = act;
            narms++;
        }
    }

    /* Merge into existing OpTable with same rule_name, or append new one */
    for (uint32_t i = 0; i < p->spec->nops; i++) {
        if (strcmp(p->spec->ops[i].rule_name, rname->text) == 0) {
            OpTable *ex = &p->spec->ops[i];
            if (explicit_atom) ex->atom_rule = atom_rule;
            uint32_t tot = ex->narms + narms;
            OpArm *merged = (OpArm *)boot_arena_alloc(&p->spec->arena, sizeof(OpArm) * (tot ? tot : 1), _Alignof(OpArm));
            if (ex->narms > 0) memcpy(merged, ex->arms, sizeof(OpArm) * ex->narms);
            if (narms > 0) memcpy(merged + ex->narms, arms, sizeof(OpArm) * narms);
            ex->arms = merged;
            ex->narms = tot;
            return !p->failed;
        }
    }
    uint32_t old_n = p->spec->nops;
    OpTable *nt = (OpTable *)boot_arena_alloc(&p->spec->arena, sizeof(OpTable) * (old_n + 1), _Alignof(OpTable));
    if (old_n > 0) memcpy(nt, p->spec->ops, sizeof(OpTable) * old_n);
    nt[old_n].rule_name = rname->text;
    nt[old_n].atom_rule = atom_rule;
    nt[old_n].narms = narms;
    nt[old_n].arms = (OpArm *)boot_arena_alloc(&p->spec->arena, sizeof(OpArm) * (narms ? narms : 1), _Alignof(OpArm));
    if (narms > 0) memcpy(nt[old_n].arms, arms, sizeof(OpArm) * narms);
    p->spec->ops = nt;
    p->spec->nops = old_n + 1;
    return !p->failed;
}

static bool parse_grammar_section(PmlParser *p) {
    if (is_ident(peek(p, 0), "start")) {
        advance(p);
        if (!expect_tok(p, PT_EQ, "'='")) return false;
        const PmlTok *st = peek(p, 0);
        if (st->kind != PT_IDENT) {
            pml_error(p, st->line, st->col, "expected start rule name");
            return false;
        }
        p->spec->start_rule = advance(p)->text;
    }

    uint32_t rcap = 64;
    GrammarRule *rules = (GrammarRule *)malloc(sizeof(GrammarRule) * rcap);
    if (!rules) abort();
    uint32_t nrules = 0;

    while (peek(p, 0)->kind == PT_IDENT && !is_section_start(p) && !p->failed) {
        const PmlTok *rname = advance(p);
        if (!expect_tok(p, PT_EQ, "'='")) { free(rules); return false; }

        uint32_t acap = 32;
        GrammarArm *arms = (GrammarArm *)malloc(sizeof(GrammarArm) * acap);
        if (!arms) abort();
        uint32_t narms = 0;
        if (peek(p, 0)->kind == PT_PIPE) {
            while (peek(p, 0)->kind == PT_PIPE && !p->failed) {
                advance(p);
                PegExpr *ex = parse_peg_seq(p, false);
                if (!ex) { free(arms); free(rules); return false; }
                if (!expect_tok(p, PT_ARROW, "'->'")) { free(arms); free(rules); return false; }
                Tmpl *act = parse_tmpl(p);
                if (!act) { free(arms); free(rules); return false; }
                if (narms >= acap) {
                    acap *= 2;
                    arms = (GrammarArm *)realloc(arms, sizeof(GrammarArm) * acap);
                    if (!arms) abort();
                }
                arms[narms].expr = ex;
                arms[narms].action = act;
                narms++;
            }
        } else {
            PegExpr *ex = parse_peg_seq(p, false);
            if (!ex) { free(arms); free(rules); return false; }
            if (!expect_tok(p, PT_ARROW, "'->'")) { free(arms); free(rules); return false; }
            Tmpl *act = parse_tmpl(p);
            if (!act) { free(arms); free(rules); return false; }
            arms[narms].expr = ex;
            arms[narms].action = act;
            narms++;
        }

        /* Merge if rule with same name already exists in spec or current section */
        GrammarRule *dup = NULL;
        for (uint32_t k = 0; k < p->spec->nrules; k++) {
            if (strcmp(p->spec->rules[k].name, rname->text) == 0) { dup = &p->spec->rules[k]; break; }
        }
        if (!dup) {
            for (uint32_t k = 0; k < nrules; k++) {
                if (strcmp(rules[k].name, rname->text) == 0) { dup = &rules[k]; break; }
            }
        }
        if (dup) {
            uint32_t tot = dup->narms + narms;
            GrammarArm *merged = (GrammarArm *)boot_arena_alloc(&p->spec->arena, sizeof(GrammarArm) * (tot ? tot : 1), _Alignof(GrammarArm));
            if (dup->narms > 0) memcpy(merged, dup->arms, sizeof(GrammarArm) * dup->narms);
            if (narms > 0) memcpy(merged + dup->narms, arms, sizeof(GrammarArm) * narms);
            dup->arms = merged;
            dup->narms = tot;
            free(arms);
            continue;
        }

        if (nrules >= rcap) {
            rcap *= 2;
            rules = (GrammarRule *)realloc(rules, sizeof(GrammarRule) * rcap);
            if (!rules) abort();
        }
        rules[nrules].name = rname->text;
        rules[nrules].narms = narms;
        rules[nrules].arms = (GrammarArm *)boot_arena_alloc(&p->spec->arena, sizeof(GrammarArm) * (narms ? narms : 1), _Alignof(GrammarArm));
        if (narms > 0) memcpy(rules[nrules].arms, arms, sizeof(GrammarArm) * narms);
        free(arms);
        nrules++;
    }

    uint32_t old_n = p->spec->nrules;
    GrammarRule *nr = (GrammarRule *)boot_arena_alloc(&p->spec->arena, sizeof(GrammarRule) * ((old_n + nrules) ? (old_n + nrules) : 1), _Alignof(GrammarRule));
    if (old_n > 0) memcpy(nr, p->spec->rules, sizeof(GrammarRule) * old_n);
    if (nrules > 0) memcpy(nr + old_n, rules, sizeof(GrammarRule) * nrules);
    p->spec->rules = nr;
    p->spec->nrules = old_n + nrules;
    free(rules);
    return !p->failed;
}

static bool parse_rewrite_section(PmlParser *p) {
    uint32_t cap = 64;
    RewriteRule *rules = (RewriteRule *)malloc(sizeof(RewriteRule) * cap);
    if (!rules) abort();
    uint32_t n = 0;
    while (peek(p, 0)->kind == PT_PIPE && !p->failed) {
        advance(p);
        Pat *lhs = parse_pat(p);
        if (!lhs) { free(rules); return false; }
        TypeGuard *guard_head = NULL;
        TypeGuard *guard_tail = NULL;
        if (is_ident(peek(p, 0), "when")) {
            advance(p);
            for (;;) {
                const PmlTok *v = peek(p, 0);
                if (v->kind != PT_IDENT) {
                    pml_error(p, v->line, v->col, "expected variable name after 'when'/'and'");
                    free(rules);
                    return false;
                }
                advance(p);
                TypeGuard *g = (TypeGuard *)boot_arena_alloc(&p->spec->arena, sizeof(TypeGuard), _Alignof(TypeGuard));
                g->var_name = v->text;
                g->next = NULL;
                const PmlTok *op = peek(p, 0);
                if (op->kind == PT_COLON) {
                    advance(p);
                    TypePat *tp = parse_type_pat(p);
                    if (!tp) { free(rules); return false; }
                    g->kind = GUARD_TYPE;
                    g->tpat = tp;
                } else if (op->kind == PT_BANGEQ || op->kind == PT_EQEQ) {
                    g->kind = (op->kind == PT_BANGEQ) ? GUARD_NE : GUARD_EQ;
                    advance(p);
                    Pat *cp = parse_pat(p);
                    if (!cp) { free(rules); return false; }
                    g->cmp_pat = cp;
                } else {
                    pml_error(p, op->line, op->col, "expected ':', '==', or '!=' in 'when' guard");
                    free(rules);
                    return false;
                }
                if (!guard_head) guard_head = g;
                else guard_tail->next = g;
                guard_tail = g;
                if (is_ident(peek(p, 0), "and")) {
                    advance(p);
                    continue;
                }
                break;
            }
        }
        if (!expect_tok(p, PT_ARROW, "'->'")) { free(rules); return false; }
        Tmpl *rhs = parse_tmpl(p);
        if (!rhs) { free(rules); return false; }
        if (n >= cap) {
            cap *= 2;
            rules = (RewriteRule *)realloc(rules, sizeof(RewriteRule) * cap);
            if (!rules) abort();
        }
        rules[n].lhs = lhs;
        rules[n].guard = guard_head;
        rules[n].rhs = rhs;
        n++;
    }

    uint32_t old_n = p->spec->nrewrites;
    RewriteRule *nr = (RewriteRule *)boot_arena_alloc(&p->spec->arena, sizeof(RewriteRule) * ((old_n + n) ? (old_n + n) : 1), _Alignof(RewriteRule));
    if (old_n > 0) memcpy(nr, p->spec->rewrites, sizeof(RewriteRule) * old_n);
    if (n > 0) memcpy(nr + old_n, rules, sizeof(RewriteRule) * n);
    p->spec->rewrites = nr;
    p->spec->nrewrites = old_n + n;
    free(rules);
    return !p->failed;
}

static int cmp_sym_len_desc(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    size_t la = strlen(sa);
    size_t lb = strlen(sb);
    if (la != lb) return (lb > la) ? 1 : -1;
    return strcmp(sa, sb);
}

static void resolve_peg_rule_ids(PmlSpec *spec, PegExpr *e) {
    if (!e) return;
    if (e->kind == PEG_RULE) {
        e->rule_id = -1;
        for (uint32_t i = 0; i < spec->nrules; i++) {
            if (strcmp(spec->rules[i].name, e->text) == 0) {
                e->rule_id = (int32_t)i;
                break;
            }
        }
        if (e->rule_id < 0) {
            bool is_op = false;
            for (uint32_t i = 0; i < spec->nops; i++) {
                if (strcmp(spec->ops[i].rule_name, e->text) == 0) {
                    is_op = true;
                    break;
                }
            }
            if (!is_op) {
                for (uint32_t i = 0; i < spec->lexer.n_custom_tokens; i++) {
                    if (strcmp(spec->lexer.custom_tokens[i].name, e->text) == 0) {
                        e->kind = PEG_CUSTOM_TOK;
                        e->custom_idx = i;
                        break;
                    }
                }
            }
        }
    }
    if (e->sep_expr) resolve_peg_rule_ids(spec, e->sep_expr);
    for (uint32_t i = 0; i < e->nitems; i++) {
        resolve_peg_rule_ids(spec, e->items[i]);
    }
}

char *boot_read_file(const char *path, FILE *err) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(err, "pirboot: cannot open '%s': %s\n", path, strerror(errno));
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) {
        fclose(f);
        fprintf(err, "pirboot: cannot read '%s'\n", path);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) abort();
    size_t nr = fread(buf, 1, (size_t)sz, f);
    buf[nr] = '\0';
    fclose(f);
    return buf;
}

const char *boot_mangle_name(PmlSpec *spec, const Node *n) {
    if (!n) return "";
    if (n->kind == NODE_STR) return n->tag ? n->tag : "";
    if (n->kind == NODE_IDENT && n->nkids > 0 && n->kids[0]) {
        return n->kids[0]->tag ? n->kids[0]->tag : "";
    }
    if (n->kind == NODE_QUAL && n->nkids >= 2 && n->kids[0] && n->kids[1]) {
        const char *p = boot_mangle_name(spec, n->kids[0]);
        const char *m = boot_mangle_name(spec, n->kids[1]);
        size_t plen = strlen(p);
        size_t mlen = strlen(m);
        size_t need = plen + 2 + mlen + 1;
        char stack_buf[256];
        char *buf = (need <= sizeof(stack_buf)) ? stack_buf : (char *)malloc(need);
        if (!buf) abort();
        memcpy(buf, p, plen);
        buf[plen] = '_';
        buf[plen + 1] = '_';
        memcpy(buf + plen + 2, m, mlen);
        buf[plen + 2 + mlen] = '\0';
        const char *res = intern_n(&spec->intern, buf, plen + 2 + mlen);
        if (buf != stack_buf) free(buf);
        return res;
    }
    return "";
}

static bool pml_parse_into_spec(PmlSpec *spec, const char *src, const char *filename,
                                const char ***io_syms, uint32_t *io_nsyms, uint32_t *io_sym_cap,
                                uint32_t include_depth, FILE *err) {
    if (include_depth > 16) {
        fprintf(err, "%s: pml error: include nesting depth exceeded (>16)\n", filename);
        return false;
    }
    PmlParser p;
    memset(&p, 0, sizeof(p));
    p.spec = spec;
    p.src = src;
    p.filename = filename;
    p.err = err;
    p.syms = *io_syms;
    p.nsyms = *io_nsyms;
    p.sym_cap = *io_sym_cap;

    if (!pml_lex_all(&p)) {
        *io_syms = p.syms;
        *io_nsyms = p.nsyms;
        *io_sym_cap = p.sym_cap;
        return false;
    }

    while (peek(&p, 0)->kind != PT_EOF && !p.failed) {
        const PmlTok *sec = advance(&p);
        if (sec->kind != PT_IDENT) {
            pml_error(&p, sec->line, sec->col, "expected section header, got '%s'", sec->text ? sec->text : "?");
            break;
        }
        if (strcmp(sec->text, "language") == 0) {
            const PmlTok *nm = peek(&p, 0);
            if (nm->kind != PT_STR) {
                pml_error(&p, nm->line, nm->col, "expected language name string");
                break;
            }
            spec->language = advance(&p)->text;
        } else if (strcmp(sec->text, "include") == 0) {
            const PmlTok *inc = peek(&p, 0);
            if (inc->kind != PT_STR) {
                pml_error(&p, inc->line, inc->col, "expected file path string after 'include'");
                break;
            }
            const char *rel = advance(&p)->text;
            char resolved[1024];
            const char *slash = strrchr(filename, '/');
            if (rel[0] == '/' || !slash) {
                int wn = snprintf(resolved, sizeof(resolved), "%s", rel);
                if (wn < 0 || (size_t)wn >= sizeof(resolved)) {
                    pml_error(&p, inc->line, inc->col, "include path too long");
                    break;
                }
            } else {
                size_t dlen = (size_t)(slash - filename);
                if (dlen + 1 + strlen(rel) + 1 >= sizeof(resolved)) {
                    pml_error(&p, inc->line, inc->col, "include path too long");
                    break;
                }
                memcpy(resolved, filename, dlen);
                resolved[dlen] = '/';
                strcpy(resolved + dlen + 1, rel);
            }
            char *ibuf = boot_read_file(resolved, err);
            if (!ibuf) {
                p.failed = true;
                break;
            }
            const char *intern_path = intern_s(&spec->intern, resolved);
            bool ok_inc = pml_parse_into_spec(spec, ibuf, intern_path,
                                              &p.syms, &p.nsyms, &p.sym_cap,
                                              include_depth + 1, err);
            free(ibuf);
            if (!ok_inc) {
                p.failed = true;
                break;
            }
        } else if (strcmp(sec->text, "policy") == 0) {
            parse_policy_section(&p);
        } else if (strcmp(sec->text, "lexer") == 0) {
            parse_lexer_section(&p);
        } else if (strcmp(sec->text, "types") == 0) {
            parse_types_section(&p);
        } else if (strcmp(sec->text, "operators") == 0) {
            parse_operators_section(&p);
        } else if (strcmp(sec->text, "grammar") == 0) {
            parse_grammar_section(&p);
        } else if (strcmp(sec->text, "rewrite") == 0) {
            parse_rewrite_section(&p);
        } else {
            pml_error(&p, sec->line, sec->col, "unknown section '%s'", sec->text);
            break;
        }
    }

    free(p.toks);
    *io_syms = p.syms;
    *io_nsyms = p.nsyms;
    *io_sym_cap = p.sym_cap;
    return !p.failed;
}

bool pml_load_string(PmlSpec *spec, const char *src, const char *filename, FILE *err) {
    memset(spec, 0, sizeof(*spec));
    boot_arena_init(&spec->arena, 64 * 1024);
    intern_init(&spec->intern, &spec->arena, 512);

    /* Sensible policy defaults */
    spec->policy.case_sensitive = true;
    spec->policy.int_overflow = OVF_WRAP;
    spec->policy.int_div = OVF_TRAP;
    spec->policy.shift_oob = SHIFT_MASK;
    spec->policy.default_cc = CC_INTERNAL;
    spec->policy.aggregate_pass = AGG_BY_VALUE;
    spec->policy.string_repr = STR_CSTR;
    spec->policy.array_base = ARR_BASE_ZERO;
    spec->policy.implicit_widen = true;
    spec->policy.auto_deref_field = false;
    spec->policy.logical_ops = LOG_STRICT_BOOL;
    spec->policy.implicit_zero_arg_call = true;
    spec->policy.array_decay = false;
    spec->policy.switch_break = false;
    spec->policy.legacy_pascal_builtins = true;
    spec->policy.struct_tags_are_types = true;

    spec->lexer.string_quote = '"';
    spec->lexer.string_escape = ESC_C;

    const char **syms = NULL;
    uint32_t nsyms = 0;
    uint32_t sym_cap = 0;

    bool ok = pml_parse_into_spec(spec, src, filename, &syms, &nsyms, &sym_cap, 0, err);

    if (ok) {
        if (spec->lexer.n_string_lits == 0) {
            spec->lexer.string_lits[0].open = intern_s(&spec->intern, "\"");
            spec->lexer.string_lits[0].close = intern_s(&spec->intern, "\"");
            spec->lexer.string_lits[0].escape = spec->lexer.string_escape;
            spec->lexer.string_lits[0].pascal_hash = spec->lexer.string_pascal_hash;
            spec->lexer.n_string_lits = 1;
        }
        /* Sort string literal specs by open delimiter length descending (so """ matches before ") */
        for (uint32_t i = 0; i < spec->lexer.n_string_lits; i++) {
            for (uint32_t j = i + 1; j < spec->lexer.n_string_lits; j++) {
                if (strlen(spec->lexer.string_lits[j].open) > strlen(spec->lexer.string_lits[i].open)) {
                    StringLitSpec tmp = spec->lexer.string_lits[i];
                    spec->lexer.string_lits[i] = spec->lexer.string_lits[j];
                    spec->lexer.string_lits[j] = tmp;
                }
            }
        }
        /* Sort collected multi-char symbols longest-first for greedy tokenization */
        if (nsyms > 0) {
            qsort(syms, nsyms, sizeof(const char *), cmp_sym_len_desc);
            spec->lexer.symbols = (const char **)boot_arena_alloc(
                &spec->arena, sizeof(const char *) * nsyms, _Alignof(const char *));
            memcpy(spec->lexer.symbols, syms, sizeof(const char *) * nsyms);
            spec->lexer.n_symbols = nsyms;
        }
        /* Pre-resolve PEG rule IDs */
        for (uint32_t i = 0; i < spec->nrules; i++) {
            for (uint32_t j = 0; j < spec->rules[i].narms; j++) {
                resolve_peg_rule_ids(spec, spec->rules[i].arms[j].expr);
            }
        }
        for (uint32_t i = 0; i < spec->nops; i++) {
            for (uint32_t j = 0; j < spec->ops[i].narms; j++) {
                resolve_peg_rule_ids(spec, spec->ops[i].arms[j].expr);
            }
        }
    }

    free(syms);
    return ok;
}

bool pml_load_file(PmlSpec *spec, const char *path, FILE *err) {
    memset(spec, 0, sizeof(*spec));
    char *buf = boot_read_file(path, err);
    if (!buf) return false;
    bool ok = pml_load_string(spec, buf, path, err);
    free(buf);
    return ok;
}

void pml_spec_destroy(PmlSpec *spec) {
    free(spec->intern.buckets);
    spec->intern.buckets = NULL;
    boot_arena_destroy(&spec->arena);
}
