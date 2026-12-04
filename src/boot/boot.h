/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef PIR_BOOT_H
#define PIR_BOOT_H

#include "common/arena.h"
#include "common/symset.h"
#include "common/vec.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* =========================================================================
 * Runtime Values (BootVal)
 * ========================================================================= */

typedef enum {
    BVAL_NIL = 0,
    BVAL_BOOL,
    BVAL_INT,
    BVAL_FLOAT,
    BVAL_STR,
    BVAL_LIST,
    BVAL_MAP,
    BVAL_NODE
} BootValKind;

typedef struct BootVal BootVal;
typedef struct BootList BootList;
typedef struct BootMap BootMap;
typedef struct BootNode BootNode;

struct BootVal {
    BootValKind kind;
    uint32_t    str_len;  /* exact byte length when kind == BVAL_STR */
    union {
        bool        b;
        int64_t     i;
        double      f;
        const char *s;
        BootList   *list;
        BootMap    *map;
        BootNode   *node;
    } u;
};

struct BootList {
    BootVal *items;
    uint32_t len;
    uint32_t cap;
};

typedef struct {
    const char *key;
    BootVal     val;
} BootMapEntry;

struct BootMap {
    BootMapEntry *entries;
    uint32_t      len;
    uint32_t      cap;
    uint32_t     *buckets;    /* lazy open-addressed index when len > 8 (0=empty, idx+1, UINT32_MAX=tomb) */
    uint32_t      bucket_cap;
    uint32_t      tombstones;
};

struct BootNode {
    const char *tag;
    BootVal    *args;
    uint32_t    arg_count;
    uint32_t    file_id;
    uint32_t    line;
    uint32_t    col;
};

/* =========================================================================
 * Regex AST (Lexer Subset)
 * ========================================================================= */

typedef enum {
    RX_EMPTY = 0,
    RX_LIT,
    RX_ANY,       /* . (any non-newline) */
    RX_CLASS,     /* [a-z_], [^...] */
    RX_SEQ,
    RX_ALT,
    RX_STAR,      /* * */
    RX_PLUS,      /* + */
    RX_OPT        /* ? */
} RxKind;

typedef struct RxNode RxNode;
typedef struct RxNfa RxNfa;

struct RxNode {
    RxKind   kind;
    uint8_t  ch;
    bool     negated;
    uint8_t  bitmap[32]; /* 256-bit char class mask */
    RxNode  *a;
    RxNode  *b;
    RxNfa   *nfa;        /* compiled Thompson NFA on root node */
};

/* =========================================================================
 * Lexer & Directive Spec
 * ========================================================================= */

typedef enum {
    SKIP_REGEX = 0,
    SKIP_BLOCK,   /* non-nested open..close */
    SKIP_NESTED   /* nested open..close */
} BootSkipKind;

typedef struct {
    BootSkipKind kind;
    RxNode      *rx;
    const char  *open_str;
    const char  *inner_open_str;
    const char  *close_str;
    const char  *quote_chars; /* optional quote delimiters skipped inside block/nested */
} BootSkipRule;

typedef enum {
    BCTX_TOKEN = 0,  /* named token kind_id */
    BCTX_LIT,        /* punctuation, keyword, or soft keyword literal */
    BCTX_SOF,        /* start of file (no preceding token) */
    BCTX_NL          /* preceded by a newline (different line from previous token) */
} BootTokCtxItemKind;

typedef struct {
    BootTokCtxItemKind kind;
    const char        *text;
    uint32_t           kind_id;
} BootTokCtxItem;

typedef struct {
    const char     *name;
    RxNode         *rx;
    uint32_t        kind_id;
    BootTokCtxItem *after_items;
    uint32_t        after_count;
    BootTokCtxItem *not_after_items;
    uint32_t        not_after_count;
    RxNode         *followed_by;
    RxNode         *not_followed_by;
    bool            line_start;
    bool            no_space;
} BootTokRule;

typedef struct {
    bool        enabled;
    bool        case_insensitive;
    bool        line_start;
    const char *prefix;
    const char *suffix;
    const char *kw_ifdef;
    const char *kw_ifndef;
    const char *kw_elif;
    const char *kw_else;
    const char *kw_endif;
    const char *kw_define;
    const char *kw_undef;
} BootDirectives;

typedef struct {
    const char *text;
    size_t      len;
} BootPunct;

typedef struct {
    bool                  enabled;
    uint32_t              indent_kind;
    uint32_t              dedent_kind;
    uint32_t              newline_kind;
    PIR_VEC(const char *) open_brackets;
    PIR_VEC(const char *) close_brackets;
    PIR_VEC(const char *) continue_after;
} BootLayoutSpec;

