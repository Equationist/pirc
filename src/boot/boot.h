/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * pirboot: Declarative PML (PEG + Pratt + Static Tree Templates + Pattern Rewrite)
 * compiler bootstrapper emitting PIR v1.0.0 HIR.
 */

#ifndef PIRBOOT_H
#define PIRBOOT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* ========================================================================= */
/* Bump Arena & Deterministic String Interner                                */
/* ========================================================================= */

typedef struct BootArenaChunk {
    struct BootArenaChunk *next;
    size_t cap;
    size_t used;
    unsigned char data[1];
} BootArenaChunk;

typedef struct BootArena {
    BootArenaChunk *head;
    size_t default_chunk_size;
} BootArena;

void boot_arena_init(BootArena *a, size_t chunk_size);
void boot_arena_destroy(BootArena *a);
void *boot_arena_alloc(BootArena *a, size_t size, size_t align);
char *boot_arena_strndup(BootArena *a, const char *s, size_t len);

typedef struct InternEntry {
    const char *str;
    uint32_t len;
    uint32_t hash;
    uint32_t id;
} InternEntry;

typedef struct InternTable {
    BootArena *arena;
    InternEntry *buckets;
    uint32_t cap;
    uint32_t count;
} InternTable;

void intern_init(InternTable *t, BootArena *arena, uint32_t init_cap);
const char *intern_n(InternTable *t, const char *s, size_t len);
const char *intern_s(InternTable *t, const char *s);
const char *intern_lower_n(InternTable *t, const char *s, size_t len);
const char *intern_fmt(InternTable *t, const char *fmt, ...);

/* ========================================================================= */
/* Policy & Lexer Specification                                              */
/* ========================================================================= */

typedef enum OverflowPolicy {
    OVF_WRAP = 0,
    OVF_TRAP,
    OVF_UNSAFE
} OverflowPolicy;

typedef enum ShiftPolicy {
    SHIFT_MASK = 0,
    SHIFT_TRAP,
    SHIFT_UNSAFE
} ShiftPolicy;

typedef enum CallConv {
    CC_DEFAULT = 0,
    CC_INTERNAL,
    CC_C
} CallConv;

typedef enum AggPassPolicy {
    AGG_BY_VALUE = 0,
    AGG_BY_REF
} AggPassPolicy;

typedef enum StringRepr {
    STR_CSTR = 0,
    STR_SLICE,
    STR_PASCAL,
    STR_BLAISE
} StringRepr;

typedef enum ArrayBasePolicy {
    ARR_BASE_ZERO = 0,
    ARR_BASE_EXPLICIT
} ArrayBasePolicy;

typedef enum LayoutMode {
    LAYOUT_FREE = 0,
    LAYOUT_INDENTED,
    LAYOUT_NEWLINES
} LayoutMode;

typedef enum EscapeMode {
    ESC_C = 0,
    ESC_PASCAL,
    ESC_RAW
} EscapeMode;

typedef enum LogicalOpsPolicy {
    LOG_STRICT_BOOL = 0,
    LOG_TRUTHY
} LogicalOpsPolicy;

typedef enum PreprocessMode {
    PREPROC_NONE = 0,
    PREPROC_C,
    PREPROC_PASCAL
} PreprocessMode;

typedef struct Policy {
    bool case_sensitive;
    OverflowPolicy int_overflow;
    OverflowPolicy int_div;
    ShiftPolicy shift_oob;
    CallConv default_cc;
    AggPassPolicy aggregate_pass;
    StringRepr string_repr;
    ArrayBasePolicy array_base;
    bool implicit_widen;
    bool auto_deref_field;
    LogicalOpsPolicy logical_ops;
    bool implicit_zero_arg_call;
    bool array_decay;
    bool switch_break;
    bool legacy_pascal_builtins;
    bool struct_tags_are_types;
} Policy;

typedef struct BlockCommentSpec {
    const char *open;
    const char *close;
    bool nested;
} BlockCommentSpec;

typedef struct StringLitSpec {
    const char *open;
    const char *close;
    EscapeMode escape;
    bool pascal_hash;
} StringLitSpec;

typedef struct CustomTokenSpec {
    const char *name;
    const char *regex;
} CustomTokenSpec;

