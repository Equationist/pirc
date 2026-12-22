/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "ir/ir.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common/symset.h"
#include "lower/lower.h"
#include "target/target.h"

/* =========================================================================
 * Helpers: String / Symbol / Map Utilities
 * ========================================================================= */

static bool triple_is_concrete(const char *t) {
    return t != NULL && t[0] != '\0' && strcmp(t, "generic") != 0;
}

static const char *dup_str_opt(PirArena *arena, const char *s) {
    return s ? pir_arena_strdup(arena, s) : NULL;
}

static void symmap_set(PirSymMap *m, const char *key, uint32_t val) {
    if (!key) return;
    if (m->cap == 0u || m->len >= m->cap / 2u) {
        pir_symmap_grow(m);
    }
    uint32_t mask = m->cap - 1u;
    uint32_t idx  = pir_fnv1a_str(key) & mask;
    while (m->keys[idx]) {
        if (strcmp(m->keys[idx], key) == 0) {
            m->vals[idx] = val;
            return;
        }
        idx = (idx + 1u) & mask;
    }
    m->keys[idx] = key;
    m->vals[idx] = val;
    m->len++;
}

static bool symmap_get_valid(const PirSymMap *m, const char *key, uint32_t *out_val) {
    uint32_t v = PIR_INVALID_ID;
    if (!pir_symmap_get(m, key, &v) || v == PIR_INVALID_ID) {
        return false;
    }
    if (out_val) *out_val = v;
    return true;
}

/* Check exact and raw-symbol emitted-name collision against used_syms. */
static bool sym_name_in_use(const PirSymSet *used, const char *name) {
    if (!name) return false;
    if (pir_symset_contains(used, name)) return true;
    /* Guard against @raw"_x" vs @x (Mach-O) and @raw"x" vs @x (ELF/COFF). */
    size_t len = strlen(name);
    if (pir_sym_is_raw(name)) {
        if (pir_symset_contains(used, name + 1)) return true;
        if (name[1] == '_' && pir_symset_contains(used, name + 2)) return true;
    } else if (len < 240u) {
        char buf[256];
        buf[0] = PIR_RAW_SYM_PREFIX;
        memcpy(buf + 1, name, len + 1u);
        if (pir_symset_contains(used, buf)) return true;
        buf[1] = '_';
        memcpy(buf + 2, name, len + 1u);
        if (pir_symset_contains(used, buf)) return true;
    }
    return false;
}

static const char *make_unique_mangled_name(PirArena *arena, PirSymSet *used,
                                            const char *base, uint32_t tu_index,
                                            const char *tag) {
    if (!base) base = "anon";
    bool is_raw = pir_sym_is_raw(base);
    const char *core = is_raw ? (base + 1) : base;
    size_t clen = strlen(core);
    size_t tlen = tag ? strlen(tag) : 0u;
    size_t cap  = clen + tlen + 48u;
    char *buf   = (char *)malloc(cap);
    if (!buf) abort();

    for (uint32_t seq = 0u; ; ++seq) {
        int n;
        if (seq == 0u) {
            n = snprintf(buf, cap, "%s%s__lto_%s%u",
                         is_raw ? "\x01" : "", core, tag ? tag : "", tu_index);
        } else {
            n = snprintf(buf, cap, "%s%s__lto_%s%u_%u",
                         is_raw ? "\x01" : "", core, tag ? tag : "", tu_index, seq);
        }
        if (n > 0 && (size_t)n < cap && !sym_name_in_use(used, buf)) {
            const char *res = pir_arena_strdup(arena, buf);
            free(buf);
            pir_symset_insert(used, res);
            return res;
        }
    }
}

static const char *make_unique_dbg_name(PirArena *arena, PirSymSet *used_dbg,
                                        const char *base, uint32_t tu_index) {
    if (!base) base = "dbg";
    if (!pir_symset_contains(used_dbg, base)) {
        const char *res = pir_arena_strdup(arena, base);
        pir_symset_insert(used_dbg, res);
        return res;
    }
    size_t blen = strlen(base);
    size_t cap  = blen + 48u;
    char *buf   = (char *)malloc(cap);
    if (!buf) abort();
    for (uint32_t seq = 0u; ; ++seq) {
        int n;
        if (seq == 0u) {
            n = snprintf(buf, cap, "%s__lto_%u", base, tu_index);
        } else {
            n = snprintf(buf, cap, "%s__lto_%u_%u", base, tu_index, seq);
        }
        if (n > 0 && (size_t)n < cap && !pir_symset_contains(used_dbg, buf)) {
            const char *res = pir_arena_strdup(arena, buf);
            free(buf);
            pir_symset_insert(used_dbg, res);
            return res;
        }
    }
}

/* =========================================================================
 * Structural Type Equality (Cross-Module and Intra-Module)
 * ========================================================================= */

static bool agg_structurally_eq(const PirModule *ma, PirTypeId aid,
                                const PirModule *mb, PirTypeId bid,
                                uint32_t depth);

static bool type_structurally_eq(const PirModule *ma, PirType a,
                                 const PirModule *mb, PirType b,
                                 uint32_t depth) {
    if (a.kind != b.kind) return false;
    switch (a.kind) {
        case PIR_TYPE_SCALAR:
            return a.u.scalar == b.u.scalar &&
                   (a.u.scalar != PIR_SCALAR_PTR || a.addrspace == b.addrspace);
        case PIR_TYPE_VECTOR:
            return a.u.vec == b.u.vec;
        case PIR_TYPE_NAMED_AGG:
            return agg_structurally_eq(ma, a.u.agg_id, mb, b.u.agg_id, depth + 1u);
    }
    return false;
}

static bool agg_structurally_eq(const PirModule *ma, PirTypeId aid,
                                const PirModule *mb, PirTypeId bid,
                                uint32_t depth) {
    if (depth > 64u) return false;
    if (aid >= ma->agg_types.len || bid >= mb->agg_types.len) return false;
    if (ma == mb && aid == bid) return true;
    const PirAggDef *a = &ma->agg_types.data[aid];
    const PirAggDef *b = &mb->agg_types.data[bid];
    if (a->kind != b->kind || a->min_align != b->min_align || a->abi_memory != b->abi_memory) {
        return false;
    }
    switch (a->kind) {
        case PIR_AGG_ARRAY:
            return a->array_len == b->array_len &&
                   type_structurally_eq(ma, a->elem_type, mb, b->elem_type, depth + 1u);
        case PIR_AGG_STRUCT:
        case PIR_AGG_PACKED_STRUCT:
        case PIR_AGG_UNION:
        case PIR_AGG_LAYOUT:
            if (a->field_count != b->field_count) return false;
            if (a->kind == PIR_AGG_LAYOUT && a->explicit_size != b->explicit_size) return false;
            for (uint32_t f = 0u; f < a->field_count; ++f) {
                if (a->kind == PIR_AGG_LAYOUT) {
                    uint64_t oa = a->field_offsets ? a->field_offsets[f] : 0u;
                    uint64_t ob = b->field_offsets ? b->field_offsets[f] : 0u;
                    if (oa != ob) return false;
                }
                if (!type_structurally_eq(ma, a->fields[f], mb, b->fields[f], depth + 1u)) {
                    return false;
                }
            }
            return true;
    }
    return false;
}

static PirType remap_type(PirType t, const PirTypeId *type_map, uint32_t src_ntypes) {
    if (t.kind == PIR_TYPE_NAMED_AGG && t.u.agg_id < src_ntypes) {
        t.u.agg_id = type_map[t.u.agg_id];
    }
    return t;
}

/* =========================================================================
 * Merge Context & File ID Remapping
 * ========================================================================= */

typedef struct {
    PirFileId src_id;
    PirFileId dst_id;
} FileIdPair;

static int cmp_file_id_pair(const void *a, const void *b) {
    PirFileId x = ((const FileIdPair *)a)->src_id;
    PirFileId y = ((const FileIdPair *)b)->src_id;
    return (x > y) - (x < y);
}

typedef struct {
    PirModule           *dst;
    const PirModule     *src;
    uint32_t             tu_index;
    PirDiag             *diag;
    const PirTargetSpec *target;

    PirSymSet used_syms;
    PirSymSet used_dbg_names;
    PirSymMap dst_agg_map;
    PirSymMap dst_sig_map;
    PirSymMap dst_glob_map;
    PirSymMap dst_func_map;
    PirSymMap dst_alias_map;

    FileIdPair *file_map;
    uint32_t    file_map_len;

    PirTypeId   *type_map;
    PirSigId    *sig_map;
    PirDbgId    *dbg_map;
    PirGlobalId *glob_map;
    PirFuncId   *func_map;
    uint8_t     *glob_action; /* 0 = keep dst, 1 = append new, 2 = replace dst in-place */
    uint8_t     *func_action; /* 0 = keep dst, 1 = append new, 2 = replace dst in-place */
    uint32_t    *glob_keep_align;

    PirSigId    *src_func_call_sig_override;
    bool        *src_func_sync_byval;

    /* Maps every src symbol name (global/func/alias) -> index in dst_name_pool. */
    PirSymMap            src_name_to_pool_idx;
    PIR_VEC(const char *) dst_name_pool;

    uint32_t orig_dst_nfuncs;
    uint32_t orig_dst_nglobs;

    /* Deferred dst externs that were shadowed by a newly-defined src alias. */
    PIR_VEC(uint32_t) shadowed_dst_extern_funcs;
    PIR_VEC(uint32_t) shadowed_dst_extern_globs;
} MergeCtx;

static PirFileId remap_file_id(const MergeCtx *ctx, PirFileId src_fid) {
    uint32_t lo = 0u, hi = ctx->file_map_len;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        PirFileId cur = ctx->file_map[mid].src_id;
        if (cur == src_fid) return ctx->file_map[mid].dst_id;
        if (src_fid < cur) hi = mid;
        else lo = mid + 1u;
    }
    return src_fid;
}

static PirDbgId remap_dbg_id(const MergeCtx *ctx, PirDbgId src_id) {
    if (src_id == PIR_INVALID_ID || src_id >= ctx->src->dbg_recs.len) {
        return PIR_INVALID_ID;
    }
    return ctx->dbg_map[src_id];
}

static void record_src_sym_name(MergeCtx *ctx, const char *old_name, const char *new_dst_name) {
    if (!old_name || !new_dst_name) return;
    uint32_t idx = ctx->dst_name_pool.len;
    PIR_VEC_PUSH(&ctx->dst_name_pool, new_dst_name);
    symmap_set(&ctx->src_name_to_pool_idx, old_name, idx);
}

static const char *remap_src_sym_name(MergeCtx *ctx, const char *old_name) {
    if (!old_name) return NULL;
    uint32_t idx = PIR_INVALID_ID;
    if (symmap_get_valid(&ctx->src_name_to_pool_idx, old_name, &idx) &&
        idx < ctx->dst_name_pool.len) {
        return ctx->dst_name_pool.data[idx];
    }
    return pir_arena_strdup(&ctx->dst->arena, old_name);
}

/* =========================================================================
 * Vacating Internal / Type / Sig Names in dst for External Symbols in src
 * ========================================================================= */

static void rename_dst_sym_ops(PirOperand *ops, uint32_t count,
                               const char *old_name, const char *new_name) {
    for (uint32_t k = 0u; k < count; ++k) {
        if (ops[k].kind == PIR_OPER_SYM && ops[k].u.sym.name &&
            strcmp(ops[k].u.sym.name, old_name) == 0) {
            ops[k].u.sym.name = new_name;
        }
    }
}

