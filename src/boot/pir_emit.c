/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Core IL -> PIR v1.0.0 HIR emitter.
 * Strictly targets PIR v1.0.0 (docs/PIR.md) with zero version bumps.
 */

#include "boot/boot.h"

#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================================= */
/* Growable String Buffer (for collecting data/externs before functions)     */
/* ========================================================================= */

typedef struct StrBuf {
    char *data;
    size_t len;
    size_t cap;
} StrBuf;

static void sb_init(StrBuf *sb) {
    sb->cap = 1024;
    sb->len = 0;
    sb->data = (char *)malloc(sb->cap);
    if (!sb->data) abort();
    sb->data[0] = '\0';
}

static void sb_free(StrBuf *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

static void sb_printf(StrBuf *sb, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need <= 0) return;
    while (sb->len + (size_t)need + 1 > sb->cap) {
        sb->cap *= 2;
        sb->data = (char *)realloc(sb->data, sb->cap);
        if (!sb->data) abort();
    }
    va_start(ap, fmt);
    vsnprintf(sb->data + sb->len, sb->cap - sb->len, fmt, ap);
    va_end(ap);
    sb->len += (size_t)need;
}

/* ========================================================================= */
/* Emitter State                                                             */
/* ========================================================================= */

typedef struct StrLitEntry {
    const char *text;
    size_t len;
    const char *sym;
} StrLitEntry;

typedef struct SigEntry {
    const char *body;
    const char *sym;
} SigEntry;

typedef struct LoopTarget {
    const char *label;
    bool is_loop;
    bool is_switch;
    uint32_t break_blk;
    uint32_t cont_blk;
    uint32_t defer_base;
} LoopTarget;

typedef struct GotoLabel {
    const char *name;
    uint32_t blk_id;
    uint32_t scope_depth;
} GotoLabel;

typedef struct CatchTarget {
    uint32_t catch_blk;
    uint32_t defer_base;
} CatchTarget;

typedef struct DeferEntry {
    Node *stmt;
    uint32_t scope_depth;
    Scope *scope;
} DeferEntry;

typedef struct FallthroughTarget {
    uint32_t target_blk;
    uint32_t defer_base;
} FallthroughTarget;

typedef struct PirEmit {
    PmlSpec *spec;
    SemaCtx *sema;
    FILE *err;
    bool failed;

    StrBuf types_buf;
    StrBuf sigs_buf;
    StrBuf data_buf;
    StrBuf externs_buf;
    StrBuf funcs_buf;
    StrBuf asms_buf;
    StrBuf cur_alloca_buf;  /* Hoisted entry-block allocas */
    StrBuf cur_body_buf;

    StrLitEntry *str_lits;
    uint32_t n_str_lits;
    uint32_t cap_str_lits;

    SigEntry *sigs;
    uint32_t n_sigs;
    uint32_t cap_sigs;

    const char **declared_externs;
    uint32_t n_declared_externs;
    uint32_t cap_declared_externs;

    const char **emitted_slice_types;
    uint32_t n_emitted_slice_types;

    const char **emitted_anon_types;
    uint32_t n_emitted_anon_types;

    uint32_t next_reg;
    uint32_t next_blk;
    bool block_terminated;

    /* Current function return info */
    Type *cur_ret_ty;
    bool cur_ret_is_agg;
    const char *cur_ret_buf_reg;
    bool uses_cli_args;
    bool uses_exceptions;

    /* Control flow, exception catch, & defer stacks */
    LoopTarget loops[64];
    uint32_t nloops;
    CatchTarget catches[32];
    uint32_t ncatches;
    DeferEntry defers[128];
    uint32_t ndefers;
    uint32_t scope_depth;

    /* Function-local goto labels & switch fallthrough targets */
    GotoLabel goto_labels[128];
    uint32_t n_goto_labels;
    FallthroughTarget switch_fallthrough[32];
    uint32_t n_switch_fallthrough;
} PirEmit;

typedef struct Val {
    const char *reg;    /* SSA reg name "%v0" (or ptr to memory for aggregates) */
    Type *ty;
    bool is_addr;       /* true if `reg` holds address of aggregate */
    uint64_t align;     /* 0 means use natural ty->align; 1 for packed struct fields */
} Val;

static bool is_str_pascal_type(const Type *t) {
    return t && t->kind == TY_STRING && t->size == 256 && t->align == 1;
}

static bool is_str_slice_type(const Type *t) {
    return t && t->kind == TY_STRING && t->align > 1 && t->size > t->align;
}

static bool is_agg_type(const Type *t) {
    if (!t) return false;
    if (t->kind == TY_STRUCT || t->kind == TY_UNION || t->kind == TY_ARRAY || t->kind == TY_SLICE) {
        return true;
    }
    if (is_str_slice_type(t) || is_str_pascal_type(t)) return true;
    return false;
}

static bool is_int_like(const Type *t) {
    return t && (t->kind == TY_INT || t->kind == TY_IPTR || t->kind == TY_ENUM || t->kind == TY_BOOL);
}

static const char *fresh_reg(PirEmit *e) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%%v%u", e->next_reg++);
    return intern_s(&e->spec->intern, buf);
}

static uint32_t fresh_blk(PirEmit *e) {
    return e->next_blk++;
}

static void emit_label(PirEmit *e, uint32_t bid) {
    sb_printf(&e->cur_body_buf, "L%u:\n", bid);
    e->block_terminated = false;
}

static const char *cabi_param_ext_attr(const Type *t) {
    if (!t) return "";
    if (t->kind == TY_BOOL) return " zeroext";
    if ((t->kind == TY_INT || t->kind == TY_ENUM) && (t->bits == 8 || t->bits == 16 || t->bits == 32)) {
        return t->is_signed ? " signext" : " zeroext";
    }
    return "";
}

static const char *cabi_ret_ext_attr(const Type *t) {
    if (!t) return "";
    if (t->kind == TY_BOOL) return ", zeroext";
    if ((t->kind == TY_INT || t->kind == TY_ENUM) && (t->bits == 8 || t->bits == 16 || t->bits == 32)) {
        return t->is_signed ? ", signext" : ", zeroext";
    }
    return "";
}

static void fmt_cast_op(const char *reg, const char *src_p, char *buf, size_t sz) {
    if (reg && reg[0] != '%') {
        snprintf(buf, sz, "%s: %s", reg, src_p);
    } else {
        snprintf(buf, sz, "%s", reg ? reg : "0");
    }
}

static const char *pir_scalar_type(const PirEmit *e, const Type *t) {
    (void)e;
    if (!t) return "i32";
    switch (t->kind) {
    case TY_VOID:   return "void";
    case TY_BOOL:   return "i8";
    case TY_ENUM:
    case TY_INT:
        if (t->bits == 8) return "i8";
        if (t->bits == 16) return "i16";
        if (t->bits == 64) return "i64";
        if (t->bits == 128) return "i128";
        return "i32";
    case TY_IPTR:   return "iptr";
    case TY_FLOAT:
        if (t->bits == 16) return "f16";
        return (t->bits == 32) ? "f32" : "f64";
    case TY_PTR:
    case TY_FUNC:   return "ptr";
    case TY_STRING:
        return "ptr";
    case TY_ARRAY:
    case TY_SLICE:
    case TY_STRUCT:
    case TY_UNION:
        return "ptr";
    }
    return "ptr";
}

static void format_pir_type_sb(PirEmit *e, const Type *t, StrBuf *sb);

static const char *ensure_slice_type_for_elem(PirEmit *e, const Type *elem_ty) {
    StrBuf elem_s;
    sb_init(&elem_s);
    format_pir_type_sb(e, elem_ty, &elem_s);
    StrBuf tname;
    sb_init(&tname);
    sb_printf(&tname, "__slice_");
    for (size_t i = 0; i < elem_s.len; i++) {
        char ch = elem_s.data[i];
        sb_printf(&tname, "%c", isalnum((unsigned char)ch) ? ch : '_');
    }
    const char *in = intern_n(&e->spec->intern, tname.data, tname.len);
    sb_free(&elem_s);
    sb_free(&tname);
    for (uint32_t i = 0; i < e->n_emitted_slice_types; i++) {
        if (e->emitted_slice_types[i] == in) return in;
    }
    const char **arr = (const char **)boot_arena_alloc(
        &e->spec->arena, sizeof(const char *) * (e->n_emitted_slice_types + 1), _Alignof(const char *));
    if (e->n_emitted_slice_types > 0) {
        memcpy(arr, e->emitted_slice_types, sizeof(const char *) * e->n_emitted_slice_types);
    }
    arr[e->n_emitted_slice_types++] = in;
    e->emitted_slice_types = arr;
    sb_printf(&e->types_buf, ".type @%s, struct\n    .field ptr\n    .field iptr\n.endtype\n", in);
    return in;
}

static const char *ensure_slice_type(PirEmit *e, const Type *slice_ty) {
    return ensure_slice_type_for_elem(e, slice_ty->elem ? slice_ty->elem : e->sema->ty_u8);
}

static bool is_anon_type_name(const char *nm) {
    if (!nm) return false;
    return strncmp(nm, "__tuple_", 8) == 0 ||
           strncmp(nm, "__anon_s_", 9) == 0 ||
           strncmp(nm, "__anon_u_", 9) == 0;
}

static void ensure_anon_type_emitted(PirEmit *e, const Type *st) {
    if (!st || !st->name || !is_anon_type_name(st->name)) return;
    for (uint32_t i = 0; i < e->n_emitted_anon_types; i++) {
        if (e->emitted_anon_types[i] == st->name || strcmp(e->emitted_anon_types[i], st->name) == 0) {
            return;
        }
    }
    const char **arr = (const char **)boot_arena_alloc(
        &e->spec->arena, sizeof(const char *) * (e->n_emitted_anon_types + 1), _Alignof(const char *));
    if (e->n_emitted_anon_types > 0) {
        memcpy(arr, e->emitted_anon_types, sizeof(const char *) * e->n_emitted_anon_types);
    }
    arr[e->n_emitted_anon_types++] = st->name;
    e->emitted_anon_types = arr;

    StrBuf line;
    sb_init(&line);
    const char *kind_kw = (st->kind == TY_UNION) ? "union" : (st->is_packed ? "packed" : "struct");
    sb_printf(&line, ".type @%s, %s\n", st->name, kind_kw);
    for (uint32_t k = 0; k < st->nfields; k++) {
        sb_printf(&line, "    .field ");
        format_pir_type_sb(e, st->fields[k].ty, &line);
        sb_printf(&line, "\n");
    }
    sb_printf(&line, ".endtype\n");
    sb_printf(&e->types_buf, "%s", line.data);
    sb_free(&line);
}

static void format_pir_type_sb(PirEmit *e, const Type *t, StrBuf *sb) {
    if (!t) { sb_printf(sb, "i32"); return; }
    switch (t->kind) {
    case TY_STRUCT:
    case TY_UNION:
        ensure_anon_type_emitted(e, t);
        sb_printf(sb, "@%s", t->name ? t->name : "Anon");
        return;
    case TY_ARRAY:
        sb_printf(sb, "array(%" PRId64 ", ", t->arr_len);
        format_pir_type_sb(e, t->elem, sb);
        sb_printf(sb, ")");
        return;
    case TY_SLICE: {
        const char *sn = ensure_slice_type(e, t);
        sb_printf(sb, "@%s", sn);
        return;
    }
    case TY_STRING:
        if (is_str_slice_type(t)) {
            const char *sn = ensure_slice_type_for_elem(e, e->sema->ty_u8);
            sb_printf(sb, "@%s", sn);
            return;
        }
        if (is_str_pascal_type(t)) {
            sb_printf(sb, "array(256, i8)");
            return;
        }
        sb_printf(sb, "ptr");
        return;
    case TY_VOID:
    case TY_BOOL:
    case TY_INT:
    case TY_IPTR:
    case TY_FLOAT:
    case TY_PTR:
    case TY_ENUM:
    case TY_FUNC:
        sb_printf(sb, "%s", pir_scalar_type(e, t));
        return;
    }
}

/* PIR `elem_ptr array(N, T), %base, %idx` strides by sizeof(T) rather than
 * sizeof(array(N, T)). When indexing elements that are themselves arrays
 * (e.g. 2D arrays), wrap the element type in array(1, <elem>) so PIR computes
 * the full inner-array byte stride. */
static void format_elem_ptr_type_sb(PirEmit *e, const Type *el, StrBuf *sb) {
    if (el && el->kind == TY_ARRAY) {
        sb_printf(sb, "array(1, ");
        format_pir_type_sb(e, el, sb);
        sb_printf(sb, ")");
    } else {
        format_pir_type_sb(e, el, sb);
    }
}

static void emit_pir_params_and_ret(PirEmit *e, StrBuf *sb, const Type *ft,
                                    bool is_c_abi, const char *param_prefix,
                                    bool synth_main_args, bool define_in_sema) {
    bool agg_ret = is_agg_type(ft->ret);
    sb_printf(sb, "(");
    uint32_t pidx = 0;
    if (synth_main_args) {
        sb_printf(sb, "%%__argc: i32%s, %%__argv: ptr", is_c_abi ? " signext" : "");
        pidx = 2;
    }
    if (agg_ret) {
        if (pidx++ > 0) sb_printf(sb, ", ");
        if (param_prefix) sb_printf(sb, "%%__ret: ");
        if (is_c_abi) {
            sb_printf(sb, "retbuf(");
            format_pir_type_sb(e, ft->ret, sb);
            sb_printf(sb, ")");
        } else {
            sb_printf(sb, "ptr");
        }
    }
    for (uint32_t k = 0; k < ft->nparams; k++) {
        if (pidx++ > 0) sb_printf(sb, ", ");
        const char *ipname = NULL;
        if (param_prefix) {
            ipname = intern_fmt(&e->spec->intern, "%s%u", param_prefix, k);
            sb_printf(sb, "%s: ", ipname);
        }
        Type *pty = ft->params[k].ty;
        if (ft->params[k].by_ref) {
            sb_printf(sb, "ptr");
            if (define_in_sema) {
                SymEntry *pe = sema_define(e->sema, ft->params[k].name, SYM_PARAM, pty);
                pe->is_byref = true;
                pe->pir_name = ipname;
            }
        } else if (is_agg_type(pty)) {
            if (is_c_abi) {
                sb_printf(sb, "byval(");
                format_pir_type_sb(e, pty, sb);
                sb_printf(sb, ")");
            } else {
                sb_printf(sb, "ptr");
            }
            if (define_in_sema) {
                SymEntry *pe = sema_define(e->sema, ft->params[k].name, SYM_PARAM, pty);
                pe->pir_name = ipname;
            }
        } else {
            sb_printf(sb, "%s%s", pir_scalar_type(e, pty),
                      is_c_abi ? cabi_param_ext_attr(pty) : "");
            if (define_in_sema) {
                /* Spill scalar param into entry-block alloca so it is assignable (e.g. Pascal params) */
                sema_compute_layout(e->sema, pty);
                const char *slot = fresh_reg(e);
                const char *pt = pir_scalar_type(e, pty);
                sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                          slot, pt, pty->align ? pty->align : 1);
                sb_printf(&e->cur_body_buf, "    store.%s %s, %s, align %" PRIu64 "\n",
                          pt, ipname, slot, pty->align ? pty->align : 1);
                SymEntry *pe = sema_define(e->sema, ft->params[k].name, SYM_PARAM, pty);
                pe->pir_name = slot;
            }
        }
    }
    if (ft->is_varargs) {
        if (pidx > 0) sb_printf(sb, ", ");
        sb_printf(sb, "...");
    }
    sb_printf(sb, ") : %s, cc \"%s\"%s",
              agg_ret ? "void" : pir_scalar_type(e, ft->ret),
              is_c_abi ? "c" : "internal",
              (!agg_ret && is_c_abi) ? cabi_ret_ext_attr(ft->ret) : "");
}

static const char *ensure_pir_sig(PirEmit *e, const Type *ft) {
    StrBuf sb;
    sb_init(&sb);
    emit_pir_params_and_ret(e, &sb, ft, ft->cc == CC_C, NULL, false, false);

    for (uint32_t i = 0; i < e->n_sigs; i++) {
        if (strcmp(e->sigs[i].body, sb.data) == 0) {
            const char *sym = e->sigs[i].sym;
            sb_free(&sb);
            return sym;
        }
    }
    if (e->n_sigs >= e->cap_sigs) {
        e->cap_sigs = e->cap_sigs ? e->cap_sigs * 2 : 16;
        e->sigs = (SigEntry *)realloc(e->sigs, sizeof(SigEntry) * e->cap_sigs);
        if (!e->sigs) abort();
    }
    char sym[32];
    snprintf(sym, sizeof(sym), "__sig_%u", e->n_sigs);
    const char *isym = intern_s(&e->spec->intern, sym);
    e->sigs[e->n_sigs].body = intern_s(&e->spec->intern, sb.data);
    e->sigs[e->n_sigs].sym = isym;
    e->n_sigs++;
    sb_printf(&e->sigs_buf, ".sig @%s %s\n", isym, sb.data);
    sb_free(&sb);
    return isym;
}

static bool has_extern_sym(const PirEmit *e, const char *sym) {
    for (uint32_t i = 0; i < e->n_declared_externs; i++) {
        if (strcmp(e->declared_externs[i], sym) == 0) return true;
    }
    return false;
}

static void mark_extern_sym(PirEmit *e, const char *sym) {
    if (has_extern_sym(e, sym)) return;
    if (e->n_declared_externs >= e->cap_declared_externs) {
        e->cap_declared_externs = e->cap_declared_externs ? e->cap_declared_externs * 2 : 32;
        e->declared_externs = (const char **)realloc(
            e->declared_externs, sizeof(const char *) * e->cap_declared_externs);
        if (!e->declared_externs) abort();
    }
    e->declared_externs[e->n_declared_externs++] = intern_s(&e->spec->intern, sym);
}

static void ensure_libc_extern(PirEmit *e, const char *sym, const char *decl) {
    if (has_extern_sym(e, sym)) return;
    mark_extern_sym(e, sym);
    sb_printf(&e->externs_buf, "%s\n", decl);
}

static const char *intern_str_lit_n(PirEmit *e, const char *text, size_t len) {
    if (!text) { text = ""; len = 0; }
    for (uint32_t i = 0; i < e->n_str_lits; i++) {
        if (e->str_lits[i].len == len &&
            (len == 0 || memcmp(e->str_lits[i].text, text, len) == 0)) {
            return e->str_lits[i].sym;
        }
    }
    if (e->n_str_lits >= e->cap_str_lits) {
        e->cap_str_lits = e->cap_str_lits ? e->cap_str_lits * 2 : 32;
        e->str_lits = (StrLitEntry *)realloc(e->str_lits, sizeof(StrLitEntry) * e->cap_str_lits);
        if (!e->str_lits) abort();
    }
    char sym[32];
    snprintf(sym, sizeof(sym), "__str_%u", e->n_str_lits);
    const char *isym = intern_s(&e->spec->intern, sym);
    e->str_lits[e->n_str_lits].text = intern_n(&e->spec->intern, text, len);
    e->str_lits[e->n_str_lits].len = len;
    e->str_lits[e->n_str_lits].sym = isym;
    e->n_str_lits++;

    sb_printf(&e->data_buf, ".rodata @%s, align 1\n    .bytes \"", isym);
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\n') sb_printf(&e->data_buf, "\\n");
        else if (c == '\r') sb_printf(&e->data_buf, "\\r");
        else if (c == '\t') sb_printf(&e->data_buf, "\\t");
        else if (c == '\\') sb_printf(&e->data_buf, "\\\\");
        else if (c == '"') sb_printf(&e->data_buf, "\\\"");
        else if (c < 0x20 || c >= 0x7f) sb_printf(&e->data_buf, "\\x%02x", c);
        else sb_printf(&e->data_buf, "%c", (char)c);
    }
    sb_printf(&e->data_buf, "\", 0\n.enddata\n");
    return isym;
}

static const char *intern_str_lit(PirEmit *e, const char *text) {
    if (!text) return intern_str_lit_n(e, "", 0);
    return intern_str_lit_n(e, text, strlen(text));
}

static void str_node_text_len(const Node *n, const char **out_s, size_t *out_len) {
    const Node *sn = (n && n->kind == NODE_STR) ? n :
                     (n && n->nkids > 0 && n->kids[0] ? n->kids[0] : NULL);
    const char *s = (sn && sn->tag) ? sn->tag : "";
    size_t len = (sn && sn->ival > 0) ? (size_t)sn->ival : strlen(s);
    *out_s = s;
    *out_len = len;
}

static Val emit_slice_pack(PirEmit *e, Type *slice_or_str_ty,
                           const char *ptr_reg, const char *len_iptr_reg) {
    const char *sn = (slice_or_str_ty->kind == TY_SLICE)
                     ? ensure_slice_type(e, slice_or_str_ty)
                     : ensure_slice_type_for_elem(e, e->sema->ty_u8);
    const char *slot = fresh_reg(e);
    const char *f0 = fresh_reg(e);
    const char *f1 = fresh_reg(e);
    sb_printf(&e->cur_alloca_buf, "    %s = alloca @%s, align %u\n", slot, sn, e->sema->ptr_bytes);
    sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", f0, sn, slot);
    sb_printf(&e->cur_body_buf, "    store.ptr %s, %s, align %u\n", ptr_reg, f0, e->sema->ptr_bytes);
    sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", f1, sn, slot);
    sb_printf(&e->cur_body_buf, "    store.iptr %s, %s, align %u\n", len_iptr_reg, f1, e->sema->ptr_bytes);
    return (Val){ slot, slice_or_str_ty, true, 0 };
}

static void emit_slice_unpack(PirEmit *e, Val v, const char **out_ptr, const char **out_len_iptr) {
    const char *sn = (v.ty && v.ty->kind == TY_SLICE)
                     ? ensure_slice_type(e, v.ty)
                     : ensure_slice_type_for_elem(e, e->sema->ty_u8);
    if (out_ptr) {
        const char *pp = fresh_reg(e);
        const char *pr = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", pp, sn, v.reg);
        sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align %u\n", pr, pp, e->sema->ptr_bytes);
        *out_ptr = pr;
    }
    if (out_len_iptr) {
        const char *lp = fresh_reg(e);
        const char *lr = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", lp, sn, v.reg);
        sb_printf(&e->cur_body_buf, "    %s = load.iptr %s, align %u\n", lr, lp, e->sema->ptr_bytes);
        *out_len_iptr = lr;
    }
}