typedef struct {
    bool         case_insensitive;
    PIR_VEC(BootSkipRule) skips;
    PIR_VEC(BootTokRule)  tokens;
    PIR_VEC(const char *) keywords;
    PIR_VEC(BootPunct)    puncts; /* auto-collected from grammar, sorted longest-first */
    BootDirectives        dirs;
    BootLayoutSpec        layout;
} BootLexSpec;

/* =========================================================================
 * Source Token Stream (output of generic lexer)
 * ========================================================================= */

typedef enum {
    STOK_EOF = 0,
    STOK_KW,
    STOK_PUNCT,
    STOK_TOKEN_BASE /* user-defined tokens start at STOK_TOKEN_BASE + rule_idx */
} SrcTokKind;

typedef struct {
    uint32_t    kind;
    const char *text;     /* arena-allocated lexeme */
    uint32_t    file_id;
    uint32_t    line;
    uint32_t    col;
} SrcToken;

typedef struct {
    SrcToken   *tokens;
    uint32_t    len;
    uint32_t    cap;
    const char *filename;
    uint32_t    file_id;
} SrcTokenStream;

/* =========================================================================
 * Spec Expression / Statement / Pattern AST (used in rules, funcs, actions)
 * ========================================================================= */

typedef enum {
    BEXPR_NIL = 0,
    BEXPR_BOOL,
    BEXPR_INT,
    BEXPR_FLOAT,
    BEXPR_STR,         /* supports $(...) interpolation */
    BEXPR_VAR,
    BEXPR_LIST,
    BEXPR_MAP,
    BEXPR_NODE,        /* Tag(a, b, ...) */
    BEXPR_CALL,        /* name(a, b, ...) */
    BEXPR_INDEX,       /* base[idx] */
    BEXPR_FIELD,       /* base.field */
    BEXPR_UNOP,        /* !, - */
    BEXPR_BINOP,       /* +, -, *, /, %, ==, !=, <, <=, >, >=, &&, || */
    BEXPR_TERNARY,     /* c ? t : f */
    BEXPR_MATCH,       /* match expr { pat -> body ... } */
    BEXPR_BLOCK,       /* { stmts... } */
    BEXPR_IF           /* if c { t } else { f } as expr */
} BootExprKind;

typedef enum {
    BSTMT_EXPR = 0,
    BSTMT_LET,         /* let pat = expr */
    BSTMT_ASSIGN,      /* target = expr */
    BSTMT_IF,
    BSTMT_WHILE,
    BSTMT_FOR,         /* for var in expr { body } */
    BSTMT_RETURN,
    BSTMT_BREAK,
    BSTMT_CONTINUE,
    BSTMT_SCOPE,       /* scope { body } */
    BSTMT_WITH_CTX,    /* with ctx(k: v, ...) { body } */
    BSTMT_PIR,         /* pir { template } */
    BSTMT_PIR_MODULE,  /* pir_module { template } */
    BSTMT_PIR_DECL_ONCE, /* pir_decl_once(key) { template } */
    BSTMT_PIR_FUNC,    /* pir_func(header) { body } */
    BSTMT_BLOCK_LBL    /* block(lbl) { body } */
} BootStmtKind;

typedef enum {
    BPAT_WILD = 0,     /* _ */
    BPAT_VAR,          /* x */
    BPAT_NIL,
    BPAT_BOOL,
    BPAT_INT,
    BPAT_STR,
    BPAT_NODE,         /* Tag(p1, p2, ...) */
    BPAT_LIST,         /* [p1, p2] or [p1, ..rest] */
    BPAT_MAP,          /* { k1: p1, k2: p2 } */
    BPAT_AS,           /* name @ pat */
    BPAT_OR            /* p1 | p2 */
} BootPatKind;

typedef struct BootExpr BootExpr;
typedef struct BootStmt BootStmt;
typedef struct BootPat BootPat;

typedef struct {
    const char *lit;
    uint32_t    lit_len;
    BootExpr   *expr;
} BootTmplPart;

typedef struct {
    BootTmplPart *parts;
    uint32_t      count;
} BootTmpl;

typedef enum {
    BCALL_UNRESOLVED = 0,
    BCALL_BUILTIN,
    BCALL_FUNC,
    BCALL_RULE
} BootCallTargetKind;