static void rename_dst_symbol_references(PirModule *dst, const char *old_name,
                                         const char *new_name) {
    for (uint32_t gi = 0u; gi < dst->globals.len; ++gi) {
        PirGlobal *g = &dst->globals.data[gi];
        for (uint32_t k = 0u; k < g->item_count; ++k) {
            PirGlobalItem *it = &g->items[k];
            if (it->kind == PIR_GITEM_RELOC || it->kind == PIR_GITEM_REL32) {
                if (it->sym_name && strcmp(it->sym_name, old_name) == 0) {
                    it->sym_name = new_name;
                }
                if (it->kind == PIR_GITEM_REL32 && it->rel_base &&
                    strcmp(it->rel_base, old_name) == 0) {
                    it->rel_base = new_name;
                }
            }
        }
    }
    for (uint32_t ai = 0u; ai < dst->aliases.len; ++ai) {
        if (dst->aliases.data[ai].target &&
            strcmp(dst->aliases.data[ai].target, old_name) == 0) {
            dst->aliases.data[ai].target = new_name;
        }
    }
    for (uint32_t fi = 0u; fi < dst->funcs.len; ++fi) {
        PirFunction *fn = &dst->funcs.data[fi];
        for (uint32_t ii = 0u; ii < fn->insts.len; ++ii) {
            PirInst *inst = &fn->insts.data[ii];
            rename_dst_sym_ops(inst->operands, inst->operand_count, old_name, new_name);
            uint32_t nt = pir_inst_target_count(inst);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBranchTarget *bt = pir_inst_target(inst, ti);
                rename_dst_sym_ops(bt->args, bt->arg_count, old_name, new_name);
            }
        }
    }
}

/*
 * If `name` is currently held in `dst` by a TU-private entity (named .type,
 * .sig, or PIR_LINK_INTERNAL global/func/alias), rename that dst entity so
 * that an external-linkage symbol from `src` can claim its exact ABI name.
 */
static void vacate_dst_private_name(MergeCtx *ctx, const char *name) {
    if (!name) return;
    PirModule *dst = ctx->dst;
    uint32_t id = PIR_INVALID_ID;

    if (symmap_get_valid(&ctx->dst_agg_map, name, &id) && id < dst->agg_types.len) {
        const char *nn = make_unique_mangled_name(&dst->arena, &ctx->used_syms, name, 0u, "t");
        dst->agg_types.data[id].name = nn;
        symmap_set(&ctx->dst_agg_map, name, PIR_INVALID_ID);
        symmap_set(&ctx->dst_agg_map, nn, id);
        return;
    }
    if (symmap_get_valid(&ctx->dst_sig_map, name, &id) && id < dst->sigs.len) {
        const char *nn = make_unique_mangled_name(&dst->arena, &ctx->used_syms, name, 0u, "s");
        dst->sigs.data[id].name = nn;
        symmap_set(&ctx->dst_sig_map, name, PIR_INVALID_ID);
        symmap_set(&ctx->dst_sig_map, nn, id);
        return;
    }
    if (symmap_get_valid(&ctx->dst_glob_map, name, &id) && id < dst->globals.len &&
        dst->globals.data[id].linkage == PIR_LINK_INTERNAL) {
        const char *old_n = dst->globals.data[id].name;
        const char *nn = make_unique_mangled_name(&dst->arena, &ctx->used_syms, old_n, 0u, "");
        dst->globals.data[id].name = nn;
        symmap_set(&ctx->dst_glob_map, old_n, PIR_INVALID_ID);
        symmap_set(&ctx->dst_glob_map, nn, id);
        rename_dst_symbol_references(dst, old_n, nn);
        return;
    }
    if (symmap_get_valid(&ctx->dst_func_map, name, &id) && id < dst->funcs.len &&
        dst->funcs.data[id].linkage == PIR_LINK_INTERNAL) {
        const char *old_n = dst->funcs.data[id].name;
        const char *nn = make_unique_mangled_name(&dst->arena, &ctx->used_syms, old_n, 0u, "");
        dst->funcs.data[id].name = nn;
        symmap_set(&ctx->dst_func_map, old_n, PIR_INVALID_ID);
        symmap_set(&ctx->dst_func_map, nn, id);
        rename_dst_symbol_references(dst, old_n, nn);
        return;
    }
    if (symmap_get_valid(&ctx->dst_alias_map, name, &id) && id < dst->aliases.len &&
        dst->aliases.data[id].linkage == PIR_LINK_INTERNAL) {
        const char *old_n = dst->aliases.data[id].name;
        const char *nn = make_unique_mangled_name(&dst->arena, &ctx->used_syms, old_n, 0u, "");
        dst->aliases.data[id].name = nn;
        symmap_set(&ctx->dst_alias_map, old_n, PIR_INVALID_ID);
        symmap_set(&ctx->dst_alias_map, nn, id);
        rename_dst_symbol_references(dst, old_n, nn);
        return;
    }
}

/* =========================================================================
 * Global Size Estimation (for Weak / Fortran COMMON Resolution)
 * ========================================================================= */

static uint64_t estimate_global_size(const PirModule *mod, const PirGlobal *g,
                                     const PirTargetSpec *target) {
    if (g->flat_size > 0u) return g->flat_size;
    uint8_t ptr_b = target ? target->ptr_bytes : 8u;
    if (g->has_type) {
        if (target) {
            PirTypeLayout ly = pir_type_layout(mod, target, g->type);
            if (!ly.overflow) return ly.size;
        }
        if (g->type.kind == PIR_TYPE_SCALAR) {
            return (uint64_t)(pir_scalar_bits(g->type.u.scalar, ptr_b) / 8u);
        }
        if (g->type.kind == PIR_TYPE_VECTOR) {
            return (uint64_t)(pir_vec_bits(g->type.u.vec) / 8u);
        }
        return 0u;
    }
    uint64_t total = 0u;
    for (uint32_t k = 0u; k < g->item_count; ++k) {
        const PirGlobalItem *it = &g->items[k];
        switch (it->kind) {
            case PIR_GITEM_BYTES:
            case PIR_GITEM_ZERO:
                total += it->len;
                break;
            case PIR_GITEM_RELOC:
                total += (uint64_t)ptr_b;
                break;
            case PIR_GITEM_REL32:
                total += 4u;
                break;
            case PIR_GITEM_INT:
            case PIR_GITEM_FLOAT:
                if (it->item_scalar != PIR_SCALAR_VOID) {
                    total += (uint64_t)(pir_scalar_bits(it->item_scalar, ptr_b) / 8u);
                } else {
                    total += 1u;
                }
                break;
        }
    }
    return total;
}

/* =========================================================================
 * Function Signature Compatibility & Call-Site Signature Override Synthesis
 * ========================================================================= */

static bool param_abi_structurally_eq(const PirModule *dst,
                                      const PirParamDecl *a, const PirParamDecl *b,
                                      bool *needs_byval_sync) {
    if (!pir_type_eq(a->type, b->type) || a->abi_kind != b->abi_kind) return false;
    if (a->abi_kind != PIR_PARAM_NORMAL) {
        if (!pir_type_eq(a->abi_type, b->abi_type)) {
            if (!type_structurally_eq(dst, a->abi_type, dst, b->abi_type, 0u)) {
                return false;
            }
            if (needs_byval_sync) *needs_byval_sync = true;
        }
    }
    const uint32_t pattr_ext_mask = PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT;
    return (a->attrs & pattr_ext_mask) == (b->attrs & pattr_ext_mask) &&
           a->abi_stack_align == b->abi_stack_align &&
           a->abi_byval_size  == b->abi_byval_size  &&
           a->abi_byval_align == b->abi_byval_align &&
           a->abi_force_stack == b->abi_force_stack &&
           a->abi_group_words == b->abi_group_words;
}

static bool func_sigs_call_compatible(const PirModule *dst,
                                      const PirFunction *df,
                                      const PirFunction *sf,
                                      const PirTypeId *type_map, uint32_t src_ntypes,
                                      bool *needs_byval_sync) {
    if (needs_byval_sync) *needs_byval_sync = false;
    uint32_t drc = pir_fn_ret_count(df);
    uint32_t src_rc = pir_fn_ret_count(sf);
    const uint32_t ret_ext_mask = PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT;
    if (df->cc != sf->cc || df->is_variadic != sf->is_variadic ||
        df->param_count != sf->param_count || drc != src_rc ||
        (df->attrs & ret_ext_mask) != (sf->attrs & ret_ext_mask) ||
        !pir_cabi_ret_eq(&df->cabi_ret, &sf->cabi_ret)) {
        return false;
    }
    for (uint32_t r = 0u; r < drc; ++r) {
        PirType dt = pir_fn_ret_type(df, r);
        PirType st = remap_type(pir_fn_ret_type(sf, r), type_map, src_ntypes);
        if (!type_structurally_eq(dst, dt, dst, st, 0u)) return false;
    }
    for (uint32_t i = 0u; i < df->param_count; ++i) {
        PirParamDecl sp = sf->params[i];
        sp.type     = remap_type(sp.type, type_map, src_ntypes);
        sp.abi_type = remap_type(sp.abi_type, type_map, src_ntypes);
        if (!param_abi_structurally_eq(dst, &df->params[i], &sp, needs_byval_sync)) {
            return false;
        }
    }
    return true;
}

static bool sig_matches_src_sig(const PirSigDef *ds,
                                const PirSigDef *ss,
                                const PirTypeId *type_map, uint32_t src_ntypes) {
    uint32_t drc = pir_sig_ret_count(ds);
    uint32_t src_rc = pir_sig_ret_count(ss);
    if (ds->cc != ss->cc || ds->attrs != ss->attrs ||
        ds->is_variadic != ss->is_variadic ||
        ds->param_count != ss->param_count || drc != src_rc ||
        !pir_cabi_ret_eq(&ds->cabi_ret, &ss->cabi_ret)) {
        return false;
    }
    for (uint32_t r = 0u; r < drc; ++r) {
        PirType dt = pir_sig_ret_type(ds, r);
        PirType st = remap_type(pir_sig_ret_type(ss, r), type_map, src_ntypes);
        if (!pir_type_eq(dt, st)) return false;
    }
    for (uint32_t i = 0u; i < ds->param_count; ++i) {
        PirParamDecl sp = ss->params[i];
        sp.type     = remap_type(sp.type, type_map, src_ntypes);
        sp.abi_type = remap_type(sp.abi_type, type_map, src_ntypes);
        if (!pir_param_abi_eq(&ds->params[i], &sp) ||
            ds->params[i].attrs != sp.attrs) {
            return false;
        }
    }
    return true;
}

