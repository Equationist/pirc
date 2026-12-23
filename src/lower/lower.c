/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "lower/lower.h"
#include "opt/opt.h"
#include "target/target.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ir/verify.h"

/* =========================================================================
 * Shared Lowering IR Builder Helpers
 * ========================================================================= */

static bool parse_trailing_u32(const char *s, uint32_t *out) {
    if (!s) return false;
    const char *us = strrchr(s, '_');
    if (!us || us[1] < '0' || us[1] > '9') return false;
    uint64_t val = 0u;
    for (const char *p = us + 1; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return false;
        val = val * 10u + (uint64_t)(*p - '0');
        if (val > (uint64_t)UINT32_MAX) return false;
    }
    *out = (uint32_t)val;
    return true;
}

typedef struct {
    const PirModule   *mod;
    const PirFunction *fn;
    const void        *arr_data;
    uint32_t           known_len;
    const char        *last_name_ptr;
    char               last_name[64];
    uint32_t           next_suffix;
    bool               fallback;
} NameSuffixCache;

static NameSuffixCache g_val_name_cache;
static NameSuffixCache g_blk_name_cache;

static uint32_t name_cache_pick(NameSuffixCache *cache, const PirModule *mod,
                                const PirFunction *fn, const void *arr_data, uint32_t n,
                                bool is_blk, const char *pfx, char *buf, size_t cap) {
    const char *last = NULL;
    if (n > 0u) {
        last = is_blk ? fn->blocks.data[n - 1u].label : fn->values.data[n - 1u].name;
    }
    bool hit = (n > 0u && !cache->fallback &&
                cache->mod == mod && cache->fn == fn &&
                cache->arr_data == arr_data &&
                cache->known_len == n &&
                last == cache->last_name_ptr &&
                cache->last_name_ptr != NULL &&
                strcmp(cache->last_name, cache->last_name_ptr) == 0);
    uint32_t suffix = n;
    if (hit) {
        suffix = cache->next_suffix;
        if (suffix < n) suffix = n;
        snprintf(buf, cap, "%.48s_%u", pfx, suffix);
        return suffix;
    }
    uint32_t max_num = 0u;
    bool has_num = false;
    for (uint32_t k = 0u; k < n; ++k) {
        const char *nm = is_blk ? fn->blocks.data[k].label : fn->values.data[k].name;
        uint32_t v = 0u;
        if (parse_trailing_u32(nm, &v) && (!has_num || v > max_num)) {
            max_num = v;
            has_num = true;
        }
    }
    if (has_num && max_num >= UINT32_MAX - 1024u) {
        cache->fallback = true;
        for (;;) {
            snprintf(buf, cap, "%.48s_%u", pfx, suffix);
            bool dup = false;
            for (uint32_t k = 0u; k < n; ++k) {
                const char *nm = is_blk ? fn->blocks.data[k].label : fn->values.data[k].name;
                if (nm && strcmp(nm, buf) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) return suffix;
            suffix++;
        }
    }
    if (has_num && max_num + 1u > suffix) suffix = max_num + 1u;
    snprintf(buf, cap, "%.48s_%u", pfx, suffix);
    cache->fallback = false;
    return suffix;
}

static void name_cache_update(NameSuffixCache *cache, const PirModule *mod,
                              const PirFunction *fn, const void *arr_data, uint32_t len,
                              const char *name_ptr, const char *buf, uint32_t suffix) {
    if (cache->fallback) return;
    cache->mod           = mod;
    cache->fn            = fn;
    cache->arr_data      = arr_data;
    cache->known_len     = len;
    cache->last_name_ptr = name_ptr;
    snprintf(cache->last_name, sizeof(cache->last_name), "%s", buf);
    cache->next_suffix   = suffix + 1u;
}

PirValueId pir_fn_new_val(PirModule *mod, PirFunction *fn, const char *prefix,
                          PirType ty, PirBlockId def_block, PirInstId def_inst, uint32_t slot) {
    char buf[64];
    PirValueId id = fn->values.len;
    const char *pfx = prefix ? prefix : "t";
    uint32_t suffix = name_cache_pick(&g_val_name_cache, mod, fn, fn->values.data, id,
                                      false, pfx, buf, sizeof(buf));
    PirValueDef vd;
    vd.name        = pir_arena_strdup(&mod->arena, buf);
    vd.type        = ty;
    vd.def_block   = def_block;
    vd.def_inst    = def_inst;
    vd.param_index = slot;
    PIR_VEC_PUSH(&fn->values, vd);
    name_cache_update(&g_val_name_cache, mod, fn, fn->values.data, fn->values.len,
                      vd.name, buf, suffix);
    return id;
}

PirBlockId pir_fn_new_block(PirModule *mod, PirFunction *fn, const char *prefix,
                            uint32_t src_line) {
    char buf[64];
    PirBlockId bid = fn->blocks.len;
    const char *pfx = prefix ? prefix : "bb";
    uint32_t suffix = name_cache_pick(&g_blk_name_cache, mod, fn, fn->blocks.data, bid,
                                      true, pfx, buf, sizeof(buf));
    PirBlock blk;
    memset(&blk, 0, sizeof(blk));
    blk.label    = pir_arena_strdup(&mod->arena, buf);
    blk.src_line = src_line;
    PIR_VEC_PUSH(&fn->blocks, blk);
    name_cache_update(&g_blk_name_cache, mod, fn, fn->blocks.data, fn->blocks.len,
                      blk.label, buf, suffix);
    return bid;
}

PirInstId pir_fn_append_inst(PirFunction *fn, PirInstIdVec *out_list, PirInst inst) {
    PirInstId id = fn->insts.len;
    uint32_t rc = pir_inst_result_count(&inst);
    for (uint32_t r = 0u; r < rc; ++r) {
        PirValueId rv = pir_inst_result(&inst, r);
        if (rv != PIR_INVALID_ID) {
            fn->values.data[rv].def_inst    = id;
            fn->values.data[rv].param_index = r;
        }
    }
    PIR_VEC_PUSH(&fn->insts, inst);
    if (out_list) {
        PIR_VEC_PUSH(out_list, id);
    }
    return id;
}

PirValueId pir_fn_emit_entry_alloca(PirModule *mod, PirFunction *fn, const char *prefix,
                                    uint64_t bytes, uint32_t align,
                                    uint32_t src_line, uint32_t loc_idx,
                                    PirInstIdVec *entry_out) {
    PirType tptr = pir_type_scalar(PIR_SCALAR_PTR);
    PirInst al   = pir_make_inst(PIR_OP_ALLOCA_PTR, tptr, src_line, loc_idx);
    al.imm_u64    = bytes > 0u ? bytes : 1u;
    al.align      = align > 0u ? align : 1u;
    al.results[0] = pir_fn_new_val(mod, fn, prefix, tptr, 0u, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, entry_out, al);
    return al.results[0];
}

void pir_fn_prepend_entry_insts(PirFunction *fn, PirInstIdVec *entry_insts) {
    if (!entry_insts || entry_insts->len == 0u) return;
    if (fn->blocks.len > 0u) {
        PirInstIdVec *b0 = &fn->blocks.data[0].insts;
        for (uint32_t j = 0u; j < b0->len; ++j) {
            PIR_VEC_PUSH(entry_insts, b0->data[j]);
        }
        PIR_VEC_FREE(b0);
        *b0 = *entry_insts;
        entry_insts->data = NULL;
        entry_insts->len  = 0u;
        entry_insts->cap  = 0u;
    } else {
        PIR_VEC_FREE(entry_insts);
    }
}

PirInst pir_make_inst(PirOpcode op, PirType ty, uint32_t src_line, uint32_t loc_idx) {
    PirInst inst;
    memset(&inst, 0, sizeof(inst));
    inst.op                = op;
    inst.ty                = ty;
    inst.aux_type          = pir_type_scalar(PIR_SCALAR_VOID);
    inst.results[0]        = PIR_INVALID_ID;
    inst.results[1]        = PIR_INVALID_ID;
    inst.sig_id            = PIR_INVALID_ID;
    inst.targets[0].target = PIR_INVALID_ID;
    inst.targets[1].target = PIR_INVALID_ID;
    inst.dbg_var           = PIR_INVALID_ID;
    inst.src_line          = src_line;
    inst.loc_idx           = loc_idx;
    return inst;
}

PirOperand pir_op_val(PirValueId id, PirType ty) {
    PirOperand o;
    memset(&o, 0, sizeof(o));
    o.kind  = PIR_OPER_VAL;
    o.type  = ty;
    o.u.val = id;
    return o;
}

PirOperand pir_op_imm_i(uint64_t val, bool is_neg, PirType ty) {
    PirOperand o;
    memset(&o, 0, sizeof(o));
    o.kind                  = PIR_OPER_IMM_INT;
    o.type                  = ty;
    o.u.imm_int.lo          = val;
    o.u.imm_int.is_negative = is_neg;
    return o;
}

PirOperand pir_op_imm_f(uint64_t bits, PirType ty) {
    PirOperand o;
    memset(&o, 0, sizeof(o));
    o.kind             = PIR_OPER_IMM_FLOAT;
    o.type             = ty;
    o.u.imm_float.bits = bits;
    return o;
}

PirOperand pir_op_sym_func(const char *name, PirFuncId id) {
    PirOperand o;
    memset(&o, 0, sizeof(o));
    o.kind          = PIR_OPER_SYM;
    o.type          = pir_type_scalar(PIR_SCALAR_PTR);
    o.u.sym.name    = name;
    o.u.sym.is_func = true;
    o.u.sym.id      = id;
    return o;
}

PirOperand *pir_alloc_ops(PirModule *mod, uint32_t n) {
    return PIR_ARENA_NEW_ARRAY(&mod->arena, PirOperand, n);
}

PirFuncId pir_ensure_extern_func(PirModule *mod, const char *name,
                                 const PirType *param_tys, uint32_t param_count,
                                 PirType ret_ty) {
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        if (strcmp(mod->funcs.data[i].name, name) == 0) {
            return i;
        }
    }
    PirFunction fn;
    memset(&fn, 0, sizeof(fn));
    fn.name        = pir_arena_strdup(&mod->arena, name);
    fn.linkage     = PIR_LINK_EXTERN;
    fn.cc          = PIR_CC_C;
    fn.attrs       = PIR_FATTR_NOUNWIND;
    fn.param_count = param_count;
    if (param_count > 0u) {
        fn.params = PIR_ARENA_NEW_ARRAY(&mod->arena, PirParamDecl, param_count);
        for (uint32_t i = 0u; i < param_count; ++i) {
            fn.params[i].type     = param_tys[i];
            fn.params[i].abi_type = pir_type_scalar(PIR_SCALAR_VOID);
            fn.params[i].val_id   = PIR_INVALID_ID;
        }
    }
    fn.ret_type   = ret_ty;
    fn.is_defined = false;
    fn.dbg_id     = PIR_INVALID_ID;
    PirFuncId id  = mod->funcs.len;
    PIR_VEC_PUSH(&mod->funcs, fn);
    return id;
}

void pir_op_strip_call_meta(PirOperand *op) {
    if (!op) return;
    op->has_explicit_type   = false;
    op->call_abi            = PIR_PARAM_NORMAL;
    op->call_abi_type       = pir_type_scalar(PIR_SCALAR_VOID);
    op->call_attrs          = 0u;
    op->call_byval_size     = 0u;
    op->call_byval_align    = 0u;
    op->call_stack_align    = 0u;
    op->call_force_stack    = false;
    op->call_group_words    = 0u;
}