static bool ci_eq(const PirEmit *e, const char *a, const char *b) {
    (void)e;
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* ========================================================================= */
/* Conversion & Coercion Helpers                                             */
/* ========================================================================= */

static uint32_t pir_int_like_bits(const PirEmit *e, const Type *t) {
    if (!t) return 32;
    if (t->kind == TY_BOOL) return 8;
    if (t->kind == TY_IPTR) return e->sema->ptr_bytes ? e->sema->ptr_bytes * 8 : 64;
    if (t->kind == TY_ENUM || t->kind == TY_INT) return t->bits ? t->bits : 32;
    return 32;
}

static Val emit_coerce(PirEmit *e, Val v, Type *dst) {
    if (!dst || !v.ty) return v;
    if (v.ty == dst) return v;

    /* Array-to-pointer decay when policy `array_decay = true` */
    if (e->spec->policy.array_decay && v.ty->kind == TY_ARRAY) {
        if (dst->kind == TY_PTR ||
            (dst->kind == TY_STRING && !is_str_slice_type(dst) && !is_str_pascal_type(dst))) {
            return (Val){ v.reg, dst, false, 0 };
        }
        if (dst->kind == TY_BOOL) {
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = cmp_ne.ptr %s, null\n", r, v.reg);
            return (Val){ r, dst, false, 0 };
        }
    }

    if (is_agg_type(dst) || is_agg_type(v.ty)) return v;

    const char *src_p = pir_scalar_type(e, v.ty);
    const char *dst_p = pir_scalar_type(e, dst);

    /* Any scalar -> Bool (must run before same-width short-circuit so i8 -> Bool normalizes) */
    if (dst->kind == TY_BOOL) {
        if (is_int_like(v.ty)) {
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = cmp_ne.%s %s, 0\n", r, src_p, v.reg);
            return (Val){ r, dst, false, 0 };
        }
        if (v.ty->kind == TY_PTR || (v.ty->kind == TY_STRING && !is_str_slice_type(v.ty)) ||
            v.ty->kind == TY_FUNC) {
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = cmp_ne.ptr %s, null\n", r, v.reg);
            return (Val){ r, dst, false, 0 };
        }
        if (v.ty->kind == TY_FLOAT) {
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = fcmp_une.%s %s, 0.0\n", r, src_p, v.reg);
            return (Val){ r, dst, false, 0 };
        }
    }

    if (strcmp(src_p, dst_p) == 0) {
        Val r = v;
        r.ty = dst;
        return r;
    }

    char cast_op[96];
    fmt_cast_op(v.reg, src_p, cast_op, sizeof(cast_op));

    /* Int -> Int / IPtr */
    if (is_int_like(v.ty) && is_int_like(dst)) {
        const char *r = fresh_reg(e);
        if (v.ty->kind == TY_IPTR || dst->kind == TY_IPTR) {
            const char *op = (v.ty->kind == TY_BOOL || !v.ty->is_signed) ? "icvt_u" : "icvt_s";
            sb_printf(&e->cur_body_buf, "    %s = %s.%s %s\n", r, op, dst_p, cast_op);
            return (Val){ r, dst, false, 0 };
        }
        uint32_t sbits = pir_int_like_bits(e, v.ty);
        uint32_t dbits = pir_int_like_bits(e, dst);
        if (dbits > sbits) {
            const char *op = (v.ty->kind == TY_BOOL || !v.ty->is_signed) ? "zext" : "sext";
            sb_printf(&e->cur_body_buf, "    %s = %s.%s %s\n", r, op, dst_p, cast_op);
        } else if (dbits < sbits) {
            sb_printf(&e->cur_body_buf, "    %s = trunc.%s %s\n", r, dst_p, cast_op);
        } else {
            return (Val){ v.reg, dst, false, 0 };
        }
        return (Val){ r, dst, false, 0 };
    }

    /* Int -> Float */
    if (is_int_like(v.ty) && dst->kind == TY_FLOAT) {
        const char *r = fresh_reg(e);
        const char *op = (v.ty->kind == TY_BOOL || !v.ty->is_signed) ? "uitofp" : "sitofp";
        sb_printf(&e->cur_body_buf, "    %s = %s.%s %s\n", r, op, dst_p, cast_op);
        return (Val){ r, dst, false, 0 };
    }

    /* Float -> Int (saturating by default in PIR v1.0.0) */
    if (v.ty->kind == TY_FLOAT && is_int_like(dst)) {
        const char *r = fresh_reg(e);
        const char *op = dst->is_signed ? "fptosi" : "fptoui";
        sb_printf(&e->cur_body_buf, "    %s = %s.%s %s\n", r, op, dst_p, cast_op);
        return (Val){ r, dst, false, 0 };
    }

    /* Float -> Float */
    if (v.ty->kind == TY_FLOAT && dst->kind == TY_FLOAT) {
        const char *r = fresh_reg(e);
        const char *op = (dst->bits > v.ty->bits) ? "fpext" : "fptrunc";
        sb_printf(&e->cur_body_buf, "    %s = %s.%s %s\n", r, op, dst_p, cast_op);
        return (Val){ r, dst, false, 0 };
    }

    /* Single-char string -> u8 (CHAR) coercion (Oberon/Pascal 1-char string literals) */
    if (v.ty->kind == TY_STRING && !is_str_slice_type(v.ty) &&
        dst->kind == TY_INT && dst->bits == 8 && !dst->is_signed) {
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = load.i8 %s, align 1\n", r, v.reg);
        return (Val){ r, dst, false, 0 };
    }

    /* Ptr <-> Int */
    if ((v.ty->kind == TY_PTR || (v.ty->kind == TY_STRING && !is_str_slice_type(v.ty)) ||
         v.ty->kind == TY_FUNC) && is_int_like(dst)) {
        uint32_t dbits = pir_int_like_bits(e, dst);
        bool direct_ok = (dst->kind == TY_IPTR ||
                          ((dst->kind == TY_INT || dst->kind == TY_ENUM) && (dbits == 32 || dbits == 64)));
        if (direct_ok) {
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = ptrtoint.%s %s\n", r, dst_p, cast_op);
            return (Val){ r, dst, false, 0 };
        }
        const char *ip = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = ptrtoint.iptr %s\n", ip, cast_op);
        return emit_coerce(e, (Val){ ip, e->sema->ty_iptr_u, false, 0 }, dst);
    }
    if (is_int_like(v.ty) &&
        (dst->kind == TY_PTR || (dst->kind == TY_STRING && !is_str_slice_type(dst)) ||
         dst->kind == TY_FUNC)) {
        uint32_t sbits = pir_int_like_bits(e, v.ty);
        bool direct_ok = (v.ty->kind == TY_IPTR ||
                          ((v.ty->kind == TY_INT || v.ty->kind == TY_ENUM) && (sbits == 32 || sbits == 64)));
        if (direct_ok) {
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = inttoptr.ptr %s\n", r, cast_op);
            return (Val){ r, dst, false, 0 };
        }
        Val ip = emit_coerce(e, v, (v.ty->kind == TY_BOOL || !v.ty->is_signed)
                                   ? e->sema->ty_iptr_u : e->sema->ty_iptr_s);
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = inttoptr.ptr %s\n", r, ip.reg);
        return (Val){ r, dst, false, 0 };
    }

    return (Val){ v.reg, dst, v.is_addr, 0 };
}

static const char *emit_idx_i64(PirEmit *e, Val idx) {
    Val c = emit_coerce(e, idx, e->sema->ty_i64);
    return c.reg;
}

static const char *arith_ovf_flag(const PirEmit *e, const Type *t) {
    switch (e->spec->policy.int_overflow) {
    case OVF_WRAP:   return "";
    case OVF_TRAP:   return t->is_signed ? " [trap_s]" : " [trap_u]";
    case OVF_UNSAFE: return t->is_signed ? " [unsafe_s]" : " [unsafe_u]";
    }
    return "";
}

static const char *div_flag(const PirEmit *e, bool is_signed) {
    switch (e->spec->policy.int_div) {
    case OVF_TRAP:   return "";
    case OVF_WRAP:   return is_signed ? " [wrap]" : "";
    case OVF_UNSAFE: return " [unsafe]";
    }
    return "";
}

static const char *shift_flag(const PirEmit *e) {
    switch (e->spec->policy.shift_oob) {
    case SHIFT_MASK:   return "";
    case SHIFT_TRAP:   return " [trap]";
    case SHIFT_UNSAFE: return " [unsafe]";
    }
    return "";
}

/* ========================================================================= */
/* Expression & LValue Emission                                              */
/* ========================================================================= */

static Val emit_expr(PirEmit *e, Node *n);
static Val emit_lvalue(PirEmit *e, Node *n);
static void emit_stmt(PirEmit *e, Node *n);
static void emit_defers_down_to(PirEmit *e, uint32_t target_count);
static void emit_pascal_str_unpack(PirEmit *e, Val s, const char **out_data_ptr, const char **out_len_i64);

static const char *emit_call_malloc_iptr(PirEmit *e, const char *n_iptr) {
    ensure_libc_extern(e, "malloc", ".proc extern @malloc (%n: iptr) : ptr, cc \"c\"");
    const char *r = fresh_reg(e);
    sb_printf(&e->cur_body_buf, "    %s = call @malloc(%s)\n", r, n_iptr);
    return r;
}

static const char *emit_call_malloc_val(PirEmit *e, Val n_val) {
    Val ni = emit_coerce(e, n_val, e->sema->ty_iptr_u);
    return emit_call_malloc_iptr(e, ni.reg);
}

static const char *emit_call_strlen_iptr(PirEmit *e, const char *s_ptr) {
    ensure_libc_extern(e, "strlen", ".proc extern @strlen (%s: ptr) : iptr, cc \"c\"");
    const char *r = fresh_reg(e);
    sb_printf(&e->cur_body_buf, "    %s = call @strlen(%s)\n", r, s_ptr);
    return r;
}

static const char *emit_call_strlen_i64(PirEmit *e, const char *s_ptr) {
    const char *li = emit_call_strlen_iptr(e, s_ptr);
    return emit_coerce(e, (Val){ li, e->sema->ty_iptr_u, false, 0 }, e->sema->ty_i64).reg;
}

static const char *emit_call_memcmp_val(PirEmit *e, const char *a_ptr, const char *b_ptr, Val n_val) {
    ensure_libc_extern(e, "memcmp", ".proc extern @memcmp (%a: ptr, %b: ptr, %n: iptr) : i32, cc \"c\", signext");
    Val ni = emit_coerce(e, n_val, e->sema->ty_iptr_u);
    const char *r = fresh_reg(e);
    sb_printf(&e->cur_body_buf, "    %s = call @memcmp(%s, %s, %s)\n", r, a_ptr, b_ptr, ni.reg);
    return r;
}

static Val emit_pascal_str_pack(PirEmit *e, const char *src_ptr, Val len_val) {
    const char *slot = fresh_reg(e);
    sb_printf(&e->cur_alloca_buf, "    %s = alloca array(256, i8), align 1\n", slot);
    sb_printf(&e->cur_body_buf, "    memset %s, 0, 256, align 1\n", slot);
    Val l64 = emit_coerce(e, len_val, e->sema->ty_i64);
    const char *nonneg = fresh_reg(e);
    const char *clamped = fresh_reg(e);
    const char *clen8 = fresh_reg(e);
    const char *dp = fresh_reg(e);
    sb_printf(&e->cur_body_buf, "    %s = max_s.i64 %s, 0\n", nonneg, l64.reg);
    sb_printf(&e->cur_body_buf, "    %s = min_s.i64 %s, 255\n", clamped, nonneg);
    sb_printf(&e->cur_body_buf, "    %s = trunc.i8 %s\n", clen8, clamped);
    sb_printf(&e->cur_body_buf, "    store.i8 %s, %s, align 1\n", clen8, slot);
    sb_printf(&e->cur_body_buf, "    %s = ptr_add.iptr %s, 1\n", dp, slot);
    Val clen_iptr = emit_coerce(e, (Val){ clamped, e->sema->ty_i64, false, 0 }, e->sema->ty_iptr_u);
    sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %s, align 1\n", dp, src_ptr, clen_iptr.reg);
    return (Val){ slot, e->sema->ty_string, true, 1 };
}

static const char *emit_pascal_str_to_cstr(PirEmit *e, Val s) {
    const char *dp = NULL, *l64 = NULL;
    emit_pascal_str_unpack(e, s, &dp, &l64);
    const char *tmp = fresh_reg(e);
    sb_printf(&e->cur_alloca_buf, "    %s = alloca array(257, i8), align 1\n", tmp);
    Val l_iptr = emit_coerce(e, (Val){ l64, e->sema->ty_i64, false, 0 }, e->sema->ty_iptr_u);
    sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %s, align 1\n", tmp, dp, l_iptr.reg);
    const char *endp = fresh_reg(e);
    sb_printf(&e->cur_body_buf, "    %s = ptr_add.iptr %s, %s\n", endp, tmp, l_iptr.reg);
    sb_printf(&e->cur_body_buf, "    store.i8 0, %s, align 1\n", endp);
    return tmp;
}

static Val emit_load_from_addr_align(PirEmit *e, const char *ptr_reg, Type *ty, uint64_t align_override) {
    if (is_agg_type(ty)) {
        return (Val){ ptr_reg, ty, true, align_override };
    }
    sema_compute_layout(e->sema, ty);
    uint64_t al = align_override ? align_override : (ty->align ? ty->align : 1);
    const char *r = fresh_reg(e);
    sb_printf(&e->cur_body_buf, "    %s = load.%s %s, align %" PRIu64 "\n",
              r, pir_scalar_type(e, ty), ptr_reg, al);
    return (Val){ r, ty, false, 0 };
}

static Val emit_load_from_addr(PirEmit *e, const char *ptr_reg, Type *ty) {
    return emit_load_from_addr_align(e, ptr_reg, ty, 0);
}

static void emit_store_to_addr_align(PirEmit *e, const char *ptr_reg, Type *dst_ty, Val rhs, uint64_t align_override) {
    sema_compute_layout(e->sema, dst_ty);
    uint64_t al = align_override ? align_override : (dst_ty->align ? dst_ty->align : 1);
    /* Fixed char array <- CStr, Pascal string, or char Slice copy (NUL-terminated string assignment) */
    if (dst_ty->kind == TY_ARRAY && dst_ty->elem && dst_ty->elem->kind == TY_INT && dst_ty->elem->bits == 8 &&
        (rhs.ty->kind == TY_STRING || rhs.ty->kind == TY_SLICE)) {
        if (dst_ty->size == 0) return;
        sb_printf(&e->cur_body_buf, "    memset %s, 0, %" PRIu64 ", align 1\n", ptr_reg, dst_ty->size);
        if (dst_ty->size == 1) return;
        const char *src_p = rhs.reg;
        const char *slen64 = NULL;
        if (is_str_pascal_type(rhs.ty)) {
            emit_pascal_str_unpack(e, rhs, &src_p, &slen64);
        } else if (rhs.ty->kind == TY_SLICE || is_str_slice_type(rhs.ty)) {
            const char *sl = NULL;
            emit_slice_unpack(e, rhs, &src_p, &sl);
            slen64 = emit_coerce(e, (Val){ sl, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i64).reg;
        } else {
            slen64 = emit_call_strlen_i64(e, src_p);
        }
        const char *cap_r = fresh_reg(e);
        const char *clamped = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = const.i64 %" PRIu64 "\n", cap_r, dst_ty->size - 1);
        sb_printf(&e->cur_body_buf, "    %s = min_u.i64 %s, %s\n", clamped, slen64, cap_r);
        Val n_iptr = emit_coerce(e, (Val){ clamped, e->sema->ty_i64, false, 0 }, e->sema->ty_iptr_s);
        sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %s, align 1\n", ptr_reg, src_p, n_iptr.reg);
        return;
    }
    if (is_agg_type(dst_ty)) {
        if (dst_ty->size > 0) {
            if (dst_ty->kind == TY_SLICE && rhs.ty && rhs.ty->kind == TY_PTR &&
                (!rhs.ty->elem || rhs.ty->elem->kind == TY_VOID)) {
                sb_printf(&e->cur_body_buf, "    memset %s, 0, %" PRIu64 ", align %" PRIu64 "\n",
                          ptr_reg, dst_ty->size, al);
                return;
            }
            uint64_t copy_sz = dst_ty->size;
            if (rhs.ty && is_agg_type(rhs.ty)) {
                sema_compute_layout(e->sema, rhs.ty);
                if (rhs.ty->size > 0 && rhs.ty->size < copy_sz) copy_sz = rhs.ty->size;
            }
            sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %" PRIu64 ", align %" PRIu64 "\n",
                      ptr_reg, rhs.reg, copy_sz, al);
        }
        return;
    }
    Val c = emit_coerce(e, rhs, dst_ty);
    sb_printf(&e->cur_body_buf, "    store.%s %s, %s, align %" PRIu64 "\n",
              pir_scalar_type(e, dst_ty), c.reg, ptr_reg, al);
}

static void emit_store_to_addr(PirEmit *e, const char *ptr_reg, Type *dst_ty, Val rhs) {
    emit_store_to_addr_align(e, ptr_reg, dst_ty, rhs, 0);
}

static const char *emit_field_path_ptr(PirEmit *e, const char *base_ptr, const FieldPath *fp) {
    const char *cur = base_ptr;
    for (uint32_t k = 0; k < fp->depth; k++) {
        ensure_anon_type_emitted(e, fp->steps[k].owner);
        const char *nxt = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, %u\n",
                  nxt, fp->steps[k].owner->name, cur, fp->steps[k].field_idx);
        cur = nxt;
    }
    return cur;
}

static void emit_pascal_str_unpack(PirEmit *e, Val s, const char **out_data_ptr, const char **out_len_i64) {
    if (out_data_ptr) {
        const char *dp = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = ptr_add.iptr %s, 1\n", dp, s.reg);
        *out_data_ptr = dp;
    }
    if (out_len_i64) {
        const char *lb = fresh_reg(e);
        const char *l64 = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = load.i8 %s, align 1\n", lb, s.reg);
        sb_printf(&e->cur_body_buf, "    %s = zext.i64 %s\n", l64, lb);
        *out_len_i64 = l64;
    }
}

static Val emit_lvalue(PirEmit *e, Node *n) {
    if (!n) return (Val){ "null", e->sema->ty_ptr_void, true , 0 };

    switch ((int)n->kind) {
    case NODE_IDENT: {
        const char *nm = (n->nkids > 0 && n->kids[0]) ? n->kids[0]->tag : "";
        const char *cnm = sema_canon(e->sema, nm);
        /* 1. Local scopes first */
        SymEntry *sym = sema_lookup_local(e->sema, nm);
        /* 2. Implicit Self.field inside record methods (before globals) */
        if (!sym) {
            SymEntry *self = sema_lookup_local(e->sema, "self");
            if (self && self->kind == SYM_PARAM && self->ty && self->ty->kind == TY_PTR && self->ty->elem &&
                (self->ty->elem->kind == TY_STRUCT || self->ty->elem->kind == TY_UNION)) {
                FieldPath fp;
                if (sema_find_field_path(e->sema, self->ty->elem, nm, &fp)) {
                    Val sp = emit_load_from_addr(e, self->pir_name, self->ty);
                    const char *r = emit_field_path_ptr(e, sp.reg, &fp);
                    return (Val){ r, fp.field_ty, true, fp.any_packed ? 1u : 0u };
                }
            }
            (void)cnm;
            /* 3. Global scope */
            sym = sema_lookup_global(e->sema, nm);
        }
        if (!sym) {
            fprintf(e->err, "pirboot:%u:%u: error: undefined identifier '%s'\n", n->line, n->col, nm);
            e->failed = true;
            return (Val){ "null", e->sema->ty_i32, true, 0 };
        }
        if (sym->kind == SYM_GLOBAL) {
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", r, sym->pir_name);
            return (Val){ r, sym->ty, true , 0 };
        }
        if (sym->kind == SYM_PARAM && (sym->is_byref || is_agg_type(sym->ty))) {
            return (Val){ sym->pir_name, sym->ty, true , 0 };
        }
        if (sym->kind == SYM_VAR || sym->kind == SYM_PARAM) {
            return (Val){ sym->pir_name, sym->ty, true , 0 };
        }
        if (sym->kind == SYM_FUNC) {
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", r, sym->pir_name);
            return (Val){ r, sym->ty, true , 0 };
        }
        return (Val){ "null", sym->ty ? sym->ty : e->sema->ty_i32, true , 0 };
    }

    case NODE_DEREF: {
        Val pv = emit_expr(e, n->kids[0]);
        Type *elem = (pv.ty && pv.ty->kind == TY_PTR && pv.ty->elem) ? pv.ty->elem : e->sema->ty_i32;
        return (Val){ pv.reg, elem, true , 0 };
    }

    case NODE_FIELD: {
        Val base = emit_lvalue(e, n->kids[0]);
        const char *fname = (n->nkids > 1 && n->kids[1]) ? n->kids[1]->tag : "";
        Type *bt = base.ty;
        const char *bptr = base.reg;
        if (bt && bt->kind == TY_PTR && e->spec->policy.auto_deref_field && bt->elem) {
            Val loaded = emit_load_from_addr_align(e, bptr, bt, base.align);
            bptr = loaded.reg;
            bt = bt->elem;
            base.align = 0;
        }
        if (bt && bt->kind == TY_SLICE) {
            const char *sn = ensure_slice_type(e, bt);
            uint32_t fidx = ci_eq(e, fname, "len") ? 1u : 0u;
            Type *fty = (fidx == 0u) ? sema_make_ptr(e->sema, bt->elem) : e->sema->ty_iptr_s;
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, %u\n", r, sn, bptr, fidx);
            return (Val){ r, fty, true , 0 };
        }
        if (bt && is_str_slice_type(bt)) {
            const char *sn = ensure_slice_type_for_elem(e, e->sema->ty_u8);
            uint32_t fidx = ci_eq(e, fname, "len") ? 1u : 0u;
            Type *fty = (fidx == 0u) ? sema_make_ptr(e->sema, e->sema->ty_u8) : e->sema->ty_iptr_s;
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, %u\n", r, sn, bptr, fidx);
            return (Val){ r, fty, true , 0 };
        }
        if (bt && (bt->kind == TY_STRUCT || bt->kind == TY_UNION)) {
            FieldPath fp;
            if (sema_find_field_path(e->sema, bt, fname, &fp)) {
                const char *r = emit_field_path_ptr(e, bptr, &fp);
                return (Val){ r, fp.field_ty, true, fp.any_packed ? 1u : base.align };
            }
        }
        fprintf(e->err, "pirboot:%u:%u: error: unknown field '%s'\n", n->line, n->col, fname);
        e->failed = true;
        return (Val){ bptr, e->sema->ty_i32, true , 0 };
    }

    case NODE_TUPLE_GET: {
        Val base = emit_lvalue(e, n->kids[0]);
        Type *bt = base.ty;
        const char *bptr = base.reg;
        if (bt && bt->kind == TY_PTR && e->spec->policy.auto_deref_field && bt->elem) {
            Val loaded = emit_load_from_addr_align(e, bptr, bt, base.align);
            bptr = loaded.reg;
            bt = bt->elem;
            base.align = 0;
        }
        int64_t idx = 0;
        if (n->nkids > 1 && n->kids[1]) {
            if (!sema_eval_const_int(e->sema, n->kids[1], &idx)) idx = n->kids[1]->ival;
        }
        if (bt && (bt->kind == TY_STRUCT || bt->kind == TY_UNION) &&
            idx >= 0 && (uint32_t)idx < bt->nfields) {
            ensure_anon_type_emitted(e, bt);
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, %u\n",
                      r, bt->name, bptr, bt->fields[(uint32_t)idx].index);
            return (Val){ r, bt->fields[(uint32_t)idx].ty, true, bt->is_packed ? 1u : base.align };
        }
        fprintf(e->err, "pirboot:%u:%u: error: invalid tuple index %" PRId64 "\n", n->line, n->col, idx);
        e->failed = true;
        return (Val){ bptr, e->sema->ty_i32, true, 0 };
    }

    case NODE_INDEX: {
        Type *bt_inf = sema_infer_expr(e->sema, n->kids[0]);

        if (bt_inf && bt_inf->kind == TY_ARRAY) {
            Val base = emit_lvalue(e, n->kids[0]);
            const char *idx64 = emit_idx_i64(e, emit_expr(e, n->kids[1]));
            if (bt_inf->arr_lo != 0) {
                const char *adj = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = sub.i64 %s, %" PRId64 "\n",
                          adj, idx64, bt_inf->arr_lo);
                idx64 = adj;
            }
            StrBuf et_s;
            sb_init(&et_s);
            format_elem_ptr_type_sb(e, bt_inf->elem, &et_s);
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %s\n", r, et_s.data, base.reg, idx64);
            sb_free(&et_s);
            return (Val){ r, bt_inf->elem, true, base.align };
        }
        if (bt_inf && bt_inf->kind == TY_PTR) {
            Val base = emit_expr(e, n->kids[0]);
            const char *idx64 = emit_idx_i64(e, emit_expr(e, n->kids[1]));
            Type *el = (bt_inf->elem && bt_inf->elem->kind != TY_VOID) ? bt_inf->elem : e->sema->ty_u8;
            StrBuf et_s;
            sb_init(&et_s);
            format_elem_ptr_type_sb(e, el, &et_s);
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %s\n", r, et_s.data, base.reg, idx64);
            sb_free(&et_s);
            return (Val){ r, el, true, 0 };
        }
        if (bt_inf && bt_inf->kind == TY_SLICE) {
            Val base = emit_lvalue(e, n->kids[0]);
            const char *ptr = NULL;
            emit_slice_unpack(e, base, &ptr, NULL);
            const char *idx64 = emit_idx_i64(e, emit_expr(e, n->kids[1]));
            Type *el = bt_inf->elem ? bt_inf->elem : e->sema->ty_u8;
            StrBuf et_s;
            sb_init(&et_s);
            format_elem_ptr_type_sb(e, el, &et_s);
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %s\n", r, et_s.data, ptr, idx64);
            sb_free(&et_s);
            return (Val){ r, el, true, 0 };
        }
        if (bt_inf && bt_inf->kind == TY_STRING) {
            if (is_str_pascal_type(bt_inf)) {
                Val base = emit_lvalue(e, n->kids[0]);
                const char *idx64 = emit_idx_i64(e, emit_expr(e, n->kids[1]));
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = elem_ptr i8, %s, %s\n", r, base.reg, idx64);
                return (Val){ r, e->sema->ty_u8, true, 0 };
            }
            if (is_str_slice_type(bt_inf)) {
                Val base = emit_lvalue(e, n->kids[0]);
                const char *ptr = NULL;
                emit_slice_unpack(e, base, &ptr, NULL);
                const char *idx64 = emit_idx_i64(e, emit_expr(e, n->kids[1]));
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = elem_ptr i8, %s, %s\n", r, ptr, idx64);
                return (Val){ r, e->sema->ty_u8, true, 0 };
            }
            Val base = emit_expr(e, n->kids[0]);
            const char *idx64 = emit_idx_i64(e, emit_expr(e, n->kids[1]));
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = elem_ptr i8, %s, %s\n", r, base.reg, idx64);
            return (Val){ r, e->sema->ty_u8, true, 0 };
        }
        /* Fallback for rvalue aggregate */
        Val base = emit_expr(e, n->kids[0]);
        const char *idx64 = emit_idx_i64(e, emit_expr(e, n->kids[1]));
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = elem_ptr i8, %s, %s\n", r, base.reg, idx64);
        return (Val){ r, e->sema->ty_u8, true, 0 };
    }

    default: {
        /* Materialize rvalue into a temporary stack slot so AddrOf/Field work */
        Val rv = emit_expr(e, n);
        if (rv.is_addr) return rv;
        sema_compute_layout(e->sema, rv.ty);
        StrBuf ts;
        sb_init(&ts);
        format_pir_type_sb(e, rv.ty, &ts);
        const char *slot = fresh_reg(e);
        sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                  slot, ts.data, rv.ty->align ? rv.ty->align : 1);
        sb_free(&ts);
        emit_store_to_addr(e, slot, rv.ty, rv);
        return (Val){ slot, rv.ty, true , 0 };
    }
    }
}

static Val emit_string_concat(PirEmit *e, Val a, Val b) {
    if (is_str_pascal_type(a.ty)) {
        const char *ap = NULL, *al = NULL, *bp = NULL, *bl = NULL;
        emit_pascal_str_unpack(e, a, &ap, &al);
        emit_pascal_str_unpack(e, b, &bp, &bl);
        const char *slot = fresh_reg(e);
        sb_printf(&e->cur_alloca_buf, "    %s = alloca array(256, i8), align 1\n", slot);
        const char *rem = fresh_reg(e), *copy_b = fresh_reg(e), *tot = fresh_reg(e), *tot8 = fresh_reg(e);
        const char *d1 = fresh_reg(e), *d2 = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = sub.i64 255, %s\n", rem, al);
        sb_printf(&e->cur_body_buf, "    %s = min_s.i64 %s, %s\n", copy_b, bl, rem);
        sb_printf(&e->cur_body_buf, "    %s = add.i64 %s, %s\n", tot, al, copy_b);
        sb_printf(&e->cur_body_buf, "    %s = trunc.i8 %s\n", tot8, tot);
        sb_printf(&e->cur_body_buf, "    store.i8 %s, %s, align 1\n", tot8, slot);
        sb_printf(&e->cur_body_buf, "    %s = ptr_add.iptr %s, 1\n", d1, slot);
        Val al_ip = emit_coerce(e, (Val){ al, e->sema->ty_i64, false, 0 }, e->sema->ty_iptr_u);
        Val cb_ip = emit_coerce(e, (Val){ copy_b, e->sema->ty_i64, false, 0 }, e->sema->ty_iptr_u);
        sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %s, align 1\n", d1, ap, al_ip.reg);
        sb_printf(&e->cur_body_buf, "    %s = ptr_add.iptr %s, %s\n", d2, d1, al_ip.reg);
        sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %s, align 1\n", d2, bp, cb_ip.reg);
        return (Val){ slot, e->sema->ty_string, true, 1 };
    }

    if (is_str_slice_type(a.ty)) {
        const char *ap = NULL, *al = NULL, *bp = NULL, *bl = NULL;
        emit_slice_unpack(e, a, &ap, &al);
        emit_slice_unpack(e, b, &bp, &bl);
        Val la = emit_coerce(e, (Val){ al, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i64);
        Val lb = emit_coerce(e, (Val){ bl, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i64);
        const char *sum = fresh_reg(e), *tot = fresh_reg(e);
        const char *p2 = fresh_reg(e), *p3 = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = add.i64 %s, %s\n", sum, la.reg, lb.reg);
        sb_printf(&e->cur_body_buf, "    %s = add.i64 %s, 1\n", tot, sum);
        const char *buf = emit_call_malloc_val(e, (Val){ tot, e->sema->ty_i64, false, 0 });
        Val la_ip = emit_coerce(e, la, e->sema->ty_iptr_u);
        Val lb_ip = emit_coerce(e, lb, e->sema->ty_iptr_u);
        Val sum_ip = emit_coerce(e, (Val){ sum, e->sema->ty_i64, false, 0 }, e->sema->ty_iptr_s);
        sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %s, align 1\n", buf, ap, la_ip.reg);
        sb_printf(&e->cur_body_buf, "    %s = ptr_add.iptr %s, %s\n", p2, buf, la_ip.reg);
        sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %s, align 1\n", p2, bp, lb_ip.reg);
        sb_printf(&e->cur_body_buf, "    %s = ptr_add.iptr %s, %s\n", p3, buf, sum_ip.reg);
        sb_printf(&e->cur_body_buf, "    store.i8 0, %s, align 1\n", p3);
        return emit_slice_pack(e, e->sema->ty_string, buf, sum_ip.reg);
    }

    const char *la = emit_call_strlen_i64(e, a.reg);
    const char *lb = emit_call_strlen_i64(e, b.reg);
    const char *sum = fresh_reg(e);
    const char *tot = fresh_reg(e);
    const char *p2 = fresh_reg(e);
    const char *p3 = fresh_reg(e);
    sb_printf(&e->cur_body_buf, "    %s = add.i64 %s, %s\n", sum, la, lb);
    sb_printf(&e->cur_body_buf, "    %s = add.i64 %s, 1\n", tot, sum);
    const char *buf = emit_call_malloc_val(e, (Val){ tot, e->sema->ty_i64, false, 0 });
    Val la_ip = emit_coerce(e, (Val){ la, e->sema->ty_i64, false, 0 }, e->sema->ty_iptr_u);
    Val lb_ip = emit_coerce(e, (Val){ lb, e->sema->ty_i64, false, 0 }, e->sema->ty_iptr_u);
    Val sum_ip = emit_coerce(e, (Val){ sum, e->sema->ty_i64, false, 0 }, e->sema->ty_iptr_u);
    sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %s, align 1\n", buf, a.reg, la_ip.reg);
    sb_printf(&e->cur_body_buf, "    %s = ptr_add.iptr %s, %s\n", p2, buf, la_ip.reg);
    sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %s, align 1\n", p2, b.reg, lb_ip.reg);
    sb_printf(&e->cur_body_buf, "    %s = ptr_add.iptr %s, %s\n", p3, buf, sum_ip.reg);
    sb_printf(&e->cur_body_buf, "    store.i8 0, %s, align 1\n", p3);
    return (Val){ buf, e->sema->ty_string, false, 0 };
}

static Val emit_builtin_write(PirEmit *e, Node *args, bool newline) {
    ensure_libc_extern(e, "printf", ".proc extern @printf (%fmt: ptr, ...) : i32, cc \"c\", signext");
    if (args && args->kind == NODE_LIST) {
        for (uint32_t i = 0; i < args->nkids; i++) {
            Val v = emit_expr(e, args->kids[i]);
            if (v.ty->kind == TY_BOOL) {
                const char *tsym = intern_str_lit(e, "True");
                const char *fsym = intern_str_lit(e, "False");
                const char *tp = fresh_reg(e);
                const char *fp = fresh_reg(e);
                const char *sel = fresh_reg(e);
                const char *fmt_s = intern_str_lit(e, "%s");
                const char *fp_reg = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", tp, tsym);
                sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp, fsym);
                sb_printf(&e->cur_body_buf, "    %s = select.ptr %s, %s, %s\n", sel, v.reg, tp, fp);
                sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp_reg, fmt_s);
                sb_printf(&e->cur_body_buf, "    call @printf(%s, %s)\n", fp_reg, sel);
            } else if (v.ty->kind == TY_STRING) {
                if (is_str_pascal_type(v.ty)) {
                    const char *ptr = NULL, *len64 = NULL;
                    emit_pascal_str_unpack(e, v, &ptr, &len64);
                    Val len32 = emit_coerce(e, (Val){ len64, e->sema->ty_i64, false, 0 }, e->sema->ty_i32);
                    const char *fmt_s = intern_str_lit(e, "%.*s");
                    const char *fp_reg = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp_reg, fmt_s);
                    sb_printf(&e->cur_body_buf, "    call @printf(%s, %s, %s)\n", fp_reg, len32.reg, ptr);
                } else if (is_str_slice_type(v.ty)) {
                    const char *ptr = NULL, *len = NULL;
                    emit_slice_unpack(e, v, &ptr, &len);
                    Val len32 = emit_coerce(e, (Val){ len, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i32);
                    const char *fmt_s = intern_str_lit(e, "%.*s");
                    const char *fp_reg = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp_reg, fmt_s);
                    sb_printf(&e->cur_body_buf, "    call @printf(%s, %s, %s)\n", fp_reg, len32.reg, ptr);
                } else {
                    const char *fmt_s = intern_str_lit(e, "%s");
                    const char *fp_reg = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp_reg, fmt_s);
                    sb_printf(&e->cur_body_buf, "    call @printf(%s, %s)\n", fp_reg, v.reg);
                }
            } else if (v.ty->kind == TY_FLOAT) {
                Val d = emit_coerce(e, v, e->sema->ty_f64);
                const char *fmt_s = intern_str_lit(e, "%g");
                const char *fp_reg = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp_reg, fmt_s);
                sb_printf(&e->cur_body_buf, "    call @printf(%s, %s)\n", fp_reg, d.reg);
            } else if (v.ty->kind == TY_INT || v.ty->kind == TY_IPTR || v.ty->kind == TY_ENUM) {
                if (v.ty->bits >= 64 || v.ty->kind == TY_IPTR) {
                    Val d = emit_coerce(e, v, v.ty->is_signed ? e->sema->ty_i64 : e->sema->ty_u64);
                    const char *fmt_s = intern_str_lit(e, v.ty->is_signed ? "%lld" : "%llu");
                    const char *fp_reg = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp_reg, fmt_s);
                    sb_printf(&e->cur_body_buf, "    call @printf(%s, %s)\n", fp_reg, d.reg);
                } else {
                    Val d = emit_coerce(e, v, v.ty->is_signed ? e->sema->ty_i32 : e->sema->ty_u32);
                    const char *fmt_s = intern_str_lit(e, v.ty->is_signed ? "%d" : "%u");
                    const char *fp_reg = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp_reg, fmt_s);
                    sb_printf(&e->cur_body_buf, "    call @printf(%s, %s)\n", fp_reg, d.reg);
                }
            } else if (v.ty->kind == TY_PTR) {
                const char *fmt_s = intern_str_lit(e, "%p");
                const char *fp_reg = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp_reg, fmt_s);
                sb_printf(&e->cur_body_buf, "    call @printf(%s, %s)\n", fp_reg, v.reg);
            }
        }
    }
    if (newline) {
        ensure_libc_extern(e, "putchar", ".proc extern @putchar (%c: i32 signext) : i32, cc \"c\", signext");
        sb_printf(&e->cur_body_buf, "    call @putchar(10)\n");
    }
    return (Val){ "0", e->sema->ty_void, false , 0 };
}