static PirSigId synthesize_sig_from_func(MergeCtx *ctx, const PirFunction *fn,
                                         bool remap_from_src) {
    PirModule *dst = ctx->dst;
    PirSigDef sig;
    memset(&sig, 0, sizeof(sig));
    sig.name        = make_unique_mangled_name(&dst->arena, &ctx->used_syms,
                                               "__pir_lto_csig", ctx->tu_index, "");
    sig.src_line    = fn->src_line;
    sig.cc          = fn->cc;
    /* Strip function-definition-only attributes that are invalid on .sig (naked). */
    sig.attrs       = fn->attrs & ~(uint32_t)(PIR_FATTR_NAKED | PIR_FATTR_INLINE | PIR_FATTR_NOINLINE);
    sig.param_count = fn->param_count;
    sig.is_variadic = fn->is_variadic;
    sig.cabi_ret    = fn->cabi_ret;

    if (fn->param_count > 0u && fn->params) {
        sig.params = PIR_ARENA_NEW_ARRAY(&dst->arena, PirParamDecl, fn->param_count);
        for (uint32_t i = 0u; i < fn->param_count; ++i) {
            PirParamDecl pd = fn->params[i];
            pd.name   = NULL; /* Anonymous params in synthesized .sig */
            pd.val_id = PIR_INVALID_ID;
            if (remap_from_src) {
                pd.type     = remap_type(pd.type, ctx->type_map, ctx->src->agg_types.len);
                pd.abi_type = remap_type(pd.abi_type, ctx->type_map, ctx->src->agg_types.len);
            }
            sig.params[i] = pd;
        }
    }

    uint32_t rc = pir_fn_ret_count(fn);
    if (rc == 0u) {
        sig.ret_type  = pir_type_scalar(PIR_SCALAR_VOID);
        sig.ret_types = NULL;
        sig.ret_count = 0u;
    } else if (rc == 1u) {
        PirType rt = pir_fn_ret_type(fn, 0u);
        if (remap_from_src) rt = remap_type(rt, ctx->type_map, ctx->src->agg_types.len);
        sig.ret_type  = rt;
        sig.ret_types = NULL;
        sig.ret_count = 1u;
    } else {
        PirType *rts = PIR_ARENA_NEW_ARRAY(&dst->arena, PirType, rc);
        for (uint32_t r = 0u; r < rc; ++r) {
            PirType rt = pir_fn_ret_type(fn, r);
            if (remap_from_src) rt = remap_type(rt, ctx->type_map, ctx->src->agg_types.len);
            rts[r] = rt;
        }
        sig.ret_type  = rts[0];
        sig.ret_types = rts;
        sig.ret_count = rc;
    }

    PirSigId sid = dst->sigs.len;
    PIR_VEC_PUSH(&dst->sigs, sig);
    symmap_set(&ctx->dst_sig_map, sig.name, sid);
    return sid;
}

static bool dst_has_untyped_direct_call_to(const PirModule *dst, uint32_t max_funcs,
                                           PirFuncId target_fid) {
    for (uint32_t fi = 0u; fi < max_funcs; ++fi) {
        const PirFunction *fn = &dst->funcs.data[fi];
        if (!fn->is_defined) continue;
        for (uint32_t ii = 0u; ii < fn->insts.len; ++ii) {
            const PirInst *inst = &fn->insts.data[ii];
            if ((inst->op == PIR_OP_CALL || inst->op == PIR_OP_INVOKE ||
                 inst->op == PIR_OP_TAILCALL) &&
                inst->sig_id == PIR_INVALID_ID &&
                inst->operand_count >= 1u &&
                inst->operands[0].kind == PIR_OPER_SYM &&
                inst->operands[0].u.sym.is_func &&
                inst->operands[0].u.sym.id == target_fid) {
                return true;
            }
        }
    }
    return false;
}

static void patch_dst_direct_calls_sig(PirModule *dst, uint32_t max_funcs,
                                       PirFuncId target_fid, PirSigId override_sig) {
    for (uint32_t fi = 0u; fi < max_funcs; ++fi) {
        PirFunction *fn = &dst->funcs.data[fi];
        if (!fn->is_defined) continue;
        for (uint32_t ii = 0u; ii < fn->insts.len; ++ii) {
            PirInst *inst = &fn->insts.data[ii];
            if ((inst->op == PIR_OP_CALL || inst->op == PIR_OP_INVOKE ||
                 inst->op == PIR_OP_TAILCALL) &&
                inst->sig_id == PIR_INVALID_ID &&
                inst->operand_count >= 1u &&
                inst->operands[0].kind == PIR_OPER_SYM &&
                inst->operands[0].u.sym.is_func &&
                inst->operands[0].u.sym.id == target_fid) {
                inst->sig_id = override_sig;
            }
        }
    }
}

static void sync_dst_direct_calls_byval(PirModule *dst, uint32_t max_funcs,
                                        PirFuncId target_fid, const PirFunction *new_sf,
                                        const PirTypeId *type_map, uint32_t src_ntypes) {
    for (uint32_t fi = 0u; fi < max_funcs; ++fi) {
        PirFunction *fn = &dst->funcs.data[fi];
        if (!fn->is_defined) continue;
        for (uint32_t ii = 0u; ii < fn->insts.len; ++ii) {
            PirInst *inst = &fn->insts.data[ii];
            if ((inst->op == PIR_OP_CALL || inst->op == PIR_OP_INVOKE ||
                 inst->op == PIR_OP_TAILCALL) &&
                inst->sig_id == PIR_INVALID_ID &&
                inst->operand_count >= 1u &&
                inst->operands[0].kind == PIR_OPER_SYM &&
                inst->operands[0].u.sym.is_func &&
                inst->operands[0].u.sym.id == target_fid) {
                for (uint32_t k = 1u; k < inst->operand_count && (k - 1u) < new_sf->param_count; ++k) {
                    if (inst->operands[k].call_abi == PIR_PARAM_BYVAL &&
                        new_sf->params[k - 1u].abi_kind == PIR_PARAM_BYVAL) {
                        inst->operands[k].call_abi_type =
                            remap_type(new_sf->params[k - 1u].abi_type, type_map, src_ntypes);
                    }
                }
            }
        }
    }
}

/* =========================================================================
 * Deep-Copy Helpers (src -> dst->arena)
 * ========================================================================= */

static void destroy_func_vecs(PirFunction *fn) {
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        PIR_VEC_FREE(&fn->blocks.data[b].params);
        PIR_VEC_FREE(&fn->blocks.data[b].insts);
    }
    PIR_VEC_FREE(&fn->blocks);
    PIR_VEC_FREE(&fn->insts);
    PIR_VEC_FREE(&fn->values);
    PIR_VEC_FREE(&fn->locs);
}

static PirOperand copy_and_remap_operand(MergeCtx *ctx, const PirOperand *sop) {
    PirOperand op = *sop;
    op.type          = remap_type(op.type, ctx->type_map, ctx->src->agg_types.len);
    op.call_abi_type = remap_type(op.call_abi_type, ctx->type_map, ctx->src->agg_types.len);
    switch (op.kind) {
        case PIR_OPER_SYM:
            op.u.sym.name = remap_src_sym_name(ctx, sop->u.sym.name);
            if (op.u.sym.id != PIR_INVALID_ID) {
                if (op.u.sym.is_func) {
                    if (op.u.sym.id < ctx->src->funcs.len) {
                        op.u.sym.id = ctx->func_map[op.u.sym.id];
                    }
                } else {
                    if (op.u.sym.id < ctx->src->globals.len) {
                        op.u.sym.id = ctx->glob_map[op.u.sym.id];
                    }
                }
            }
            break;
        case PIR_OPER_VAL:
        case PIR_OPER_IMM_INT:
        case PIR_OPER_IMM_FLOAT:
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
        case PIR_OPER_UNDEF:
            break;
    }
    return op;
}

static PirBranchTarget copy_and_remap_branch_target(MergeCtx *ctx, const PirBranchTarget *sbt) {
    PirBranchTarget bt;
    bt.target    = sbt->target;
    bt.arg_count = sbt->arg_count;
    bt.args      = NULL;
    if (sbt->arg_count > 0u && sbt->args) {
        bt.args = PIR_ARENA_NEW_ARRAY(&ctx->dst->arena, PirOperand, sbt->arg_count);
        for (uint32_t k = 0u; k < sbt->arg_count; ++k) {
            bt.args[k] = copy_and_remap_operand(ctx, &sbt->args[k]);
        }
    }
    return bt;
}

static void copy_global_into(MergeCtx *ctx, PirGlobal *dg, const PirGlobal *sg,
                             const char *chosen_name, uint32_t min_align) {
    PirModule *dst = ctx->dst;
    memset(dg, 0, sizeof(*dg));
    dg->name            = chosen_name;
    dg->src_line        = sg->src_line;
    dg->linkage         = sg->linkage;
    dg->is_weak_extern  = sg->is_weak_extern;
    dg->seg             = sg->seg;
    dg->addrspace       = sg->addrspace;
    dg->section         = dup_str_opt(&dst->arena, sg->section);
    dg->align           = (sg->align > min_align) ? sg->align : min_align;
    dg->type            = remap_type(sg->type, ctx->type_map, ctx->src->agg_types.len);
    dg->has_type        = sg->has_type;
    dg->extern_type     = remap_type(sg->extern_type, ctx->type_map, ctx->src->agg_types.len);
    dg->has_extern_type = sg->has_extern_type;
    dg->is_zeroinit     = sg->is_zeroinit;
    dg->is_braced       = sg->is_braced;
    dg->item_count      = sg->item_count;
    dg->flat_size       = sg->flat_size;
    dg->dbg_id          = remap_dbg_id(ctx, sg->dbg_id);

    if (sg->item_count > 0u && sg->items) {
        dg->items = PIR_ARENA_NEW_ARRAY(&dst->arena, PirGlobalItem, sg->item_count);
        for (uint32_t k = 0u; k < sg->item_count; ++k) {
            PirGlobalItem it = sg->items[k];
            switch (it.kind) {
                case PIR_GITEM_BYTES:
                    if (it.bytes && it.len > 0u) {
                        uint8_t *cp = (uint8_t *)pir_arena_alloc(&dst->arena, (size_t)it.len);
                        memcpy(cp, it.bytes, (size_t)it.len);
                        it.bytes = cp;
                    } else {
                        it.bytes = NULL;
                    }
                    break;
                case PIR_GITEM_RELOC:
                    it.sym_name = remap_src_sym_name(ctx, it.sym_name);
                    it.rel_base = NULL;
                    break;
                case PIR_GITEM_REL32:
                    it.sym_name = remap_src_sym_name(ctx, it.sym_name);
                    it.rel_base = remap_src_sym_name(ctx, it.rel_base);
                    break;
                case PIR_GITEM_ZERO:
                case PIR_GITEM_INT:
                case PIR_GITEM_FLOAT:
                    break;
            }
            dg->items[k] = it;
        }
    }
}

