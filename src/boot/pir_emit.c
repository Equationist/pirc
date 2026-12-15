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
    const char *sym;
} StrLitEntry;

typedef struct SigEntry {
    const char *body;
    const char *sym;
} SigEntry;

typedef struct LoopTarget {
    const char *label;
    bool is_loop;
    uint32_t break_blk;
    uint32_t cont_blk;
    uint32_t defer_base;
} LoopTarget;

typedef struct CatchTarget {
    uint32_t catch_blk;
    uint32_t defer_base;
} CatchTarget;

typedef struct DeferEntry {
    Node *stmt;
    uint32_t scope_depth;
} DeferEntry;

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
} PirEmit;

typedef struct Val {
    const char *reg;    /* SSA reg name "%v0" (or ptr to memory for aggregates) */
    Type *ty;
    bool is_addr;       /* true if `reg` holds address of aggregate */
    uint64_t align;     /* 0 means use natural ty->align; 1 for packed struct fields */
} Val;

static bool is_str_slice_type(const Type *t) {
    return t && t->kind == TY_STRING && t->size > t->align;
}

static bool is_agg_type(const Type *t) {
    if (!t) return false;
    if (t->kind == TY_STRUCT || t->kind == TY_UNION || t->kind == TY_ARRAY || t->kind == TY_SLICE) {
        return true;
    }
    if (is_str_slice_type(t)) return true;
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
    if (t->kind == TY_ENUM) return " signext";
    if (t->kind == TY_INT && (t->bits == 8 || t->bits == 16 || t->bits == 32)) {
        return t->is_signed ? " signext" : " zeroext";
    }
    return "";
}