typedef struct LexerSpec {
    LayoutMode layout;
    PreprocessMode preprocess;
    bool ignore_system_includes;
    bool octal_leading_zero;
    bool concat_adjacent_strings;
    const char *line_continue;
    const char *line_comments[8];
    uint32_t n_line_comments;
    BlockCommentSpec block_comments[8];
    uint32_t n_block_comments;
    const char *ident_re;
    const char *int_re;
    const char *float_re;
    EscapeMode string_escape;
    bool string_pascal_hash;
    StringLitSpec string_lits[8];
    uint32_t n_string_lits;
    char char_quote;
    EscapeMode char_escape;
    CustomTokenSpec custom_tokens[32];
    uint32_t n_custom_tokens;
    const char **keywords;
    uint32_t n_keywords;
    const char **symbols; /* Auto-collected multi-char punctuators/operators */
    uint32_t n_symbols;
} LexerSpec;

/* ========================================================================= */
/* Core IL & Unified AST Node (Struct 1 of 5)                                */
/* ========================================================================= */

typedef enum NodeKind {
    /* Meta / Value nodes */
    NODE_NONE = 0,
    NODE_LIST,
    NODE_SUGAR,
    NODE_STR,
    NODE_INT,
    NODE_FLOAT,
    NODE_BOOL,
    NODE_TAG,

    /* Top-level declarations */
    NODE_MODULE,        /* [0]=decls(list) */
    NODE_NAMESPACE,     /* [0]=name(str), [1]=imports(list), [2]=decls(list) */
    NODE_IMPORT_ALIAS,  /* [0]=alias(str), [1]=target(str) */
    NODE_IMPORT_FROM,   /* [0]=target(str), [1]=name(str) */
    NODE_FUNC,          /* [0]=name, [1]=params, [2]=ret, [3]=body, [4]=cc, [5]=linkage */
    NODE_EXTERN,        /* [0]=name, [1]=link, [2]=params, [3]=ret, [4]=cc, [5]=varargs */
    NODE_PARAM,         /* [0]=name, [1]=ty, [2]=mode */
    NODE_TYPE_STRUCT,   /* [0]=name, [1]=fields, [2]=packed, [3]=base(optional) */
    NODE_TYPE_UNION,    /* [0]=name, [1]=fields */
    NODE_TYPE_ALIAS,    /* [0]=name, [1]=ty */
    NODE_TYPE_ENUM,     /* [0]=name, [1]=items, [2]=base(optional), [3]=scoped(optional bool) */
    NODE_ENUM_ITEM,     /* [0]=name, [1]=val */
    NODE_FIELD_DECL,    /* [0]=name, [1]=ty */
    NODE_GLOBAL,        /* [0]=name, [1]=ty, [2]=init, [3]=is_const, [4]=linkage */
    NODE_CONST_DECL,    /* [0]=name, [1]=ty, [2]=val */
    NODE_ASM,           /* [0]=text(str) — module-level PIR asm */

    /* Statements */
    NODE_BLOCK,         /* [0]=stmts(list) */
    NODE_LET,           /* [0]=name, [1]=ty, [2]=init */
    NODE_STATIC_LET,    /* [0]=name, [1]=ty, [2]=init */
    NODE_IF,            /* [0]=cond, [1]=then, [2]=else */
    NODE_WHILE,         /* [0]=cond, [1]=body */
    NODE_LABELED,       /* [0]=label(str), [1]=stmt */
    NODE_LABEL,         /* [0]=name(str) */
    NODE_GOTO,          /* [0]=name(str) */
    NODE_SWITCH,        /* [0]=expr, [1]=arms, [2]=default */
    NODE_CASE_ARM,      /* [0]=pats, [1]=body */
    NODE_CASE_VAL,      /* [0]=expr */
    NODE_CASE_RANGE,    /* [0]=lo, [1]=hi */
    NODE_FALLTHROUGH,
    NODE_ASSIGN,        /* [0]=lhs, [1]=rhs */
    NODE_EXPR_STMT,     /* [0]=expr */
    NODE_RETURN,        /* [0]=expr */
    NODE_BREAK,         /* [0]=label */
    NODE_CONTINUE,      /* [0]=label */
    NODE_DEFER,         /* [0]=stmt */
    NODE_WITH,          /* [0]=expr, [1]=body */
    NODE_TRY,           /* [0]=body, [1]=exn_var(str), [2]=catch_body */
    NODE_THROW,         /* [0]=expr */
    NODE_TRAP,
    NODE_ASSERT,        /* [0]=cond */
    NODE_VOLATILE_STORE,/* [0]=ptr, [1]=val */
    NODE_NOP,

    /* Expressions */
    NODE_BINOP,         /* [0]=op(tag), [1]=lhs, [2]=rhs */
    NODE_UNOP,          /* [0]=op(tag), [1]=rhs */
    NODE_TERNARY,       /* [0]=cond, [1]=then, [2]=else */
    NODE_BLOCK_EXPR,    /* [0]=stmts(list), [1]=result(expr) */
    NODE_LAMBDA,        /* [0]=params, [1]=ret, [2]=body, [3]=cc */
    NODE_CALL,          /* [0]=callee, [1]=args(list) */
    NODE_INTRINSIC,     /* [0]=op(tag), [1]=args(list) */
    NODE_FIELD,         /* [0]=base, [1]=field(str) */
    NODE_TUPLE_GET,     /* [0]=base, [1]=index(int) */
    NODE_INDEX,         /* [0]=base, [1]=idx */
    NODE_SLICE_EXPR,    /* [0]=base, [1]=lo, [2]=hi */
    NODE_DEREF,         /* [0]=expr */
    NODE_VOLATILE_LOAD, /* [0]=ptr */
    NODE_ADDR_OF,       /* [0]=expr */
    NODE_CAST,          /* [0]=ty, [1]=expr */
    NODE_BITCAST,       /* [0]=ty, [1]=expr */
    NODE_SIZEOF,        /* [0]=ty_or_expr */
    NODE_ALIGNOF,       /* [0]=ty_or_expr */
    NODE_OFFSETOF,      /* [0]=ty, [1]=field(str) */
    NODE_ASSIGN_EXPR,   /* [0]=lhs, [1]=rhs */
    NODE_COMPOUND_ASSIGN,/* [0]=op(tag), [1]=lhs, [2]=rhs */
    NODE_STEP_EXPR,     /* [0]=op(tag: PreInc|PostInc|PreDec|PostDec), [1]=lhs */
    NODE_QUAL,          /* [0]=prefix, [1]=name */
    NODE_IDENT,         /* [0]=name */
    NODE_LIT_INT,       /* [0]=val */
    NODE_LIT_FLOAT,     /* [0]=val */
    NODE_LIT_STR,       /* [0]=val */
    NODE_LIT_CHAR,      /* [0]=val */
    NODE_LIT_BOOL,      /* [0]=val */
    NODE_LIT_NULL,
    NODE_ARRAY_LIT,     /* [0]=elems(list) */
    NODE_STRUCT_LIT,    /* [0]=ty, [1]=fields(list) */
    NODE_FIELD_INIT,    /* [0]=name(str), [1]=val(expr) */
    NODE_TUPLE_LIT,     /* [0]=elems(list) */
    NODE_SLICE_LIT,     /* [0]=elem_ty, [1]=ptr, [2]=len */

    /* Type expressions */
    NODE_TY_VOID,
    NODE_TY_BOOL,
    NODE_TY_INT,        /* [0]=bits(int), [1]=sign(tag) */
    NODE_TY_IPTR,       /* [0]=sign(tag) */
    NODE_TY_FLOAT,      /* [0]=bits(int) */
    NODE_TY_PTR,        /* [0]=elem */
    NODE_TY_ARRAY,      /* [0]=elem, [1]=len */
    NODE_TY_ARRAY_RANGE,/* [0]=elem, [1]=lo, [2]=hi */
    NODE_TY_SLICE,      /* [0]=elem */
    NODE_TY_STRING,
    NODE_TY_NAMED,      /* [0]=name */
    NODE_TY_FUNC,       /* [0]=params, [1]=ret, [2]=cc */
    NODE_TY_TUPLE,      /* [0]=elems(list of types) */
    NODE_TY_STRUCT_ANON,/* [0]=fields(list of FieldDecl), [1]=packed */
    NODE_TY_UNION_ANON, /* [0]=fields(list of FieldDecl) */
    NODE_TY_TYPEOF,     /* [0]=expr */
    NODE_TY_INFER,

    NODE_KIND_COUNT
} NodeKind;