static Val emit_low_high(PirEmit *e, Node *arg, bool is_lo) {
    Type *t = NULL;
    if (arg->kind >= NODE_TY_VOID && arg->kind <= NODE_TY_INFER) {
        t = sema_resolve_type_node(e->sema, arg);
    } else if (arg->kind == NODE_IDENT && arg->nkids > 0) {
        SymEntry *te = sema_lookup(e->sema, arg->kids[0]->tag);
        if (te) t = te->ty;
    }
    if (!t) t = sema_infer_expr(e->sema, arg);
    int64_t val = 0;
    Type *res_ty = e->sema->ty_i64;
    if (t->kind == TY_ARRAY) {
        val = is_lo ? t->arr_lo : (t->arr_lo + t->arr_len - 1);
    } else if (t->kind == TY_BOOL) {
        val = is_lo ? 0 : 1;
    } else if (t->kind == TY_ENUM) {
        val = is_lo ? t->enum_lo : t->enum_hi;
    } else if (t->kind == TY_IPTR) {
        if (t->is_signed) {
            if (e->sema->ptr_bytes == 2)      val = is_lo ? -32768 : 32767;
            else if (e->sema->ptr_bytes == 4) val = is_lo ? INT32_MIN : INT32_MAX;
            else                              val = is_lo ? INT64_MIN : INT64_MAX;
        } else {
            if (is_lo) val = 0;
            else if (e->sema->ptr_bytes == 2) val = 65535;
            else if (e->sema->ptr_bytes == 4) val = 0xFFFFFFFFLL;
            else { val = -1; res_ty = e->sema->ty_u64; }
        }
    } else if (t->kind == TY_INT) {
        if (t->is_signed) {
            if (t->bits == 8)       val = is_lo ? -128 : 127;
            else if (t->bits == 16) val = is_lo ? -32768 : 32767;
            else if (t->bits == 32) val = is_lo ? INT32_MIN : INT32_MAX;
            else                    val = is_lo ? INT64_MIN : INT64_MAX;
        } else {
            if (is_lo) val = 0;
            else if (t->bits == 8)  val = 255;
            else if (t->bits == 16) val = 65535;
            else if (t->bits == 32) val = 0xFFFFFFFFLL;
            else { val = -1; res_ty = e->sema->ty_u64; }
        }
    }
    const char *r = fresh_reg(e);
    if (res_ty == e->sema->ty_u64) {
        sb_printf(&e->cur_body_buf, "    %s = const.i64 %" PRIu64 "\n", r, (uint64_t)val);
    } else {
        sb_printf(&e->cur_body_buf, "    %s = const.i64 %" PRId64 "\n", r, val);
    }
    return (Val){ r, res_ty, false, 0 };
}

static Val emit_arg_str(PirEmit *e, Node *idx_node) {
    Val idx = emit_coerce(e, emit_expr(e, idx_node), e->sema->ty_i64);
    const char *vp = fresh_reg(e);
    const char *av = fresh_reg(e);
    const char *ep = fresh_reg(e);
    const char *r = fresh_reg(e);
    sb_printf(&e->cur_body_buf, "    %s = addr @__boot_argv\n", vp);
    sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align %u\n", av, vp, e->sema->ptr_bytes);
    sb_printf(&e->cur_body_buf, "    %s = elem_ptr ptr, %s, %s\n", ep, av, idx.reg);
    sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align %u\n", r, ep, e->sema->ptr_bytes);
    if (is_str_slice_type(e->sema->ty_string)) {
        const char *slen = emit_call_strlen_iptr(e, r);
        return emit_slice_pack(e, e->sema->ty_string, r, slen);
    }
    if (is_str_pascal_type(e->sema->ty_string)) {
        const char *slen = emit_call_strlen_iptr(e, r);
        return emit_pascal_str_pack(e, r, (Val){ slen, e->sema->ty_iptr_u, false, 0 });
    }
    return (Val){ r, e->sema->ty_string, false, 0 };
}

static Val emit_call(PirEmit *e, Node *n) {
    Node *callee = n->kids[0];
    Node *args = n->kids[1];
    uint32_t nargs = (args && args->kind == NODE_LIST) ? args->nkids : 0;

    if (callee && callee->kind == NODE_IDENT && callee->nkids > 0 && callee->kids[0]) {
        const char *nm = callee->kids[0]->tag;

        /* Type cast as call: Int32(x), PChar(buf), Pointer(x), Byte(x), ... */
        SymEntry *sym = sema_lookup(e->sema, nm);
        if (sym && sym->kind == SYM_TYPE && sym->ty && nargs == 1) {
            Val v = emit_expr(e, args->kids[0]);
            return emit_coerce(e, v, sym->ty);
        }

        if (e->spec->policy.legacy_pascal_builtins && !sym) {
            /* Built-in Pascal/Blaise routines */
            if (ci_eq(e, nm, "writeln")) return emit_builtin_write(e, args, true);
            if (ci_eq(e, nm, "write"))   return emit_builtin_write(e, args, false);
            if ((ci_eq(e, nm, "inc") || ci_eq(e, nm, "dec")) && nargs >= 1) {
                bool is_inc = ci_eq(e, nm, "inc");
                Val lv = emit_lvalue(e, args->kids[0]);
                Val cur = emit_load_from_addr(e, lv.reg, lv.ty);
                Val step;
                if (nargs >= 2) {
                    step = emit_coerce(e, emit_expr(e, args->kids[1]), lv.ty);
                } else {
                    step = (Val){ "1", lv.ty, false, 0 };
                }
                const char *res = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = %s.%s %s, %s%s\n",
                          res, is_inc ? "add" : "sub", pir_scalar_type(e, lv.ty),
                          cur.reg, step.reg, arith_ovf_flag(e, lv.ty));
                emit_store_to_addr(e, lv.reg, lv.ty, (Val){ res, lv.ty, false , 0 });
                return (Val){ "0", e->sema->ty_void, false , 0 };
            }
            if (ci_eq(e, nm, "abs") && nargs == 1) {
                Val v = emit_expr(e, args->kids[0]);
                const char *r = fresh_reg(e);
                if (v.ty->kind == TY_FLOAT) {
                    sb_printf(&e->cur_body_buf, "    %s = fabs.%s %s\n", r, pir_scalar_type(e, v.ty), v.reg);
                } else {
                    sb_printf(&e->cur_body_buf, "    %s = abs.%s %s\n", r, pir_scalar_type(e, v.ty), v.reg);
                }
                return (Val){ r, v.ty, false , 0 };
            }
            if (ci_eq(e, nm, "sqrt") && nargs == 1) {
                Val v = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_f64);
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = fsqrt.f64 %s\n", r, v.reg);
                return (Val){ r, e->sema->ty_f64, false , 0 };
            }
            if (ci_eq(e, nm, "floor") && nargs == 1) {
                Val v = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_f64);
                const char *f = fresh_reg(e);
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = floor.f64 %s\n", f, v.reg);
                sb_printf(&e->cur_body_buf, "    %s = fptosi.i64 %s\n", r, f);
                return (Val){ r, e->sema->ty_i64, false, 0 };
            }
            if (ci_eq(e, nm, "ceil") && nargs == 1) {
                Val v = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_f64);
                const char *f = fresh_reg(e);
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = ceil.f64 %s\n", f, v.reg);
                sb_printf(&e->cur_body_buf, "    %s = fptosi.i64 %s\n", r, f);
                return (Val){ r, e->sema->ty_i64, false, 0 };
            }
            if (ci_eq(e, nm, "round") && nargs == 1) {
                Val v = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_f64);
                const char *f = fresh_reg(e);
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = round.f64 %s\n", f, v.reg);
                sb_printf(&e->cur_body_buf, "    %s = fptosi.i64 %s\n", r, f);
                return (Val){ r, e->sema->ty_i64, false, 0 };
            }
            if (ci_eq(e, nm, "trunc") && nargs == 1) {
                Val v = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_f64);
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = fptosi.i64 %s\n", r, v.reg);
                return (Val){ r, e->sema->ty_i64, false, 0 };
            }
            if (ci_eq(e, nm, "ord") && nargs == 1) {
                Val v = emit_expr(e, args->kids[0]);
                return emit_coerce(e, v, e->sema->ty_i64);
            }
            if (ci_eq(e, nm, "chr") && nargs == 1) {
                Val v = emit_expr(e, args->kids[0]);
                return emit_coerce(e, v, e->sema->ty_u8);
            }
            if (ci_eq(e, nm, "sizeof") && nargs == 1) {
                Node *arg = args->kids[0];
                Type *t = NULL;
                if (arg->kind >= NODE_TY_VOID && arg->kind <= NODE_TY_INFER) {
                    t = sema_resolve_type_node(e->sema, arg);
                } else if (arg->kind == NODE_IDENT && arg->nkids > 0) {
                    SymEntry *te = sema_lookup(e->sema, arg->kids[0]->tag);
                    if (te) t = te->ty;
                }
                if (!t) t = sema_infer_expr(e->sema, arg);
                sema_compute_layout(e->sema, t);
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = const.i64 %" PRIu64 "\n", r, t->size);
                return (Val){ r, e->sema->ty_i64, false , 0 };
            }
            if ((ci_eq(e, nm, "low") || ci_eq(e, nm, "high")) && nargs == 1) {
                return emit_low_high(e, args->kids[0], ci_eq(e, nm, "low"));
            }
            if (ci_eq(e, nm, "length") && nargs == 1) {
                Type *t = sema_infer_expr(e->sema, args->kids[0]);
                if (t->kind == TY_ARRAY) {
                    const char *r = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = const.i64 %" PRId64 "\n", r, t->arr_len);
                    return (Val){ r, e->sema->ty_i64, false , 0 };
                }
                if (t->kind == TY_SLICE || is_str_slice_type(t)) {
                    Val lv = emit_lvalue(e, args->kids[0]);
                    const char *lr = NULL;
                    emit_slice_unpack(e, lv, NULL, &lr);
                    return emit_coerce(e, (Val){ lr, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i64);
                }
                if (t->kind == TY_STRING) {
                    if (is_str_pascal_type(t)) {
                        Val sv = emit_expr(e, args->kids[0]);
                        const char *l64 = NULL;
                        emit_pascal_str_unpack(e, sv, NULL, &l64);
                        return (Val){ l64, e->sema->ty_i64, false, 0 };
                    }
                    Val sv = emit_expr(e, args->kids[0]);
                    const char *r = emit_call_strlen_i64(e, sv.reg);
                    return (Val){ r, e->sema->ty_i64, false, 0 };
                }
            }
            if (ci_eq(e, nm, "getmem") && nargs == 1) {
                const char *r = emit_call_malloc_val(e, emit_expr(e, args->kids[0]));
                return (Val){ r, e->sema->ty_ptr_void, false, 0 };
            }
            if (ci_eq(e, nm, "freemem") && nargs == 1) {
                ensure_libc_extern(e, "free", ".proc extern @free (%p: ptr) : void, cc \"c\"");
                Val p = emit_expr(e, args->kids[0]);
                sb_printf(&e->cur_body_buf, "    call @free(%s)\n", p.reg);
                return (Val){ "0", e->sema->ty_void, false, 0 };
            }
            if (ci_eq(e, nm, "zeromem") && nargs == 2) {
                Val p = emit_expr(e, args->kids[0]);
                Val nbytes = emit_coerce(e, emit_expr(e, args->kids[1]), e->sema->ty_iptr_s);
                sb_printf(&e->cur_body_buf, "    memset %s, 0, %s, align 1\n", p.reg, nbytes.reg);
                return (Val){ "0", e->sema->ty_void, false, 0 };
            }
            if (ci_eq(e, nm, "doubletostr") && nargs == 1) {
                ensure_libc_extern(e, "snprintf", ".proc extern @snprintf (%b: ptr, %n: iptr, %f: ptr, ...) : i32, cc \"c\", signext");
                Val v = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_f64);
                const char *fmt = intern_str_lit(e, "%g");
                const char *fp = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp, fmt);
                if (is_str_pascal_type(e->sema->ty_string)) {
                    const char *buf = fresh_reg(e);
                    const char *nlen = fresh_reg(e);
                    sb_printf(&e->cur_alloca_buf, "    %s = alloca array(64, i8), align 1\n", buf);
                    sb_printf(&e->cur_body_buf, "    %s = call @snprintf(%s, 64, %s, %s)\n", nlen, buf, fp, v.reg);
                    return emit_pascal_str_pack(e, buf, (Val){ nlen, e->sema->ty_i32, false, 0 });
                }
                const char *buf = emit_call_malloc_iptr(e, "64");
                const char *nlen = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = call @snprintf(%s, 64, %s, %s)\n", nlen, buf, fp, v.reg);
                if (is_str_slice_type(e->sema->ty_string)) {
                    Val li = emit_coerce(e, (Val){ nlen, e->sema->ty_i32, false, 0 }, e->sema->ty_iptr_s);
                    return emit_slice_pack(e, e->sema->ty_string, buf, li.reg);
                }
                return (Val){ buf, e->sema->ty_string, false, 0 };
            }
            if (ci_eq(e, nm, "inttostr") && nargs == 1) {
                ensure_libc_extern(e, "snprintf", ".proc extern @snprintf (%b: ptr, %n: iptr, %f: ptr, ...) : i32, cc \"c\", signext");
                Val v = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_i64);
                const char *fmt = intern_str_lit(e, "%lld");
                const char *fp = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp, fmt);
                if (is_str_pascal_type(e->sema->ty_string)) {
                    const char *buf = fresh_reg(e);
                    const char *nlen = fresh_reg(e);
                    sb_printf(&e->cur_alloca_buf, "    %s = alloca array(32, i8), align 1\n", buf);
                    sb_printf(&e->cur_body_buf, "    %s = call @snprintf(%s, 32, %s, %s)\n", nlen, buf, fp, v.reg);
                    return emit_pascal_str_pack(e, buf, (Val){ nlen, e->sema->ty_i32, false, 0 });
                }
                const char *buf = emit_call_malloc_iptr(e, "32");
                const char *nlen = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = call @snprintf(%s, 32, %s, %s)\n", nlen, buf, fp, v.reg);
                if (is_str_slice_type(e->sema->ty_string)) {
                    Val li = emit_coerce(e, (Val){ nlen, e->sema->ty_i32, false, 0 }, e->sema->ty_iptr_s);
                    return emit_slice_pack(e, e->sema->ty_string, buf, li.reg);
                }
                return (Val){ buf, e->sema->ty_string, false, 0 };
            }
            if (ci_eq(e, nm, "strtodouble") && nargs == 1) {
                ensure_libc_extern(e, "strtod", ".proc extern @strtod (%s: ptr, %e: ptr) : f64, cc \"c\"");
                Val s = emit_expr(e, args->kids[0]);
                const char *sp = s.reg;
                if (is_str_pascal_type(s.ty)) sp = emit_pascal_str_to_cstr(e, s);
                else if (is_str_slice_type(s.ty)) emit_slice_unpack(e, s, &sp, NULL);
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = call @strtod(%s, null)\n", r, sp);
                return (Val){ r, e->sema->ty_f64, false, 0 };
            }
            if (ci_eq(e, nm, "strtoint") && nargs == 1) {
                ensure_libc_extern(e, "strtoll", ".proc extern @strtoll (%s: ptr, %e: ptr, %b: i32 signext) : i64, cc \"c\"");
                Val s = emit_expr(e, args->kids[0]);
                const char *sp = s.reg;
                if (is_str_pascal_type(s.ty)) sp = emit_pascal_str_to_cstr(e, s);
                else if (is_str_slice_type(s.ty)) emit_slice_unpack(e, s, &sp, NULL);
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = call @strtoll(%s, null, 10)\n", r, sp);
                return (Val){ r, e->sema->ty_i64, false, 0 };
            }
            if (ci_eq(e, nm, "paramcount") && nargs == 0) {
                const char *ap = fresh_reg(e);
                const char *ac = fresh_reg(e);
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = addr @__boot_argc\n", ap);
                sb_printf(&e->cur_body_buf, "    %s = load.i32 %s, align 4\n", ac, ap);
                sb_printf(&e->cur_body_buf, "    %s = sub.i32 %s, 1\n", r, ac);
                return (Val){ r, e->sema->ty_i32, false, 0 };
            }
            if (ci_eq(e, nm, "paramstr") && nargs == 1) {
                return emit_arg_str(e, args->kids[0]);
            }
        }
    }

    /* Direct user / extern function call (including Qual(T, meth)) or Indirect call */
    const char *fn_name = boot_mangle_name(e->spec, callee);
    SymEntry *fe = (fn_name && fn_name[0]) ? sema_lookup(e->sema, fn_name) : NULL;
    if (fe && fe->kind != SYM_FUNC &&
        !(fe->ty && (fe->ty->kind == TY_FUNC || (fe->ty->kind == TY_PTR && fe->ty->elem && fe->ty->elem->kind == TY_FUNC)))) {
        SymEntry *ge = sema_lookup_global(e->sema, fn_name);
        if (ge && ge->kind == SYM_FUNC) fe = ge;
    }
    bool is_indirect = false;
    const char *fn_ptr_reg = NULL;
    Type *ft = NULL;

    if (fe && fe->kind == SYM_FUNC && fe->ty && fe->ty->kind == TY_FUNC) {
        ft = fe->ty;
    } else {
        /* Try indirect function pointer call */
        Val cv = emit_expr(e, callee);
        if (cv.ty && cv.ty->kind == TY_FUNC) {
            ft = cv.ty;
            fn_ptr_reg = cv.reg;
            is_indirect = true;
        } else if (cv.ty && cv.ty->kind == TY_PTR && cv.ty->elem && cv.ty->elem->kind == TY_FUNC) {
            ft = cv.ty->elem;
            fn_ptr_reg = cv.reg;
            is_indirect = true;
        } else {
            fprintf(e->err, "pirboot:%u:%u: error: undefined function '%s'\n",
                    n->line, n->col, fn_name ? fn_name : "<expr>");
            e->failed = true;
            return (Val){ "0", e->sema->ty_i32, false , 0 };
        }
    }

    bool agg_ret = is_agg_type(ft->ret);
    const char *ret_slot = NULL;
    if (agg_ret) {
        sema_compute_layout(e->sema, ft->ret);
        StrBuf rts;
        sb_init(&rts);
        format_pir_type_sb(e, ft->ret, &rts);
        ret_slot = fresh_reg(e);
        sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                  ret_slot, rts.data, ft->ret->align ? ft->ret->align : 1);
        sb_free(&rts);
    }

    const char *arg_regs[64];
    uint32_t out_nargs = 0;
    if (agg_ret) {
        arg_regs[out_nargs++] = ret_slot;
    }

    for (uint32_t i = 0; i < nargs && out_nargs < 64; i++) {
        if (i < ft->nparams) {
            Type *pty = ft->params[i].ty;
            if (ft->params[i].by_ref) {
                Val lv = emit_lvalue(e, args->kids[i]);
                arg_regs[out_nargs++] = lv.reg;
            } else if (pty->kind == TY_SLICE) {
                Val av = emit_expr(e, args->kids[i]);
                if (av.ty->kind == TY_SLICE || is_str_slice_type(av.ty)) {
                    const char *sn = ensure_slice_type(e, pty);
                    const char *tmp = fresh_reg(e);
                    sb_printf(&e->cur_alloca_buf, "    %s = alloca @%s, align %u\n", tmp, sn, e->sema->ptr_bytes);
                    sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %" PRIu64 ", align %u\n",
                              tmp, av.reg, (uint64_t)e->sema->ptr_bytes * 2u, e->sema->ptr_bytes);
                    arg_regs[out_nargs++] = tmp;
                } else if (av.ty->kind == TY_ARRAY) {
                    const char *lc = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = const.iptr %" PRId64 "\n", lc, av.ty->arr_len);
                    Val packed = emit_slice_pack(e, pty, av.reg, lc);
                    arg_regs[out_nargs++] = packed.reg;
                } else if (is_str_pascal_type(av.ty)) {
                    const char *dp = NULL, *l64 = NULL;
                    emit_pascal_str_unpack(e, av, &dp, &l64);
                    Val li = emit_coerce(e, (Val){ l64, e->sema->ty_i64, false, 0 }, e->sema->ty_iptr_s);
                    Val packed = emit_slice_pack(e, pty, dp, li.reg);
                    arg_regs[out_nargs++] = packed.reg;
                } else if (av.ty->kind == TY_STRING) {
                    const char *slen = emit_call_strlen_iptr(e, av.reg);
                    const char *slen1 = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = add.iptr %s, 1\n", slen1, slen);
                    Val packed = emit_slice_pack(e, pty, av.reg, slen1);
                    arg_regs[out_nargs++] = packed.reg;
                } else {
                    arg_regs[out_nargs++] = av.reg;
                }
            } else if (is_agg_type(pty)) {
                Val av = emit_expr(e, args->kids[i]);
                /* Make a by-value copy on stack for value semantics */
                sema_compute_layout(e->sema, pty);
                StrBuf pts;
                sb_init(&pts);
                format_pir_type_sb(e, pty, &pts);
                const char *tmp = fresh_reg(e);
                sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                          tmp, pts.data, pty->align ? pty->align : 1);
                sb_free(&pts);
                if (pty->size > 0) {
                    sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %" PRIu64 ", align %" PRIu64 "\n",
                              tmp, av.reg, pty->size, pty->align ? pty->align : 1);
                }
                arg_regs[out_nargs++] = tmp;
            } else {
                Val av = emit_coerce(e, emit_expr(e, args->kids[i]), pty);
                arg_regs[out_nargs++] = av.reg;
            }
        } else {
            /* Varargs argument: default C promotions (f32 -> f64; array decay; tag i8/i16 signext/zeroext) */
            Val av = emit_expr(e, args->kids[i]);
            if (e->spec->policy.array_decay && av.ty->kind == TY_ARRAY) {
                av = (Val){ av.reg, sema_make_ptr(e->sema, av.ty->elem), false, 0 };
            }
            if (av.ty->kind == TY_FLOAT && av.ty->bits == 32) {
                av = emit_coerce(e, av, e->sema->ty_f64);
            }
            if (ft->cc != CC_INTERNAL &&
                (av.ty->kind == TY_BOOL ||
                 (av.ty->kind == TY_INT && (av.ty->bits == 8 || av.ty->bits == 16)))) {
                char vbuf[96];
                snprintf(vbuf, sizeof(vbuf), "%s: %s%s",
                         av.reg, pir_scalar_type(e, av.ty), cabi_param_ext_attr(av.ty));
                arg_regs[out_nargs++] = intern_s(&e->spec->intern, vbuf);
            } else if (av.reg && av.reg[0] != '%') {
                char vbuf[96];
                snprintf(vbuf, sizeof(vbuf), "%s: %s", av.reg, pir_scalar_type(e, av.ty));
                arg_regs[out_nargs++] = intern_s(&e->spec->intern, vbuf);
            } else {
                arg_regs[out_nargs++] = av.reg;
            }
        }
    }

    const char *sig_sym = is_indirect ? ensure_pir_sig(e, ft) : NULL;
    bool has_scalar_ret = (!agg_ret && ft->ret && ft->ret->kind != TY_VOID);
    const char *res_reg = NULL;

    if (e->ncatches > 0 || (e->uses_exceptions && e->ndefers > 0)) {
        uint32_t ok_blk = fresh_blk(e);
        uint32_t defer_base = (e->ncatches > 0) ? e->catches[e->ncatches - 1].defer_base : 0u;
        bool need_lpad = (e->ndefers > defer_base);
        uint32_t unwind_blk = need_lpad ? fresh_blk(e) : e->catches[e->ncatches - 1].catch_blk;
        if (is_indirect) {
            sb_printf(&e->cur_body_buf, "    invoke_indirect @%s, %s(", sig_sym, fn_ptr_reg);
        } else {
            sb_printf(&e->cur_body_buf, "    invoke @%s(", fe->pir_name);
        }
        for (uint32_t i = 0; i < out_nargs; i++) {
            if (i > 0) sb_printf(&e->cur_body_buf, ", ");
            sb_printf(&e->cur_body_buf, "%s", arg_regs[i]);
        }
        if (has_scalar_ret) {
            res_reg = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "), then L%u(ret), unwind L%u(exn)\n", ok_blk, unwind_blk);
        } else {
            sb_printf(&e->cur_body_buf, "), then L%u, unwind L%u(exn)\n", ok_blk, unwind_blk);
        }
        if (need_lpad) {
            const char *exn_reg = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "L%u (%s: ptr):\n", unwind_blk, exn_reg);
            e->block_terminated = false;
            emit_defers_down_to(e, defer_base);
            if (!e->block_terminated) {
                if (e->ncatches > 0) {
                    sb_printf(&e->cur_body_buf, "    jmp L%u(%s)\n",
                              e->catches[e->ncatches - 1].catch_blk, exn_reg);
                } else {
                    sb_printf(&e->cur_body_buf, "    resume %s\n", exn_reg);
                }
            }
        }
        if (has_scalar_ret) {
            sb_printf(&e->cur_body_buf, "L%u (%s: %s):\n", ok_blk, res_reg, pir_scalar_type(e, ft->ret));
        } else {
            sb_printf(&e->cur_body_buf, "L%u:\n", ok_blk);
        }
        e->block_terminated = false;
    } else {
        if (has_scalar_ret) {
            res_reg = fresh_reg(e);
            if (is_indirect) {
                sb_printf(&e->cur_body_buf, "    %s = call_indirect @%s, %s(", res_reg, sig_sym, fn_ptr_reg);
            } else {
                sb_printf(&e->cur_body_buf, "    %s = call @%s(", res_reg, fe->pir_name);
            }
        } else {
            if (is_indirect) {
                sb_printf(&e->cur_body_buf, "    call_indirect @%s, %s(", sig_sym, fn_ptr_reg);
            } else {
                sb_printf(&e->cur_body_buf, "    call @%s(", fe->pir_name);
            }
        }
        for (uint32_t i = 0; i < out_nargs; i++) {
            if (i > 0) sb_printf(&e->cur_body_buf, ", ");
            sb_printf(&e->cur_body_buf, "%s", arg_regs[i]);
        }
        sb_printf(&e->cur_body_buf, ")\n");
    }

    if (agg_ret) return (Val){ ret_slot, ft->ret, true , 0 };
    if (res_reg) return (Val){ res_reg, ft->ret, false , 0 };
    return (Val){ "0", e->sema->ty_void, false , 0 };
}