PirFuncId pir_ensure_verified_extern_func(PirModule *mod, const char *name,
                                          const PirType *param_tys, uint32_t param_count,
                                          PirType ret_ty, uint32_t src_line,
                                          const char *pass_ctx, PirDiag *diag) {
    for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
        if (mod->globals.data[gi].name && strcmp(mod->globals.data[gi].name, name) == 0) {
            pir_diag_error(diag, src_line, 0u,
                           "symbol '@%s' collides with global during %s", name, pass_ctx);
            return PIR_INVALID_ID;
        }
    }
    for (uint32_t si = 0u; si < mod->sigs.len; ++si) {
        if (mod->sigs.data[si].name && strcmp(mod->sigs.data[si].name, name) == 0) {
            pir_diag_error(diag, src_line, 0u,
                           "symbol '@%s' collides with signature during %s", name, pass_ctx);
            return PIR_INVALID_ID;
        }
    }
    PirFuncId cid = pir_ensure_extern_func(mod, name, param_tys, param_count, ret_ty);
    const PirFunction *callee = &mod->funcs.data[cid];
    bool sig_ok = (!callee->is_variadic && callee->param_count == param_count &&
                   callee->cc == PIR_CC_C && callee->linkage != PIR_LINK_INTERNAL &&
                   callee->cabi_ret.kind == PIR_CABI_RET_NONE &&
                   callee->ret_count <= 1u &&
                   pir_type_eq(callee->ret_type, ret_ty));
    for (uint32_t k = 0u; k < param_count && sig_ok; ++k) {
        if (callee->params[k].abi_kind != PIR_PARAM_NORMAL ||
            callee->params[k].abi_byval_size != 0u ||
            callee->params[k].abi_stack_align != 0u ||
            callee->params[k].abi_force_stack ||
            !pir_type_eq(callee->params[k].type, param_tys[k])) {
            sig_ok = false;
        }
    }
    if (!sig_ok) {
        pir_diag_error(diag, src_line, 0u,
                       "predeclared '@%s' has incompatible signature for %s",
                       name, pass_ctx);
        return PIR_INVALID_ID;
    }
    return cid;
}

static void replace_in_ops(PirOperand *ops, uint32_t n, PirValueId old_v, PirValueId new_v) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind == PIR_OPER_VAL && ops[i].u.val == old_v) {
            ops[i].u.val = new_v;
        }
    }
}

static PirType ptr_val_type(const PirFunction *fn, PirValueId ptr_v) {
    if (ptr_v < fn->values.len) {
        PirType t = fn->values.data[ptr_v].type;
        if (t.kind == PIR_TYPE_SCALAR && t.u.scalar == PIR_SCALAR_PTR) {
            return t;
        }
    }
    return pir_type_scalar(PIR_SCALAR_PTR);
}

void pir_fn_replace_val_uses(PirFunction *fn, PirValueId old_v, PirValueId new_v) {
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInst *inst = &fn->insts.data[blk->insts.data[j]];
            replace_in_ops(inst->operands, inst->operand_count, old_v, new_v);
            uint32_t nt = pir_inst_target_count(inst);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBranchTarget *bt = pir_inst_target(inst, ti);
                replace_in_ops(bt->args, bt->arg_count, old_v, new_v);
            }
        }
    }
}

PirValueId pir_emit_ptr_add_const(PirModule *mod, PirFunction *fn, PirBlockId b,
                                  PirInstIdVec *out, PirValueId base, uint64_t off,
                                  const PirTargetSpec *target, uint32_t ln, uint32_t lc) {
    if (off == 0u) return base;
    PirType pty    = ptr_val_type(fn, base);
    PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ln, lc);
    pa.operand_count = 2u;
    pa.operands      = pir_alloc_ops(mod, 2u);
    pa.operands[0]   = pir_op_val(base, pty);
    pa.operands[1]   = pir_op_imm_i(off, false, idx_ty);
    pa.results[0]    = pir_fn_new_val(mod, fn, "poff", pty, b, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, out, pa);
    return pa.results[0];
}

PirValueId pir_emit_align_ptr_into(PirModule *mod, PirFunction *fn, PirBlockId b,
                                   PirInstIdVec *out, PirValueId ptr_val, uint64_t align,
                                   const PirTargetSpec *target, uint32_t ln, uint32_t lc,
                                   PirValueId preset_res) {
    if (align <= 1u && preset_res == PIR_INVALID_ID) return ptr_val;
    PirType tptr   = pir_type_scalar(PIR_SCALAR_PTR);
    PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar(target->ptr_bytes));
    uint64_t idx_mask = pir_ptr_int_mask(target->ptr_bytes);

    PirValueId iv = pir_lower_emit_un(mod, fn, b, out, PIR_OP_PTRTOINT, idx_ty,
                                      pir_op_val(ptr_val, tptr), ln, lc, PIR_INVALID_ID);
    PirValueId av = pir_lower_emit_bin(mod, fn, b, out, PIR_OP_ADD, idx_ty, 0u,
                                       pir_op_val(iv, idx_ty), pir_op_imm_i(align - 1u, false, idx_ty),
                                       ln, lc, PIR_INVALID_ID);
    PirValueId mv = pir_lower_emit_bin(mod, fn, b, out, PIR_OP_AND, idx_ty, 0u,
                                       pir_op_val(av, idx_ty), pir_op_imm_i((~(align - 1u)) & idx_mask, false, idx_ty),
                                       ln, lc, PIR_INVALID_ID);
    return pir_lower_emit_un(mod, fn, b, out, PIR_OP_INTTOPTR, tptr,
                             pir_op_val(mv, idx_ty), ln, lc, preset_res);
}

PirValueId pir_emit_align_ptr(PirModule *mod, PirFunction *fn, PirBlockId b,
                              PirInstIdVec *out, PirValueId ptr_val, uint64_t align,
                              const PirTargetSpec *target, uint32_t ln, uint32_t lc) {
    return pir_emit_align_ptr_into(mod, fn, b, out, ptr_val, align, target, ln, lc, PIR_INVALID_ID);
}

PirValueId pir_lower_emit_bin(PirModule *mod, PirFunction *fn, PirBlockId b,
                              PirInstIdVec *out, PirOpcode op, PirType ty, uint32_t flags,
                              PirOperand lhs, PirOperand rhs, uint32_t ln, uint32_t lc,
                              PirValueId preset_res) {
    PirType rty = (op >= PIR_OP_CMP_EQ && op <= PIR_OP_FCMP_UGE) ? pir_type_scalar(PIR_SCALAR_I8) : ty;
    PirValueId dst = (preset_res != PIR_INVALID_ID)
                     ? preset_res
                     : pir_fn_new_val(mod, fn, "lb", rty, b, PIR_INVALID_ID, 0u);
    PirInst ins = pir_make_inst(op, ty, ln, lc);
    ins.flags         = flags;
    ins.operand_count = 2u;
    ins.operands      = pir_alloc_ops(mod, 2u);
    ins.operands[0]   = lhs;
    ins.operands[1]   = rhs;
    ins.results[0]    = dst;
    pir_fn_append_inst(fn, out, ins);
    return dst;
}

PirValueId pir_lower_emit_un(PirModule *mod, PirFunction *fn, PirBlockId b,
                             PirInstIdVec *out, PirOpcode op, PirType ty,
                             PirOperand src, uint32_t ln, uint32_t lc,
                             PirValueId preset_res) {
    PirValueId dst = (preset_res != PIR_INVALID_ID)
                     ? preset_res
                     : pir_fn_new_val(mod, fn, "lu", ty, b, PIR_INVALID_ID, 0u);
    PirInst ins = pir_make_inst(op, ty, ln, lc);
    ins.operand_count = 1u;
    ins.operands      = pir_alloc_ops(mod, 1u);
    ins.operands[0]   = src;
    ins.results[0]    = dst;
    pir_fn_append_inst(fn, out, ins);
    return dst;
}

PirValueId pir_lower_emit_sel(PirModule *mod, PirFunction *fn, PirBlockId b,
                              PirInstIdVec *out, PirType ty, PirOperand cond,
                              PirOperand tv, PirOperand fv, uint32_t ln, uint32_t lc,
                              PirValueId preset_res) {
    PirValueId dst = (preset_res != PIR_INVALID_ID)
                     ? preset_res
                     : pir_fn_new_val(mod, fn, "ls", ty, b, PIR_INVALID_ID, 0u);
    PirInst ins = pir_make_inst(PIR_OP_SELECT, ty, ln, lc);
    ins.operand_count = 3u;
    ins.operands      = pir_alloc_ops(mod, 3u);
    ins.operands[0]   = cond;
    ins.operands[1]   = tv;
    ins.operands[2]   = fv;
    ins.results[0]    = dst;
    pir_fn_append_inst(fn, out, ins);
    return dst;
}

PirValueId pir_lower_emit_load(PirModule *mod, PirFunction *fn, PirBlockId b,
                               PirInstIdVec *out, PirType ty, PirValueId ptr_v,
                               uint32_t align, uint32_t flags,
                               uint32_t ln, uint32_t lc, PirValueId preset_res) {
    PirInst ld = pir_make_inst(PIR_OP_LOAD, ty, ln, lc);
    ld.align         = align > 0u ? align : 1u;
    ld.flags         = flags;
    ld.operand_count = 1u;
    ld.operands      = pir_alloc_ops(mod, 1u);
    ld.operands[0]   = pir_op_val(ptr_v, ptr_val_type(fn, ptr_v));
    if (preset_res != PIR_INVALID_ID) {
        ld.results[0] = preset_res;
        fn->values.data[preset_res].def_block   = b;
        fn->values.data[preset_res].param_index = 0u;
    } else {
        ld.results[0] = pir_fn_new_val(mod, fn, "lld", ty, b, PIR_INVALID_ID, 0u);
    }
    pir_fn_append_inst(fn, out, ld);
    return ld.results[0];
}

void pir_lower_emit_store(PirModule *mod, PirFunction *fn, PirInstIdVec *out,
                          PirType ty, PirOperand val, PirValueId ptr_v,
                          uint32_t align, uint32_t flags,
                          uint32_t ln, uint32_t lc) {
    PirInst st = pir_make_inst(PIR_OP_STORE, ty, ln, lc);
    st.align         = align > 0u ? align : 1u;
    st.flags         = flags;
    st.operand_count = 2u;
    st.operands      = pir_alloc_ops(mod, 2u);
    st.operands[0]   = val;
    st.operands[1]   = pir_op_val(ptr_v, ptr_val_type(fn, ptr_v));
    pir_fn_append_inst(fn, out, st);
}

void pir_lower_emit_memop(PirModule *mod, PirFunction *fn, PirInstIdVec *out,
                          PirOpcode op, uint32_t align, PirOperand dst, PirOperand src,
                          uint64_t len, PirType idx_ty, uint32_t ln, uint32_t lc) {
    PirInst m = pir_make_inst(op, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
    m.align         = align > 0u ? align : 1u;
    m.operand_count = 3u;
    m.operands      = pir_alloc_ops(mod, 3u);
    m.operands[0]   = dst;
    m.operands[1]   = src;
    m.operands[2]   = pir_op_imm_i(len, false, idx_ty);
    pir_fn_append_inst(fn, out, m);
}

PirValueId pir_lower_emit_ptr_add_val(PirModule *mod, PirFunction *fn, PirBlockId b,
                                      PirInstIdVec *out, PirOperand base, PirOperand off,
                                      PirType idx_ty, uint32_t flags,
                                      uint32_t ln, uint32_t lc) {
    PirType pty = (base.type.kind == PIR_TYPE_SCALAR && base.type.u.scalar == PIR_SCALAR_PTR)
                  ? base.type : pir_type_scalar(PIR_SCALAR_PTR);
    PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ln, lc);
    pa.flags         = flags;
    pa.operand_count = 2u;
    pa.operands      = pir_alloc_ops(mod, 2u);
    pa.operands[0]   = base;
    pa.operands[1]   = off;
    pa.results[0]    = pir_fn_new_val(mod, fn, "lpa", pty, b, PIR_INVALID_ID, 0u);
    pir_fn_append_inst(fn, out, pa);
    return pa.results[0];
}