typedef struct Type Type;

typedef struct Node {
    NodeKind kind;
    const char *tag;        /* Interned name for NODE_SUGAR / NODE_STR / NODE_TAG */
    const char *orig_name;  /* Original unmangled ident name (preserved for With shadowing) */
    int64_t ival;           /* Value for NODE_INT / NODE_BOOL */
    double fval;            /* Value for NODE_FLOAT */
    uint32_t line;
    uint32_t col;
    bool is_unsigned_lit;   /* True if integer literal exceeded INT64_MAX (u64) */
    struct Node **kids;
    uint32_t nkids;
} Node;

/* ========================================================================= */
/* Resolved Type System                                                      */
/* ========================================================================= */

typedef enum TypeKind {
    TY_VOID = 0,
    TY_BOOL,
    TY_INT,
    TY_IPTR,
    TY_FLOAT,
    TY_PTR,
    TY_ARRAY,
    TY_SLICE,
    TY_STRING,
    TY_STRUCT,
    TY_UNION,
    TY_ENUM,
    TY_FUNC
} TypeKind;

typedef struct TypeField {
    const char *name;
    Type *ty;
    uint32_t index;
    uint64_t offset;
} TypeField;

typedef struct TypeEnumItem {
    const char *name;
    int64_t val;
} TypeEnumItem;