static Val emit_intrinsic(PirEmit *e, Node *n) {
    const char *op = (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) ? n->kids[0]->tag : "";
    Node *args = (n->nkids > 1) ? n->kids[1] : NULL;
    uint32_t nargs = (args && args->kind == NODE_LIST) ? args->nkids : 0;

    if (strcmp(op, "Print") == 0)   return emit_builtin_write(e, args, false);
    if (strcmp(op, "Println") == 0) return emit_builtin_write(e, args, true);
    if (strcmp(op, "Abs") == 0 && nargs == 1) {
        Val v = emit_expr(e, args->kids[0]);
        const char *r = fresh_reg(e);
        if (v.ty->kind == TY_FLOAT) {
            sb_printf(&e->cur_body_buf, "    %s = fabs.%s %s\n", r, pir_scalar_type(e, v.ty), v.reg);
        } else {
            sb_printf(&e->cur_body_buf, "    %s = abs.%s %s\n", r, pir_scalar_type(e, v.ty), v.reg);
        }
        return (Val){ r, v.ty, false, 0 };
    }
    if (strcmp(op, "Sqrt") == 0 && nargs == 1) {
        Val v = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_f64);
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = fsqrt.f64 %s\n", r, v.reg);
        return (Val){ r, e->sema->ty_f64, false, 0 };
    }
    if ((strcmp(op, "Floor") == 0 || strcmp(op, "Ceil") == 0 || strcmp(op, "Round") == 0) && nargs == 1) {
        Val v = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_f64);
        const char *f = fresh_reg(e);
        const char *r = fresh_reg(e);
        const char *fop = strcmp(op, "Floor") == 0 ? "floor" : (strcmp(op, "Ceil") == 0 ? "ceil" : "round");
        sb_printf(&e->cur_body_buf, "    %s = %s.f64 %s\n", f, fop, v.reg);
        sb_printf(&e->cur_body_buf, "    %s = fptosi.i64 %s\n", r, f);
        return (Val){ r, e->sema->ty_i64, false, 0 };
    }
    if (strcmp(op, "Trunc") == 0 && nargs == 1) {
        Val v = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_f64);
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = fptosi.i64 %s\n", r, v.reg);
        return (Val){ r, e->sema->ty_i64, false, 0 };
    }
    if ((strcmp(op, "Min") == 0 || strcmp(op, "Max") == 0) && nargs == 2) {
        bool is_min = (strcmp(op, "Min") == 0);
        Val a = emit_expr(e, args->kids[0]);
        Val b = emit_expr(e, args->kids[1]);
        Type *ct = sema_common_arith_type(e->sema, a.ty, b.ty);
        Val ac = emit_coerce(e, a, ct);
        Val bc = emit_coerce(e, b, ct);
        const char *r = fresh_reg(e);
        const char *pt = pir_scalar_type(e, ct);
        const char *iop = (ct->kind == TY_FLOAT)
                          ? (is_min ? "fmin" : "fmax")
                          : (is_min ? (ct->is_signed ? "min_s" : "min_u")
                                    : (ct->is_signed ? "max_s" : "max_u"));
        sb_printf(&e->cur_body_buf, "    %s = %s.%s %s, %s\n", r, iop, pt, ac.reg, bc.reg);
        return (Val){ r, ct, false, 0 };
    }
    if ((strcmp(op, "Clz") == 0 || strcmp(op, "Ctz") == 0 || strcmp(op, "PopCnt") == 0 ||
         strcmp(op, "BSwap") == 0 || strcmp(op, "BitRev") == 0) && nargs == 1) {
        Val v = emit_expr(e, args->kids[0]);
        if (strcmp(op, "BSwap") == 0 &&
            (v.ty->kind == TY_BOOL || (v.ty->kind == TY_INT && v.ty->bits == 8))) {
            return v;
        }
        const char *r = fresh_reg(e);
        const char *pir_op = "popcnt";
        if (strcmp(op, "Clz") == 0) pir_op = "clz";
        else if (strcmp(op, "Ctz") == 0) pir_op = "ctz";
        else if (strcmp(op, "BSwap") == 0) pir_op = "bswap";
        else if (strcmp(op, "BitRev") == 0) pir_op = "bitrev";
        sb_printf(&e->cur_body_buf, "    %s = %s.%s %s\n", r, pir_op, pir_scalar_type(e, v.ty), v.reg);
        return (Val){ r, v.ty, false, 0 };
    }
    if ((strcmp(op, "RotL") == 0 || strcmp(op, "RotR") == 0) && nargs == 2) {
        Val a = emit_expr(e, args->kids[0]);
        Val b = emit_coerce(e, emit_expr(e, args->kids[1]), a.ty);
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = %s.%s %s, %s\n",
                  r, strcmp(op, "RotL") == 0 ? "rotl" : "rotr",
                  pir_scalar_type(e, a.ty), a.reg, b.reg);
        return (Val){ r, a.ty, false, 0 };
    }
    if (strcmp(op, "Len") == 0 && nargs == 1) {
        Type *t = sema_infer_expr(e->sema, args->kids[0]);
        if (t->kind == TY_ARRAY) {
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = const.i64 %" PRId64 "\n", r, t->arr_len);
            return (Val){ r, e->sema->ty_i64, false, 0 };
        }
        if (t->kind == TY_SLICE || is_str_slice_type(t)) {
            Val lv = emit_lvalue(e, args->kids[0]);
            const char *lr = NULL;
            emit_slice_unpack(e, lv, NULL, &lr);
            return emit_coerce(e, (Val){ lr, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i64);
        }
        if (t->kind == TY_STRING) {
            if (is_str_pascal_type(t)) {
                Val sv = emit_expr(e, args->kids[0]);
                const char *l64 = NULL;
                emit_pascal_str_unpack(e, sv, NULL, &l64);
                return (Val){ l64, e->sema->ty_i64, false, 0 };
            }
            Val sv = emit_expr(e, args->kids[0]);
            const char *r = emit_call_strlen_i64(e, sv.reg);
            return (Val){ r, e->sema->ty_i64, false, 0 };
        }
    }
    if ((strcmp(op, "Low") == 0 || strcmp(op, "High") == 0) && nargs == 1) {
        return emit_low_high(e, args->kids[0], strcmp(op, "Low") == 0);
    }
    if (strcmp(op, "Alloc") == 0 && nargs == 1) {
        const char *r = emit_call_malloc_val(e, emit_expr(e, args->kids[0]));
        return (Val){ r, e->sema->ty_ptr_void, false, 0 };
    }
    if (strcmp(op, "Realloc") == 0 && nargs == 2) {
        ensure_libc_extern(e, "realloc", ".proc extern @realloc (%p: ptr, %n: iptr) : ptr, cc \"c\"");
        Val p = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_ptr_void);
        Val sz = emit_coerce(e, emit_expr(e, args->kids[1]), e->sema->ty_iptr_u);
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = call @realloc(%s, %s)\n", r, p.reg, sz.reg);
        return (Val){ r, e->sema->ty_ptr_void, false, 0 };
    }
    if (strcmp(op, "Free") == 0 && nargs == 1) {
        ensure_libc_extern(e, "free", ".proc extern @free (%p: ptr) : void, cc \"c\"");
        Val p = emit_expr(e, args->kids[0]);
        sb_printf(&e->cur_body_buf, "    call @free(%s)\n", p.reg);
        return (Val){ "0", e->sema->ty_void, false, 0 };
    }
    if (strcmp(op, "MemZero") == 0 && nargs == 2) {
        Val p = emit_expr(e, args->kids[0]);
        Val nbytes = emit_coerce(e, emit_expr(e, args->kids[1]), e->sema->ty_iptr_s);
        sb_printf(&e->cur_body_buf, "    memset %s, 0, %s, align 1\n", p.reg, nbytes.reg);
        return (Val){ "0", e->sema->ty_void, false, 0 };
    }
    if (strcmp(op, "MemCopy") == 0 && nargs == 3) {
        Val dst = emit_expr(e, args->kids[0]);
        Val src = emit_expr(e, args->kids[1]);
        Val nbytes = emit_coerce(e, emit_expr(e, args->kids[2]), e->sema->ty_iptr_s);
        sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %s, align 1\n", dst.reg, src.reg, nbytes.reg);
        return (Val){ "0", e->sema->ty_void, false, 0 };
    }
    if (strcmp(op, "MemMove") == 0 && nargs == 3) {
        Val dst = emit_expr(e, args->kids[0]);
        Val src = emit_expr(e, args->kids[1]);
        Val nbytes = emit_coerce(e, emit_expr(e, args->kids[2]), e->sema->ty_iptr_s);
        sb_printf(&e->cur_body_buf, "    memmove %s, %s, %s, align 1\n", dst.reg, src.reg, nbytes.reg);
        return (Val){ "0", e->sema->ty_void, false, 0 };
    }
    if (strcmp(op, "MemCmp") == 0 && nargs == 3) {
        Val a = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_ptr_void);
        Val b = emit_coerce(e, emit_expr(e, args->kids[1]), e->sema->ty_ptr_void);
        const char *r = emit_call_memcmp_val(e, a.reg, b.reg, emit_expr(e, args->kids[2]));
        return (Val){ r, e->sema->ty_i32, false, 0 };
    }
    if (strcmp(op, "Exit") == 0 && nargs == 1) {
        ensure_libc_extern(e, "exit", ".proc extern @exit (%code: i32 signext) : void, cc \"c\"");
        Val code = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_i32);
        sb_printf(&e->cur_body_buf, "    call @exit(%s)\n", code.reg);
        return (Val){ "0", e->sema->ty_void, false, 0 };
    }
    if (strcmp(op, "IntToStr") == 0 && nargs == 1) {
        ensure_libc_extern(e, "snprintf", ".proc extern @snprintf (%b: ptr, %n: iptr, %f: ptr, ...) : i32, cc \"c\", signext");
        Val v = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_i64);
        const char *fmt = intern_str_lit(e, "%lld");
        const char *fp = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp, fmt);
        if (is_str_pascal_type(e->sema->ty_string)) {
            const char *buf = fresh_reg(e);
            const char *nlen = fresh_reg(e);
            sb_printf(&e->cur_alloca_buf, "    %s = alloca array(32, i8), align 1\n", buf);
            sb_printf(&e->cur_body_buf, "    %s = call @snprintf(%s, 32, %s, %s)\n", nlen, buf, fp, v.reg);
            return emit_pascal_str_pack(e, buf, (Val){ nlen, e->sema->ty_i32, false, 0 });
        }
        const char *buf = emit_call_malloc_iptr(e, "32");
        const char *nlen = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = call @snprintf(%s, 32, %s, %s)\n", nlen, buf, fp, v.reg);
        if (is_str_slice_type(e->sema->ty_string)) {
            Val li = emit_coerce(e, (Val){ nlen, e->sema->ty_i32, false, 0 }, e->sema->ty_iptr_s);
            return emit_slice_pack(e, e->sema->ty_string, buf, li.reg);
        }
        return (Val){ buf, e->sema->ty_string, false, 0 };
    }
    if (strcmp(op, "FloatToStr") == 0 && nargs == 1) {
        ensure_libc_extern(e, "snprintf", ".proc extern @snprintf (%b: ptr, %n: iptr, %f: ptr, ...) : i32, cc \"c\", signext");
        Val v = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_f64);
        const char *fmt = intern_str_lit(e, "%g");
        const char *fp = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp, fmt);
        if (is_str_pascal_type(e->sema->ty_string)) {
            const char *buf = fresh_reg(e);
            const char *nlen = fresh_reg(e);
            sb_printf(&e->cur_alloca_buf, "    %s = alloca array(64, i8), align 1\n", buf);
            sb_printf(&e->cur_body_buf, "    %s = call @snprintf(%s, 64, %s, %s)\n", nlen, buf, fp, v.reg);
            return emit_pascal_str_pack(e, buf, (Val){ nlen, e->sema->ty_i32, false, 0 });
        }
        const char *buf = emit_call_malloc_iptr(e, "64");
        const char *nlen = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = call @snprintf(%s, 64, %s, %s)\n", nlen, buf, fp, v.reg);
        if (is_str_slice_type(e->sema->ty_string)) {
            Val li = emit_coerce(e, (Val){ nlen, e->sema->ty_i32, false, 0 }, e->sema->ty_iptr_s);
            return emit_slice_pack(e, e->sema->ty_string, buf, li.reg);
        }
        return (Val){ buf, e->sema->ty_string, false, 0 };
    }
    if (strcmp(op, "StrToInt") == 0 && nargs == 1) {
        ensure_libc_extern(e, "strtoll", ".proc extern @strtoll (%s: ptr, %e: ptr, %b: i32 signext) : i64, cc \"c\"");
        Val s = emit_expr(e, args->kids[0]);
        const char *sp = s.reg;
        if (is_str_pascal_type(s.ty)) {
            sp = emit_pascal_str_to_cstr(e, s);
        } else if (is_str_slice_type(s.ty)) {
            emit_slice_unpack(e, s, &sp, NULL);
        }
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = call @strtoll(%s, null, 10)\n", r, sp);
        return (Val){ r, e->sema->ty_i64, false, 0 };
    }
    if (strcmp(op, "StrToFloat") == 0 && nargs == 1) {
        ensure_libc_extern(e, "strtod", ".proc extern @strtod (%s: ptr, %e: ptr) : f64, cc \"c\"");
        Val s = emit_expr(e, args->kids[0]);
        const char *sp = s.reg;
        if (is_str_pascal_type(s.ty)) {
            sp = emit_pascal_str_to_cstr(e, s);
        } else if (is_str_slice_type(s.ty)) {
            emit_slice_unpack(e, s, &sp, NULL);
        }
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = call @strtod(%s, null)\n", r, sp);
        return (Val){ r, e->sema->ty_f64, false, 0 };
    }
    if (strcmp(op, "ArgCount") == 0 && nargs == 0) {
        const char *ap = fresh_reg(e), *ac = fresh_reg(e), *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = addr @__boot_argc\n", ap);
        sb_printf(&e->cur_body_buf, "    %s = load.i32 %s, align 4\n", ac, ap);
        sb_printf(&e->cur_body_buf, "    %s = sub.i32 %s, 1\n", r, ac);
        return (Val){ r, e->sema->ty_i32, false, 0 };
    }
    if (strcmp(op, "ArgStr") == 0 && nargs == 1) {
        return emit_arg_str(e, args->kids[0]);
    }

    fprintf(e->err, "pirboot:%u:%u: error: unknown or invalid intrinsic '%s'\n", n->line, n->col, op);
    e->failed = true;
    return (Val){ "0", e->sema->ty_i32, false, 0 };
}

static void format_pir_float(double v, char *buf, size_t sz) {
    if (isnan(v)) {
        snprintf(buf, sz, "nan");
        return;
    }
    if (isinf(v)) {
        snprintf(buf, sz, "%s", v < 0.0 ? "-inf" : "inf");
        return;
    }
    snprintf(buf, sz, "%.17g", v);
    if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E')) {
        size_t len = strlen(buf);
        if (len + 2 < sz) {
            buf[len] = '.';
            buf[len + 1] = '0';
            buf[len + 2] = '\0';
        }
    }
}

static Val emit_numeric_binop(PirEmit *e, const char *op, Val lv, Val rv,
                              bool allow_logical_bitwise, uint32_t line, uint32_t col) {
    /* Float division `/` always promotes to f64 */
    if (strcmp(op, "FDiv") == 0) {
        Val lc = emit_coerce(e, lv, e->sema->ty_f64);
        Val rc = emit_coerce(e, rv, e->sema->ty_f64);
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = fdiv.f64 %s, %s\n", r, lc.reg, rc.reg);
        return (Val){ r, e->sema->ty_f64, false, 0 };
    }

    Type *ct = sema_common_arith_type(e->sema, lv.ty, rv.ty);
    Val lc = emit_coerce(e, lv, ct);
    Val rc = emit_coerce(e, rv, ct);
    const char *pt = pir_scalar_type(e, ct);
    const char *r = fresh_reg(e);

    /* Floating-point arithmetic */
    if (ct->kind == TY_FLOAT) {
        if (strcmp(op, "Rem") == 0) {
            ensure_libc_extern(e, "fmod", ".proc extern @fmod (%a: f64, %b: f64) : f64, cc \"c\"");
            Val lf = emit_coerce(e, lc, e->sema->ty_f64);
            Val rf = emit_coerce(e, rc, e->sema->ty_f64);
            sb_printf(&e->cur_body_buf, "    %s = call @fmod(%s, %s)\n", r, lf.reg, rf.reg);
            return emit_coerce(e, (Val){ r, e->sema->ty_f64, false, 0 }, ct);
        }
        const char *fop = NULL;
        if (strcmp(op, "Add") == 0) fop = "fadd";
        else if (strcmp(op, "Sub") == 0) fop = "fsub";
        else if (strcmp(op, "Mul") == 0) fop = "fmul";
        else if (strcmp(op, "Div") == 0) fop = "fdiv";
        else if (strcmp(op, "Min") == 0) fop = "fmin";
        else if (strcmp(op, "Max") == 0) fop = "fmax";
        else {
            fprintf(e->err, "pirboot:%u:%u: error: unsupported float binary op '%s'\n", line, col, op);
            e->failed = true;
            return (Val){ "0.0", ct, false, 0 };
        }
        sb_printf(&e->cur_body_buf, "    %s = %s.%s %s, %s\n", r, fop, pt, lc.reg, rc.reg);
        return (Val){ r, ct, false, 0 };
    }

    /* Integer arithmetic, div/rem, bitwise, shifts, rotates, min/max */
    if (strcmp(op, "Add") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = add.%s %s, %s%s\n", r, pt, lc.reg, rc.reg, arith_ovf_flag(e, ct));
    } else if (strcmp(op, "AddWrap") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = add.%s %s, %s\n", r, pt, lc.reg, rc.reg);
    } else if (strcmp(op, "AddTrap") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = add.%s %s, %s %s\n", r, pt, lc.reg, rc.reg, ct->is_signed ? "[trap_s]" : "[trap_u]");
    } else if (strcmp(op, "Sub") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = sub.%s %s, %s%s\n", r, pt, lc.reg, rc.reg, arith_ovf_flag(e, ct));
    } else if (strcmp(op, "SubWrap") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = sub.%s %s, %s\n", r, pt, lc.reg, rc.reg);
    } else if (strcmp(op, "SubTrap") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = sub.%s %s, %s %s\n", r, pt, lc.reg, rc.reg, ct->is_signed ? "[trap_s]" : "[trap_u]");
    } else if (strcmp(op, "Mul") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = mul.%s %s, %s%s\n", r, pt, lc.reg, rc.reg, arith_ovf_flag(e, ct));
    } else if (strcmp(op, "MulWrap") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = mul.%s %s, %s\n", r, pt, lc.reg, rc.reg);
    } else if (strcmp(op, "MulTrap") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = mul.%s %s, %s %s\n", r, pt, lc.reg, rc.reg, ct->is_signed ? "[trap_s]" : "[trap_u]");
    } else if (strcmp(op, "Div") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = %s.%s %s, %s%s\n",
                  r, ct->is_signed ? "div_s" : "div_u", pt, lc.reg, rc.reg, div_flag(e, ct->is_signed));
    } else if (strcmp(op, "Rem") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = %s.%s %s, %s%s\n",
                  r, ct->is_signed ? "rem_s" : "rem_u", pt, lc.reg, rc.reg, div_flag(e, ct->is_signed));
    } else if (strcmp(op, "BitAnd") == 0 || (allow_logical_bitwise && strcmp(op, "LogAnd") == 0)) {
        sb_printf(&e->cur_body_buf, "    %s = and.%s %s, %s\n", r, pt, lc.reg, rc.reg);
    } else if (strcmp(op, "BitOr") == 0 || (allow_logical_bitwise && strcmp(op, "LogOr") == 0)) {
        sb_printf(&e->cur_body_buf, "    %s = or.%s %s, %s\n", r, pt, lc.reg, rc.reg);
    } else if (strcmp(op, "BitXor") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = xor.%s %s, %s\n", r, pt, lc.reg, rc.reg);
    } else if (strcmp(op, "Shl") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = shl.%s %s, %s%s\n", r, pt, lc.reg, rc.reg, shift_flag(e));
    } else if (strcmp(op, "Shr") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = %s.%s %s, %s%s\n",
                  r, ct->is_signed ? "sar" : "shr", pt, lc.reg, rc.reg, shift_flag(e));
    } else if (strcmp(op, "ShrU") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = shr.%s %s, %s%s\n", r, pt, lc.reg, rc.reg, shift_flag(e));
    } else if (strcmp(op, "RotL") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = rotl.%s %s, %s\n", r, pt, lc.reg, rc.reg);
    } else if (strcmp(op, "RotR") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = rotr.%s %s, %s\n", r, pt, lc.reg, rc.reg);
    } else if (strcmp(op, "Min") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = %s.%s %s, %s\n", r, ct->is_signed ? "min_s" : "min_u", pt, lc.reg, rc.reg);
    } else if (strcmp(op, "Max") == 0) {
        sb_printf(&e->cur_body_buf, "    %s = %s.%s %s, %s\n", r, ct->is_signed ? "max_s" : "max_u", pt, lc.reg, rc.reg);
    } else {
        fprintf(e->err, "pirboot:%u:%u: error: unknown binary op '%s'\n", line, col, op);
        e->failed = true;
        return (Val){ "0", ct, false, 0 };
    }
    return (Val){ r, ct, false, 0 };
}