struct BootPat {
    BootPatKind  kind;
    const char  *name;     /* VAR, AS, or NODE tag */
    int64_t      ival;
    bool         bval;
    BootPat    **sub;
    const char **map_keys; /* for BPAT_MAP */
    uint32_t     sub_count;
    bool         has_rest; /* for BPAT_LIST: last sub is rest var */
};

typedef struct {
    BootPat  *pat;
    BootExpr *guard; /* optional `when` guard */
    BootExpr *body;
} BootMatchArm;

typedef struct {
    const char *key;
    BootExpr   *val;
} BootMapLitItem;

struct BootExpr {
    BootExprKind kind;
    uint32_t     line;
    union {
        bool        b;
        int64_t     i;
        double      f;
        const char *s;
        struct {
            const char *s;
            uint32_t    len;
            BootTmpl   *tmpl; /* non-NULL if string has $(...) or \$ */
        } str;
        struct {
            BootExpr **items;
            uint32_t   count;
        } list;
        struct {
            BootMapLitItem *items;
            uint32_t        count;
        } map;
        struct {
            const char        *name;
            BootExpr         **args;
            uint32_t           arg_count;
            BootCallTargetKind target_kind;
            int32_t            target_idx;
        } call;
        struct {
            BootExpr   *base;
            BootExpr   *idx;
            const char *field;
        } access;
        struct {
            const char *op;
            BootExpr   *lhs;
            BootExpr   *rhs;
            BootExpr   *third;
        } op;
        struct {
            BootExpr     *scrut;
            BootMatchArm *arms;
            uint32_t      arm_count;
        } match;
        struct {
            BootStmt **stmts;
            uint32_t   stmt_count;
            BootExpr  *tail; /* optional trailing value expr */
        } block;
    } u;
};

struct BootStmt {
    BootStmtKind kind;
    uint32_t     line;
    union {
        BootExpr *expr;
        struct {
            BootPat  *pat;
            BootExpr *init;
        } let_s;
        struct {
            BootExpr *target;
            BootExpr *val;
        } assign;
        struct {
            BootExpr *cond;
            BootExpr *then_b;
            BootExpr *else_b;
        } if_s;
        struct {
            BootExpr *cond;
            BootExpr *body;
        } while_s;
        struct {
            BootPat  *pat;
            BootPat  *pat2;     /* optional second pattern for `for i, x in list` / `for k, v in map` */
            BootExpr *iter;
            BootExpr *iter_end; /* non-NULL for `for i in start..end` */
            BootExpr *body;
        } for_s;
        struct {
            BootMapLitItem *items;
            uint32_t        count;
            BootExpr       *body;
        } with_ctx;
        struct {
            BootTmpl *tmpl;
            BootExpr *key;   /* for pir_decl_once or pir_func or block_lbl */
            BootExpr *body;  /* for pir_func or block_lbl */
        } pir_s;
    } u;
};

/* =========================================================================
 * PEG + Pratt Grammar AST
 * ========================================================================= */

typedef enum {
    PEG_LIT = 0,      /* "lit" */
    PEG_TOKEN,        /* TOKEN_NAME */
    PEG_RULE,         /* rule_name */
    PEG_SEQ,          /* e1 e2 ... [-> action] */
    PEG_CHOICE,       /* e1 | e2 | ... */
    PEG_OPT,          /* e? */
    PEG_STAR,         /* e* */
    PEG_PLUS,         /* e+ */
    PEG_AND,          /* &e */
    PEG_NOT,          /* !e */
    PEG_BIND,         /* name:e */
    PEG_SEP_BY,       /* sep_by / sep_by1 / sep_end_by / sep_end_by1 */
    PEG_PRATT         /* pratt(atom) { ... } */
} PegKind;

typedef enum {
    PRATT_PREFIX_OP = 0,
    PRATT_PREFIX_PEG,
    PRATT_POSTFIX,
    PRATT_LEFT,
    PRATT_RIGHT,
    PRATT_INFIX_LEFT,
    PRATT_INFIX_RIGHT
} PrattClauseKind;

typedef struct PegExpr PegExpr;

typedef struct {
    PrattClauseKind kind;
    int32_t         prec;
    const char    **ops;       /* for op-list forms */
    uint32_t        op_count;
    PegExpr        *peg;       /* for general PEG forms */
    BootExpr       *action;
} PrattClause;