void pir_lower_emit_jmp(PirModule *mod, PirFunction *fn, PirInstIdVec *out,
                        PirBlockId dst_blk, const PirOperand *arg,
                        uint32_t ln, uint32_t lc) {
    PirInst jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
    jmp.targets[0].target = dst_blk;
    if (arg) {
        jmp.targets[0].arg_count = 1u;
        jmp.targets[0].args      = pir_alloc_ops(mod, 1u);
        jmp.targets[0].args[0]   = *arg;
    }
    pir_fn_append_inst(fn, out, jmp);
}

void pir_lower_emit_jmp_target(PirFunction *fn, PirInstIdVec *out,
                               PirBranchTarget target, uint32_t ln, uint32_t lc) {
    PirInst jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
    jmp.targets[0] = target;
    pir_fn_append_inst(fn, out, jmp);
}

void pir_lower_emit_br(PirModule *mod, PirFunction *fn, PirInstIdVec *out,
                       PirOperand cond, PirBlockId t_blk, PirBlockId f_blk,
                       uint32_t ln, uint32_t lc) {
    PirBranchTarget t_bt, f_bt;
    memset(&t_bt, 0, sizeof(t_bt));
    memset(&f_bt, 0, sizeof(f_bt));
    t_bt.target = t_blk;
    f_bt.target = f_blk;
    pir_lower_emit_br_targets(mod, fn, out, cond, t_bt, f_bt, ln, lc);
}

void pir_lower_emit_br_targets(PirModule *mod, PirFunction *fn, PirInstIdVec *out,
                               PirOperand cond, PirBranchTarget t_bt, PirBranchTarget f_bt,
                               uint32_t ln, uint32_t lc) {
    PirInst br = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
    br.operand_count = 1u;
    br.operands      = pir_alloc_ops(mod, 1u);
    br.operands[0]   = cond;
    br.targets[0]    = t_bt;
    br.targets[1]    = f_bt;
    pir_fn_append_inst(fn, out, br);
}

PirValueId pir_lower_ensure_val(PirModule *mod, PirFunction *fn, PirBlockId b,
                                PirInstIdVec *out, PirOperand op, PirType ty,
                                uint32_t ln, uint32_t lc) {
    if (op.kind == PIR_OPER_VAL) return op.u.val;
    return pir_lower_emit_un(mod, fn, b, out, PIR_OP_CONST, ty, op, ln, lc, PIR_INVALID_ID);
}

PirType pir_lower_resolve_ptr_type(const PirModule *mod, const PirFunction *fn, PirOperand op) {
    if (op.kind == PIR_OPER_VAL && fn && op.u.val < fn->values.len) {
        PirType vt = fn->values.data[op.u.val].type;
        if (vt.kind == PIR_TYPE_SCALAR && vt.u.scalar == PIR_SCALAR_PTR) return vt;
    }
    if (op.type.kind == PIR_TYPE_SCALAR && op.type.u.scalar == PIR_SCALAR_PTR &&
        op.type.addrspace != 0u) {
        return op.type;
    }
    if (op.kind == PIR_OPER_SYM && !op.u.sym.is_func && mod && op.u.sym.id < mod->globals.len) {
        uint16_t as = mod->globals.data[op.u.sym.id].addrspace;
        if (as != 0u) return pir_type_ptr_as(as);
    }
    if (op.type.kind == PIR_TYPE_SCALAR && op.type.u.scalar == PIR_SCALAR_PTR) {
        return op.type;
    }
    return pir_type_scalar(PIR_SCALAR_PTR);
}

PirValueId pir_lower_ptr_op_to_val(PirModule *mod, PirFunction *fn, PirBlockId blk,
                                   PirInstIdVec *out, PirOperand op, uint32_t ln, uint32_t lc) {
    pir_op_strip_call_meta(&op);
    if (op.kind == PIR_OPER_VAL) return op.u.val;
    PirType pty = pir_lower_resolve_ptr_type(mod, fn, op);
    PirOpcode cop = (op.kind == PIR_OPER_SYM) ? PIR_OP_ADDR : PIR_OP_CONST;
    op.type = pty;
    return pir_lower_emit_un(mod, fn, blk, out, cop, pty, op, ln, lc, PIR_INVALID_ID);
}

void pir_fp_to_int_bounds(PirScalarType dst_int, bool is_signed, bool is_f32,
                          bool is_trap, PirFpToIntBounds *out) {
    double dmin = 0.0, dmax_excl = 0.0;
    uint64_t imin_u = 0u, imax_u = 0u;
    if (is_signed) {
        if (dst_int == PIR_SCALAR_I8) {
            dmin = -128.0; dmax_excl = 128.0;
            imin_u = (uint64_t)(int64_t)-128; imax_u = 127u;
        } else if (dst_int == PIR_SCALAR_I16) {
            dmin = -32768.0; dmax_excl = 32768.0;
            imin_u = (uint64_t)(int64_t)-32768; imax_u = 32767u;
        } else if (dst_int == PIR_SCALAR_I32) {
            dmin = -2147483648.0; dmax_excl = 2147483648.0;
            imin_u = (uint64_t)(int64_t)INT32_MIN; imax_u = (uint64_t)INT32_MAX;
        } else {
            dmin = -9223372036854775808.0; dmax_excl = 9223372036854775808.0;
            imin_u = UINT64_C(0x8000000000000000); imax_u = UINT64_C(0x7FFFFFFFFFFFFFFF);
        }
    } else {
        dmin = 0.0; imin_u = 0u;
        if (dst_int == PIR_SCALAR_I8) {
            dmax_excl = 256.0; imax_u = 255u;
        } else if (dst_int == PIR_SCALAR_I16) {
            dmax_excl = 65536.0; imax_u = 65535u;
        } else if (dst_int == PIR_SCALAR_I32) {
            dmax_excl = 4294967296.0; imax_u = UINT32_MAX;
        } else {
            dmax_excl = 18446744073709551616.0; imax_u = UINT64_MAX;
        }
    }
    double dmin_m1 = dmin - 1.0;
    bool use_le = is_trap && (is_f32 ? ((float)dmin_m1 < (float)dmin) : (dmin_m1 < dmin));
    double dlo_cmp = use_le ? dmin_m1 : dmin;
    uint64_t bmin = 0u, bmax = 0u;
    if (is_f32) {
        float fmin = (float)dlo_cmp, fmax = (float)dmax_excl;
        uint32_t umin = 0u, umax = 0u;
        memcpy(&umin, &fmin, 4u);
        memcpy(&umax, &fmax, 4u);
        bmin = (uint64_t)umin;
        bmax = (uint64_t)umax;
    } else {
        memcpy(&bmin, &dlo_cmp, 8u);
        memcpy(&bmax, &dmax_excl, 8u);
    }
    out->lo_bits = bmin;
    out->hi_bits = bmax;
    out->imin_u  = imin_u;
    out->imax_u  = imax_u;
    out->use_le  = use_le;
}

void pir_lower_emit_schoolbook_mul_u(PirModule *mod, PirFunction *fn, PirBlockId blk,
                                     PirInstIdVec *out, PirType ty, uint32_t bits,
                                     PirOperand a, PirOperand b,
                                     PirValueId rlo_preset, PirValueId rhi_preset,
                                     PirValueId *out_lo, PirValueId *out_hi,
                                     uint32_t ln, uint32_t lc) {
    uint32_t qbits = bits / 2u;
    uint64_t qmask = (UINT64_C(1) << qbits) - 1u;
    PirOperand mq  = pir_op_imm_i(qmask, false, ty);
    PirOperand sq  = pir_op_imm_i(qbits, false, ty);

    PirValueId a0 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u, a, mq, ln, lc, PIR_INVALID_ID);
    PirValueId a1 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHR, ty, 0u, a, sq, ln, lc, PIR_INVALID_ID);
    PirValueId b0 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u, b, mq, ln, lc, PIR_INVALID_ID);
    PirValueId b1 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHR, ty, 0u, b, sq, ln, lc, PIR_INVALID_ID);

    PirValueId p00 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_MUL, ty, 0u, pir_op_val(a0, ty), pir_op_val(b0, ty), ln, lc, PIR_INVALID_ID);
    PirValueId p01 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_MUL, ty, 0u, pir_op_val(a0, ty), pir_op_val(b1, ty), ln, lc, PIR_INVALID_ID);
    PirValueId p10 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_MUL, ty, 0u, pir_op_val(a1, ty), pir_op_val(b0, ty), ln, lc, PIR_INVALID_ID);
    PirValueId p11 = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_MUL, ty, 0u, pir_op_val(a1, ty), pir_op_val(b1, ty), ln, lc, PIR_INVALID_ID);

    PirValueId p00_hi = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHR, ty, 0u, pir_op_val(p00, ty), sq, ln, lc, PIR_INVALID_ID);
    PirValueId p01_lo = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(p01, ty), mq, ln, lc, PIR_INVALID_ID);
    PirValueId p10_lo = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(p10, ty), mq, ln, lc, PIR_INVALID_ID);
    PirValueId mid0   = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_ADD, ty, 0u, pir_op_val(p00_hi, ty), pir_op_val(p01_lo, ty), ln, lc, PIR_INVALID_ID);
    PirValueId mid    = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_ADD, ty, 0u, pir_op_val(mid0, ty), pir_op_val(p10_lo, ty), ln, lc, PIR_INVALID_ID);

    PirValueId p00_lo = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_AND, ty, 0u, pir_op_val(p00, ty), mq, ln, lc, PIR_INVALID_ID);
    PirValueId mid_sh = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHL, ty, 0u, pir_op_val(mid, ty), sq, ln, lc, PIR_INVALID_ID);
    PirValueId lo_id  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_OR, ty, 0u, pir_op_val(p00_lo, ty), pir_op_val(mid_sh, ty), ln, lc, rlo_preset);

    PirValueId p01_hi = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHR, ty, 0u, pir_op_val(p01, ty), sq, ln, lc, PIR_INVALID_ID);
    PirValueId p10_hi = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHR, ty, 0u, pir_op_val(p10, ty), sq, ln, lc, PIR_INVALID_ID);
    PirValueId mid_hi = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_SHR, ty, 0u, pir_op_val(mid, ty), sq, ln, lc, PIR_INVALID_ID);
    PirValueId h0     = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_ADD, ty, 0u, pir_op_val(p11, ty), pir_op_val(p01_hi, ty), ln, lc, PIR_INVALID_ID);
    PirValueId h1     = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_ADD, ty, 0u, pir_op_val(h0, ty), pir_op_val(p10_hi, ty), ln, lc, PIR_INVALID_ID);
    PirValueId hi_id  = pir_lower_emit_bin(mod, fn, blk, out, PIR_OP_ADD, ty, 0u, pir_op_val(h1, ty), pir_op_val(mid_hi, ty), ln, lc, rhi_preset);

    if (out_lo) *out_lo = lo_id;
    if (out_hi) *out_hi = hi_id;
}