typedef struct TypeParam {
    const char *name;
    Type *ty;
    bool by_ref;
} TypeParam;

struct Type {
    TypeKind kind;
    const char *name;       /* Struct/Union/Enum name (interned) */
    uint32_t bits;          /* 8, 16, 32, 64 for TY_INT / TY_FLOAT */
    bool is_signed;         /* For TY_INT / TY_IPTR */
    bool is_packed;         /* For TY_STRUCT */
    bool is_unsized;        /* For TY_ARRAY with Infer/None length */
    bool is_scoped;         /* For TY_ENUM */
    Type *elem;             /* For TY_PTR / TY_ARRAY / TY_SLICE */
    int64_t arr_lo;         /* Lower bound for TY_ARRAY (0 for normal arrays) */
    int64_t arr_len;        /* Element count for TY_ARRAY */
    int64_t enum_lo;        /* Minimum enumerator value for TY_ENUM */
    int64_t enum_hi;        /* Maximum enumerator value for TY_ENUM */
    TypeEnumItem *enum_items;
    uint32_t n_enum_items;
    TypeField *fields;
    uint32_t nfields;
    TypeParam *params;      /* For TY_FUNC */
    uint32_t nparams;
    Type *ret;              /* For TY_FUNC */
    CallConv cc;            /* For TY_FUNC */
    bool is_varargs;        /* For TY_FUNC */
    uint64_t size;
    uint64_t align;
    bool layout_done;
};

/* ========================================================================= */
/* PEG Grammar IR (Struct 2 of 5)                                            */
/* ========================================================================= */

typedef enum PegKind {
    PEG_LIT = 0,            /* Exact token string match */
    PEG_RULE,               /* Reference to grammar rule or operators rule */
    PEG_BUILTIN,            /* ident, word, int_lit, float_lit, string_lit, char_lit, type_keyword, INDENT, DEDENT, NEWLINE, EOF */
    PEG_CUSTOM_TOK,         /* Custom lexer `token <name> = /regex/` */
    PEG_SEQ,                /* Sequence of PegExpr* */
    PEG_CHOICE,             /* Ordered choice of PegExpr* */
    PEG_OPT,                /* e? */
    PEG_STAR,               /* e* */
    PEG_PLUS,               /* e+ */
    PEG_SEP,                /* (e sep "delim") -> 0 or more */
    PEG_SEP_PLUS,           /* (e sep+ "delim") -> 1 or more */
    PEG_AND,                /* &e */
    PEG_NOT                 /* !e */
} PegKind;

typedef enum BuiltinTokKind {
    BTOK_IDENT = 0,
    BTOK_WORD,              /* TOK_IDENT or TOK_TYPE_KW (useful for field/method names) */
    BTOK_INT_LIT,
    BTOK_FLOAT_LIT,
    BTOK_STRING_LIT,
    BTOK_CHAR_LIT,
    BTOK_TYPE_KEYWORD,
    BTOK_TYPE_NAME,
    BTOK_INDENT,
    BTOK_DEDENT,
    BTOK_NEWLINE,
    BTOK_EOF
} BuiltinTokKind;

