/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * pl1boot — Lean Stage-0 PL/I -> PIR v1.0.0 bootstrap compiler.
 * Strict C99, zero external dependencies, deterministic arena allocation.
 */
#ifndef PL1BOOT_H
#define PL1BOOT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* ========================================================================= */
/* Arena Allocator                                                           */
/* ========================================================================= */

typedef struct ArenaChunk {
    struct ArenaChunk *next;
    size_t used;
    size_t cap;
    uint64_t align_pad;
    uint8_t data[1];
} ArenaChunk;

typedef struct Arena {
    ArenaChunk *head;
} Arena;

void  arena_init(Arena *a);
void  arena_free(Arena *a);
void *arena_alloc(Arena *a, size_t size);
char *arena_strdup(Arena *a, const char *s, size_t len);

/* ========================================================================= */
/* Tokens & Lexer                                                            */
/* ========================================================================= */

typedef enum TokKind {
    TOK_EOF = 0,
    TOK_IDENT,       /* [A-Za-z_$][A-Za-z0-9_$]* */
    TOK_INT,         /* integer literal */
    TOK_FLOAT,       /* floating/scaled decimal literal */
    TOK_STR,         /* "..." char literal (exact bytes + len) */
    TOK_BIT,         /* "..."b / b1 / b2 / b3 / b4 (expanded to '0'/'1' chars) */
    TOK_SEMI,        /* ; */
    TOK_COLON,       /* : */
    TOK_COMMA,       /* , */
    TOK_DOT,         /* . */
    TOK_LPAREN,      /* ( */
    TOK_RPAREN,      /* ) */
    TOK_ARROW,       /* -> */
    TOK_PLUS,        /* + */
    TOK_MINUS,       /* - */
    TOK_STAR,        /* * */
    TOK_SLASH,       /* / */
    TOK_POW,         /* ** */
    TOK_CONCAT,      /* || */
    TOK_AND,         /* & */
    TOK_OR,          /* | */
    TOK_NOT,         /* ^ or ~ */
    TOK_EQ,          /* = */
    TOK_NE,          /* ^= */
    TOK_LT,          /* < */
    TOK_LE,          /* <= or ^> */
    TOK_GT,          /* > */
    TOK_GE           /* >= or ^< */
} TokKind;

typedef struct Token {
    TokKind     kind;
    const char *text;   /* interned/arena bytes (may contain NUL in TOK_STR!) */
    size_t      len;
    int64_t     ival;
    double      fval;
    int32_t     line;
    const char *file;
} Token;

typedef struct TokenList {
    Token  *data;
    size_t  len;
    size_t  cap;
} TokenList;

typedef struct IncDirs {
    const char *dirs[64];
    int32_t     count;
} IncDirs;

bool pl1_lex_file(Arena *a, const char *path, const IncDirs *incs, TokenList *out);

/* ========================================================================= */
/* AST & Type System                                                         */
/* ========================================================================= */

typedef enum TypeKind {
    TY_UNKNOWN = 0,
    TY_VOID,
    TY_FIXED_BIN,    /* prec <= 31 -> i32, prec > 31 -> i64; scale != 0 -> f64 */
    TY_FLOAT_BIN,    /* prec <= 27 -> f32, prec > 27 -> f64 */
    TY_FIXED_DEC,    /* mapped to i64 (scale 0) or f64 */
    TY_FLOAT_DEC,    /* mapped to f64 */
    TY_BIT,          /* bit(len) [varying] */
    TY_CHAR,         /* char(len) [varying] */
    TY_PTR,          /* native ptr */
    TY_OFFSET,       /* i32 offset */
    TY_AREA,         /* ptr to Pl1Area handle */
    TY_LABEL,        /* { ptr frame, i32 id, i32 pad } */
    TY_ENTRY,        /* { ptr fn, ptr env } */
    TY_FILE,         /* ptr */
    TY_CONDITION,    /* i32 */
    TY_FORMAT,       /* ptr */
    TY_PICTURE,      /* char(len) */
    TY_STRUCT        /* aggregate of fields */
} TypeKind;