void pir_lower_emit_trap_if(PirModule *mod, PirFunction *fn, PirBlockId b,
                            PirInstIdVec *out, PirValueId cond_i8,
                            uint32_t ln, uint32_t lc) {
    PirType t8 = pir_type_scalar(PIR_SCALAR_I8);
    (void)pir_lower_emit_bin(mod, fn, b, out, PIR_OP_ADD, t8, PIR_FLAG_TRAP_U,
                             pir_op_val(cond_i8, t8), pir_op_imm_i(255u, false, t8),
                             ln, lc, PIR_INVALID_ID);
}

void pir_lower_apply_alias_pairs(PirFunction *fn, const PirAliasPair *pairs, uint32_t count) {
    if (count == 0u || fn->values.len == 0u) return;
    uint32_t nvals = fn->values.len;
    PirValueId *alias = (PirValueId *)malloc(nvals * sizeof(PirValueId));
    if (!alias) abort();
    for (uint32_t v = 0u; v < nvals; ++v) alias[v] = PIR_INVALID_ID;
    for (uint32_t i = 0u; i < count; ++i) {
        if (pairs[i].from < nvals && pairs[i].from != pairs[i].to) {
            alias[pairs[i].from] = pairs[i].to;
        }
    }
    pir_fn_apply_val_alias(fn, alias, nvals);
    free(alias);
}

PirBlockId pir_lower_split_block_tail(PirModule *mod, PirFunction *fn, PirBlockId b,
                                      uint32_t tail_start, const char *prefix, uint32_t ln) {
    PirBlockId cont_b = pir_fn_new_block(mod, fn, prefix, ln);
    uint32_t orig_len = fn->blocks.data[b].insts.len;
    for (uint32_t t = tail_start; t < orig_len; ++t) {
        PirInstId tiid = fn->blocks.data[b].insts.data[t];
        PIR_VEC_PUSH(&fn->blocks.data[cont_b].insts, tiid);
        const PirInst *tins = &fn->insts.data[tiid];
        uint32_t rc = pir_inst_result_count(tins);
        for (uint32_t r = 0u; r < rc; ++r) {
            PirValueId rv = pir_inst_result(tins, r);
            if (rv != PIR_INVALID_ID && rv < fn->values.len) {
                fn->values.data[rv].def_block = cont_b;
            }
        }
    }
    fn->blocks.data[b].insts.len = tail_start;
    return cont_b;
}

bool pir_ptr_add_const_offset(const PirInst *pa, int64_t *out_off) {
    if (pa->op != PIR_OP_PTR_ADD || pa->operand_count != 2u ||
        pa->operands[0].kind != PIR_OPER_VAL ||
        pa->operands[1].kind != PIR_OPER_IMM_INT) {
        return false;
    }
    uint32_t bits = pir_scalar_int_bits(pa->ty);
    if (bits == 0u || bits > 64u) return false;
    uint64_t raw = pa->operands[1].u.imm_int.is_negative
                   ? (UINT64_C(0) - pa->operands[1].u.imm_int.lo)
                   : pa->operands[1].u.imm_int.lo;
    *out_off = pir_sext_bits(raw, bits);
    return true;
}

PirValueId pir_lower_emit_vec_lane_build(PirModule *mod, PirFunction *fn, PirBlockId b,
                                         PirInstIdVec *out, PirType vty, PirType ety,
                                         PirValueId cur_v, PirValueId lane_v,
                                         uint32_t lane, uint32_t total_lanes,
                                         PirValueId final_dst, uint32_t ln, uint32_t lc) {
    PirValueId dst = (lane + 1u == total_lanes)
                     ? final_dst
                     : pir_fn_new_val(mod, fn, "vb", vty, b, PIR_INVALID_ID, 0u);
    if (lane == 0u) {
        return pir_lower_emit_un(mod, fn, b, out, PIR_OP_SPLAT, vty,
                                 pir_op_val(lane_v, ety), ln, lc, dst);
    }
    PirInst ins = pir_make_inst(PIR_OP_INSERT, vty, ln, lc);
    ins.imm_u64 = lane;
    ins.operand_count = 2u; ins.operands = pir_alloc_ops(mod, 2u);
    ins.operands[0] = pir_op_val(cur_v, vty);
    ins.operands[1] = pir_op_val(lane_v, ety);
    ins.results[0]  = dst;
    pir_fn_append_inst(fn, out, ins);
    return dst;
}

uint32_t pir_lower_clamp_offset_align(uint32_t base_al, uint64_t off, uint32_t want_al) {
    uint32_t al = want_al > 0u ? want_al : 1u;
    if (base_al > 0u && base_al < al) al = base_al;
    while (al > 1u && (off % al) != 0u) {
        al >>= 1u;
    }
    return al;
}

/* =========================================================================
 * Master Lowering Orchestrator (Strict Order per PIR.md §6.2)
 * ========================================================================= */

static void pir_sanitize_dbg_insts(PirModule *mod) {
    if (mod->dbg_recs.len == 0u) return;
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || fn->blocks.len == 0u) continue;
        bool *val_defined = (bool *)calloc(fn->values.len + 1u, sizeof(bool));
        if (!val_defined) abort();
        for (uint32_t p = 0u; p < fn->param_count; ++p) {
            if (fn->params[p].val_id < fn->values.len) val_defined[fn->params[p].val_id] = true;
        }
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t k = 0u; k < blk->params.len; ++k) {
                if (blk->params.data[k] < fn->values.len) val_defined[blk->params.data[k]] = true;
            }
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                uint32_t rc = pir_inst_result_count(ins);
                for (uint32_t r = 0u; r < rc; ++r) {
                    PirValueId rv = pir_inst_result(ins, r);
                    if (rv < fn->values.len) val_defined[rv] = true;
                }
            }
        }
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op != PIR_OP_DBG_DECLARE && ins->op != PIR_OP_DBG_VALUE) continue;
                if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL) {
                    PirValueId v = ins->operands[0].u.val;
                    if (v >= fn->values.len || !val_defined[v]) {
                        PirType ty = (ins->op == PIR_OP_DBG_DECLARE)
                                         ? pir_type_scalar(PIR_SCALAR_PTR)
                                         : pir_type_scalar(PIR_SCALAR_I8);
                        memset(&ins->operands[0], 0, sizeof(ins->operands[0]));
                        ins->operands[0].kind = PIR_OPER_UNDEF;
                        ins->operands[0].type = ty;
                    }
                }
            }
        }
        free(val_defined);
    }
}

static void maybe_sanitize_dbg(PirModule *mod) {
#ifdef PIR_VERIFY_ALL
    pir_sanitize_dbg_insts(mod);
#else
    (void)mod;
#endif
}

static bool maybe_verify(const PirModule *mod, PirVerifyMode mode,
                         const PirTargetSpec *target, PirDiag *diag) {
#ifdef PIR_VERIFY_ALL
    return pir_verify_module(mod, mode, target, diag);
#else
    (void)mod; (void)mode; (void)target; (void)diag;
    return true;
#endif
}

/* Return true iff an alloca.ptr value (and any ptr_add derived from it) is used
 * exclusively as the address operand of direct non-atomic loads/stores (never observed
 * numerically via ptrtoint, passed to a call, stored to memory, or passed across edges).
 * If true and clamp_align > 0, also clamps align on all direct load/store uses so IR
 * alignment metadata stays consistent with the clamped alloca alignment. */
static bool alloca_addr_never_escapes(PirFunction *fn, PirValueId root, uint32_t clamp_align) {
    uint32_t nvals = fn->values.len;
    if (root >= nvals) return false;
    bool *derived = (bool *)calloc(nvals, sizeof(bool));
    if (!derived) abort();
    derived[root] = true;

    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_PTR_ADD && ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals && derived[ins->operands[0].u.val] &&
                    ins->results[0] != PIR_INVALID_ID && ins->results[0] < nvals &&
                    !derived[ins->results[0]]) {
                    derived[ins->results[0]] = true;
                    changed = true;
                }
            }
        }
    }

    bool ok = true;
    for (uint32_t b = 0u; b < fn->blocks.len && ok; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_DBG_VALUE || ins->op == PIR_OP_DBG_DECLARE) continue;
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind != PIR_OPER_VAL) continue;
                PirValueId v = ins->operands[k].u.val;
                if (v >= nvals || !derived[v]) continue;
                bool allowed = false;
                if (ins->op == PIR_OP_LOAD && k == 0u)    allowed = true;
                if (ins->op == PIR_OP_STORE && k == 1u)   allowed = true;
                if (ins->op == PIR_OP_PTR_ADD && k == 0u) allowed = true;
                if (!allowed) { ok = false; break; }
            }
            if (!ok) break;
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt && ok; ++ti) {
                const PirBranchTarget *bt = pir_inst_target(ins, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val < nvals &&
                        derived[bt->args[k].u.val]) {
                        ok = false; break;
                    }
                }
            }
        }
    }

    if (ok && clamp_align > 0u) {
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals && derived[ins->operands[0].u.val] &&
                    ins->align > clamp_align) {
                    ins->align = clamp_align;
                } else if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u &&
                           ins->operands[1].kind == PIR_OPER_VAL &&
                           ins->operands[1].u.val < nvals && derived[ins->operands[1].u.val] &&
                           ins->align > clamp_align) {
                    ins->align = clamp_align;
                }
            }
        }
    }

    free(derived);
    return ok;
}

/* Rewrite any PIR_OP_ALLOCA_PTR with align > target native stack alignment into
 * an over-allocated natively-aligned frame slot + dynamic pointer alignment. */