typedef struct PegExpr {
    PegKind kind;
    const char *bind_name;  /* Optional capture name ("cond", "body", ...) */
    const char *text;       /* PEG_LIT / PEG_RULE / delimiter text for PEG_SEP */
    BuiltinTokKind btok;    /* For PEG_BUILTIN */
    uint32_t custom_idx;    /* For PEG_CUSTOM_TOK */
    bool allow_trailing_sep;/* For PEG_SEP / PEG_SEP_PLUS */
    struct PegExpr *sep_expr; /* Generalized separator PEG expr for PEG_SEP / PEG_SEP_PLUS */
    int32_t min_prec;       /* Optional Pratt min precedence for PEG_RULE (`expr@prec`) */
    struct PegExpr **items;
    uint32_t nitems;
    int32_t rule_id;        /* Resolved rule index (-1 if operator rule) */
} PegExpr;

/* ========================================================================= */
/* Static Tree Template (Struct 3 of 5) — shared by Grammar & Rewrite        */
/* ========================================================================= */

typedef enum TmplKind {
    TMPL_NODE = 0,          /* Core IL NodeKind or NODE_SUGAR */
    TMPL_LIST,              /* [ e1, ..e2, ... ] */
    TMPL_VAR,               /* Reference to capture var (or type-guard var) */
    TMPL_SPLICE,            /* ..expr inside TMPL_LIST */
    TMPL_GENSYM,            /* $name fresh unique interned identifier */
    TMPL_STR,               /* Literal string */
    TMPL_INT,               /* Literal int */
    TMPL_FLOAT,             /* Literal float */
    TMPL_BOOL,              /* Literal bool */
    TMPL_TAG,               /* Bareword enum tag */
    TMPL_COALESCE,          /* a ?? b (fallback if a is NULL/None) */
    TMPL_CONCAT             /* concat(a, b, ...) -> interned NODE_STR */
} TmplKind;

typedef struct Tmpl {
    TmplKind kind;
    NodeKind node_kind;
    const char *name;       /* Capture var, sugar tag, gensym base, str/tag literal */
    int64_t ival;
    double fval;
    struct Tmpl **kids;
    uint32_t nkids;
} Tmpl;

/* ========================================================================= */
/* Grammar & Operator Tables                                                 */
/* ========================================================================= */

typedef struct GrammarArm {
    PegExpr *expr;
    Tmpl *action;
} GrammarArm;

typedef struct GrammarRule {
    const char *name;
    GrammarArm *arms;
    uint32_t narms;
} GrammarRule;

typedef enum OpAssoc {
    OP_POSTFIX = 0,
    OP_PREFIX,
    OP_LEFT,
    OP_RIGHT,
    OP_NON
} OpAssoc;

typedef struct OpArm {
    int32_t prec;
    OpAssoc assoc;
    PegExpr *expr;          /* Pattern after lhs (postfix/infix) or starting op (prefix) */
    Tmpl *action;
} OpArm;

typedef struct OpTable {
    const char *rule_name;  /* e.g., "expr" */
    const char *atom_rule;  /* e.g., "expr_atom" */
    int32_t atom_rule_id;   /* Cached rule index (-1 if not found) */
    OpArm *arms;
    uint32_t narms;
} OpTable;

typedef struct TypeMapEntry {
    const char *keyword;    /* Lowercased if !case_sensitive */
    Tmpl *tmpl;
} TypeMapEntry;

/* ========================================================================= */
/* Rewrite Rules & Type-Shape Guards (Struct 4 of 5)                         */
/* ========================================================================= */

typedef enum PatKind {
    PAT_WILD = 0,           /* _ */
    PAT_VAR,                /* capture variable */
    PAT_NODE,               /* Core IL or @Sugar node pattern */
    PAT_LIST,               /* [p1, p2] or [p1, ..rest] or [] */
    PAT_STR,
    PAT_INT,
    PAT_BOOL,
    PAT_TAG
} PatKind;