struct PegExpr {
    PegKind     kind;
    const char *text;       /* LIT, TOKEN, RULE, BIND name */
    uint32_t    tok_kind;   /* resolved token kind for PEG_TOKEN */
    int32_t     rule_idx;   /* resolved rule index for PEG_RULE */
    int32_t     min_prec;   /* optional minimum Pratt precedence for `rule@prec` */
    PegExpr   **subs;
    uint32_t    sub_count;
    BootExpr   *action;     /* optional -> action on PEG_SEQ */
    bool        allow_empty;
    bool        allow_trailing;
    /* For PEG_PRATT */
    PegExpr     *pratt_atom;
    PrattClause *pratt_clauses;
    uint32_t     pratt_count;
};

typedef struct {
    const char *name;
    PegExpr    *body;
} BootGramRule;

/* =========================================================================
 * Rewrite, Table, Function, Rule, and Full Specification
 * ========================================================================= */

typedef struct {
    BootPat  *pat;
    BootExpr *guard;
    BootExpr *replacement;
} BootRewriteRule;

typedef struct {
    const char *name;
    bool        scoped;
} BootTableDecl;

typedef struct {
    const char  *name;
    const char **params;
    uint32_t     param_count;
    BootExpr    *body;
} BootFuncDecl;

typedef struct {
    const char *mode;
    BootPat   **pats;
    uint32_t    pat_count;
    BootExpr   *guard;
    BootExpr   *body;
} BootRuleClause;

typedef struct {
    const char *name;
    BootExpr   *init;
} BootGlobalDecl;

typedef struct {
    const char *mode;
    uint32_t   *clause_indices;
    uint32_t    count;
} BootRuleGroup;

typedef struct {
    PirArena                  arena;
    BootLexSpec               lex;
    PIR_VEC(BootGramRule)     grammar;
    PIR_VEC(BootRewriteRule)  rewrites;
    PIR_VEC(BootTableDecl)    tables;
    PIR_VEC(BootGlobalDecl)   globals;
    PIR_VEC(const char *)     pipeline;
    PIR_VEC(BootFuncDecl)     funcs;
    PIR_VEC(BootRuleClause)   rules;
    PIR_VEC(BootRuleGroup)    rule_groups;
    PIR_VEC(const char *)     included_paths;
    const char               *spec_path;
} BootSpec;

/* =========================================================================
 * PIR Multi-Stream Emitter
 * ========================================================================= */

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} BootStrBuf;

typedef struct {
    const char *bytes;
    size_t      len;
    const char *sym;
    uint64_t    hash;
} BootInternEntry;

typedef struct {
    BootInternEntry *entries;
    uint32_t         len;
    uint32_t         cap;
    uint32_t        *buckets;
    uint32_t         bucket_cap;
} BootInternTable;

typedef struct {
    const char *func_header;
    BootStrBuf  entry_allocas;
    BootStrBuf  func_body;
    bool        terminated;
} PirFuncFrame;

typedef struct {
    PirArena    *arena;
    BootStrBuf   header_buf;   /* target, file decls */
    BootStrBuf   module_buf;   /* types, sigs, externs, globals */
    BootStrBuf   data_buf;     /* interned string/rodata */
    BootStrBuf   funcs_buf;    /* completed function bodies */

    /* Nestable stack of active function frames */
    PIR_VEC(PirFuncFrame) func_stack;

    PirSymSet       decl_once;
    BootInternTable str_interns;
    BootInternTable cstr_interns;
    uint64_t        fresh_counter;
} PirEmitter;

/* =========================================================================
 * Evaluation Context
 * ========================================================================= */

typedef struct BootTableInst {
    const char *name;
    bool        scoped;
    BootMap   **frames;
    uint32_t    depth;
    uint32_t    cap;
} BootTableInst;

typedef struct {
    const char *name;
    const char *val; /* NULL if defined without value */
} BootDefine;

typedef struct BootEvalCtx {
    BootSpec       *spec;
    PirArena        arena;
    PirEmitter      emitter;

    /* Tracked heap containers so destroy frees 100% cleanly under ASan */
    PIR_VEC(BootList *) all_lists;
    PIR_VEC(BootMap *)  all_maps;

    BootTableInst  *tables;
    uint32_t        table_count;
    BootMap        *globals;      /* top-level `var` declarations */

    /* Dynamic context stack (`with ctx(...)`) */
    BootMap       **ctx_stack;
    uint32_t        ctx_depth;
    uint32_t        ctx_cap;

    /* CLI / target environment */
    const char     *target_triple;
    uint32_t        ptr_bytes;
    bool            big_endian;
    const char     *source_file;
    PIR_VEC(const char *) input_files;
    PIR_VEC(BootDefine)   defines;
    PIR_VEC(const char *) search_paths;
    PIR_VEC(const char *) parsed_files;
    uint32_t        next_file_id;
} BootEvalCtx;