static const char *cabi_ret_ext_attr(const Type *t) {
    if (!t) return "";
    if (t->kind == TY_BOOL) return ", zeroext";
    if (t->kind == TY_ENUM) return ", signext";
    if (t->kind == TY_INT && (t->bits == 8 || t->bits == 16 || t->bits == 32)) {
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
    case TY_ENUM:   return "i32";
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

static void format_pir_type(PirEmit *e, const Type *t, char *out, size_t out_sz);

static const char *ensure_slice_type_for_elem(PirEmit *e, const Type *elem_ty) {
    char elem_s[64];
    format_pir_type(e, elem_ty, elem_s, sizeof(elem_s));
    char clean[64];
    size_t j = 0;
    for (size_t i = 0; elem_s[i] && j + 1 < sizeof(clean); i++) {
        clean[j++] = isalnum((unsigned char)elem_s[i]) ? elem_s[i] : '_';
    }
    clean[j] = '\0';
    char tname[128];
    snprintf(tname, sizeof(tname), "__slice_%s", clean);
    const char *in = intern_s(&e->spec->intern, tname);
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
        char fs[128];
        format_pir_type(e, st->fields[k].ty, fs, sizeof(fs));
        sb_printf(&line, "    .field %s\n", fs);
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

static void format_pir_type(PirEmit *e, const Type *t, char *out, size_t out_sz) {
    if (out_sz == 0) return;
    StrBuf sb;
    sb_init(&sb);
    format_pir_type_sb(e, t, &sb);
    size_t n = sb.len < out_sz - 1 ? sb.len : out_sz - 1;
    if (n > 0) memcpy(out, sb.data, n);
    out[n] = '\0';
    sb_free(&sb);
}

static const char *ensure_pir_sig(PirEmit *e, const Type *ft) {
    StrBuf sb;
    sb_init(&sb);
    bool agg_ret = is_agg_type(ft->ret);
    bool is_c_abi = (ft->cc == CC_C);
    sb_printf(&sb, "(");
    uint32_t pidx = 0;
    if (agg_ret) {
        if (is_c_abi) {
            char rts[128];
            format_pir_type(e, ft->ret, rts, sizeof(rts));
            sb_printf(&sb, "retbuf(%s)", rts);
        } else {
            sb_printf(&sb, "ptr");
        }
        pidx++;
    }
    for (uint32_t k = 0; k < ft->nparams; k++) {
        if (pidx++ > 0) sb_printf(&sb, ", ");
        if (ft->params[k].by_ref) {
            sb_printf(&sb, "ptr");
        } else if (is_agg_type(ft->params[k].ty)) {
            if (is_c_abi) {
                char pts[128];
                format_pir_type(e, ft->params[k].ty, pts, sizeof(pts));
                sb_printf(&sb, "byval(%s)", pts);
            } else {
                sb_printf(&sb, "ptr");
            }
        } else {
            sb_printf(&sb, "%s%s", pir_scalar_type(e, ft->params[k].ty),
                      is_c_abi ? cabi_param_ext_attr(ft->params[k].ty) : "");
        }
    }
    if (ft->is_varargs) {
        if (pidx > 0) sb_printf(&sb, ", ");
        sb_printf(&sb, "...");
    }
    sb_printf(&sb, ") : %s, cc \"%s\"%s",
              agg_ret ? "void" : pir_scalar_type(e, ft->ret),
              is_c_abi ? "c" : "internal",
              (!agg_ret && is_c_abi) ? cabi_ret_ext_attr(ft->ret) : "");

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

static const char *intern_str_lit(PirEmit *e, const char *text) {
    if (!text) text = "";
    for (uint32_t i = 0; i < e->n_str_lits; i++) {
        if (strcmp(e->str_lits[i].text, text) == 0) return e->str_lits[i].sym;
    }
    if (e->n_str_lits >= e->cap_str_lits) {
        e->cap_str_lits = e->cap_str_lits ? e->cap_str_lits * 2 : 32;
        e->str_lits = (StrLitEntry *)realloc(e->str_lits, sizeof(StrLitEntry) * e->cap_str_lits);
        if (!e->str_lits) abort();
    }
    char sym[32];
    snprintf(sym, sizeof(sym), "__str_%u", e->n_str_lits);
    const char *isym = intern_s(&e->spec->intern, sym);
    e->str_lits[e->n_str_lits].text = intern_s(&e->spec->intern, text);
    e->str_lits[e->n_str_lits].sym = isym;
    e->n_str_lits++;

    sb_printf(&e->data_buf, ".rodata @%s, align 1\n    .bytes \"", isym);
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        unsigned char c = *p;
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

static const char *mangle_node_name(PirEmit *e, const Node *n) {
    if (!n) return "";
    if (n->kind == NODE_STR) return n->tag ? n->tag : "";
    if (n->kind == NODE_IDENT && n->nkids > 0 && n->kids[0]) return n->kids[0]->tag ? n->kids[0]->tag : "";
    if (n->kind == NODE_QUAL && n->nkids >= 2 && n->kids[0] && n->kids[1]) {
        const char *p = mangle_node_name(e, n->kids[0]);
        const char *m = mangle_node_name(e, n->kids[1]);
        char buf[256];
        snprintf(buf, sizeof(buf), "%s__%s", p, m);
        return intern_s(&e->spec->intern, buf);
    }
    return "";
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

static Val emit_coerce(PirEmit *e, Val v, Type *dst) {
    if (!dst || !v.ty) return v;
    if (v.ty == dst) return v;
    if (is_agg_type(dst) || is_agg_type(v.ty)) return v;

    const char *src_p = pir_scalar_type(e, v.ty);
    const char *dst_p = pir_scalar_type(e, dst);
    if (strcmp(src_p, dst_p) == 0) {
        Val r = v;
        r.ty = dst;
        return r;
    }

    /* Bool <-> Int */
    if (dst->kind == TY_BOOL && is_int_like(v.ty)) {
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = cmp_ne.%s %s, 0\n", r, src_p, v.reg);
        return (Val){ r, dst, false, 0 };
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
        uint32_t sbits = (v.ty->kind == TY_BOOL) ? 8 : (v.ty->kind == TY_ENUM ? 32 : v.ty->bits);
        uint32_t dbits = (dst->kind == TY_BOOL) ? 8 : (dst->kind == TY_ENUM ? 32 : dst->bits);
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
    if ((v.ty->kind == TY_PTR || v.ty->kind == TY_STRING) && is_int_like(dst)) {
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = ptrtoint.%s %s\n", r, dst_p, cast_op);
        return (Val){ r, dst, false, 0 };
    }
    if (is_int_like(v.ty) && (dst->kind == TY_PTR || dst->kind == TY_STRING)) {
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = inttoptr.ptr %s\n", r, cast_op);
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
    /* Fixed char array <- CStr or char Slice copy (NUL-terminated string assignment) */
    if (dst_ty->kind == TY_ARRAY && dst_ty->elem && dst_ty->elem->kind == TY_INT && dst_ty->elem->bits == 8 &&
        (rhs.ty->kind == TY_STRING || rhs.ty->kind == TY_SLICE)) {
        const char *src_p = rhs.reg;
        if (rhs.ty->kind == TY_SLICE || is_str_slice_type(rhs.ty)) {
            const char *sn = (rhs.ty->kind == TY_SLICE)
                             ? ensure_slice_type(e, rhs.ty)
                             : ensure_slice_type_for_elem(e, e->sema->ty_u8);
            const char *pp = fresh_reg(e);
            const char *pr = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", pp, sn, rhs.reg);
            sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align %u\n", pr, pp, e->sema->ptr_bytes);
            src_p = pr;
        }
        ensure_libc_extern(e, "strncpy", ".proc extern @strncpy (%d: ptr, %s: ptr, %n: i64) : ptr, cc \"c\"");
        sb_printf(&e->cur_body_buf, "    call @strncpy(%s, %s, %" PRIu64 ")\n", ptr_reg, src_p, dst_ty->size);
        if (dst_ty->size > 0) {
            const char *lastp = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = ptr_add.iptr %s, %" PRIu64 "\n", lastp, ptr_reg, dst_ty->size - 1);
            sb_printf(&e->cur_body_buf, "    store.i8 0, %s, align 1\n", lastp);
        }
        return;
    }
    if (is_agg_type(dst_ty)) {
        if (dst_ty->size > 0) {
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

/* PIR `elem_ptr array(N, T), %base, %idx` strides by sizeof(T) rather than
 * sizeof(array(N, T)). When indexing elements that are themselves arrays
 * (e.g. 2D arrays), wrap the element type in array(1, <elem>) so PIR computes
 * the full inner-array byte stride. */
static void format_elem_ptr_type(PirEmit *e, Type *el, char *buf, size_t cap) {
    char inner[128];
    format_pir_type(e, el, inner, sizeof(inner));
    if (el && el->kind == TY_ARRAY) {
        snprintf(buf, cap, "array(1, %s)", inner);
    } else {
        snprintf(buf, cap, "%s", inner);
    }
}

static Val emit_lvalue(PirEmit *e, Node *n) {
    if (!n) return (Val){ "null", e->sema->ty_ptr_void, true , 0 };

    switch ((int)n->kind) {
    case NODE_IDENT: {
        const char *nm = (n->nkids > 0 && n->kids[0]) ? n->kids[0]->tag : "";
        const char *cnm = sema_canon(e->sema, nm);
        SymEntry *sym = NULL;
        /* 1. Local scopes first */
        for (Scope *s = e->sema->cur_scope; s && s != e->sema->global_scope; s = s->parent) {
            for (uint32_t i = 0; i < s->nentries; i++) {
                if (s->entries[i].name == cnm) { sym = &s->entries[i]; break; }
            }
            if (sym) break;
        }
        /* 2. Implicit Self.field inside record methods (before globals) */
        if (!sym) {
            SymEntry *self = sema_lookup(e->sema, "self");
            if (self && self->ty && self->ty->kind == TY_PTR && self->ty->elem &&
                (self->ty->elem->kind == TY_STRUCT || self->ty->elem->kind == TY_UNION)) {
                Type *st = self->ty->elem;
                for (uint32_t i = 0; i < st->nfields; i++) {
                    if (sema_canon(e->sema, st->fields[i].name) == cnm) {
                        Val sp = emit_load_from_addr(e, self->pir_name, self->ty);
                        const char *r = fresh_reg(e);
                        sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, %u\n",
                                  r, st->name, sp.reg, st->fields[i].index);
                        return (Val){ r, st->fields[i].ty, true, st->is_packed ? 1u : 0u };
                    }
                }
            }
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
            Val loaded = emit_load_from_addr(e, bptr, bt);
            bptr = loaded.reg;
            bt = bt->elem;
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
            ensure_anon_type_emitted(e, bt);
            const char *cfn = sema_canon(e->sema, fname);
            for (uint32_t i = 0; i < bt->nfields; i++) {
                if (sema_canon(e->sema, bt->fields[i].name) == cfn) {
                    const char *r = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, %u\n",
                              r, bt->name, bptr, bt->fields[i].index);
                    return (Val){ r, bt->fields[i].ty, true, bt->is_packed ? 1u : base.align };
                }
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
            Val loaded = emit_load_from_addr(e, bptr, bt);
            bptr = loaded.reg;
            bt = bt->elem;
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
        Val idx = emit_expr(e, n->kids[1]);
        const char *idx64 = emit_idx_i64(e, idx);

        if (bt_inf && bt_inf->kind == TY_ARRAY) {
            Val base = emit_lvalue(e, n->kids[0]);
            if (bt_inf->arr_lo != 0) {
                const char *adj = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = sub.i64 %s, %" PRId64 "\n",
                          adj, idx64, bt_inf->arr_lo);
                idx64 = adj;
            }
            char et_s[160];
            format_elem_ptr_type(e, bt_inf->elem, et_s, sizeof(et_s));
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %s\n", r, et_s, base.reg, idx64);
            return (Val){ r, bt_inf->elem, true , 0 };
        }
        if (bt_inf && bt_inf->kind == TY_PTR) {
            Val base = emit_expr(e, n->kids[0]);
            Type *el = (bt_inf->elem && bt_inf->elem->kind != TY_VOID) ? bt_inf->elem : e->sema->ty_u8;
            char et_s[160];
            format_elem_ptr_type(e, el, et_s, sizeof(et_s));
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %s\n", r, et_s, base.reg, idx64);
            return (Val){ r, el, true , 0 };
        }
        if (bt_inf && bt_inf->kind == TY_SLICE) {
            Val base = emit_lvalue(e, n->kids[0]);
            const char *sn = ensure_slice_type(e, bt_inf);
            const char *pp = fresh_reg(e);
            const char *ptr = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", pp, sn, base.reg);
            sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align %u\n", ptr, pp, e->sema->ptr_bytes);
            Type *el = bt_inf->elem ? bt_inf->elem : e->sema->ty_u8;
            char et_s[160];
            format_elem_ptr_type(e, el, et_s, sizeof(et_s));
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %s\n", r, et_s, ptr, idx64);
            return (Val){ r, el, true, 0 };
        }
        if (bt_inf && bt_inf->kind == TY_STRING) {
            if (is_str_slice_type(bt_inf)) {
                Val base = emit_lvalue(e, n->kids[0]);
                const char *sn = ensure_slice_type_for_elem(e, e->sema->ty_u8);
                const char *pp = fresh_reg(e);
                const char *ptr = fresh_reg(e);
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", pp, sn, base.reg);
                sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align %u\n", ptr, pp, e->sema->ptr_bytes);
                sb_printf(&e->cur_body_buf, "    %s = elem_ptr i8, %s, %s\n", r, ptr, idx64);
                return (Val){ r, e->sema->ty_u8, true, 0 };
            }
            Val base = emit_expr(e, n->kids[0]);
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = elem_ptr i8, %s, %s\n", r, base.reg, idx64);
            return (Val){ r, e->sema->ty_u8, true , 0 };
        }
        /* Fallback for rvalue aggregate */
        Val base = emit_expr(e, n->kids[0]);
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = elem_ptr i8, %s, %s\n", r, base.reg, idx64);
        return (Val){ r, e->sema->ty_u8, true , 0 };
    }

    default: {
        /* Materialize rvalue into a temporary stack slot so AddrOf/Field work */
        Val rv = emit_expr(e, n);
        if (rv.is_addr) return rv;
        sema_compute_layout(e->sema, rv.ty);
        char ts[128];
        format_pir_type(e, rv.ty, ts, sizeof(ts));
        const char *slot = fresh_reg(e);
        sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                  slot, ts, rv.ty->align ? rv.ty->align : 1);
        emit_store_to_addr(e, slot, rv.ty, rv);
        return (Val){ slot, rv.ty, true , 0 };
    }
    }
}

static Val emit_string_concat(PirEmit *e, Val a, Val b) {
    ensure_libc_extern(e, "malloc", ".proc extern @malloc (%n: i64) : ptr, cc \"c\"");

    if (is_str_slice_type(a.ty)) {
        const char *sn = ensure_slice_type_for_elem(e, e->sema->ty_u8);
        const char *ap_p = fresh_reg(e), *ap = fresh_reg(e);
        const char *al_p = fresh_reg(e), *al = fresh_reg(e);
        const char *bp_p = fresh_reg(e), *bp = fresh_reg(e);
        const char *bl_p = fresh_reg(e), *bl = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", ap_p, sn, a.reg);
        sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align %u\n", ap, ap_p, e->sema->ptr_bytes);
        sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", al_p, sn, a.reg);
        sb_printf(&e->cur_body_buf, "    %s = load.iptr %s, align %u\n", al, al_p, e->sema->ptr_bytes);
        sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", bp_p, sn, b.reg);
        sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align %u\n", bp, bp_p, e->sema->ptr_bytes);
        sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", bl_p, sn, b.reg);
        sb_printf(&e->cur_body_buf, "    %s = load.iptr %s, align %u\n", bl, bl_p, e->sema->ptr_bytes);
        Val la = emit_coerce(e, (Val){ al, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i64);
        Val lb = emit_coerce(e, (Val){ bl, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i64);
        const char *sum = fresh_reg(e), *tot = fresh_reg(e), *buf = fresh_reg(e);
        const char *p2 = fresh_reg(e), *p3 = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = add.i64 %s, %s\n", sum, la.reg, lb.reg);
        sb_printf(&e->cur_body_buf, "    %s = add.i64 %s, 1\n", tot, sum);
        sb_printf(&e->cur_body_buf, "    %s = call @malloc(%s)\n", buf, tot);
        sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %s, align 1\n", buf, ap, la.reg);
        sb_printf(&e->cur_body_buf, "    %s = ptr_add.i64 %s, %s\n", p2, buf, la.reg);
        sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %s, align 1\n", p2, bp, lb.reg);
        sb_printf(&e->cur_body_buf, "    %s = ptr_add.i64 %s, %s\n", p3, buf, sum);
        sb_printf(&e->cur_body_buf, "    store.i8 0, %s, align 1\n", p3);
        const char *slot = fresh_reg(e);
        sb_printf(&e->cur_alloca_buf, "    %s = alloca @%s, align %u\n", slot, sn, e->sema->ptr_bytes);
        const char *fp0 = fresh_reg(e), *fp1 = fresh_reg(e);
        Val sum_iptr = emit_coerce(e, (Val){ sum, e->sema->ty_i64, false, 0 }, e->sema->ty_iptr_s);
        sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", fp0, sn, slot);
        sb_printf(&e->cur_body_buf, "    store.ptr %s, %s, align %u\n", buf, fp0, e->sema->ptr_bytes);
        sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", fp1, sn, slot);
        sb_printf(&e->cur_body_buf, "    store.iptr %s, %s, align %u\n", sum_iptr.reg, fp1, e->sema->ptr_bytes);
        return (Val){ slot, e->sema->ty_string, true, 0 };
    }

    ensure_libc_extern(e, "strlen", ".proc extern @strlen (%s: ptr) : i64, cc \"c\"");

    const char *la = fresh_reg(e);
    const char *lb = fresh_reg(e);
    const char *sum = fresh_reg(e);
    const char *tot = fresh_reg(e);
    const char *buf = fresh_reg(e);
    const char *p2 = fresh_reg(e);
    const char *p3 = fresh_reg(e);
    sb_printf(&e->cur_body_buf, "    %s = call @strlen(%s)\n", la, a.reg);
    sb_printf(&e->cur_body_buf, "    %s = call @strlen(%s)\n", lb, b.reg);
    sb_printf(&e->cur_body_buf, "    %s = add.i64 %s, %s\n", sum, la, lb);
    sb_printf(&e->cur_body_buf, "    %s = add.i64 %s, 1\n", tot, sum);
    sb_printf(&e->cur_body_buf, "    %s = call @malloc(%s)\n", buf, tot);
    sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %s, align 1\n", buf, a.reg, la);
    sb_printf(&e->cur_body_buf, "    %s = ptr_add.i64 %s, %s\n", p2, buf, la);
    sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %s, align 1\n", p2, b.reg, lb);
    sb_printf(&e->cur_body_buf, "    %s = ptr_add.i64 %s, %s\n", p3, buf, sum);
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
                if (is_str_slice_type(v.ty)) {
                    const char *sn = ensure_slice_type_for_elem(e, e->sema->ty_u8);
                    const char *pp = fresh_reg(e), *ptr = fresh_reg(e);
                    const char *lp = fresh_reg(e), *len = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", pp, sn, v.reg);
                    sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align %u\n", ptr, pp, e->sema->ptr_bytes);
                    sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", lp, sn, v.reg);
                    sb_printf(&e->cur_body_buf, "    %s = load.iptr %s, align %u\n", len, lp, e->sema->ptr_bytes);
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

        if (!sym || sym->kind != SYM_FUNC) {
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
                bool is_lo = ci_eq(e, nm, "low");
                Node *arg = args->kids[0];
                Type *t = NULL;
                if (arg->kind >= NODE_TY_VOID && arg->kind <= NODE_TY_INFER) {
                    t = sema_resolve_type_node(e->sema, arg);
                } else if (arg->kind == NODE_IDENT && arg->nkids > 0) {
                    SymEntry *te = sema_lookup(e->sema, arg->kids[0]->tag);
                    if (te) t = te->ty;
                }
                if (!t) t = sema_infer_expr(e->sema, arg);
                int64_t val = 0;
                if (t->kind == TY_ARRAY) {
                    val = is_lo ? t->arr_lo : (t->arr_lo + t->arr_len - 1);
                } else if (t->kind == TY_INT) {
                    if (t->is_signed) {
                        if (t->bits == 8)  val = is_lo ? -128 : 127;
                        else if (t->bits == 16) val = is_lo ? -32768 : 32767;
                        else if (t->bits == 32) val = is_lo ? INT32_MIN : INT32_MAX;
                        else val = is_lo ? INT64_MIN : INT64_MAX;
                    } else {
                        if (is_lo) val = 0;
                        else if (t->bits == 8)  val = 255;
                        else if (t->bits == 16) val = 65535;
                        else if (t->bits == 32) val = 0xFFFFFFFFLL;
                        else val = -1;
                    }
                }
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = const.i64 %" PRId64 "\n", r, val);
                return (Val){ r, e->sema->ty_i64, false , 0 };
            }
            if (ci_eq(e, nm, "length") && nargs == 1) {
                Type *t = sema_infer_expr(e->sema, args->kids[0]);
                if (t->kind == TY_ARRAY) {
                    const char *r = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = const.i64 %" PRId64 "\n", r, t->arr_len);
                    return (Val){ r, e->sema->ty_i64, false , 0 };
                }
                if (t->kind == TY_STRING) {
                    ensure_libc_extern(e, "strlen", ".proc extern @strlen (%s: ptr) : i64, cc \"c\"");
                    Val sv = emit_expr(e, args->kids[0]);
                    const char *r = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = call @strlen(%s)\n", r, sv.reg);
                    return (Val){ r, e->sema->ty_i64, false, 0 };
                }
                if (t->kind == TY_SLICE) {
                    Val lv = emit_lvalue(e, args->kids[0]);
                    const char *sn = ensure_slice_type(e, t);
                    const char *lp = fresh_reg(e);
                    const char *r = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", lp, sn, lv.reg);
                    sb_printf(&e->cur_body_buf, "    %s = load.iptr %s, align %u\n", r, lp, e->sema->ptr_bytes);
                    return emit_coerce(e, (Val){ r, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i64);
                }
            }
            if (ci_eq(e, nm, "getmem") && nargs == 1) {
                ensure_libc_extern(e, "malloc", ".proc extern @malloc (%n: i64) : ptr, cc \"c\"");
                Val sz = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_i64);
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = call @malloc(%s)\n", r, sz.reg);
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
                ensure_libc_extern(e, "malloc", ".proc extern @malloc (%n: i64) : ptr, cc \"c\"");
                ensure_libc_extern(e, "snprintf", ".proc extern @snprintf (%b: ptr, %n: i64, %f: ptr, ...) : i32, cc \"c\", signext");
                Val v = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_f64);
                const char *buf = fresh_reg(e);
                const char *fmt = intern_str_lit(e, "%g");
                const char *fp = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = call @malloc(64)\n", buf);
                sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp, fmt);
                sb_printf(&e->cur_body_buf, "    call @snprintf(%s, 64, %s, %s)\n", buf, fp, v.reg);
                return (Val){ buf, e->sema->ty_string, false, 0 };
            }
            if (ci_eq(e, nm, "inttostr") && nargs == 1) {
                ensure_libc_extern(e, "malloc", ".proc extern @malloc (%n: i64) : ptr, cc \"c\"");
                ensure_libc_extern(e, "snprintf", ".proc extern @snprintf (%b: ptr, %n: i64, %f: ptr, ...) : i32, cc \"c\", signext");
                Val v = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_i64);
                const char *buf = fresh_reg(e);
                const char *fmt = intern_str_lit(e, "%lld");
                const char *fp = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = call @malloc(32)\n", buf);
                sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp, fmt);
                sb_printf(&e->cur_body_buf, "    call @snprintf(%s, 32, %s, %s)\n", buf, fp, v.reg);
                return (Val){ buf, e->sema->ty_string, false, 0 };
            }
            if (ci_eq(e, nm, "strtodouble") && nargs == 1) {
                ensure_libc_extern(e, "strtod", ".proc extern @strtod (%s: ptr, %e: ptr) : f64, cc \"c\"");
                Val s = emit_expr(e, args->kids[0]);
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = call @strtod(%s, null)\n", r, s.reg);
                return (Val){ r, e->sema->ty_f64, false, 0 };
            }
            if (ci_eq(e, nm, "strtoint") && nargs == 1) {
                ensure_libc_extern(e, "strtol", ".proc extern @strtol (%s: ptr, %e: ptr, %b: i32 signext) : i64, cc \"c\"");
                Val s = emit_expr(e, args->kids[0]);
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = call @strtol(%s, null, 10)\n", r, s.reg);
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
                Val idx = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_i64);
                const char *vp = fresh_reg(e);
                const char *av = fresh_reg(e);
                const char *ep = fresh_reg(e);
                const char *r = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = addr @__boot_argv\n", vp);
                sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align 8\n", av, vp);
                sb_printf(&e->cur_body_buf, "    %s = elem_ptr ptr, %s, %s\n", ep, av, idx.reg);
                sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align 8\n", r, ep);
                return (Val){ r, e->sema->ty_string, false, 0 };
            }
        }
    }

    /* Direct user / extern function call (including Qual(T, meth)) or Indirect call */
    const char *fn_name = mangle_node_name(e, callee);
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
        char rts[128];
        format_pir_type(e, ft->ret, rts, sizeof(rts));
        ret_slot = fresh_reg(e);
        sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                  ret_slot, rts, ft->ret->align ? ft->ret->align : 1);
    }

    const char *arg_regs[64];
    uint32_t out_nargs = 0;
    if (agg_ret) {
        arg_regs[out_nargs++] = ret_slot;
    }

    for (uint32_t i = 0; i < nargs && out_nargs < 64; i++) {
        if (i < ft->nparams) {
            Type *pty = ft->params[i].ty;
            if (pty->kind == TY_SLICE) {
                Val av = emit_expr(e, args->kids[i]);
                if (av.ty->kind == TY_SLICE) {
                    const char *sn = ensure_slice_type(e, pty);
                    const char *tmp = fresh_reg(e);
                    sb_printf(&e->cur_alloca_buf, "    %s = alloca @%s, align %u\n", tmp, sn, e->sema->ptr_bytes);
                    sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %" PRIu64 ", align %u\n",
                              tmp, av.reg, (uint64_t)e->sema->ptr_bytes * 2u, e->sema->ptr_bytes);
                    arg_regs[out_nargs++] = tmp;
                } else if (av.ty->kind == TY_ARRAY) {
                    const char *sn = ensure_slice_type(e, pty);
                    const char *tmp = fresh_reg(e), *f0 = fresh_reg(e), *f1 = fresh_reg(e), *lc = fresh_reg(e);
                    sb_printf(&e->cur_alloca_buf, "    %s = alloca @%s, align %u\n", tmp, sn, e->sema->ptr_bytes);
                    sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", f0, sn, tmp);
                    sb_printf(&e->cur_body_buf, "    store.ptr %s, %s, align %u\n", av.reg, f0, e->sema->ptr_bytes);
                    sb_printf(&e->cur_body_buf, "    %s = const.iptr %" PRId64 "\n", lc, av.ty->arr_len);
                    sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", f1, sn, tmp);
                    sb_printf(&e->cur_body_buf, "    store.iptr %s, %s, align %u\n", lc, f1, e->sema->ptr_bytes);
                    arg_regs[out_nargs++] = tmp;
                } else if (av.ty->kind == TY_STRING) {
                    ensure_libc_extern(e, "strlen", ".proc extern @strlen (%s: ptr) : i64, cc \"c\"");
                    const char *sn = ensure_slice_type(e, pty);
                    const char *tmp = fresh_reg(e), *f0 = fresh_reg(e), *f1 = fresh_reg(e);
                    const char *slen = fresh_reg(e), *slen1 = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = call @strlen(%s)\n", slen, av.reg);
                    sb_printf(&e->cur_body_buf, "    %s = add.i64 %s, 1\n", slen1, slen);
                    Val li = emit_coerce(e, (Val){ slen1, e->sema->ty_i64, false, 0 }, e->sema->ty_iptr_s);
                    sb_printf(&e->cur_alloca_buf, "    %s = alloca @%s, align %u\n", tmp, sn, e->sema->ptr_bytes);
                    sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", f0, sn, tmp);
                    sb_printf(&e->cur_body_buf, "    store.ptr %s, %s, align %u\n", av.reg, f0, e->sema->ptr_bytes);
                    sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", f1, sn, tmp);
                    sb_printf(&e->cur_body_buf, "    store.iptr %s, %s, align %u\n", li.reg, f1, e->sema->ptr_bytes);
                    arg_regs[out_nargs++] = tmp;
                } else {
                    arg_regs[out_nargs++] = av.reg;
                }
            } else if (ft->params[i].by_ref) {
                Val lv = emit_lvalue(e, args->kids[i]);
                arg_regs[out_nargs++] = lv.reg;
            } else if (is_agg_type(pty)) {
                Val av = emit_expr(e, args->kids[i]);
                /* Make a by-value copy on stack for value semantics */
                sema_compute_layout(e->sema, pty);
                char pts[128];
                format_pir_type(e, pty, pts, sizeof(pts));
                const char *tmp = fresh_reg(e);
                sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                          tmp, pts, pty->align ? pty->align : 1);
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
            /* Varargs argument: default C promotions (f32 -> f64; tag i8/i16 signext/zeroext) */
            Val av = emit_expr(e, args->kids[i]);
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
            const char *sn = (t->kind == TY_SLICE)
                             ? ensure_slice_type(e, t)
                             : ensure_slice_type_for_elem(e, e->sema->ty_u8);
            const char *lp = fresh_reg(e);
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", lp, sn, lv.reg);
            sb_printf(&e->cur_body_buf, "    %s = load.iptr %s, align %u\n", r, lp, e->sema->ptr_bytes);
            return emit_coerce(e, (Val){ r, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i64);
        }
        if (t->kind == TY_STRING) {
            ensure_libc_extern(e, "strlen", ".proc extern @strlen (%s: ptr) : i64, cc \"c\"");
            Val sv = emit_expr(e, args->kids[0]);
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = call @strlen(%s)\n", r, sv.reg);
            return (Val){ r, e->sema->ty_i64, false, 0 };
        }
    }
    if ((strcmp(op, "Low") == 0 || strcmp(op, "High") == 0) && nargs == 1) {
        bool is_lo = (strcmp(op, "Low") == 0);
        Node *arg = args->kids[0];
        Type *t = NULL;
        if (arg->kind >= NODE_TY_VOID && arg->kind <= NODE_TY_INFER) {
            t = sema_resolve_type_node(e->sema, arg);
        } else if (arg->kind == NODE_IDENT && arg->nkids > 0) {
            SymEntry *te = sema_lookup(e->sema, arg->kids[0]->tag);
            if (te) t = te->ty;
        }
        if (!t) t = sema_infer_expr(e->sema, arg);
        int64_t val = 0;
        if (t->kind == TY_ARRAY) {
            val = is_lo ? t->arr_lo : (t->arr_lo + t->arr_len - 1);
        } else if (t->kind == TY_INT) {
            if (t->is_signed) {
                if (t->bits == 8) val = is_lo ? -128 : 127;
                else if (t->bits == 16) val = is_lo ? -32768 : 32767;
                else if (t->bits == 32) val = is_lo ? INT32_MIN : INT32_MAX;
                else val = is_lo ? INT64_MIN : INT64_MAX;
            } else {
                if (is_lo) val = 0;
                else if (t->bits == 8) val = 255;
                else if (t->bits == 16) val = 65535;
                else if (t->bits == 32) val = 0xFFFFFFFFLL;
                else val = -1;
            }
        }
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = const.i64 %" PRId64 "\n", r, val);
        return (Val){ r, e->sema->ty_i64, false, 0 };
    }
    if (strcmp(op, "Alloc") == 0 && nargs == 1) {
        ensure_libc_extern(e, "malloc", ".proc extern @malloc (%n: i64) : ptr, cc \"c\"");
        Val sz = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_i64);
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = call @malloc(%s)\n", r, sz.reg);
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
    if (strcmp(op, "IntToStr") == 0 && nargs == 1) {
        ensure_libc_extern(e, "malloc", ".proc extern @malloc (%n: i64) : ptr, cc \"c\"");
        ensure_libc_extern(e, "snprintf", ".proc extern @snprintf (%b: ptr, %n: i64, %f: ptr, ...) : i32, cc \"c\", signext");
        Val v = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_i64);
        const char *buf = fresh_reg(e);
        const char *fmt = intern_str_lit(e, "%lld");
        const char *fp = fresh_reg(e);
        const char *nlen = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = call @malloc(32)\n", buf);
        sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp, fmt);
        sb_printf(&e->cur_body_buf, "    %s = call @snprintf(%s, 32, %s, %s)\n", nlen, buf, fp, v.reg);
        if (is_str_slice_type(e->sema->ty_string)) {
            const char *sn = ensure_slice_type_for_elem(e, e->sema->ty_u8);
            const char *slot = fresh_reg(e), *f0 = fresh_reg(e), *f1 = fresh_reg(e);
            Val li = emit_coerce(e, (Val){ nlen, e->sema->ty_i32, false, 0 }, e->sema->ty_iptr_s);
            sb_printf(&e->cur_alloca_buf, "    %s = alloca @%s, align %u\n", slot, sn, e->sema->ptr_bytes);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", f0, sn, slot);
            sb_printf(&e->cur_body_buf, "    store.ptr %s, %s, align %u\n", buf, f0, e->sema->ptr_bytes);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", f1, sn, slot);
            sb_printf(&e->cur_body_buf, "    store.iptr %s, %s, align %u\n", li.reg, f1, e->sema->ptr_bytes);
            return (Val){ slot, e->sema->ty_string, true, 0 };
        }
        return (Val){ buf, e->sema->ty_string, false, 0 };
    }
    if (strcmp(op, "FloatToStr") == 0 && nargs == 1) {
        ensure_libc_extern(e, "malloc", ".proc extern @malloc (%n: i64) : ptr, cc \"c\"");
        ensure_libc_extern(e, "snprintf", ".proc extern @snprintf (%b: ptr, %n: i64, %f: ptr, ...) : i32, cc \"c\", signext");
        Val v = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_f64);
        const char *buf = fresh_reg(e);
        const char *fmt = intern_str_lit(e, "%g");
        const char *fp = fresh_reg(e);
        const char *nlen = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = call @malloc(64)\n", buf);
        sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", fp, fmt);
        sb_printf(&e->cur_body_buf, "    %s = call @snprintf(%s, 64, %s, %s)\n", nlen, buf, fp, v.reg);
        if (is_str_slice_type(e->sema->ty_string)) {
            const char *sn = ensure_slice_type_for_elem(e, e->sema->ty_u8);
            const char *slot = fresh_reg(e), *f0 = fresh_reg(e), *f1 = fresh_reg(e);
            Val li = emit_coerce(e, (Val){ nlen, e->sema->ty_i32, false, 0 }, e->sema->ty_iptr_s);
            sb_printf(&e->cur_alloca_buf, "    %s = alloca @%s, align %u\n", slot, sn, e->sema->ptr_bytes);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", f0, sn, slot);
            sb_printf(&e->cur_body_buf, "    store.ptr %s, %s, align %u\n", buf, f0, e->sema->ptr_bytes);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", f1, sn, slot);
            sb_printf(&e->cur_body_buf, "    store.iptr %s, %s, align %u\n", li.reg, f1, e->sema->ptr_bytes);
            return (Val){ slot, e->sema->ty_string, true, 0 };
        }
        return (Val){ buf, e->sema->ty_string, false, 0 };
    }
    if (strcmp(op, "StrToInt") == 0 && nargs == 1) {
        ensure_libc_extern(e, "strtol", ".proc extern @strtol (%s: ptr, %e: ptr, %b: i32 signext) : i64, cc \"c\"");
        Val s = emit_expr(e, args->kids[0]);
        const char *sp = s.reg;
        if (is_str_slice_type(s.ty)) {
            const char *sn = ensure_slice_type_for_elem(e, e->sema->ty_u8);
            const char *pp = fresh_reg(e), *pr = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", pp, sn, s.reg);
            sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align %u\n", pr, pp, e->sema->ptr_bytes);
            sp = pr;
        }
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = call @strtol(%s, null, 10)\n", r, sp);
        return (Val){ r, e->sema->ty_i64, false, 0 };
    }
    if (strcmp(op, "StrToFloat") == 0 && nargs == 1) {
        ensure_libc_extern(e, "strtod", ".proc extern @strtod (%s: ptr, %e: ptr) : f64, cc \"c\"");
        Val s = emit_expr(e, args->kids[0]);
        const char *sp = s.reg;
        if (is_str_slice_type(s.ty)) {
            const char *sn = ensure_slice_type_for_elem(e, e->sema->ty_u8);
            const char *pp = fresh_reg(e), *pr = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", pp, sn, s.reg);
            sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align %u\n", pr, pp, e->sema->ptr_bytes);
            sp = pr;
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
        Val idx = emit_coerce(e, emit_expr(e, args->kids[0]), e->sema->ty_i64);
        const char *vp = fresh_reg(e), *av = fresh_reg(e), *ep = fresh_reg(e), *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = addr @__boot_argv\n", vp);
        sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align 8\n", av, vp);
        sb_printf(&e->cur_body_buf, "    %s = elem_ptr ptr, %s, %s\n", ep, av, idx.reg);
        sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align 8\n", r, ep);
        return (Val){ r, e->sema->ty_string, false, 0 };
    }

    fprintf(e->err, "pirboot:%u:%u: error: unknown or invalid intrinsic '%s'\n", n->line, n->col, op);
    e->failed = true;
    return (Val){ "0", e->sema->ty_i32, false, 0 };
}

static void format_pir_float(double v, char *buf, size_t sz) {
    snprintf(buf, sz, "%.17g", v);
    if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E') &&
        strcmp(buf, "nan") != 0 && strcmp(buf, "inf") != 0 && strcmp(buf, "-inf") != 0) {
        size_t len = strlen(buf);
        if (len + 2 < sz) {
            buf[len] = '.';
            buf[len + 1] = '0';
            buf[len + 2] = '\0';
        }
    }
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
        const char *s = (n->kind == NODE_STR) ? n->tag :
                        (n->nkids > 0 && n->kids[0] ? n->kids[0]->tag : "");
        if (!s) s = "";
        const char *sym = intern_str_lit(e, s);
        const char *r = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", r, sym);
        if (is_str_slice_type(e->sema->ty_string)) {
            int64_t slen = (n->kind == NODE_STR && n->ival > 0) ? n->ival :
                           (n->nkids > 0 && n->kids[0] && n->kids[0]->ival > 0 ? n->kids[0]->ival : (int64_t)strlen(s));
            const char *sn = ensure_slice_type_for_elem(e, e->sema->ty_u8);
            const char *slot = fresh_reg(e), *f0 = fresh_reg(e), *f1 = fresh_reg(e);
            const char *lc = fresh_reg(e);
            sb_printf(&e->cur_alloca_buf, "    %s = alloca @%s, align %u\n", slot, sn, e->sema->ptr_bytes);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", f0, sn, slot);
            sb_printf(&e->cur_body_buf, "    store.ptr %s, %s, align %u\n", r, f0, e->sema->ptr_bytes);
            sb_printf(&e->cur_body_buf, "    %s = const.iptr %" PRId64 "\n", lc, slen);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", f1, sn, slot);
            sb_printf(&e->cur_body_buf, "    store.iptr %s, %s, align %u\n", lc, f1, e->sema->ptr_bytes);
            return (Val){ slot, e->sema->ty_string, true, 0 };
        }
        return (Val){ r, e->sema->ty_string, false , 0 };
    }
    case NODE_IDENT: {
        const char *nm = (n->nkids > 0 && n->kids[0]) ? n->kids[0]->tag : "";
        SymEntry *sym = sema_lookup(e->sema, nm);
        if (sym && (sym->kind == SYM_CONST || sym->kind == SYM_ENUM_VAL) && sym->has_const_val) {
            const char *r = fresh_reg(e);
            if (sym->ty->kind == TY_FLOAT) {
                char fbuf[64];
                format_pir_float(sym->const_fval, fbuf, sizeof(fbuf));
                sb_printf(&e->cur_body_buf, "    %s = const.%s %s\n",
                          r, pir_scalar_type(e, sym->ty), fbuf);
            } else if (sym->ty->kind == TY_STRING && sym->const_sval) {
                const char *ssym = intern_str_lit(e, sym->const_sval);
                sb_printf(&e->cur_body_buf, "    %s = addr @%s\n", r, ssym);
                if (is_str_slice_type(sym->ty)) {
                    const char *sn = ensure_slice_type_for_elem(e, e->sema->ty_u8);
                    const char *slot = fresh_reg(e), *f0 = fresh_reg(e), *f1 = fresh_reg(e), *lc = fresh_reg(e);
                    sb_printf(&e->cur_alloca_buf, "    %s = alloca @%s, align %u\n", slot, sn, e->sema->ptr_bytes);
                    sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", f0, sn, slot);
                    sb_printf(&e->cur_body_buf, "    store.ptr %s, %s, align %u\n", r, f0, e->sema->ptr_bytes);
                    sb_printf(&e->cur_body_buf, "    %s = const.iptr %" PRId64 "\n", lc, (int64_t)strlen(sym->const_sval));
                    sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", f1, sn, slot);
                    sb_printf(&e->cur_body_buf, "    store.iptr %s, %s, align %u\n", lc, f1, e->sema->ptr_bytes);
                    return (Val){ slot, sym->ty, true, 0 };
                }
            } else {
                sb_printf(&e->cur_body_buf, "    %s = const.%s %" PRId64 "\n",
                          r, pir_scalar_type(e, sym->ty), sym->const_ival);
            }
            return (Val){ r, sym->ty, false , 0 };
        }
        /* Pascal zero-arg function call without parentheses */
        if (sym && sym->kind == SYM_FUNC && sym->ty && sym->ty->kind == TY_FUNC) {
            if (sym->ty->nparams == 0) {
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
        return emit_load_from_addr(e, lv.reg, lv.ty);
    }
    case NODE_FIELD:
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
    case NODE_TERNARY: {
        Type *res_ty = sema_infer_expr(e->sema, n);
        sema_compute_layout(e->sema, res_ty);
        const char *slot = NULL;
        if (res_ty && res_ty->kind != TY_VOID) {
            char ts[128];
            format_pir_type(e, res_ty, ts, sizeof(ts));
            slot = fresh_reg(e);
            sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                      slot, ts, res_ty->align ? res_ty->align : 1);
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
        char ts[128], ets[160];
        format_pir_type(e, at, ts, sizeof(ts));
        format_elem_ptr_type(e, at->elem, ets, sizeof(ets));
        const char *slot = fresh_reg(e);
        sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                  slot, ts, at->align ? at->align : 1);
        for (uint32_t i = 0; i < nel; i++) {
            Val ev = emit_expr(e, elems->kids[i]);
            const char *ep = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %u\n", ep, ets, slot, i);
            emit_store_to_addr(e, ep, at->elem, ev);
        }
        return (Val){ slot, at, true, 0 };
    }
    case NODE_STRUCT_LIT: {
        Type *st = (n->nkids > 0) ? sema_resolve_type_node(e->sema, n->kids[0]) : e->sema->ty_i32;
        sema_compute_layout(e->sema, st);
        char ts[128];
        format_pir_type(e, st, ts, sizeof(ts));
        const char *slot = fresh_reg(e);
        sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                  slot, ts, st->align ? st->align : 1);
        if (st->size > 0) {
            sb_printf(&e->cur_body_buf, "    memset %s, 0, %" PRIu64 ", align %" PRIu64 "\n",
                      slot, st->size, st->align ? st->align : 1);
        }
        Node *fl = (n->nkids > 1) ? n->kids[1] : NULL;
        if (fl && fl->kind == NODE_LIST && (st->kind == TY_STRUCT || st->kind == TY_UNION)) {
            for (uint32_t i = 0; i < fl->nkids; i++) {
                Node *fi = fl->kids[i];
                if (!fi) continue;
                uint32_t fidx = i;
                Node *val_n = fi;
                if (fi->kind == NODE_FIELD_INIT && fi->nkids >= 2 && fi->kids[0] && fi->kids[0]->tag) {
                    const char *cfn = sema_canon(e->sema, fi->kids[0]->tag);
                    fidx = UINT32_MAX;
                    for (uint32_t k = 0; k < st->nfields; k++) {
                        if (sema_canon(e->sema, st->fields[k].name) == cfn) { fidx = k; break; }
                    }
                    val_n = fi->kids[1];
                }
                if (fidx < st->nfields) {
                    Val fv = emit_expr(e, val_n);
                    const char *fp = fresh_reg(e);
                    sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, %u\n",
                              fp, st->name, slot, st->fields[fidx].index);
                    emit_store_to_addr_align(e, fp, st->fields[fidx].ty, fv, st->is_packed ? 1u : 0u);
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
        char ts[128];
        format_pir_type(e, tt, ts, sizeof(ts));
        const char *slot = fresh_reg(e);
        sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                  slot, ts, tt->align ? tt->align : 1);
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
        const char *sn = ensure_slice_type(e, st);
        Val pv = emit_expr(e, n->kids[1]);
        Val lv = emit_coerce(e, emit_expr(e, n->kids[2]), e->sema->ty_iptr_s);
        const char *slot = fresh_reg(e), *f0 = fresh_reg(e), *f1 = fresh_reg(e);
        sb_printf(&e->cur_alloca_buf, "    %s = alloca @%s, align %u\n", slot, sn, e->sema->ptr_bytes);
        sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", f0, sn, slot);
        sb_printf(&e->cur_body_buf, "    store.ptr %s, %s, align %u\n", pv.reg, f0, e->sema->ptr_bytes);
        sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", f1, sn, slot);
        sb_printf(&e->cur_body_buf, "    store.iptr %s, %s, align %u\n", lv.reg, f1, e->sema->ptr_bytes);
        return (Val){ slot, st, true, 0 };
    }
    case NODE_SLICE_EXPR: {
        Type *bt = sema_infer_expr(e->sema, n->kids[0]);
        Type *et = (bt && (bt->kind == TY_ARRAY || bt->kind == TY_SLICE || bt->kind == TY_PTR) && bt->elem)
                   ? bt->elem : e->sema->ty_u8;
        Type *st = sema_make_slice(e->sema, et);
        const char *sn = ensure_slice_type(e, st);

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
            const char *bsn = (bt->kind == TY_SLICE)
                              ? ensure_slice_type(e, bt)
                              : ensure_slice_type_for_elem(e, e->sema->ty_u8);
            const char *pp = fresh_reg(e), *pr = fresh_reg(e);
            const char *lp = fresh_reg(e), *lr = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", pp, bsn, bv.reg);
            sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align %u\n", pr, pp, e->sema->ptr_bytes);
            sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", lp, bsn, bv.reg);
            sb_printf(&e->cur_body_buf, "    %s = load.iptr %s, align %u\n", lr, lp, e->sema->ptr_bytes);
            base_ptr = pr;
            full_len_i64 = emit_coerce(e, (Val){ lr, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i64).reg;
        } else if (bt && bt->kind == TY_STRING) {
            ensure_libc_extern(e, "strlen", ".proc extern @strlen (%s: ptr) : i64, cc \"c\"");
            Val bv = emit_expr(e, n->kids[0]);
            base_ptr = bv.reg;
            const char *lr = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = call @strlen(%s)\n", lr, bv.reg);
            full_len_i64 = lr;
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

        char ets[160];
        format_elem_ptr_type(e, et, ets, sizeof(ets));
        const char *new_ptr = fresh_reg(e);
        const char *new_len = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %s\n", new_ptr, ets, base_ptr, lo_reg);
        sb_printf(&e->cur_body_buf, "    %s = sub.i64 %s, %s\n", new_len, hi_reg, lo_reg);
        Val new_len_iptr = emit_coerce(e, (Val){ new_len, e->sema->ty_i64, false, 0 }, e->sema->ty_iptr_s);
        const char *slot = fresh_reg(e), *f0 = fresh_reg(e), *f1 = fresh_reg(e);
        sb_printf(&e->cur_alloca_buf, "    %s = alloca @%s, align %u\n", slot, sn, e->sema->ptr_bytes);
        sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", f0, sn, slot);
        sb_printf(&e->cur_body_buf, "    store.ptr %s, %s, align %u\n", new_ptr, f0, e->sema->ptr_bytes);
        sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", f1, sn, slot);
        sb_printf(&e->cur_body_buf, "    store.iptr %s, %s, align %u\n", new_len_iptr.reg, f1, e->sema->ptr_bytes);
        return (Val){ slot, st, true, 0 };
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

        /* Short-circuit LogAnd / LogOr on Boolean operands */
        Type *lt_peek = sema_infer_expr(e->sema, n->kids[1]);
        Type *rt_peek = sema_infer_expr(e->sema, n->kids[2]);
        if ((strcmp(op, "LogAnd") == 0 || strcmp(op, "LogOr") == 0) &&
            lt_peek && lt_peek->kind == TY_BOOL && rt_peek && rt_peek->kind == TY_BOOL) {
            bool is_and = (strcmp(op, "LogAnd") == 0);
            const char *res_slot = fresh_reg(e);
            sb_printf(&e->cur_alloca_buf, "    %s = alloca i8, align 1\n", res_slot);
            Val lv = emit_coerce(e, emit_expr(e, n->kids[1]), e->sema->ty_bool);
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
            sb_printf(&e->cur_body_buf, "    store.i8 %s, %s, align 1\n", rv.reg, res_slot);
            sb_printf(&e->cur_body_buf, "    jmp L%u\n", end_blk);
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
            if (is_str_slice_type(lv.ty)) {
                ensure_libc_extern(e, "memcmp", ".proc extern @memcmp (%a: ptr, %b: ptr, %n: i64) : i32, cc \"c\", signext");
                const char *sn = ensure_slice_type_for_elem(e, e->sema->ty_u8);
                const char *ap_p = fresh_reg(e), *ap = fresh_reg(e);
                const char *al_p = fresh_reg(e), *al = fresh_reg(e);
                const char *bp_p = fresh_reg(e), *bp = fresh_reg(e);
                const char *bl_p = fresh_reg(e), *bl = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", ap_p, sn, lv.reg);
                sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align %u\n", ap, ap_p, e->sema->ptr_bytes);
                sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", al_p, sn, lv.reg);
                sb_printf(&e->cur_body_buf, "    %s = load.iptr %s, align %u\n", al, al_p, e->sema->ptr_bytes);
                sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 0\n", bp_p, sn, rv.reg);
                sb_printf(&e->cur_body_buf, "    %s = load.ptr %s, align %u\n", bp, bp_p, e->sema->ptr_bytes);
                sb_printf(&e->cur_body_buf, "    %s = field_ptr @%s, %s, 1\n", bl_p, sn, rv.reg);
                sb_printf(&e->cur_body_buf, "    %s = load.iptr %s, align %u\n", bl, bl_p, e->sema->ptr_bytes);
                Val al64 = emit_coerce(e, (Val){ al, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i64);
                Val bl64 = emit_coerce(e, (Val){ bl, e->sema->ty_iptr_s, false, 0 }, e->sema->ty_i64);
                const char *ml = fresh_reg(e), *mc = fresh_reg(e);
                const char *eq_mc = fresh_reg(e), *ldiff = fresh_reg(e), *ldiff32 = fresh_reg(e), *cmpv = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = min_s.i64 %s, %s\n", ml, al64.reg, bl64.reg);
                sb_printf(&e->cur_body_buf, "    %s = call @memcmp(%s, %s, %s)\n", mc, ap, bp, ml);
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

        /* Pointer arithmetic: p + k, p - k */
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
            char et_s[160];
            format_elem_ptr_type(e, el, et_s, sizeof(et_s));
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %s\n", r, et_s, lv.reg, idx_reg);
            return (Val){ r, lv.ty, false , 0 };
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

        /* Float division `/` always promotes to f64 */
        if (strcmp(op, "FDiv") == 0) {
            Val lc = emit_coerce(e, lv, e->sema->ty_f64);
            Val rc = emit_coerce(e, rv, e->sema->ty_f64);
            const char *r = fresh_reg(e);
            sb_printf(&e->cur_body_buf, "    %s = fdiv.f64 %s, %s\n", r, lc.reg, rc.reg);
            return (Val){ r, e->sema->ty_f64, false , 0 };
        }

        Type *ct = sema_common_arith_type(e->sema, lv.ty, rv.ty);
        Val lc = emit_coerce(e, lv, ct);
        Val rc = emit_coerce(e, rv, ct);
        const char *pt = pir_scalar_type(e, ct);
        const char *r = fresh_reg(e);

        /* Comparisons */
        if (strcmp(op, "Eq") == 0 || strcmp(op, "Ne") == 0 ||
            strcmp(op, "Lt") == 0 || strcmp(op, "Le") == 0 ||
            strcmp(op, "Gt") == 0 || strcmp(op, "Ge") == 0) {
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
            return (Val){ r, e->sema->ty_bool, false , 0 };
        }

        /* Floating-point arithmetic */
        if (ct->kind == TY_FLOAT) {
            const char *fop = "fadd";
            if (strcmp(op, "Sub") == 0) fop = "fsub";
            else if (strcmp(op, "Mul") == 0) fop = "fmul";
            else if (strcmp(op, "Div") == 0) fop = "fdiv";
            sb_printf(&e->cur_body_buf, "    %s = %s.%s %s, %s\n", r, fop, pt, lc.reg, rc.reg);
            return (Val){ r, ct, false , 0 };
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
        } else if (strcmp(op, "BitAnd") == 0 || strcmp(op, "LogAnd") == 0) {
            sb_printf(&e->cur_body_buf, "    %s = and.%s %s, %s\n", r, pt, lc.reg, rc.reg);
        } else if (strcmp(op, "BitOr") == 0 || strcmp(op, "LogOr") == 0) {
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
        }
        return (Val){ r, ct, false , 0 };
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
    for (uint32_t i = saved_ndefers; i > target_count; i--) {
        Node *st = e->defers[i - 1].stmt;
        /* Temporarily set ndefers so nested returns inside defer don't recurse infinitely */
        e->ndefers = i - 1;
        emit_stmt(e, st);
    }
    e->ndefers = saved_ndefers;
}

static void emit_stmt(PirEmit *e, Node *n) {
    if (!n || n->kind == NODE_NOP || n->kind == NODE_NONE || e->block_terminated) return;

    switch ((int)n->kind) {
    case NODE_LIST:
        for (uint32_t i = 0; i < n->nkids; i++) {
            if (e->block_terminated) break;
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
        if (n->nkids > 0 && n->kids[0] && e->ndefers < 128) {
            e->defers[e->ndefers].stmt = n->kids[0];
            e->defers[e->ndefers].scope_depth = e->scope_depth;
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
        }

        bool direct_arr = (has_init && explicit_vt && explicit_vt->kind == TY_ARRAY &&
                           init->kind == NODE_ARRAY_LIT);
        bool direct_tup = (has_init && explicit_vt && explicit_vt->kind == TY_STRUCT &&
                           init->kind == NODE_TUPLE_LIT);

        Val iv = { "0", NULL, false, 0 };
        if (has_init && !direct_arr && !direct_tup) iv = emit_expr(e, init);

        Type *vt = explicit_vt ? explicit_vt : ((has_init && iv.ty) ? iv.ty : e->sema->ty_i32);
        sema_compute_layout(e->sema, vt);
        char ts[128];
        format_pir_type(e, vt, ts, sizeof(ts));
        const char *slot = fresh_reg(e);
        sb_printf(&e->cur_alloca_buf, "    %s = alloca %s, align %" PRIu64 "\n",
                  slot, ts, vt->align ? vt->align : 1);

        if (direct_arr) {
            if (vt->size > 0) {
                sb_printf(&e->cur_body_buf, "    memset %s, 0, %" PRIu64 ", align %" PRIu64 "\n",
                          slot, vt->size, vt->align ? vt->align : 1);
            }
            Node *elems = (init->nkids > 0) ? init->kids[0] : NULL;
            uint32_t nel = (elems && elems->kind == NODE_LIST) ? elems->nkids : 0;
            char ets[160];
            format_elem_ptr_type(e, vt->elem, ets, sizeof(ets));
            for (uint32_t i = 0; i < nel && (int64_t)i < vt->arr_len; i++) {
                Val ev = emit_expr(e, elems->kids[i]);
                const char *ep = fresh_reg(e);
                sb_printf(&e->cur_body_buf, "    %s = elem_ptr %s, %s, %u\n", ep, ets, slot, i);
                emit_store_to_addr(e, ep, vt->elem, ev);
            }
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
        uint32_t cond_b = fresh_blk(e);
        uint32_t body_b = fresh_blk(e);
        uint32_t exit_b = fresh_blk(e);
        sb_printf(&e->cur_body_buf, "    jmp L%u\n", cond_b);

        emit_label(e, cond_b);
        Val cond = emit_coerce(e, emit_expr(e, n->kids[0]), e->sema->ty_bool);
        sb_printf(&e->cur_body_buf, "    br %s, L%u, L%u\n", cond.reg, body_b, exit_b);

        if (e->nloops < 64) {
            e->loops[e->nloops].label = NULL;
            e->loops[e->nloops].is_loop = true;
            e->loops[e->nloops].break_blk = exit_b;
            e->loops[e->nloops].cont_blk = cond_b;
            e->loops[e->nloops].defer_base = e->ndefers;
            e->nloops++;
        }
        emit_label(e, body_b);
        emit_stmt(e, n->kids[1]);
        if (!e->block_terminated) sb_printf(&e->cur_body_buf, "    jmp L%u\n", cond_b);
        if (e->nloops > 0) e->nloops--;

        emit_label(e, exit_b);
        break;
    }

    case NODE_LABELED: {
        const char *lbl = (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) ? n->kids[0]->tag : NULL;
        Node *body = (n->nkids > 1) ? n->kids[1] : NULL;
        if (!body) break;
        if (body->kind == NODE_WHILE) {
            uint32_t cond_b = fresh_blk(e);
            uint32_t body_b = fresh_blk(e);
            uint32_t exit_b = fresh_blk(e);
            sb_printf(&e->cur_body_buf, "    jmp L%u\n", cond_b);

            emit_label(e, cond_b);
            Val cond = emit_coerce(e, emit_expr(e, body->kids[0]), e->sema->ty_bool);
            sb_printf(&e->cur_body_buf, "    br %s, L%u, L%u\n", cond.reg, body_b, exit_b);

            if (e->nloops < 64) {
                e->loops[e->nloops].label = lbl;
                e->loops[e->nloops].is_loop = true;
                e->loops[e->nloops].break_blk = exit_b;
                e->loops[e->nloops].cont_blk = cond_b;
                e->loops[e->nloops].defer_base = e->ndefers;
                e->nloops++;
            }
            emit_label(e, body_b);
            emit_stmt(e, body->kids[1]);
            if (!e->block_terminated) sb_printf(&e->cur_body_buf, "    jmp L%u\n", cond_b);
            if (e->nloops > 0) e->nloops--;

            emit_label(e, exit_b);
        } else {
            uint32_t exit_b = fresh_blk(e);
            if (e->nloops < 64) {
                e->loops[e->nloops].label = lbl;
                e->loops[e->nloops].is_loop = false;
                e->loops[e->nloops].break_blk = exit_b;
                e->loops[e->nloops].cont_blk = 0;
                e->loops[e->nloops].defer_base = e->ndefers;
                e->nloops++;
            }
            emit_stmt(e, body);
            if (!e->block_terminated) sb_printf(&e->cur_body_buf, "    jmp L%u\n", exit_b);
            if (e->nloops > 0) e->nloops--;
            emit_label(e, exit_b);
        }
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
            } else if (e->loops[i].is_loop) {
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
        sb_printf(&e->cur_body_buf, "    jmp L%u\n", lt.break_blk);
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
        sb_printf(&e->cur_body_buf, "    jmp L%u\n", lt.cont_blk);
        e->block_terminated = true;
        break;
    }

    case NODE_TRY: {
        uint32_t catch_b = fresh_blk(e);
        uint32_t end_b = fresh_blk(e);
        const char *exn_name = (n->nkids > 1 && n->kids[1] && n->kids[1]->kind != NODE_NONE && n->kids[1]->tag)
                               ? n->kids[1]->tag : NULL;

        uint32_t try_defer_base = e->ndefers;
        if (e->ncatches < 32) {
            e->catches[e->ncatches].catch_blk = catch_b;
            e->catches[e->ncatches].defer_base = try_defer_base;
            e->ncatches++;
        }
        if (n->nkids > 0 && n->kids[0]) {
            emit_stmt(e, n->kids[0]);
        }
        if (!e->block_terminated && e->ndefers > try_defer_base) {
            emit_defers_down_to(e, try_defer_base);
        }
        e->ndefers = try_defer_base;
        bool try_term = e->block_terminated;
        if (!try_term) sb_printf(&e->cur_body_buf, "    jmp L%u\n", end_b);
        if (e->ncatches > 0) e->ncatches--;

        const char *exn_reg = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "L%u (%s: ptr):\n", catch_b, exn_reg);
        e->block_terminated = false;

        sema_push_scope(e->sema);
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
        bool catch_term = e->block_terminated;
        if (!catch_term) sb_printf(&e->cur_body_buf, "    jmp L%u\n", end_b);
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

        /* String case -> chained strcmp if-else; integer/enum -> native PIR switch */
        if (scrut.ty->kind == TY_STRING) {
            ensure_libc_extern(e, "strcmp", ".proc extern @strcmp (%a: ptr, %b: ptr) : i32, cc \"c\", signext");
            uint32_t end_b = fresh_blk(e);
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
                            const char *c = fresh_reg(e);
                            const char *eq = fresh_reg(e);
                            uint32_t chk_next = (k + 1 < pats->nkids) ? fresh_blk(e) : next_b;
                            sb_printf(&e->cur_body_buf, "    %s = call @strcmp(%s, %s)\n", c, scrut.reg, pv.reg);
                            sb_printf(&e->cur_body_buf, "    %s = cmp_eq.i32 %s, 0\n", eq, c);
                            sb_printf(&e->cur_body_buf, "    br %s, L%u, L%u\n", eq, body_b, chk_next);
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
            emit_label(e, end_b);
            break;
        }

        Val sv = emit_coerce(e, scrut, e->sema->ty_i64);
        uint32_t def_b = fresh_blk(e);
        uint32_t end_b = fresh_blk(e);
        uint32_t arm_blks[128];
        for (uint32_t i = 0; i < narms && i < 128; i++) arm_blks[i] = fresh_blk(e);

        sb_printf(&e->cur_body_buf, "    switch.i64 %s, L%u\n", sv.reg, def_b);
        for (uint32_t i = 0; i < narms && i < 128; i++) {
            Node *arm = arms->kids[i];
            if (!arm || arm->kind != NODE_CASE_ARM) continue;
            Node *pats = arm->kids[0];
            if (!pats || pats->kind != NODE_LIST) continue;
            for (uint32_t k = 0; k < pats->nkids; k++) {
                Node *pt = pats->kids[k];
                if (!pt) continue;
                if (pt->kind == NODE_CASE_VAL && pt->nkids > 0) {
                    int64_t cv = 0;
                    if (sema_eval_const_int(e->sema, pt->kids[0], &cv)) {
                        sb_printf(&e->cur_body_buf, "        .case %" PRId64 ", L%u\n", cv, arm_blks[i]);
                    }
                } else if (pt->kind == NODE_CASE_RANGE && pt->nkids >= 2) {
                    int64_t lo = 0, hi = 0;
                    if (sema_eval_const_int(e->sema, pt->kids[0], &lo) &&
                        sema_eval_const_int(e->sema, pt->kids[1], &hi)) {
                        sb_printf(&e->cur_body_buf, "        .range_s %" PRId64 ", %" PRId64 ", L%u\n",
                                  lo, hi, arm_blks[i]);
                    }
                }
            }
        }
        sb_printf(&e->cur_body_buf, "    .endswitch\n");

        for (uint32_t i = 0; i < narms && i < 128; i++) {
            Node *arm = arms->kids[i];
            if (!arm || arm->kind != NODE_CASE_ARM) continue;
            emit_label(e, arm_blks[i]);
            emit_stmt(e, arm->kids[1]);
            if (!e->block_terminated) sb_printf(&e->cur_body_buf, "    jmp L%u\n", end_b);
        }

        emit_label(e, def_b);
        if (def && def->kind != NODE_NOP && def->kind != NODE_NONE) {
            emit_stmt(e, def);
        }
        if (!e->block_terminated) sb_printf(&e->cur_body_buf, "    jmp L%u\n", end_b);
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
            sb_printf(&e->cur_body_buf, "    ret\n");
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
        emit_defers_down_to(e, 0);
        if (e->cur_ret_is_agg) {
            if (has_val && e->cur_ret_ty->size > 0) {
                sb_printf(&e->cur_body_buf, "    memcpy %s, %s, %" PRIu64 ", align %" PRIu64 "\n",
                          e->cur_ret_buf_reg, rv.reg, e->cur_ret_ty->size,
                          e->cur_ret_ty->align ? e->cur_ret_ty->align : 1);
            }
            sb_printf(&e->cur_body_buf, "    ret\n");
        } else if (e->cur_ret_ty && e->cur_ret_ty->kind != TY_VOID) {
            if (has_val) {
                sb_printf(&e->cur_body_buf, "    ret %s\n", rv.reg);
            } else {
                const char *pt = pir_scalar_type(e, e->cur_ret_ty);
                if (e->cur_ret_ty->kind == TY_PTR || e->cur_ret_ty->kind == TY_STRING) {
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
                char fs[128];
                format_pir_type(e, st->fields[k].ty, fs, sizeof(fs));
                sb_printf(&line, "    .field %s\n", fs);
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

static void emit_globals_and_externs(PirEmit *e, Node *decls) {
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
            if (link_kw[0] != '\0') {
                ge->pir_name = intern_s(&e->spec->intern, ge->orig_name);
            } else {
                char gname[128];
                snprintf(gname, sizeof(gname), "g_%s", ge->orig_name);
                ge->pir_name = intern_s(&e->spec->intern, gname);
            }
            sema_compute_layout(e->sema, ge->ty);
            char ts[128];
            format_pir_type(e, ge->ty, ts, sizeof(ts));
            uint64_t al = ge->ty->align ? ge->ty->align : 1;
            const char *seg_dir = ge->is_const ? ".rodata" : ".data";
            Node *init = (d->nkids > 2 && d->kids[2] && d->kids[2]->kind != NODE_NONE) ? d->kids[2] : NULL;
            if (is_extern_g) {
                sb_printf(&e->externs_buf, "%s extern @%s, %s, align %" PRIu64 "\n",
                          seg_dir, ge->pir_name, ts, al);
            } else if (ge->ty->kind == TY_ARRAY && init && init->kind == NODE_ARRAY_LIT &&
                       init->nkids > 0 && init->kids[0] && init->kids[0]->kind == NODE_LIST &&
                       !is_agg_type(ge->ty->elem)) {
                Node *els = init->kids[0];
                const char *ept = pir_scalar_type(e, ge->ty->elem);
                int64_t total = ge->ty->arr_len;
                if (total <= 0) {
                    sb_printf(&e->data_buf, "%s %s@%s, %s, align %" PRIu64 "\n    .zero\n.enddata\n",
                              seg_dir, link_kw, ge->pir_name, ts, al);
                } else {
                    /* Buffer elements first so intern_str_lit emits string literals before this global. */
                    StrBuf item_buf;
                    sb_init(&item_buf);
                    sb_printf(&item_buf, "%s %s@%s, align %" PRIu64 "\n    .%s ",
                              seg_dir, link_kw, ge->pir_name, al, ept);
                    for (int64_t k = 0; k < total; k++) {
                        if (k > 0) sb_printf(&item_buf, ", ");
                        Node *en = ((uint32_t)k < els->nkids) ? els->kids[k] : NULL;
                        if (ge->ty->elem->kind == TY_FLOAT) {
                            double fv = 0.0;
                            if (en && en->kind == NODE_LIT_FLOAT && en->nkids > 0 && en->kids[0]) fv = en->kids[0]->fval;
                            else if (en && en->kind == NODE_FLOAT) fv = en->fval;
                            else { int64_t iv = 0; if (en && sema_eval_const_int(e->sema, en, &iv)) fv = (double)iv; }
                            char fbuf[64]; format_pir_float(fv, fbuf, sizeof(fbuf));
                            sb_printf(&item_buf, "%s", fbuf);
                        } else if (ge->ty->elem->kind == TY_STRING && en &&
                                   (en->kind == NODE_LIT_STR || en->kind == NODE_STR)) {
                            const char *st = (en->kind == NODE_STR) ? en->tag :
                                             (en->nkids > 0 && en->kids[0] ? en->kids[0]->tag : "");
                            const char *ss = intern_str_lit(e, st);
                            sb_printf(&item_buf, "@%s", ss);
                        } else if (ge->ty->elem->kind == TY_PTR || ge->ty->elem->kind == TY_STRING ||
                                   ge->ty->elem->kind == TY_FUNC) {
                            int64_t iv = 0;
                            if (en && sema_eval_const_int(e->sema, en, &iv) && iv != 0) {
                                sb_printf(&item_buf, "%" PRId64, iv);
                            } else {
                                sb_printf(&item_buf, "null");
                            }
                        } else {
                            int64_t iv = 0;
                            if (en) (void)sema_eval_const_int(e->sema, en, &iv);
                            sb_printf(&item_buf, "%" PRId64, iv);
                        }
                    }
                    sb_printf(&item_buf, "\n.enddata\n");
                    sb_printf(&e->data_buf, "%s", item_buf.data);
                    sb_free(&item_buf);
                }
            } else if (is_agg_type(ge->ty)) {
                sb_printf(&e->data_buf, "%s %s@%s, %s, align %" PRIu64 "\n    .zero\n.enddata\n",
                          seg_dir, link_kw, ge->pir_name, ts, al);
            } else if (ge->ty->kind == TY_STRING && init &&
                       (init->kind == NODE_LIT_STR || init->kind == NODE_STR)) {
                const char *st = (init->kind == NODE_STR) ? init->tag :
                                 (init->nkids > 0 && init->kids[0] ? init->kids[0]->tag : "");
                const char *ss = intern_str_lit(e, st);
                sb_printf(&e->data_buf, "%s %s@%s, ptr, align %" PRIu64 "\n    .ptr @%s\n.enddata\n",
                          seg_dir, link_kw, ge->pir_name, al, ss);
            } else if (ge->ty->kind == TY_PTR || ge->ty->kind == TY_STRING || ge->ty->kind == TY_FUNC) {
                sb_printf(&e->data_buf, "%s %s@%s, ptr, align %" PRIu64 "\n    .ptr null\n.enddata\n",
                          seg_dir, link_kw, ge->pir_name, al);
            } else if (ge->ty->kind == TY_FLOAT) {
                double fv = 0.0;
                if (init) {
                    if (init->kind == NODE_LIT_FLOAT && init->nkids > 0 && init->kids[0]) fv = init->kids[0]->fval;
                    else if (init->kind == NODE_FLOAT) fv = init->fval;
                    else if (init->kind == NODE_UNOP && init->nkids >= 2 && init->kids[0] &&
                             strcmp(init->kids[0]->tag, "Neg") == 0 && init->kids[1] &&
                             init->kids[1]->kind == NODE_LIT_FLOAT && init->kids[1]->nkids > 0) {
                        fv = -init->kids[1]->kids[0]->fval;
                    } else {
                        int64_t iv = 0;
                        if (sema_eval_const_int(e->sema, init, &iv)) fv = (double)iv;
                    }
                }
                char fbuf[64];
                format_pir_float(fv, fbuf, sizeof(fbuf));
                sb_printf(&e->data_buf, "%s %s@%s, %s, align %" PRIu64 "\n    .%s %s\n.enddata\n",
                          seg_dir, link_kw, ge->pir_name, ts, al, ts, fbuf);
            } else {
                int64_t init_v = 0;
                if (init) (void)sema_eval_const_int(e->sema, init, &init_v);
                sb_printf(&e->data_buf, "%s %s@%s, %s, align %" PRIu64 "\n    .%s %" PRId64 "\n.enddata\n",
                          seg_dir, link_kw, ge->pir_name, ts, al, ts, init_v);
            }
        } else if (d->kind == NODE_EXTERN && d->nkids >= 4 && d->kids[0]) {
            const char *fname = mangle_node_name(e, d->kids[0]);
            SymEntry *fe = sema_lookup_global(e->sema, fname);
            if (!fe || !fe->ty || fe->ty->kind != TY_FUNC) continue;
            if (has_extern_sym(e, fe->pir_name)) continue;
            mark_extern_sym(e, fe->pir_name);

            Type *ft = fe->ty;
            bool agg_ret = is_agg_type(ft->ret);
            bool is_c_abi = (ft->cc != CC_INTERNAL);
            sb_printf(&e->externs_buf, ".proc extern @%s (", fe->pir_name);
            uint32_t pidx = 0;
            if (agg_ret) {
                if (is_c_abi) {
                    char rts[128];
                    format_pir_type(e, ft->ret, rts, sizeof(rts));
                    sb_printf(&e->externs_buf, "%%__ret: retbuf(%s)", rts);
                } else {
                    sb_printf(&e->externs_buf, "%%__ret: ptr");
                }
                pidx++;
            }
            for (uint32_t k = 0; k < ft->nparams; k++) {
                if (pidx++ > 0) sb_printf(&e->externs_buf, ", ");
                if (ft->params[k].by_ref) {
                    sb_printf(&e->externs_buf, "%%p%u: ptr", k);
                } else if (is_agg_type(ft->params[k].ty)) {
                    if (is_c_abi) {
                        char pts[128];
                        format_pir_type(e, ft->params[k].ty, pts, sizeof(pts));
                        sb_printf(&e->externs_buf, "%%p%u: byval(%s)", k, pts);
                    } else {
                        sb_printf(&e->externs_buf, "%%p%u: ptr", k);
                    }
                } else {
                    sb_printf(&e->externs_buf, "%%p%u: %s%s", k, pir_scalar_type(e, ft->params[k].ty),
                              is_c_abi ? cabi_param_ext_attr(ft->params[k].ty) : "");
                }
            }
            if (ft->is_varargs) {
                if (pidx > 0) sb_printf(&e->externs_buf, ", ");
                sb_printf(&e->externs_buf, "...");
            }
            sb_printf(&e->externs_buf, ") : %s, cc \"%s\"%s\n",
                      agg_ret ? "void" : pir_scalar_type(e, ft->ret),
                      is_c_abi ? "c" : "internal",
                      (!agg_ret && is_c_abi) ? cabi_ret_ext_attr(ft->ret) : "");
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
    const char *fname = mangle_node_name(e, fn->kids[0]);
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
    sb_printf(&e->funcs_buf, ".proc %s@%s (", is_export ? "export " : "", fe->pir_name);
    uint32_t pidx = 0;
    if (synth_main_args) {
        sb_printf(&e->funcs_buf, "%%__argc: i32%s, %%__argv: ptr",
                  is_c_abi ? " signext" : "");
        pidx = 2;
    }
    if (e->cur_ret_is_agg) {
        if (is_c_abi) {
            char rts[128];
            format_pir_type(e, ft->ret, rts, sizeof(rts));
            sb_printf(&e->funcs_buf, "%%__ret: retbuf(%s)", rts);
        } else {
            sb_printf(&e->funcs_buf, "%%__ret: ptr");
        }
        pidx++;
    }
    for (uint32_t k = 0; k < ft->nparams; k++) {
        if (pidx++ > 0) sb_printf(&e->funcs_buf, ", ");
        char pname[64];
        snprintf(pname, sizeof(pname), "%%arg_%u", k);
        const char *ipname = intern_s(&e->spec->intern, pname);
        Type *pty = ft->params[k].ty;

        if (ft->params[k].by_ref) {
            sb_printf(&e->funcs_buf, "%s: ptr", ipname);
            SymEntry *pe = sema_define(e->sema, ft->params[k].name, SYM_PARAM, pty);
            pe->is_byref = true;
            pe->pir_name = ipname;
        } else if (is_agg_type(pty)) {
            if (is_c_abi) {
                char pts[128];
                format_pir_type(e, pty, pts, sizeof(pts));
                sb_printf(&e->funcs_buf, "%s: byval(%s)", ipname, pts);
            } else {
                sb_printf(&e->funcs_buf, "%s: ptr", ipname);
            }
            SymEntry *pe = sema_define(e->sema, ft->params[k].name, SYM_PARAM, pty);
            pe->pir_name = ipname;
        } else {
            sb_printf(&e->funcs_buf, "%s: %s%s", ipname, pir_scalar_type(e, pty),
                      is_c_abi ? cabi_param_ext_attr(pty) : "");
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
    sb_printf(&e->funcs_buf, ") : %s, cc \"%s\"%s\nentry:\n",
              e->cur_ret_is_agg ? "void" : pir_scalar_type(e, ft->ret),
              is_c_abi ? "c" : "internal",
              (!e->cur_ret_is_agg && is_c_abi) ? cabi_ret_ext_attr(ft->ret) : "");

    if (synth_main_args) {
        const char *acp = fresh_reg(e);
        const char *avp = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = addr @__boot_argc\n", acp);
        sb_printf(&e->cur_body_buf, "    store.i32 %%__argc, %s, align 4\n", acp);
        sb_printf(&e->cur_body_buf, "    %s = addr @__boot_argv\n", avp);
        sb_printf(&e->cur_body_buf, "    store.ptr %%__argv, %s, align 8\n", avp);
    } else if (e->uses_cli_args && strcmp(fe->pir_name, "main") == 0 && ft->nparams >= 2) {
        const char *acp = fresh_reg(e);
        const char *avp = fresh_reg(e);
        sb_printf(&e->cur_body_buf, "    %s = addr @__boot_argc\n", acp);
        sb_printf(&e->cur_body_buf, "    store.i32 %%arg_0, %s, align 4\n", acp);
        sb_printf(&e->cur_body_buf, "    %s = addr @__boot_argv\n", avp);
        sb_printf(&e->cur_body_buf, "    store.ptr %%arg_1, %s, align 8\n", avp);
    }

    if (fn->nkids > 3 && fn->kids[3]) {
        emit_stmt(e, fn->kids[3]);
    }

    if (!e->block_terminated) {
        emit_defers_down_to(e, 0);
        if (e->cur_ret_is_agg || !ft->ret || ft->ret->kind == TY_VOID) {
            sb_printf(&e->cur_body_buf, "    ret\n");
        } else if (ft->ret->kind == TY_PTR || ft->ret->kind == TY_STRING) {
            sb_printf(&e->cur_body_buf, "    ret null\n");
        } else if (ft->ret->kind == TY_FLOAT) {
            sb_printf(&e->cur_body_buf, "    ret 0.0\n");
        } else {
            sb_printf(&e->cur_body_buf, "    ret 0\n");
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
        sb_printf(&e.data_buf, ".data @__boot_argv, ptr, align 8\n    .ptr null\n.enddata\n");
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