typedef struct Pat {
    PatKind kind;
    NodeKind node_kind;
    const char *name;       /* Var name, sugar tag, str/tag literal */
    int64_t ival;
    struct Pat **kids;
    uint32_t nkids;
    const char *rest_var;   /* For PAT_LIST with ..rest (NULL if exact or .._) */
    uint32_t rest_pos;      /* Split index in kids[] where ..rest sits (0..nkids) */
    bool has_rest;
} Pat;

typedef enum TypePatKind {
    TPAT_ANY = 0,           /* _ */
    TPAT_VAR,               /* T (binds resolved struct/type name if applicable) */
    TPAT_VOID,
    TPAT_BOOL,
    TPAT_INT,               /* Int or Int(bits, sign) */
    TPAT_FLOAT,             /* Float or Float(bits) */
    TPAT_PTR,               /* Ptr(inner) */
    TPAT_SLICE,             /* Slice(inner) */
    TPAT_ARRAY,             /* Array(inner) */
    TPAT_STRING,
    TPAT_STRUCT,            /* Struct or Struct(T) or Struct("Name") */
    TPAT_UNION,             /* Union or Union(T) or Union("Name") */
    TPAT_ENUM,              /* Enum or Enum(T) or Enum("Name") */
    TPAT_FUNC,              /* FuncTy */
    TPAT_NUMERIC,           /* Int | Float */
    TPAT_AGGREGATE,         /* Struct | Union | Array | Slice */
    TPAT_SCALAR,            /* Bool | Int | IPtr | Float | Ptr | Enum | FuncTy */
    TPAT_NOT,               /* !TypePat */
    TPAT_OR,                /* TypePat | TypePat */
    TPAT_IS_TYPE,           /* is_type */
    TPAT_IS_FUNC,           /* is_func */
    TPAT_IS_CONST,          /* is_const */
    TPAT_IS_VAR             /* is_var */
} TypePatKind;

typedef struct TypePat {
    TypePatKind kind;
    const char *bind_name;  /* Variable name to bind (e.g., T in Struct(T)) */
    const char *exact_name; /* Exact name match (e.g., Struct("Foo")) */
    int32_t match_bits;     /* 0 = any; 8/16/32/64 for Int/Float */
    int8_t match_sign;      /* 0 = any; 1 = Signed; -1 = Unsigned */
    struct TypePat *inner;  /* For Ptr/Slice/Array/Not */
    struct TypePat *lhs;    /* For Or */
    struct TypePat *rhs;    /* For Or */
} TypePat;

typedef enum GuardKind {
    GUARD_TYPE = 0,         /* var : TypePat */
    GUARD_NE,               /* var != pat */
    GUARD_EQ                /* var == pat */
} GuardKind;

typedef struct TypeGuard {
    GuardKind kind;
    const char *var_name;   /* Pattern capture variable e in `when e : TypePat` or `when e != p` */
    TypePat *tpat;          /* For GUARD_TYPE */
    Pat *cmp_pat;           /* For GUARD_NE / GUARD_EQ */
    struct TypeGuard *next; /* Optional `and ...` chained guard */
} TypeGuard;

typedef struct RewriteRule {
    Pat *lhs;
    TypeGuard *guard;       /* NULL for pure structural rewrites */
    Tmpl *rhs;
} RewriteRule;

/* ========================================================================= */
/* Complete Loaded PML Specification                                         */
/* ========================================================================= */

typedef struct PmlSpec {
    BootArena arena;
    InternTable intern;
    const char *language;
    Policy policy;
    LexerSpec lexer;
    TypeMapEntry *types;
    uint32_t ntypes;
    OpTable *ops;
    uint32_t nops;
    GrammarRule *rules;
    uint32_t nrules;
    const char *start_rule;
    RewriteRule *rewrites;
    uint32_t nrewrites;
    uint32_t gensym_counter;
} PmlSpec;

/* ========================================================================= */
/* Source Token Stream                                                       */
/* ========================================================================= */

typedef enum TokKind {
    TOK_EOF = 0,
    TOK_IDENT,
    TOK_KEYWORD,
    TOK_TYPE_KW,
    TOK_CUSTOM,
    TOK_INT,
    TOK_FLOAT,
    TOK_STRING,
    TOK_CHAR,
    TOK_SYM,
    TOK_INDENT,
    TOK_DEDENT,
    TOK_NEWLINE
} TokKind;