static bool pir_legalize_overaligned_allocas(PirModule *mod, const PirTargetSpec *target,
                                             PirDiag *diag) {
    PirType tptr   = pir_type_scalar(PIR_SCALAR_PTR);
    uint32_t max_native_al = pir_target_max_native_alloca_align(target);

    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined) continue;

        bool has_any = false;
        for (uint32_t i = 0u; i < fn->insts.len; ++i) {
            if ((fn->insts.data[i].op == PIR_OP_ALLOCA_PTR ||
                 fn->insts.data[i].op == PIR_OP_ALLOCA_DYN) &&
                fn->insts.data[i].align > max_native_al) {
                has_any = true;
                break;
            }
        }
        if (!has_any) continue;

        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            PirInstIdVec out = {0};
            uint32_t n = fn->blocks.data[b].insts.len;
            for (uint32_t j = 0u; j < n; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                PirInst copy  = fn->insts.data[iid];
                if ((copy.op == PIR_OP_ALLOCA_PTR || copy.op == PIR_OP_ALLOCA_DYN) &&
                    copy.align > max_native_al &&
                    copy.results[0] != PIR_INVALID_ID) {
                    /* On byte-addressed 8051 (no hardware alignment trap), a non-escaping
                     * alloca.ptr never exposes its numeric address: clamping its align
                     * directly lets mem2reg/inline/gvn promote it into SSA registers! */
                    if ((target->arch == PIR_ARCH_I8051 || target->arch == PIR_ARCH_Z80 ||
                         target->arch == PIR_ARCH_STM8 || pir_arch_is_mos65(target->arch)) &&
                        copy.op == PIR_OP_ALLOCA_PTR &&
                        alloca_addr_never_escapes(fn, copy.results[0], max_native_al)) {
                        fn->insts.data[iid].align = max_native_al;
                        PIR_VEC_PUSH(&out, iid);
                        continue;
                    }
                    uint64_t al = (uint64_t)copy.align;
                    uint64_t base_al = (uint64_t)max_native_al;
                    uint64_t max_sz = pir_max_alloc_bytes(target->ptr_bytes);
                    uint64_t idx_mask = pir_ptr_int_mask(target->ptr_bytes);
                    uint32_t ln = copy.src_line, lc = copy.loc_idx;
                    PirValueId orig_res = copy.results[0];

                    if (copy.op == PIR_OP_ALLOCA_PTR) {
                        if (al - base_al > max_sz || copy.imm_u64 > max_sz - (al - base_al) ||
                            (al - 1u) > idx_mask || ((~(al - 1u)) & idx_mask) == 0u) {
                            pir_diag_error(diag, copy.src_line, 0u,
                                           "overaligned alloca.ptr size overflow");
                            PIR_VEC_FREE(&out);
                            return false;
                        }
                        PirValueId raw_v = pir_fn_new_val(mod, fn, "oa_raw", tptr, b, iid, 0u);
                        fn->insts.data[iid].imm_u64    = copy.imm_u64 + (al - base_al);
                        fn->insts.data[iid].align      = (uint32_t)base_al;
                        fn->insts.data[iid].results[0] = raw_v;
                        PIR_VEC_PUSH(&out, iid);
                        (void)pir_emit_align_ptr_into(mod, fn, b, &out, raw_v, al, target, ln, lc, orig_res);
                    } else {
                        /* Over-aligned alloca_dyn: validate alignment bounds, add (al - base_al), align ptr. */
                        PirOperand sz_op = copy.operands[0];
                        PirType sz_ty = sz_op.type;
                        uint32_t sz_bits = pir_type_bits(sz_ty, target->ptr_bytes);
                        uint64_t sz_mask = (sz_bits >= 64u) ? UINT64_MAX : ((UINT64_C(1) << sz_bits) - 1u);
                        if (al > max_sz || (al - base_al) > sz_mask ||
                            (al - 1u) > idx_mask || ((~(al - 1u)) & idx_mask) == 0u) {
                            pir_diag_error(diag, copy.src_line, 0u,
                                           "overaligned alloca_dyn alignment %u exceeds target address width",
                                           copy.align);
                            PIR_VEC_FREE(&out);
                            return false;
                        }
                        PirValueId raw_v = pir_fn_new_val(mod, fn, "oa_raw", tptr, b, iid, 0u);
                        PirValueId adj_sz = pir_lower_emit_bin(mod, fn, b, &out, PIR_OP_ADD, sz_ty, 0u,
                                                               sz_op, pir_op_imm_i(al - base_al, false, sz_ty),
                                                               ln, lc, PIR_INVALID_ID);
                        fn->insts.data[iid].operands[0] = pir_op_val(adj_sz, sz_ty);
                        fn->insts.data[iid].align       = (uint32_t)base_al;
                        fn->insts.data[iid].results[0]  = raw_v;
                        PIR_VEC_PUSH(&out, iid);
                        (void)pir_emit_align_ptr_into(mod, fn, b, &out, raw_v, al, target, ln, lc, orig_res);
                    }
                    continue;
                }
                PIR_VEC_PUSH(&out, iid);
            }
            PIR_VEC_FREE(&fn->blocks.data[b].insts);
            fn->blocks.data[b].insts = out;
        }
    }
    return true;
}

static PirType map_iptr_type(PirType t, PirScalarType ptr_int) {
    if (t.kind == PIR_TYPE_SCALAR && t.u.scalar == PIR_SCALAR_IPTR) {
        return pir_type_scalar(ptr_int);
    }
    return t;
}

static void map_iptr_bt(PirBranchTarget *bt, PirScalarType ptr_int) {
    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        bt->args[k].type = map_iptr_type(bt->args[k].type, ptr_int);
    }
}

bool pir_lower_iptr(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    (void)diag;
    PirScalarType ptr_int = pir_ptr_int_scalar(target->ptr_bytes);

    bool agg_changed = false;
    for (uint32_t i = 0u; i < mod->agg_types.len; ++i) {
        PirAggDef *a = &mod->agg_types.data[i];
        PirType new_elem = map_iptr_type(a->elem_type, ptr_int);
        if (!pir_type_eq(new_elem, a->elem_type)) {
            a->elem_type = new_elem;
            agg_changed = true;
        }
        for (uint32_t f = 0u; f < a->field_count; ++f) {
            PirType new_f = map_iptr_type(a->fields[f], ptr_int);
            if (!pir_type_eq(new_f, a->fields[f])) {
                a->fields[f] = new_f;
                agg_changed = true;
            }
        }
    }
    if (agg_changed) {
        pir_layout_cache_invalidate(mod);
    }
    for (uint32_t i = 0u; i < mod->sigs.len; ++i) {
        PirSigDef *s = &mod->sigs.data[i];
        s->ret_type = map_iptr_type(s->ret_type, ptr_int);
        for (uint32_t r = 0u; s->ret_types && r < s->ret_count; ++r) {
            s->ret_types[r] = map_iptr_type(s->ret_types[r], ptr_int);
        }
        for (uint32_t p = 0u; p < s->param_count; ++p) {
            s->params[p].type = map_iptr_type(s->params[p].type, ptr_int);
        }
    }
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        PirGlobal *g = &mod->globals.data[i];
        g->type = map_iptr_type(g->type, ptr_int);
        for (uint32_t k = 0u; k < g->item_count; ++k) {
            if (g->items[k].item_scalar == PIR_SCALAR_IPTR) {
                g->items[k].item_scalar = ptr_int;
            }
        }
    }
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        fn->ret_type = map_iptr_type(fn->ret_type, ptr_int);
        for (uint32_t r = 0u; fn->ret_types && r < fn->ret_count; ++r) {
            fn->ret_types[r] = map_iptr_type(fn->ret_types[r], ptr_int);
        }
        for (uint32_t p = 0u; p < fn->param_count; ++p) {
            fn->params[p].type = map_iptr_type(fn->params[p].type, ptr_int);
        }
        for (uint32_t v = 0u; v < fn->values.len; ++v) {
            fn->values.data[v].type = map_iptr_type(fn->values.data[v].type, ptr_int);
        }
        if (!fn->is_defined || fn->naked_asm != NULL) continue;
        for (uint32_t ii = 0u; ii < fn->insts.len; ++ii) {
            PirInst *ins = &fn->insts.data[ii];
            ins->ty       = map_iptr_type(ins->ty, ptr_int);
            ins->aux_type = map_iptr_type(ins->aux_type, ptr_int);
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                ins->operands[k].type = map_iptr_type(ins->operands[k].type, ptr_int);
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                map_iptr_bt(pir_inst_target(ins, ti), ptr_int);
            }
        }
        /* Lower HIR-only icvt_s / icvt_u and fold identity zext/sext/trunc once iptr resolves. */
        PIR_VEC(PirAliasPair) aliases = {0};
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            uint32_t old_len = fn->blocks.data[b].insts.len;
            bool blk_needs = false;
            for (uint32_t j = 0u; j < old_len; ++j) {
                const PirInst *ins = &fn->insts.data[fn->blocks.data[b].insts.data[j]];
                if ((ins->op == PIR_OP_ICVT_S || ins->op == PIR_OP_ICVT_U) &&
                    ins->operand_count == 1u) {
                    blk_needs = true;
                    break;
                }
                if ((ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SEXT || ins->op == PIR_OP_TRUNC) &&
                    ins->operand_count == 1u && pir_type_eq(ins->ty, ins->operands[0].type)) {
                    blk_needs = true;
                    break;
                }
            }
            if (!blk_needs) continue;
            PirInstIdVec out = {0};
            pir_inst_vec_reserve(&out, old_len);
            for (uint32_t j = 0u; j < old_len; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                PirInst *ins = &fn->insts.data[iid];
                if ((ins->op == PIR_OP_ICVT_S || ins->op == PIR_OP_ICVT_U) &&
                    ins->operand_count == 1u) {
                    PirType src_ty = ins->operands[0].type;
                    if (ins->operands[0].kind == PIR_OPER_VAL &&
                        ins->operands[0].u.val < fn->values.len) {
                        src_ty = fn->values.data[ins->operands[0].u.val].type;
                        ins->operands[0].type = src_ty;
                    }
                    uint32_t src_bits = pir_type_bits(src_ty, target->ptr_bytes);
                    uint32_t dst_bits = pir_type_bits(ins->ty, target->ptr_bytes);
                    if (src_bits < dst_bits) {
                        ins->op = (ins->op == PIR_OP_ICVT_S) ? PIR_OP_SEXT : PIR_OP_ZEXT;
                    } else if (src_bits > dst_bits) {
                        ins->op = PIR_OP_TRUNC;
                    } else {
                        ins->operands[0].has_explicit_type = false;
                        if (ins->operands[0].kind == PIR_OPER_VAL ||
                            ins->ty.kind == PIR_TYPE_VECTOR) {
                            ins->op = PIR_OP_COPY;
                            if (ins->operands[0].kind != PIR_OPER_VAL) {
                                ins->operands[0].type = ins->ty;
                            }
                        } else {
                            ins->op = PIR_OP_CONST;
                            ins->operands[0].type = ins->ty;
                        }
                    }
                    PIR_VEC_PUSH(&out, iid);
                    continue;
                }
                if ((ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SEXT || ins->op == PIR_OP_TRUNC) &&
                    ins->operand_count == 1u && pir_type_eq(ins->ty, ins->operands[0].type)) {
                    if (ins->operands[0].kind == PIR_OPER_VAL &&
                        ins->results[0] != PIR_INVALID_ID &&
                        ins->results[0] != ins->operands[0].u.val) {
                        PirAliasPair ap = { ins->results[0], ins->operands[0].u.val };
                        PIR_VEC_PUSH(&aliases, ap);
                        continue;
                    }
                    if (ins->operands[0].kind == PIR_OPER_IMM_INT ||
                        ins->operands[0].kind == PIR_OPER_UNDEF) {
                        ins->op = (ins->ty.kind == PIR_TYPE_VECTOR) ? PIR_OP_COPY : PIR_OP_CONST;
                        ins->operands[0].has_explicit_type = false;
                    }
                }
                PIR_VEC_PUSH(&out, iid);
            }
            PIR_VEC_FREE(&fn->blocks.data[b].insts);
            fn->blocks.data[b].insts = out;
        }
        pir_lower_apply_alias_pairs(fn, aliases.data, aliases.len);
        PIR_VEC_FREE(&aliases);
    }
    return true;
}

/* =========================================================================
 * Pass 4.2: Multi-Value Return Spill Pass (<= target.caps.max_ret_regs)
 * ========================================================================= */

typedef struct {
    bool      spilled;
    uint32_t  ret_count;
    PirType  *ret_types;
    uint64_t *offs;
    uint32_t *aligns;
    uint64_t  total_size;
    uint32_t  max_align;
} MultiRetPlan;

static bool multiret_type_is_native_lir(const PirTargetSpec *target, PirType t) {
    uint8_t max_ib = target->caps.max_int_bits > 0u ? target->caps.max_int_bits : 64u;
    if (t.kind == PIR_TYPE_SCALAR) {
        switch (t.u.scalar) {
            case PIR_SCALAR_I8:
            case PIR_SCALAR_I16:
            case PIR_SCALAR_PTR:
                return true;
            case PIR_SCALAR_I32:
                return max_ib >= 32u;
            case PIR_SCALAR_I64:
                return max_ib >= 64u;
            case PIR_SCALAR_F32:
                return target->caps.has_hw_fp;
            case PIR_SCALAR_F64:
                return target->caps.has_hw_f64;
            case PIR_SCALAR_F16:
            case PIR_SCALAR_I128:
            case PIR_SCALAR_IPTR:
            case PIR_SCALAR_VALIST:
            case PIR_SCALAR_VOID:
                return false;
        }
        return false;
    }
    if (t.kind == PIR_TYPE_VECTOR) {
        return pir_vec_bits(t.u.vec) <= target->caps.max_simd_bits;
    }
    return false;
}