static void copy_func_into(MergeCtx *ctx, PirFunction *df, const PirFunction *sf,
                           const char *chosen_name) {
    PirModule *dst = ctx->dst;
    uint32_t src_ntypes = ctx->src->agg_types.len;
    uint32_t src_nsigs  = ctx->src->sigs.len;
    uint32_t src_nfuncs = ctx->src->funcs.len;

    memset(df, 0, sizeof(*df));
    df->name           = chosen_name;
    df->src_line       = sf->src_line;
    df->linkage        = sf->linkage;
    df->is_weak_extern = sf->is_weak_extern;
    df->section        = dup_str_opt(&dst->arena, sf->section);
    df->cc             = sf->cc;
    df->attrs          = sf->attrs;
    df->param_count    = sf->param_count;
    df->is_variadic    = sf->is_variadic;
    df->ret_type       = remap_type(sf->ret_type, ctx->type_map, src_ntypes);
    df->ret_count      = sf->ret_count;
    df->cabi_ret       = sf->cabi_ret;
    df->is_defined     = sf->is_defined;
    df->naked_asm      = dup_str_opt(&dst->arena, sf->naked_asm);
    df->dbg_id         = remap_dbg_id(ctx, sf->dbg_id);

    if (sf->ret_count >= 2u && sf->ret_types) {
        df->ret_types = PIR_ARENA_NEW_ARRAY(&dst->arena, PirType, sf->ret_count);
        for (uint32_t r = 0u; r < sf->ret_count; ++r) {
            df->ret_types[r] = remap_type(sf->ret_types[r], ctx->type_map, src_ntypes);
        }
    }

    if (sf->param_count > 0u && sf->params) {
        df->params = PIR_ARENA_NEW_ARRAY(&dst->arena, PirParamDecl, sf->param_count);
        for (uint32_t i = 0u; i < sf->param_count; ++i) {
            PirParamDecl pd = sf->params[i];
            pd.name     = dup_str_opt(&dst->arena, pd.name);
            pd.type     = remap_type(pd.type, ctx->type_map, src_ntypes);
            pd.abi_type = remap_type(pd.abi_type, ctx->type_map, src_ntypes);
            df->params[i] = pd;
        }
    }

    /* Values */
    if (sf->values.len > 0u) {
        df->values.data = (PirValueDef *)malloc((size_t)sf->values.len * sizeof(PirValueDef));
        if (!df->values.data) abort();
        df->values.cap = sf->values.len;
        df->values.len = sf->values.len;
        for (uint32_t i = 0u; i < sf->values.len; ++i) {
            PirValueDef vd = sf->values.data[i];
            vd.name = dup_str_opt(&dst->arena, vd.name);
            vd.type = remap_type(vd.type, ctx->type_map, src_ntypes);
            df->values.data[i] = vd;
        }
    }

    /* Source locations */
    if (sf->locs.len > 0u) {
        df->locs.data = (PirSourceLoc *)malloc((size_t)sf->locs.len * sizeof(PirSourceLoc));
        if (!df->locs.data) abort();
        df->locs.cap = sf->locs.len;
        df->locs.len = sf->locs.len;
        for (uint32_t i = 0u; i < sf->locs.len; ++i) {
            PirSourceLoc sl = sf->locs.data[i];
            if (i > 0u) {
                sl.file_id    = remap_file_id(ctx, sl.file_id);
                sl.scope_id   = remap_dbg_id(ctx, sl.scope_id);
                sl.inlined_at = remap_dbg_id(ctx, sl.inlined_at);
            }
            df->locs.data[i] = sl;
        }
    }

    /* Blocks */
    if (sf->blocks.len > 0u) {
        df->blocks.data = (PirBlock *)malloc((size_t)sf->blocks.len * sizeof(PirBlock));
        if (!df->blocks.data) abort();
        df->blocks.cap = sf->blocks.len;
        df->blocks.len = sf->blocks.len;
        for (uint32_t b = 0u; b < sf->blocks.len; ++b) {
            const PirBlock *sb = &sf->blocks.data[b];
            PirBlock db;
            memset(&db, 0, sizeof(db));
            db.label    = dup_str_opt(&dst->arena, sb->label);
            db.src_line = sb->src_line;
            if (sb->params.len > 0u) {
                db.params.data = (PirValueId *)malloc((size_t)sb->params.len * sizeof(PirValueId));
                if (!db.params.data) abort();
                memcpy(db.params.data, sb->params.data, (size_t)sb->params.len * sizeof(PirValueId));
                db.params.cap = sb->params.len;
                db.params.len = sb->params.len;
            }
            if (sb->insts.len > 0u) {
                db.insts.data = (PirInstId *)malloc((size_t)sb->insts.len * sizeof(PirInstId));
                if (!db.insts.data) abort();
                memcpy(db.insts.data, sb->insts.data, (size_t)sb->insts.len * sizeof(PirInstId));
                db.insts.cap = sb->insts.len;
                db.insts.len = sb->insts.len;
            }
            df->blocks.data[b] = db;
        }
    }

    /* Instructions */
    if (sf->insts.len > 0u) {
        df->insts.data = (PirInst *)malloc((size_t)sf->insts.len * sizeof(PirInst));
        if (!df->insts.data) abort();
        df->insts.cap = sf->insts.len;
        df->insts.len = sf->insts.len;
        for (uint32_t ii = 0u; ii < sf->insts.len; ++ii) {
            const PirInst *si = &sf->insts.data[ii];
            PirInst di = *si;
            di.ty       = remap_type(si->ty, ctx->type_map, src_ntypes);
            di.aux_type = remap_type(si->aux_type, ctx->type_map, src_ntypes);
            di.dbg_var  = remap_dbg_id(ctx, si->dbg_var);
            di.sig_id   = (si->sig_id != PIR_INVALID_ID && si->sig_id < src_nsigs)
                          ? ctx->sig_map[si->sig_id]
                          : PIR_INVALID_ID;

            /* Extra results */
            if (si->result_count > 2u && si->extra_results) {
                uint32_t ec = si->result_count - 2u;
                di.extra_results = PIR_ARENA_NEW_ARRAY(&dst->arena, PirValueId, ec);
                memcpy(di.extra_results, si->extra_results, (size_t)ec * sizeof(PirValueId));
            } else {
                di.extra_results = NULL;
            }

            /* Shuffle mask */
            if (si->shuffle_len > 0u && si->shuffle_mask) {
                di.shuffle_mask = PIR_ARENA_NEW_ARRAY(&dst->arena, uint8_t, si->shuffle_len);
                memcpy(di.shuffle_mask, si->shuffle_mask, (size_t)si->shuffle_len);
            } else {
                di.shuffle_mask = NULL;
            }

            /* Debug expression ops */
            if (si->dbg_expr_count > 0u && si->dbg_expr) {
                di.dbg_expr = PIR_ARENA_NEW_ARRAY(&dst->arena, PirDbgExprOp, si->dbg_expr_count);
                memcpy(di.dbg_expr, si->dbg_expr, (size_t)si->dbg_expr_count * sizeof(PirDbgExprOp));
            } else {
                di.dbg_expr = NULL;
            }

            /* Check if direct call requires a synthesized signature override or byval type sync. */
            PirFuncId orig_callee_src_id = PIR_INVALID_ID;
            if ((si->op == PIR_OP_CALL || si->op == PIR_OP_INVOKE ||
                 si->op == PIR_OP_TAILCALL) &&
                di.sig_id == PIR_INVALID_ID &&
                si->operand_count >= 1u &&
                si->operands[0].kind == PIR_OPER_SYM &&
                si->operands[0].u.sym.is_func &&
                si->operands[0].u.sym.id < src_nfuncs) {
                orig_callee_src_id = si->operands[0].u.sym.id;
                if (ctx->src_func_call_sig_override[orig_callee_src_id] != PIR_INVALID_ID) {
                    di.sig_id = ctx->src_func_call_sig_override[orig_callee_src_id];
                }
            }

            /* Operands */
            if (si->operand_count > 0u && si->operands) {
                di.operands = PIR_ARENA_NEW_ARRAY(&dst->arena, PirOperand, si->operand_count);
                for (uint32_t k = 0u; k < si->operand_count; ++k) {
                    di.operands[k] = copy_and_remap_operand(ctx, &si->operands[k]);
                }
                if (orig_callee_src_id != PIR_INVALID_ID &&
                    di.sig_id == PIR_INVALID_ID &&
                    ctx->src_func_sync_byval[orig_callee_src_id]) {
                    PirFuncId dst_cid = ctx->func_map[orig_callee_src_id];
                    if (dst_cid < dst->funcs.len) {
                        const PirFunction *dst_callee = &dst->funcs.data[dst_cid];
                        for (uint32_t k = 1u; k < di.operand_count && (k - 1u) < dst_callee->param_count; ++k) {
                            if (di.operands[k].call_abi == PIR_PARAM_BYVAL &&
                                dst_callee->params[k - 1u].abi_kind == PIR_PARAM_BYVAL) {
                                di.operands[k].call_abi_type = dst_callee->params[k - 1u].abi_type;
                            }
                        }
                    }
                }
            } else {
                di.operands = NULL;
            }

            /* Branch targets */
            di.targets[0] = copy_and_remap_branch_target(ctx, &si->targets[0]);
            di.targets[1] = copy_and_remap_branch_target(ctx, &si->targets[1]);

            /* Switch cases */
            if (si->switch_case_count > 0u && si->switch_cases) {
                di.switch_cases = PIR_ARENA_NEW_ARRAY(&dst->arena, PirSwitchCase, si->switch_case_count);
                for (uint32_t c = 0u; c < si->switch_case_count; ++c) {
                    PirSwitchCase sc = si->switch_cases[c];
                    sc.target = copy_and_remap_branch_target(ctx, &si->switch_cases[c].target);
                    di.switch_cases[c] = sc;
                }
            } else {
                di.switch_cases = NULL;
            }

            df->insts.data[ii] = di;
        }
    }
}

static void remove_dst_alias(MergeCtx *ctx, uint32_t alias_idx) {
    PirModule *dst = ctx->dst;
    if (alias_idx >= dst->aliases.len) return;
    const char *old_name = dst->aliases.data[alias_idx].name;
    symmap_set(&ctx->dst_alias_map, old_name, PIR_INVALID_ID);
    for (uint32_t j = alias_idx + 1u; j < dst->aliases.len; ++j) {
        dst->aliases.data[j - 1u] = dst->aliases.data[j];
        symmap_set(&ctx->dst_alias_map, dst->aliases.data[j - 1u].name, j - 1u);
    }
    dst->aliases.len--;
}

/* =========================================================================
 * Cleanup of dst Externs Shadowed by Newly Added src Aliases
 * ========================================================================= */

static void remap_dst_ops_ids(PirOperand *ops, uint32_t count,
                              const uint32_t *glob_remap, uint32_t orig_ng,
                              const uint32_t *func_remap, uint32_t orig_nf) {
    for (uint32_t k = 0u; k < count; ++k) {
        if (ops[k].kind != PIR_OPER_SYM || ops[k].u.sym.id == PIR_INVALID_ID) continue;
        if (ops[k].u.sym.is_func) {
            if (ops[k].u.sym.id < orig_nf) ops[k].u.sym.id = func_remap[ops[k].u.sym.id];
        } else {
            if (ops[k].u.sym.id < orig_ng) ops[k].u.sym.id = glob_remap[ops[k].u.sym.id];
        }
    }
}