typedef struct Token {
    TokKind kind;
    const char *text;       /* Interned raw/unescaped text */
    const char *canon;      /* Interned lowercased text if !case_sensitive, else text */
    int64_t ival;
    double fval;
    uint32_t line;
    uint32_t col;
    uint32_t type_idx;      /* Index into spec->types for TOK_TYPE_KW or spec->lexer.custom_tokens for TOK_CUSTOM */
    bool is_unsigned_lit;   /* True if TOK_INT value exceeded INT64_MAX (u64) */
} Token;

typedef struct TokenStream {
    Token *toks;
    uint32_t ntoks;
} TokenStream;

/* ========================================================================= */
/* Semantic Context (Symbol Table + Type Cache)                              */
/* ========================================================================= */

typedef enum SymKind {
    SYM_VAR = 0,
    SYM_PARAM,
    SYM_GLOBAL,
    SYM_CONST,
    SYM_FUNC,
    SYM_TYPE,
    SYM_ENUM_VAL
} SymKind;

typedef struct SymEntry {
    const char *name;       /* Canonical (lowercased if !case_sensitive) */
    const char *orig_name;
    SymKind kind;
    Type *ty;
    int64_t const_ival;
    double const_fval;
    const char *const_sval;
    size_t const_slen;
    bool has_const_val;
    bool is_byref;
    bool is_const;
    const char *pir_name;   /* Mangled PIR @name or %slot */
} SymEntry;

typedef struct Scope {
    struct Scope *parent;
    SymEntry *entries;
    uint32_t nentries;
    uint32_t cap;
    uint32_t *ht;           /* Open-addressing hash table (slot -> entry idx + 1) */
    uint32_t ht_cap;
} Scope;

typedef struct SemaCtx {
    PmlSpec *spec;
    BootArena *arena;
    Scope *global_scope;
    Scope *cur_scope;
    Type *ty_void;
    Type *ty_bool;
    Type *ty_i8;
    Type *ty_u8;
    Type *ty_i16;
    Type *ty_u16;
    Type *ty_i32;
    Type *ty_u32;
    Type *ty_i64;
    Type *ty_u64;
    Type *ty_i128;
    Type *ty_u128;
    Type *ty_iptr_s;
    Type *ty_iptr_u;
    Type *ty_f16;
    Type *ty_f32;
    Type *ty_f64;
    Type *ty_ptr_void;
    Type *ty_string;
    Type **anon_types;      /* Auto-named TupleTy / StructTy / UnionTy declarations */
    uint32_t n_anon_types;
    uint32_t cap_anon_types;
    uint32_t ptr_bytes;     /* 8 for 64-bit targets, 4 for 32-bit */
    bool defer_layout;      /* Defer struct/union/array layout during decl collection */
    bool types_ready;       /* True once TypeAlias/Struct/Union shells & initial layouts exist */
    bool unresolved_array_bound; /* Set if an array bound failed to eval during type resolution */
} SemaCtx;

/* ========================================================================= */
/* Cross-Module APIs                                                         */
/* ========================================================================= */

/* Node & Core IL helpers */
Node *node_new(BootArena *a, NodeKind kind, uint32_t nkids);
Node *node_str(BootArena *a, const char *s);
Node *node_int(BootArena *a, int64_t v);
Node *node_float(BootArena *a, double v);
Node *node_bool(BootArena *a, bool v);
Node *node_tag(BootArena *a, const char *tag);
const char *node_kind_name(NodeKind k);
bool node_kind_from_name(const char *name, NodeKind *out_kind);
int32_t node_slot_index(NodeKind k, const char *field_name);
uint32_t node_min_slots(NodeKind k);
void node_dump(const Node *n, FILE *out, int indent);

/* pml_parse.c */
char *boot_read_file(const char *path, FILE *err);
const char *boot_mangle_name(PmlSpec *spec, const Node *n);
bool pml_load_file(PmlSpec *spec, const char *path, FILE *err);
bool pml_load_string(PmlSpec *spec, const char *src, const char *filename, FILE *err);
void pml_spec_destroy(PmlSpec *spec);

/* preproc.c */
typedef struct PreprocOpts {
    const char *include_dirs[32];
    uint32_t n_include_dirs;
    const char *defines[64];
    uint32_t n_defines;
} PreprocOpts;