static bool multiret_fits_native(const PirTargetSpec *target,
                                 PirType ret_type, const PirType *ret_types, uint32_t ret_count) {
    uint32_t rc = pir_ret_list_count(ret_type, ret_count);
    if (rc < 2u) return true;
    uint32_t max_rr = target->caps.max_ret_regs > 0u ? (uint32_t)target->caps.max_ret_regs : 1u;
    if (max_rr <= 1u || rc > max_rr) return false;
    uint32_t gp_cnt = 0u, fp_cnt = 0u;
    for (uint32_t r = 0u; r < rc; ++r) {
        PirType rt = pir_ret_list_type(ret_type, ret_types, ret_count, r);
        if (!multiret_type_is_native_lir(target, rt)) return false;
        if (rt.kind == PIR_TYPE_VECTOR || pir_type_is_float(rt)) fp_cnt++;
        else gp_cnt++;
    }
    return gp_cnt <= max_rr && fp_cnt <= max_rr;
}

static void plan_multiret_spill(const PirModule *mod, const PirTargetSpec *target,
                                PirType ret_type, const PirType *ret_types, uint32_t ret_count,
                                MultiRetPlan *out) {
    memset(out, 0, sizeof(*out));
    uint32_t rc = pir_ret_list_count(ret_type, ret_count);
    if (rc < 2u || multiret_fits_native(target, ret_type, ret_types, ret_count)) return;
    out->spilled   = true;
    out->ret_count = rc;
    out->ret_types = (PirType *)malloc(rc * sizeof(PirType));
    out->offs      = (uint64_t *)malloc(rc * sizeof(uint64_t));
    out->aligns    = (uint32_t *)malloc(rc * sizeof(uint32_t));
    if (!out->ret_types || !out->offs || !out->aligns) abort();
    uint64_t off = 0u;
    uint32_t max_al = 1u;
    for (uint32_t r = 0u; r < rc; ++r) {
        PirType rt = pir_ret_list_type(ret_type, ret_types, ret_count, r);
        PirTypeLayout ly = pir_type_layout(mod, target, rt);
        uint32_t al = ly.align > 0u ? ly.align : 1u;
        off = pir_abi_align_up(off, al);
        out->ret_types[r] = rt;
        out->offs[r]      = off;
        out->aligns[r]    = al;
        off += ly.size;
        if (al > max_al) max_al = al;
    }
    out->max_align  = max_al;
    out->total_size = (off > 0u) ? pir_abi_align_up(off, max_al) : 1u;
}

static void free_multiret_plan(MultiRetPlan *p) {
    free(p->ret_types);
    free(p->offs);
    free(p->aligns);
}

static PirParamDecl *prepend_ptr_param(PirModule *mod, PirFunction *defined_fn,
                                       const PirParamDecl *old_p, uint32_t old_n,
                                       PirValueId *out_vid) {
    PirType tptr  = pir_type_scalar(PIR_SCALAR_PTR);
    PirType tvoid = pir_type_scalar(PIR_SCALAR_VOID);
    PirParamDecl *np = PIR_ARENA_NEW_ARRAY(&mod->arena, PirParamDecl, old_n + 1u);
    memset(&np[0], 0, sizeof(np[0]));
    np[0].type     = tptr;
    np[0].abi_kind = PIR_PARAM_NORMAL;
    np[0].abi_type = tvoid;
    np[0].val_id   = PIR_INVALID_ID;
    if (defined_fn) {
        PirValueId v = pir_fn_new_val(mod, defined_fn, "mr_out", tptr,
                                      PIR_INVALID_ID, PIR_INVALID_ID, 0u);
        np[0].name   = defined_fn->values.data[v].name;
        np[0].val_id = v;
        if (out_vid) *out_vid = v;
    }
    for (uint32_t i = 0u; i < old_n; ++i) {
        np[i + 1u] = old_p[i];
        if (defined_fn && np[i + 1u].val_id < defined_fn->values.len) {
            defined_fn->values.data[np[i + 1u].val_id].param_index = i + 1u;
        }
    }
    return np;
}

bool pir_lower_multiret(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    (void)diag;
    MultiRetPlan *fn_plans  = (MultiRetPlan *)calloc(mod->funcs.len + 1u, sizeof(MultiRetPlan));
    MultiRetPlan *sig_plans = (MultiRetPlan *)calloc(mod->sigs.len + 1u, sizeof(MultiRetPlan));
    if (!fn_plans || !sig_plans) abort();

    bool any_spilled = false;
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        const PirFunction *f = &mod->funcs.data[i];
        if (f->cc == PIR_CC_C) continue;
        plan_multiret_spill(mod, target, f->ret_type, f->ret_types, f->ret_count, &fn_plans[i]);
        if (fn_plans[i].spilled) any_spilled = true;
    }
    for (uint32_t i = 0u; i < mod->sigs.len; ++i) {
        const PirSigDef *s = &mod->sigs.data[i];
        if (s->cc == PIR_CC_C) continue;
        plan_multiret_spill(mod, target, s->ret_type, s->ret_types, s->ret_count, &sig_plans[i]);
        if (sig_plans[i].spilled) any_spilled = true;
    }
    if (!any_spilled) {
        free(fn_plans);
        free(sig_plans);
        return true;
    }

    PirType tptr  = pir_type_scalar(PIR_SCALAR_PTR);
    PirType tvoid = pir_type_scalar(PIR_SCALAR_VOID);

    /* 1. Rewrite call / call_indirect sites targeting spilled functions/signatures. */
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || fn->naked_asm != NULL) continue;
        PirInstIdVec entry_allocas = {0};
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            PirInstIdVec out = {0};
            for (uint32_t j = 0u; j < fn->blocks.data[b].insts.len; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                PirInst copy  = fn->insts.data[iid];
                const MultiRetPlan *mp = NULL;
                if (copy.op == PIR_OP_CALL) {
                    if (copy.sig_id < mod->sigs.len) {
                        if (mod->sigs.data[copy.sig_id].cc != PIR_CC_C &&
                            sig_plans[copy.sig_id].spilled) {
                            mp = &sig_plans[copy.sig_id];
                        }
                    } else if (copy.operands[0].kind == PIR_OPER_SYM &&
                               copy.operands[0].u.sym.is_func &&
                               copy.operands[0].u.sym.id < mod->funcs.len &&
                               mod->funcs.data[copy.operands[0].u.sym.id].cc != PIR_CC_C &&
                               fn_plans[copy.operands[0].u.sym.id].spilled) {
                        mp = &fn_plans[copy.operands[0].u.sym.id];
                    }
                } else if (copy.op == PIR_OP_CALL_INDIRECT &&
                           copy.sig_id < mod->sigs.len &&
                           mod->sigs.data[copy.sig_id].cc != PIR_CC_C &&
                           sig_plans[copy.sig_id].spilled) {
                    mp = &sig_plans[copy.sig_id];
                }
                if (!mp) {
                    PIR_VEC_PUSH(&out, iid);
                    continue;
                }
                uint32_t ln = copy.src_line, lc = copy.loc_idx;
                PirValueId buf_v = pir_fn_emit_entry_alloca(mod, fn, "mr_buf",
                                                            mp->total_size, mp->max_align,
                                                            ln, lc, &entry_allocas);
                uint32_t got_rc = pir_inst_result_count(&copy);
                PirValueId *orig_res = got_rc > 0u ? (PirValueId *)malloc(got_rc * sizeof(PirValueId)) : NULL;
                if (got_rc > 0u && !orig_res) abort();
                for (uint32_t r = 0u; r < got_rc; ++r) {
                    orig_res[r] = pir_inst_result(&copy, r);
                }

                PirInst call = copy;
                call.ty            = tvoid;
                call.results[0]    = PIR_INVALID_ID;
                call.results[1]    = PIR_INVALID_ID;
                call.extra_results = NULL;
                call.result_count  = 0u;
                call.operand_count = copy.operand_count + 1u;
                call.operands      = pir_alloc_ops(mod, call.operand_count);
                call.operands[0]   = copy.operands[0];
                call.operands[1]   = pir_op_val(buf_v, tptr);
                for (uint32_t k = 1u; k < copy.operand_count; ++k) {
                    call.operands[k + 1u] = copy.operands[k];
                }
                pir_fn_append_inst(fn, &out, call);

                for (uint32_t r = 0u; r < got_rc && r < mp->ret_count; ++r) {
                    if (orig_res[r] == PIR_INVALID_ID) continue;
                    PirValueId lp = pir_emit_ptr_add_const(mod, fn, b, &out, buf_v,
                                                           mp->offs[r], target, ln, lc);
                    (void)pir_lower_emit_load(mod, fn, b, &out, mp->ret_types[r], lp,
                                              mp->aligns[r], 0u, ln, lc, orig_res[r]);
                }
                free(orig_res);
            }
            PIR_VEC_FREE(&fn->blocks.data[b].insts);
            fn->blocks.data[b].insts = out;
        }
        pir_fn_prepend_entry_insts(fn, &entry_allocas);
    }

    /* 2. Rewrite spilled signatures. */
    for (uint32_t si = 0u; si < mod->sigs.len; ++si) {
        if (!sig_plans[si].spilled) continue;
        PirSigDef *s = &mod->sigs.data[si];
        s->params = prepend_ptr_param(mod, NULL, s->params, s->param_count, NULL);
        s->param_count++;
        s->ret_type  = tvoid;
        s->ret_types = NULL;
        s->ret_count = 0u;
        s->attrs &= ~(uint32_t)PIR_FATTR_READONLY;
    }

    /* 3. Rewrite spilled function declarations & bodies. */
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        if (!fn_plans[fi].spilled) continue;
        PirFunction *fn = &mod->funcs.data[fi];
        const MultiRetPlan *mp = &fn_plans[fi];
        PirValueId out_ptr = PIR_INVALID_ID;
        bool has_body = (fn->is_defined && fn->naked_asm == NULL);
        fn->params = prepend_ptr_param(mod, has_body ? fn : NULL,
                                       fn->params, fn->param_count, &out_ptr);
        fn->param_count++;
        fn->ret_type  = tvoid;
        fn->ret_types = NULL;
        fn->ret_count = 0u;
        fn->attrs &= ~(uint32_t)PIR_FATTR_READONLY;

        if (!has_body) continue;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            PirInstIdVec out = {0};
            for (uint32_t j = 0u; j < fn->blocks.data[b].insts.len; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                PirInst copy  = fn->insts.data[iid];
                if (copy.op == PIR_OP_TAILCALL || copy.op == PIR_OP_TAILCALL_INDIRECT) {
                    /* Forward caller's hidden return buffer directly to tail-callee. */
                    PirInst tc = copy;
                    tc.ty = tvoid;
                    tc.operand_count = copy.operand_count + 1u;
                    tc.operands = pir_alloc_ops(mod, tc.operand_count);
                    tc.operands[0] = copy.operands[0];
                    tc.operands[1] = pir_op_val(out_ptr, tptr);
                    for (uint32_t k = 1u; k < copy.operand_count; ++k) {
                        tc.operands[k + 1u] = copy.operands[k];
                    }
                    pir_fn_append_inst(fn, &out, tc);
                    continue;
                }
                if (copy.op != PIR_OP_RET) {
                    PIR_VEC_PUSH(&out, iid);
                    continue;
                }
                uint32_t ln = copy.src_line, lc = copy.loc_idx;
                for (uint32_t r = 0u; r < mp->ret_count && r < copy.operand_count; ++r) {
                    PirValueId sp = pir_emit_ptr_add_const(mod, fn, b, &out, out_ptr,
                                                           mp->offs[r], target, ln, lc);
                    pir_lower_emit_store(mod, fn, &out, mp->ret_types[r], copy.operands[r],
                                         sp, mp->aligns[r], 0u, ln, lc);
                }
                PirInst ret_v = pir_make_inst(PIR_OP_RET, tvoid, ln, lc);
                pir_fn_append_inst(fn, &out, ret_v);
            }
            PIR_VEC_FREE(&fn->blocks.data[b].insts);
            fn->blocks.data[b].insts = out;
        }
    }

    for (uint32_t i = 0u; i < mod->funcs.len; ++i) free_multiret_plan(&fn_plans[i]);
    for (uint32_t i = 0u; i < mod->sigs.len; ++i)  free_multiret_plan(&sig_plans[i]);
    free(fn_plans);
    free(sig_plans);
    return true;
}