static void prune_shadowed_dst_externs(MergeCtx *ctx) {
    if (ctx->shadowed_dst_extern_funcs.len == 0u &&
        ctx->shadowed_dst_extern_globs.len == 0u) {
        return;
    }
    PirModule *dst = ctx->dst;
    uint32_t orig_nf = dst->funcs.len;
    uint32_t orig_ng = dst->globals.len;
    bool *drop_f = (bool *)calloc((size_t)orig_nf + 1u, sizeof(bool));
    bool *drop_g = (bool *)calloc((size_t)orig_ng + 1u, sizeof(bool));
    uint32_t *fremap = (uint32_t *)malloc(((size_t)orig_nf + 1u) * sizeof(uint32_t));
    uint32_t *gremap = (uint32_t *)malloc(((size_t)orig_ng + 1u) * sizeof(uint32_t));
    if (!drop_f || !drop_g || !fremap || !gremap) abort();

    for (uint32_t i = 0u; i < ctx->shadowed_dst_extern_funcs.len; ++i) {
        uint32_t fid = ctx->shadowed_dst_extern_funcs.data[i];
        if (fid < orig_nf) drop_f[fid] = true;
    }
    for (uint32_t i = 0u; i < ctx->shadowed_dst_extern_globs.len; ++i) {
        uint32_t gid = ctx->shadowed_dst_extern_globs.data[i];
        if (gid < orig_ng) drop_g[gid] = true;
    }

    uint32_t new_nf = 0u;
    for (uint32_t i = 0u; i < orig_nf; ++i) {
        if (drop_f[i]) {
            destroy_func_vecs(&dst->funcs.data[i]);
            fremap[i] = PIR_INVALID_ID;
            continue;
        }
        fremap[i] = new_nf;
        if (new_nf != i) dst->funcs.data[new_nf] = dst->funcs.data[i];
        new_nf++;
    }
    dst->funcs.len = new_nf;

    uint32_t new_ng = 0u;
    for (uint32_t i = 0u; i < orig_ng; ++i) {
        if (drop_g[i]) {
            gremap[i] = PIR_INVALID_ID;
            continue;
        }
        gremap[i] = new_ng;
        if (new_ng != i) dst->globals.data[new_ng] = dst->globals.data[i];
        new_ng++;
    }
    dst->globals.len = new_ng;

    /* Map dropped extern func/global IDs to their alias targets' new IDs. */
    PirSymMap fn_by_name, gl_by_name;
    pir_symmap_init(&fn_by_name, dst->funcs.len + 1u);
    pir_symmap_init(&gl_by_name, dst->globals.len + 1u);
    for (uint32_t i = 0u; i < dst->funcs.len; ++i) {
        pir_symmap_put_if_absent(&fn_by_name, dst->funcs.data[i].name, i);
    }
    for (uint32_t i = 0u; i < dst->globals.len; ++i) {
        pir_symmap_put_if_absent(&gl_by_name, dst->globals.data[i].name, i);
    }
    for (uint32_t ai = 0u; ai < dst->aliases.len; ++ai) {
        const PirAlias *al = &dst->aliases.data[ai];
        uint32_t tid = PIR_INVALID_ID;
        if (pir_symmap_get(&fn_by_name, al->target, &tid)) {
            pir_symmap_put_if_absent(&fn_by_name, al->name, tid);
        } else if (pir_symmap_get(&gl_by_name, al->target, &tid)) {
            pir_symmap_put_if_absent(&gl_by_name, al->name, tid);
        }
    }

    for (uint32_t fi = 0u; fi < dst->funcs.len; ++fi) {
        PirFunction *fn = &dst->funcs.data[fi];
        for (uint32_t ii = 0u; ii < fn->insts.len; ++ii) {
            PirInst *inst = &fn->insts.data[ii];
            remap_dst_ops_ids(inst->operands, inst->operand_count, gremap, orig_ng, fremap, orig_nf);
            for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                if (inst->operands[k].kind == PIR_OPER_SYM &&
                    inst->operands[k].u.sym.id == PIR_INVALID_ID &&
                    inst->operands[k].u.sym.name) {
                    uint32_t tid = PIR_INVALID_ID;
                    if (inst->operands[k].u.sym.is_func) {
                        if (pir_symmap_get(&fn_by_name, inst->operands[k].u.sym.name, &tid)) {
                            inst->operands[k].u.sym.id = tid;
                        }
                    } else if (pir_symmap_get(&gl_by_name, inst->operands[k].u.sym.name, &tid)) {
                        inst->operands[k].u.sym.id = tid;
                    }
                }
            }
            uint32_t nt = pir_inst_target_count(inst);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBranchTarget *bt = pir_inst_target(inst, ti);
                remap_dst_ops_ids(bt->args, bt->arg_count, gremap, orig_ng, fremap, orig_nf);
            }
        }
    }

    pir_symmap_destroy(&fn_by_name);
    pir_symmap_destroy(&gl_by_name);
    free(gremap);
    free(fremap);
    free(drop_g);
    free(drop_f);
}

/* =========================================================================
 * Main Entry Point: pir_module_merge
 * ========================================================================= */