static Val emit_expr(PirEmit *e, Node *n) {
    if (!n) return (Val){ "0", e->sema->ty_i32, false , 0 };

    switch ((int)n->kind) {
    case NODE_LIT_INT:
    case NODE_INT: {
        int64_t v = (n->kind == NODE_INT) ? n->ival :
                    (n->nkids > 0 && n->kids[0] ? n->kids[0]->ival : 0);
        Type *t = (v > INT32_MAX || v < INT32_MIN) ? e->sema->ty_i64 : e->sema->ty_i32;
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = const.%s %" PRId64 "\n", r, pir_scalar_type(e, t), v);
        return (Val){ r, t, false , 0 };
    }
    case NODE_LIT_FLOAT:
    case NODE_FLOAT: {
        double v = (n->kind == NODE_FLOAT) ? n->fval :
                   (n->nkids > 0 && n->kids[0] ? n->kids[0]->fval : 0.0);
        const char *r = fresh_reg(e);
        char fbuf[64];
        format_pir_float(v, fbuf, sizeof(fbuf));
        sb_printf(&e->cur_body_buf, "    %s = const.f64 %s\n", r, fbuf);
        return (Val){ r, e->sema->ty_f64, false , 0 };
    }
    case NODE_LIT_CHAR: {
        int64_t v = (n->nkids > 0 && n->kids[0]) ? n->kids[0]->ival : 0;
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = const.i8 %" PRId64 "\n", r, v & 0xFF);
        return (Val){ r, e->sema->ty_u8, false , 0 };
    }
    case NODE_LIT_BOOL:
    case NODE_BOOL: {
        int64_t v = (n->kind == NODE_BOOL) ? n->ival :
                    (n->nkids > 0 && n->kids[0] ? n->kids[0]->ival : 0);
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = const.i8 %d\n", r, v ? 1 : 0);
        return (Val){ r, e->sema->ty_bool, false , 0 };
    }
    case NODE_LIT_NULL: {
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = const.ptr null\n", r);
        return (Val){ r, e->sema->ty_ptr_void, false , 0 };
    }
    case NODE_LIT_STR:
    case NODE_STR: {
        const char *s = "";
        size_t slen = 0;
        str_node_text_len(n, &s, &slen);
        const char *sym = intern_str_lit_n(e, s, slen);
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", r, sym);
        if (is_str_pascal_type(e->sema->ty_string)) {
            size_t clen = slen > 255 ? 255 : slen;
            const char *slot = fresh_reg(e);
            sb_printf(&e->cur_alloca_buf, "    %s = alloca array(256, i8), align 1\n", slot);
            sb_printf(&e->cur_body_buf, "    memset %s, 0, 256, align 1\n", slot);
            sb_printf(&e->cur_body_buf, "    store.i8 %zu, %s, align 1\n", clen, slot);
            if (clen > 0) {
                const char *dp = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = ptr_add.iptr %s, 1\n", dp, slot);
                sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %zu, align 1\n", dp, r, clen);
            }
            return (Val){ slot, e->sema->ty_string, true, 1 };
        }
        if (is_str_slice_type(e->sema->ty_string)) {
            const char *lc = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = const.iptr %" PRIu64 "\n", lc, (uint64_t)slen);
            return emit_slice_pack(e, e->sema->ty_string, r, lc);
        }
        return (Val){ r, e->sema->ty_string, false , 0 };
    }
    case NODE_IDENT: {
        const char *nm = (n->nkids > 0 && n->kids[0]) ? n->kids[0]->tag : "";
        const char *cnm = sema_canon(e->sema, nm);
        /* 1. Local scopes first */
        SymEntry *sym = sema_lookup_local(e->sema, nm);
        /* 2. Implicit Self.field inside record methods (before globals) */
        if (!sym) {
            SymEntry *self = sema_lookup_local(e->sema, "self");
            if (self && self->kind == SYM_PARAM && self->ty && self->ty->kind == TY_PTR && self->ty->elem &&
                (self->ty->elem->kind == TY_STRUCT || self->ty->elem->kind == TY_UNION)) {
                FieldPath fp;
                if (sema_find_field_path(e->sema, self->ty->elem, nm, &fp)) {
                    Val lv = emit_lvalue(e, n);
                    return emit_load_from_addr_align(e, lv.reg, lv.ty, lv.align);
                }
            }
            (void)cnm;
            /* 3. Global scope */
            sym = sema_lookup_global(e->sema, nm);
        }
        if (sym && (sym->kind == SYM_CONST || sym->kind == SYM_ENUM_VAL) && sym->has_const_val) {
            const char *r = fresh_reg(e);
            if (sym->ty->kind == TY_FLOAT) {
                char fbuf[64];
                format_pir_float(sym->const_fval, fbuf, sizeof(fbuf));
                sb_printf(&e->cur_body_buf, "    %s = const.%s %s\n",
                          r, pir_scalar_type(e, sym->ty), fbuf);
            } else if (sym->ty->kind == TY_STRING && sym->const_sval) {
                size_t slen = sym->const_slen;
                const char *ssym = intern_str_lit_n(e, sym->const_sval, slen);
                sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", r, ssym);
                if (is_str_pascal_type(sym->ty)) {
                    size_t clen = slen > 255 ? 255 : slen;
                    const char *slot = fresh_reg(e);
                    sb_printf(&e->cur_alloca_buf, "    %s = alloca array(256, i8), align 1\n", slot);
                    sb_printf(&e->cur_body_buf, "    memset %s, 0, 256, align 1\n", slot);
                    sb_printf(&e->cur_body_buf, "    store.i8 %zu, %s, align 1\n", clen, slot);
                    if (clen > 0) {
                        const char *dp = fresh_reg(e);
                        sb_printf(&e->cur_body_buf, "    %s = ptr_add.iptr %s, 1\n", dp, slot);
                        sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %zu, align 1\n", dp, r, clen);
                    }
                    return (Val){ slot, sym->ty, true, 1 };
                }
                if (is_str_slice_type(sym->ty)) {
                    const char *lc = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = const.iptr %" PRIu64 "\n", lc, (uint64_t)slen);
                    return emit_slice_pack(e, sym->ty, r, lc);
                }
            } else {
                sb_printf(&e->cur_body_buf, "    %s = const.%s %" PRId64 "\n",
                          r, pir_scalar_type(e, sym->ty), sym->const_ival);
            }
            return (Val){ r, sym->ty, false , 0 };
        }
        /* Pascal zero-arg function call without parentheses (gated by policy) */
        if (sym && sym->kind == SYM_FUNC && sym->ty && sym->ty->kind == TY_FUNC) {
            if (e->spec->policy.implicit_zero_arg_call && sym->ty->nparams == 0) {
                Node fake_call;
                memset(&fake_call, 0, sizeof(fake_call));
                fake_call.kind = NODE_CALL;
                fake_call.line = n->line;
                fake_call.col = n->col;
                Node *kids[2] = { n, NULL };
                fake_call.kids = kids;
                fake_call.nkids = 2;
                return emit_call(e, &fake_call);
            }
            /* Function value (pointer to function) for callbacks / function pointers */
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", r, sym->pir_name);
            return (Val){ r, sym->ty, false, 0 };
        }
        Val lv = emit_lvalue(e, n);
        return emit_load_from_addr_align(e, lv.reg, lv.ty, lv.align);
    }
    case NODE_QUAL: {
        if (n->nkids >= 2 && n->kids[0] && n->kids[0]->tag && n->kids[1] && n->kids[1]->tag) {
            SymEntry *te = sema_lookup(e->sema, n->kids[0]->tag);
            if (te && te->kind == SYM_TYPE && te->ty && te->ty->kind == TY_ENUM) {
                const char *cin = sema_canon(e->sema, n->kids[1]->tag);
                for (uint32_t i = 0; i < te->ty->n_enum_items; i++) {
                    if (sema_canon(e->sema, te->ty->enum_items[i].name) == cin) {
                        const char *r = fresh_reg(e);
                        sb_printf(&e->cur_body_buf, "    %s = const.%s %" PRId64 "\n",
                                  r, pir_scalar_type(e, te->ty), te->ty->enum_items[i].val);
                        return (Val){ r, te->ty, false, 0 };
                    }
                }
            }
        }
        const char *qnm = boot_mangle_name(e->spec, n);
        Node tmp_id;
        memset(&tmp_id, 0, sizeof(tmp_id));
        tmp_id.kind = NODE_IDENT;
        tmp_id.line = n->line;
        tmp_id.col = n->col;
        Node *id_s = node_str(&e->spec->arena, qnm);
        Node *kids[1] = { id_s };
        tmp_id.kids = kids;
        tmp_id.nkids = 1;
        return emit_expr(e, &tmp_id);
    }
    case NODE_FIELD: {
        /* Scoped/qualified enum item access: EnumName.Item */
        if (n->nkids >= 2 && n->kids[0] && n->kids[0]->kind == NODE_IDENT &&
            n->kids[0]->nkids > 0 && n->kids[0]->kids[0] && n->kids[0]->kids[0]->tag &&
            n->kids[1] && n->kids[1]->tag) {
            SymEntry *te = sema_lookup(e->sema, n->kids[0]->kids[0]->tag);
            if (te && te->kind == SYM_TYPE && te->ty && te->ty->kind == TY_ENUM) {
                const char *cin = sema_canon(e->sema, n->kids[1]->tag);
                for (uint32_t i = 0; i < te->ty->n_enum_items; i++) {
                    if (sema_canon(e->sema, te->ty->enum_items[i].name) == cin) {
                        const char *r = fresh_reg(e);
                        sb_printf(&e->cur_body_buf, "    %s = const.%s %" PRId64 "\n",
                                  r, pir_scalar_type(e, te->ty), te->ty->enum_items[i].val);
                        return (Val){ r, te->ty, false, 0 };
                    }
                }
                fprintf(e->err, "pirboot:%u:%u: error: unknown enum item '%s.%s'\n",
                        n->line, n->col, te->ty->name, n->kids[1]->tag);
                e->failed = true;
                return (Val){ "0", te->ty, false, 0 };
            }
        }
        Val lv = emit_lvalue(e, n);
        return emit_load_from_addr_align(e, lv.reg, lv.ty, lv.align);
    }
    case NODE_TUPLE_GET:
    case NODE_INDEX:
    case NODE_DEREF: {
        Val lv = emit_lvalue(e, n);
        return emit_load_from_addr_align(e, lv.reg, lv.ty, lv.align);
    }
    case NODE_VOLATILE_LOAD: {
        Val pv = emit_expr(e, n->kids[0]);
        Type *elem = (pv.ty && pv.ty->kind == TY_PTR && pv.ty->elem) ? pv.ty->elem : e->sema->ty_i32;
        sema_compute_layout(e->sema, elem);
        uint64_t al = elem->align ? elem->align : 1;
        if (is_agg_type(elem)) {
            return (Val){ pv.reg, elem, true, 0 };
        }
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = load.%s %s, align %" PRIu64 " [volatile]\n",
                  r, pir_scalar_type(e, elem), pv.reg, al);
        return (Val){ r, elem, false, 0 };
    }
    case NODE_ADDR_OF: {
        Val lv = emit_lvalue(e, n->kids[0]);
        return (Val){ lv.reg, sema_make_ptr(e->sema, lv.ty), false , 0 };
    }
    case NODE_CAST: {
        Type *dst = sema_resolve_type_node(e->sema, n->kids[0]);
        Val v = emit_expr(e, n->kids[1]);
        return emit_coerce(e, v, dst);
    }
    case NODE_BITCAST: {
        Type *dst = sema_resolve_type_node(e->sema, n->kids[0]);
        Val v = emit_expr(e, n->kids[1]);
        const char *src_p = pir_scalar_type(e, v.ty);
        const char *dst_p = pir_scalar_type(e, dst);
        const char *r = fresh_reg(e);
        if (strcmp(src_p, dst_p) == 0) {
            sb_printf(&e->cur_body_buf, "    %s = copy.%s %s\n", r, dst_p, v.reg);
        } else {
            char cast_op[96];
            fmt_cast_op(v.reg, src_p, cast_op, sizeof(cast_op));
            sb_printf(&e->cur_body_buf, "    %s = bitcast.%s %s\n", r, dst_p, cast_op);
        }
        return (Val){ r, dst, false, 0 };
    }
    case NODE_SIZEOF:
    case NODE_ALIGNOF: {
        Type *t = NULL;
        Node *arg = n->kids[0];
        if (arg->kind >= NODE_TY_VOID && arg->kind <= NODE_TY_INFER) {
            t = sema_resolve_type_node(e->sema, arg);
        } else if (arg->kind == NODE_IDENT && arg->nkids > 0) {
            SymEntry *te = sema_lookup(e->sema, arg->kids[0]->tag);
            if (te) t = te->ty;
        }
        if (!t) t = sema_infer_expr(e->sema, arg);
        sema_compute_layout(e->sema, t);
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = const.i64 %" PRIu64 "\n",
                  r, n->kind == NODE_ALIGNOF ? t->align : t->size);
        return (Val){ r, e->sema->ty_i64, false , 0 };
    }
    case NODE_OFFSETOF: {
        Type *t = NULL;
        Node *arg = (n->nkids > 0) ? n->kids[0] : NULL;
        const char *fname = (n->nkids > 1 && n->kids[1] && n->kids[1]->tag) ? n->kids[1]->tag : "";
        if (arg) {
            if (arg->kind >= NODE_TY_VOID && arg->kind <= NODE_TY_INFER) {
                t = sema_resolve_type_node(e->sema, arg);
            } else if (arg->kind == NODE_IDENT && arg->nkids > 0) {
                SymEntry *te = sema_lookup(e->sema, arg->kids[0]->tag);
                if (te) t = te->ty;
            } else if (arg->kind == NODE_STR && arg->tag) {
                SymEntry *te = sema_lookup(e->sema, arg->tag);
                if (te) t = te->ty;
            }
        }
        FieldPath fp;
        uint64_t off = 0;
        if (t && sema_find_field_path(e->sema, t, fname, &fp)) {
            off = fp.byte_offset;
        } else {
            fprintf(e->err, "pirboot:%u:%u: error: OffsetOf unknown field '%s'\n", n->line, n->col, fname);
            e->failed = true;
        }
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = const.i64 %" PRIu64 "\n", r, off);
        return (Val){ r, e->sema->ty_i64, false, 0 };
    }
    case NODE_ASSIGN_EXPR: {
        Val lv = emit_lvalue(e, n->kids[0]);
        Val rv = emit_expr(e, n->kids[1]);
        if (is_agg_type(lv.ty)) {
            emit_store_to_addr_align(e, lv.reg, lv.ty, rv, lv.align);
            return lv;
        }
        Val c = emit_coerce(e, rv, lv.ty);
        emit_store_to_addr_align(e, lv.reg, lv.ty, c, lv.align);
        return c;
    }
    case NODE_COMPOUND_ASSIGN: {
        const char *op = (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) ? n->kids[0]->tag : "Add";
        Val lv = emit_lvalue(e, n->kids[1]);
        Val cur = emit_load_from_addr_align(e, lv.reg, lv.ty, lv.align);
        Val rv = emit_expr(e, n->kids[2]);
        Val res_v = cur;
        if (cur.ty->kind == TY_PTR && is_int_like(rv.ty) &&
            (strcmp(op, "Add") == 0 || strcmp(op, "Sub") == 0)) {
            Val idx = emit_coerce(e, rv, e->sema->ty_i64);
            const char *idx_reg = idx.reg;
            if (strcmp(op, "Sub") == 0) {
                const char *neg = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = neg.i64 %s\n", neg, idx_reg);
                idx_reg = neg;
            }
            Type *el = (cur.ty->elem && cur.ty->elem->kind != TY_VOID) ? cur.ty->elem : e->sema->ty_u8;
            StrBuf et_s;
            sb_init(&et_s);
            format_elem_ptr_type_sb(e, el, &et_s);
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %s\n", r, et_s.data, cur.reg, idx_reg);
            sb_free(&et_s);
            res_v = (Val){ r, cur.ty, false, 0 };
        } else {
            Val op_res = emit_numeric_binop(e, op, cur, rv, false, n->line, n->col);
            res_v = emit_coerce(e, op_res, lv.ty);
        }
        emit_store_to_addr_align(e, lv.reg, lv.ty, res_v, lv.align);
        return res_v;
    }
    case NODE_STEP_EXPR: {
        const char *op = (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) ? n->kids[0]->tag : "PreInc";
        bool is_post = (strcmp(op, "PostInc") == 0 || strcmp(op, "PostDec") == 0);
        bool is_dec = (strcmp(op, "PreDec") == 0 || strcmp(op, "PostDec") == 0);
        Val lv = emit_lvalue(e, n->kids[1]);
        Val old_v = emit_load_from_addr_align(e, lv.reg, lv.ty, lv.align);
        Val new_v = old_v;
        if (old_v.ty->kind == TY_PTR) {
            Type *el = (old_v.ty->elem && old_v.ty->elem->kind != TY_VOID) ? old_v.ty->elem : e->sema->ty_u8;
            StrBuf et_s;
            sb_init(&et_s);
            format_elem_ptr_type_sb(e, el, &et_s);
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %s\n",
                      r, et_s.data, old_v.reg, is_dec ? "-1" : "1");
            sb_free(&et_s);
            new_v = (Val){ r, old_v.ty, false, 0 };
        } else if (old_v.ty->kind == TY_FLOAT) {
            const char *pt = pir_scalar_type(e, old_v.ty);
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = %s.%s %s, 1.0\n",
                      r, is_dec ? "fsub" : "fadd", pt, old_v.reg);
            new_v = (Val){ r, old_v.ty, false, 0 };
        } else {
            const char *pt = pir_scalar_type(e, old_v.ty);
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = %s.%s %s, 1%s\n",
                      r, is_dec ? "sub" : "add", pt, old_v.reg, arith_ovf_flag(e, old_v.ty));
            new_v = (Val){ r, old_v.ty, false, 0 };
        }
        emit_store_to_addr_align(e, lv.reg, lv.ty, new_v, lv.align);
        return is_post ? old_v : new_v;
    }
    case NODE_TERNARY: {
        Type *res_ty = sema_infer_expr(e->sema, n);
        sema_compute_layout(e->sema, res_ty);
        const char *slot = NULL;
        if (res_ty && res_ty->kind != TY_VOID) {
            StrBuf ts;
            sb_init(&ts);
            format_pir_type_sb(e, res_ty, &ts);
            slot = fresh_reg(e);
            sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                      slot, ts.data, res_ty->align ? res_ty->align : 1);
            sb_free(&ts);
        }
        Val cond = emit_coerce(e, emit_expr(e, n->kids[0]), e->sema->ty_bool);
        uint32_t then_b = fresh_blk(e);
        uint32_t else_b = fresh_blk(e);
        uint32_t end_b = fresh_blk(e);
        sb_printf(&e->cur_body_buf, "    br %s, L%u, L%u\n", cond.reg, then_b, else_b);
        emit_label(e, then_b);
        Val tv = emit_expr(e, n->kids[1]);
        if (slot && !e->block_terminated) emit_store_to_addr(e, slot, res_ty, tv);
        if (!e->block_terminated) sb_printf(&e->cur_body_buf, "    jmp L%u\n", end_b);
        emit_label(e, else_b);
        Val ev = emit_expr(e, n->kids[2]);
        if (slot && !e->block_terminated) emit_store_to_addr(e, slot, res_ty, ev);
        if (!e->block_terminated) sb_printf(&e->cur_body_buf, "    jmp L%u\n", end_b);
        emit_label(e, end_b);
        if (!slot) return (Val){ "0", e->sema->ty_void, false, 0 };
        return emit_load_from_addr(e, slot, res_ty);
    }
    case NODE_BLOCK_EXPR: {
        sema_push_scope(e->sema);
        e->scope_depth++;
        uint32_t defer_base = e->ndefers;
        if (n->nkids > 0 && n->kids[0]) {
            emit_stmt(e, n->kids[0]);
        }
        Val rv = { "0", e->sema->ty_void, false, 0 };
        if (!e->block_terminated && n->nkids > 1 && n->kids[1] && n->kids[1]->kind != NODE_NONE) {
            rv = emit_expr(e, n->kids[1]);
        }
        if (!e->block_terminated) {
            emit_defers_down_to(e, defer_base);
        }
        e->ndefers = defer_base;
        e->scope_depth--;
        sema_pop_scope(e->sema);
        return rv;
    }
    case NODE_ARRAY_LIT: {
        Node *elems = (n->nkids > 0) ? n->kids[0] : NULL;
        uint32_t nel = (elems && elems->kind == NODE_LIST) ? elems->nkids : 0;
        Type *at = sema_infer_expr(e->sema, n);
        sema_compute_layout(e->sema, at);
        StrBuf ts, ets;
        sb_init(&ts);
        sb_init(&ets);
        format_pir_type_sb(e, at, &ts);
        format_elem_ptr_type_sb(e, at->elem, &ets);
        const char *slot = fresh_reg(e);
        sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                  slot, ts.data, at->align ? at->align : 1);
        for (uint32_t i = 0; i < nel; i++) {
            Val ev = emit_expr(e, elems->kids[i]);
            const char *ep = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %u\n", ep, ets.data, slot, i);
            emit_store_to_addr(e, ep, at->elem, ev);
        }
        sb_free(&ts);
        sb_free(&ets);
        return (Val){ slot, at, true, 0 };
    }
    case NODE_STRUCT_LIT: {
        Type *st = (n->nkids > 0) ? sema_resolve_type_node(e->sema, n->kids[0]) : e->sema->ty_i32;
        sema_compute_layout(e->sema, st);
        StrBuf ts;
        sb_init(&ts);
        format_pir_type_sb(e, st, &ts);
        const char *slot = fresh_reg(e);
        sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                  slot, ts.data, st->align ? st->align : 1);
        sb_free(&ts);
        if (st->size > 0) {
            sb_printf(&e->cur_body_buf, "    memset %s, 0, %" PRIu64 ", align %" PRIu64 "\n",
                      slot, st->size, st->align ? st->align : 1);
        }
        Node *fl = (n->nkids > 1) ? n->kids[1] : NULL;
        if (fl && fl->kind == NODE_LIST && (st->kind == TY_STRUCT || st->kind == TY_UNION)) {
            for (uint32_t i = 0; i < fl->nkids; i++) {
                Node *fi = fl->kids[i];
                if (!fi) continue;
                if (fi->kind == NODE_FIELD_INIT && fi->nkids >= 2 && fi->kids[0] && fi->kids[0]->tag) {
                    FieldPath fp;
                    if (sema_find_field_path(e->sema, st, fi->kids[0]->tag, &fp)) {
                        Val fv = emit_expr(e, fi->kids[1]);
                        const char *fptr = emit_field_path_ptr(e, slot, &fp);
                        emit_store_to_addr_align(e, fptr, fp.field_ty, fv, fp.any_packed ? 1u : 0u);
                    }
                } else if (i < st->nfields) {
                    Val fv = emit_expr(e, fi);
                    const char *fp = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, %u\n",
                              fp, st->name, slot, st->fields[i].index);
                    emit_store_to_addr_align(e, fp, st->fields[i].ty, fv, st->is_packed ? 1u : 0u);
                }
            }
        }
        return (Val){ slot, st, true, 0 };
    }
    case NODE_TUPLE_LIT: {
        Node *elems = (n->nkids > 0) ? n->kids[0] : NULL;
        uint32_t nel = (elems && elems->kind == NODE_LIST) ? elems->nkids : 0;
        Type *tt = sema_infer_expr(e->sema, n);
        sema_compute_layout(e->sema, tt);
        ensure_anon_type_emitted(e, tt);
        StrBuf ts;
        sb_init(&ts);
        format_pir_type_sb(e, tt, &ts);
        const char *slot = fresh_reg(e);
        sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                  slot, ts.data, tt->align ? tt->align : 1);
        sb_free(&ts);
        for (uint32_t i = 0; i < nel && i < tt->nfields; i++) {
            Val ev = emit_expr(e, elems->kids[i]);
            const char *fp = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, %u\n",
                      fp, tt->name, slot, i);
            emit_store_to_addr(e, fp, tt->fields[i].ty, ev);
        }
        return (Val){ slot, tt, true, 0 };
    }
    case NODE_SLICE_LIT: {
        Type *et = (n->nkids > 0) ? sema_resolve_type_node(e->sema, n->kids[0]) : e->sema->ty_u8;
        Type *st = sema_make_slice(e->sema, et);
        Val pv = emit_expr(e, n->kids[1]);
        Val lv = emit_coerce(e, emit_expr(e, n->kids[2]), e->sema->ty_iptr_s);
        return emit_slice_pack(e, st, pv.reg, lv.reg);
    }
    case NODE_SLICE_EXPR: {
        Type *bt = sema_infer_expr(e->sema, n->kids[0]);
        Type *et = (bt && (bt->kind == TY_ARRAY || bt->kind == TY_SLICE || bt->kind == TY_PTR) && bt->elem)
                   ? bt->elem : e->sema->ty_u8;
        Type *st = sema_make_slice(e->sema, et);

        const char *base_ptr = NULL;
        const char *full_len_i64 = NULL;
        if (bt && bt->kind == TY_ARRAY) {
            Val bv = emit_lvalue(e, n->kids[0]);
            base_ptr = bv.reg;
            const char *lc = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = const.i64 %" PRId64 "\n", lc, bt->arr_len);
            full_len_i64 = lc;
        } else if (bt && (bt->kind == TY_SLICE || is_str_slice_type(bt))) {
            Val bv = emit_lvalue(e, n->kids[0]);
            const char *lr = NULL;
            emit_slice_unpack(e, bv, &base_ptr, &lr);
            full_len_i64 = emit_coerce(e, (Val){ lr, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i64).reg;
        } else if (bt && is_str_pascal_type(bt)) {
            Val bv = emit_expr(e, n->kids[0]);
            emit_pascal_str_unpack(e, bv, &base_ptr, &full_len_i64);
        } else if (bt && bt->kind == TY_STRING) {
            Val bv = emit_expr(e, n->kids[0]);
            base_ptr = bv.reg;
            full_len_i64 = emit_call_strlen_i64(e, bv.reg);
        } else {
            Val bv = emit_expr(e, n->kids[0]);
            base_ptr = bv.reg;
            const char *lc = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = const.i64 0\n", lc);
            full_len_i64 = lc;
        }

        const char *lo_reg = NULL;
        if (n->nkids > 1 && n->kids[1] && n->kids[1]->kind != NODE_NONE) {
            lo_reg = emit_coerce(e, emit_expr(e, n->kids[1]), e->sema->ty_i64).reg;
        } else {
            const char *z = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = const.i64 0\n", z);
            lo_reg = z;
        }
        const char *hi_reg = NULL;
        if (n->nkids > 2 && n->kids[2] && n->kids[2]->kind != NODE_NONE) {
            hi_reg = emit_coerce(e, emit_expr(e, n->kids[2]), e->sema->ty_i64).reg;
        } else {
            hi_reg = full_len_i64;
        }

        StrBuf ets;
        sb_init(&ets);
        format_elem_ptr_type_sb(e, et, &ets);
        const char *new_ptr = fresh_reg(e);
        const char *new_len = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %s\n", new_ptr, ets.data, base_ptr, lo_reg);
        sb_free(&ets);
        sb_printf(&e->cur_body_buf, "    %s = sub.i64 %s, %s\n", new_len, hi_reg, lo_reg);
        Val new_len_iptr = emit_coerce(e, (Val){ new_len, e->sema->ty_i64, false, 0 }, e->sema->ty_iptr_s);
        return emit_slice_pack(e, st, new_ptr, new_len_iptr.reg);
    }
    case NODE_INTRINSIC:
        return emit_intrinsic(e, n);
    case NODE_UNOP: {
        const char *op = n->kids[0]->tag;
        Val v = emit_expr(e, n->kids[1]);
        if (strcmp(op, "Pos") == 0) return v;
        const char *r = fresh_reg(e);
        if (strcmp(op, "Neg") == 0) {
            if (v.ty->kind == TY_FLOAT) {
                sb_printf(&e->cur_body_buf, "    %s = fneg.%s %s\n", r, pir_scalar_type(e, v.ty), v.reg);
            } else {
                sb_printf(&e->cur_body_buf, "    %s = neg.%s %s\n", r, pir_scalar_type(e, v.ty), v.reg);
            }
            return (Val){ r, v.ty, false , 0 };
        }
        if (strcmp(op, "LogNot") == 0) {
            if (v.ty->kind == TY_BOOL) {
                sb_printf(&e->cur_body_buf, "    %s = cmp_eq.i8 %s, 0\n", r, v.reg);
                return (Val){ r, e->sema->ty_bool, false , 0 };
            }
            if (e->spec->policy.logical_ops == LOG_TRUTHY) {
                Val bv = emit_coerce(e, v, e->sema->ty_bool);
                sb_printf(&e->cur_body_buf, "    %s = cmp_eq.i8 %s, 0\n", r, bv.reg);
                return (Val){ r, e->sema->ty_bool, false, 0 };
            }
            sb_printf(&e->cur_body_buf, "    %s = not.%s %s\n", r, pir_scalar_type(e, v.ty), v.reg);
            return (Val){ r, v.ty, false , 0 };
        }
        if (strcmp(op, "BitNot") == 0) {
            sb_printf(&e->cur_body_buf, "    %s = not.%s %s\n", r, pir_scalar_type(e, v.ty), v.reg);
            return (Val){ r, v.ty, false , 0 };
        }
        return v;
    }
    case NODE_BINOP: {
        const char *op = n->kids[0]->tag;

        /* Short-circuit LogAnd / LogOr on Boolean operands (or any scalar under `logical_ops = Truthy`) */
        Type *lt_peek = sema_infer_expr(e->sema, n->kids[1]);
        Type *rt_peek = sema_infer_expr(e->sema, n->kids[2]);
        if ((strcmp(op, "LogAnd") == 0 || strcmp(op, "LogOr") == 0) &&
            (e->spec->policy.logical_ops == LOG_TRUTHY ||
             (lt_peek && lt_peek->kind == TY_BOOL && rt_peek && rt_peek->kind == TY_BOOL))) {
            bool is_and = (strcmp(op, "LogAnd") == 0);
            const char *res_slot = fresh_reg(e);
            sb_printf(&e->cur_alloca_buf, "    %s = alloca i8, align 1\n", res_slot);
            Val lv = emit_coerce(e, emit_expr(e, n->kids[1]), e->sema->ty_bool);
            if (e->block_terminated) {
                return (Val){ "0", e->sema->ty_bool, false, 0 };
            }
            sb_printf(&e->cur_body_buf, "    store.i8 %s, %s, align 1\n", lv.reg, res_slot);
            uint32_t rhs_blk = fresh_blk(e);
            uint32_t end_blk = fresh_blk(e);
            if (is_and) {
                sb_printf(&e->cur_body_buf, "    br %s, L%u, L%u\n", lv.reg, rhs_blk, end_blk);
            } else {
                sb_printf(&e->cur_body_buf, "    br %s, L%u, L%u\n", lv.reg, end_blk, rhs_blk);
            }
            emit_label(e, rhs_blk);
            Val rv = emit_coerce(e, emit_expr(e, n->kids[2]), e->sema->ty_bool);
            if (!e->block_terminated) {
                sb_printf(&e->cur_body_buf, "    store.i8 %s, %s, align 1\n", rv.reg, res_slot);
                sb_printf(&e->cur_body_buf, "    jmp L%u\n", end_blk);
            }
            emit_label(e, end_blk);
            const char *out_r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = load.i8 %s, align 1\n", out_r, res_slot);
            return (Val){ out_r, e->sema->ty_bool, false , 0 };
        }

        Val lv = emit_expr(e, n->kids[1]);
        Val rv = emit_expr(e, n->kids[2]);

        /* String concat & comparisons */
        if (lv.ty->kind == TY_STRING && rv.ty->kind == TY_STRING) {
            if (strcmp(op, "Add") == 0) return emit_string_concat(e, lv, rv);
            if (is_str_pascal_type(lv.ty)) {
                const char *ap = NULL, *al64 = NULL, *bp = NULL, *bl64 = NULL;
                emit_pascal_str_unpack(e, lv, &ap, &al64);
                emit_pascal_str_unpack(e, rv, &bp, &bl64);
                const char *ml = fresh_reg(e);
                const char *eq_mc = fresh_reg(e), *ldiff = fresh_reg(e), *ldiff32 = fresh_reg(e), *cmpv = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = min_s.i64 %s, %s\n", ml, al64, bl64);
                const char *mc = emit_call_memcmp_val(e, ap, bp, (Val){ ml, e->sema->ty_i64, false, 0 });
                sb_printf(&e->cur_body_buf, "    %s = cmp_eq.i32 %s, 0\n", eq_mc, mc);
                sb_printf(&e->cur_body_buf, "    %s = sub.i64 %s, %s\n", ldiff, al64, bl64);
                sb_printf(&e->cur_body_buf, "    %s = trunc.i32 %s\n", ldiff32, ldiff);
                sb_printf(&e->cur_body_buf, "    %s = select.i32 %s, %s, %s\n", cmpv, eq_mc, ldiff32, mc);
                const char *cop = "cmp_eq";
                if (strcmp(op, "Ne") == 0) cop = "cmp_ne";
                else if (strcmp(op, "Lt") == 0) cop = "cmp_lt_s";
                else if (strcmp(op, "Le") == 0) cop = "cmp_le_s";
                else if (strcmp(op, "Gt") == 0) cop = "cmp_gt_s";
                else if (strcmp(op, "Ge") == 0) cop = "cmp_ge_s";
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = %s.i32 %s, 0\n", r, cop, cmpv);
                return (Val){ r, e->sema->ty_bool, false, 0 };
            }
            if (is_str_slice_type(lv.ty)) {
                const char *ap = NULL, *al = NULL, *bp = NULL, *bl = NULL;
                emit_slice_unpack(e, lv, &ap, &al);
                emit_slice_unpack(e, rv, &bp, &bl);
                Val al64 = emit_coerce(e, (Val){ al, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i64);
                Val bl64 = emit_coerce(e, (Val){ bl, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i64);
                const char *ml = fresh_reg(e);
                const char *eq_mc = fresh_reg(e), *ldiff = fresh_reg(e), *ldiff32 = fresh_reg(e), *cmpv = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = min_s.i64 %s, %s\n", ml, al64.reg, bl64.reg);
                const char *mc = emit_call_memcmp_val(e, ap, bp, (Val){ ml, e->sema->ty_i64, false, 0 });
                sb_printf(&e->cur_body_buf, "    %s = cmp_eq.i32 %s, 0\n", eq_mc, mc);
                sb_printf(&e->cur_body_buf, "    %s = sub.i64 %s, %s\n", ldiff, al64.reg, bl64.reg);
                sb_printf(&e->cur_body_buf, "    %s = trunc.i32 %s\n", ldiff32, ldiff);
                sb_printf(&e->cur_body_buf, "    %s = select.i32 %s, %s, %s\n", cmpv, eq_mc, ldiff32, mc);
                const char *cop = "cmp_eq";
                if (strcmp(op, "Ne") == 0) cop = "cmp_ne";
                else if (strcmp(op, "Lt") == 0) cop = "cmp_lt_s";
                else if (strcmp(op, "Le") == 0) cop = "cmp_le_s";
                else if (strcmp(op, "Gt") == 0) cop = "cmp_gt_s";
                else if (strcmp(op, "Ge") == 0) cop = "cmp_ge_s";
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = %s.i32 %s, 0\n", r, cop, cmpv);
                return (Val){ r, e->sema->ty_bool, false, 0 };
            }
            ensure_libc_extern(e, "strcmp", ".proc extern @strcmp (%a: ptr, %b: ptr) : i32, cc \"c\", signext");
            const char *c = fresh_reg(e);
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = call @strcmp(%s, %s)\n", c, lv.reg, rv.reg);
            const char *cop = "cmp_eq";
            if (strcmp(op, "Ne") == 0) cop = "cmp_ne";
            else if (strcmp(op, "Lt") == 0) cop = "cmp_lt_s";
            else if (strcmp(op, "Le") == 0) cop = "cmp_le_s";
            else if (strcmp(op, "Gt") == 0) cop = "cmp_gt_s";
            else if (strcmp(op, "Ge") == 0) cop = "cmp_ge_s";
            sb_printf(&e->cur_body_buf, "    %s = %s.i32 %s, 0\n", r, cop, c);
            return (Val){ r, e->sema->ty_bool, false , 0 };
        }

        /* Array-to-pointer decay in binary pointer expressions when `array_decay = true` */
        if (e->spec->policy.array_decay) {
            if (lv.ty->kind == TY_ARRAY) lv = (Val){ lv.reg, sema_make_ptr(e->sema, lv.ty->elem), false, 0 };
            if (rv.ty->kind == TY_ARRAY) rv = (Val){ rv.reg, sema_make_ptr(e->sema, rv.ty->elem), false, 0 };
        }

        /* Pointer arithmetic: p + k, p - k, k + p, p1 - p2 */
        if (lv.ty->kind == TY_PTR && is_int_like(rv.ty) &&
            (strcmp(op, "Add") == 0 || strcmp(op, "Sub") == 0)) {
            Val idx = emit_coerce(e, rv, e->sema->ty_i64);
            const char *idx_reg = idx.reg;
            if (strcmp(op, "Sub") == 0) {
                const char *neg = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = neg.i64 %s\n", neg, idx_reg);
                idx_reg = neg;
            }
            Type *el = (lv.ty->elem && lv.ty->elem->kind != TY_VOID) ? lv.ty->elem : e->sema->ty_u8;
            StrBuf et_s;
            sb_init(&et_s);
            format_elem_ptr_type_sb(e, el, &et_s);
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %s\n", r, et_s.data, lv.reg, idx_reg);
            sb_free(&et_s);
            return (Val){ r, lv.ty, false , 0 };
        }
        if (is_int_like(lv.ty) && rv.ty->kind == TY_PTR && strcmp(op, "Add") == 0) {
            Val idx = emit_coerce(e, lv, e->sema->ty_i64);
            Type *el = (rv.ty->elem && rv.ty->elem->kind != TY_VOID) ? rv.ty->elem : e->sema->ty_u8;
            StrBuf et_s;
            sb_init(&et_s);
            format_elem_ptr_type_sb(e, el, &et_s);
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %s\n", r, et_s.data, rv.reg, idx.reg);
            sb_free(&et_s);
            return (Val){ r, rv.ty, false, 0 };
        }
        if (lv.ty->kind == TY_PTR && rv.ty->kind == TY_PTR && strcmp(op, "Sub") == 0) {
            char lop[96], rop[96];
            fmt_cast_op(lv.reg, "ptr", lop, sizeof(lop));
            fmt_cast_op(rv.reg, "ptr", rop, sizeof(rop));
            const char *li = fresh_reg(e);
            const char *ri = fresh_reg(e);
            const char *diff = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = ptrtoint.iptr %s\n", li, lop);
            sb_printf(&e->cur_body_buf, "    %s = ptrtoint.iptr %s\n", ri, rop);
            sb_printf(&e->cur_body_buf, "    %s = sub.iptr %s, %s\n", diff, li, ri);
            Type *el = (lv.ty->elem && lv.ty->elem->kind != TY_VOID) ? lv.ty->elem : e->sema->ty_u8;
            sema_compute_layout(e->sema, el);
            if (el->size > 1) {
                const char *q = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = div_s.iptr %s, %" PRIu64 "\n", q, diff, el->size);
                diff = q;
            }
            return (Val){ diff, e->sema->ty_iptr_s, false, 0 };
        }

        /* Pointer comparisons */
        if ((lv.ty->kind == TY_PTR || rv.ty->kind == TY_PTR) &&
            (strcmp(op, "Eq") == 0 || strcmp(op, "Ne") == 0 ||
             strcmp(op, "Lt") == 0 || strcmp(op, "Le") == 0 ||
             strcmp(op, "Gt") == 0 || strcmp(op, "Ge") == 0)) {
            Val lc = (lv.ty->kind == TY_PTR) ? lv : emit_coerce(e, lv, e->sema->ty_ptr_void);
            Val rc = (rv.ty->kind == TY_PTR) ? rv : emit_coerce(e, rv, e->sema->ty_ptr_void);
            const char *cop = "cmp_eq";
            if (strcmp(op, "Ne") == 0) cop = "cmp_ne";
            else if (strcmp(op, "Lt") == 0) cop = "cmp_lt_u";
            else if (strcmp(op, "Le") == 0) cop = "cmp_le_u";
            else if (strcmp(op, "Gt") == 0) cop = "cmp_gt_u";
            else if (strcmp(op, "Ge") == 0) cop = "cmp_ge_u";
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = %s.ptr %s, %s\n", r, cop, lc.reg, rc.reg);
            return (Val){ r, e->sema->ty_bool, false , 0 };
        }

        /* Comparisons */
        if (strcmp(op, "Eq") == 0 || strcmp(op, "Ne") == 0 ||
            strcmp(op, "Lt") == 0 || strcmp(op, "Le") == 0 ||
            strcmp(op, "Gt") == 0 || strcmp(op, "Ge") == 0) {
            Type *ct = sema_common_arith_type(e->sema, lv.ty, rv.ty);
            Val lc = emit_coerce(e, lv, ct);
            Val rc = emit_coerce(e, rv, ct);
            const char *pt = pir_scalar_type(e, ct);
            const char *r = fresh_reg(e);
            const char *cop = NULL;
            if (ct->kind == TY_FLOAT) {
                if (strcmp(op, "Eq") == 0) cop = "fcmp_oeq";
                else if (strcmp(op, "Ne") == 0) cop = "fcmp_une";
                else if (strcmp(op, "Lt") == 0) cop = "fcmp_olt";
                else if (strcmp(op, "Le") == 0) cop = "fcmp_ole";
                else if (strcmp(op, "Gt") == 0) cop = "fcmp_ogt";
                else cop = "fcmp_oge";
            } else {
                bool s = ct->is_signed;
                if (strcmp(op, "Eq") == 0) cop = "cmp_eq";
                else if (strcmp(op, "Ne") == 0) cop = "cmp_ne";
                else if (strcmp(op, "Lt") == 0) cop = s ? "cmp_lt_s" : "cmp_lt_u";
                else if (strcmp(op, "Le") == 0) cop = s ? "cmp_le_s" : "cmp_le_u";
                else if (strcmp(op, "Gt") == 0) cop = s ? "cmp_gt_s" : "cmp_gt_u";
                else cop = s ? "cmp_ge_s" : "cmp_ge_u";
            }
            sb_printf(&e->cur_body_buf, "    %s = %s.%s %s, %s\n", r, cop, pt, lc.reg, rc.reg);
            return (Val){ r, e->sema->ty_bool, false, 0 };
        }

        return emit_numeric_binop(e, op, lv, rv, true, n->line, n->col);
    }
    case NODE_CALL:
        return emit_call(e, n);
    default:
        return (Val){ "0", e->sema->ty_i32, false , 0 };
    }
}

/* ========================================================================= */
/* Statement & Control-Flow Emission (with Defer LIFO Support)               */
/* ========================================================================= */

static void emit_defers_down_to(PirEmit *e, uint32_t target_count) {
    uint32_t saved_ndefers = e->ndefers;
    if (saved_ndefers <= target_count) return;
    DeferEntry saved_entries[128];
    uint32_t count = saved_ndefers - target_count;
    memcpy(saved_entries, &e->defers[target_count], sizeof(DeferEntry) * count);
    Scope *saved_scope = e->sema->cur_scope;
    uint32_t saved_depth = e->scope_depth;
    uint32_t saved_ncatches = e->ncatches;
    CatchTarget saved_catches[32];
    if (saved_ncatches > 0) {
        memcpy(saved_catches, e->catches, sizeof(CatchTarget) * saved_ncatches);
    }
    for (uint32_t i = saved_ndefers; i > target_count; i--) {
        DeferEntry de = saved_entries[i - 1 - target_count];
        /* Temporarily set ndefers so nested returns inside defer don't recurse infinitely */
        e->ndefers = i - 1;
        /* Pop already-exited inner catch frames so outer defers don't route into them */
        while (e->ncatches > 0 && e->catches[e->ncatches - 1].defer_base > i - 1) {
            e->ncatches--;
        }
        e->sema->cur_scope = de.scope ? de.scope : saved_scope;
        e->scope_depth = de.scope_depth;
        emit_stmt(e, de.stmt);
    }
    if (saved_ncatches > 0) {
        memcpy(e->catches, saved_catches, sizeof(CatchTarget) * saved_ncatches);
    }
    e->ncatches = saved_ncatches;
    e->sema->cur_scope = saved_scope;
    e->scope_depth = saved_depth;
    memcpy(&e->defers[target_count], saved_entries, sizeof(DeferEntry) * count);
    e->ndefers = saved_ndefers;
}

static void emit_while(PirEmit *e, Node *cond_node, Node *body_node, const char *lbl, uint32_t line, uint32_t col) {
    if (e->nloops >= 64) {
        fprintf(e->err, "pirboot:%u:%u: error: loop nesting depth exceeded (max 64)\n", line, col);
        e->failed = true;
        return;
    }
    uint32_t cond_b = fresh_blk(e);
    uint32_t body_b = fresh_blk(e);
    uint32_t exit_b = fresh_blk(e);
    sb_printf(&e->cur_body_buf, "    jmp L%u\n", cond_b);

    emit_label(e, cond_b);
    Val cond = emit_coerce(e, emit_expr(e, cond_node), e->sema->ty_bool);
    if (!e->block_terminated) {
        sb_printf(&e->cur_body_buf, "    br %s, L%u, L%u\n", cond.reg, body_b, exit_b);
    }

    e->loops[e->nloops].label = lbl;
    e->loops[e->nloops].is_loop = true;
    e->loops[e->nloops].break_blk = exit_b;
    e->loops[e->nloops].cont_blk = cond_b;
    e->loops[e->nloops].defer_base = e->ndefers;
    e->nloops++;

    emit_label(e, body_b);
    emit_stmt(e, body_node);
    if (!e->block_terminated) sb_printf(&e->cur_body_buf, "    jmp L%u\n", cond_b);
    e->nloops--;

    emit_label(e, exit_b);
}

static GotoLabel *find_or_add_goto_label(PirEmit *e, const char *name, uint32_t scope_depth, bool update_depth) {
    const char *cn = sema_canon(e->sema, name);
    for (uint32_t i = 0; i < e->n_goto_labels; i++) {
        if (e->goto_labels[i].name == cn) {
            if (update_depth) e->goto_labels[i].scope_depth = scope_depth;
            return &e->goto_labels[i];
        }
    }
    if (e->n_goto_labels >= 128) return NULL;
    GotoLabel *gl = &e->goto_labels[e->n_goto_labels++];
    gl->name = cn;
    gl->blk_id = fresh_blk(e);
    gl->scope_depth = scope_depth;
    return gl;
}

static void prescan_goto_labels(PirEmit *e, const Node *n, uint32_t depth) {
    if (!n) return;
    if (n->kind == NODE_LABEL && n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
        (void)find_or_add_goto_label(e, n->kids[0]->tag, depth, true);
        return;
    }
    if (n->kind == NODE_BLOCK || n->kind == NODE_BLOCK_EXPR) {
        for (uint32_t i = 0; i < n->nkids; i++) prescan_goto_labels(e, n->kids[i], depth + 1);
        return;
    }
    if (n->kind == NODE_TRY) {
        if (n->nkids > 0) prescan_goto_labels(e, n->kids[0], depth);
        if (n->nkids > 2) prescan_goto_labels(e, n->kids[2], depth + 1);
        return;
    }
    if (n->kind == NODE_FUNC || n->kind == NODE_LAMBDA) return;
    for (uint32_t i = 0; i < n->nkids; i++) prescan_goto_labels(e, n->kids[i], depth);
}

static void emit_stmt(PirEmit *e, Node *n) {
    if (!n || n->kind == NODE_NOP || n->kind == NODE_NONE) return;
    if (e->block_terminated && n->kind != NODE_LABEL && n->kind != NODE_LIST && n->kind != NODE_BLOCK) return;

    switch ((int)n->kind) {
    case NODE_LIST:
        for (uint32_t i = 0; i < n->nkids; i++) {
            emit_stmt(e, n->kids[i]);
        }
        break;

    case NODE_BLOCK: {
        sema_push_scope(e->sema);
        e->scope_depth++;
        uint32_t defer_base = e->ndefers;
        if (n->nkids > 0 && n->kids[0]) {
            emit_stmt(e, n->kids[0]);
        }
        if (!e->block_terminated) {
            emit_defers_down_to(e, defer_base);
        }
        e->ndefers = defer_base;
        e->scope_depth--;
        sema_pop_scope(e->sema);
        break;
    }

    case NODE_DEFER: {
        if (n->nkids > 0 && n->kids[0]) {
            if (e->ndefers >= 128) {
                fprintf(e->err, "pirboot:%u:%u: error: defer stack overflow (max 128)\n", n->line, n->col);
                e->failed = true;
                return;
            }
            e->defers[e->ndefers].stmt = n->kids[0];
            e->defers[e->ndefers].scope_depth = e->scope_depth;
            e->defers[e->ndefers].scope = sema_snapshot_local_scopes(e->sema);
            e->ndefers++;
        }
        break;
    }

    case NODE_LET: {
        const char *vname = (n->nkids > 0 && n->kids[0]) ? n->kids[0]->tag : "_";
        Node *tn = (n->nkids > 1) ? n->kids[1] : NULL;
        Node *init = (n->nkids > 2) ? n->kids[2] : NULL;
        bool has_init = (init && init->kind != NODE_NONE);

        Type *explicit_vt = NULL;
        if (tn && tn->kind != NODE_TY_INFER && tn->kind != NODE_NONE) {
            explicit_vt = sema_resolve_type_node(e->sema, tn);
            if (explicit_vt && explicit_vt->kind == TY_ARRAY && explicit_vt->is_unsized && has_init) {
                explicit_vt = sema_resolve_unsized_array(e->sema, explicit_vt, init);
            }
        }

        bool direct_arr = (has_init && explicit_vt && explicit_vt->kind == TY_ARRAY &&
                           init->kind == NODE_ARRAY_LIT);
        bool direct_tup = (has_init && explicit_vt && explicit_vt->kind == TY_STRUCT &&
                           init->kind == NODE_TUPLE_LIT);

        Val iv = { "0", NULL, false, 0 };
        if (has_init && !direct_arr && !direct_tup) iv = emit_expr(e, init);

        Type *vt = explicit_vt ? explicit_vt : ((has_init && iv.ty) ? iv.ty : e->sema->ty_i32);
        sema_compute_layout(e->sema, vt);
        StrBuf ts;
        sb_init(&ts);
        format_pir_type_sb(e, vt, &ts);
        const char *slot = fresh_reg(e);
        sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                  slot, ts.data, vt->align ? vt->align : 1);
        sb_free(&ts);

        if (direct_arr) {
            if (vt->size > 0) {
                sb_printf(&e->cur_body_buf, "    memset %s, 0, %" PRIu64 ", align %" PRIu64 "\n",
                          slot, vt->size, vt->align ? vt->align : 1);
            }
            Node *elems = (init->nkids > 0) ? init->kids[0] : NULL;
            uint32_t nel = (elems && elems->kind == NODE_LIST) ? elems->nkids : 0;
            StrBuf ets;
            sb_init(&ets);
            format_elem_ptr_type_sb(e, vt->elem, &ets);
            for (uint32_t i = 0; i < nel && (int64_t)i < vt->arr_len; i++) {
                Val ev = emit_expr(e, elems->kids[i]);
                const char *ep = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %u\n", ep, ets.data, slot, i);
                emit_store_to_addr(e, ep, vt->elem, ev);
            }
            sb_free(&ets);
        } else if (direct_tup) {
            ensure_anon_type_emitted(e, vt);
            Node *elems = (init->nkids > 0) ? init->kids[0] : NULL;
            uint32_t nel = (elems && elems->kind == NODE_LIST) ? elems->nkids : 0;
            for (uint32_t i = 0; i < nel && i < vt->nfields; i++) {
                Val ev = emit_expr(e, elems->kids[i]);
                const char *fp = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, %u\n",
                          fp, vt->name, slot, i);
                emit_store_to_addr(e, fp, vt->fields[i].ty, ev);
            }
        }

        SymEntry *se = sema_define(e->sema, vname, SYM_VAR, vt);
        se->pir_name = slot;

        if (has_init && !direct_arr && !direct_tup) {
            emit_store_to_addr(e, slot, vt, iv);
        } else if (!has_init && is_agg_type(vt) && vt->size > 0) {
            sb_printf(&e->cur_body_buf, "    memset %s, 0, %" PRIu64 ", align %" PRIu64 "\n",
                      slot, vt->size, vt->align ? vt->align : 1);
        } else if (!has_init && !is_agg_type(vt)) {
            const char *pt = pir_scalar_type(e, vt);
            if (vt->kind == TY_PTR || vt->kind == TY_STRING) {
                sb_printf(&e->cur_body_buf, "    store.ptr null, %s, align %" PRIu64 "\n",
                          slot, vt->align ? vt->align : 1);
            } else if (vt->kind == TY_FLOAT) {
                sb_printf(&e->cur_body_buf, "    store.%s 0.0, %s, align %" PRIu64 "\n",
                          pt, slot, vt->align ? vt->align : 1);
            } else {
                sb_printf(&e->cur_body_buf, "    store.%s 0, %s, align %" PRIu64 "\n",
                          pt, slot, vt->align ? vt->align : 1);
            }
        }
        break;
    }

    case NODE_ASSIGN: {
        Val lv = emit_lvalue(e, n->kids[0]);
        Val rv = emit_expr(e, n->kids[1]);
        emit_store_to_addr_align(e, lv.reg, lv.ty, rv, lv.align);
        break;
    }

    case NODE_EXPR_STMT: {
        (void)emit_expr(e, n->kids[0]);
        break;
    }

    case NODE_IF: {
        Val cond = emit_coerce(e, emit_expr(e, n->kids[0]), e->sema->ty_bool);
        uint32_t then_b = fresh_blk(e);
        uint32_t else_b = fresh_blk(e);
        uint32_t end_b = fresh_blk(e);
        bool has_else = (n->nkids > 2 && n->kids[2] && n->kids[2]->kind != NODE_NOP && n->kids[2]->kind != NODE_NONE);

        sb_printf(&e->cur_body_buf, "    br %s, L%u, L%u\n",
                  cond.reg, then_b, has_else ? else_b : end_b);

        emit_label(e, then_b);
        emit_stmt(e, n->kids[1]);
        bool then_term = e->block_terminated;
        if (!then_term) sb_printf(&e->cur_body_buf, "    jmp L%u\n", end_b);

        bool else_term = false;
        if (has_else) {
            emit_label(e, else_b);
            emit_stmt(e, n->kids[2]);
            else_term = e->block_terminated;
            if (!else_term) sb_printf(&e->cur_body_buf, "    jmp L%u\n", end_b);
        }

        if (!(then_term && has_else && else_term)) {
            emit_label(e, end_b);
        } else {
            e->block_terminated = true;
        }
        break;
    }

    case NODE_WHILE: {
        emit_while(e, n->kids[0], n->kids[1], NULL, n->line, n->col);
        break;
    }

    case NODE_LABELED: {
        const char *lbl = (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) ? n->kids[0]->tag : NULL;
        Node *body = (n->nkids > 1) ? n->kids[1] : NULL;
        if (!body) break;
        if (body->kind == NODE_WHILE) {
            emit_while(e, body->kids[0], body->kids[1], lbl, n->line, n->col);
        } else {
            if (e->nloops >= 64) {
                fprintf(e->err, "pirboot:%u:%u: error: label nesting depth exceeded (max 64)\n", n->line, n->col);
                e->failed = true;
                return;
            }
            uint32_t exit_b = fresh_blk(e);
            e->loops[e->nloops].label = lbl;
            e->loops[e->nloops].is_loop = false;
            e->loops[e->nloops].is_switch = false;
            e->loops[e->nloops].break_blk = exit_b;
            e->loops[e->nloops].cont_blk = 0;
            e->loops[e->nloops].defer_base = e->ndefers;
            e->nloops++;
            emit_stmt(e, body);
            if (!e->block_terminated) sb_printf(&e->cur_body_buf, "    jmp L%u\n", exit_b);
            e->nloops--;
            emit_label(e, exit_b);
        }
        break;
    }

    case NODE_LABEL: {
        const char *lname = (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) ? n->kids[0]->tag : NULL;
        if (!lname) break;
        GotoLabel *gl = find_or_add_goto_label(e, lname, e->scope_depth, true);
        if (!gl) {
            fprintf(e->err, "pirboot:%u:%u: error: too many goto labels in function (max 128)\n", n->line, n->col);
            e->failed = true;
            return;
        }
        if (!e->block_terminated) {
            sb_printf(&e->cur_body_buf, "    jmp L%u\n", gl->blk_id);
        }
        emit_label(e, gl->blk_id);
        break;
    }

    case NODE_GOTO: {
        const char *lname = (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) ? n->kids[0]->tag : NULL;
        if (!lname) break;
        GotoLabel *gl = find_or_add_goto_label(e, lname, e->scope_depth, false);
        if (!gl) {
            fprintf(e->err, "pirboot:%u:%u: error: too many goto labels in function (max 128)\n", n->line, n->col);
            e->failed = true;
            return;
        }
        uint32_t keep_defers = e->ndefers;
        while (keep_defers > 0 && e->defers[keep_defers - 1].scope_depth > gl->scope_depth) {
            keep_defers--;
        }
        if (keep_defers < e->ndefers) {
            emit_defers_down_to(e, keep_defers);
        }
        if (!e->block_terminated) {
            sb_printf(&e->cur_body_buf, "    jmp L%u\n", gl->blk_id);
        }
        e->block_terminated = true;
        break;
    }

    case NODE_FALLTHROUGH: {
        if (e->n_switch_fallthrough == 0) {
            fprintf(e->err, "pirboot:%u:%u: error: 'Fallthrough' outside of Switch arm\n", n->line, n->col);
            e->failed = true;
            return;
        }
        FallthroughTarget ft = e->switch_fallthrough[e->n_switch_fallthrough - 1];
        emit_defers_down_to(e, ft.defer_base);
        if (!e->block_terminated) {
            sb_printf(&e->cur_body_buf, "    jmp L%u\n", ft.target_blk);
        }
        e->block_terminated = true;
        break;
    }

    case NODE_BREAK: {
        const char *want = (n->nkids > 0 && n->kids[0] && n->kids[0]->kind != NODE_NONE && n->kids[0]->tag)
                           ? n->kids[0]->tag : NULL;
        int32_t found = -1;
        for (int32_t i = (int32_t)e->nloops - 1; i >= 0; i--) {
            if (want) {
                if (e->loops[i].label && sema_canon(e->sema, e->loops[i].label) == sema_canon(e->sema, want)) {
                    found = i;
                    break;
                }
            } else if (e->loops[i].is_loop || e->loops[i].is_switch) {
                found = i;
                break;
            }
        }
        if (found < 0) {
            fprintf(e->err, "pirboot:%u:%u: error: 'break' outside of matching loop/label\n", n->line, n->col);
            e->failed = true;
            return;
        }
        LoopTarget lt = e->loops[found];
        emit_defers_down_to(e, lt.defer_base);
        if (!e->block_terminated) {
            sb_printf(&e->cur_body_buf, "    jmp L%u\n", lt.break_blk);
        }
        e->block_terminated = true;
        break;
    }

    case NODE_CONTINUE: {
        const char *want = (n->nkids > 0 && n->kids[0] && n->kids[0]->kind != NODE_NONE && n->kids[0]->tag)
                           ? n->kids[0]->tag : NULL;
        int32_t found = -1;
        for (int32_t i = (int32_t)e->nloops - 1; i >= 0; i--) {
            if (!e->loops[i].is_loop) continue;
            if (want) {
                if (e->loops[i].label && sema_canon(e->sema, e->loops[i].label) == sema_canon(e->sema, want)) {
                    found = i;
                    break;
                }
            } else {
                found = i;
                break;
            }
        }
        if (found < 0) {
            fprintf(e->err, "pirboot:%u:%u: error: 'continue' outside of matching loop\n", n->line, n->col);
            e->failed = true;
            return;
        }
        LoopTarget lt = e->loops[found];
        emit_defers_down_to(e, lt.defer_base);
        if (!e->block_terminated) {
            sb_printf(&e->cur_body_buf, "    jmp L%u\n", lt.cont_blk);
        }
        e->block_terminated = true;
        break;
    }

    case NODE_TRY: {
        if (e->ncatches >= 32) {
            fprintf(e->err, "pirboot:%u:%u: error: try/catch nesting depth exceeded (max 32)\n", n->line, n->col);
            e->failed = true;
            return;
        }
        uint32_t catch_b = fresh_blk(e);
        uint32_t end_b = fresh_blk(e);
        const char *exn_name = (n->nkids > 1 && n->kids[1] && n->kids[1]->kind != NODE_NONE && n->kids[1]->tag)
                               ? n->kids[1]->tag : NULL;

        uint32_t try_defer_base = e->ndefers;
        e->catches[e->ncatches].catch_blk = catch_b;
        e->catches[e->ncatches].defer_base = try_defer_base;
        e->ncatches++;
        if (n->nkids > 0 && n->kids[0]) {
            emit_stmt(e, n->kids[0]);
        }
        if (!e->block_terminated && e->ndefers > try_defer_base) {
            emit_defers_down_to(e, try_defer_base);
        }
        e->ndefers = try_defer_base;
        bool try_term = e->block_terminated;
        if (!try_term) sb_printf(&e->cur_body_buf, "    jmp L%u\n", end_b);
        e->ncatches--;

        const char *exn_reg = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "L%u (%s: ptr):\n", catch_b, exn_reg);
        e->block_terminated = false;

        sema_push_scope(e->sema);
        e->scope_depth++;
        uint32_t catch_defer_base = e->ndefers;
        if (exn_name) {
            const char *slot = fresh_reg(e);
            sb_printf(&e->cur_alloca_buf, "    %s = alloca ptr, align %u\n", slot, e->sema->ptr_bytes);
            sb_printf(&e->cur_body_buf, "    store.ptr %s, %s, align %u\n", exn_reg, slot, e->sema->ptr_bytes);
            SymEntry *se = sema_define(e->sema, exn_name, SYM_VAR, e->sema->ty_ptr_void);
            se->pir_name = slot;
        }
        if (n->nkids > 2 && n->kids[2]) {
            emit_stmt(e, n->kids[2]);
        }
        if (!e->block_terminated && e->ndefers > catch_defer_base) {
            emit_defers_down_to(e, catch_defer_base);
        }
        e->ndefers = catch_defer_base;
        bool catch_term = e->block_terminated;
        if (!catch_term) sb_printf(&e->cur_body_buf, "    jmp L%u\n", end_b);
        e->scope_depth--;
        sema_pop_scope(e->sema);

        if (!(try_term && catch_term)) {
            emit_label(e, end_b);
        } else {
            e->block_terminated = true;
        }
        break;
    }

    case NODE_THROW: {
        Val ev = (n->nkids > 0 && n->kids[0] && n->kids[0]->kind != NODE_NONE)
                 ? emit_expr(e, n->kids[0])
                 : (Val){ "null", e->sema->ty_ptr_void, false, 0 };
        const char *exn_ptr = ev.reg;
        if (ev.ty && ev.ty->kind != TY_PTR && (ev.ty->kind != TY_STRING || is_str_slice_type(ev.ty))) {
            Val ip = emit_coerce(e, ev, e->sema->ty_iptr_s);
            const char *pr = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = inttoptr.ptr %s\n", pr, ip.reg);
            exn_ptr = pr;
        }
        if (e->ncatches > 0) {
            CatchTarget ct = e->catches[e->ncatches - 1];
            emit_defers_down_to(e, ct.defer_base);
            if (!e->block_terminated) {
                sb_printf(&e->cur_body_buf, "    jmp L%u(%s)\n", ct.catch_blk, exn_ptr);
            }
        } else {
            emit_defers_down_to(e, 0);
            if (!e->block_terminated) {
                sb_printf(&e->cur_body_buf, "    resume %s\n", exn_ptr);
            }
        }
        e->block_terminated = true;
        break;
    }

    case NODE_TRAP: {
        sb_printf(&e->cur_body_buf, "    trap\n");
        e->block_terminated = true;
        break;
    }

    case NODE_ASSERT: {
        Val cond = emit_coerce(e, emit_expr(e, n->kids[0]), e->sema->ty_bool);
        const char *fail = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = cmp_eq.i8 %s, 0\n", fail, cond.reg);
        sb_printf(&e->cur_body_buf, "    trap_if %s\n", fail);
        break;
    }

    case NODE_VOLATILE_STORE: {
        Val pv = emit_expr(e, n->kids[0]);
        Val rv = emit_expr(e, n->kids[1]);
        Type *elem = (pv.ty && pv.ty->kind == TY_PTR && pv.ty->elem && pv.ty->elem->kind != TY_VOID)
                     ? pv.ty->elem : rv.ty;
        sema_compute_layout(e->sema, elem);
        uint64_t al = elem->align ? elem->align : 1;
        if (is_agg_type(elem)) {
            if (elem->size > 0) {
                sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %" PRIu64 ", align %" PRIu64 " [volatile]\n",
                          pv.reg, rv.reg, elem->size, al);
            }
        } else {
            Val c = emit_coerce(e, rv, elem);
            sb_printf(&e->cur_body_buf, "    store.%s %s, %s, align %" PRIu64 " [volatile]\n",
                      pir_scalar_type(e, elem), c.reg, pv.reg, al);
        }
        break;
    }

    case NODE_SWITCH: {
        Val scrut = emit_expr(e, n->kids[0]);
        Node *arms = n->kids[1];
        Node *def = (n->nkids > 2) ? n->kids[2] : NULL;
        uint32_t narms = (arms && arms->kind == NODE_LIST) ? arms->nkids : 0;

        /* String case -> chained strcmp/memcmp if-else; integer/enum -> native PIR switch */
        if (scrut.ty->kind == TY_STRING) {
            bool is_slice_str = is_str_slice_type(scrut.ty);
            bool is_pascal_str = is_str_pascal_type(scrut.ty);
            const char *sp = NULL, *slen = NULL, *slen64 = NULL;
            if (is_pascal_str) {
                emit_pascal_str_unpack(e, scrut, &sp, &slen64);
                slen = slen64;
            } else if (is_slice_str) {
                emit_slice_unpack(e, scrut, &sp, &slen);
                slen64 = emit_coerce(e, (Val){ slen, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i64).reg;
            } else {
                ensure_libc_extern(e, "strcmp", ".proc extern @strcmp (%a: ptr, %b: ptr) : i32, cc \"c\", signext");
            }
            uint32_t end_b = fresh_blk(e);
            bool pushed_sw = false;
            if (e->spec->policy.switch_break && e->nloops < 64) {
                e->loops[e->nloops].label = NULL;
                e->loops[e->nloops].is_loop = false;
                e->loops[e->nloops].is_switch = true;
                e->loops[e->nloops].break_blk = end_b;
                e->loops[e->nloops].cont_blk = 0;
                e->loops[e->nloops].defer_base = e->ndefers;
                e->nloops++;
                pushed_sw = true;
            }
            for (uint32_t i = 0; i < narms; i++) {
                Node *arm = arms->kids[i];
                if (!arm || arm->kind != NODE_CASE_ARM) continue;
                uint32_t body_b = fresh_blk(e);
                uint32_t next_b = fresh_blk(e);
                Node *pats = arm->kids[0];
                if (pats && pats->kind == NODE_LIST) {
                    for (uint32_t k = 0; k < pats->nkids; k++) {
                        Node *pt = pats->kids[k];
                        if (pt && pt->kind == NODE_CASE_VAL && pt->nkids > 0) {
                            Val pv = emit_expr(e, pt->kids[0]);
                            uint32_t chk_next = (k + 1 < pats->nkids) ? fresh_blk(e) : next_b;
                            if (is_pascal_str || is_slice_str) {
                                const char *pp = NULL, *plen = NULL;
                                if (is_pascal_str) {
                                    emit_pascal_str_unpack(e, pv, &pp, &plen);
                                } else {
                                    emit_slice_unpack(e, pv, &pp, &plen);
                                }
                                const char *ltype = is_pascal_str ? "i64" : "iptr";
                                const char *leq = fresh_reg(e);
                                uint32_t nz_b = fresh_blk(e);
                                uint32_t cmp_b = fresh_blk(e);
                                sb_printf(&e->cur_body_buf, "    %s = cmp_eq.%s %s, %s\n", leq, ltype, slen, plen);
                                sb_printf(&e->cur_body_buf, "    br %s, L%u, L%u\n", leq, nz_b, chk_next);
                                emit_label(e, nz_b);
                                const char *is_zero = fresh_reg(e);
                                sb_printf(&e->cur_body_buf, "    %s = cmp_eq.%s %s, 0\n", is_zero, ltype, slen);
                                sb_printf(&e->cur_body_buf, "    br %s, L%u, L%u\n", is_zero, body_b, cmp_b);
                                emit_label(e, cmp_b);
                                const char *c = emit_call_memcmp_val(e, sp, pp, (Val){ slen64, e->sema->ty_i64, false, 0 });
                                const char *eq = fresh_reg(e);
                                sb_printf(&e->cur_body_buf, "    %s = cmp_eq.i32 %s, 0\n", eq, c);
                                sb_printf(&e->cur_body_buf, "    br %s, L%u, L%u\n", eq, body_b, chk_next);
                            } else {
                                const char *c = fresh_reg(e);
                                const char *eq = fresh_reg(e);
                                sb_printf(&e->cur_body_buf, "    %s = call @strcmp(%s, %s)\n", c, scrut.reg, pv.reg);
                                sb_printf(&e->cur_body_buf, "    %s = cmp_eq.i32 %s, 0\n", eq, c);
                                sb_printf(&e->cur_body_buf, "    br %s, L%u, L%u\n", eq, body_b, chk_next);
                            }
                            if (k + 1 < pats->nkids) emit_label(e, chk_next);
                        }
                    }
                }
                emit_label(e, body_b);
                emit_stmt(e, arm->kids[1]);
                if (!e->block_terminated) sb_printf(&e->cur_body_buf, "    jmp L%u\n", end_b);
                emit_label(e, next_b);
            }
            if (def && def->kind != NODE_NOP && def->kind != NODE_NONE) {
                emit_stmt(e, def);
            }
            if (!e->block_terminated) sb_printf(&e->cur_body_buf, "    jmp L%u\n", end_b);
            if (pushed_sw) e->nloops--;
            emit_label(e, end_b);
            break;
        }

        Val sv = emit_coerce(e, scrut, e->sema->ty_i64);
        bool scrut_is_u64 = (scrut.ty &&
                             (((scrut.ty->kind == TY_INT || scrut.ty->kind == TY_ENUM) &&
                               pir_int_like_bits(e, scrut.ty) == 64 && !scrut.ty->is_signed) ||
                              (scrut.ty->kind == TY_IPTR && !scrut.ty->is_signed && e->sema->ptr_bytes == 8)));
        uint32_t def_b = fresh_blk(e);
        uint32_t end_b = fresh_blk(e);
        uint32_t *arm_blks = (narms > 0) ? (uint32_t *)malloc(sizeof(uint32_t) * narms) : NULL;
        if (narms > 0 && !arm_blks) abort();
        for (uint32_t i = 0; i < narms; i++) arm_blks[i] = fresh_blk(e);

        sb_printf(&e->cur_body_buf, "    switch.i64 %s, L%u\n", sv.reg, def_b);
        for (uint32_t i = 0; i < narms; i++) {
            Node *arm = arms->kids[i];
            if (!arm || arm->kind != NODE_CASE_ARM) continue;
            Node *pats = arm->kids[0];
            if (!pats || pats->kind != NODE_LIST) continue;
            for (uint32_t k = 0; k < pats->nkids; k++) {
                Node *pt = pats->kids[k];
                if (!pt) continue;
                if (pt->kind == NODE_CASE_VAL && pt->nkids > 0) {
                    int64_t cv = 0;
                    if (!sema_eval_const_int(e->sema, pt->kids[0], &cv)) {
                        fprintf(e->err, "pirboot:%u:%u: error: non-constant switch case value\n",
                                pt->kids[0] ? pt->kids[0]->line : pt->line,
                                pt->kids[0] ? pt->kids[0]->col : pt->col);
                        e->failed = true;
                        continue;
                    }
                    cv = sema_trunc_int_to_type(cv, scrut.ty, e->sema->ptr_bytes);
                    if (scrut_is_u64) {
                        sb_printf(&e->cur_body_buf, "        .case %" PRIu64 ", L%u\n", (uint64_t)cv, arm_blks[i]);
                    } else {
                        sb_printf(&e->cur_body_buf, "        .case %" PRId64 ", L%u\n", cv, arm_blks[i]);
                    }
                } else if (pt->kind == NODE_CASE_RANGE && pt->nkids >= 2) {
                    int64_t lo = 0, hi = 0;
                    if (!sema_eval_const_int(e->sema, pt->kids[0], &lo) ||
                        !sema_eval_const_int(e->sema, pt->kids[1], &hi)) {
                        fprintf(e->err, "pirboot:%u:%u: error: non-constant switch case range bound\n",
                                pt->line, pt->col);
                        e->failed = true;
                        continue;
                    }
                    lo = sema_trunc_int_to_type(lo, scrut.ty, e->sema->ptr_bytes);
                    hi = sema_trunc_int_to_type(hi, scrut.ty, e->sema->ptr_bytes);
                    if (scrut_is_u64) {
                        if ((uint64_t)lo <= (uint64_t)hi) {
                            sb_printf(&e->cur_body_buf, "        .range_u %" PRIu64 ", %" PRIu64 ", L%u\n",
                                      (uint64_t)lo, (uint64_t)hi, arm_blks[i]);
                        }
                    } else if (lo <= hi) {
                        sb_printf(&e->cur_body_buf, "        .range_s %" PRId64 ", %" PRId64 ", L%u\n",
                                  lo, hi, arm_blks[i]);
                    }
                }
            }
        }
        sb_printf(&e->cur_body_buf, "    .endswitch\n");

        bool pushed_sw = false;
        if (e->spec->policy.switch_break && e->nloops < 64) {
            e->loops[e->nloops].label = NULL;
            e->loops[e->nloops].is_loop = false;
            e->loops[e->nloops].is_switch = true;
            e->loops[e->nloops].break_blk = end_b;
            e->loops[e->nloops].cont_blk = 0;
            e->loops[e->nloops].defer_base = e->ndefers;
            e->nloops++;
            pushed_sw = true;
        }

        for (uint32_t i = 0; i < narms; i++) {
            Node *arm = arms->kids[i];
            if (!arm || arm->kind != NODE_CASE_ARM) continue;
            uint32_t next_arm = (i + 1 < narms) ? arm_blks[i + 1] : def_b;
            bool pushed_ft = false;
            if (e->n_switch_fallthrough < 32) {
                e->switch_fallthrough[e->n_switch_fallthrough].target_blk = next_arm;
                e->switch_fallthrough[e->n_switch_fallthrough].defer_base = e->ndefers;
                e->n_switch_fallthrough++;
                pushed_ft = true;
            }
            emit_label(e, arm_blks[i]);
            emit_stmt(e, arm->kids[1]);
            if (!e->block_terminated) sb_printf(&e->cur_body_buf, "    jmp L%u\n", end_b);
            if (pushed_ft) e->n_switch_fallthrough--;
        }
        free(arm_blks);

        emit_label(e, def_b);
        if (def && def->kind != NODE_NOP && def->kind != NODE_NONE) {
            emit_stmt(e, def);
        }
        if (!e->block_terminated) sb_printf(&e->cur_body_buf, "    jmp L%u\n", end_b);
        if (pushed_sw) e->nloops--;
        emit_label(e, end_b);
        break;
    }

    case NODE_RETURN: {
        bool has_val = (n->nkids > 0 && n->kids[0] && n->kids[0]->kind != NODE_NONE);
        if (has_val && e->cur_ret_is_agg && e->cur_ret_ty &&
            e->cur_ret_ty->kind == TY_STRUCT && n->kids[0]->kind == NODE_TUPLE_LIT) {
            ensure_anon_type_emitted(e, e->cur_ret_ty);
            Node *elems = (n->kids[0]->nkids > 0) ? n->kids[0]->kids[0] : NULL;
            uint32_t nel = (elems && elems->kind == NODE_LIST) ? elems->nkids : 0;
            for (uint32_t i = 0; i < nel && i < e->cur_ret_ty->nfields; i++) {
                Val ev = emit_expr(e, elems->kids[i]);
                const char *fp = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, %u\n",
                          fp, e->cur_ret_ty->name, e->cur_ret_buf_reg, i);
                emit_store_to_addr(e, fp, e->cur_ret_ty->fields[i].ty, ev);
            }
            emit_defers_down_to(e, 0);
            if (!e->block_terminated) {
                sb_printf(&e->cur_body_buf, "    ret\n");
            }
            e->block_terminated = true;
            break;
        }
        Val rv = { "0", e->sema->ty_void, false, 0 };
        if (has_val) {
            rv = emit_expr(e, n->kids[0]);
            if (!e->cur_ret_is_agg && e->cur_ret_ty && e->cur_ret_ty->kind != TY_VOID) {
                rv = emit_coerce(e, rv, e->cur_ret_ty);
            }
        } else if (e->cur_ret_ty && e->cur_ret_ty->kind != TY_VOID) {
            /* Bare `Exit;` inside a Pascal function returns the implicit `result` variable */
            SymEntry *res_sym = sema_lookup(e->sema, "result");
            if (res_sym && res_sym->kind == SYM_VAR && res_sym->pir_name) {
                rv = emit_load_from_addr(e, res_sym->pir_name, res_sym->ty);
                if (!e->cur_ret_is_agg) rv = emit_coerce(e, rv, e->cur_ret_ty);
                has_val = true;
            }
        }
        if (e->cur_ret_is_agg && has_val && e->cur_ret_ty->size > 0) {
            sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %" PRIu64 ", align %" PRIu64 "\n",
                      e->cur_ret_buf_reg, rv.reg, e->cur_ret_ty->size,
                      e->cur_ret_ty->align ? e->cur_ret_ty->align : 1);
        }
        emit_defers_down_to(e, 0);
        if (!e->block_terminated) {
            if (e->cur_ret_is_agg) {
                sb_printf(&e->cur_body_buf, "    ret\n");
            } else if (e->cur_ret_ty && e->cur_ret_ty->kind != TY_VOID) {
                if (has_val) {
                    sb_printf(&e->cur_body_buf, "    ret %s\n", rv.reg);
                } else {
                    const char *pt = pir_scalar_type(e, e->cur_ret_ty);
                    if (e->cur_ret_ty->kind == TY_PTR || e->cur_ret_ty->kind == TY_STRING ||
                        e->cur_ret_ty->kind == TY_FUNC) {
                        sb_printf(&e->cur_body_buf, "    ret null\n");
                    } else if (e->cur_ret_ty->kind == TY_FLOAT) {
                        sb_printf(&e->cur_body_buf, "    ret 0.0\n");
                    } else {
                        (void)pt;
                        sb_printf(&e->cur_body_buf, "    ret 0\n");
                    }
                }
            } else {
                sb_printf(&e->cur_body_buf, "    ret\n");
            }
        }
        e->block_terminated = true;
        break;
    }

    default:
        break;
    }
}