typedef struct Expr Expr;
typedef struct Stmt Stmt;
typedef struct DclItem DclItem;
typedef struct DimSpec DimSpec;
typedef struct Sym Sym;
typedef struct Scope Scope;

struct DimSpec {
    Expr    *lo;      /* NULL => 1 */
    Expr    *hi;      /* NULL if star */
    bool     is_star;
    int64_t  c_lo;
    int64_t  c_hi;
    int64_t  stride_bits; /* computed by sema */
};

typedef struct Type {
    TypeKind kind;
    int32_t  prec;        /* binary/decimal precision */
    int32_t  scale;       /* fixed-point scale */
    bool     is_unsigned;
    bool     is_aligned;
    bool     is_unaligned;
    bool     is_varying;
    bool     is_star_len; /* char(*) / bit(*) */
    bool     has_refer;   /* length or dim uses refer(...) */
    Expr    *len_expr;    /* char(expr) / bit(expr) */
    Expr    *refer_expr;  /* refer(field) expr if present */
    int64_t  c_len;       /* constant char/bit length */
    int32_t  ndims;
    DimSpec *dims;        /* array of ndims */
    /* Struct members (for TY_STRUCT) */
    Sym    **fields;
    int32_t  nfields;
    int32_t  cap_fields;
    /* Layout computed by sema (in bits and bytes) */
    int64_t  size_bits;   /* total bit size (excluding dynamic refer tail) */
    int64_t  size_bytes;  /* ceil(size_bits / 8) rounded to align */
    int64_t  align_bytes; /* 1, 4, or 8 */
    bool     is_bit_only; /* true iff all leaves are bit(N) */
    bool     is_char_only;/* true iff all leaves are char(N) */
    bool     layout_done;
    const char *like_target; /* for descriptor types like `returns (1 aligned like foo)` */
} Type;

typedef enum StorageClass {
    SC_AUTO = 0,
    SC_STATIC_INT,
    SC_STATIC_EXT,
    SC_BASED,
    SC_DEFINED,
    SC_PARAM,
    SC_CONST,        /* internal static options(constant) */
    SC_BUILTIN,
    SC_ENTRY_EXT,
    SC_ENTRY_INT,
    SC_LABEL_CONST,
    SC_CONDITION
} StorageClass;

struct Sym {
    const char  *name;
    const char  *mangled;     /* PIR global / entry name */
    StorageClass sc;
    Type        *ty;
    int32_t      level;       /* 1..N for structure members, 0 for standalone */
    Sym         *parent;      /* enclosing struct Sym */
    Sym         *next_field;  /* next sibling field */
    Scope       *owner_scope; /* procedure/begin scope that owns this sym */
    /* Layout within parent struct (or local frame) */
    int64_t      bit_offset;  /* bit offset within parent struct */
    int64_t      byte_offset; /* byte offset within parent struct or frame */
    /* Extra PL/I attributes */
    Expr        *based_ptr;   /* implicit pointer expression in based(p) */
    Expr        *defined_ref; /* target of defined(x) */
    Expr        *pos_expr;    /* position(k) for defined */
    Expr       **init_vals;   /* flattened initial values */
    int32_t      ninit;
    bool         has_init;
    bool         is_entry_var;/* entry variable vs entry constant */
    bool         is_label_var;/* label variable vs label constant */
    bool         is_options_var;  /* options(variable) */
    bool         is_options_main; /* options(main) */
    bool         is_c_extern; /* C runtime extern (__pl1_*) */
    bool         has_returns;
    Type        *ret_ty;      /* returns(...) type */
    Type       **param_tys;   /* for declared entry(T1, T2) */
    int32_t      nparam_tys;
    int32_t      param_index; /* 1-based parameter index in owner proc */
    bool         in_frame;    /* true if escaped/captured into proc display frame */
    int32_t      label_id;    /* numeric label ID for non-local goto dispatch */
    int32_t      label_lo;    /* label array lower bound */
    int32_t      label_hi;    /* label array upper bound */
    bool         is_label_arr;
    Stmt        *proc_stmt;   /* for internal/external proc */
    const char  *like_target; /* unresolved `like foo` target */
    bool         like_expanded;
    bool         emitted;     /* global already emitted */
};