bool pir_module_merge(PirModule *dst, const PirModule *src,
                      uint32_t tu_index, PirDiag *diag) {
    if (!dst || !src) return false;

    /* 1. Target triple compatibility */
    if (triple_is_concrete(src->target_triple)) {
        if (!triple_is_concrete(dst->target_triple)) {
            dst->target_triple = pir_arena_strdup(&dst->arena, src->target_triple);
        } else if (strcmp(dst->target_triple, src->target_triple) != 0) {
            PirTargetSpec td, ts;
            bool ok_d = pir_target_from_triple(dst->target_triple, &td);
            bool ok_s = pir_target_from_triple(src->target_triple, &ts);
            if (!ok_d || !ok_s || !td.triple || !ts.triple ||
                strcmp(td.triple, ts.triple) != 0) {
                if (diag) {
                    pir_diag_error(diag, 1u, 0u,
                                   "cannot merge modules with conflicting target triples '%s' and '%s'",
                                   dst->target_triple, src->target_triple);
                }
                return false;
            }
        }
    }

    PirTargetSpec target_spec;
    const PirTargetSpec *target_ptr = NULL;
    if (triple_is_concrete(dst->target_triple) &&
        pir_target_from_triple(dst->target_triple, &target_spec)) {
        target_ptr = &target_spec;
    }

    MergeCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.dst             = dst;
    ctx.src             = src;
    ctx.tu_index        = tu_index;
    ctx.diag            = diag;
    ctx.target          = target_ptr;
    ctx.orig_dst_nfuncs = dst->funcs.len;
    ctx.orig_dst_nglobs = dst->globals.len;

    bool ok = true;
    uint32_t dst_sym_hint = dst->agg_types.len + dst->sigs.len + dst->globals.len +
                            dst->aliases.len + dst->funcs.len +
                            src->agg_types.len + src->sigs.len + src->globals.len +
                            src->aliases.len + src->funcs.len + 16u;
    pir_symset_init(&ctx.used_syms, dst_sym_hint);
    pir_symset_init(&ctx.used_dbg_names, dst->dbg_recs.len + src->dbg_recs.len + 16u);
    pir_symmap_init(&ctx.dst_agg_map, dst->agg_types.len + src->agg_types.len + 16u);
    pir_symmap_init(&ctx.dst_sig_map, dst->sigs.len + src->sigs.len + 16u);
    pir_symmap_init(&ctx.dst_glob_map, dst->globals.len + src->globals.len + 16u);
    pir_symmap_init(&ctx.dst_func_map, dst->funcs.len + src->funcs.len + 16u);
    pir_symmap_init(&ctx.dst_alias_map, dst->aliases.len + src->aliases.len + 16u);
    pir_symmap_init(&ctx.src_name_to_pool_idx,
                    src->globals.len + src->funcs.len + src->aliases.len + 16u);

    for (uint32_t i = 0u; i < dst->agg_types.len; ++i) {
        if (dst->agg_types.data[i].name) {
            pir_symset_insert(&ctx.used_syms, dst->agg_types.data[i].name);
            pir_symmap_put_if_absent(&ctx.dst_agg_map, dst->agg_types.data[i].name, i);
        }
    }
    for (uint32_t i = 0u; i < dst->sigs.len; ++i) {
        if (dst->sigs.data[i].name) {
            pir_symset_insert(&ctx.used_syms, dst->sigs.data[i].name);
            pir_symmap_put_if_absent(&ctx.dst_sig_map, dst->sigs.data[i].name, i);
        }
    }
    for (uint32_t i = 0u; i < dst->globals.len; ++i) {
        if (dst->globals.data[i].name) {
            pir_symset_insert(&ctx.used_syms, dst->globals.data[i].name);
            pir_symmap_put_if_absent(&ctx.dst_glob_map, dst->globals.data[i].name, i);
        }
    }
    for (uint32_t i = 0u; i < dst->aliases.len; ++i) {
        if (dst->aliases.data[i].name) {
            pir_symset_insert(&ctx.used_syms, dst->aliases.data[i].name);
            pir_symmap_put_if_absent(&ctx.dst_alias_map, dst->aliases.data[i].name, i);
        }
    }
    for (uint32_t i = 0u; i < dst->funcs.len; ++i) {
        if (dst->funcs.data[i].name) {
            pir_symset_insert(&ctx.used_syms, dst->funcs.data[i].name);
            pir_symmap_put_if_absent(&ctx.dst_func_map, dst->funcs.data[i].name, i);
        }
    }
    for (uint32_t i = 0u; i < dst->dbg_recs.len; ++i) {
        if (dst->dbg_recs.data[i].id_name) {
            pir_symset_insert(&ctx.used_dbg_names, dst->dbg_recs.data[i].id_name);
        }
    }

    /* 2. Merge .file table */
    if (src->files.len > 0u) {
        PirSymMap dst_file_by_path;
        pir_symmap_init(&dst_file_by_path, dst->files.len + src->files.len + 8u);
        PirFileId next_fid = 0u;
        bool has_dst_files = (dst->files.len > 0u);
        for (uint32_t i = 0u; i < dst->files.len; ++i) {
            if (dst->files.data[i].path) {
                pir_symmap_put_if_absent(&dst_file_by_path, dst->files.data[i].path,
                                         dst->files.data[i].id);
            }
            if (dst->files.data[i].id >= next_fid) {
                next_fid = dst->files.data[i].id + 1u;
            }
        }
        ctx.file_map = (FileIdPair *)malloc((size_t)src->files.len * sizeof(FileIdPair));
        if (!ctx.file_map) abort();
        ctx.file_map_len = src->files.len;

        for (uint32_t i = 0u; i < src->files.len; ++i) {
            PirFileId sfid = src->files.data[i].id;
            const char *spath = src->files.data[i].path;
            PirFileId dfid = 0u;
            if (spath && pir_symmap_get(&dst_file_by_path, spath, &dfid)) {
                ctx.file_map[i].src_id = sfid;
                ctx.file_map[i].dst_id = dfid;
            } else {
                dfid = has_dst_files ? next_fid++ : sfid;
                if (!has_dst_files && dfid >= next_fid) next_fid = dfid + 1u;
                PirFileDecl fd;
                fd.id   = dfid;
                fd.path = dup_str_opt(&dst->arena, spath);
                PIR_VEC_PUSH(&dst->files, fd);
                if (fd.path) pir_symmap_put_if_absent(&dst_file_by_path, fd.path, dfid);
                ctx.file_map[i].src_id = sfid;
                ctx.file_map[i].dst_id = dfid;
            }
        }
        qsort(ctx.file_map, ctx.file_map_len, sizeof(FileIdPair), cmp_file_id_pair);
        pir_symmap_destroy(&dst_file_by_path);
    }

    /* 3. Merge agg_types (two-pass to handle forward/nested references) */
    ctx.type_map = (PirTypeId *)malloc(((size_t)src->agg_types.len + 1u) * sizeof(PirTypeId));
    bool *agg_is_new = (bool *)calloc((size_t)src->agg_types.len + 1u, sizeof(bool));
    if (!ctx.type_map || !agg_is_new) abort();

    for (uint32_t i = 0u; i < src->agg_types.len; ++i) {
        const PirAggDef *sa = &src->agg_types.data[i];
        uint32_t d_id = PIR_INVALID_ID;
        if (sa->name && symmap_get_valid(&ctx.dst_agg_map, sa->name, &d_id) &&
            agg_structurally_eq(dst, d_id, src, i, 0u)) {
            ctx.type_map[i] = d_id;
            agg_is_new[i]   = false;
            continue;
        }
        PirAggDef da;
        memset(&da, 0, sizeof(da));
        if (sa->name) {
            if (!sym_name_in_use(&ctx.used_syms, sa->name)) {
                da.name = pir_arena_strdup(&dst->arena, sa->name);
                pir_symset_insert(&ctx.used_syms, da.name);
            } else {
                da.name = make_unique_mangled_name(&dst->arena, &ctx.used_syms,
                                                   sa->name, tu_index, "t");
            }
        }
        PirTypeId nid = dst->agg_types.len;
        PIR_VEC_PUSH(&dst->agg_types, da);
        if (da.name) symmap_set(&ctx.dst_agg_map, da.name, nid);
        ctx.type_map[i] = nid;
        agg_is_new[i]   = true;
    }

    for (uint32_t i = 0u; i < src->agg_types.len; ++i) {
        if (!agg_is_new[i]) continue;
        const PirAggDef *sa = &src->agg_types.data[i];
        PirAggDef *da = &dst->agg_types.data[ctx.type_map[i]];
        da->src_line      = sa->src_line;
        da->kind          = sa->kind;
        da->field_count   = sa->field_count;
        da->explicit_size = sa->explicit_size;
        da->elem_type     = remap_type(sa->elem_type, ctx.type_map, src->agg_types.len);
        da->array_len     = sa->array_len;
        da->min_align     = sa->min_align;
        da->abi_memory    = sa->abi_memory;
        if (sa->field_count > 0u && sa->fields) {
            da->fields = PIR_ARENA_NEW_ARRAY(&dst->arena, PirType, sa->field_count);
            for (uint32_t f = 0u; f < sa->field_count; ++f) {
                da->fields[f] = remap_type(sa->fields[f], ctx.type_map, src->agg_types.len);
            }
        }
        if (sa->field_count > 0u && sa->field_offsets) {
            da->field_offsets = PIR_ARENA_NEW_ARRAY(&dst->arena, uint64_t, sa->field_count);
            memcpy(da->field_offsets, sa->field_offsets,
                   (size_t)sa->field_count * sizeof(uint64_t));
        }
    }
    free(agg_is_new);

    /* 4. Merge .sig table */
    ctx.sig_map = (PirSigId *)malloc(((size_t)src->sigs.len + 1u) * sizeof(PirSigId));
    if (!ctx.sig_map) abort();
    for (uint32_t i = 0u; i < src->sigs.len; ++i) {
        const PirSigDef *ss = &src->sigs.data[i];
        uint32_t d_id = PIR_INVALID_ID;
        if (ss->name && symmap_get_valid(&ctx.dst_sig_map, ss->name, &d_id) &&
            sig_matches_src_sig(&dst->sigs.data[d_id], ss,
                                ctx.type_map, src->agg_types.len)) {
            ctx.sig_map[i] = d_id;
            continue;
        }
        PirSigDef ds;
        memset(&ds, 0, sizeof(ds));
        if (ss->name && !sym_name_in_use(&ctx.used_syms, ss->name)) {
            ds.name = pir_arena_strdup(&dst->arena, ss->name);
            pir_symset_insert(&ctx.used_syms, ds.name);
        } else {
            ds.name = make_unique_mangled_name(&dst->arena, &ctx.used_syms,
                                               ss->name ? ss->name : "sig", tu_index, "s");
        }
        ds.src_line    = ss->src_line;
        ds.cc          = ss->cc;
        ds.attrs       = ss->attrs;
        ds.param_count = ss->param_count;
        ds.is_variadic = ss->is_variadic;
        ds.ret_type    = remap_type(ss->ret_type, ctx.type_map, src->agg_types.len);
        ds.ret_count   = ss->ret_count;
        ds.cabi_ret    = ss->cabi_ret;
        if (ss->ret_count >= 2u && ss->ret_types) {
            ds.ret_types = PIR_ARENA_NEW_ARRAY(&dst->arena, PirType, ss->ret_count);
            for (uint32_t r = 0u; r < ss->ret_count; ++r) {
                ds.ret_types[r] = remap_type(ss->ret_types[r], ctx.type_map, src->agg_types.len);
            }
        }
        if (ss->param_count > 0u && ss->params) {
            ds.params = PIR_ARENA_NEW_ARRAY(&dst->arena, PirParamDecl, ss->param_count);
            for (uint32_t p = 0u; p < ss->param_count; ++p) {
                PirParamDecl pd = ss->params[p];
                pd.name     = dup_str_opt(&dst->arena, pd.name);
                pd.type     = remap_type(pd.type, ctx.type_map, src->agg_types.len);
                pd.abi_type = remap_type(pd.abi_type, ctx.type_map, src->agg_types.len);
                ds.params[p] = pd;
            }
        }
        PirSigId nid = dst->sigs.len;
        PIR_VEC_PUSH(&dst->sigs, ds);
        symmap_set(&ctx.dst_sig_map, ds.name, nid);
        ctx.sig_map[i] = nid;
    }

    /* 5. Merge debug metadata records (.dbg_* two-pass) */
    ctx.dbg_map = (PirDbgId *)malloc(((size_t)src->dbg_recs.len + 1u) * sizeof(PirDbgId));
    if (!ctx.dbg_map) abort();
    for (uint32_t i = 0u; i < src->dbg_recs.len; ++i) {
        const PirDbgRec *sr = &src->dbg_recs.data[i];
        PirDbgRec dr;
        memset(&dr, 0, sizeof(dr));
        dr.id_name  = make_unique_dbg_name(&dst->arena, &ctx.used_dbg_names,
                                           sr->id_name, tu_index);
        dr.kind     = sr->kind;
        dr.src_line = sr->src_line;
        PirDbgId nid = dst->dbg_recs.len;
        PIR_VEC_PUSH(&dst->dbg_recs, dr);
        ctx.dbg_map[i] = nid;
    }
    for (uint32_t i = 0u; i < src->dbg_recs.len; ++i) {
        const PirDbgRec *sr = &src->dbg_recs.data[i];
        PirDbgRec *dr = &dst->dbg_recs.data[ctx.dbg_map[i]];
        switch (sr->kind) {
            case PIR_DBG_NONE:
                break;
            case PIR_DBG_CU:
                dr->u.cu.producer = dup_str_opt(&dst->arena, sr->u.cu.producer);
                dr->u.cu.lang     = dup_str_opt(&dst->arena, sr->u.cu.lang);
                dr->u.cu.dir      = dup_str_opt(&dst->arena, sr->u.cu.dir);
                dr->u.cu.opt      = sr->u.cu.opt;
                break;
            case PIR_DBG_NAMESPACE:
                dr->u.ns.name   = dup_str_opt(&dst->arena, sr->u.ns.name);
                dr->u.ns.parent = remap_dbg_id(&ctx, sr->u.ns.parent);
                dr->u.ns.file   = remap_file_id(&ctx, sr->u.ns.file);
                dr->u.ns.line   = sr->u.ns.line;
                break;
            case PIR_DBG_FUNC:
                dr->u.func.name    = dup_str_opt(&dst->arena, sr->u.func.name);
                dr->u.func.link    = dup_str_opt(&dst->arena, sr->u.func.link);
                dr->u.func.file    = remap_file_id(&ctx, sr->u.func.file);
                dr->u.func.line    = sr->u.func.line;
                dr->u.func.type_id = remap_dbg_id(&ctx, sr->u.func.type_id);
                dr->u.func.scope   = remap_dbg_id(&ctx, sr->u.func.scope);
                break;
            case PIR_DBG_SCOPE:
                dr->u.scope.parent = remap_dbg_id(&ctx, sr->u.scope.parent);
                dr->u.scope.file   = remap_file_id(&ctx, sr->u.scope.file);
                dr->u.scope.line   = sr->u.scope.line;
                dr->u.scope.col    = sr->u.scope.col;
                break;
            case PIR_DBG_LOC:
                dr->u.loc.file       = remap_file_id(&ctx, sr->u.loc.file);
                dr->u.loc.line       = sr->u.loc.line;
                dr->u.loc.col        = sr->u.loc.col;
                dr->u.loc.scope      = remap_dbg_id(&ctx, sr->u.loc.scope);
                dr->u.loc.inlined_at = remap_dbg_id(&ctx, sr->u.loc.inlined_at);
                break;
            case PIR_DBG_BASE:
                dr->u.base.name = dup_str_opt(&dst->arena, sr->u.base.name);
                dr->u.base.bits = sr->u.base.bits;
                dr->u.base.enc  = sr->u.base.enc;
                break;
            case PIR_DBG_DERIVED:
                dr->u.derived.dkind = sr->u.derived.dkind;
                dr->u.derived.base  = remap_dbg_id(&ctx, sr->u.derived.base);
                dr->u.derived.name  = dup_str_opt(&dst->arena, sr->u.derived.name);
                dr->u.derived.bits  = sr->u.derived.bits;
                break;
            case PIR_DBG_ARRAY:
                dr->u.array.elem      = remap_dbg_id(&ctx, sr->u.array.elem);
                dr->u.array.len       = sr->u.array.len;
                dr->u.array.has_len   = sr->u.array.has_len;
                dr->u.array.lower     = sr->u.array.lower;
                dr->u.array.has_lower = sr->u.array.has_lower;
                break;
            case PIR_DBG_COMPOSITE:
                dr->u.composite.ckind        = sr->u.composite.ckind;
                dr->u.composite.name         = dup_str_opt(&dst->arena, sr->u.composite.name);
                dr->u.composite.bytes        = sr->u.composite.bytes;
                dr->u.composite.align        = sr->u.composite.align;
                dr->u.composite.file         = remap_file_id(&ctx, sr->u.composite.file);
                dr->u.composite.line         = sr->u.composite.line;
                dr->u.composite.member_count = sr->u.composite.member_count;
                if (sr->u.composite.member_count > 0u && sr->u.composite.members) {
                    dr->u.composite.members = PIR_ARENA_NEW_ARRAY(&dst->arena, PirDbgMember,
                                                                  sr->u.composite.member_count);
                    for (uint32_t m = 0u; m < sr->u.composite.member_count; ++m) {
                        PirDbgMember mb = sr->u.composite.members[m];
                        mb.name    = dup_str_opt(&dst->arena, mb.name);
                        mb.type_id = remap_dbg_id(&ctx, mb.type_id);
                        dr->u.composite.members[m] = mb;
                    }
                }
                break;
            case PIR_DBG_ENUM:
                dr->u.en.name          = dup_str_opt(&dst->arena, sr->u.en.name);
                dr->u.en.base          = remap_dbg_id(&ctx, sr->u.en.base);
                dr->u.en.bytes         = sr->u.en.bytes;
                dr->u.en.file          = remap_file_id(&ctx, sr->u.en.file);
                dr->u.en.line          = sr->u.en.line;
                dr->u.en.variant_count = sr->u.en.variant_count;
                if (sr->u.en.variant_count > 0u && sr->u.en.variants) {
                    dr->u.en.variants = PIR_ARENA_NEW_ARRAY(&dst->arena, PirDbgVariant,
                                                            sr->u.en.variant_count);
                    for (uint32_t vi = 0u; vi < sr->u.en.variant_count; ++vi) {
                        PirDbgVariant vr = sr->u.en.variants[vi];
                        vr.name = dup_str_opt(&dst->arena, vr.name);
                        if (vr.is_tagged) vr.type_id = remap_dbg_id(&ctx, vr.type_id);
                        dr->u.en.variants[vi] = vr;
                    }
                }
                break;
            case PIR_DBG_SUBRANGE:
                dr->u.subrange.name = dup_str_opt(&dst->arena, sr->u.subrange.name);
                dr->u.subrange.base = remap_dbg_id(&ctx, sr->u.subrange.base);
                dr->u.subrange.lo   = sr->u.subrange.lo;
                dr->u.subrange.hi   = sr->u.subrange.hi;
                break;
            case PIR_DBG_FUNC_TYPE:
                dr->u.func_type.ret         = remap_dbg_id(&ctx, sr->u.func_type.ret);
                dr->u.func_type.param_count = sr->u.func_type.param_count;
                if (sr->u.func_type.param_count > 0u && sr->u.func_type.params) {
                    dr->u.func_type.params = PIR_ARENA_NEW_ARRAY(&dst->arena, PirDbgId,
                                                                 sr->u.func_type.param_count);
                    for (uint32_t p = 0u; p < sr->u.func_type.param_count; ++p) {
                        dr->u.func_type.params[p] = remap_dbg_id(&ctx, sr->u.func_type.params[p]);
                    }
                }
                break;
            case PIR_DBG_GLOBAL:
                dr->u.global.name    = dup_str_opt(&dst->arena, sr->u.global.name);
                dr->u.global.type_id = remap_dbg_id(&ctx, sr->u.global.type_id);
                dr->u.global.file    = remap_file_id(&ctx, sr->u.global.file);
                dr->u.global.line    = sr->u.global.line;
                dr->u.global.scope   = remap_dbg_id(&ctx, sr->u.global.scope);
                break;
            case PIR_DBG_VAR:
                dr->u.var.name    = dup_str_opt(&dst->arena, sr->u.var.name);
                dr->u.var.type_id = remap_dbg_id(&ctx, sr->u.var.type_id);
                dr->u.var.file    = remap_file_id(&ctx, sr->u.var.file);
                dr->u.var.line    = sr->u.var.line;
                dr->u.var.scope   = remap_dbg_id(&ctx, sr->u.var.scope);
                dr->u.var.arg     = sr->u.var.arg;
                break;
        }
    }

    /* 6. Pass 1 of Symbol Resolution: globals, funcs, aliases (names, IDs, linkage conflicts) */
    ctx.glob_map        = (PirGlobalId *)malloc(((size_t)src->globals.len + 1u) * sizeof(PirGlobalId));
    ctx.glob_action     = (uint8_t *)calloc((size_t)src->globals.len + 1u, sizeof(uint8_t));
    ctx.glob_keep_align = (uint32_t *)calloc((size_t)src->globals.len + 1u, sizeof(uint32_t));
    ctx.func_map        = (PirFuncId *)malloc(((size_t)src->funcs.len + 1u) * sizeof(PirFuncId));
    ctx.func_action     = (uint8_t *)calloc((size_t)src->funcs.len + 1u, sizeof(uint8_t));
    ctx.src_func_call_sig_override = (PirSigId *)malloc(((size_t)src->funcs.len + 1u) * sizeof(PirSigId));
    ctx.src_func_sync_byval        = (bool *)calloc((size_t)src->funcs.len + 1u, sizeof(bool));
    if (!ctx.glob_map || !ctx.glob_action || !ctx.glob_keep_align ||
        !ctx.func_map || !ctx.func_action || !ctx.src_func_call_sig_override ||
        !ctx.src_func_sync_byval) {
        abort();
    }
    for (uint32_t i = 0u; i < src->funcs.len; ++i) {
        ctx.src_func_call_sig_override[i] = PIR_INVALID_ID;
    }

    /* 6a. Resolve Globals */
    for (uint32_t i = 0u; i < src->globals.len; ++i) {
        const PirGlobal *sg = &src->globals.data[i];
        if (sg->linkage == PIR_LINK_INTERNAL) {
            const char *nn;
            if (!sym_name_in_use(&ctx.used_syms, sg->name)) {
                nn = pir_arena_strdup(&dst->arena, sg->name);
                pir_symset_insert(&ctx.used_syms, nn);
            } else {
                nn = make_unique_mangled_name(&dst->arena, &ctx.used_syms,
                                              sg->name, tu_index, "");
            }
            PirGlobal ph;
            memset(&ph, 0, sizeof(ph));
            ph.name    = nn;
            ph.linkage = PIR_LINK_INTERNAL;
            ph.dbg_id  = PIR_INVALID_ID;
            PirGlobalId nid = dst->globals.len;
            PIR_VEC_PUSH(&dst->globals, ph);
            symmap_set(&ctx.dst_glob_map, nn, nid);
            ctx.glob_map[i]    = nid;
            ctx.glob_action[i] = 1u;
            record_src_sym_name(&ctx, sg->name, nn);
            continue;
        }

        /* Non-internal global: vacate any dst private symbol holding this name. */
        vacate_dst_private_name(&ctx, sg->name);

        uint32_t d_id = PIR_INVALID_ID;
        if (symmap_get_valid(&ctx.dst_glob_map, sg->name, &d_id) && d_id < dst->globals.len) {
            PirGlobal *dg = &dst->globals.data[d_id];
            if ((dg->seg == PIR_GSEG_TLS) != (sg->seg == PIR_GSEG_TLS)) {
                if (diag) {
                    pir_diag_error(diag, sg->src_line, 0u,
                                   "TLS mismatch when merging global '@%s'", sg->name);
                }
                ok = false;
                goto cleanup;
            }
            if (dg->addrspace != sg->addrspace) {
                if (diag) {
                    pir_diag_error(diag, sg->src_line, 0u,
                                   "address space mismatch when merging global '@%s'", sg->name);
                }
                ok = false;
                goto cleanup;
            }

            ctx.glob_map[i] = d_id;
            record_src_sym_name(&ctx, sg->name, dg->name);
            uint32_t max_al = (dg->align > sg->align) ? dg->align : sg->align;

            bool dg_ext  = (dg->linkage == PIR_LINK_EXTERN);
            bool sg_ext  = (sg->linkage == PIR_LINK_EXTERN);
            bool dg_weak = (dg->linkage == PIR_LINK_WEAK);
            bool sg_weak = (sg->linkage == PIR_LINK_WEAK);

            if (sg_ext) {
                /* src is extern: keep dst (upgrading weak_extern / align / type if dst is also extern). */
                dg->align = max_al;
                if (dg_ext) {
                    dg->is_weak_extern = dg->is_weak_extern && sg->is_weak_extern;
                    if (!dg->has_type && sg->has_type) {
                        dg->has_type = true;
                        dg->type     = remap_type(sg->type, ctx.type_map, src->agg_types.len);
                    }
                }
                ctx.glob_action[i] = 0u;
            } else if (dg_ext) {
                /* dst is extern, src is defined: upgrade dst in-place. */
                ctx.glob_action[i]     = 2u;
                ctx.glob_keep_align[i] = max_al;
            } else if (dg_weak && !sg_weak) {
                /* Strong definition in src overrides weak definition in dst. */
                ctx.glob_action[i]     = 2u;
                ctx.glob_keep_align[i] = max_al;
            } else if (!dg_weak && sg_weak) {
                /* Strong definition in dst wins over weak definition in src. */
                dg->align          = max_al;
                ctx.glob_action[i] = 0u;
            } else if (dg_weak && sg_weak) {
                /* Weak + weak (e.g. Fortran COMMON blocks or C tentative definitions):
                 * non-zero initializer wins over all-zero; larger size wins among all-zero. */
                bool dg_zero = pir_global_is_all_zero(dg);
                bool sg_zero = pir_global_is_all_zero(sg);
                if (dg_zero && !sg_zero) {
                    ctx.glob_action[i]     = 2u;
                    ctx.glob_keep_align[i] = max_al;
                } else if (!dg_zero && sg_zero) {
                    dg->align          = max_al;
                    ctx.glob_action[i] = 0u;
                } else if (dg_zero && sg_zero) {
                    uint64_t dsz = estimate_global_size(dst, dg, target_ptr);
                    uint64_t ssz = estimate_global_size(src, sg, target_ptr);
                    if (ssz > dsz) {
                        ctx.glob_action[i]     = 2u;
                        ctx.glob_keep_align[i] = max_al;
                    } else {
                        dg->align          = max_al;
                        ctx.glob_action[i] = 0u;
                    }
                } else {
                    dg->align          = max_al;
                    ctx.glob_action[i] = 0u;
                }
            } else {
                /* Duplicate strong external/hidden global definition. */
                if (diag) {
                    pir_diag_error(diag, sg->src_line, 0u,
                                   "duplicate strong definition of global '@%s'", sg->name);
                }
                ok = false;
                goto cleanup;
            }
            continue;
        }

        if (symmap_get_valid(&ctx.dst_alias_map, sg->name, &d_id) && d_id < dst->aliases.len) {
            const PirAlias *al = &dst->aliases.data[d_id];
            if (sg->linkage == PIR_LINK_EXTERN || sg->linkage == PIR_LINK_WEAK) {
                uint32_t tgid = PIR_INVALID_ID;
                (void)symmap_get_valid(&ctx.dst_glob_map, al->target, &tgid);
                ctx.glob_map[i]    = tgid;
                ctx.glob_action[i] = 0u;
                record_src_sym_name(&ctx, sg->name, al->name);
                continue;
            }
            if (al->linkage != PIR_LINK_WEAK) {
                if (diag) {
                    pir_diag_error(diag, sg->src_line, 0u,
                                   "duplicate strong definition of symbol '@%s'", sg->name);
                }
                ok = false;
                goto cleanup;
            }
            /* Strong global overrides weak alias in dst. */
            remove_dst_alias(&ctx, d_id);
        }

        if (symmap_get_valid(&ctx.dst_func_map, sg->name, &d_id) && d_id < dst->funcs.len) {
            if (diag) {
                pir_diag_error(diag, sg->src_line, 0u,
                               "symbol '@%s' declared as both function and global", sg->name);
            }
            ok = false;
            goto cleanup;
        }

        /* New global */
        const char *nn = pir_arena_strdup(&dst->arena, sg->name);
        pir_symset_insert(&ctx.used_syms, nn);
        PirGlobal ph;
        memset(&ph, 0, sizeof(ph));
        ph.name    = nn;
        ph.linkage = sg->linkage;
        ph.dbg_id  = PIR_INVALID_ID;
        PirGlobalId nid = dst->globals.len;
        PIR_VEC_PUSH(&dst->globals, ph);
        symmap_set(&ctx.dst_glob_map, nn, nid);
        ctx.glob_map[i]    = nid;
        ctx.glob_action[i] = 1u;
        record_src_sym_name(&ctx, sg->name, nn);
    }

    /* 6b. Resolve Functions */
    for (uint32_t i = 0u; i < src->funcs.len; ++i) {
        const PirFunction *sf = &src->funcs.data[i];
        if (sf->linkage == PIR_LINK_INTERNAL) {
            const char *nn;
            if (!sym_name_in_use(&ctx.used_syms, sf->name)) {
                nn = pir_arena_strdup(&dst->arena, sf->name);
                pir_symset_insert(&ctx.used_syms, nn);
            } else {
                nn = make_unique_mangled_name(&dst->arena, &ctx.used_syms,
                                              sf->name, tu_index, "");
            }
            PirFunction ph;
            memset(&ph, 0, sizeof(ph));
            ph.name    = nn;
            ph.linkage = PIR_LINK_INTERNAL;
            ph.dbg_id  = PIR_INVALID_ID;
            PirFuncId nid = dst->funcs.len;
            PIR_VEC_PUSH(&dst->funcs, ph);
            symmap_set(&ctx.dst_func_map, nn, nid);
            ctx.func_map[i]    = nid;
            ctx.func_action[i] = 1u;
            record_src_sym_name(&ctx, sf->name, nn);
            continue;
        }

        vacate_dst_private_name(&ctx, sf->name);

        uint32_t d_id = PIR_INVALID_ID;
        if (symmap_get_valid(&ctx.dst_func_map, sf->name, &d_id) && d_id < dst->funcs.len) {
            PirFunction *df = &dst->funcs.data[d_id];
            if (df->cc != sf->cc) {
                if (diag) {
                    pir_diag_error(diag, sf->src_line, 0u,
                                   "calling convention mismatch when merging function '@%s'",
                                   sf->name);
                }
                ok = false;
                goto cleanup;
            }

            ctx.func_map[i] = d_id;
            record_src_sym_name(&ctx, sf->name, df->name);

            bool needs_byval_sync = false;
            bool compat = func_sigs_call_compatible(dst, df, sf,
                                                    ctx.type_map, src->agg_types.len,
                                                    &needs_byval_sync);

            bool df_def  = df->is_defined;
            bool sf_def  = sf->is_defined;
            bool df_weak = (df->linkage == PIR_LINK_WEAK);
            bool sf_weak = (sf->linkage == PIR_LINK_WEAK);

            bool replace_dst = false;
            if (!sf_def && !df_def) {
                df->is_weak_extern = df->is_weak_extern && sf->is_weak_extern;
                if (df->param_count == 0u && sf->param_count > 0u && !compat) {
                    replace_dst = true;
                }
            } else if (!sf_def && df_def) {
                replace_dst = false;
            } else if (sf_def && !df_def) {
                replace_dst = true;
            } else if (df_weak && !sf_weak) {
                replace_dst = true;
            } else if (!df_weak && sf_weak) {
                replace_dst = false;
            } else if (df_weak && sf_weak) {
                replace_dst = false;
            } else {
                if (diag) {
                    pir_diag_error(diag, sf->src_line, 0u,
                                   "duplicate strong definition of function '@%s'", sf->name);
                }
                ok = false;
                goto cleanup;
            }

            if (replace_dst) {
                if (!compat && dst_has_untyped_direct_call_to(dst, ctx.orig_dst_nfuncs, d_id)) {
                    PirSigId ov = synthesize_sig_from_func(&ctx, df, false);
                    patch_dst_direct_calls_sig(dst, ctx.orig_dst_nfuncs, d_id, ov);
                } else if (compat && needs_byval_sync) {
                    sync_dst_direct_calls_byval(dst, ctx.orig_dst_nfuncs, d_id, sf,
                                                ctx.type_map, src->agg_types.len);
                }
                ctx.func_action[i] = 2u;
            } else {
                if (!compat) {
                    ctx.src_func_call_sig_override[i] = synthesize_sig_from_func(&ctx, sf, true);
                } else if (needs_byval_sync) {
                    ctx.src_func_sync_byval[i] = true;
                }
                ctx.func_action[i] = 0u;
            }
            continue;
        }

        if (symmap_get_valid(&ctx.dst_alias_map, sf->name, &d_id) && d_id < dst->aliases.len) {
            const PirAlias *al = &dst->aliases.data[d_id];
            if (!sf->is_defined || sf->linkage == PIR_LINK_WEAK) {
                uint32_t tfid = PIR_INVALID_ID;
                if (symmap_get_valid(&ctx.dst_func_map, al->target, &tfid) &&
                    tfid < dst->funcs.len) {
                    bool needs_byval_sync = false;
                    bool compat = func_sigs_call_compatible(dst, &dst->funcs.data[tfid], sf,
                                                            ctx.type_map, src->agg_types.len,
                                                            &needs_byval_sync);
                    if (!compat) {
                        ctx.src_func_call_sig_override[i] = synthesize_sig_from_func(&ctx, sf, true);
                    } else if (needs_byval_sync) {
                        ctx.src_func_sync_byval[i] = true;
                    }
                }
                ctx.func_map[i]    = tfid;
                ctx.func_action[i] = 0u;
                record_src_sym_name(&ctx, sf->name, al->name);
                continue;
            }
            if (al->linkage != PIR_LINK_WEAK) {
                if (diag) {
                    pir_diag_error(diag, sf->src_line, 0u,
                                   "duplicate strong definition of symbol '@%s'", sf->name);
                }
                ok = false;
                goto cleanup;
            }
            /* Strong function overrides weak alias in dst. */
            remove_dst_alias(&ctx, d_id);
        }

        if (symmap_get_valid(&ctx.dst_glob_map, sf->name, &d_id) && d_id < dst->globals.len) {
            if (diag) {
                pir_diag_error(diag, sf->src_line, 0u,
                               "symbol '@%s' declared as both global and function", sf->name);
            }
            ok = false;
            goto cleanup;
        }

        /* New function */
        const char *nn = pir_arena_strdup(&dst->arena, sf->name);
        pir_symset_insert(&ctx.used_syms, nn);
        PirFunction ph;
        memset(&ph, 0, sizeof(ph));
        ph.name    = nn;
        ph.linkage = sf->linkage;
        ph.dbg_id  = PIR_INVALID_ID;
        PirFuncId nid = dst->funcs.len;
        PIR_VEC_PUSH(&dst->funcs, ph);
        symmap_set(&ctx.dst_func_map, nn, nid);
        ctx.func_map[i]    = nid;
        ctx.func_action[i] = 1u;
        record_src_sym_name(&ctx, sf->name, nn);
    }

    /* 6c. Resolve Aliases */
    for (uint32_t i = 0u; i < src->aliases.len; ++i) {
        const PirAlias *sa = &src->aliases.data[i];
        const char *new_target = remap_src_sym_name(&ctx, sa->target);
        if (sa->linkage == PIR_LINK_INTERNAL) {
            const char *nn;
            if (!sym_name_in_use(&ctx.used_syms, sa->name)) {
                nn = pir_arena_strdup(&dst->arena, sa->name);
                pir_symset_insert(&ctx.used_syms, nn);
            } else {
                nn = make_unique_mangled_name(&dst->arena, &ctx.used_syms,
                                              sa->name, tu_index, "");
            }
            PirAlias da;
            da.name     = nn;
            da.target   = new_target;
            da.src_line = sa->src_line;
            da.linkage  = PIR_LINK_INTERNAL;
            uint32_t nid = dst->aliases.len;
            PIR_VEC_PUSH(&dst->aliases, da);
            symmap_set(&ctx.dst_alias_map, nn, nid);
            record_src_sym_name(&ctx, sa->name, nn);
            continue;
        }

        vacate_dst_private_name(&ctx, sa->name);

        uint32_t d_id = PIR_INVALID_ID;
        bool skip_alias = false;
        if (symmap_get_valid(&ctx.dst_func_map, sa->name, &d_id) && d_id < dst->funcs.len) {
            PirFunction *df = &dst->funcs.data[d_id];
            if (!df->is_defined && df->linkage == PIR_LINK_EXTERN) {
                PIR_VEC_PUSH(&ctx.shadowed_dst_extern_funcs, d_id);
                symmap_set(&ctx.dst_func_map, sa->name, PIR_INVALID_ID);
            } else if (sa->linkage == PIR_LINK_WEAK) {
                record_src_sym_name(&ctx, sa->name, df->name);
                skip_alias = true;
            } else {
                if (diag) {
                    pir_diag_error(diag, sa->src_line, 0u,
                                   "duplicate strong definition of symbol '@%s'", sa->name);
                }
                ok = false;
                goto cleanup;
            }
        } else if (symmap_get_valid(&ctx.dst_glob_map, sa->name, &d_id) && d_id < dst->globals.len) {
            PirGlobal *dg = &dst->globals.data[d_id];
            if (dg->linkage == PIR_LINK_EXTERN) {
                PIR_VEC_PUSH(&ctx.shadowed_dst_extern_globs, d_id);
                symmap_set(&ctx.dst_glob_map, sa->name, PIR_INVALID_ID);
            } else if (sa->linkage == PIR_LINK_WEAK) {
                record_src_sym_name(&ctx, sa->name, dg->name);
                skip_alias = true;
            } else {
                if (diag) {
                    pir_diag_error(diag, sa->src_line, 0u,
                                   "duplicate strong definition of symbol '@%s'", sa->name);
                }
                ok = false;
                goto cleanup;
            }
        } else if (symmap_get_valid(&ctx.dst_alias_map, sa->name, &d_id) && d_id < dst->aliases.len) {
            PirAlias *dal = &dst->aliases.data[d_id];
            if (sa->linkage == PIR_LINK_WEAK) {
                record_src_sym_name(&ctx, sa->name, dal->name);
                skip_alias = true;
            } else if (dal->linkage == PIR_LINK_WEAK) {
                dal->target   = new_target;
                dal->linkage  = sa->linkage;
                dal->src_line = sa->src_line;
                record_src_sym_name(&ctx, sa->name, dal->name);
                skip_alias = true;
            } else {
                if (diag) {
                    pir_diag_error(diag, sa->src_line, 0u,
                                   "duplicate strong definition of alias '@%s'", sa->name);
                }
                ok = false;
                goto cleanup;
            }
        }
        if (skip_alias) continue;

        const char *nn = pir_arena_strdup(&dst->arena, sa->name);
        pir_symset_insert(&ctx.used_syms, nn);
        PirAlias da;
        da.name     = nn;
        da.target   = new_target;
        da.src_line = sa->src_line;
        da.linkage  = sa->linkage;
        uint32_t nid = dst->aliases.len;
        PIR_VEC_PUSH(&dst->aliases, da);
        symmap_set(&ctx.dst_alias_map, nn, nid);
        record_src_sym_name(&ctx, sa->name, nn);
    }

    /* 7. Pass 2: Deep-copy Global bodies, Function bodies, and module_asms */
    for (uint32_t i = 0u; i < src->globals.len; ++i) {
        if (ctx.glob_action[i] == 0u) continue;
        PirGlobal *dg = &dst->globals.data[ctx.glob_map[i]];
        const char *chosen_name = dg->name;
        uint32_t min_al = (ctx.glob_action[i] == 2u) ? ctx.glob_keep_align[i] : 0u;
        copy_global_into(&ctx, dg, &src->globals.data[i], chosen_name, min_al);
    }

    for (uint32_t i = 0u; i < src->funcs.len; ++i) {
        if (ctx.func_action[i] == 0u) continue;
        PirFunction *df = &dst->funcs.data[ctx.func_map[i]];
        const char *chosen_name = df->name;
        if (ctx.func_action[i] == 2u) {
            destroy_func_vecs(df);
        }
        copy_func_into(&ctx, df, &src->funcs.data[i], chosen_name);
    }

    for (uint32_t i = 0u; i < src->module_asms.len; ++i) {
        const char *s = dup_str_opt(&dst->arena, src->module_asms.data[i]);
        if (s) PIR_VEC_PUSH(&dst->module_asms, s);
    }

    /* 8. Remove any dst externs now satisfied by src aliases. */
    prune_shadowed_dst_externs(&ctx);

cleanup:
    PIR_VEC_FREE(&ctx.shadowed_dst_extern_funcs);
    PIR_VEC_FREE(&ctx.shadowed_dst_extern_globs);
    PIR_VEC_FREE(&ctx.dst_name_pool);
    free(ctx.src_func_sync_byval);
    free(ctx.src_func_call_sig_override);
    free(ctx.func_action);
    free(ctx.func_map);
    free(ctx.glob_keep_align);
    free(ctx.glob_action);
    free(ctx.glob_map);
    free(ctx.dbg_map);
    free(ctx.sig_map);
    free(ctx.type_map);
    free(ctx.file_map);
    pir_symmap_destroy(&ctx.src_name_to_pool_idx);
    pir_symmap_destroy(&ctx.dst_alias_map);
    pir_symmap_destroy(&ctx.dst_func_map);
    pir_symmap_destroy(&ctx.dst_glob_map);
    pir_symmap_destroy(&ctx.dst_sig_map);
    pir_symmap_destroy(&ctx.dst_agg_map);
    pir_symset_destroy(&ctx.used_dbg_names);
    pir_symset_destroy(&ctx.used_syms);
    return ok;
}