/* =========================================================================
 * Public Prototypes
 * ========================================================================= */

/* boot_strbuf helpers (in pir_emit.c) */
void boot_sb_init(BootStrBuf *sb);
void boot_sb_free(BootStrBuf *sb);
void boot_sb_clear(BootStrBuf *sb);
void boot_sb_append_n(BootStrBuf *sb, const char *s, size_t n);
void boot_sb_append(BootStrBuf *sb, const char *s);
void boot_sb_append_c(BootStrBuf *sb, char c);
void boot_sb_appendf(BootStrBuf *sb, const char *fmt, ...);

/* spec_parse.c */
bool      boot_spec_parse(BootSpec *spec, const char *path, const char *src, char *err, size_t err_cap);
BootExpr *boot_spec_parse_expr_str(PirArena *arena, const char *src, char *err, size_t err_cap);
void      boot_spec_destroy(BootSpec *spec);

/* lex.c */
RxNode *boot_rx_compile(PirArena *arena, const char *pat, char *err, size_t err_cap);
bool boot_lex_source(const BootSpec *spec,
                     const BootDefine *defines, uint32_t define_count,
                     const char *filename, uint32_t file_id,
                     const char *src, PirArena *arena,
                     SrcTokenStream *out, char *err, size_t err_cap);
void boot_token_stream_free(SrcTokenStream *ts);

/* parse.c */
bool boot_parse_tokens(BootEvalCtx *ctx, const SrcTokenStream *ts,
                       const char *start_rule, BootVal *out_ast,
                       char *err, size_t err_cap);

/* pir_emit.c */
void pir_emit_init(PirEmitter *em, PirArena *arena);
void pir_emit_destroy(PirEmitter *em);
const char *pir_emit_fresh(PirEmitter *em, const char *prefix);
void pir_emit_module_text(PirEmitter *em, const char *text);
bool pir_emit_decl_once(PirEmitter *em, const char *key, const char *text);
const char *pir_emit_intern_str(PirEmitter *em, const char *bytes, size_t len, bool nul_term);
void pir_emit_func_begin(PirEmitter *em, const char *header);
void pir_emit_func_end(PirEmitter *em);
const char *pir_emit_alloca_entry(PirEmitter *em, const char *pir_ty, int64_t align);
const char *pir_emit_alloca_bytes(PirEmitter *em, int64_t nbytes, int64_t align);
void pir_emit_inst_text(PirEmitter *em, const char *text);
void pir_emit_label(PirEmitter *em, const char *lbl);
void pir_emit_fallthrough(PirEmitter *em, const char *lbl);
bool pir_emit_is_terminated(const PirEmitter *em);
void pir_emit_write_module(const PirEmitter *em, FILE *out);

/* eval.c */
int32_t boot_builtin_lookup(const char *name);
void boot_eval_init(BootEvalCtx *ctx, BootSpec *spec);
void boot_eval_destroy(BootEvalCtx *ctx);
void boot_eval_add_define(BootEvalCtx *ctx, const char *name, const char *val);
void boot_eval_add_search_path(BootEvalCtx *ctx, const char *dir);
void boot_eval_add_input_file(BootEvalCtx *ctx, const char *path);
void boot_eval_set_target(BootEvalCtx *ctx, const char *triple);

BootVal   boot_val_nil(void);
BootVal   boot_val_bool(bool b);
BootVal   boot_val_int(int64_t i);
BootVal   boot_val_float(double f);
BootVal   boot_val_str(const char *s);
BootVal   boot_val_str_n(const char *s, size_t len);
BootList *boot_list_new(BootEvalCtx *ctx);
void      boot_list_push(BootList *l, BootVal v);
BootMap  *boot_map_new(BootEvalCtx *ctx);
bool      boot_map_get(const BootMap *m, const char *key, BootVal *out);
void      boot_map_set(BootMap *m, const char *key, BootVal val);
bool      boot_map_del(BootMap *m, const char *key);
BootNode *boot_node_new(BootEvalCtx *ctx, const char *tag, uint32_t arg_count,
                        uint32_t file_id, uint32_t line, uint32_t col);

bool boot_eval_action(BootEvalCtx *ctx, const BootExpr *expr,
                      const BootMap *bindings,
                      uint32_t file_id, uint32_t line, uint32_t col,
                      BootVal *out, char *err, size_t err_cap);
bool boot_run_pipeline(BootEvalCtx *ctx, BootVal root_ast, char *err, size_t err_cap);
void boot_dump_val(const BootVal *v, FILE *out, int indent);

#endif /* PIR_BOOT_H */