/* ========================================================================= */
/* Top-Level Module Emission                                                 */
/* ========================================================================= */

static void emit_type_decls(PirEmit *e, Node *decls) {
    for (uint32_t i = 0; i < decls->nkids; i++) {
        Node *d = decls->kids[i];
        if (!d) continue;
        if ((d->kind == NODE_TYPE_STRUCT || d->kind == NODE_TYPE_UNION) && d->nkids >= 1 && d->kids[0]) {
            SymEntry *se = sema_lookup_global(e->sema, d->kids[0]->tag);
            if (!se || !se->ty) continue;
            Type *st = se->ty;
            StrBuf line;
            sb_init(&line);
            const char *kind_kw = (st->kind == TY_UNION) ? "union" : (st->is_packed ? "packed" : "struct");
            sb_printf(&line, ".type @%s, %s\n", st->name, kind_kw);
            for (uint32_t k = 0; k < st->nfields; k++) {
                sb_printf(&line, "    .field ");
                format_pir_type_sb(e, st->fields[k].ty, &line);
                sb_printf(&line, "\n");
            }
            sb_printf(&line, ".endtype\n");
            sb_printf(&e->types_buf, "%s", line.data);
            sb_free(&line);
        }
    }
    for (uint32_t i = 0; i < e->sema->n_anon_types; i++) {
        ensure_anon_type_emitted(e, e->sema->anon_types[i]);
    }
}