/* Compute the ABI stack-argument byte footprint for native non-variadic, non-byval
 * argument lists on targets that support native tailcalls (x86-64 and ARM64). */
static void tailcall_plan_stack_bytes(const PirTargetSpec *target,
                                      const PirType *tys, const uint32_t *aligns,
                                      uint32_t count, uint64_t *out_bytes,
                                      uint32_t *out_max_align) {
    bool is_x64    = (target->arch == PIR_ARCH_X86_64);
    bool is_win64  = is_x64 && pir_os_is_win_abi(target->os);
    bool is_darwin = (target->arch == PIR_ARCH_ARM64 && target->os == PIR_OS_MACOS);
    uint32_t gp = 0u, fp = 0u;
    uint64_t st_off = is_win64 ? 32u : 0u;
    uint32_t max_al = 1u;

    for (uint32_t i = 0u; i < count; ++i) {
        PirType t = tys[i];
        bool is_fp = (t.kind == PIR_TYPE_VECTOR) ||
                     (t.kind == PIR_TYPE_SCALAR && pir_scalar_is_float(t.u.scalar));
        uint64_t mb = (uint64_t)(pir_type_bits(t, target->ptr_bytes) / 8u);
        uint32_t sa = aligns ? aligns[i] : 0u;

        if (is_win64) {
            if (gp < 4u) {
                gp++;
                continue;
            }
            uint64_t al = (mb > 8u) ? mb : 8u;
            if ((uint64_t)sa > al) al = (uint64_t)sa;
            uint64_t sz = (mb > 8u) ? mb : 8u;
            st_off = pir_abi_align_up(st_off, (uint32_t)al) + sz;
            if ((uint32_t)al > max_al) max_al = (uint32_t)al;
        } else if (is_x64) {
            if (is_fp && fp < 8u) { fp++; continue; }
            if (!is_fp && gp < 6u) { gp++; continue; }
            uint64_t al = (mb > 8u) ? mb : 8u;
            if ((uint64_t)sa > al) al = (uint64_t)sa;
            uint64_t sz = (mb > 8u) ? mb : 8u;
            st_off = pir_abi_align_up(st_off, (uint32_t)al) + sz;
            if ((uint32_t)al > max_al) max_al = (uint32_t)al;
        } else {
            /* ARM64 */
            if (is_fp && fp < 8u) { fp++; continue; }
            if (!is_fp && gp < 8u) { gp++; continue; }
            uint64_t al = is_darwin ? mb : ((mb > 8u) ? mb : 8u);
            if ((uint64_t)sa > al) al = (uint64_t)sa;
            uint64_t sz = is_darwin ? mb : ((mb > 8u) ? mb : 8u);
            st_off = pir_abi_align_up(st_off, (uint32_t)al) + sz;
            if ((uint32_t)al > max_al) max_al = (uint32_t)al;
        }
    }
    *out_bytes     = st_off;
    *out_max_align = max_al;
}

/* Check whether a PIR_OP_TAILCALL* can be executed as a true zero-stack-growth
 * native tail jump on the target backend (register args, or stack args that fit
 * within the caller's incoming stack-argument area). */
static bool tailcall_is_native_eligible(const PirModule *mod, const PirTargetSpec *target,
                                        const PirFunction *fn, bool fn_has_dyn_stack,
                                        const PirInst *ins) {
    if (!target->caps.has_tailcall || fn_has_dyn_stack ||
        fn->cabi_ret.kind != PIR_CABI_RET_NONE) {
        return false;
    }
    if ((fn->attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT)) != 0u) {
        return false;
    }

    bool callee_variadic = false;
    uint32_t callee_attrs = 0u;
    PirCabiRetInfo callee_cabi_ret;
    memset(&callee_cabi_ret, 0, sizeof(callee_cabi_ret));
    const PirParamDecl *callee_params = NULL;
    uint32_t callee_param_count = 0u;

    if (ins->op == PIR_OP_TAILCALL) {
        if (ins->sig_id < mod->sigs.len) {
            const PirSigDef *csig = &mod->sigs.data[ins->sig_id];
            callee_variadic    = csig->is_variadic;
            callee_attrs       = csig->attrs;
            callee_cabi_ret    = csig->cabi_ret;
            callee_params      = csig->params;
            callee_param_count = csig->param_count;
        } else {
            if (ins->operand_count < 1u || ins->operands[0].kind != PIR_OPER_SYM ||
                ins->operands[0].u.sym.id >= mod->funcs.len) {
                return false;
            }
            const PirFunction *cfn = &mod->funcs.data[ins->operands[0].u.sym.id];
            callee_variadic    = cfn->is_variadic;
            callee_attrs       = cfn->attrs;
            callee_cabi_ret    = cfn->cabi_ret;
            callee_params      = cfn->params;
            callee_param_count = cfn->param_count;
        }
    } else if (ins->op == PIR_OP_TAILCALL_INDIRECT) {
        if (ins->sig_id >= mod->sigs.len) {
            return false;
        }
        const PirSigDef *csig = &mod->sigs.data[ins->sig_id];
        callee_variadic    = csig->is_variadic;
        callee_attrs       = csig->attrs;
        callee_cabi_ret    = csig->cabi_ret;
        callee_params      = csig->params;
        callee_param_count = csig->param_count;
    } else {
        return false;
    }

    if (callee_variadic || callee_cabi_ret.kind != PIR_CABI_RET_NONE) {
        return false;
    }
    if ((callee_attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT)) != 0u) {
        return false;
    }
    for (uint32_t p = 0u; p < callee_param_count; ++p) {
        if ((callee_params[p].attrs & (PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT)) != 0u ||
            callee_params[p].abi_byval_size > 0u || callee_params[p].abi_force_stack) {
            return false;
        }
    }

    uint32_t fn_rc = pir_fn_ret_count(fn);
    for (uint32_t r = 0u; r < fn_rc; ++r) {
        if (!multiret_type_is_native_lir(target, pir_fn_ret_type(fn, r))) return false;
    }

    uint32_t nargs = (ins->operand_count > 1u) ? (ins->operand_count - 1u) : 0u;
    PirType  *out_tys    = nargs > 0u ? (PirType *)calloc(nargs, sizeof(PirType)) : NULL;
    uint32_t *out_aligns = nargs > 0u ? (uint32_t *)calloc(nargs, sizeof(uint32_t)) : NULL;
    if (nargs > 0u && (!out_tys || !out_aligns)) abort();

    bool args_ok = true;
    for (uint32_t k = 0u; k < nargs; ++k) {
        const PirOperand *op = &ins->operands[1u + k];
        if (op->call_byval_size > 0u || op->call_force_stack ||
            !multiret_type_is_native_lir(target, op->type)) {
            args_ok = false;
            break;
        }
        uint32_t eff_al = op->call_stack_align;
        if (k < callee_param_count && callee_params[k].abi_stack_align > eff_al) {
            uint64_t mb = (uint64_t)(pir_type_bits(op->type, target->ptr_bytes) / 8u);
            uint32_t nat_slot_al = (target->arch == PIR_ARCH_ARM64 && target->os == PIR_OS_MACOS)
                                   ? (uint32_t)mb
                                   : (uint32_t)((mb > 8u) ? mb : 8u);
            if (callee_params[k].abi_stack_align > nat_slot_al) {
                args_ok = false;
                break;
            }
            eff_al = callee_params[k].abi_stack_align;
        }
        out_tys[k]    = op->type;
        out_aligns[k] = eff_al;
    }
    if (!args_ok) {
        free(out_tys);
        free(out_aligns);
        return false;
    }

    uint64_t out_stack = 0u;
    uint32_t out_max_al = 1u;
    tailcall_plan_stack_bytes(target, out_tys, out_aligns, nargs, &out_stack, &out_max_al);
    free(out_tys);
    free(out_aligns);

    uint64_t base_stack = (target->arch == PIR_ARCH_X86_64 && pir_os_is_win_abi(target->os)) ? 32u : 0u;
    if (out_stack <= base_stack) {
        return true;
    }

    /* Stack arguments must fit within caller's own incoming stack-argument area
     * and respect standard 16-byte ABI incoming-stack alignment. */
    if (fn->is_variadic || out_max_al > 16u || fn->param_count == 0u) {
        return false;
    }
    PirType  *in_tys    = (PirType *)calloc(fn->param_count, sizeof(PirType));
    uint32_t *in_aligns = (uint32_t *)calloc(fn->param_count, sizeof(uint32_t));
    if (!in_tys || !in_aligns) abort();
    bool in_ok = true;
    for (uint32_t p = 0u; p < fn->param_count; ++p) {
        if (fn->params[p].abi_byval_size > 0u || fn->params[p].abi_force_stack ||
            !multiret_type_is_native_lir(target, fn->params[p].type)) {
            in_ok = false;
            break;
        }
        in_tys[p]    = fn->params[p].type;
        in_aligns[p] = fn->params[p].abi_stack_align;
    }
    uint64_t in_stack = 0u;
    uint32_t in_max_al = 1u;
    if (in_ok) {
        tailcall_plan_stack_bytes(target, in_tys, in_aligns, fn->param_count, &in_stack, &in_max_al);
    }
    free(in_tys);
    free(in_aligns);
    return in_ok && out_stack <= in_stack;
}

/* Pass 4.3: Lower non-native tailcalls to call + ret so narrow/unsupported targets
 * and stack-argument tailcalls work identically everywhere with zero extra backend code. */