char *boot_preprocess_source(PmlSpec *spec, const char *src, const char *filename,
                             const PreprocOpts *opts, FILE *err);

/* lex.c */
bool boot_lex_source(PmlSpec *spec, const char *src, const char *filename,
                     TokenStream *out, FILE *err);

/* parse.c */
typedef struct TypeNameSet {
    const char **names;
    uint32_t count;
    uint32_t cap;
} TypeNameSet;

Node *boot_parse_source_with_types(PmlSpec *spec, const TokenStream *ts, const char *filename,
                                   TypeNameSet *known_types, FILE *err);

/* rewrite.c */
typedef struct EnvBinding {
    const char *name;
    Node *val;
} EnvBinding;

Node *eval_tmpl(PmlSpec *spec, const Tmpl *t,
                const EnvBinding *env, uint32_t nenv,
                uint32_t *gensym_counter,
                const char **gs_keys, const char **gs_vals, uint32_t *n_gs,
                uint32_t line, uint32_t col);

bool boot_rewrite_structural(PmlSpec *spec, Node **root, FILE *err);
bool boot_resolve_namespaces(PmlSpec *spec, Node **root, FILE *err);
bool boot_desugar_with(PmlSpec *spec, SemaCtx *sema, Node **root, FILE *err);
bool boot_rewrite_typed(PmlSpec *spec, SemaCtx *sema, Node **root, FILE *err);
bool boot_hoist_nested(PmlSpec *spec, Node **root, FILE *err);
bool boot_verify_no_sugar(const Node *root, FILE *err);

/* sema.c */
const char *boot_legacy_pascal_intrinsic(const char *nm, int8_t *out_req_args);
void sema_init(SemaCtx *sc, PmlSpec *spec, uint32_t ptr_bytes);
const char *sema_canon(const SemaCtx *sc, const char *name);
Scope *sema_push_scope(SemaCtx *sc);
void sema_pop_scope(SemaCtx *sc);
Scope *sema_snapshot_local_scopes(SemaCtx *sc);
SymEntry *sema_define(SemaCtx *sc, const char *name, SymKind kind, Type *ty);
SymEntry *sema_lookup(const SemaCtx *sc, const char *name);
SymEntry *sema_lookup_local(const SemaCtx *sc, const char *name);
SymEntry *sema_lookup_global(const SemaCtx *sc, const char *name);
Type *sema_resolve_type_node(SemaCtx *sc, const Node *tn);
void sema_compute_layout(SemaCtx *sc, Type *ty);
int64_t sema_trunc_int_to_type(int64_t v, const Type *ty, uint32_t ptr_bytes);
bool sema_eval_const_int(SemaCtx *sc, const Node *n, int64_t *out);
bool sema_eval_const_float(SemaCtx *sc, const Node *n, double *out);
bool sema_eval_const_float_as(SemaCtx *sc, const Node *n, uint32_t target_bits, double *out);
Type *sema_infer_expr(SemaCtx *sc, Node *expr);
bool sema_collect_decls(SemaCtx *sc, Node *mod, FILE *err);
bool sema_check_module(SemaCtx *sc, Node *mod, FILE *err);
typedef struct FieldStep {
    Type *owner;
    uint32_t field_idx;
} FieldStep;

typedef struct FieldPath {
    FieldStep steps[16];
    uint32_t depth;
    Type *field_ty;
    uint64_t byte_offset;
    bool any_packed;
} FieldPath;

bool sema_find_field_path(SemaCtx *sc, Type *st, const char *name, FieldPath *out);
Type *sema_resolve_unsized_array(SemaCtx *sc, Type *ty, const Node *init);
Type *sema_make_ptr(SemaCtx *sc, Type *elem);
Type *sema_make_array(SemaCtx *sc, Type *elem, int64_t lo, int64_t len);
Type *sema_make_slice(SemaCtx *sc, Type *elem);
Type *sema_common_arith_type(SemaCtx *sc, Type *a, Type *b);

/* pir_emit.c */
bool boot_emit_pir(PmlSpec *spec, SemaCtx *sema, Node *mod,
                   const char *target_triple, FILE *out, FILE *err);

#endif /* PIRBOOT_H */