static void emit_pir_bytes_lit(StrBuf *buf, const char *s, size_t len) {
    if (len == 0) return;
    sb_printf(buf, "    .bytes \"");
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\n') sb_printf(buf, "\\n");
        else if (c == '\r') sb_printf(buf, "\\r");
        else if (c == '\t') sb_printf(buf, "\\t");
        else if (c == '\\') sb_printf(buf, "\\\\");
        else if (c == '"') sb_printf(buf, "\\\"");
        else if (c == '\0') sb_printf(buf, "\\0");
        else if (c >= 32 && c < 127) sb_printf(buf, "%c", (char)c);
        else sb_printf(buf, "\\x%02x", (unsigned)c);
    }
    sb_printf(buf, "\"\n");
}

static bool resolve_const_ptr(PirEmit *e, Node *n, const char **out_sym, int64_t *out_off, int64_t *out_abs);

static bool resolve_const_lvalue(PirEmit *e, Node *n, const char **out_sym, int64_t *out_off, Type **out_ty) {
    *out_sym = NULL;
    *out_off = 0;
    *out_ty = NULL;
    if (!n) return false;

    if (n->kind == NODE_IDENT && n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
        SymEntry *se = sema_lookup_global(e->sema, n->kids[0]->tag);
        if (se && (se->kind == SYM_FUNC || se->kind == SYM_GLOBAL) && se->pir_name) {
            *out_sym = se->pir_name;
            *out_ty = se->ty;
            return true;
        }
        return false;
    }
    if (n->kind == NODE_QUAL) {
        const char *qnm = boot_mangle_name(e->spec, n);
        SymEntry *se = sema_lookup_global(e->sema, qnm);
        if (se && (se->kind == SYM_FUNC || se->kind == SYM_GLOBAL) && se->pir_name) {
            *out_sym = se->pir_name;
            *out_ty = se->ty;
            return true;
        }
        return false;
    }
    if (n->kind == NODE_FIELD && n->nkids >= 2 && n->kids[0] && n->kids[1] && n->kids[1]->tag) {
        const char *bsym = NULL;
        int64_t boff = 0;
        Type *bt = NULL;
        if (resolve_const_lvalue(e, n->kids[0], &bsym, &boff, &bt) && bsym && bt) {
            FieldPath fp;
            if (sema_find_field_path(e->sema, bt, n->kids[1]->tag, &fp)) {
                *out_sym = bsym;
                *out_off = (int64_t)((uint64_t)boff + fp.byte_offset);
                *out_ty = fp.field_ty;
                return true;
            }
        }
        return false;
    }
    if (n->kind == NODE_TUPLE_GET && n->nkids >= 2 && n->kids[0] && n->kids[1]) {
        const char *bsym = NULL;
        int64_t boff = 0;
        Type *bt = NULL;
        int64_t idx = 0;
        if (resolve_const_lvalue(e, n->kids[0], &bsym, &boff, &bt) && bsym && bt &&
            (bt->kind == TY_STRUCT || bt->kind == TY_UNION)) {
            if (!sema_eval_const_int(e->sema, n->kids[1], &idx)) idx = n->kids[1]->ival;
            if (idx >= 0 && (uint32_t)idx < bt->nfields) {
                sema_compute_layout(e->sema, bt);
                *out_sym = bsym;
                *out_off = (int64_t)((uint64_t)boff + bt->fields[(uint32_t)idx].offset);
                *out_ty = bt->fields[(uint32_t)idx].ty;
                return true;
            }
        }
        return false;
    }
    if (n->kind == NODE_INDEX && n->nkids >= 2 && n->kids[0]) {
        int64_t idx = 0;
        if (!sema_eval_const_int(e->sema, n->kids[1], &idx)) return false;
        const char *bsym = NULL;
        int64_t boff = 0, babs = 0;
        Type *bt = NULL;
        if (resolve_const_lvalue(e, n->kids[0], &bsym, &boff, &bt) && bsym && bt && bt->kind == TY_ARRAY) {
            Type *el = bt->elem ? bt->elem : e->sema->ty_u8;
            sema_compute_layout(e->sema, el);
            uint64_t adj = (uint64_t)idx - (uint64_t)bt->arr_lo;
            *out_sym = bsym;
            *out_off = (int64_t)((uint64_t)boff + adj * el->size);
            *out_ty = el;
            return true;
        }
        if (resolve_const_ptr(e, n->kids[0], &bsym, &boff, &babs) && bsym) {
            bt = sema_infer_expr(e->sema, n->kids[0]);
            Type *el = (bt && (bt->kind == TY_ARRAY || bt->kind == TY_PTR) && bt->elem && bt->elem->kind != TY_VOID)
                       ? bt->elem : e->sema->ty_u8;
            sema_compute_layout(e->sema, el);
            *out_sym = bsym;
            *out_off = (int64_t)((uint64_t)boff + (uint64_t)idx * el->size);
            *out_ty = el;
            return true;
        }
        return false;
    }
    if (n->kind == NODE_DEREF && n->nkids > 0 && n->kids[0]) {
        const char *bsym = NULL;
        int64_t boff = 0, babs = 0;
        if (resolve_const_ptr(e, n->kids[0], &bsym, &boff, &babs) && bsym) {
            Type *pt = sema_infer_expr(e->sema, n->kids[0]);
            Type *el = (pt && (pt->kind == TY_PTR || pt->kind == TY_ARRAY) && pt->elem)
                       ? pt->elem : e->sema->ty_u8;
            *out_sym = bsym;
            *out_off = boff;
            *out_ty = el;
            return true;
        }
        return false;
    }
    return false;
}