/* ---- Expressions ---- */
typedef enum ExprKind {
    EX_INT = 0,
    EX_FLOAT,
    EX_STR,          /* char string literal */
    EX_BIT,          /* bit string literal ('0'/'1' chars) */
    EX_IDENT,        /* identifier */
    EX_QUAL,         /* base.field */
    EX_PTR_QUAL,     /* ptr -> ref */
    EX_CALL,         /* callee(arg1, arg2, ...) - could be call, subscript, or builtin */
    EX_UNOP,         /* +, -, ^ */
    EX_BINOP,        /* +, -, *, /, **, ||, &, |, =, ^=, <, <=, >, >= */
    EX_STAR,         /* * (used in bounds or star-subscripts) */
    EX_REFER,        /* expr refer(ref) */
    EX_PAREN         /* (expr) — significant in PL/I for dummy args! */
} ExprKind;

typedef enum BinOpKind {
    BOP_ADD = 0, BOP_SUB, BOP_MUL, BOP_DIV, BOP_POW,
    BOP_CONCAT,
    BOP_AND, BOP_OR,
    BOP_EQ, BOP_NE, BOP_LT, BOP_LE, BOP_GT, BOP_GE
} BinOpKind;

typedef enum UnOpKind {
    UOP_POS = 0, UOP_NEG, UOP_NOT
} UnOpKind;

struct Expr {
    ExprKind    kind;
    int32_t     line;
    int64_t     ival;
    double      fval;
    const char *sval;
    size_t      slen;
    BinOpKind   bop;
    UnOpKind    uop;
    Expr       *lhs;
    Expr       *rhs;
    const char *field;
    Expr      **args;
    int32_t     nargs;
    /* Resolved during sema */
    Sym        *sym;
    Type       *ty;
};

/* ---- Statements ---- */
typedef enum StmtKind {
    ST_NULL = 0,
    ST_DCL,
    ST_PROC,
    ST_ENTRY,
    ST_BEGIN,
    ST_DO_SIMPLE,    /* do; ... end; */
    ST_DO_WHILE,     /* do while (c); ... end; */
    ST_DO_ITER,      /* do v = spec1, spec2 ...; ... end; */
    ST_IF,
    ST_ASSIGN,       /* lhs1, lhs2 = rhs; */
    ST_CALL,
    ST_GOTO,
    ST_RETURN,
    ST_ALLOC,        /* allocate var [in (area)] [set (ptr)]; */
    ST_FREE,         /* free var [in (area)]; */
    ST_LEAVE,
    ST_STOP,
    ST_ON,
    ST_REVERT,
    ST_SIGNAL,
    ST_PUT,
    ST_GET,
    ST_OPEN,
    ST_CLOSE
} StmtKind;

typedef struct DoSpec {
    Expr *init;
    Expr *to;
    Expr *by;
    Expr *repeat;
    Expr *while_cond;
    Expr *until_cond;
} DoSpec;

typedef struct LabelPrefix {
    const char *name;
    bool        has_sub;
    int64_t     sub_val;
} LabelPrefix;

typedef struct InitItem {
    int64_t  rep;       /* replication count (default 1), or -1 if expr */
    Expr    *rep_expr;
    Expr    *val;       /* NULL if nested list */
    struct InitItem *sub;
    int32_t  nsub;
} InitItem;

typedef struct DclNode {
    int32_t      level;
    const char  *name;
    Type        *ty;
    StorageClass sc;
    bool         sc_explicit;
    bool         is_external;
    bool         is_internal;
    bool         is_static;
    bool         is_auto;
    bool         is_based;
    bool         is_defined;
    bool         is_builtin;
    bool         is_constant;
    bool         is_variable;
    bool         is_options_var;
    bool         is_options_main;
    bool         is_entry_attr;
    bool         is_label_attr;
    bool         is_like;
    const char  *like_target;
    Expr        *based_ptr;
    Expr        *defined_ref;
    Expr        *pos_expr;
    bool         has_returns;
    Type        *ret_ty;
    Type       **param_tys;
    int32_t      nparam_tys;
    InitItem    *inits;
    int32_t      ninits;
    int32_t      line;
} DclNode;