static bool pir_lower_tailcalls(PirModule *mod, const PirTargetSpec *target, PirDiag *diag) {
    (void)diag;
    PirType tvoid = pir_type_scalar(PIR_SCALAR_VOID);
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        PirFunction *fn = &mod->funcs.data[fi];
        if (!fn->is_defined || fn->naked_asm != NULL) continue;
        bool has_tc = false, has_dyn = false;
        for (uint32_t i = 0u; i < fn->insts.len; ++i) {
            PirOpcode op = fn->insts.data[i].op;
            if (op == PIR_OP_TAILCALL || op == PIR_OP_TAILCALL_INDIRECT) has_tc = true;
            if (op == PIR_OP_ALLOCA_DYN || op == PIR_OP_STACKSAVE) has_dyn = true;
        }
        if (!has_tc) continue;
        uint32_t fn_rc = pir_fn_ret_count(fn);
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            PirInstIdVec out = {0};
            for (uint32_t j = 0u; j < fn->blocks.data[b].insts.len; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                PirInst copy  = fn->insts.data[iid];
                if ((copy.op != PIR_OP_TAILCALL && copy.op != PIR_OP_TAILCALL_INDIRECT) ||
                    tailcall_is_native_eligible(mod, target, fn, has_dyn, &copy)) {
                    PIR_VEC_PUSH(&out, iid);
                    continue;
                }
                uint32_t ln = copy.src_line, lc = copy.loc_idx;
                PirInst call = copy;
                call.op = (copy.op == PIR_OP_TAILCALL) ? PIR_OP_CALL : PIR_OP_CALL_INDIRECT;
                call.ty = fn->ret_type;
                call.results[0] = PIR_INVALID_ID;
                call.results[1] = PIR_INVALID_ID;
                call.extra_results = NULL;
                call.result_count = 0u;
                if (fn_rc > 2u) {
                    pir_inst_alloc_results(mod, &call, fn_rc);
                }
                for (uint32_t r = 0u; r < fn_rc; ++r) {
                    PirType rt = pir_fn_ret_type(fn, r);
                    PirValueId rv = pir_fn_new_val(mod, fn, "tc_r", rt, b, PIR_INVALID_ID, r);
                    pir_inst_set_result(&call, r, rv);
                }
                pir_fn_append_inst(fn, &out, call);

                PirInst ret = pir_make_inst(PIR_OP_RET, fn_rc > 0u ? fn->ret_type : tvoid, ln, lc);
                if (fn_rc > 0u) {
                    ret.operand_count = fn_rc;
                    ret.operands = pir_alloc_ops(mod, fn_rc);
                    for (uint32_t r = 0u; r < fn_rc; ++r) {
                        ret.operands[r] = pir_op_val(pir_inst_result(&call, r), pir_fn_ret_type(fn, r));
                    }
                }
                pir_fn_append_inst(fn, &out, ret);
            }
            PIR_VEC_FREE(&fn->blocks.data[b].insts);
            fn->blocks.data[b].insts = out;
        }
    }
    return true;
}

bool pir_lower_module_ex(PirModule *mod, const PirTargetSpec *target, int opt_level, PirDiag *diag) {
    pir_layout_cache_ensure(mod);

    /* Pass 0: Resolve portable iptr -> target i16/i32/i64 before layout/ABI/lowering. */
    if (!pir_lower_iptr(mod, target, diag)) return false;

    /* Validate all aggregate layouts for 64-bit size overflow before any lowering pass. */
    for (uint32_t ti = 0u; ti < mod->agg_types.len; ++ti) {
        PirTypeLayout ly = pir_type_layout(mod, target, pir_type_agg(ti));
        if (ly.overflow) {
            pir_diag_error(diag, mod->agg_types.data[ti].src_line, 0u,
                           "aggregate type layout size overflow");
            return false;
        }
    }

    if (!pir_lower_exceptions(mod, target, diag)) return false;
    if (!maybe_verify(mod, PIR_VERIFY_HIR, target, diag)) return false;

    if (!pir_lower_varargs(mod, target, diag))    return false;
    if (!maybe_verify(mod, PIR_VERIFY_HIR, target, diag)) return false;

    if (!pir_lower_cabi(mod, target, diag))       return false;
    if (!maybe_verify(mod, PIR_VERIFY_MID, target, diag)) return false;

    if (!pir_lower_aggregates(mod, target, diag)) return false;
    if (!maybe_verify(mod, PIR_VERIFY_MID, target, diag)) return false;

    if (!pir_lower_multiret(mod, target, diag))   return false;
    if (!maybe_verify(mod, PIR_VERIFY_MID, target, diag)) return false;

    if (!pir_lower_tailcalls(mod, target, diag))     return false;
    if (!maybe_verify(mod, PIR_VERIFY_MID, target, diag)) return false;

    if (!pir_lower_universal_ops(mod, target, diag)) return false;
    if (!maybe_verify(mod, PIR_VERIFY_MID, target, diag)) return false;

    if (!pir_legalize_f16(mod, target, diag))     return false;
    maybe_sanitize_dbg(mod);
    if (!maybe_verify(mod, PIR_VERIFY_MID, target, diag)) return false;

    if (!pir_legalize_i128(mod, target, diag))    return false;
    maybe_sanitize_dbg(mod);
    if (!maybe_verify(mod, PIR_VERIFY_MID, target, diag)) return false;

    if (!pir_legalize_simd(mod, target, diag))    return false;
    maybe_sanitize_dbg(mod);
    if (!maybe_verify(mod, PIR_VERIFY_MID, target, diag)) return false;

    if (!pir_legalize_optional_ops(mod, target, diag)) return false;
    if (!maybe_verify(mod, PIR_VERIFY_MID, target, diag)) return false;

    if (!pir_legalize_soft_float(mod, target, diag))   return false;
    maybe_sanitize_dbg(mod);
    if (!maybe_verify(mod, PIR_VERIFY_MID, target, diag)) return false;

    /* Pre-i64 optimization on 32-bit targets at -O2/-O3: promote i64 allocas and fold
     * 64-bit array bounds/range checks (e.g. Ada/Algol 68 descriptors and counted loop IVs)
     * BEFORE pir_legalize_i64 splits every i64 value into (lo, hi) i32 pairs. */
    if (opt_level >= 2 && target->caps.max_int_bits == 32u) {
        pir_sanitize_dbg_insts(mod);
        PirTargetSpec pre_i64_t = *target;
        pre_i64_t.caps.max_int_bits = 64u;
        pre_i64_t.caps.has_ovf_ops  = true;
        /* Prevent GVN from re-synthesizing optional ops already lowered by pir_legalize_optional_ops. */
        pre_i64_t.caps.has_hw_rot      = false;
        pre_i64_t.caps.has_bitops      = false;
        pre_i64_t.caps.has_hw_bitrev   = false;
        pre_i64_t.caps.has_hw_popcnt64 = false;
        pre_i64_t.caps.has_mul_wide    = false;
        bool o3 = (opt_level >= 3);
        bool pre_inl = pir_opt_inline_ex(mod, &pre_i64_t, o3);
        bool pre_ipa = o3 && pir_opt_ipa_params(mod, &pre_i64_t);
        for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
            PirFunction *fn = &mod->funcs.data[fi];
            if (!fn->is_defined || fn->naked_asm != NULL) continue;
            pir_opt_simplify_cfg_ex(mod, fn, &pre_i64_t, true);
            pir_opt_mem2reg_ex(mod, fn, &pre_i64_t, o3);
            if (pir_opt_gvn_ex(mod, fn, &pre_i64_t, true, o3, false)) {
                pir_opt_dce_ex(mod, fn);
                pir_opt_simplify_cfg_ex(mod, fn, &pre_i64_t, true);
                pir_opt_gvn_ex(mod, fn, &pre_i64_t, true, o3, false);
            }
            if (o3) {
                pir_opt_promote_const_alloca_dyn(mod, fn, &pre_i64_t);
            }
            pir_opt_dce_ex(mod, fn);
            pir_opt_simplify_cfg_ex(mod, fn, &pre_i64_t, true);
        }
        if (o3 && (pre_inl || pre_ipa)) {
            for (int pre_r = 0; pre_r < 2; ++pre_r) {
                bool pre_ipa2 = pir_opt_ipa_params(mod, &pre_i64_t);
                if (pre_ipa2) {
                    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
                        PirFunction *fn = &mod->funcs.data[fi];
                        if (!fn->is_defined || fn->naked_asm != NULL) continue;
                        pir_opt_simplify_cfg_ex(mod, fn, &pre_i64_t, true);
                        pir_opt_gvn_ex(mod, fn, &pre_i64_t, true, true, false);
                        pir_opt_promote_const_alloca_dyn(mod, fn, &pre_i64_t);
                        pir_opt_dce_ex(mod, fn);
                        pir_opt_simplify_cfg_ex(mod, fn, &pre_i64_t, true);
                    }
                }
                bool pre_inl2 = pir_opt_inline_ex(mod, &pre_i64_t, true);
                if (!pre_ipa2 && !pre_inl2) break;
                for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
                    PirFunction *fn = &mod->funcs.data[fi];
                    if (!fn->is_defined || fn->naked_asm != NULL) continue;
                    pir_opt_simplify_cfg_ex(mod, fn, &pre_i64_t, true);
                    pir_opt_mem2reg_ex(mod, fn, &pre_i64_t, true);
                    pir_opt_gvn_ex(mod, fn, &pre_i64_t, true, true, false);
                    pir_opt_simplify_cfg_ex(mod, fn, &pre_i64_t, true);
                    pir_opt_gvn_ex(mod, fn, &pre_i64_t, true, true, false);
                    pir_opt_promote_const_alloca_dyn(mod, fn, &pre_i64_t);
                    pir_opt_dce_ex(mod, fn);
                    if (pir_opt_dse(mod, fn, &pre_i64_t)) {
                        pir_opt_dce_ex(mod, fn);
                        pir_opt_mem2reg_ex(mod, fn, &pre_i64_t, true);
                    }
                    pir_opt_simplify_cfg_ex(mod, fn, &pre_i64_t, true);
                    pir_opt_gvn_ex(mod, fn, &pre_i64_t, true, true, false);
                    pir_opt_dce_ex(mod, fn);
                    pir_opt_simplify_cfg_ex(mod, fn, &pre_i64_t, true);
                }
            }
        }
        maybe_sanitize_dbg(mod);
        if (!maybe_verify(mod, PIR_VERIFY_MID, target, diag)) return false;
    }

    if (!pir_legalize_i64(mod, target, diag))          return false;
    if (!target->caps.has_trap_arith && !pir_legalize_optional_ops(mod, target, diag)) return false;
    maybe_sanitize_dbg(mod);
    if (!maybe_verify(mod,
                      (target->caps.max_int_bits >= 32u || target->caps.max_int_bits == 0u)
                          ? PIR_VERIFY_LIR : PIR_VERIFY_MID,
                      target, diag)) {
        return false;
    }

    /* Pre-i32 inlining & cleanup AFTER i64 legalization so i64 soft-float/math helpers
     * reflect their real code size (avoiding 64 KiB MCU ROM overflow) while small i32 helpers
     * like rotr32 still inline cleanly before i32 legalization! */
    if (opt_level >= 2 && target->caps.max_int_bits > 0u && target->caps.max_int_bits <= 16u) {
        pir_sanitize_dbg_insts(mod);
        pir_opt_inline(mod, target);
        for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
            PirFunction *fn = &mod->funcs.data[fi];
            if (!fn->is_defined || fn->naked_asm != NULL) continue;
            pir_opt_simplify_cfg(mod, fn, target, true);
            pir_opt_mem2reg(mod, fn, target);
            pir_opt_gvn(mod, fn, target, true);
            pir_opt_dce(mod, fn);
        }
        maybe_sanitize_dbg(mod);
        if (!maybe_verify(mod, PIR_VERIFY_MID, target, diag)) return false;
    }

    if (!pir_legalize_i32(mod, target, diag))          return false;
    if (!target->caps.has_trap_arith && !pir_legalize_optional_ops(mod, target, diag)) return false;
    maybe_sanitize_dbg(mod);
    if (!maybe_verify(mod, PIR_VERIFY_LIR, target, diag)) return false;

    if (!pir_legalize_overaligned_allocas(mod, target, diag)) return false;
    pir_sanitize_dbg_insts(mod);

    /* Final LIR Verification Gate (always runs). */
    return pir_verify_module(mod, PIR_VERIFY_LIR, target, diag);
}