static bool resolve_const_ptr(PirEmit *e, Node *n, const char **out_sym, int64_t *out_off, int64_t *out_abs) {
    *out_sym = NULL;
    *out_off = 0;
    *out_abs = 0;
    if (!n || n->kind == NODE_NONE || n->kind == NODE_LIT_NULL) return true;
    while ((n->kind == NODE_CAST || n->kind == NODE_BITCAST) && n->nkids > 1 && n->kids[1]) {
        n = n->kids[1];
    }
    if (n->kind == NODE_LIT_NULL) return true;
    if (n->kind == NODE_LIT_STR || n->kind == NODE_STR) {
        const char *st = "";
        size_t slen = 0;
        str_node_text_len(n, &st, &slen);
        *out_sym = intern_str_lit_n(e, st, slen);
        return true;
    }
    if (n->kind == NODE_IDENT && n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
        SymEntry *se = sema_lookup_global(e->sema, n->kids[0]->tag);
        if (se && se->kind == SYM_FUNC && se->pir_name) {
            *out_sym = se->pir_name;
            return true;
        }
        if (se && se->kind == SYM_GLOBAL && se->pir_name && se->ty && se->ty->kind == TY_ARRAY) {
            *out_sym = se->pir_name;
            return true;
        }
        if (se && se->kind == SYM_CONST && se->has_const_val && se->ty && se->ty->kind == TY_STRING && se->const_sval) {
            *out_sym = intern_str_lit_n(e, se->const_sval, se->const_slen);
            return true;
        }
    }
    if (n->kind == NODE_QUAL) {
        const char *qnm = boot_mangle_name(e->spec, n);
        SymEntry *se = sema_lookup_global(e->sema, qnm);
        if (se && se->pir_name && (se->kind == SYM_FUNC || (se->kind == SYM_GLOBAL && se->ty && se->ty->kind == TY_ARRAY))) {
            *out_sym = se->pir_name;
            return true;
        }
    }
    if (n->kind == NODE_ADDR_OF && n->nkids > 0 && n->kids[0]) {
        Type *lty = NULL;
        return resolve_const_lvalue(e, n->kids[0], out_sym, out_off, &lty);
    }
    if (n->kind == NODE_FIELD || n->kind == NODE_INDEX || n->kind == NODE_TUPLE_GET || n->kind == NODE_DEREF) {
        const char *lsym = NULL;
        int64_t loff = 0;
        Type *lty = NULL;
        if (resolve_const_lvalue(e, n, &lsym, &loff, &lty) && lsym && lty && lty->kind == TY_ARRAY) {
            *out_sym = lsym;
            *out_off = loff;
            return true;
        }
    }
    if (n->kind == NODE_BINOP && n->nkids >= 3 && n->kids[0] && n->kids[0]->tag &&
        (strcmp(n->kids[0]->tag, "Add") == 0 || strcmp(n->kids[0]->tag, "Sub") == 0)) {
        bool is_sub = (strcmp(n->kids[0]->tag, "Sub") == 0);
        const char *bsym = NULL;
        int64_t boff = 0, babs = 0, delta = 0;
        if (resolve_const_ptr(e, n->kids[1], &bsym, &boff, &babs) && bsym &&
            sema_eval_const_int(e->sema, n->kids[2], &delta)) {
            Type *bt = sema_infer_expr(e->sema, n->kids[1]);
            Type *el = (bt && (bt->kind == TY_ARRAY || bt->kind == TY_PTR) && bt->elem && bt->elem->kind != TY_VOID)
                       ? bt->elem : e->sema->ty_u8;
            sema_compute_layout(e->sema, el);
            uint64_t udelta = is_sub ? (0ULL - (uint64_t)delta) : (uint64_t)delta;
            *out_sym = bsym;
            *out_off = (int64_t)((uint64_t)boff + udelta * el->size);
            return true;
        }
        if (!is_sub && resolve_const_ptr(e, n->kids[2], &bsym, &boff, &babs) && bsym &&
            sema_eval_const_int(e->sema, n->kids[1], &delta)) {
            Type *bt = sema_infer_expr(e->sema, n->kids[2]);
            Type *el = (bt && (bt->kind == TY_ARRAY || bt->kind == TY_PTR) && bt->elem && bt->elem->kind != TY_VOID)
                       ? bt->elem : e->sema->ty_u8;
            sema_compute_layout(e->sema, el);
            *out_sym = bsym;
            *out_off = (int64_t)((uint64_t)boff + (uint64_t)delta * el->size);
            return true;
        }
    }
    int64_t iv = 0;
    if (sema_eval_const_int(e->sema, n, &iv)) {
        *out_abs = iv;
        return true;
    }
    return false;
}

static void emit_const_ptr_line(PirEmit *e, StrBuf *buf, Node *init) {
    const char *sym = NULL;
    int64_t off = 0, abs_v = 0;
    if (resolve_const_ptr(e, init, &sym, &off, &abs_v)) {
        if (sym) {
            if (off > 0) sb_printf(buf, "    .ptr @%s + %" PRId64 "\n", sym, off);
            else if (off < 0) sb_printf(buf, "    .ptr @%s - %" PRIu64 "\n", sym, (uint64_t)0 - (uint64_t)off);
            else sb_printf(buf, "    .ptr @%s\n", sym);
        } else if (abs_v != 0) {
            sb_printf(buf, "    .ptr %" PRId64 "\n", abs_v);
        } else {
            sb_printf(buf, "    .ptr null\n");
        }
    } else {
        fprintf(e->err, "pirboot:%u:%u: error: unsupported or non-constant pointer global initializer\n",
                init ? init->line : 0u, init ? init->col : 0u);
        e->failed = true;
    }
}

static void emit_const_data_item(PirEmit *e, StrBuf *buf, Type *ty, Node *init) {
    sema_compute_layout(e->sema, ty);
    if (ty->size == 0) return;

    if (!init || init->kind == NODE_NONE) {
        sb_printf(buf, "    .zero %" PRIu64 "\n", ty->size);
        return;
    }

    if (ty->kind == TY_STRUCT) {
        Node *fl = NULL;
        if (init->kind == NODE_STRUCT_LIT && init->nkids > 1) fl = init->kids[1];
        else if ((init->kind == NODE_TUPLE_LIT || init->kind == NODE_ARRAY_LIT) && init->nkids > 0) fl = init->kids[0];
        else {
            fprintf(e->err, "pirboot:%u:%u: error: unsupported or non-constant struct global initializer\n",
                    init->line, init->col);
            e->failed = true;
            return;
        }

        uint64_t cur_off = 0;
        for (uint32_t k = 0; k < ty->nfields; k++) {
            TypeField *fld = &ty->fields[k];
            sema_compute_layout(e->sema, fld->ty);
            if (fld->offset > cur_off) {
                sb_printf(buf, "    .zero %" PRIu64 "\n", fld->offset - cur_off);
                cur_off = fld->offset;
            }
            Node *finit = NULL;
            if (fl && fl->kind == NODE_LIST) {
                /* Check for direct named FieldInit matching this field */
                bool has_named = false;
                for (uint32_t j = 0; j < fl->nkids; j++) {
                    Node *fi = fl->kids[j];
                    if (fi && fi->kind == NODE_FIELD_INIT && fi->nkids >= 2 && fi->kids[0] && fi->kids[0]->tag) {
                        has_named = true;
                        if (fld->name && fld->name[0] &&
                            sema_canon(e->sema, fi->kids[0]->tag) == sema_canon(e->sema, fld->name)) {
                            finit = fi->kids[1];
                        }
                    }
                }
                if (!finit && !has_named && k < fl->nkids) {
                    finit = fl->kids[k];
                }
                /* If this is an anonymous embedded struct/union field and parent has named inits, forward init */
                if (!finit && has_named && (!fld->name || fld->name[0] == '\0') &&
                    (fld->ty->kind == TY_STRUCT || fld->ty->kind == TY_UNION)) {
                    finit = init;
                }
            }
            emit_const_data_item(e, buf, fld->ty, finit);
            cur_off += fld->ty->size;
        }
        if (ty->size > cur_off) {
            sb_printf(buf, "    .zero %" PRIu64 "\n", ty->size - cur_off);
        }
        return;
    }

    if (ty->kind == TY_UNION) {
        Node *fl = NULL;
        if (init->kind == NODE_STRUCT_LIT && init->nkids > 1) fl = init->kids[1];
        else if ((init->kind == NODE_TUPLE_LIT || init->kind == NODE_ARRAY_LIT) && init->nkids > 0) fl = init->kids[0];
        else {
            fprintf(e->err, "pirboot:%u:%u: error: unsupported or non-constant union global initializer\n",
                    init->line, init->col);
            e->failed = true;
            return;
        }

        int32_t chosen = -1;
        Node *finit = NULL;
        if (fl && fl->kind == NODE_LIST && fl->nkids > 0) {
            for (uint32_t j = 0; j < fl->nkids; j++) {
                Node *fi = fl->kids[j];
                if (fi && fi->kind == NODE_FIELD_INIT && fi->nkids >= 2 && fi->kids[0] && fi->kids[0]->tag) {
                    const char *cn = sema_canon(e->sema, fi->kids[0]->tag);
                    for (uint32_t k = 0; k < ty->nfields; k++) {
                        if (ty->fields[k].name && ty->fields[k].name[0] &&
                            sema_canon(e->sema, ty->fields[k].name) == cn) {
                            chosen = (int32_t)k;
                            finit = fi->kids[1];
                            break;
                        }
                    }
                    if (chosen < 0) {
                        for (uint32_t k = 0; k < ty->nfields; k++) {
                            if ((!ty->fields[k].name || ty->fields[k].name[0] == '\0') &&
                                (ty->fields[k].ty->kind == TY_STRUCT || ty->fields[k].ty->kind == TY_UNION)) {
                                FieldPath subfp;
                                if (sema_find_field_path(e->sema, ty->fields[k].ty, fi->kids[0]->tag, &subfp)) {
                                    chosen = (int32_t)k;
                                    finit = init;
                                    break;
                                }
                            }
                        }
                    }
                } else if (chosen < 0 && ty->nfields > 0) {
                    chosen = 0;
                    finit = fi;
                }
            }
        }
        if (chosen >= 0 && (uint32_t)chosen < ty->nfields) {
            Type *ft = ty->fields[(uint32_t)chosen].ty;
            sema_compute_layout(e->sema, ft);
            emit_const_data_item(e, buf, ft, finit);
            if (ty->size > ft->size) {
                sb_printf(buf, "    .zero %" PRIu64 "\n", ty->size - ft->size);
            }
        } else {
            sb_printf(buf, "    .zero %" PRIu64 "\n", ty->size);
        }
        return;
    }

    if (ty->kind == TY_ARRAY) {
        if (ty->elem && ty->elem->kind == TY_INT && ty->elem->bits == 8 &&
            (init->kind == NODE_LIT_STR || init->kind == NODE_STR)) {
            const char *st = "";
            size_t slen = 0;
            str_node_text_len(init, &st, &slen);
            uint64_t cap = (uint64_t)(ty->arr_len > 0 ? ty->arr_len : 0);
            size_t copy_n = slen < cap ? slen : (size_t)cap;
            if (copy_n > 0) emit_pir_bytes_lit(buf, st, copy_n);
            if (cap > copy_n) sb_printf(buf, "    .zero %" PRIu64 "\n", cap - (uint64_t)copy_n);
            return;
        }
        if (init->kind == NODE_ARRAY_LIT && init->nkids > 0 && init->kids[0] && init->kids[0]->kind == NODE_LIST) {
            Node *els = init->kids[0];
            int64_t total = ty->arr_len;
            for (int64_t k = 0; k < total; k++) {
                Node *en = ((uint32_t)k < els->nkids) ? els->kids[k] : NULL;
                emit_const_data_item(e, buf, ty->elem, en);
            }
            return;
        }
        fprintf(e->err, "pirboot:%u:%u: error: unsupported or non-constant array global initializer\n",
                init->line, init->col);
        e->failed = true;
        return;
    }

    if (ty->kind == TY_STRING && is_str_pascal_type(ty)) {
        const char *st = NULL;
        size_t slen = 0;
        if (init->kind == NODE_LIT_STR || init->kind == NODE_STR) {
            str_node_text_len(init, &st, &slen);
        } else if (init->kind == NODE_IDENT && init->nkids > 0 && init->kids[0] && init->kids[0]->tag) {
            SymEntry *se = sema_lookup_global(e->sema, init->kids[0]->tag);
            if (se && se->kind == SYM_CONST && se->has_const_val && se->ty && se->ty->kind == TY_STRING && se->const_sval) {
                st = se->const_sval;
                slen = se->const_slen;
            }
        }
        if (st) {
            size_t clen = slen > 255 ? 255 : slen;
            sb_printf(buf, "    .i8 %zu\n", clen);
            if (clen > 0) emit_pir_bytes_lit(buf, st, clen);
            if (255 > clen) sb_printf(buf, "    .zero %zu\n", 255 - clen);
            return;
        }
        fprintf(e->err, "pirboot:%u:%u: error: unsupported or non-constant string global initializer\n",
                init->line, init->col);
        e->failed = true;
        return;
    }

    if (ty->kind == TY_SLICE || (ty->kind == TY_STRING && is_str_slice_type(ty))) {
        const char *st = NULL;
        size_t slen = 0;
        if (init->kind == NODE_LIT_STR || init->kind == NODE_STR) {
            str_node_text_len(init, &st, &slen);
        } else if (init->kind == NODE_IDENT && init->nkids > 0 && init->kids[0] && init->kids[0]->tag) {
            SymEntry *se = sema_lookup_global(e->sema, init->kids[0]->tag);
            if (se && se->kind == SYM_CONST && se->has_const_val && se->ty && se->ty->kind == TY_STRING && se->const_sval) {
                st = se->const_sval;
                slen = se->const_slen;
            }
        }
        if (st) {
            const char *ss = intern_str_lit_n(e, st, slen);
            sb_printf(buf, "    .ptr @%s\n    .iptr %" PRIu64 "\n", ss, (uint64_t)slen);
            return;
        }
        if (init->kind == NODE_SLICE_LIT && init->nkids >= 3) {
            emit_const_ptr_line(e, buf, init->kids[1]);
            int64_t lv = 0;
            if (!sema_eval_const_int(e->sema, init->kids[2], &lv)) {
                fprintf(e->err, "pirboot:%u:%u: error: non-constant slice length in global initializer\n",
                        init->kids[2] ? init->kids[2]->line : init->line,
                        init->kids[2] ? init->kids[2]->col : init->col);
                e->failed = true;
                return;
            }
            sb_printf(buf, "    .iptr %" PRId64 "\n", lv);
            return;
        }
        fprintf(e->err, "pirboot:%u:%u: error: unsupported or non-constant slice global initializer\n",
                init->line, init->col);
        e->failed = true;
        return;
    }

    if (ty->kind == TY_PTR || ty->kind == TY_STRING || ty->kind == TY_FUNC) {
        emit_const_ptr_line(e, buf, init);
        return;
    }

    if (ty->kind == TY_FLOAT) {
        double fv = 0.0;
        if (!sema_eval_const_float_as(e->sema, init, ty->bits, &fv)) {
            fprintf(e->err, "pirboot:%u:%u: error: unsupported or non-constant floating-point global initializer\n",
                    init->line, init->col);
            e->failed = true;
            return;
        }
        char fbuf[64];
        format_pir_float(fv, fbuf, sizeof(fbuf));
        sb_printf(buf, "    .%s %s\n", pir_scalar_type(e, ty), fbuf);
        return;
    }

    int64_t iv = 0;
    if (!sema_eval_const_int(e->sema, init, &iv)) {
        fprintf(e->err, "pirboot:%u:%u: error: unsupported or non-constant integer global initializer\n",
                init->line, init->col);
        e->failed = true;
        return;
    }
    iv = sema_trunc_int_to_type(iv, ty, e->sema->ptr_bytes);
    sb_printf(buf, "    .%s %" PRId64 "\n", pir_scalar_type(e, ty), iv);
}

static void emit_globals_and_externs(PirEmit *e, Node *decls) {
    /* Pass 0: Assign PIR symbol names for all globals first so forward &global initializers resolve */
    for (uint32_t i = 0; i < decls->nkids; i++) {
        Node *d = decls->kids[i];
        if (!d || d->kind != NODE_GLOBAL || d->nkids < 2 || !d->kids[0]) continue;
        SymEntry *ge = sema_lookup_global(e->sema, d->kids[0]->tag);
        if (!ge || !ge->ty) continue;
        bool has_link = false;
        if (d->nkids > 4 && d->kids[4] && d->kids[4]->tag) {
            if (strcmp(d->kids[4]->tag, "Export") == 0 || strcmp(d->kids[4]->tag, "Extern") == 0) {
                has_link = true;
            }
        }
        if (has_link) {
            ge->pir_name = intern_s(&e->spec->intern, ge->orig_name);
        } else {
            ge->pir_name = intern_fmt(&e->spec->intern, "g_%s", ge->orig_name);
        }
    }

    /* Pass 1: Emit globals, externs, and module-level asm */
    for (uint32_t i = 0; i < decls->nkids; i++) {
        Node *d = decls->kids[i];
        if (!d) continue;
        if (d->kind == NODE_GLOBAL && d->nkids >= 2 && d->kids[0]) {
            SymEntry *ge = sema_lookup_global(e->sema, d->kids[0]->tag);
            if (!ge || !ge->ty) continue;
            const char *link_kw = "";
            bool is_extern_g = false;
            if (d->nkids > 4 && d->kids[4] && d->kids[4]->tag) {
                if (strcmp(d->kids[4]->tag, "Export") == 0) link_kw = "export ";
                else if (strcmp(d->kids[4]->tag, "Extern") == 0) { link_kw = "extern "; is_extern_g = true; }
            }
            sema_compute_layout(e->sema, ge->ty);
            StrBuf ts_buf;
            sb_init(&ts_buf);
            format_pir_type_sb(e, ge->ty, &ts_buf);
            const char *ts = ts_buf.data;
            uint64_t al = ge->ty->align ? ge->ty->align : 1;
            const char *seg_dir = ge->is_const ? ".rodata" : ".data";
            Node *init = (d->nkids > 2 && d->kids[2] && d->kids[2]->kind != NODE_NONE) ? d->kids[2] : NULL;
            if (is_extern_g) {
                sb_printf(&e->externs_buf, "%s extern @%s, %s, align %" PRIu64 "\n",
                          seg_dir, ge->pir_name, ts, al);
            } else if (!init) {
                if (is_agg_type(ge->ty)) {
                    sb_printf(&e->data_buf, "%s %s@%s, %s, align %" PRIu64 "\n    .zero\n.enddata\n",
                              seg_dir, link_kw, ge->pir_name, ts, al);
                } else if (ge->ty->kind == TY_PTR || ge->ty->kind == TY_STRING || ge->ty->kind == TY_FUNC) {
                    sb_printf(&e->data_buf, "%s %s@%s, ptr, align %" PRIu64 "\n    .ptr null\n.enddata\n",
                              seg_dir, link_kw, ge->pir_name, al);
                } else if (ge->ty->kind == TY_FLOAT) {
                    sb_printf(&e->data_buf, "%s %s@%s, %s, align %" PRIu64 "\n    .%s 0.0\n.enddata\n",
                              seg_dir, link_kw, ge->pir_name, ts, al, ts);
                } else {
                    sb_printf(&e->data_buf, "%s %s@%s, %s, align %" PRIu64 "\n    .%s 0\n.enddata\n",
                              seg_dir, link_kw, ge->pir_name, ts, al, ts);
                }
            } else if (!is_agg_type(ge->ty)) {
                /* Buffer first so string literals intern before this global */
                StrBuf item_buf;
                sb_init(&item_buf);
                emit_const_data_item(e, &item_buf, ge->ty, init);
                sb_printf(&e->data_buf, "%s %s@%s, %s, align %" PRIu64 "\n%s.enddata\n",
                          seg_dir, link_kw, ge->pir_name, ts, al, item_buf.data);
                sb_free(&item_buf);
            } else if (ge->ty->size == 0) {
                sb_printf(&e->data_buf, "%s %s@%s, %s, align %" PRIu64 "\n    .zero\n.enddata\n",
                          seg_dir, link_kw, ge->pir_name, ts, al);
            } else {
                /* Initialized aggregate: emit exact layout-matched flat items */
                StrBuf item_buf;
                sb_init(&item_buf);
                emit_const_data_item(e, &item_buf, ge->ty, init);
                sb_printf(&e->data_buf, "%s %s@%s, align %" PRIu64 "\n%s.enddata\n",
                          seg_dir, link_kw, ge->pir_name, al, item_buf.data);
                sb_free(&item_buf);
            }
            sb_free(&ts_buf);
        } else if (d->kind == NODE_EXTERN && d->nkids >= 4 && d->kids[0]) {
            const char *fname = boot_mangle_name(e->spec, d->kids[0]);
            SymEntry *fe = sema_lookup_global(e->sema, fname);
            if (!fe || !fe->ty || fe->ty->kind != TY_FUNC) continue;
            if (has_extern_sym(e, fe->pir_name)) continue;
            mark_extern_sym(e, fe->pir_name);

            Type *ft = fe->ty;
            sb_printf(&e->externs_buf, ".proc extern @%s ", fe->pir_name);
            emit_pir_params_and_ret(e, &e->externs_buf, ft, ft->cc != CC_INTERNAL, "%p", false, false);
            sb_printf(&e->externs_buf, "\n");
        } else if (d->kind == NODE_ASM && d->nkids >= 1 && d->kids[0] && d->kids[0]->tag) {
            const char *txt = d->kids[0]->tag;
            sb_printf(&e->asms_buf, ".asm \"");
            for (const unsigned char *p = (const unsigned char *)txt; *p; p++) {
                unsigned char c = *p;
                if (c == '\n') sb_printf(&e->asms_buf, "\\n");
                else if (c == '\r') sb_printf(&e->asms_buf, "\\r");
                else if (c == '\t') sb_printf(&e->asms_buf, "\\t");
                else if (c == '\\') sb_printf(&e->asms_buf, "\\\\");
                else if (c == '"') sb_printf(&e->asms_buf, "\\\"");
                else sb_printf(&e->asms_buf, "%c", (char)c);
            }
            sb_printf(&e->asms_buf, "\"\n");
        }
    }
}

static void emit_func(PirEmit *e, Node *fn) {
    const char *fname = boot_mangle_name(e->spec, fn->kids[0]);
    SymEntry *fe = sema_lookup_global(e->sema, fname);
    if (!fe || !fe->ty || fe->ty->kind != TY_FUNC) return;
    Type *ft = fe->ty;

    bool is_export = false;
    if (fn->nkids > 5 && fn->kids[5] && fn->kids[5]->tag &&
        strcmp(fn->kids[5]->tag, "Export") == 0) {
        is_export = true;
    }

    e->next_reg = 0;
    e->next_blk = 1;
    e->block_terminated = false;
    e->nloops = 0;
    e->ndefers = 0;
    e->scope_depth = 0;
    e->n_goto_labels = 0;
    e->n_switch_fallthrough = 0;
    if (fn->nkids > 3 && fn->kids[3]) {
        prescan_goto_labels(e, fn->kids[3], 0);
    }
    e->cur_ret_ty = ft->ret;
    e->cur_ret_is_agg = is_agg_type(ft->ret);
    e->cur_ret_buf_reg = "%__ret";

    e->cur_alloca_buf.len = 0;
    e->cur_alloca_buf.data[0] = '\0';
    e->cur_body_buf.len = 0;
    e->cur_body_buf.data[0] = '\0';

    sema_push_scope(e->sema);

    bool is_c_abi = (ft->cc == CC_C);
    bool synth_main_args = (e->uses_cli_args && strcmp(fe->pir_name, "main") == 0 && ft->nparams == 0);
    sb_printf(&e->funcs_buf, ".proc %s@%s ", is_export ? "export " : "", fe->pir_name);
    emit_pir_params_and_ret(e, &e->funcs_buf, ft, is_c_abi, "%arg_", synth_main_args, true);
    sb_printf(&e->funcs_buf, "\nentry:\n");

    if (synth_main_args) {
        const char *acp = fresh_reg(e);
        const char *avp = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = addr @__boot_argc\n", acp);
        sb_printf(&e->cur_body_buf, "    store.i32 %%__argc, %s, align 4\n", acp);
        sb_printf(&e->cur_body_buf, "    %s = addr @__boot_argv\n", avp);
        sb_printf(&e->cur_body_buf, "    store.ptr %%__argv, %s, align %u\n", avp, e->sema->ptr_bytes);
    } else if (e->uses_cli_args && strcmp(fe->pir_name, "main") == 0 && ft->nparams >= 2) {
        const char *acp = fresh_reg(e);
        const char *avp = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = addr @__boot_argc\n", acp);
        sb_printf(&e->cur_body_buf, "    store.i32 %%arg_0, %s, align 4\n", acp);
        sb_printf(&e->cur_body_buf, "    %s = addr @__boot_argv\n", avp);
        sb_printf(&e->cur_body_buf, "    store.ptr %%arg_1, %s, align %u\n", avp, e->sema->ptr_bytes);
    }

    if (fn->nkids > 3 && fn->kids[3]) {
        emit_stmt(e, fn->kids[3]);
    }

    if (!e->block_terminated) {
        emit_defers_down_to(e, 0);
        if (!e->block_terminated) {
            if (e->cur_ret_is_agg || !ft->ret || ft->ret->kind == TY_VOID) {
                sb_printf(&e->cur_body_buf, "    ret\n");
            } else if (ft->ret->kind == TY_PTR || ft->ret->kind == TY_STRING || ft->ret->kind == TY_FUNC) {
                sb_printf(&e->cur_body_buf, "    ret null\n");
            } else if (ft->ret->kind == TY_FLOAT) {
                sb_printf(&e->cur_body_buf, "    ret 0.0\n");
            } else {
                sb_printf(&e->cur_body_buf, "    ret 0\n");
            }
        }
    }

    sb_printf(&e->funcs_buf, "%s%s.endproc\n\n", e->cur_alloca_buf.data, e->cur_body_buf.data);
    sema_pop_scope(e->sema);
}

static bool ast_uses_cli_args(const PirEmit *e, const Node *n) {
    if (!n) return false;
    if (n->kind == NODE_CALL && n->nkids >= 1 && n->kids[0] &&
        n->kids[0]->kind == NODE_IDENT && n->kids[0]->nkids >= 1 && n->kids[0]->kids[0]) {
        const char *nm = n->kids[0]->kids[0]->tag;
        if (ci_eq(e, nm, "paramcount") || ci_eq(e, nm, "paramstr")) return true;
    }
    if (n->kind == NODE_INTRINSIC && n->nkids >= 1 && n->kids[0] && n->kids[0]->tag) {
        if (strcmp(n->kids[0]->tag, "ArgCount") == 0 || strcmp(n->kids[0]->tag, "ArgStr") == 0) {
            return true;
        }
    }
    for (uint32_t i = 0; i < n->nkids; i++) {
        if (ast_uses_cli_args(e, n->kids[i])) return true;
    }
    return false;
}

static bool ast_uses_exceptions(const Node *n) {
    if (!n) return false;
    if (n->kind == NODE_TRY || n->kind == NODE_THROW) return true;
    for (uint32_t i = 0; i < n->nkids; i++) {
        if (ast_uses_exceptions(n->kids[i])) return true;
    }
    return false;
}

bool boot_emit_pir(PmlSpec *spec, SemaCtx *sema, Node *mod,
                   const char *target_triple, FILE *out, FILE *err) {
    if (!mod || mod->kind != NODE_MODULE || mod->nkids < 1 || !mod->kids[0]) {
        fprintf(err, "pirboot: expected Module root node\n");
        return false;
    }

    PirEmit e;
    memset(&e, 0, sizeof(e));
    e.spec = spec;
    e.sema = sema;
    e.err = err;
    e.uses_cli_args = ast_uses_cli_args(&e, mod);
    e.uses_exceptions = ast_uses_exceptions(mod);
    sb_init(&e.types_buf);
    sb_init(&e.sigs_buf);
    sb_init(&e.data_buf);
    sb_init(&e.externs_buf);
    sb_init(&e.funcs_buf);
    sb_init(&e.asms_buf);
    sb_init(&e.cur_alloca_buf);
    sb_init(&e.cur_body_buf);

    if (e.uses_cli_args) {
        sb_printf(&e.data_buf, ".data @__boot_argc, i32, align 4\n    .i32 0\n.enddata\n");
        sb_printf(&e.data_buf, ".data @__boot_argv, ptr, align %u\n    .ptr null\n.enddata\n",
                  e.sema->ptr_bytes);
    }

    Node *decls = mod->kids[0];
    emit_type_decls(&e, decls);
    emit_globals_and_externs(&e, decls);

    for (uint32_t i = 0; i < decls->nkids && !e.failed; i++) {
        Node *d = decls->kids[i];
        if (d && d->kind == NODE_FUNC) {
            emit_func(&e, d);
        }
    }

    if (!e.failed) {
        fprintf(out, "; Generated by pirboot (%s) -> PIR v1.0.0 HIR\n",
                spec->language ? spec->language : "pml");
        if (target_triple && target_triple[0]) {
            fprintf(out, ".target \"%s\"\n\n", target_triple);
        }
        if (e.types_buf.len > 0)   fprintf(out, "%s\n", e.types_buf.data);
        if (e.sigs_buf.len > 0)    fprintf(out, "%s\n", e.sigs_buf.data);
        if (e.data_buf.len > 0)    fprintf(out, "%s\n", e.data_buf.data);
        if (e.externs_buf.len > 0) fprintf(out, "%s\n", e.externs_buf.data);
        if (e.funcs_buf.len > 0)   fprintf(out, "%s", e.funcs_buf.data);
        if (e.asms_buf.len > 0)    fprintf(out, "%s", e.asms_buf.data);
    }

    sb_free(&e.types_buf);
    sb_free(&e.sigs_buf);
    sb_free(&e.data_buf);
    sb_free(&e.externs_buf);
    sb_free(&e.funcs_buf);
    sb_free(&e.asms_buf);
    sb_free(&e.cur_alloca_buf);
    sb_free(&e.cur_body_buf);
    free(e.str_lits);
    free(e.sigs);
    free(e.declared_externs);
    return !e.failed;
}