struct Stmt {
    StmtKind     kind;
    int32_t      line;
    LabelPrefix *labels;
    int32_t      nlabels;
    /* ST_DCL */
    DclNode     *dcls;
    int32_t      ndcls;
    /* ST_PROC / ST_ENTRY / ST_BEGIN */
    const char **params;
    int32_t      nparams;
    bool         has_returns;
    Type        *ret_ty;
    bool         is_options_var;
    bool         is_options_main;
    bool         is_recursive;
    Stmt       **body;
    int32_t      nbody;
    Scope       *scope;      /* lexical scope for proc/begin */
    int32_t      entry_idx;  /* 0 for proc, 1..K for secondary entry */
    /* ST_DO_WHILE / ST_DO_ITER */
    Expr        *cond;
    Expr        *do_var;
    DoSpec      *do_specs;
    int32_t      ndo_specs;
    const char  *end_label;
    /* ST_IF */
    Stmt        *then_stmt;
    Stmt        *else_stmt;
    /* ST_ASSIGN */
    Expr       **lhs_list;
    int32_t      nlhs;
    Expr        *rhs;
    bool         by_name;
    /* ST_CALL / ST_GOTO / ST_RETURN / ST_LEAVE */
    Expr        *expr;
    /* ST_ALLOC / ST_FREE */
    Expr        *alloc_var;
    Expr        *alloc_in;
    Expr        *alloc_set;
    /* ST_ON / ST_REVERT / ST_SIGNAL */
    const char  *cond_name;
    Stmt        *on_unit;
    /* ST_PUT / ST_GET */
    bool         io_skip;
    Expr        *io_skip_expr;
    bool         io_list;
    bool         io_edit;
    Expr       **io_items;
    int32_t      nio_items;
};

struct Scope {
    Scope       *parent;
    Scope       *proc_scope; /* nearest enclosing ST_PROC scope (or self) */
    Stmt        *owner;      /* ST_PROC or ST_BEGIN */
    const char  *proc_name;  /* external/mangled proc name */
    Sym        **syms;
    int32_t      nsyms;
    int32_t      cap_syms;
    /* Sub-scopes (nested procs / begins) */
    Scope      **children;
    int32_t      nchildren;
    int32_t      cap_children;
    /* Secondary entries inside this proc */
    Stmt       **entries;
    int32_t      nentries;
    /* Display frame layout (for locals captured by nested procs or non-local gotos) */
    int64_t      frame_size;
    bool         has_nested_procs;
    bool         has_nonlocal_targets;
    int32_t      next_label_id;
    int32_t      depth;
};

/* ========================================================================= */
/* Compiler Driver Context                                                   */
/* ========================================================================= */

typedef struct Pl1Compiler {
    Arena       arena;
    const char *target;
    int32_t     ptr_bytes;    /* 8 on 64-bit, 4 on 32-bit */
    int32_t     word_bytes;   /* 4 */
    bool        define_globals;
    IncDirs     incs;
    Stmt       *root_proc;
    int32_t     error_count;
} Pl1Compiler;

/* Parser */
Stmt *pl1_parse_unit(Pl1Compiler *cc, const TokenList *toks);

/* Sema */
bool  pl1_sema_unit(Pl1Compiler *cc, Stmt *root);
Sym  *pl1_scope_lookup(Scope *sc, const char *name);
Sym  *pl1_scope_lookup_local(Scope *sc, const char *name);
Sym  *pl1_resolve_member(Scope *sc, Type *struct_ty, const char *field_name, int64_t *out_bit_off);
void  pl1_compute_layout(Pl1Compiler *cc, Type *ty);
bool  pl1_eval_const_int(Scope *sc, Expr *e, int64_t *out);
Type *pl1_new_type(Arena *a, TypeKind k);

/* PIR Emitter */
bool  pl1_emit_pir(Pl1Compiler *cc, Stmt *root, FILE *out);

/* Helpers */
bool  str_ieq(const char *a, const char *b);
char *pl1_mangle_entry(Arena *a, const char *name);
char *pl1_mangle_ext_static(Arena *a, const char *name);

#endif /* PL1BOOT_H */
